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

**Status: complete.** Both versions are tested and running in production. This software will receive only bug fixes for future game state version updates.
No new feature sets will be added beyond what is presented here. 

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

## ASA 1.3 release

[Download ASA v1.3](https://github.com/bushome/PlayerLogin/releases/tag/v1.3) — rebuilt against [AsaApi 3.0](https://github.com/bushome/AsaApi/releases/tag/v3.0). The published ASA ZIP matches the local package by SHA-256; its DLL reports file version `1.3.0.0`, product version `1.3`, and the bundled `PluginInfo.json` reports `1.3`.

- Coordinated ASA build/version update; no new plugin gameplay features are introduced by the version bump. Existing configs and databases should be retained.
- AsaApi's fork release is 3.0, but the plugin-facing API compatibility value remains 2.11. The plugin's existing minimum API requirement has not been raised by this version bump.
- The ASE version and its release cycle are separate from this ASA rebuild.
- Package integrity/version validation is not a substitute for individual live-server regression testing of the rebuilt plugin.

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

Coding conventions and the review and testing process: [bushome/standards](https://github.com/bushome/standards).
