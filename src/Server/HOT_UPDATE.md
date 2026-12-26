# Linux lobby handoff

Build the Linux server normally. The launcher requires Linux and Python 3.9+
with Unix descriptor passing. Start in a private working directory owned by
the service user (mode 0700). Keep the usual environment, working files and
arguments. Install the initial executable as `server` and place the supervisor
beside it. For example, in an isolated test directory:

```sh
SOKU_LOCAL_TEST=1 python3 lobby_update.py 16012 12 '[TEST]'
```

The default layout is `mansion-v2` when `SOKU_LOBBY_LAYOUT` is unset or empty.
Set `SOKU_LOBBY_LAYOUT=classic` for legacy clients.

Local test mode binds loopback only, skips directory registration and skips
spectator publication. Omit the variable for a listed lobby. The initial
transition from an unmanaged binary requires an empty lobby and a restart.
Keep the console attached (for example in tmux). Closing stdin stops the lobby.

## Console

Install a trusted candidate as `next` in the working directory. Use an atomic
rename after upload. Never accept binaries from players. Preflight executes
the binary under the service account. It checks compatibility, not authenticity.

| Local command | Behavior |
| --- | --- |
| `/update status` | Worker PID, version digest prefix, seats protected from idle kicks, games, spectators, players, connections and pending update |
| `/update check` | Boot a standby and compare its snapshot schema and lobby protocol |
| `/update safe` | Pin the checked candidate and wait until no protected session remains. Recheck while frozen before handing off |
| `/update cancel` | Cancel a pending safe update |
| `/update start` | Transfer live connections including active games immediately if compatible and drained |
| `/update rollback` | Transfer current state back to the last running binary in this supervisor session |
| `/reload` | Refresh info.txt and notice-board.txt |

Prefer safe updates. Never force through a busy or incompatible snapshot.
After accepting a release, also replace `server` atomically for the next
cold start. The supervisor keeps version copies under `versions/`. Do not
remove active, pending or rollback copies. The launcher itself requires a
cold restart to upgrade.

## Limits and validation

The launcher retains both listening sockets. The old worker pauses the
reactor, drains state work and checks for outstanding sends or closing
connections. A private Unix socket passes an anonymous memory file and up to
249 connected sockets (including list queries). The new worker rebuilds
session references and callbacks before processing any traffic. A failed
restore before GO resumes the old worker. After GO, use a fresh reverse
transfer for rollback. A process crash after GO or loss of the supervisor
during the transfer can still break connections. This is not crash recovery.

The state format uses same-host native representations. Keep the toolchain
and ABI compatible and bump the schema in HotUpdate.cpp when changing any
transferred layout, embedded type or state semantics. Never read snapshots
from files or clients. Use an empty-lobby restart for incompatible updates.

Run `python3 tests/test_lobby_update.py /path/to/SokuLobbiesServer` with Python 3.9 or newer. The test uses a temporary home, loopback
sockets and simulated lobby clients. It does not run the fighting game.
