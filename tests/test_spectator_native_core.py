"""Linux integration tests against a compiled C++ core; no public PUTs.

SOKU_NATIVE_CORE=/path/SokuSpectatorCore python3 -m unittest discover -s tests -p test_spectator_native_core.py
"""
import concurrent.futures
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "src/Server"))
import spectator_native_control as control
from spectator_live_lab import NativeGame, GUID, SR_GUID, watch
from test_spectator_hub import free_udp_range, free_udp_port


@unittest.skipUnless(sys.platform.startswith("linux") and os.environ.get("SOKU_NATIVE_CORE"), "compiled Linux core required")
class NativeCoreTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="soku-native-test-")
        self.addCleanup(self.temp.cleanup)
        self.ipc = self.temp.name + "/core.sock"
        self.first = free_udp_range(40)
        self.log = tempfile.TemporaryFile()
        self.addCleanup(self.log.close)
        self.process = subprocess.Popen([os.environ["SOKU_NATIVE_CORE"], "--ipc", self.ipc,
            "--public-ip", "127.0.0.1", "--bind", "127.0.0.1", "--first-port", str(self.first),
            "--last-port", str(self.first + 39), "--allow-private-targets"], stdout=self.log, stderr=self.log)
        self.addCleanup(self.stop_process, self.process)
        self.wait(lambda: Path(self.ipc).exists())
        self.native = NativeGame(free_udp_range(2), "SLTESTNativeH", "SLTESTNativeC")
        self.addCleanup(self.native.close)

    def stop_process(self, process):
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(3)
        self.log.seek(0)
        output = self.log.read().decode("utf-8", "replace")
        self.assertNotIn("ERROR: AddressSanitizer", output)
        self.assertNotIn("ERROR: LeakSanitizer", output)
        self.assertNotIn("runtime error:", output)
        self.assertEqual(0, process.returncode, output)

    def wait(self, predicate, timeout=5):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            value = predicate()
            if value:
                return value
            if self.process.poll() is not None:
                self.log.seek(0)
                self.fail("core exited: " + self.log.read().decode("utf-8", "replace"))
            time.sleep(.025)
        self.fail("condition timed out")

    def rpc(self, data, error=False):
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as conn:
            conn.settimeout(1)
            conn.connect(self.ipc)
            conn.sendall(data)
            reply = conn.recv(131072)
        self.assertTrue(reply)
        self.assertEqual(1 if error else 0, reply[0], reply)
        return reply[1:]

    def snapshot(self, identifiers=(1,), target=None, allowed=True):
        target = target or ("127.0.0.1", self.native.port)
        return self.rpc(b"\x01" + struct.pack("<H", len(identifiers)) + b"".join(
            struct.pack("<QB", identifier, allowed) + GUID + b"\x01" + control.endpoint(*target)
            for identifier in identifiers))

    def status(self):
        reader = control.Reader(self.rpc(b"\x02"))
        result = {}
        for _ in range(reader.number(2)):
            identifier, port, flags = reader.number(8), reader.number(2), reader.number(1)
            chars = (reader.number(1), reader.number(1))
            scores = (reader.number(2), reader.number(2))
            frame, match, generation = reader.number(4), reader.number(1), reader.number(8)
            success, parent = reader.take(reader.number(2)), reader.endpoint()
            children, konni = reader.number(1), reader.number(1)
            peers = [reader.endpoint() for _ in range(reader.number(2))]
            result[identifier] = dict(port=port, flags=flags, chars=chars, scores=scores, frame=frame,
                match=match, generation=generation, success=success, parent=parent, children=children,
                konni=konni, peers=peers)
        stats = [reader.number(8) for _ in range(5)]
        self.assertEqual(reader.offset, len(reader.data))
        return result, stats

    def ready(self, identifier=1):
        return self.wait(lambda: next((game for ident, game in self.status()[0].items()
                                      if ident == identifier and game["flags"] & 1), None))

    def test_cli_rejects_invalid_configuration_and_keeps_live_socket(self):
        executable = os.environ["SOKU_NATIVE_CORE"]
        for args, message in (
            ([], "usage: --ipc"),
            (["--ipc"], "missing argument"),
            (["--unknown", "value"], "unknown argument"),
            (["--ipc", self.ipc, "--first-port", "65536"], "usage: --ipc"),
            (["--ipc", self.ipc, "--first-port", "6000", "--last-port", "5999"], "invalid ports"),
            (["--ipc", self.ipc, "--public-ip", "::1"], "public IP must be IPv4"),
            (["--ipc", self.ipc], "IPC bind"),
        ):
            with self.subTest(args=args):
                result = subprocess.run([executable, *args], capture_output=True, text=True, timeout=3)
                self.assertEqual(1, result.returncode, result.stderr)
                self.assertIn(message, result.stderr)
        self.assertTrue(Path(self.ipc).is_socket())
        self.assertEqual({}, self.status()[0])

    def test_real_replay_concurrent_watchers_and_reentry(self):
        self.snapshot()
        game = self.ready()
        self.assertEqual((0, 15), game["chars"])
        endpoint = ("127.0.0.1", game["port"])
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            results = list(pool.map(lambda _: watch(endpoint, GUID, "127.0.0.1", duration=1), range(2)))
        self.assertTrue(all(result["replays"] >= 2 for result in results))
        result = watch(endpoint, GUID, "127.0.0.1", duration=1)
        self.assertGreaterEqual(result["replays"], 2)
        self.wait(lambda: self.status()[0][1]["children"] == 0)
        self.assertGreater(self.status()[1][0], 10)
        self.assertEqual(1, len(self.native.peers))  # all spectators share one upstream

    def test_archive_ack_retransmit_rematch_and_removed_session(self):
        from spectator_archive import Archive
        self.snapshot()
        self.ready()
        archive = Archive(self.temp.name + '/history.sqlite3')
        self.addCleanup(archive.db.close)
        def fetch():
            boot, seq = archive.cursor()
            return b'\0' + self.rpc(b'\x04' + struct.pack('<QQ', boot, seq))
        first = fetch()
        self.assertEqual(1, archive.ingest(first, {}))
        archive.ingest(first, {})  # lost ACK/control restart
        self.assertEqual(1, archive.db.execute('SELECT count(*) FROM matches').fetchone()[0])
        self.assertEqual(('SLTESTNativeH', 'SLTESTNativeC', 1), archive.db.execute('SELECT host_profile,client_profile,complete FROM matches').fetchone())
        self.assertEqual(0, archive.ingest(fetch(), {}))
        self.native.match_id = 2
        self.wait(lambda: self.status()[0][1]['match'] == 2)
        self.wait(lambda: self.status()[0][1]['frame'] > 0)
        self.wait(lambda: archive.ingest(fetch(), {}) == 1)
        self.assertEqual(2, archive.db.execute('SELECT count(*) FROM matches').fetchone()[0])
        self.snapshot(identifiers=())
        self.assertEqual(0, archive.ingest(fetch(), {}))

    def test_ipv6map_handoff_keeps_public_ipv4_viewer(self):
        native = NativeGame(free_udp_range(2), "V6Host", "V6Client", ipv6_parent=True)
        try:
            self.snapshot(target=("127.0.0.1", native.port))
            game = self.ready()
            self.assertEqual(socket.AF_INET6, game["parent"][0])
            self.assertGreaterEqual(watch(("127.0.0.1", game["port"]), GUID, "127.0.0.1", duration=1)["replays"], 2)
        finally:
            native.close()

    def test_konni_two_hop_and_legacy_guid(self):
        self.rpc(b"\x03\x01" + control.endpoint("127.0.0.1", 1) + b"\x00")
        self.snapshot()
        game = self.ready()
        result = watch(("127.0.0.1", game["port"]), SR_GUID, "127.0.0.1", duration=1)
        self.assertGreaterEqual(result["replays"], 2)
        self.assertTrue(self.status()[0][1]["peers"])

    def test_rejected_ipc_is_transactional_and_game_can_be_removed(self):
        self.snapshot()
        generation = self.ready()["generation"]
        self.rpc(b"\x01\x01\x00", error=True)
        self.rpc(b"\x01\x01\x00" + struct.pack("<QB", 2, 1) + GUID + b"\x01" + control.endpoint("224.0.0.1", 1234), error=True)
        self.assertEqual(generation, self.status()[0][1]["generation"])
        self.snapshot(identifiers=())
        self.assertEqual({}, self.status()[0])
        self.wait(lambda: not self.native.peers)

    def test_rematch_scores_and_select_retains_verified_session(self):
        self.snapshot()
        game = self.ready()
        generation = game["generation"]
        self.native.match_id = 2
        self.native.characters = (5, 19)
        game = self.wait(lambda: next((g for g in self.status()[0].values() if g["chars"] == (5, 19)), None))
        self.assertEqual(generation, game["generation"])
        self.assertTrue(game["flags"] & 1)
        for peer in list(self.native.peers):
            self.native.sock.sendto(b"\x21" + struct.pack("<HH", 3, 1), peer)
        self.wait(lambda: self.status()[0][1]["scores"] == (3, 1))

    def test_late_backup_address_does_not_restart_established_session(self):
        self.snapshot()
        generation = self.ready()["generation"]
        self.rpc(b"\x01\x01\x00" + struct.pack("<QB", 1, 1) + GUID + b"\x02" +
                 control.endpoint("127.0.0.1", self.native.port) + control.endpoint("::1", self.native.port+1))
        self.assertEqual(generation, self.status()[0][1]["generation"])
        self.assertTrue(self.status()[0][1]["flags"] & 1)

    def test_root_and_leaf_reject_unrelated_guids_and_oversized_packets(self):
        self.snapshot()
        game = self.ready()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as viewer:
            viewer.settimeout(.1)
            root = ("127.0.0.1", game["port"])
            from spectator_live_lab import sockaddr, address
            viewer.sendto(b"\x01" + sockaddr(root) * 2 + bytes(4), root)
            packet, _ = viewer.recvfrom(2048)
            leaf = address(packet[5:21])
            viewer.sendto(b"\x05" + bytes(16) + bytes(4) + b"\x28\x00" + bytes(42), leaf)
            with self.assertRaises(socket.timeout):
                viewer.recvfrom(2048)
            viewer.sendto(bytes(2048), root)
        self.wait(lambda: self.status()[1][2] > 0)
        self.assertTrue(self.status()[0][1]["flags"] & 1)

    def test_control_plane_snapshot_and_http_schema(self):
        hub = control.NativeHub(self.ipc, "127.0.0.1", "127.0.0.1", 0, free_udp_port(), self.first, self.first+39,
                                allow_private_targets=True, verify_spectating=True)
        try:
            entry = dict(machine=1, generation=1, host="127.0.0.1", port=self.native.port,
                         host_name="LobbyH", client_name="LobbyC", game_id=GUID.hex(),
                         host_uid=4350818483437999247, client_uid=0)
            hub.snapshots[6011] = (1, time.monotonic(), [entry])
            hub.cleanup(time.monotonic())
            game, = hub.games.values()
            self.assertEqual((4350818483437999247, 0), (game["host_uid"], game["client_uid"]))
            self.ready()
            hub._next_native = 0
            hub.tick_sessions(time.monotonic())
            visible, = hub.list_games()
            self.assertEqual("LobbyH", visible["host_name"])
            self.assertEqual("sanae", visible["client_character"])
            self.assertIn("score_available", visible)
            self.assertNotIn("host_uid", visible)
            self.assertNotIn("client_uid", visible)
            self.assertFalse(hub.native_stats["rx_packets"] == 0)
            hub.snapshots[6011] = (1, time.monotonic(), [dict(entry, spectating_allowed=False)])
            hub._next_sync = hub._next_native = 0
            hub.cleanup(time.monotonic())
            self.assertEqual([], hub.list_games())
        finally:
            hub.control.close()
            hub.selector.close()

    def test_control_restart_adopts_same_native_session_and_message(self):
        path = str(Path(self.temp.name) / "publisher.sqlite3")
        args = (self.ipc, "127.0.0.1", "127.0.0.1", 0, 0, self.first, self.first+39)
        hub = control.NativeHub(*args, state_file=path, allow_private_targets=True, verify_spectating=True)
        entry = dict(machine=1, generation=1, host="127.0.0.1", port=self.native.port,
                     host_name="LobbyH", client_name="LobbyC", game_id=GUID.hex())
        try:
            hub.publications.save_host("127.0.0.1", self.native.port, dict(message="original preserved"))
            hub.snapshots[6011] = (1, time.monotonic(), [entry])
            hub.cleanup(time.monotonic())
            original = self.ready()
        finally:
            hub.control.close(); hub.selector.close(); hub.publications.close()
        resumed = control.NativeHub(*args, state_file=path, allow_private_targets=True, verify_spectating=True)
        try:
            resumed.snapshots[6011] = (1, time.monotonic(), [entry])
            resumed.cleanup(time.monotonic())
            self.assertEqual(original["generation"], self.status()[0][1]["generation"])
            # Advance only the recovery gate, not the core clock or transport.
            resumed._recover_until = resumed._next_native = resumed._next_sync = 0
            resumed.cleanup(time.monotonic())
            self.assertEqual(original["generation"], self.status()[0][1]["generation"])
            game = next(iter(resumed.games.values()))
            self.assertEqual("original preserved", game["message"])
            self.assertEqual(original["port"], game["port"])
        finally:
            resumed.control.close(); resumed.selector.close(); resumed.publications.close()

    def test_discovery_loss_keeps_existing_viewer_but_hides_listing(self):
        hub = control.NativeHub(self.ipc, "127.0.0.1", "127.0.0.1", 0, free_udp_port(), self.first, self.first+39,
                                allow_private_targets=True, verify_spectating=True)
        try:
            entry = dict(machine=1, generation=1, host="127.0.0.1", port=self.native.port,
                         host_name="LobbyH", client_name="LobbyC", game_id=GUID.hex())
            hub.snapshots[6011] = (1, time.monotonic(), [entry])
            hub.cleanup(time.monotonic())
            game = self.ready()
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                viewer = pool.submit(watch, ("127.0.0.1", game["port"]), GUID, "127.0.0.1", 2)
                self.wait(lambda: self.status()[0][1]["children"] == 1)
                hub._next_native = 0
                hub.tick_sessions(time.monotonic())
                hub.snapshots.clear()
                hub._next_sync = hub._next_native = 0
                hub.cleanup(time.monotonic())
                self.assertEqual([], hub.list_games())
                self.assertEqual(1, len(hub.games))
                self.assertGreaterEqual(viewer.result()["replays"], 2)
            self.wait(lambda: self.status()[0][1]["children"] == 0)
            hub._next_native = 0
            hub.tick_sessions(time.monotonic())
            hub._next_native = hub._next_sync = 0
            hub.cleanup(time.monotonic())
            self.assertEqual({}, self.status()[0])
        finally:
            hub.control.close()
            hub.selector.close()


if __name__ == "__main__":
    unittest.main()
