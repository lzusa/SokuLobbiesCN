"""Native spectator control plane; only snapshots cross IPC, never game datagrams.

Run beside SokuSpectatorCore, not beside another hub on the same control port.
The existing HTTP/authentication/metadata/Konni implementation is reused.
"""
import argparse
import ipaddress
import socket
import struct
import time
import signal
import json
import os
import spectator_protocol_hub as legacy
from spectator_publication import PublicationStore
from spectator_publisher import publish_next


def endpoint(host, port):
    address = ipaddress.ip_address(host)
    return bytes([address.version]) + address.packed.ljust(16, b"\0") + struct.pack("<H", port)


class Reader:
    def __init__(self, data):
        self.data, self.offset = data, 0

    def take(self, count):
        end = self.offset + count
        if end > len(self.data):
            raise ValueError("truncated native response")
        value, self.offset = self.data[self.offset:end], end
        return value

    def number(self, count):
        return int.from_bytes(self.take(count), "little")

    def endpoint(self):
        family, raw, port = self.number(1), self.take(16), self.number(2)
        if family not in (4, 6):
            raise ValueError("invalid native endpoint")
        return (socket.AF_INET if family == 4 else socket.AF_INET6,
                str(ipaddress.ip_address(raw[:4] if family == 4 else raw)), port)


class Session:
    def __init__(self, game):
        self.game = game
        self.available, self.children, self.state = False, {}, "hello"
        self.success = b""
        self.konni_replay_seen, self.konni_replay_endpoints = False, set()
        self.address, self.parent = None, 0
        self.entry_target = game["target"]
        self.registration_id = ""

    def close(self, reason="stopped"):
        self.game["listed"] = False
        self.game["native_allowed"] = False
        self.available, self.state = False, "closed"


class NativeHub(legacy.Hub):
    def __init__(self, ipc, *args, **kwargs):
        self.konni_max_sessions = kwargs.pop("konni_max_sessions", 0)
        self.publications = PublicationStore(kwargs.pop("state_file", ":memory:"))
        super().__init__(*args, **kwargs)
        self._share_konni_snapshots = True
        self.managed_konni = bool(self.publish_konni_url)
        self.ipc = ipc
        # Wait for a complete three-second lobby snapshot cycle before sending
        # the first replacement set after control-plane recovery.
        self._recover_until = time.monotonic() + 4 if self.publications.get("counter", "native") else 0
        self.konni_probe_ips = set(self.publications.get("runtime", "trusted") or [])
        self._next_native = self._next_sync = 0
        self._native_id = 0
        self.native_stats = {}
        self._native_config = None
        self._next_native_config = 0
        self._native_error = None
        self._next_stats = 0

    def rpc(self, packet):
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as conn:
            conn.settimeout(.5)
            conn.connect(self.ipc)
            conn.sendall(packet)
            result = conn.recv(131072)
        if not result or result[0]:
            raise ValueError("native core: " + result[1:].decode("utf-8", "replace"))
        return result[1:]

    def close_game(self, key):
        self.games.pop(key, None)

    def add_host(self, data, source):
        if (not isinstance(data, dict) or not isinstance(data.get("message", ""), str) or
                len(data.get("message", "").encode("utf-8")) > 2048 or
                type(data.get("publish_konni", True)) is not bool):
            return False
        if not super().add_host(data, source):
            return False
        with self.lock:
            self.publications.save_host(str(ipaddress.IPv4Address(data["host"])), int(data["port"]), data)
            waiting = self.hosts.get((str(ipaddress.IPv4Address(data["host"])), int(data["port"])))
            if waiting is not None:
                waiting["message"] = data.get("message", "")
        return True

    def _publish_verified_konni(self, now=None):
        return publish_next(self)

    def sync_games(self, now):
        wanted = set()
        for lobby, (instance, timestamp, entries) in list(self.snapshots.items()):
            if now - timestamp > legacy.SNAPSHOT_TTL:
                del self.snapshots[lobby]
                continue
            for entry in entries:
                try:
                    candidates = []
                    raw = [dict(host=entry.get("host"), port=entry.get("port"))]
                    optional = entry.get("spectator_candidates", [])
                    if isinstance(optional, list):
                        raw += optional[:4]
                    raw += [dict(host=entry.get("ipv6"), port=entry.get("port6"))]
                    for candidate in raw:
                        try:
                            address = ipaddress.ip_address(candidate["host"])
                            port = int(candidate["port"])
                            target = legacy.make_target(str(address), port)
                            if ((address.is_global or self.allow_private_targets) and
                                    not address.is_multicast and not address.is_unspecified and
                                    0 < port <= 65535 and target not in candidates):
                                candidates.append(target)
                        except (ValueError, KeyError, TypeError):
                            continue
                    candidates.sort(key=lambda target: target[0] != socket.AF_INET)
                    guid = bytes.fromhex(entry.get("game_id") or "")
                    if not candidates or len(guid) != 16:
                        continue
                    key = (lobby, instance, int(entry["machine"]), int(entry["generation"]))
                    wanted.add(key)
                    game = self.games.get(key)
                    if game is not None:
                        game.pop("discovery_missing_since", None)
                    if game is None:
                        if len(self.games) >= 64:
                            continue
                        publication_key = json.dumps(key)
                        native_id = self.publications.native_id(publication_key)
                        saved = self.publications.get("flow", publication_key).get("metadata", {})
                        game = dict(native_id=native_id, publication_key=publication_key,
                                    discovered=now, port=0, routes={}, viewers={},
                                    start=int(time.time()), host_score=None, client_score=None,
                                    session=None, message=saved.get("message", ""), ranked=saved.get("ranked", False),
                                    publish_konni=saved.get("publish_konni", True))
                        self.games[key] = game
                    # Only the original 1P address and explicitly host-role candidates
                    # can supply the message. A 2P relay must not replace it.
                    host_endpoints = [(entry.get("host"), entry.get("port"))]
                    host_endpoints += [(c.get("host"), c.get("port")) for c in optional
                                       if isinstance(c, dict) and c.get("role") == "host"] if isinstance(optional, list) else []
                    registration = self.publications.find_host(host_endpoints)
                    for address in host_endpoints:
                        self.hosts.pop(address, None)
                    host_name, client_name = str(entry["host_name"])[:80], str(entry["client_name"])[:80]
                    game.update(target=candidates[0], candidate_targets=candidates[1:], game_id=guid,
                                lobby_names=[host_name, client_name],
                                host_name=host_name, client_name=client_name,
                                host_ip=str(entry.get("host_ip") or ""), client_ip=str(entry.get("client_ip") or ""),
                                host_uid=int(entry.get("host_uid") or 0), client_uid=int(entry.get("client_uid") or 0),
                                listed=entry.get("spectating_allowed", True) is True,
                                native_allowed=entry.get("spectating_allowed", True) is True,
                                message=str(registration.get("message") or entry.get("message") or
                                            game["message"] or "[+GR0.6-62FPS] SokuLobbies CN"),
                                publish_konni=registration.get("publish_konni", game.get("publish_konni", True)),
                                ranked=entry.get("ranked", registration.get("ranked", game["ranked"])) is True,
                                host_challonge=str(entry.get("host_challonge", ""))[:80],
                                client_challonge=str(entry.get("client_challonge", ""))[:80])
                    self.publications.remember_flow(game["publication_key"], {
                        name: game[name] for name in ("message", "ranked", "publish_konni", "lobby_names")})
                except (ValueError, KeyError, TypeError):
                    continue
        for key in list(self.games):
            if key not in wanted:
                game = self.games[key]
                session = game.get("session")
                if session and session.available and getattr(session, "native_children", 0):
                    # Discovery is not the lifetime of an established stream.
                    # Hide it, but keep its existing downstream tree alive.
                    game["listed"] = False
                    missing_since = game.setdefault("discovery_missing_since", now)
                    real_children = max(0, session.native_children - getattr(session, "konni_children", 0))
                    if not real_children and now - missing_since > 30:
                        self.close_game(key)
                else:
                    self.close_game(key)

    def tick_sessions(self, now):
        if now < self._next_native:
            return
        self._next_native = now + .25
        try:
            config = b"\x03" + bytes([len(self.konni_probe_ips)])
            for host in sorted(self.konni_probe_ips):
                config += endpoint(host, 1)
            config += bytes([bool(self.map_relay)])
            if self.map_relay:
                config += endpoint(*legacy.target_endpoint(self.map_relay))
            config_changed = config != self._native_config
            # A fast core restart can happen between two IPC polls.
            if config_changed or now >= self._next_native_config:
                self.rpc(config)
                self._native_config = config
                self._next_native_config = now + 5
            if config_changed:
                self.publications.put("runtime", "trusted", sorted(self.konni_probe_ips))
            if now >= self._next_sync and now >= self._recover_until:
                packet = b"\x01" + struct.pack("<H", len(self.games))
                for game in self.games.values():
                    candidates = [game["target"]] + game["candidate_targets"]
                    packet += struct.pack("<QB", game["native_id"], game.get("native_allowed", game["listed"])) + game["game_id"] + bytes([len(candidates)])
                    packet += b"".join(endpoint(target[1], target[2]) for target in candidates)
                data = self.rpc(packet)
                self._next_sync = now + 1
            else:
                data = self.rpc(b"\x02")
            reader = Reader(data)
            by_id = {game["native_id"]: game for game in self.games.values()}
            for _ in range(reader.number(2)):
                identifier, port, flags = reader.number(8), reader.number(2), reader.number(1)
                chars = (reader.number(1), reader.number(1))
                scores = (reader.number(2), reader.number(2))
                frame, match, generation = reader.number(4), reader.number(1), reader.number(8)
                success, target = reader.take(reader.number(2)), reader.endpoint()
                children, konni_children, replay_peers = reader.number(1), reader.number(1), set()
                for _ in range(reader.number(2)):
                    peer = reader.endpoint()
                    replay_peers.add("{}:{}".format(peer[1], peer[2]))
                game = by_id.get(identifier)
                if game is None:
                    continue
                session = game["session"]
                if session is None or session.registration_id != str(generation):
                    for name in list(game):
                        if name.startswith("konni_"):
                            del game[name]
                    session = game["session"] = Session(game)
                session.registration_id, session.success = str(generation), success
                session.state = "closed" if flags & 2 else "watch" if flags & 4 else "hello"
                session.available = bool(flags & 1)
                session.entry_target = game["target"]
                # Core status reports the actual parent after redirects, not
                # the original lobby endpoint. No synthetic Python viewer exists.
                session.upstream_target = target
                session.children = {index: {} for index in range(max(0, children - konni_children))}
                session.native_children = children
                session.konni_children = konni_children
                session.konni_replay_endpoints = replay_peers
                session.konni_replay_seen = bool(replay_peers)
                game["port"], game["routes"] = port, {0: dict(target=target)}
                game["host_character"], game["client_character"] = tuple(
                    legacy.CHARACTER_NAMES[index] if index < 20 else "" for index in chars)
                game["host_score"], game["client_score"] = tuple(value if value != 65535 else None for value in scores)
            self.native_stats = dict(zip(("rx_packets", "tx_packets", "dropped", "rx_bytes", "tx_bytes"),
                                        (reader.number(8) for _ in range(5))))
            if reader.offset != len(data):
                raise ValueError("trailing native response")
            if self._native_error:
                print("native core recovered", flush=True)
            self._native_error = None
            if now >= self._next_stats:
                print("native core stats games={} {}".format(len(self.games), self.native_stats), flush=True)
                self._next_stats = now + 30
        except (OSError, ValueError) as error:
            for game in self.games.values():
                if game.get("session"):
                    game["session"].available = False
            self._native_config = None
            self._next_sync = 0
            if str(error) != self._native_error:
                print("native core unavailable: {}".format(error), flush=True)
            self._native_error = str(error)

    def cleanup(self, now):
        self.sync_games(now)
        self.tick_sessions(now)
        for key, host in list(self.hosts.items()):
            if now - host["last"] > legacy.HOST_TTL:
                del self.hosts[key]

    def is_konni_probe(self, key, game, port):
        return False  # list_games subtracts no actual viewers; overridden below.

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ipc", required=True)
    parser.add_argument("--public-ip", required=True)
    parser.add_argument("--http-port", type=int, default=5500)
    parser.add_argument("--control-port", type=int, default=18081)
    parser.add_argument("--allow-private-targets", action="store_true")
    parser.add_argument("--publish-konni", action="store_true", help="Opt in; disabled by default in tests")
    parser.add_argument("--konni-max-sessions", type=int, default=0,
                        help="Maximum active or pending Konni matches; 0 leaves publication unlimited")
    parser.add_argument("--konni-publish-url", default=legacy.KONNI_URL)
    parser.add_argument("--konni-url", default=legacy.KONNI_URL, help="Supplement the list with Konni entries")
    parser.add_argument("--no-konni", action="store_true", help="Disable importing the Konni list")
    parser.add_argument("--state-file", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "spectator-state.sqlite3"))
    parser.add_argument("--stop-core-on-exit", action="store_true", help="Explicitly end native sessions when stopping the control plane")
    parser.add_argument("--player-log")
    parser.add_argument("--geo-tool")
    parser.add_argument("--geo-database")
    args = parser.parse_args()
    if args.konni_max_sessions < 0:
        parser.error("--konni-max-sessions must be nonnegative")
    hub = NativeHub(args.ipc, "0.0.0.0", args.public_ip, args.http_port, args.control_port, 5000, 5999,
                    allow_private_targets=args.allow_private_targets, verify_spectating=True,
                    konni_url=None if args.no_konni else args.konni_url,
                    state_file=args.state_file,
                    publish_konni_url=args.konni_publish_url if args.publish_konni else None,
                    konni_max_sessions=args.konni_max_sessions,
                    player_log=args.player_log, geo_tool=args.geo_tool, geo_database=args.geo_database)
    print("Native spectator control plane; UDP data never enters Python", flush=True)
    def stop_service(signum, frame):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop_service)
    signal.signal(signal.SIGINT, stop_service)
    try:
        hub.run()
    except KeyboardInterrupt:
        pass
    finally:
        # Clearing the owned test sessions also emits native QUIT on shutdown.
        try:
            if args.stop_core_on_exit:
                hub.rpc(b"\x01\x00\x00")
        except (OSError, ValueError):
            pass


if __name__ == "__main__":
    main()
