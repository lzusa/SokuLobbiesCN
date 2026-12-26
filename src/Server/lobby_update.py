#!/usr/bin/env python3
"""Linux lobby supervisor. Only the local console can request a handoff."""
import hashlib
import os
from pathlib import Path
import select
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time


def stage(path):
    # Pin the exact contents checked, even if next is replaced later.
    versions = Path("versions")
    versions.mkdir(mode=0o700, exist_ok=True)
    for entry in (Path("."), versions, path):
        info = entry.lstat()
        if info.st_uid != os.geteuid() or info.st_mode & 0o022 or entry.is_symlink():
            raise PermissionError(f"untrusted path: {entry}")
    if not path.is_file():
        raise ValueError("expected regular executable")
    data = path.read_bytes()
    if not data.startswith(b"\x7fELF"):
        raise ValueError("expected Linux executable")
    dest = versions / hashlib.sha256(data).hexdigest()
    with tempfile.NamedTemporaryFile(dir=versions, delete=False) as out:
        out.write(data)
        os.fchmod(out.fileno(), 0o500)
    os.replace(out.name, dest)
    return dest


class Worker:
    def __init__(self, path, listener, udp, args):
        self.path = path
        self.ctrl, peer = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.ctrl.settimeout(3)
        with peer:
            fds = (peer.fileno(), listener.fileno(), udp.fileno())
            env = dict(os.environ, SOKU_HANDOFF_FD=str(fds[0]),
                       SOKU_LISTEN_FD=str(fds[1]), SOKU_UDP_FD=str(fds[2]))
            self.process = subprocess.Popen([path, *args], env=env, stdin=subprocess.PIPE,
                                            pass_fds=fds, start_new_session=True)
        try:
            self.abi = self.receive()
            if not self.abi.startswith(b"READY "):
                raise RuntimeError("missing startup handshake")
        except BaseException:
            self.stop()
            raise

    def stop(self):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()
        self.ctrl.close()
        self.process.stdin.close()

    def receive(self, expected=None):
        msg = self.ctrl.recv(512)
        if not msg or (expected and msg != expected):
            raise RuntimeError(f"worker response {msg!r}, expected {expected!r}")
        return msg

    def ask(self, cmd, expected=None):
        self.ctrl.sendall(cmd)
        return self.receive(expected)

    def transfer(self, other, safe):
        for _ in range(24):
            self.ctrl.sendall(b"SAFE" if safe else b"FREEZE")
            # The live worker may be draining the state queue. Do not abandon
            # a pending FREEZE on timeout and leave it waiting for a decision.
            self.ctrl.settimeout(None)
            try:
                msg, handles, flags, _ = socket.recv_fds(self.ctrl, 64, 250)
            finally:
                self.ctrl.settimeout(3)
            if msg == b"BUSY":
                time.sleep(0.025)
                continue
            if msg != b"SNAP":
                raise RuntimeError("snapshot unavailable")
            try:
                if flags & socket.MSG_CTRUNC or not handles:
                    raise RuntimeError("incomplete snapshot")
                socket.send_fds(other.ctrl, [b"RESTORE"], handles)
                other.receive(b"LOADED")
                other.ctrl.sendall(b"GO")
            except BaseException:
                other.stop()
                self.ask(b"RESUME", b"RESUMED")
                raise
            finally:
                for fd in handles:
                    os.close(fd)
            # GO is irreversible. Never replay the old snapshot after new I/O.
            return True
        return False


def run(args):
    host = "127.0.0.1" if "SOKU_LOCAL_TEST" in os.environ else "0.0.0.0"
    addr = (host, int(args[0]))
    listener = socket.socket()
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(addr)
    listener.listen(4096)
    udp = socket.socket(type=socket.SOCK_DGRAM)
    udp.bind(addr)
    listener.setblocking(False)
    udp.setblocking(False)

    def spawn(path):
        return Worker(path, listener, udp, args)

    current = spawn(stage(Path("server")))
    previous = None
    pending = None
    checked = None

    def log(line):
        print("[update]", line, flush=True)

    def active():
        log(f"active pid={current.process.pid} version={current.path.name[:12]}")

    def update(mode):
        nonlocal current, previous, pending, checked
        path = previous if mode == "rollback" else checked if mode == "safe" else stage(Path("next"))
        if not path:
            raise ValueError("no previous version")
        candidate = spawn(path)
        try:
            if candidate.abi != current.abi:
                raise ValueError("incompatible handoff schema or protocol")
            if mode in ("check", "schedule"):
                if mode == "schedule":
                    checked = path
                log("compatible " + path.name[:12])
                return
            start = time.monotonic()
            if not current.transfer(candidate, mode == "safe"):
                log("busy, current worker retained")
                return
            old, current = current, candidate
            previous = old.path
            pending = None
            try:
                current.receive(b"ACTIVE")
            finally:
                old.stop()
            log(f"handoff {(time.monotonic()-start)*1000:.1f} ms")
            active()
        finally:
            if candidate is not current:
                candidate.stop()

    try:
        current.ask(b"GO", b"ACTIVE")
        active()
        while current.process.poll() is None:
            try:
                if pending and time.monotonic() >= pending:
                    pending = time.monotonic() + 3
                    if b"protected=0" in current.ask(b"STATUS"):
                        update("safe")
                if not select.select([sys.stdin], [], [], 0.25)[0]:
                    continue
                line = sys.stdin.readline()
                if not line:
                    break
                cmd = line.strip()
                if cmd == "/reload":
                    log(current.ask(b"RELOAD").decode())
                elif cmd == "/update status":
                    active()
                    log(current.ask(b"STATUS").decode() + f" waiting={int(bool(pending))}")
                elif cmd == "/update cancel":
                    pending = None
                    log("cancelled")
                elif cmd == "/update safe":
                    update("schedule")
                    pending = time.monotonic()
                    log("waiting for idle")
                elif cmd in ("/update check", "/update start", "/update rollback"):
                    update(cmd.split()[1])
                elif cmd.startswith("/update"):
                    log("check | status | start | safe | cancel | rollback")
                else:
                    current.process.stdin.write(line.encode())
                    current.process.stdin.flush()
            except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as exc:
                pending = None
                log(f"error: {exc}")
    finally:
        if current.process.poll() is None:
            current.process.send_signal(signal.SIGINT)
            current.process.stdin.close()
            try:
                current.process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                current.stop()


if __name__ == "__main__":
    os.umask(0o077)
    try:
        run(sys.argv[1:])
    except KeyboardInterrupt:
        pass
