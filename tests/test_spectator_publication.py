import json
import socket
import sqlite3
import sys
import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import MagicMock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "src/Server"))
import spectator_native_control as control
import spectator_publisher as publisher
from spectator_publication import PublicationStore


class PublicationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = str(Path(self.temp.name) / "state.sqlite3")
        self.store = PublicationStore(self.path)
        self.addCleanup(self.store.db.close)

    def hub(self):
        hub = control.NativeHub("unused", "127.0.0.1", "43.136.23.115", 0, 0, 5000, 5010,
                                publish_konni_url="https://example.invalid/games", verify_spectating=True)
        self.addCleanup(hub.control.close)
        self.addCleanup(hub.selector.close)
        self.addCleanup(hub.publications.db.close)
        return hub

    def ready(self, hub):
        game = dict(publication_key="flow", listed=True, publish_konni=True,
                    discovered=time.monotonic()-10, port=5001, message="Original description", host_name="H", client_name="C",
                    host_country="kr", client_country="jp", host_uid=4350818483437999247, client_uid=7)
        session = SimpleNamespace(available=True, upstream_target=(socket.AF_INET, "8.8.8.8", 10800), success=b"")
        game["session"] = session
        hub.games[1] = game
        return game, session

    def test_metadata_and_identity_survive_restart_and_do_not_consume(self):
        message = "原始描述 " + "a" * 170
        self.store.save_host("8.8.8.8", 10800, dict(message=message))
        ident = self.store.native_id("flow")
        other = PublicationStore(self.path)
        self.addCleanup(other.db.close)
        self.assertEqual(ident, other.native_id("flow"))
        self.assertEqual(message, other.find_host([("8.8.8.8", 10800)])["message"])
        self.assertEqual(message, other.find_host([("8.8.8.8", 10800)])["message"])

    def test_publication_claim_is_shared_and_persistent(self):
        self.assertTrue(self.store.claim("flow", dict(state="submitting")))
        other = PublicationStore(self.path)
        self.addCleanup(other.db.close)
        self.assertFalse(other.claim("flow", dict(state="submitting")))

    def test_registration_lifetime_and_repeat_metadata(self):
        old, new = ("192.0.2.1", 1), ("192.0.2.2", 2)
        with patch.object(time, "time", return_value=100):
            self.store.save_host(*old, {"message": "first"})
        with patch.object(time, "time", return_value=101):
            self.store.save_host(*new, {"message": "second"})
        with patch.object(time, "time", return_value=99):
            self.assertEqual({}, self.store.find_host([old, new]))
        with patch.object(time, "time", return_value=7300):
            self.assertEqual("second", self.store.find_host([old, new])["message"])
        with patch.object(time, "time", return_value=7301):
            self.assertEqual({}, self.store.find_host([old, new]))
        self.store.native_id("flow")
        self.store.remember_flow("flow", {"ranked": True})
        with patch.object(self.store, "put") as put:
            self.store.remember_flow("flow", {"ranked": True})
            put.assert_not_called()

        other = PublicationStore()
        other.close()
        with self.assertRaises(sqlite3.ProgrammingError):
            other.get("flow", "closed")

    def test_wait_for_country_metadata_before_first_submission(self):
        hub = self.hub()
        game, session = self.ready(hub)
        hub.geo_tool = "configured"
        game.pop("host_country")
        with patch.object(publisher.urllib.request, "urlopen") as http:
            self.assertFalse(publisher.publish_next(hub))
            http.assert_not_called()
        self.assertIsNone(hub.publications.get("publish", "flow"))

    @patch.object(publisher.socket, "getaddrinfo", return_value=[])
    def test_client_opt_out_does_not_disable_managed_publication(self, dns):
        hub = self.hub()
        game, session = self.ready(hub)
        game["publish_konni"] = False
        hub._konni_visible_entry = MagicMock(return_value=None)
        response = MagicMock()
        response.__enter__.return_value.read.return_value = b""
        response.__enter__.return_value.getcode.return_value = 200
        with patch.object(publisher.urllib.request, "urlopen", return_value=response) as http:
            self.assertTrue(publisher.publish_next(hub))
            self.assertEqual("PUT", http.call_args[0][0].get_method())
            self.assertEqual("accepted", hub.publications.get("publish", "flow")["state"])
            game["publish_check_after"] = hub._konni_publish_after = 0
            publisher.publish_next(hub)
            self.assertEqual(1, http.call_count)

    def test_unlisted_game_is_not_published(self):
        hub = self.hub()
        game, session = self.ready(hub)
        game["listed"] = False
        with patch.object(publisher.urllib.request, "urlopen") as http:
            self.assertFalse(publisher.publish_next(hub))
            http.assert_not_called()

    @patch.object(publisher.socket, "getaddrinfo", return_value=[])
    def test_konni_limit_counts_pending_and_live_sessions(self, dns):
        hub = self.hub()
        hub.konni_max_sessions = 1
        first, session = self.ready(hub)
        second = dict(first, publication_key="flow-2", port=5004,
                      session=SimpleNamespace(**vars(session)))
        hub.games[2] = second
        hub._konni_visible_entry = MagicMock(return_value=None)
        response = MagicMock()
        response.__enter__.return_value.read.return_value = b""
        response.__enter__.return_value.getcode.return_value = 200
        with patch.object(publisher.urllib.request, "urlopen", return_value=response) as http:
            publisher.publish_next(hub)
            self.assertEqual(1, http.call_count)
            hub._konni_publish_after = 0
            publisher.publish_next(hub)
            self.assertEqual(1, http.call_count)
            self.assertIsNone(hub.publications.get("publish", "flow-2"))
            # Restart the control plane and let the old 60-second window expire.
            restarted = self.hub()
            restarted.publications = hub.publications
            restarted.konni_max_sessions = 1
            restarted.games = hub.games
            restarted._konni_visible_entry = MagicMock(return_value=None)
            record = hub.publications.get("publish", "flow")
            record["time"] -= 120
            hub.publications.put("publish", "flow", record)
            second["publish_check_after"] = hub._konni_publish_after = 0
            publisher.publish_next(restarted)
            self.assertEqual(1, http.call_count)
            session.konni_children = 1
            second["publish_check_after"] = hub._konni_publish_after = 0
            restarted._konni_publish_after = 0
            publisher.publish_next(restarted)
            self.assertEqual(1, http.call_count)
            del restarted.games[1]
            second["publish_check_after"] = restarted._konni_publish_after = 0
            publisher.publish_next(restarted)
            self.assertEqual(2, http.call_count)
            self.assertEqual("accepted", hub.publications.get("publish", "flow-2")["state"])

    def test_import_and_confirmation_share_one_list_request(self):
        hub = self.hub()
        game, session = self.ready(hub)
        hub.konni_url = hub.publish_konni_url
        session.konni_replay_seen = False
        response = MagicMock()
        response.__enter__.return_value.read.return_value = b"[ ]"
        with patch.object(publisher.urllib.request, "urlopen", return_value=response) as http:
            hub._refresh_konni()
            self.assertIsNone(hub._konni_visible_entry(game, session))
            self.assertEqual(1, http.call_count)
        hub._konni_snapshots.clear()
        with patch.object(publisher.urllib.request, "urlopen", side_effect=TimeoutError("offline")) as http:
            with self.assertRaises(TimeoutError):
                hub._refresh_konni()
            with self.assertRaisesRegex(ValueError, "offline"):
                hub._konni_visible_entry(game, session)
            self.assertEqual(1, http.call_count)

    @patch.object(publisher.socket, "getaddrinfo", return_value=[])
    def test_lost_response_and_generation_change_never_reput(self, dns):
        hub = self.hub()
        game, session = self.ready(hub)
        hub._konni_visible_entry = MagicMock(return_value=None)
        with patch.object(publisher.urllib.request, "urlopen", side_effect=TimeoutError("lost response")) as http:
            publisher.publish_next(hub)
            self.assertEqual("unknown", hub.publications.get("publish", "flow")["state"])
            game["publish_check_after"] = hub._konni_publish_after = 0
            game["session"] = SimpleNamespace(**vars(session))
            publisher.publish_next(hub)
            self.assertEqual(1, http.call_count)
            self.assertEqual("Original description", json.loads(http.call_args[0][0].data)["message"])
            payload = json.loads(http.call_args[0][0].data)
            self.assertEqual(("kr", "jp"), (payload["host_country"], payload["client_country"]))
            self.assertEqual((4350818483437999247, 7), (payload["host_uid"], payload["client_uid"]))

    @patch.object(publisher.socket, "getaddrinfo", return_value=[])
    def test_existing_external_message_reused_and_missing_list_not_republished(self, dns):
        hub = self.hub()
        game, session = self.ready(hub)
        hub._konni_visible_entry = MagicMock(return_value=dict(ip="65.108.63.185:50005", message="Swarm"))
        with patch.object(publisher.urllib.request, "urlopen") as http:
            publisher.publish_next(hub)
            hub._konni_visible_entry.assert_called_once_with(game, session, require_message=False)
            self.assertEqual("confirmed", hub.publications.get("publish", "flow")["state"])
            hub._konni_visible_entry.return_value = None
            game["publish_check_after"] = hub._konni_publish_after = 0
            publisher.publish_next(hub)
            http.assert_not_called()

    def test_native_metadata_uses_host_role_and_does_not_generate_relay_text(self):
        hub = self.hub()
        entry = dict(host="8.8.8.8", port=10800, game_id="00"*16, machine=1, generation=1,
                     host_name="H", client_name="C", lobby_name="CN01",
                     spectator_candidates=[dict(host="1.1.1.1", port=10800, role="client")])
        hub.publications.save_host("1.1.1.1", 10800, dict(message="Wrong opponent message"))
        hub.snapshots[6001] = (1, time.monotonic(), [entry])
        hub.sync_games(time.monotonic())
        game = next(iter(hub.games.values()))
        self.assertEqual("[+GR0.6-62FPS] SokuLobbies CN", game["message"])
        hub.publications.save_host("8.8.8.8", 10800, dict(message="原始 message", publish_konni=False))
        hub.sync_games(time.monotonic())
        self.assertEqual("原始 message", game["message"])
        self.assertFalse(game["publish_konni"])

    @patch.object(publisher.socket, "getaddrinfo", return_value=[])
    def test_real_confirmation_adopts_select_scene_with_foreign_message(self, dns):
        hub = self.hub()
        game, session = self.ready(hub)
        success = bytearray(81)
        success[13:45] = b"H".ljust(32, b"\0")
        success[45:77] = b"C".ljust(32, b"\0")
        session.success = bytes(success)
        session.konni_replay_seen = True
        session.konni_replay_endpoints = {"65.108.63.185:50005"}
        response = MagicMock()
        response.__enter__.return_value.read.return_value = json.dumps([
            dict(started=True, spectatable=True, ip="65.108.63.185:50005", host_name="H", client_name="C",
                 host_character="", client_character="", host_country="cn", client_country="cn", message="Swarm")]).encode()
        with patch.object(publisher.urllib.request, "urlopen", return_value=response) as http:
            publisher.publish_next(hub)
            self.assertEqual(["GET"], [call[0][0].get_method() for call in http.call_args_list])
            self.assertEqual("confirmed", hub.publications.get("publish", "flow")["state"])


if __name__ == "__main__":
    unittest.main()
