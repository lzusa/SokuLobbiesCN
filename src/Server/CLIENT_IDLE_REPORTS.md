# Client inactivity reports

This extension uses existing `PacketMessage` frames without changing their size,
opcodes, or the lobby protocol version. It does not require an update for all users.

The client sends `/__idlecap` once after each successful lobby HELLO. A supporting
server privately replies `IDLECAP1` on `BLOCKLIST_CONTROL_CHANNEL`, with sender ID 0.
Only after that reply does the client send `/__idle <seconds> <exempt:0|1>`.
Older servers' unknown-command replies to this specific query are hidden locally;
an unsupported server receives no periodic reports. Old clients keep the server's
existing inactivity and machine/match tracking.

The client reports every 10 seconds and coalesces changes to one per second.
A direct host-list game can send its initial PLAYING status and scene exemption
immediately. Idle reports and capability queries have a separate rate limit
and share the connection's overall transport budget.

The server owns the inactivity clock. It resets on lobby entry, accepted chat
or user commands, confirmed battle seat transitions, match end, and restarting
automatic kicking. Internal /__ messages, movement, pending or rejected seats,
and spectating do not count as user activity. A client duration is diagnostic
only. It cannot undo a recent server event or restart the spectator timer.

The kick check and /checkautokick use the same exemption rules.

- A confirmed battle seat protects waiting, selection, loading and play,
  even when a client report is missing, delayed or contradictory.
- After peer lobby loss, the remaining player's authorized match keeps its
  existing lease. PLAYING heartbeats renew it. A scene exemption can bridge
  inconsistent heartbeats within that lease. Explicit leave clears the match.
- A host-list game has no machine. It requires both a PLAYING status and an
  exempt report within 30 seconds, with no arcade membership or match
  generation. Arcade spectators cannot qualify. Both signals come from the
  client, so this is a consistency check, not independent proof of gameplay.
  Use an updated client for host-list play so it publishes scene status.

The diagnostic fields source=server, inactive, remaining and decision reflect
the server decision. clientFresh, clientAge, clientIdle and clientExempt show
the last report for comparison. A new lobby session clears report state.
