# PlayerLogin (ASA)

One character per player across the cluster, duplicate prevention, bans and LastSeen lookups,
backed by MariaDB.

**Status: complete, in production on the ASA cluster.** Every feature below was tested on a test server and on live
(see [Verified](#verified)). The ASE port lives in `ASE/` with its own README.

## Install

**VC++ runtime:** built with the v145 toolset (Visual Studio 2026) and `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR`, the same as AsaApi, so it also runs on servers with an older Visual C++ runtime. If the server crashes inside `std::mutex` or reports a missing `msvcp140.dll` entry point after installing, update the VC++ runtime DLLs in `ShooterGame\Binaries\Win64` (the latest files are in [ASABinaries](https://github.com/bushome/ASABinaries)) or install the current Visual C++ Redistributable (x64).

1. Create the database and a user (the plugin creates its tables itself):
   ```sql
   CREATE DATABASE IF NOT EXISTS playerlogin CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
   CREATE USER IF NOT EXISTS 'playerlogin'@'localhost' IDENTIFIED BY 'change-me';
   GRANT SELECT, INSERT, UPDATE, DELETE, CREATE, INDEX ON playerlogin.* TO 'playerlogin'@'localhost';
   ```
   Use `'playerlogin'@'<ip>'` instead of `localhost` for servers on other machines (you run `skip-name-resolve`).
2. Copy the contents of `ASA/out/PlayerLogin/` (from the build) into `ArkApi/Plugins/PlayerLogin/` on every server:
   `PlayerLogin.dll`, `PlayerLogin.pdb`, `config.json`, `config.commented.json`, `PluginInfo.json`,
   `THIRD-PARTY-NOTICES.md` and `LICENSE-LGPL-2.1.txt`. Keep the two notice files with the DLL when
   redistributing the plugin.
3. Set the MySQL fields in `config.json`. Every server must point at the same database.
4. Start the server and check the plugin log for this line:
   `PlayerLogin: this server is '<key>', profiles in <path>`
   Confirm the key is what you expect and the path is the folder holding that map's `.arkprofile` files.
   If the path is wrong, set `Verification.ProfileDirectory`.

## Configuration

`config.json` sits next to `PlayerLogin.dll`. Every field is described here, and `config.commented.json` (in `configs/`, and copied
into `out/PlayerLogin/` by the build) is the same file with an explanation on every setting. The plugin only reads
`config.json`, which may contain `//` and `/* */` comments, so you can also start from the commented file.
Missing fields fall back to the defaults shown.

After editing `config.json`, run `playerlogin.reload` (RCON, or the in-game console as an admin):

- **Applied at once:** `Messages`, `Discord`, and `Verification` `Enabled`, `GraceMinutes`, `StaleEntryDays`,
  `MaxRemovalsPerRun`, `ProfileDirectory`.
- **Need a server restart:** `Mysql`, `StartupDelayMinutes`, `IntervalMinutes`. The reload keeps their
  running values and names any that changed in its reply.
- If `config.json` has a mistake, nothing changes: the reply and the plugin log show the error and the previous settings stay active.
- If `config.json` was broken when the server started, the plugin doesn't start but `playerlogin.reload` still works:
  fix the file and run it to start the plugin without a restart.

### `Mysql`

| Field | Default | Description |
|---|---|---|
| `Host` | `127.0.0.1` | MariaDB host name or IP. |
| `Port` | `3306` | MariaDB port. |
| `User` | *(empty)* | Database user. |
| `Password` | *(empty)* | Database password. Keep real credentials out of version control. |
| `Database` | `playerlogin` | Database name. The plugin creates its tables on first start. |
| `Ssl` | `false` | `false`: plain connection (local or LAN MariaDB without TLS). `true`: require TLS, accepting a self-signed server certificate. MariaDB Connector/C 3.4+ requires TLS by default, so leave this `false` unless your server has TLS set up. |

### `Verification`

| Field | Default | Minimum | Description |
|---|---|---|---|
| `Enabled` | `true` | | Turns the profile check on or off. |
| `StartupDelayMinutes` | `30` | `1` | Wait after boot before the first check, so the save has finished loading. |
| `IntervalMinutes` | `30` | `5` | Time between checks. |
| `GraceMinutes` | `60` | `20` | A record must be untouched this long before it can be removed. Keeps recent logouts and transfers safe. |
| `StaleEntryDays` | `0` | `0` | `0` = off (recommended). Otherwise a record untouched this many days stops locking the player. See [Verification](#verification-owning-server-only). |
| `MaxRemovalsPerRun` | `25` | `1` | Most records one check may remove. Limits the damage from a wrong profile path or a half-restored save. |
| `ProfileDirectory` | *(empty)* | | Folder holding this map's `.arkprofile` files. Empty = detected automatically (ASA: `Saved\SavedArks\<MapName>_WP`). Check the startup log line and set this only if the detected path is wrong. |

### `Discord`

| Field | Default | Description |
|---|---|---|
| `LoginsWebhook` | *(empty)* | Joined, Left, New character created. |
| `TransfersWebhook` | *(empty)* | Character uploaded, Transfer arrived. |
| `DuplicatesWebhook` | *(empty)* | Creation blocked, Duplicate login blocked, Record removed by verification. |
| `ModerationWebhook` | *(empty)* | Ban, Unban, Record reset, Banned player kicked. |

Each field takes a Discord channel webhook URL. Empty turns that channel off; several fields can share one URL.
See [Discord logging](#discord-logging).

### `Messages`

Text shown to players. Placeholders are filled in by the plugin.

| Field | Placeholders | Shown when |
|---|---|---|
| `CreationBlocked` | `{server}` | They try to create a character while their record is on another server. |
| `DuplicateLogin` | `{server}` | They log in with a copy of their character on a server other than the recorded one. |
| `BannedPermanent` | `{reason}` | A permanently banned player joins, or is banned while online. |
| `BannedTimed` | `{expires}`, `{reason}` | A player with a timed ban joins, or is banned while online. `{expires}` is in UTC. |
| `RecordLoading` | | They try to create a character before their record has loaded (database slow or unreachable). |

Players are identified by EOS ID in every command and table.

## Server identity

`-ServerKey=` on the command line, or the map name if it isn't set. There is no config setting for it.
Each server must resolve to a distinct value, and it must not change once players are recorded
against it (a renamed key reads as "character is on another server").

## Commands (RCON and in-game admin console)

| Command | Effect |
|---|---|
| `playerlogin.ban <eosID> <hours> <reason>` | Timed ban; `0` hours = permanent. Kicks immediately on this server, within 60 s elsewhere. |
| `playerlogin.unban <eosID>` | Removes the ban. |
| `playerlogin.LastSeen <eosID>` | `<eos> was last seen on <server> at <time> UTC`, plus `(character uploaded, in transit)` if applicable. `No record for <eos>` otherwise. |
| `playerlogin.reset <eosID>` | Deletes the player's record. The next server they log into with a character becomes their record. |
| `playerlogin.reload` | Re-reads `config.json`. See [Configuration](#configuration) for what applies at once. |

## Exclusions

```sql
INSERT INTO exclusions (server_key, note) VALUES ('TestingServer', 'admin test box / restores');
```
On an excluded server there's no map lock, no duplicate kick and nothing gets recorded. Bans still apply.
Picked up within 60 s; no restart needed.

## Discord logging

Optional. Paste a channel webhook URL into any of the `Discord` fields in `config.json`; leave a field empty to turn that channel off.
Several fields can share one URL.

| Field | Events |
|---|---|
| `LoginsWebhook` | Joined (with whether a character exists here), Left (with session length), New character created |
| `TransfersWebhook` | Character uploaded, Transfer arrived (from → to) |
| `DuplicatesWebhook` | Character creation blocked, Duplicate character login blocked, Character record removed by verification |
| `ModerationWebhook` | Ban, Unban, Character record reset, Banned player kicked |

Events are queued and each channel posts at most once every 2 s, combining whatever has queued into one message,
so restarts and busy periods stay under Discord's rate limit. Posting runs on AsaApi's request threads, never the
game thread. If Discord is down, failures are logged and the messages are discarded; a channel holds at most 200
pending events. Timestamps are always UTC, whatever time zone the server machine is set to; mentions in names are never pinged.

Player posts carry the character name with PlayerId, the account name, EOS ID and tribe. The account-name label
follows the platform the player connected from: `[Steam Name]`, `[Xbox Name]`, `[PSN Name]`, `[Epic Name]`, or
`[Account Name]` when the platform isn't reported (e.g. Left posts after the connection has closed). An unrecognised
platform shows as `[Account Name (<raw value>)]` so it can be added to `AccountLabel()`.

## Behavior

After the engine's login checks, PlayerLogin queries the character and ban record on the game thread before spawn.
An unavailable record check blocks spawn and disconnects the player so they can retry. Background record writes,
reconciliation and verification still run on the database worker.

If the database host doesn't answer at all, one login waits up to 5 s on the game thread; logins and commands in the
next 15 s are then refused at once instead of waiting again. A record write that fails is repeated every 5 s until the
database takes it, also after the player has left, and never over a newer record. A server restart ends that.

| Situation on login | Result |
|---|---|
| Banned | Spawn is blocked, and the login refusal dialog shows the configured ban reason |
| No record, has character here | Recorded here (backfill) |
| No record, no character here | Free to create or download; recorded once the character exists |
| Recorded here | Normal login; record refreshed, in-transit cleared |
| Recorded elsewhere, has a character here | Duplicate copy: never spawns. Held on character creation; "Login refused" dialog with "registered on X", OK returns them to the main menu (server kick ~23 s later if left open) |
| Recorded elsewhere, no character here | Normal flow, no message (they may be arriving by transfer). Downloading a transferred character works (record moves here); creating a character is refused and returns them to the creation screen with the "last seen on X" message |
| Recorded elsewhere and in transit, character here now but not when they last joined | Their own character: the download finished, but they left before spawning. Recorded here, normal login. Remembered in `arrivals-<server key>.json` next to the plugin, so it also works after a restart or crash of the map |
| Database away | Never spawns. Held on character creation with "Character records are temporarily unavailable", OK returns them to the main menu |

The plugin never opens the "Download ARK Survivor" screen itself; that only appears through the game's own transfer flow.

ASA's kick drops the client with "lost connection" and no reason, so the reason is always shown first:
a center-screen dialog (the game's own notification dialog) plus a chat message. Blocked creations get a
"Character creation blocked" dialog whose OK keeps them on the creation screen. Uploads remain blocked while an
in-game kick is pending.

Obelisk upload marks the record in transit. Arrival on any server moves it there.

While the player is online on the server that holds the record, the row's `name` (character name) and
`tribe_name` are kept current (written when either changes, checked every 5 s). Other plugins read them to
show offline players by name. Rows written before this existed fill in the next time the player is online.

### Verification (owning server only)

Every `IntervalMinutes` (first run `StartupDelayMinutes` after boot) a server checks only the rows
recorded against itself, and removes a row only when **all** of these hold:
not in transit, player not online, `last_seen` older than `GraceMinutes`, and no
`<eosID>.arkprofile` in the profile folder. The delete is conditional on `last_seen` being unchanged,
so a login racing the check wins. Each removal is written to `verification_log` and the plugin log.

Safety: verification is skipped entirely if the profile folder has no `.arkprofile` files
(wrong path, mid-restore), and removes at most `MaxRemovalsPerRun` rows per pass.

`StaleEntryDays` (0 = off): a record untouched for that many days stops locking the player.
Leave it at 0: a returning player could otherwise create a second character while the old one still exists.
Reset returning players by hand (`playerlogin.reset`), and when retiring a map clear its rows in one go:
`DELETE FROM characters WHERE server_key='OldMap';`

## Build

**Shared API checkout (optional):** the project builds against `extern\AsaApi` by default. To build several plugins against one shared AsaApi checkout instead, set the MSBuild property `AsaApiDir` to that folder, for example in a `Directory.Build.props` placed above the repo; the submodule then doesn't need to be checked out.

`ASA/` is a self-contained Visual Studio solution. AsaApi is a git submodule at `ASA/extern/AsaApi`. Clone with submodules:
```
git clone --recurse-submodules https://github.com/bushome/PlayerLogin.git
```
or, in an existing clone:
```
git submodule update --init --recursive
```
1. Open `ASA/PlayerLogin.sln` in Visual Studio 2026 and build **Release | x64**.
   vcpkg (manifest mode, `vcpkg.json`) installs libmariadb and fmt on the first build.
2. The build assembles `ASA/out/PlayerLogin/`: `PlayerLogin.dll`, `PlayerLogin.pdb`, `config.json`,
   `config.commented.json` and `PluginInfo.json`, the whole plugin folder. It also writes `ASA/out/PlayerLogin.dll.arkapi`
   for release staging. Restart the server to replace the DLL.
   `playerlogin.reload` continues to apply configuration changes.

The project links `extern/AsaApi/out_lib/AsaApi.lib`, which is not in the AsaApi repo: build
`extern/AsaApi/AsaApi.sln` (Release, x64) or copy `AsaApi.lib` from the [AsaApi release](https://github.com/bushome/AsaApi/releases).
To build against a newer AsaApi: `cd ASA/extern/AsaApi && git pull`, then commit the submodule bump.

### Layout

| Path | Contents |
|---|---|
| `src/` | `PlayerLogin.cpp`, `Database.h` (MariaDB worker), `Discord.h` (webhooks) |
| `configs/` | `config.json`, `config.commented.json`, `PluginInfo.json` |
| `sql/` | `schema.sql` (the plugin creates these tables itself) |
| `extern/AsaApi/` | AsaApi submodule |
| `out/` | Build output (ignored by git) |

### Build notes (apply to any AsaApi plugin)

- VS 2026's bundled vcpkg requires `builtin-baseline` in `vcpkg.json`. Use the same baseline as AsaApi's own `vcpkg.json` so shared libraries (fmt) are the same version.
- Project settings: Character Set = Unicode (AsaApi's UE headers need a 2-byte TCHAR), C++20, `/MD`, vcpkg "Use Static Libraries" + "Use Dynamic CRT" (= `x64-windows-static-md`, so dependencies link into the plugin DLL).
- AsaApi's `UnrealString.h` includes `<fmt/format.h>`: add `fmt` to `vcpkg.json`.
- Don't define `WIN32_LEAN_AND_MEAN`; AsaApi's `Base.h` already does.
- Include dirs: `extern/AsaApi/AsaApi/Core/Public` and `extern/AsaApi/AsaApi/Core/Public/API/UE`.

## Verified

Tested on a dedicated test server, then on the live cluster. `playerlogin.reload` and the `src/`, `configs/`,
`extern/`, `out/` project layout were added after this testing.


| Area | Result |
|---|---|
| Startup: server key, profile path, database connection | Pass |
| Backfill on login (fresh table and after reset) | Pass |
| Duplicate login: never spawns, dialog with reason, OK returns to main menu | Pass |
| Blocked creation: returned to the creation screen with the "last seen on X" dialog; download screen never forced | Pass |
| Timed and permanent bans, unban, kick on ban while online | Pass |
| `LastSeen` over RCON, including the crosschat bot's Last Login button | Pass |
| `reset` | Pass |
| Exclusions | Pass |
| Verification (startup delay, grace, removal, `verification_log`, Discord post) | Pass |
| Live obelisk transfers: one upload post, one arrival post, record moves (ItemsPlus double upload call handled) | Pass |
| Discord: joined / left / created / transfers / duplicates / moderation | Pass |

