"""Check strict replay assembly, compressed storage, and five-day retention."""
import gzip
import os
from pathlib import Path
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib
from zipfile import ZipFile

SERVER = Path(__file__).resolve().parents[1] / "src/Server"
sys.path.insert(0, str(SERVER))

if sys.platform.startswith("linux"):
    import spectator_replay_archive as replay
    import spectator_native_control as control
    from spectator_live_lab import NativeGame, GUID
    from test_spectator_hub import free_udp_range


def match_data(match_id=1):
    deck = struct.pack("<20H", *range(20))
    return b"\r\x04" + (b"\x00\x00\x00\x14" + deck + b"\0") * 2 + struct.pack("<BBIB", 3, 4, 123, match_id)


@unittest.skipUnless(sys.platform.startswith("linux"), "Linux archive service")
class ReplayTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.archive = replay.ReplayArchive(self.directory, 0)
        self.addCleanup(self.archive.db.close)
        self.identity = replay.ID.pack(12, 34, 56, 78)
        self.history = self.directory / "history.sqlite3"
        with sqlite3.connect(self.history) as db:
            db.execute("CREATE TABLE matches(id,boot,native_id,generation,ordinal)")
            db.execute("INSERT INTO matches VALUES(1,'12','34','56',78)")

    def review_database(self):
        path = self.directory / "reviews.sqlite3"
        with sqlite3.connect(path) as db:
            db.executescript("""
                CREATE TABLE meta(key, value);
                INSERT INTO meta VALUES('version', 1);
                CREATE TABLE jobs(identity, version, status);
                CREATE TABLE set_jobs(identity, version, status);
            """)
        return path

    def test_review_required_preserves_replay_after_expiry(self):
        self.archive.review_db = self.review_database()
        self.receive(2, 2, 12, 11)
        self.archive.settle(3)
        path, name = replay.lookup(self.directory, self.history, 1)
        with sqlite3.connect(self.archive.review_db) as db:
            db.execute("INSERT INTO jobs VALUES(?, 1, 'review_required')", (self.identity,))
        self.archive.purge(int(time.time()) + replay.RETENTION + 1)
        with ZipFile(path) as archive:
            self.assertIn(name, archive.namelist())
        self.assertEqual(self.archive.db.execute("SELECT expires FROM replays").fetchone(),
                         (replay.PERMANENT_EXPIRY,))

    def receive(self, position, end, *words, now=1):
        match = match_data()
        message = self.identity + struct.pack("<H", len(match)) + match
        message += struct.pack("<IIIBB", end, position, end, 1, len(words))
        message += struct.pack("<" + "H" * len(words), *words)
        self.archive.ingest(message, now)

    def test_tail_first_gap_fill_lookup_and_expiry(self):
        self.receive(4, 4, 22, 21)
        self.archive.settle(3)
        self.assertIsNone(replay.lookup(self.directory, self.history, 1))
        self.receive(2, 4, 12, 11, now=4)
        self.archive.settle(5)
        path, name = replay.lookup(self.directory, self.history, 1)
        with ZipFile(path) as archive:
            self.assertEqual(struct.unpack_from("<I4H", archive.read(name), 0x77), (4, 11, 12, 21, 22))
        completed, expires = self.archive.db.execute("SELECT completed,expires FROM replays").fetchone()
        self.assertEqual(expires - completed, 432000)
        self.archive.purge(expires - 1)
        self.assertTrue(path.exists())
        with self.archive.db:
            self.archive.db.execute("UPDATE replays SET expires=0")
        self.assertIsNone(replay.lookup(self.directory, self.history, 1))
        self.assertTrue(path.exists())
        self.archive.purge(expires)
        self.assertFalse(path.exists())

    def test_empty_end_marker_and_duplicate_delivery(self):
        self.receive(2, 0, 12, 11)
        self.receive(2, 2)
        self.archive.settle(2)
        self.receive(2, 2, 12, 11, now=3)
        self.assertEqual(self.archive.db.execute("SELECT COUNT(*) FROM replays").fetchone()[0], 1)

    def test_conflicting_overlap_is_discarded(self):
        self.receive(2, 0, 12, 11)
        with self.assertRaisesRegex(ValueError, "conflicting"):
            self.receive(2, 2, 12, 13)
        self.archive.settle(4)
        self.assertFalse(self.archive.file(self.identity).exists())

    def test_migrate_uncompressed_recording_and_shorten_expiry(self):
        legacy = self.archive.gzip_file(self.identity)
        content = b"\xd2\x00" + bytes(512)
        legacy.write_bytes(gzip.compress(content))
        completed = int(time.time())
        with self.archive.db:
            self.archive.db.execute("INSERT INTO replays VALUES(?,?,?,?)",
                                    (self.identity, completed, completed + 604800, len(content)))
        self.archive.migrate(completed)
        path, name = replay.lookup(self.directory, self.history, 1)
        self.assertFalse(legacy.exists())
        with ZipFile(path) as archive:
            self.assertEqual(archive.read(name), content)
            self.assertEqual(self.archive.db.execute("SELECT expires,bytes FROM replays").fetchone(),
                             (completed + 432000, archive.getinfo(name).compress_size))

    def test_same_session_shares_zip_and_expires_games_separately(self):
        self.receive(2, 2, 12, 11)
        self.archive.settle(2)
        first = self.identity
        self.identity = replay.ID.pack(12, 34, 56, 79)
        self.receive(2, 2, 22, 21, now=3)
        self.archive.settle(4)
        path = self.archive.file(first)
        self.assertEqual(path, self.archive.file(self.identity))
        with ZipFile(path) as archive:
            self.assertEqual(archive.namelist(), ["game-000078.rep", "game-000079.rep"])
        with self.archive.db:
            self.archive.db.execute("UPDATE replays SET expires=0 WHERE identity=?", (first,))
        self.archive.purge(int(time.time()))
        with ZipFile(path) as archive:
            self.assertEqual(archive.namelist(), ["game-000079.rep"])
            self.assertEqual(struct.unpack_from("<I2H", archive.read("game-000079.rep"), 0x77),
                             (2, 21, 22))

    @unittest.skipUnless(os.environ.get("SOKU_NATIVE_CORE"), "compiled Linux core required")
    def test_live_core_exports_playable_layout(self):
        ipc = self.directory / "core.sock"
        replay_ipc = self.directory / "record.sock"
        output = self.directory / "recordings"
        first = free_udp_range(5)
        game = NativeGame(free_udp_range(2), "Host", "Client")
        self.addCleanup(game.close)
        seed = zlib.compress(struct.pack("<IIBB2H", 2, 0, game.match_id, 2, 12, 11))
        game.fixture = {"match": game.match().hex(), "replays": [
            {"first": 0, "end": 2, "data": (b"\r\t" + bytes((len(seed),)) + seed).hex()},
        ]}

        def launch(command):
            process = subprocess.Popen(command)
            self.addCleanup(process.wait, 5)
            self.addCleanup(process.terminate)
            return process

        def wait_for(check):
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                result = check()
                if result:
                    return result
                time.sleep(.025)
            self.fail("condition timed out")

        launch([sys.executable, str(SERVER / "spectator_replay_archive.py"), "--directory", str(output),
                "serve", "--ipc", str(replay_ipc), "--min-free-mib", "0",
                "--review-db", str(self.review_database())])
        wait_for(replay_ipc.is_socket)
        launch([os.environ["SOKU_NATIVE_CORE"], "--ipc", str(ipc), "--bind", "127.0.0.1",
                "--first-port", str(first), "--last-port", str(first + 4),
                "--replay-ipc", str(replay_ipc), "--allow-private-targets"])
        wait_for(ipc.is_socket)
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as conn:
            conn.connect(str(ipc))
            conn.sendall(b"\x01\x01\x00" + struct.pack("<QB", 1, 1) + GUID + b"\x01" +
                         control.endpoint("127.0.0.1", game.port))
            self.assertEqual(conn.recv(4096)[0], 0)
        peer = wait_for(lambda: next(iter(game.peers), None))
        game.sock.sendto(game.match(), peer)
        payload = zlib.compress(struct.pack("<IIBB2H", 4, 4, game.match_id, 2, 22, 21))
        game.sock.sendto(b"\r\t" + bytes((len(payload),)) + payload, peer)
        path = wait_for(lambda: next(output.glob("*.zip"), None))
        with ZipFile(path) as archive:
            self.assertEqual(archive.namelist(), ["game-000001.rep"])
            self.assertEqual(struct.unpack_from("<I4H", archive.read("game-000001.rep"), 0x77),
                             (4, 11, 12, 21, 22))


if __name__ == "__main__":
    unittest.main()
