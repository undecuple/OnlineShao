# Playing online

OnlineShao lets two players play Shaolin Monks together over the internet, each on their own PC with their own controller.
Online play is an **early test**: read [What it does not do yet](#what-it-does-not-do-yet) before you start.

## What it does

- **Two players, one game.** Both PCs run the same game in lockstep: every frame uses both players' input, so both screens
  show the same match. The host is player 1 and the other player is player 2. Each plays with the controller in their own
  controller port 1.
- **Matchmaking in the launcher.** The Online page finds an opponent through a [re-psn](https://github.com/undecuple/re-psn)
  server, then starts the game for both players at the same moment:
  - **Quick play:** a random opponent.
  - **Play with a friend:** a private room with an 8-symbol code.
- **Quick play only matches identical copies.** The server matches you only with players who have the same OnlineShao release,
  the same system (Windows or Linux) and the same game files. Your personal settings do not have to match. With a friend's
  code you can choose to play even when your copies differ: see [When your games differ](#when-your-games-differ).
- **Direct when it can be.** The two PCs connect to each other directly when their networks allow it. If they cannot, and the
  server offers a relay, the game data goes through the server instead.
- **Input delay.** Your controller input takes effect a couple of frames later on both screens, so a slow packet does not
  stop the game. Auto picks the delay from your ping to the server; you can also set 1 to 8 frames yourself.
- **Desync check.** The two games compare a checksum of the game state every second. If they ever differ, the log says so.

## How to play

1. Start OnlineShao. If you have not set up the game yet, do that on the **Play** page first.
2. Open the **Online** page.
3. Leave **Server** as it is (`play.undecuple.com:36100`), unless you and the other player agreed on another re-psn server.
   Both players must use the same server.
4. Leave **Input delay** on **Auto**. Choose a number only if the game stutters (raise it) or feels slow to respond (lower it).
5. Then either:
   - **Quick play:** press it and wait. The launcher joins the first open room of a compatible player, or opens one and waits
     for somebody to join. **Cancel** stops the search.
   - **Play with a friend:**
     - One player presses **Host a private room**. The launcher shows a code such as `NH34 PA73`. Send it to your friend
       (Copy puts it on the clipboard).
     - The friend types the code into **Code** and presses **Join with a code**. Upper or lower case and the space do not matter.
6. When the other player arrives, both launchers show "Opponent found. Starting the game..." and both games start.
7. In the game, go to **Versus** mode as two players would on one console: player 1 moves through the menus, and both
   players choose their fighters.

The game ends for both players when either one quits.

### The status line

At the bottom of the Online page:

- **Connected / Not connected:** whether the launcher reached the server.
- **Ping:** your round trip to the server.
- **Relay available / No relay:** whether the server can carry your game if a direct connection fails.

The direct or relay choice itself is made when the game starts.

### The status line in the game

During an online game a small line sits in the bottom-right corner (the F9 FPS overlay is top left, so they do not overlap):

> Online · P1 · direct · ping 42 ms · delay 2

- **P1 / P2:** which player you are. The host is P1.
- **direct / relay:** whether the game datagrams go straight to the other player or through the server's relay.
- **ping:** the round trip to the other player, measured from the game's own input packets (not the server ping of the
  Online page). It reads "ping --" until the first answer arrives.
- **delay:** the input delay in frames the host chose.
- **unchecked:** only after you chose Play anyway with a friend whose copy differs from yours (see
  [When your games differ](#when-your-games-differ)).

Two warnings can be added in orange:

- **Waiting for the other player... N s:** the game has waited more than a quarter of a second for the other player's
  input. N counts the seconds; after 10 s without any answer the game ends.
- **desync at frame F:** the two games stopped agreeing at frame F. Play goes on, but the game is no longer the same on both
  sides. See "If something goes wrong".

The line only reads the connection and draws on top of the picture; it cannot change the game or the sync. To hide it, set
`show_online_status = false` in `settings.toml`. It never appears outside an online game.

## When your games differ

This only happens when you play with a friend's code. Quick play never matches strangers across differences, so it never asks.

When you and your friend join by code, the launchers compare your copies. If they differ, both of you see what differs, in
plain words, with two buttons:

- **a different OnlineShao build** (another release),
- **Windows and Linux** (different systems),
- **different game files** (the game dumps differ).

> Your games differ. Playing anyway may go out of sync, freeze or crash. If it goes out of sync, the status line shows the
> frame. Both players must agree.

- **Play anyway:** you accept the risk. The match starts only when **both** of you press it; after you do, the launcher shows
  "Waiting for the other player..." until your friend answers.
- **Cancel:** the match does not start. Your friend sees "The other player cancelled." If nobody answers in 60 seconds, the
  other side sees "No answer from the other player."

The risks are real. Different builds or game files can run different game logic, so the two screens drift apart (a desync),
the game can freeze waiting for the other side, or it can crash. The in-game status line adds **unchecked** while you play like
this, and shows "desync at frame F" if the games stop agreeing. The host's gameplay options still apply to both of you.

One difference can never be played anyway: if the other player's OnlineShao speaks another protocol version, you see "The other
player runs an OnlineShao version that can't connect to yours." Both of you need an up-to-date release.

## What it does not do yet

- **Early test.** Two copies on one PC, two PCs on one home network, and two PCs through the relay have stayed in sync in
  tests. Play between players far apart has not been tested much. Quick play has not yet been tested with other players.
- **Brightness and first loads.** Online, the screen brightness does not adapt to the scene (the game's auto-exposure
  needs the rendered picture, whose timing differs between PCs), and a room may stutter briefly the first time it loads
  while its shaders compile.
- **Versus only.** The campaign and the other modes are not tested online.
- **No mods online.** Mods are turned off for online play, for that session only. They are not removed, and they are back
  the next time you play offline. The Online page says so when you have mods installed.
- **No joining a game in progress, and no reconnect.** A match starts from the beginning for both players. If the connection
  is lost for 10 seconds, the session ends.
- **No rollback.** When the other player's input is late, the game waits for it instead of guessing. On a poor connection this
  shows as short stops; a higher input delay helps.
- **No spectators**, no more than two players, and no friends list. Use a room code to play with someone you know.
- **A session opens on the Versus roster.** Both games skip the intro movies and the title and start on the Versus character
  select, with player 1 (the host) on pad 1 and player 2 on pad 2. Back leaves the roster for the main menu. Each player
  picks a fighter in their own game, and the match starts.
- **Unlock all characters this session** on the Online tab makes all eight Versus fighters available until the session ends.
  Both players must choose the same setting before matchmaking. Quick play only pairs matching settings.
  The option starts off and leaves saved unlocks unchanged. With it off, locked fighters show their unlock hints.
  Different saves can then give the players different rosters and cause the session to drift.
- **What must match: same release, same system, same game files.** Your language, controls, mouse, window and graphics
  options, volume, Discord and update settings are yours and may differ. In Quick play, a player whose release, system or
  game dump differs from yours is never matched with you. With a friend's code you get the choice described in
  [When your games differ](#when-your-games-differ). Windows and Linux players cannot be sure to stay in step: it is not
  proven.
- **The host's gameplay options apply for the match.** The Enhancements and the original game options that change how the game
  plays (camera options, restored dialogue, Scorpion's unfiltered voice, cinematic bars, Versus rounds and time, camera
  reverse, audio output and the "override original options" switch) are the host's for the whole match, on both PCs. Your own
  values come back when the match ends: they are never written to your `settings.toml`, and changing them in the in-game
  menu during a match does not change the match. The log lists the rules that were applied.
- **The relay is up to the server.** The default server has no relay right now, so two players whose networks block a direct
  connection cannot play there yet.

## Privacy

Online play connects to the re-psn server shown in **Server** (by default `play.undecuple.com:36100`). That server sees your
network address and a player name made of random digits, and so does the other player's PC when you connect directly. The
server also lists open rooms, with a checksum of the build, the system and the game files, but no personal data. You can use any other re-psn
server by changing the Server field.

## If something goes wrong

| Message | What to do |
|---|---|
| The server cannot be reached. | Check the Server field and your internet connection. |
| No room has that code. | Check the code with your friend. The host must still be waiting. |
| A room code has 8 letters and digits. | Type all 8 symbols of the code. |
| Too many wrong codes. | Wait a minute, then try again. |
| That room is gone or full. | The host cancelled, or somebody else joined first. Ask for a new code. |
| The other player has a different OnlineShao build, system (Windows/Linux) or game files. | Use the same OnlineShao release on the same system, with the same game files. Your settings do not matter. The log lists your build, system and game files fingerprint, so you can compare it with the other player's. |
| Your games are not the same (Play anyway / Cancel) | Friend-code games only. Press **Cancel**, or install the same release and game files, or accept the risk with **Play anyway** (both players must). See [When your games differ](#when-your-games-differ). |
| The other player runs an OnlineShao version that can't connect to yours. | Both players need a current OnlineShao release. This cannot be played anyway. |
| The other player cancelled. / No answer from the other player. | Your friend pressed Cancel, or did not answer in 60 seconds. Try again. |
| Nobody joined in time. | Try again, or use a room code with a friend. |
| The relay is unavailable, and this connection needs it. | Your networks block a direct connection. Try a server with a relay. |

### Reporting a problem

When a session ends, the log has one line like this:

```text
netplay: online session finished: 7128 frames played, 0 waits over 250 ms, 118 hash comparisons, first desync: none
```

- **"first desync: none"** means the two games agreed at every check.
- **A frame number there** means the games drifted apart. Please report it as an issue, with:
  - this line from both players;
  - what you were doing;
  - whether you were on one network or over the internet.

## For advanced users

The launcher is the easy way. The same sessions can be started from the command line:

```text
OpenShao --netplay-server play.undecuple.com:36100 --netplay-host 0   # creates a room and logs its number
OpenShao --netplay-server play.undecuple.com:36100 --netplay-room ROOM
OpenShao --netplay-host 7000                                          # direct, no server: player 1
OpenShao --netplay-join 192.168.1.20:7000                             # direct, no server: player 2
```

Add `--netplay-relay` to always use the server's relay, and `--netplay-delay N` to fix the input delay. Direct play
without a server needs the host to open the UDP port (7000 here) in their firewall, and on their router for play over the
internet.

How lockstep, the desync check and the deterministic scheduler work is in [NETPLAY.md](NETPLAY.md).
