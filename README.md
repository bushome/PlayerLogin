```
██████╗ ██╗      █████╗ ██╗   ██╗███████╗██████╗ 
██╔══██╗██║     ██╔══██╗╚██╗ ██╔╝██╔════╝██╔══██╗
██████╔╝██║     ███████║ ╚████╔╝ █████╗  ██████╔╝
██╔═══╝ ██║     ██╔══██║  ╚██╔╝  ██╔══╝  ██╔══██╗
██║     ███████╗██║  ██║   ██║   ███████╗██║  ██║
╚═╝     ╚══════╝╚═╝  ╚═╝   ╚═╝   ╚══════╝╚═╝  ╚═╝
                                                 
██╗      ██████╗  ██████╗ ██╗███╗   ██╗          
██║     ██╔═══██╗██╔════╝ ██║████╗  ██║          
██║     ██║   ██║██║  ███╗██║██╔██╗ ██║          
██║     ██║   ██║██║   ██║██║██║╚██╗██║          
███████╗╚██████╔╝╚██████╔╝██║██║ ╚████║          
╚══════╝ ╚═════╝  ╚═════╝ ╚═╝╚═╝  ╚═══╝   
  ooo,    .---.
 o`  o   /    |\________________
o`   'oooo()  | ________   _   _)
`oo   o` \    |/        | | | |
  `ooo'   `---'         "-" |_|
                                
```
Cluster character location tracking for ARK servers: one character per player across the
cluster, duplicate prevention, timed/permanent bans and `LastSeen` lookups, backed by MariaDB.
Discord webhook logging for logins, transfers, blocked duplicates and moderation.

**Status: complete.** Both versions are tested and running in production.
No new feature sets will be added beyond what is presented here. 

**Last maintenance release before the server API's fmt/spdlog update.** Version 1.4 works on every API version and
fork that uses the old spdlog 0.16 / fmt 4.1, and stays available under Releases. The updated API is planned to keep
loading plugins built for the old one. Once the next version of this plugin is out, 1.4 is marked as deprecated and
gets no more patches.

| Folder | Game | Server API (submodule) | Player key |
|---|---|---|---|
| [`ASA`](ASA/README.md) | ARK: Survival Ascended | [AsaApi](https://github.com/bushome/AsaApi) at `ASA/extern/AsaApi` | EOS ID |
| [`ASE`](ASE/README.md) | ARK: Survival Evolved | [AseApi, Aquatica build](https://github.com/bushome/AseApi-Aquatica) at `ASE/extern/AseApi` | SteamID64 |

Each folder is a self-contained Visual Studio solution. Clone with submodules:

```
git clone --recurse-submodules https://github.com/bushome/PlayerLogin.git
```

or, in an existing clone:

```
git submodule update --init --recursive
```

Each game's cluster uses its own MariaDB database. The table layout is the same apart from the
player key column (`eos_id` on ASA, `steam_id` on ASE). `src/Database.h` is the same in both folders;
`src/PlayerLogin.cpp`, `src/Discord.h` and the project files differ by API. Install, commands,
configuration, behavior and build steps are in each folder's README.

## Version 1.4

[Download](https://github.com/bushome/PlayerLogin/releases/tag/v1.4). ASA and ASE. Existing configs and databases keep working.

- A database outage while a player arrives no longer leaves their character recorded on the old server: the record is written once the database is back.
- A failed connection can no longer record a player on a blank server.
- While the database host does not answer, only the first login waits for it; later ones do not stall the map.
- An error in a login, creation, upload or logout check is logged and can no longer stop the server.
- A long ban reason with special characters is no longer refused by the database.
- `config.json` may contain comments.

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

Coding conventions and the review and testing process: [bushome/standards](https://github.com/bushome/standards).
