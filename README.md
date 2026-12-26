# SokuLobbies CN

SokuLobbies CN is a lobby mod for Touhou Hisoutensoku (TH123). It adds shared lobbies where players can meet, chat, start matches, and spectate.

## In the lobby

- **Redesigned Scarlet Devil Mansion.** Explore a larger pixel-art lobby with more floors, rooftop battle cabinets, a working clock, and lighting that changes with your local time. Lobbies can also host synchronized rooftop fireworks.
- **Custom lobby backgrounds.** Choose Default, Simple, or one of four custom slots under **Lobby Background**. Select a custom slot and use **Custom Background Files** to open its folder and find the artwork guide. You can replace individual layers and clock hands. Missing images fall back to the lobby's defaults.
- **Wide view and rating cards.** Enable **Default Wide View** to see more of the lobby. Your full rating card appears in the upper-left corner when enabled. Other players' cards appear near their avatars and show one character rating plus match counts in wide view. Opponent cards also show the cumulative win rate.
- **Shortcuts and chat.** Press **F1** to open the shortcut menu and **F2** to open quick messages. Messages from your current or most recent match opponent can be highlighted in chat.
- **Lobby notices.** Check the board beside the elevator. An orange-red outline marks an unread announcement.
- **Spectating and match archives.** Use spectator cabinets to browse and watch available matches. Server operators can run the companion services to publish matches and archive deck information.

## Running a lobby

Use matching client and server releases. The default layout is the Scarlet Devil Mansion (`mansion-v2`). Set `SOKU_LOBBY_LAYOUT=classic` to use the original layout.

For a standard launch, run the executable directly with the port, player limit and lobby name.

```sh
./SokuLobbiesServer 6011 12 "My Lobby"
```

Edit `~/notice-board.txt` to publish a new notice while the lobby is running.

### Live updates on Linux

To enable live updates, start the lobby with the [Python supervisor](src/Server/lobby_update.py). Switching an existing standalone lobby to the supervisor requires one restart. Wait until the lobby is empty.

The supervisor can transfer open connections, battle seats and spectators between compatible builds. Place the new executable in the working directory as `next`, then use these local console commands.

| Command | Action |
| --- | --- |
| `/update check` | Check that the candidate starts and supports the current handoff format. |
| `/update safe` | Wait for protected sessions to finish before switching. |
| `/update status` | Check the active version, game count and pending update. |
| `/update rollback` | Transfer the current lobby back to the previous build. |

See the [live update guide](src/Server/HOT_UPDATE.md) for setup, immediate updates, rollback limits and cold starts. The [spectator service guide](src/SpectatorCore/README.md) covers match listings and archives.
