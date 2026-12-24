import runpy
import socket
import sqlite3
import struct
import sys
from contextlib import closing
from email import message_from_string
from tempfile import TemporaryDirectory
from pathlib import Path
from types import SimpleNamespace

import pytest


SOURCE = Path(__file__).resolve().parents[1] / "src"
sys.path.insert(0, str(SOURCE / "Server"))
sys.path.insert(0, str(SOURCE / "SpectatorSocksMod"))

import checkrep_local
import spectator_archive
import spectator_native_control as native
from spectator_publication import PublicationStore
import udp_relay_server as relay


@pytest.mark.parametrize("payload", [b"", b"a\x00b", b"x" * relay.MAX_PAYLOAD])
def test_relay_frame_round_trip(payload):
    endpoint = ("192.0.2.1", 65535)
    frame = relay.make_frame(relay.OUTBOUND, 0xFFFFFFFF, endpoint, payload)
    assert relay.parse_frame(frame) == (0xFFFFFFFF, endpoint, payload)


def test_relay_frame_boundaries():
    endpoint = ("127.0.0.1", 1234)
    frame = relay.make_frame(relay.OUTBOUND, 1, endpoint, b"abc")
    for truncated in range(len(frame)):
        assert relay.parse_frame(frame[:truncated]) is None
    assert relay.parse_frame(frame + b"x") is None
    assert relay.parse_frame(relay.make_frame(relay.OUTBOUND, 1, endpoint, b"x" * (relay.MAX_PAYLOAD + 1))) is None


@pytest.mark.parametrize(("address", "family"), [
    ("192.0.2.1", socket.AF_INET), ("2001:db8::1", socket.AF_INET6),
])
def test_native_endpoint_field_width_and_cursor(address, family):
    encoded = native.endpoint(address, 65535)
    assert len(encoded) == 19
    reader = native.Reader(encoded + b"\x03\x02\x01")
    assert reader.endpoint() == (family, address, 65535)
    assert reader.number(3) == 0x010203
    with pytest.raises(ValueError, match="truncated"):
        reader.take(1)
    assert reader.offset == 22


def test_native_status_refresh_and_recovery(monkeypatch):
    hub = native.NativeHub.__new__(native.NativeHub)
    hub.publications = SimpleNamespace(put=lambda *args: None)
    hub._next_native = hub._next_sync = hub._recover_until = hub._next_stats = 0
    hub._native_config = hub._native_error = hub.map_relay = None
    hub.konni_probe_ips = set()
    target = (socket.AF_INET, "192.0.2.10", 10800)
    game = dict(native_id=7, target=target, candidate_targets=[], listed=True,
                session=None, game_id=bytes(16), konni_old=True)
    hub.games = {"match": game}
    upstream = native.endpoint("2001:db8::1", 9000)
    peer = native.endpoint("192.0.2.11", 9001)
    stats = struct.pack("<5Q", 5, 4, 3, 2, 1)
    record = struct.pack("<QHBBBHHIBQH", 7, 6000, 5, 0, 255, 2, 65535, 123, 1, 12, 1)
    response = struct.pack("<H", 1) + record + b"A" + upstream + struct.pack("<BBH", 3, 1, 1) + peer + stats
    calls = []
    responses = iter([response, response + b"extra", response])

    def rpc(packet):
        calls.append(packet)
        return b"" if packet[0] == 3 else next(responses)

    monkeypatch.setattr(hub, "rpc", rpc)
    hub.tick_sessions(10)
    assert [packet[0] for packet in calls] == [3, 1]
    assert game["port"] == 6000 and game["host_score"] == 2 and game["client_score"] is None
    assert game["client_character"] == "" and "konni_old" not in game
    session = game["session"]
    assert session.registration_id == "12" and session.success == b"A"
    assert session.state == "watch" and session.available
    assert len(session.children) == 2 and session.konni_replay_endpoints == {"192.0.2.11:9001"}
    assert hub.native_stats["rx_packets"] == 5

    hub.tick_sessions(10.1)
    assert len(calls) == 2
    hub.tick_sessions(10.5)
    assert calls[-1] == b"\x02"
    assert not session.available and hub._native_error == "trailing native response"
    hub.tick_sessions(11)
    assert [packet[0] for packet in calls[-2:]] == [3, 1]
    assert hub._native_error is None and session.available
    session.close()
    assert not game["listed"] and not game["native_allowed"] and session.state == "closed"


def test_relay_routes_reply_to_matching_client_and_expires(monkeypatch):
    dante = ("192.0.2.1", 3000)
    destination = ("192.0.2.2", 4000)
    events = iter([
        (0, b"unmatched", destination),
        (1, relay.make_frame(relay.OUTBOUND, 7, destination, b"request"), dante),
        (2, b"reply", destination),
        (3, b"alternate port", (destination[0], 4001)),
        (4, b"alternate IP", ("192.0.2.3", 4000)),
        (91, b"after expiration", destination),
    ])
    current = [next(events)]
    sent = []

    class EndOfInput(Exception):
        pass

    class DatagramSocket:
        def setsockopt(self, *args):
            pass

        def bind(self, endpoint):
            assert endpoint == ("192.0.2.4", 5000)

        def settimeout(self, seconds):
            assert seconds == 1

        def recvfrom(self, capacity):
            event = current[0]
            if event is None:
                raise EndOfInput
            current[0] = next(events, None)
            return event[1:]

        def sendto(self, payload, endpoint):
            sent.append((payload, endpoint))

    monkeypatch.setattr(relay.socket, "socket", lambda *args: DatagramSocket())
    monkeypatch.setattr(relay.time, "monotonic", lambda: current[0][0] if current[0] else 92)
    with pytest.raises(EndOfInput):
        relay.run("192.0.2.4", dante[0], 5000)
    assert sent == [
        (b"request", destination),
        (relay.make_frame(relay.INBOUND, 7, destination, b"reply"), dante),
        (relay.make_frame(relay.INBOUND, 7, (destination[0], 4001), b"alternate port"), dante),
        (relay.make_frame(relay.INBOUND, 7, ("192.0.2.3", 4000), b"alternate IP"), dante),
    ]


def test_deck_scan_batch_cursor_and_idempotence():
    with closing(sqlite3.connect(":memory:")) as db:
        db.executescript("""
            CREATE TABLE deck_monitor(id INTEGER PRIMARY KEY, last_id INTEGER);
            CREATE TABLE deck_alerts(key TEXT PRIMARY KEY, body TEXT);
            CREATE TABLE matches(id INTEGER PRIMARY KEY, lobby, host_profile, client_profile,
                host_character, client_character, host_sorted, client_sorted, complete);
        """)
        db.executemany(
            "INSERT INTO matches VALUES(?, 'test', 'H', 'C', 0, 1, '[1]', '[]', ?)",
            [(i, int(i != 1)) for i in range(1, 102)],
        )
        config = SimpleNamespace(find_deck_remark=lambda char, cards: "" if cards == [1] else None)
        assert checkrep_local.scan(db, config) == 100
        assert db.execute("SELECT last_id FROM deck_monitor").fetchone() == (100,)
        assert db.execute("SELECT COUNT(*) FROM deck_alerts").fetchone() == (99,)
        assert checkrep_local.scan(db, config) == 1
        db.execute("UPDATE deck_monitor SET last_id=100")
        assert checkrep_local.scan(db, config) == 1
        assert checkrep_local.scan(db, config) == 0
        assert db.execute("SELECT COUNT(*) FROM deck_alerts").fetchone() == (100,)


def test_spectator_compatibility_entry_exports_production_hub():
    import spectator_protocol_hub

    exported = runpy.run_path(str(SOURCE / "Server" / "spectator_test_hub.py"))
    assert exported["Hub"] is spectator_protocol_hub.Hub
    assert exported["HOST_TTL"] == spectator_protocol_hub.HOST_TTL


@pytest.fixture
def generated_directory():
    with TemporaryDirectory(prefix="soku-tool-test-") as directory:
        yield Path(directory)


def test_deck_monitor_delivers_and_retries_through_cli(generated_directory, monkeypatch):
    database = generated_directory / "archive.sqlite3"
    configuration = generated_directory / "deck_settings.py"
    configuration.write_text(
        "sender = 'alerts@example.invalid'\n"
        "alert_receivers = ['reader@example.invalid']\n"
        "host = 'smtp.example.invalid'\n"
        "port = 465\n"
        "password = 'test-password'\n"
        "def find_deck_remark(character, cards):\n"
        "    return 'test match' if cards == [1] else None\n",
        encoding="utf-8",
    )
    db = sqlite3.connect(database)
    with closing(db):
        db.execute("""CREATE TABLE matches(id INTEGER PRIMARY KEY, lobby, host_profile, client_profile,
            host_character, client_character, host_sorted, client_sorted, complete)""")
        db.execute("INSERT INTO matches VALUES(1, 'test', 'Host', 'Guest', 0, 1, '[1]', '[1]', 1)")
        db.commit()
        # The first delivery succeeds. The second is deferred and retried once.
        replies = iter([{}, {"reader@example.invalid": (450, b"retry")}, {}])
        messages = []

        class FakeSmtp:
            def __enter__(self):
                return self

            def __exit__(self, *_):
                return False

            def login(self, sender, password):
                assert (sender, password) == ("alerts@example.invalid", "test-password")

            def sendmail(self, sender, recipients, body):
                assert sender == "alerts@example.invalid"
                assert recipients == ["reader@example.invalid"]
                messages.append(message_from_string(body))
                return next(replies)

        def smtp(host, port, timeout):
            assert (host, port, timeout) == ("smtp.example.invalid", 465, 15)
            return FakeSmtp()

        now = 100

        class EndOfPolling(Exception):
            pass

        def sleep(seconds):
            nonlocal now
            assert seconds == 5
            if now == 100:
                assert len(messages) == 2
                now = 399
            elif now == 399:
                assert len(messages) == 2
                now = 400
            else:
                raise EndOfPolling

        monkeypatch.setattr(checkrep_local.smtplib, "SMTP_SSL", smtp)
        def open_database(path, timeout):
            assert (Path(path), timeout) == (database, 5)
            return db

        monkeypatch.setattr(checkrep_local.sqlite3, "connect", open_database)
        monkeypatch.setattr(checkrep_local.time, "time", lambda: now)
        monkeypatch.setattr(checkrep_local.time, "sleep", sleep)
        script = SOURCE / "Server" / "checkrep_local.py"
        monkeypatch.setattr(sys, "argv", [str(script), "--database", str(database), "--config", str(configuration)])
        with pytest.raises(EndOfPolling):
            runpy.run_path(str(script), run_name="__main__")

        assert db.execute("SELECT last_id FROM deck_monitor").fetchone() == (1,)
        assert db.execute("SELECT sent, attempts, retry_at FROM deck_alerts ORDER BY attempts").fetchall() == [
            (1, 0, 0), (1, 1, 400),
        ]
        assert len(messages) == 3
        assert messages[0]["Message-ID"] != messages[1]["Message-ID"] == messages[2]["Message-ID"]
        assert all(b"test match" in msg.get_payload(decode=True) for msg in messages)


def test_archive_reads_saved_flow_names_without_modifying_the_ledger(generated_directory):
    ledger = generated_directory / "publication.sqlite3"
    store = PublicationStore(str(ledger))
    try:
        old, current = "[6000, 1, 2, 3]", "[6001, 1, 2, 3]"
        first, second = store.native_id(old), store.native_id(current)
        store.remember_flow(current, {"lobby_names": ["Host", "Guest"]})
        store.claim(current, {"state": "accepted"})
        assert spectator_archive.load_flows(ledger.as_posix()) == {
            first: {"key": old, "names": ["", ""]},
            second: {"key": current, "names": ["Host", "Guest"]},
        }
        assert store.get("publish", current) == {"state": "accepted"}
    finally:
        store.close()
