# Native spectator service

This is the native spectator service implementation. Promoting the source and
deployment files does not itself switch an existing production process. It does
not require a new game DLL or lobby packet format.

## Production deployment

The native core defaults to UDP 5000–5999 (1,000 candidate relay ports; occupied
ports are skipped, so usable capacity may be smaller). The control plane defaults to HTTP
5500 and loopback UDP 18081; Konni publishing is enabled explicitly with
`--publish-konni`. Private upstream targets remain disabled by default.
The control plane also imports Konni's list every 30 seconds by default.
Local visible games take precedence (including native profile-name aliases);
other entries retain Konni's endpoint and metadata without a local relay.
Use `--no-konni` to disable import, or `--konni-url` to use a test endpoint.

## Managed Konni publication

The native controller uses `spectator_publication.py` (SQLite ledger) and
`spectator_publisher.py` (single publication worker). Install both beside the
controller. Pass `--state-file /var/lib/soku-spectator/state.sqlite3`; the directory
must be writable by the service user. The supplied unit creates it with
`StateDirectory`. Back up SQLite using its backup API (or stop the controller
first); copying only a live database file can omit its WAL.

`GET /capabilities` and a successful authenticated `PUT /games` explicitly report
`managed_konni: true` when this controller is configured to publish. New clients
delegate to it; successful old-service responses retain the legacy client path.
An unsuccessful/ambiguous hostlist PUT does **not** trigger a second destination.
`ReportToKonni=0` is still sent as `publish_konni: false` by clients, but this
controller ignores that legacy flag: managed publication is server policy and
applies to every listed, verified game when `--publish-konni` is enabled.
Disallowed/unlisted games remain excluded, and the publication ledger still
prevents duplicate submissions. Direct Konni requests keep the original
four-field format without private extensions.

Original host messages are persisted and matched against the primary host and
host-role candidates only. Associated flow metadata survives expiration of the
temporary two-hour host-address cache. New lobby snapshots add `lobby_name`;
old lobbies remain accepted. If the original message was never received, the
fallback is `[+GR0.6-62FPS] SokuLobbies CN`, not a fabricated original message.
Legacy address-only matching cannot prove ownership across endpoint reuse; an
authenticated per-connection metadata binding remains a follow-up extension.

Publication is keyed by lobby/instance/machine/room-generation, independent of
C++ transport generation. SQLite claims the job **before** PUT. Accepted,
unknown, recovered-submitting, confirmed and inherited records are reconciled
without automatic re-PUT. This deliberately prefers avoiding duplicates to
automatic recovery from a lost registration. Unknown/disappeared submissions
require operator review; the service does not promise exactly-once remote effects.
External streams are adopted only with native routing/replay evidence and profile
matching; message differences and empty select-scene characters are not identity.
Server PUTs also include `host_country` and `client_country` from the lobby-IP
metadata worker, and `host_uid` and `client_uid`: the `uniqueId` each seat sent in
its lobby HELLO (the `SokuReplaysID` registry value, 0 when unknown). Konni uses
them to attribute recorded games to players; they are not listed in `/games`. When that worker is configured, first publication waits for it
to process both seats. Unknown countries remain empty rather than being guessed
from the relay IP. Existing registrations are not re-PUT just to change flags.

Normal control-plane exit no longer empties the core. `--stop-core-on-exit` is
reserved for explicitly stopping all streams. On recovery the controller waits
four seconds for lobby snapshots, restores durable native IDs and resumes the
same core sessions. The core's existing 15-second control lease still applies;
long outages will expire streams. A first migration from the old nonpersistent
controller needs a coordinated maintenance cutover: its in-memory ID map cannot
be inferred safely from a new empty database. Do not hot-replace it and assume
that old native IDs can be adopted.

When discovery disappears, real spectators retain their streams. An orphan
retained only by Konni is retired after 30 seconds to avoid permanent old entries.
Legacy clients, Swarm and other independent registrars can still create duplicate
Konni entries; managed publication cannot control those external submissions.

Install `SokuSpectatorCore`, `spectator_native_control.py` and
`spectator_protocol_hub.py` into `/opt/soku-spectator-hub`. The old
`spectator_hub.py` remains a separate rollback implementation; do not run it on
the same ports. `spectator_test_hub.py` is only a compatibility entry point.

Two systemd units are supplied alongside this README:
`soku-spectator-core.service` and `soku-spectator-control.service`.
Both run as the same unprivileged user. Configure `/etc/soku-spectator.env`:

```ini
# Replace the example address with the public address of your spectator server.
PUBLIC_IP=192.0.2.10
```

Back up and stop the existing service before enabling these units; the control
unit enables Konni publication and depends on the native core. The older
`src/Server/soku-spectator-hub.service` is for the Python rollback service and
must not be enabled concurrently. The isolated test launcher below retains its
explicit 6011/5504/18082/5631–5699 settings.

## Components

* `SokuSpectatorCore`: C++17/Linux, epoll and bounded `recvmmsg` batches;
  native spectator handshake, IPv4/IPv6Map, parent/child tree, replay validation,
  requested-history forwarding, character/score extraction and session timers.
* `../Server/spectator_native_control.py`: the low-frequency control plane.
  Reuses HTTP `/games`, PUT authentication, multiple lobby snapshots, country
  metadata and Konni publishing/confirmation from `spectator_protocol_hub.py`.
* Only bounded binary snapshots and status cross the Unix `SOCK_SEQPACKET`
  connection. **No game datagrams are handed to Python.** Python polls at 4 Hz
  and renews desired sessions at 1 Hz. Native timers run independently of packet
  arrivals; no HTTP/DNS/blocking network request runs on the native UDP thread.

IPC is private ABI v1, not a public protocol. The socket is created
with mode 0600, peer credentials must have the same effective UID, and startup
refuses to unlink/replace an existing path. Run both processes as the same user,
preferably a dedicated unprivileged account. Normal shutdown removes the socket;
after a crash verify the owning process is gone before removing a stale socket.

## Build and tests

Requires Linux, CMake >=3.15, a C++17 compiler and zlib development headers.
No new JSON/network framework dependency is required.

```sh
cmake -S src/SpectatorCore -B build-native -DCMAKE_BUILD_TYPE=Release
cmake --build build-native -j2
ctest --test-dir build-native --output-on-failure
# On CMake 3.16: cd build-native && ctest --output-on-failure

cmake -S src/SpectatorCore -B build-sanitize \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSPECTATOR_SANITIZE=ON
cmake --build build-sanitize -j2
(cd build-sanitize && ASAN_OPTIONS=detect_leaks=1 ctest --output-on-failure)
```

The parent repository can also opt in with
`-DSOKULOBBIES_BUILD_SPECTATOR_CORE=ON`; the default is OFF, so Windows/client and
ordinary lobby-server builds are unchanged.

The protocol tests use actual local UDP parents and independent spectators.
They cover history versus live cursors, simultaneous watchers, reentry,
IPv6Map-to-IPv4 viewing, trusted Konni legacy GUID/two-hop discovery, rematches,
scores, malformed IPC/datagrams, opt-out, discovery loss and late 2P endpoints.
They never PUT to a public service.

## Dedicated deployment

Server test directory: `/root/soku-spectator-native-test`.

| Component | Test endpoint | tmux |
|---|---|---|
| Test lobby | TCP 6011 | `spectator-native-lobby-6011` |
| HTTP host list | TCP 5504 `/games` | `spectator-native-control-test` |
| Lobby snapshots | **loopback only** UDP 18082 | same control process |
| Public relay | UDP 5631–5699 | `spectator-native-core-test` |
| Internal IPC | `core.sock` in test directory | same native process |

Production TCP 5500, loopback UDP 18081, UDP 5501–5599 and CN1/CN2/CN3 processes
must not be changed. UDP **5504 belongs to production**; TCP 5504 is the test
HTTP endpoint. Never stop a process by numeric port alone.

```sh
sh src/SpectatorCore/start-test-services.sh \
  /root/soku-spectator-native-test /absolute/path/to/test/SokuLobbiesServer
```

The launcher expects `build-native/SokuSpectatorCore` and `src/Server/*.py`
inside the test directory, refuses occupied test TCP/control ports and existing
test tmux sessions, and sets `SOKU_SPECTATOR_CONTROL_PORT=18082` only for the
test lobby. The launcher intentionally does **not** enable private upstream
targets or public Konni publishing. `--publish-konni` is an explicit opt-in on
the Python control process; enabling it does not make a synthetic test a real
game-engine interoperability test.

Client test configuration (no DLL replacement required):

```ini
[Lobby]
HostlistUrl=http://192.0.2.10:5504/games
```

Join the clearly named `TEST-Cpp-Spectator-0764` lobby on port 6011. Games in
production lobbies are not forwarded into this test service.

Logs in the test directory: `core.log`, `control.log`, `lobby.log`.
Control logs output bounded aggregate packet/byte/drop counters every 30 s.
Stopping the control plane gracefully clears its desired sessions; stopping the
core sends native QUIT using the actual upstream identity. No unrelated Swarm
peer is impersonated or cleaned up.

## Reproducible lab and measurement

```sh
python3 tests/spectator_native_lobby_smoke.py --cycles 2 --watch-duration 3
python3 tests/benchmark_spectator_native.py \
  --core /absolute/path/SokuSpectatorCore --games 6 --viewers 2 --seconds 8
```

The lobby smoke runner is restricted to test lobby 6011 / HTTP 5504. It starts
two protocol clients, publishes only to the test hub, verifies simultaneous
watchers and reentry, then closes all owned test clients and checks list removal.

The benchmark compares the current Python implementation and the hybrid native
implementation under the same generated games/watchers, without touching a real
lobby or public Konni. CPU is sampled from process CPU-time deltas and includes
**both** native and Python control processes. Parent simulation/load-generation
processes are excluded equally on both sides. RSS is also summed across both.

Initial 2026-10-23 sample, 6 games × 2 spectators, 8 s measurement:

| Implementation | CPU, one-core basis | Total RSS | Successful watchers |
|---|---:|---:|---:|
| Python | 12.240% | 19,513,344 B | 12/12 |
| C++ plus Python control | 2.997% | 22,732,800 B | 12/12 |

This is a short synthetic protocol sample, not a production guarantee. The split
reduces CPU here but **increases total RSS slightly**. Do not compare this sample
directly with `ps %CPU` averaged across a production process's entire lifetime.

Validation recorded on 2026-10-23:

* All 92 Python/oracle/native integration tests passed on the server (Python 3.7,
  GCC 8.3); native tests were run with the compiled executable, not skipped.
* Two real test-lobby cycles passed. Each had two concurrent viewers and a
  subsequent reentry; each viewer received 23–24 advancing replay packets.
* An independent Windows client over the public network completed native
  discovery/INIT against the test relay and received 37 advancing replay packets
  in a five-second watch. It sent QUIT afterwards.
* These are protocol clients and generated native parents, not proof that a
  real game's rendering/replay engine or every Swarm deployment is compatible.

## Remaining admission gates before production

* Real th123/Giuroll/Swarm sessions across different networks, including second
  entry after leaving, special 2P mappings, IPv6-only parents and NAT punching.
* Public Konni automatic registration, duplicate suppression and reconnect
  behaviour in this native topology. Local tests cover its wire handshake;
  they do not prove the public registrar has admitted an entry.
* Longer soak/resource-exhaustion tests and comparable high-packet-rate loads.
* Native child slots currently follow the game's four-child tree limit. More
  spectators depend on downstream game clients serving their own subtrees.
* The C++ port safely rejects stale/self redirects. It does not yet implement
  Python's abandoned-local-port reclaim path; such a handshake can time out.

Keep the Python implementation and its tests as the protocol oracle and rollback
path. Do not switch production based only on the synthetic benchmark.
