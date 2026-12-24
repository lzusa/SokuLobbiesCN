import json
import struct
import sys
import tempfile
import unittest
from contextlib import closing
from types import SimpleNamespace
from pathlib import Path
from unittest.mock import MagicMock, patch
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "src/Server"))
import spectator_archive
from spectator_archive import Archive, parse_match, profile


def match(mid=1, card=201):
    player = bytes([8, 0, 5, 20]) + struct.pack('<20H', *([card]*20)) + b'\0'
    return b'\x0d\x04' + player*2 + b'\0'*6 + bytes([mid])


def payload(seq=1, mid=1):
    m = match(mid)
    success = bytearray(81)
    success[13:45] = '無風'.encode('gbk').ljust(32, b'\0')
    success[45:77] = b'Opponent'.ljust(32, b'\0')
    event = struct.pack('<5QH', seq, 9, 111, seq, 123456, len(m)) + m + struct.pack('<H', len(success)) + success
    return b'\0' + struct.pack('<QQHH', 100, 0, 1, len(event)) + event


class Tests(unittest.TestCase):
    def test_duplicate_restart_and_new_match(self):
        with tempfile.TemporaryDirectory() as temp:
            path = str(Path(temp)/'archive.sqlite3')
            a = Archive(path)
            flows = {9: dict(key='[6001, 1, 2, 3]', names=['無風', 'Other lobby nick'])}
            a.ingest(payload(), flows)
            a.ingest(payload(), flows)
            self.assertEqual(1, a.db.execute('SELECT count(*) FROM matches').fetchone()[0])
            self.assertEqual(('無風', 'Opponent', 1), a.db.execute('SELECT host_profile,client_profile,complete FROM matches').fetchone())
            a.db.close()
            a = Archive(path)
            self.assertEqual((100, 1), a.cursor())
            a.ingest(payload(2, 2), flows)
            self.assertEqual(2, a.db.execute('SELECT count(*) FROM matches').fetchone()[0])
            a.db.close()

    def test_malformed_does_not_advance_ack(self):
        with tempfile.TemporaryDirectory() as temp:
            a = Archive(str(Path(temp)/'test.db'))
            with self.assertRaises(ValueError):
                a.ingest(payload()[:-1], {})
            self.assertEqual((0, 0), a.cursor())
            a.db.close()

    def test_deck_counts_duplicates_and_truncation(self):
        players, mid = parse_match(match())
        self.assertEqual([201]*20, players[0]['sorted_cards'])
        with self.assertRaises(ValueError):
            parse_match(match()[:-1])
        self.assertEqual('無風', profile('無風'.encode('gbk'), '無風')[0])

    def test_local_monitor_durable_cursor_and_alert_dedup(self):
        from checkrep_local import scan
        with tempfile.TemporaryDirectory() as temp:
            a = Archive(str(Path(temp)/'test.db'))
            a.ingest(payload(), {})
            a.db.executescript('CREATE TABLE deck_monitor(id INTEGER PRIMARY KEY,last_id INTEGER); CREATE TABLE deck_alerts(key TEXT PRIMARY KEY,body TEXT);')
            config = SimpleNamespace(find_deck_remark=lambda char,cards: 'test rule' if char == 8 else None)
            self.assertEqual(1, scan(a.db, config))
            self.assertEqual(0, scan(a.db, config))
            self.assertEqual(2, a.db.execute('SELECT count(*) FROM deck_alerts').fetchone()[0])
            a.db.execute('DELETE FROM deck_monitor')
            scan(a.db, config)
            self.assertEqual(2, a.db.execute('SELECT count(*) FROM deck_alerts').fetchone()[0])
            a.db.close()

    def test_polling_retries_failed_read_before_acknowledging_events(self):
        class StopPolling(Exception):
            pass

        archive = Archive(":memory:")
        with closing(archive.db):
            connection = MagicMock()
            connection.__enter__.return_value = connection
            connection.recv.side_effect = [OSError("IPC not ready"), payload(), b"\0" + struct.pack("<QQH", 100, 0, 0)]
            argv = ["archive", "--ipc", "test.sock", "--state-file", "ledger.db", "--database", ":memory:"]
            sockets = SimpleNamespace(AF_UNIX=1, SOCK_SEQPACKET=5, socket=MagicMock(return_value=connection))
            with patch.object(sys, "argv", argv), patch.object(spectator_archive.os, "umask"), \
                    patch.object(spectator_archive, "Archive", return_value=archive), \
                    patch.object(spectator_archive, "socket", sockets), \
                    patch.object(spectator_archive, "load_flows", return_value={}) as lookup, \
                    patch.object(spectator_archive.time, "sleep", side_effect=[None, None, StopPolling]):
                with self.assertLogs(level="INFO") as log, self.assertRaises(StopPolling):
                    spectator_archive.main()
            self.assertEqual([(0, 0), (0, 0), (100, 1)],
                             [struct.unpack("<QQ", args[0][1:]) for args, _ in connection.sendall.call_args_list])
            self.assertTrue(all(args[0].startswith(b"\x04") for args, _ in connection.sendall.call_args_list))
            self.assertEqual(3, sockets.socket.call_count)
            sockets.socket.assert_called_with(sockets.AF_UNIX, sockets.SOCK_SEQPACKET)
            self.assertEqual((100, 1), archive.cursor())
            lookup.assert_called_once_with("ledger.db")
            self.assertIn("events NOT acknowledged", "\n".join(log.output))
            self.assertIn("Archived 1 event(s)", "\n".join(log.output))


if __name__ == '__main__':
    unittest.main()
