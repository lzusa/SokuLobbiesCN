# Lobby notice board

Place `notice-board.txt` next to `info.txt` in the lobby process owner's
`$HOME` directory. If HOME is unset, the server uses its working directory.
Processes sharing the same HOME read the same announcement. The existing
join message in `info.txt` is independent.

Write plain UTF-8 text, up to 4096 bytes excluding an optional BOM. LF and
CRLF are supported. For example, publish an update on Linux with

```sh
printf '%s\n' 'Lobby events' 'Friday 20:00 — practice matches' > "$HOME/notice-board.txt.new"
mv "$HOME/notice-board.txt.new" "$HOME/notice-board.txt"
```

The server checks the file every three seconds. A changed modification time
or changed text triggers a push. Touching the file republishes the same text.
Remove the file or clear it to withdraw the announcement. Invalid UTF-8,
embedded NULs, oversized files and read errors leave the previous notice in
memory. Use an atomic rename to avoid publishing a partially written file.

Install the updated lobby server, client DLL and `assets/notice-board.png`.
The HELLO capability flag 0x80 enables the private notice channel. Only
supporting clients receive it, on entry and on change. No new port is needed.

In the mansion, walk to the board left of the main lift on the first floor.
Press A to open it, use the direction keys to turn pages and B or Escape
to close it. The last page marks that revision as read. The client stores the
revision and local reading time in `notice-read/` beneath the module directory,
separately for each lobby endpoint and player name. Nothing is reported back
to the server. The server's file timestamp and a content fingerprint identify
the revision so client clock skew cannot suppress an update.
