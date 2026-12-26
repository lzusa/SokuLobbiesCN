"""Run with Python 3.9+ on Linux: python3 tests/test_lobby_update.py path/to/server"""
import contextlib
import os
import re
from pathlib import Path
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

launcher = Path(__file__).resolve().parents[1] / "src/Server/lobby_update.py"


def exercise(server, root, stack):
    for filename in ("server", "next"):
        shutil.copyfile(server, root / filename)
    with socket.socket() as port:
        port.bind(("127.0.0.1", 0))
        addr = port.getsockname()
    # Fail the first descriptor transfer after the old process has frozen.
    # The production supervisor has no test commands or failure injection.
    harness = """
import runpy, socket, sys
send = socket.send_fds
def fail_once(*args):
    socket.send_fds = send
    raise OSError('simulated restore failure')
socket.send_fds = fail_once
sys.argv.pop(0)
runpy.run_path(sys.argv[0], run_name='__main__')
"""
    env = os.environ.copy()
    env.pop("SOKU_LOBBY_LAYOUT", None)
    proc = subprocess.Popen([sys.executable, "-B", "-c", harness, str(launcher), str(addr[1]), "12", "[TEST]"],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0, cwd=root,
                            env=dict(env, HOME=str(root), SOKU_LOCAL_TEST="1"))

    def finish():
        proc.stdin.close()
        proc.wait(timeout=8)

    stack.callback(finish)

    def expect(needle, command=None):
        if command:
            proc.stdin.write((command + "\n").encode())
        deadline = time.monotonic() + 6
        while select.select([proc.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
            line = proc.stdout.readline().decode(errors="replace").strip()
            if not line and proc.poll() is not None:
                break
            if "[update]" in line:
                print(line, flush=True)
                if needle in line:
                    return line
                assert "error:" not in line, line
        raise AssertionError(needle)

    def connect():
        return stack.enter_context(socket.create_connection(addr, timeout=3))

    def exact(s, count):
        result = b""
        while len(result) < count:
            chunk = s.recv(count - len(result))
            assert chunk
            result += chunk
        assert len(result) == count
        return result

    def hello():
        packet = bytearray(502)
        struct.pack_into("<BI", packet, 0, 0, 0x10000 + 19)
        packet[97:102] = b"Guest"
        packet[285] = 0x42
        return packet

    def join():
        s = connect()
        s.sendall(hello())
        assert exact(s, 1) == b"\x01"
        # OLLEH contains ID and two fixed-width names before the layout.
        assert struct.unpack_from("<I", exact(s, 104), 100)[0] == 1
        return s

    def match():
        time.sleep(.12)
        line = expect("protected=", "/update status")
        assert "games=1 spectators=1 exempt=2 players=3" in line and "protected=1" in line

    expect("active pid=")
    expect("compatible", "/update check")
    tracker = connect()
    a, b, c = join(), join(), join()
    seat = struct.pack("<BI", 7, 1)
    a.sendall(seat)
    time.sleep(.08)
    b.sendall(seat)
    time.sleep(.08)
    a.sendall(struct.pack("<BB16sH46sH", 8, 0, b"127.0.0.1", 10800, b"", 0))
    time.sleep(.08)
    c.sendall(seat)
    match()
    expect("waiting for idle", "/update safe")
    expect("waiting=1", "/update status")
    expect("cancelled", "/update cancel")
    (root / "next").write_bytes(b"invalid")
    expect("error:", "/update start")
    match()
    shutil.copyfile(server, root / "next")
    expect("simulated restore failure", "/update start")
    match()
    tracker.sendall(bytes([9]))
    assert exact(tracker, 36)[34] == 3
    for msg in (b"/__netudp", b"/__netcap"):
        a.sendall(struct.pack("<Bii1240s", 12, 0, 0, msg))
    wire = b""
    while not (offer := re.search(b"U([a-f0-9]{32})", wire)):
        chunk = a.recv(32768)
        assert chunk
        wire += chunk
    token = offer[1]
    udp = stack.enter_context(socket.socket(type=socket.SOCK_DGRAM))
    udp.settimeout(2.5)
    udp.sendto(b"R" + token, addr)

    def probe():
        data, peer = udp.recvfrom(128)
        assert peer == addr and data.startswith(b"D" + token)
        udp.sendto(b"E" + data[1:], addr)

    probe()
    for mode in ("start", "rollback"):
        # A split handshake must survive on the original TCP stream as well.
        partial = connect()
        request = hello()
        partial.sendall(request[:45])
        time.sleep(.05)
        expect("active pid=", "/update " + mode)
        partial.sendall(request[45:])
        assert exact(partial, 1) == b"\x01"
        partial.close()
        time.sleep(.15)
        tracker.sendall(bytes([9]))
        assert exact(tracker, 36)[34] == 3
        match()
        probe()
    c.sendall(struct.pack("<BI", 14, 0))
    time.sleep(.1)
    expect("games=1 spectators=0 exempt=2", "/update status")
    c.sendall(seat)
    match()
    expect("RELOADED", "/reload")
    a.sendall(struct.pack("<BI", 14, 0))
    time.sleep(.1)
    expect("games=0", "/update status")
    print("PASS live handoff, rollback, UDP, partial handshake and match continuity")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        exercise(Path(sys.argv[1]).resolve(), Path(tmp), stack)
