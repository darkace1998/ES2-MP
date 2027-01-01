# ES2 Co-op — Installation

A co-op multiplayer mod for **EVERSPACE 2**. It ships as a single DLL that the game loads at startup;
nothing else is modified and no game file is replaced.

## Before you start

| Requirement | Detail |
|---|---|
| Game | EVERSPACE 2, Steam build **25503461** |
| Who needs it | **Every player.** The host and each client all install the same DLL. |
| Same version | All players must be on the same game build (see *Version guard* below) and the same ES2-MP version. The game shows a message if the ES2-MP versions differ. |
| Steam | Invites and Steam P2P do **not** work on this game build. Join by LAN or direct IP. |
| Network | Direct IP uses **UDP 7777** (host must be reachable / port-forwarded). |

The mod is pinned to one game build. It checks the executable's build stamp
(`0x82267494`) at startup and **disables itself** rather than run against a binary it does not know.
That is deliberate — every address it uses was taken from that exact build, so running against another
one would crash rather than misbehave. If Steam updates the game, the mod goes quiet until it is
rebuilt (`docs/PLAN.md` covers regenerating the SDK).

## Install

The mod is a **proxy DLL**: it is named `dwmapi.dll`, a Windows library the game already loads, so the
game pulls it in on its own. It forwards every real call straight through to the system library.

### Linux (Steam Play / Proton)

1. Copy `dwmapi.dll` into the game's binary folder:

   ```
   ~/.local/share/Steam/steamapps/common/EVERSPACE™ 2/ES2/Binaries/Win64/
   ```

   If your Steam library is elsewhere, look for the folder containing `ES2-Win64-Shipping.exe`.

2. Tell Proton to prefer our copy over the built-in one. In Steam: **right-click EVERSPACE 2 →
   Properties → Launch Options**, and set:

   ```
   WINEDLLOVERRIDES="dwmapi=n,b" %command%
   ```

   **Without this the mod will not load** — Wine resolves its own built-in `dwmapi` first and never
   looks at the file you just copied. This is the single most common installation mistake.

3. Launch the game normally from Steam.

### Windows

1. Copy `dwmapi.dll` next to `ES2-Win64-Shipping.exe`:

   ```
   ...\steamapps\common\EVERSPACE™ 2\ES2\Binaries\Win64\
   ```

2. Launch the game. No launch options are needed — Windows searches the executable's own folder before
   the system directory, so it finds the mod automatically.

## Check that it loaded

The mod writes a log the moment it starts:

```
ES2/Binaries/Win64/ES2Coop/logs/es2coop-<pid>.log
```

A healthy start looks like this:

```
=== ES2Coop log start (pid 320) ===
exe base 0000000140000000, build timestamp matches PDB
console listening on 127.0.0.1:27100
```

The quickest visual check: reach the main menu and look for a **MULTIPLAYER** entry directly under
**NEW GAME**. If it is there, the mod is running.

If the log says `exe timestamp ... != expected`, the game was updated and the mod has disabled itself.
If there is no log at all, the DLL is not being loaded — on Linux that is almost always the missing
`WINEDLLOVERRIDES` launch option.

## Playing co-op

> **No Steam invites on this game build.** The update to Unreal Engine 5.6 removed the Steam networking the
> mod used, so sessions run over LAN or direct IP only.

The mod is **off until you switch it on**, and with it off the game behaves exactly as it does
unmodded.

### Hosting

1. In the main menu, select **MULTIPLAYER** so it reads `MULTIPLAYER: ON`.
   A lobby panel appears in the top-right with your Steam name in slot 1.
2. Start the game as you normally would — **Continue**, **Load** or **New Game**. The map comes up
   already hosting.

Hosting cannot be switched on mid-map, which is why it is armed in the menu and starts with the level.

### Joining

While MULTIPLAYER is off, the top-right of the main menu lists every co-op game on your network as
**JOIN <name> (players/4)** rows. Pick one, then start or load your game and it connects (the main menu itself
cannot join: travelling to a host from that screen crashes ES2). You fly *your* ship with *your* loadout.
Games appear a couple of seconds after the host is up; discovery uses UDP port 27200, so allow it through a
firewall if no rows show up.

### Direct IP

For a host outside your network, load into your game and use the console:

```
python3 scripts/console.py 27100 "connect <host-ip>:7777"
```

The host must be reachable on UDP 7777 (port-forwarded), or both of you on the same VPN.

The console listens on `127.0.0.1:27100` (set `ES2COOP_CONSOLE_PORT` to change it). It is also the
place to inspect a running session — `status`, `players`, `coop`, `net`. Anything on this machine can
reach that port, so the commands that read raw memory or call arbitrary game functions (`peek`, `set`,
`call`, `exec`, `load`, `delegate`) only run when the game was started with `ES2COOP_DEV=1`.

## Uninstall

Delete `dwmapi.dll` (and `dwmapi.pdb`, if present) from `ES2/Binaries/Win64/`, and remove the
`WINEDLLOVERRIDES` launch option on Linux. Nothing else was changed; your saves are untouched.

## Known limitations

- **Up to 4 players**, the host included; a fifth is refused. Two is the tested configuration.
- **Save handling.** Each player keeps their own ship, loadout and progression from their own save.
  World and mission progress follows the host, and what you do together is saved to your own missions too.
  A mission you have already finished, or taken further than the host, is left alone until the host has
  caught up with you.
- **No joining from the main menu itself.** Travelling to a host from that screen crashes the game (ES2's
  own bug), so a LAN pick made there waits until you start or load a
  game, then connects.
- **Aim is not perfectly synced.** Other players' weapon fire is mirrored as trigger state, so it reads
  as plausible rather than frame-exact.
- **No Steam invites** or Steam P2P on this game build (see *Playing co-op*).
- The mod is pinned to one game build and will disable itself after a game update until rebuilt.

## Troubleshooting

| Symptom | Cause |
|---|---|
| No `ES2Coop/logs` folder at all | DLL not loaded. On Linux, check the `WINEDLLOVERRIDES` launch option; confirm the file sits beside `ES2-Win64-Shipping.exe`. |
| Log says `exe timestamp ... != expected` | Game updated. The mod disabled itself on purpose; it needs rebuilding against the new build. |
| No MULTIPLAYER entry in the menu | Mod loaded but the menu was not found — check the log for `[menu]` lines. |
| Friend cannot connect over IP | UDP 7777 not reachable. Forward the port on the host's router, or use a VPN. |
