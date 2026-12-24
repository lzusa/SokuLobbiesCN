"""Private five-day compressed .rep archive for the native spectator core."""
import argparse
from contextlib import closing
import fcntl
import gzip
import logging
import os
from pathlib import Path
import shutil
import signal
import socket
import sqlite3
import struct
import tempfile
import time
from zipfile import BadZipFile, ZIP_DEFLATED, ZipFile

from spectator_archive import Reader


RETENTION = 5 * 24 * 60 * 60
PERMANENT_EXPIRY = 253402300799
REVIEW_DB = Path("/var/lib/soku-replay-review/reviews.sqlite3")
MAX_FRAMES = 62 * 60 * 60 * 2
MAX_CAPTURES = 32
ID = struct.Struct("<QQQQ")
REP_HEADER = bytes.fromhex("d2 00 00 00 00 00 03 09 06 00 00 01 03 00")


def session_file(directory, identity):
    return directory / (identity[:24].hex() + ".zip")


def member_name(identity):
    return "game-%06d.rep" % ID.unpack(identity)[3]


def replay_header(match):
    reader = Reader(match)
    if reader.take(2) != b"\x0d\x04":
        raise ValueError("not GAME_MATCH")
    header = bytearray(REP_HEADER)
    for side in range(2):
        character, skin, _, count = reader.take(4)
        if character >= 20 or count != 20:
            raise ValueError("unsupported character or incomplete deck")
        cards = reader.take(40)
        simultaneous = reader.number(1)
        header.extend(struct.pack("<BBI", character, skin, count))
        header.extend(cards)
        header.extend(bytes((side, 0, bool(simultaneous))))
    header.extend(b"\x03" + reader.take(6))
    match_id = reader.number(1)
    if len(match) - reader.at > 1:
        raise ValueError("unsupported GAME_MATCH extension")
    return bytes(header), match_id


class Capture:
    def __init__(self, header):
        self.header = header
        self.words = bytearray()
        self.seen = bytearray()
        self.frontier = 0
        self.end = 0
        self.ready_since = None
        self.last_update = time.monotonic()

    def ingest(self, position, end, payload, now):
        newest = (position + 1) // 2
        target = (end + 1) // 2
        count = len(payload) // 4
        if max(newest, target) > MAX_FRAMES or count > newest:
            raise ValueError("invalid replay input range")
        missing_space = newest - len(self.seen)
        if count and missing_space > 0:
            self.seen.extend(bytes(missing_space))
            self.words.extend(bytes(4 * missing_space))
        for i, (client, host) in enumerate(struct.iter_unpack("<HH", payload)):
            frame = newest - i - 1
            offset = frame * 4
            pair = struct.pack("<HH", host, client)
            if self.seen[frame] and self.words[offset:offset + 4] != pair:
                raise ValueError("conflicting replay input")
            self.seen[frame] = 1
            self.words[offset:offset + 4] = pair
        while self.frontier < len(self.seen) and self.seen[self.frontier]:
            self.frontier += 1
        if target > self.end:
            self.end = target
            self.ready_since = None
        if self.end and self.frontier >= self.end and self.ready_since is None:
            self.ready_since = now
        self.last_update = now


class ReplayArchive:
    def __init__(self, directory, min_free_bytes, review_db=None):
        self.directory = directory
        self.min_free_bytes = min_free_bytes
        self.review_db = review_db
        self.db = sqlite3.connect(directory / "replays.sqlite3")
        self.db.execute("""CREATE TABLE IF NOT EXISTS replays(
            identity BLOB PRIMARY KEY, completed INTEGER NOT NULL,
            expires INTEGER NOT NULL, bytes INTEGER NOT NULL)""")
        self.db.execute("CREATE INDEX IF NOT EXISTS replay_expiry ON replays(expires)")
        self.captures = {}
        self.finished = {}

    def file(self, identity):
        return session_file(self.directory, identity)

    def legacy_file(self, identity):
        return self.directory / (identity.hex() + ".rep")

    def gzip_file(self, identity):
        return self.directory / (identity.hex() + ".rep.gz")

    def replace_zip(self, path, mode, update):
        pending = None
        try:
            with tempfile.NamedTemporaryFile(dir=self.directory, prefix=".incoming-", suffix=".tmp",
                                             delete=False) as output:
                pending = Path(output.name)
            if mode == "a" and path.exists():
                shutil.copyfile(path, pending)
            with ZipFile(pending, mode, compression=ZIP_DEFLATED, compresslevel=6) as archive:
                result = update(archive)
            with pending.open("rb") as output:
                os.fsync(output.fileno())
            os.replace(pending, path)
            directory_fd = os.open(self.directory, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(directory_fd)
            finally:
                os.close(directory_fd)
            return result
        finally:
            if pending is not None:
                pending.unlink(missing_ok=True)

    def add_member(self, identity, write):
        path = self.file(identity)
        name = member_name(identity)

        def update(archive):
            if name not in archive.namelist():
                with archive.open(name, "w") as output:
                    write(output)
            return archive.getinfo(name).compress_size

        return self.replace_zip(path, "a", update)

    def prune_zip(self, path, keep):
        if not path.exists():
            return
        if not keep:
            path.unlink()
            return
        with ZipFile(path) as source:
            names = source.namelist()
            if all(name in keep for name in names):
                return

            def update(archive):
                for name in names:
                    if name in keep:
                        with source.open(name) as entry, archive.open(name, "w") as output:
                            shutil.copyfileobj(entry, output)

            self.replace_zip(path, "w", update)

    def protect_reviewed_sets(self):
        if self.review_db is None:
            return
        with closing(sqlite3.connect(self.review_db.resolve().as_uri() + "?mode=ro", uri=True)) as review:
            version = review.execute("SELECT value FROM meta WHERE key='version'").fetchone()
            if version is None:
                raise sqlite3.OperationalError("review detector version unavailable")
            prefixes = review.execute("""
                SELECT substr(identity,1,24) FROM jobs
                WHERE version=? AND status='review_required'
                UNION SELECT identity FROM set_jobs
                WHERE version=? AND status='review_required'
                """, (version[0], version[0])).fetchall()
        with self.db:
            self.db.execute("CREATE TEMP TABLE IF NOT EXISTS protected_sets(prefix BLOB PRIMARY KEY)")
            self.db.execute("DELETE FROM protected_sets")
            self.db.executemany("INSERT OR IGNORE INTO protected_sets VALUES(?)", prefixes)
            self.db.execute("""UPDATE replays SET expires=? WHERE expires<>? AND
                substr(identity,1,24) IN (SELECT prefix FROM protected_sets)""",
                (PERMANENT_EXPIRY, PERMANENT_EXPIRY))

    def purge(self, now):
        self.protect_reviewed_sets()
        expired = self.db.execute("SELECT identity FROM replays WHERE expires<=?", (now,)).fetchall()
        for prefix in {identity[:24] for (identity,) in expired}:
            keep = self.db.execute(
                "SELECT identity FROM replays WHERE substr(identity,1,24)=? AND expires>?", (prefix, now))
            self.prune_zip(self.file(prefix), {member_name(identity) for (identity,) in keep})
        with self.db:
            for (identity,) in expired:
                self.legacy_file(identity).unlink(missing_ok=True)
                self.gzip_file(identity).unlink(missing_ok=True)
            self.db.execute("DELETE FROM replays WHERE expires<=?", (now,))

    def migrate(self, now):
        with self.db:
            self.db.execute("UPDATE replays SET expires=completed+? WHERE expires>completed+? AND expires<>?",
                            (RETENTION, RETENTION, PERMANENT_EXPIRY))
        self.purge(now)
        for path in self.directory.glob(".incoming-*.tmp"):
            path.unlink()
        keep = {}
        for (identity,) in self.db.execute("SELECT identity FROM replays").fetchall():
            keep.setdefault(self.file(identity), set()).add(member_name(identity))
            legacy, compressed = self.legacy_file(identity), self.gzip_file(identity)
            if compressed.exists():
                source = gzip.open(compressed, "rb")
            elif legacy.exists():
                source = legacy.open("rb")
            else:
                continue
            with source:
                size = self.add_member(identity, lambda output: shutil.copyfileobj(source, output))
            with self.db:
                self.db.execute("UPDATE replays SET bytes=? WHERE identity=?", (size, identity))
            compressed.unlink(missing_ok=True)
            legacy.unlink(missing_ok=True)
        for path in self.directory.glob("*.zip"):
            if len(path.stem) == 48 and all(c in "0123456789abcdef" for c in path.stem):
                self.prune_zip(path, keep.get(path, set()))

    def publish(self, identity, capture):
        declared_bytes = 4 * capture.end
        file_bytes = len(capture.header) + 4 + declared_bytes
        path = self.file(identity)
        existing_bytes = path.stat().st_size if path.exists() else 0
        # Appending atomically needs room for a copy of the session archive.
        if shutil.disk_usage(self.directory).free < self.min_free_bytes + existing_bytes + file_bytes + 1024:
            raise OSError("replay disk reserve reached")

        def write(output):
            output.write(capture.header)
            output.write(struct.pack("<I", 2 * capture.end))
            output.write(memoryview(capture.words)[:declared_bytes])

        compressed_bytes = self.add_member(identity, write)
        completed = int(time.time())
        try:
            with self.db:
                protected = self.db.execute(
                    "SELECT 1 FROM replays WHERE substr(identity,1,24)=? AND expires=?",
                    (identity[:24], PERMANENT_EXPIRY)).fetchone()
                expires = PERMANENT_EXPIRY if protected else completed + RETENTION
                self.db.execute("INSERT INTO replays VALUES(?,?,?,?)",
                                (identity, completed, expires, compressed_bytes))
        except sqlite3.Error:
            indexed = self.db.execute("SELECT identity FROM replays WHERE substr(identity,1,24)=?",
                                      (identity[:24],))
            self.prune_zip(path, {member_name(key) for (key,) in indexed})
            raise
        logging.info("Saved replay %s (%d frames, %d compressed bytes)",
                     identity.hex(), capture.end, compressed_bytes)

    def ingest(self, message, now):
        reader = Reader(message)
        identity = reader.take(ID.size)
        if identity in self.finished:
            return
        match = reader.take(reader.number(2))
        end = reader.number(4)
        position = reader.number(4)
        reader.number(4)  # packet end; the core also sends the maximum announced end
        match_id, words = reader.take(2)
        payload = reader.take(2 * words)
        if reader.at != len(message) or words > 100 or words % 2:
            raise ValueError("invalid replay packet")
        try:
            header, expected_match_id = replay_header(match)
            if match_id != expected_match_id:
                raise ValueError("incorrect replay match ID")
            capture = self.captures.get(identity)
            if capture is None:
                if self.db.execute("SELECT 1 FROM replays WHERE identity=?", (identity,)).fetchone():
                    self.finished[identity] = now
                    return
                if len(self.captures) >= MAX_CAPTURES:
                    raise ValueError("replay capture capacity reached")
                capture = self.captures[identity] = Capture(header)
            if capture.header != header:
                raise ValueError("replay configuration changed")
            capture.ingest(position, end, payload, now)
        except ValueError:
            self.captures.pop(identity, None)
            self.finished[identity] = now
            raise

    def settle(self, now):
        for identity, capture in list(self.captures.items()):
            if capture.ready_since is not None and now - capture.ready_since >= 1:
                try:
                    self.publish(identity, capture)
                except (OSError, sqlite3.Error, BadZipFile):
                    logging.exception("Unable to publish replay %s", identity.hex())
                self.finished[identity] = now
                del self.captures[identity]
            elif now - capture.last_update >= 10:
                logging.info("Incomplete replay %s (continuous=%d, end=%d)",
                             identity.hex(), capture.frontier, capture.end)
                self.finished[identity] = now
                del self.captures[identity]
        self.finished = {key: timestamp for key, timestamp in self.finished.items() if now - timestamp < 60}


def serve(directory, ipc, min_free_bytes, review_db=REVIEW_DB):
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    if directory.stat().st_mode & 0o077:
        raise ValueError("replay directory must be private (0700)")
    with (directory / ".archive.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        archive = ReplayArchive(directory, min_free_bytes, review_db)
        archive.migrate(int(time.time()))
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as receiver:
            if ipc.is_socket():
                # Refuse to replace a socket with an active listener.
                try:
                    receiver.connect(os.fspath(ipc))
                except ConnectionRefusedError:
                    ipc.unlink()
                else:
                    raise ValueError("replay IPC already in use")
            receiver.bind(os.fspath(ipc))
            receiver.settimeout(0.25)
            try:
                logging.info("Replay archive listening on %s", ipc)
                next_purge = time.monotonic() + 60
                next_settle = time.monotonic() + 0.25
                while True:
                    try:
                        message = receiver.recv(512)
                    except socket.timeout:
                        message = None
                    now = time.monotonic()
                    if message is not None:
                        try:
                            archive.ingest(message, now)
                        except (ValueError, sqlite3.Error) as exc:
                            logging.warning("Replay packet rejected: %s", exc)
                    if now >= next_settle:
                        archive.settle(now)
                        next_settle = now + 0.25
                    if now >= next_purge:
                        try:
                            archive.purge(int(time.time()))
                        except (OSError, sqlite3.Error, BadZipFile):
                            logging.exception("Replay expiration cleanup failed")
                        next_purge = now + 60
            finally:
                ipc.unlink()
                archive.db.close()


def lookup(directory, history, match_id):
    with closing(sqlite3.connect(history.resolve().as_uri() + "?mode=ro", uri=True)) as db:
        match = db.execute("SELECT boot,native_id,generation,ordinal FROM matches WHERE id=?",
                           (match_id,)).fetchone()
    if match is None or None in match:
        return None
    identity = ID.pack(*(int(value) for value in match))
    index_uri = (directory / "replays.sqlite3").resolve().as_uri()
    with closing(sqlite3.connect(index_uri + "?mode=ro", uri=True)) as db:
        row = db.execute("SELECT expires FROM replays WHERE identity=?", (identity,)).fetchone()
    path = session_file(directory, identity)
    if not row or row[0] <= time.time() or not path.is_file():
        return None
    with ZipFile(path) as archive:
        name = member_name(identity)
        if name not in archive.namelist():
            return None
    return path, name


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", required=True, type=Path)
    mode = parser.add_subparsers(dest="mode", required=True)
    daemon = mode.add_parser("serve")
    daemon.add_argument("--ipc", required=True, type=Path)
    daemon.add_argument("--review-db", type=Path, default=REVIEW_DB,
                        help="Existing review database (read-only, default: %(default)s)")
    daemon.add_argument("--min-free-mib", type=int, default=4096)
    find = mode.add_parser("lookup")
    find.add_argument("--history", required=True, type=Path)
    find.add_argument("match_id", type=int)
    find.add_argument("--member", action="store_true", help="print the .rep filename inside the ZIP")
    args = parser.parse_args()
    if args.mode == "lookup":
        match = lookup(args.directory, args.history, args.match_id)
        if match is None:
            parser.exit(1, "Replay unavailable or expired\n")
        path, name = match
        print(name if args.member else path)
        return
    if args.min_free_mib < 0:
        parser.error("--min-free-mib must be nonnegative")
    os.umask(0o077)
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    signal.signal(signal.SIGTERM, signal.getsignal(signal.SIGINT))
    try:
        serve(args.directory, args.ipc, args.min_free_mib * 1024 * 1024, args.review_db)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
