# Suicide Survival Bots

> 🇩🇪 [Deutsche Version](README.de.md)

AI bots for [**Suicide Survival**](https://www.moddb.com/mods/suicide-survival), the Half-Life 2: Deathmatch (HL2DM) Source mod by 2nd Sky from 2008. Play the mod offline against bots, or fill up your server when players are missing.

**[Download the latest release](https://github.com/Mayo0x0/Suicide-Survival-Bots/releases/latest)** · [Installation](#installing-into-the-mod) · [In-game usage](#in-game-usage)

Suicide Survival shipped no bot support and the mod's `server.dll` source was never released. This project adds full autonomous bots — they spawn, navigate, aim, fire, detonate themselves, push physics props out of the way, and re-target on the fly — through a combination of a Metamod:Source plugin (C++) and small SourceMod helpers (SourcePawn).

## Status

- ✅ **Phase 1**: Bots join the server and spawn into the correct team (Suiciders / Survivors)
- ✅ **Phase 2**: Autonomous behavior — movement, aim, fire, self-detonation, respawn
- ✅ Aim noise + reaction-time simulation
- ✅ Dynamic target re-evaluation (always closest enemy, with anti-jitter hysteresis)
- ✅ Stuck detection with 360° radial-push recovery
- ✅ Auto-jump during stuck recovery (mantle curbs)
- ✅ Survivor ammunition-seeking behavior
- ✅ Line-of-sight check before firing / detonating
- ✅ Quota system (auto-fill server with bots)
- ✅ Difficulty presets (`easy`/`medium`/`hard`)
- ✅ Waypoint system with in-game recorder + visualizer
- ✅ **Direct VPhysics push** — bots can shove physics props (bushes, crates) realistically (forensically reverse-engineered)
- ✅ Per-prop "curb hop" — props stuck on small lips get a one-shot vertical boost
- ✅ A\* pathfinding over an auto-linked waypoint graph, automatic waypoint generation
- ✅ Perception — bots must see (FOV + line of sight) or hear enemies, remember their last position and search
- ✅ Per-bot personality (aim / reaction / speed spread), Suicider zigzag + route flanking + ambush from cover + pincer attacks, footstep hearing, Survivor strafing + retreat
- ✅ Proactive jumping over knee-high obstacles
- ✅ Bots hear gunfire, react to being hit; Survivors take up vantage points with wide sight lines
- ✅ Team tactics (built in, off by default): Suiciders wait for their pack, idle Survivors stay together
- ✅ Unattended test runs on a headless dedicated server (`tools/run_scenario.py`), regression suite over all maps (`tools/regression.py`), A/B comparison of cvar sets (`tools/ab_test.py`)

## Architecture

Suicide Survival is a 2008 HL2:DM mod with a custom closed-source `server.dll`. This makes botting unexpectedly painful:

| Obstacle | Workaround |
|---|---|
| SourceMod hooks don't install reliably (no matching gamedata) | Drive bots from a Metamod plugin instead |
| `engine->CreateFakeClient()` doesn't set `FL_FAKECLIENT` on the player entity → `IBotManager::GetBotController()` returns NULL | Small SourceMod plugin (`ss_flagfix.smx`) hooks `OnClientPutInServer` and sets the flag directly via `SetEntProp` |
| `IBotManager::CreateBot()` crashes the mod | Use only `engine->CreateFakeClient()` + flag-fix |
| No SDKCall support — `AcceptEntityInput`, `TeleportEntity`, `ActivateEntity` all fail | Bypass entirely; use direct netprop writes and direct vphysics calls |
| Engine's `PerformObstaclePushaway` isn't compiled into SS, so bots can't shove props | `ss_botpush.smx` looks up the `m_pPhysicsObject` datamap offset (`FindDataMapInfo`) once per map; the MM plugin reads the pointer from each prop and calls `IPhysicsObject::AddVelocity()` directly |
| Which `IPhysicsObject` interface version does SS use? V30 or V32? | Identified once by reading Mass back through both vtable layouts: SS uses V32 |

```
Suicide Survival Server
├── bin/server.dll              (Custom 2008, no sources — unchanged)
├── addons/
│   ├── metamod.vdf             ← loads MM:S
│   ├── metamod/                ← Metamod:Source 1.11
│   │   └── ss_bots_mm.vdf      ← loads our plugin
│   ├── ss_bots_mm.dll          ← C++ MM plugin (this project)
│   └── sourcemod/              ← SourceMod 1.11
│       └── plugins/
│           ├── ss_flagfix.smx     ← FL_FAKECLIENT setter (essential)
│           ├── ss_botpush.smx     ← hands the physics offset to the MM plugin (needed for pushing)
│           ├── ss_botmenu.smx     ← in-game bot menu (`ss_bot_menu`)
│           └── ss_propobserve.smx ← forensic prop observer (optional)
```

## Repository layout

```
suicide_survival_bots/
├── README.md                   (this file, English)
├── README.de.md                (German translation)
├── LICENSE                     (PolyForm Noncommercial 1.0.0 — our code)
├── .gitignore
├── ss_bots_mm/                 ← MM plugin sources (in git)
│   ├── ss_bots_mm.cpp          ← plugin core: load, hooks, frame loop, bot management, cvars
│   ├── ai.cpp                  ← perception, targeting, stuck recovery, movement
│   ├── waypoints.cpp           ← waypoints, A* graph, generation, route drawing
│   ├── push.cpp                ← VPhysics prop pushing
│   ├── telemetry.cpp           ← telemetry log + cmd.txt inbox
│   ├── commands.cpp            ← console commands, ss_bot_help
│   ├── ss_bots_mm.h / bot_common.h ← shared includes, cvars, helpers, trace filters
│   ├── bot_math.h              ← SDK-free math (A*, movement) - unit-tested
│   ├── tests/test_bot_math.cpp ← unit tests for bot_math.h
│   ├── engine_wrappers.h
│   ├── ss_bots_mm.vdf
│   ├── product.version
│   ├── AMBuildScript
│   └── configure.py
├── cfg/ss_bots_mm.cfg          ← settings template (in git)
├── waypoints/                  ← flood-fill waypoints for 11 maps (in git, shipped in the release)
├── tools/                      ← telemetry analyzer (Python) + self-check
├── sourcemod_plugins/          ← SP plugin sources (in git)
│   ├── scripting/              ← ss_flagfix.sp, ss_botpush.sp, ss_botmenu.sp, ss_propobserve.sp
│   ├── translations/
│   └── gamedata/
├── metamod-source/             ← external, NOT in git (cloned at setup)
└── hl2sdk-orangebox/           ← external, NOT in git (cloned at setup)
```

## Build prerequisites

- Windows 10 / 11
- **Visual Studio 2022 Community** with workload "Desktop development with C++" (32-bit toolset is enough)
- **Python 3.10+** with pip
- **Git**
- A Suicide Survival installation (Steam AppID 218 / HL2:DM-based)

## First-time setup

```cmd
:: Install the AMBuild build system
pip install git+https://github.com/alliedmodders/ambuild.git --user

:: Clone external dependencies (NOT tracked in git)
git clone https://github.com/alliedmodders/metamod-source.git
git clone --branch orangebox https://github.com/alliedmodders/hl2sdk.git hl2sdk-orangebox

:: Important: Metamod:Source must be on a v16-API-compatible commit
::            (matches the Metamod binary inside the mod, dev-build 1221)
cd metamod-source
git fetch --unshallow
git checkout 4fe356b
cd ..
```

## Building the MM plugin

In a **VS 2022 x86 Native Tools Command Prompt** (important — not a regular cmd):

```cmd
cd ss_bots_mm
mkdir build
cd build
python ..\configure.py --sdks=ep2 --enable-optimize
ambuild
```

Success leaves `build/ss_bots_mm/ss_bots_mm.dll` (~800 KB).

## Building the SourcePawn plugins

The SourceMod compiler `spcomp.exe` lives in `<mod>/addons/sourcemod/scripting/`. After copying the `.sp` files there:

```cmd
cd "<mod>\addons\sourcemod\scripting"
spcomp.exe ss_flagfix.sp     -o "..\plugins\ss_flagfix.smx"
spcomp.exe ss_botpush.sp     -o "..\plugins\ss_botpush.smx"
spcomp.exe ss_botmenu.sp     -o "..\plugins\ss_botmenu.smx"
spcomp.exe ss_propobserve.sp -o "..\plugins\ss_propobserve.smx"
```

## Installing into the mod

Adjust the path as needed:

```cmd
set SS_DIR=C:\path\to\SuicideSurvival\SuicideSurvival

copy /y ss_bots_mm\build\ss_bots_mm\ss_bots_mm.dll   "%SS_DIR%\addons\"
copy /y ss_bots_mm\ss_bots_mm.vdf                    "%SS_DIR%\addons\metamod\"
copy /y sourcemod_plugins\scripting\ss_flagfix.sp    "%SS_DIR%\addons\sourcemod\scripting\"
copy /y sourcemod_plugins\scripting\ss_botpush.sp    "%SS_DIR%\addons\sourcemod\scripting\"
copy /y sourcemod_plugins\scripting\ss_botmenu.sp    "%SS_DIR%\addons\sourcemod\scripting\"
copy /y sourcemod_plugins\scripting\ss_propobserve.sp "%SS_DIR%\addons\sourcemod\scripting\"
copy /y sourcemod_plugins\translations\*.txt         "%SS_DIR%\addons\sourcemod\translations\"
mkdir "%SS_DIR%\addons\sourcemod\gamedata\core.games\custom"
copy /y sourcemod_plugins\gamedata\*.txt             "%SS_DIR%\addons\sourcemod\gamedata\core.games\custom\"
copy /y cfg\ss_bots_mm.cfg                           "%SS_DIR%\cfg\"
:: Then compile the .sp files as shown above.
```

Plus you need Metamod:Source and SourceMod themselves installed in the mod — see [Distribution](#distribution--github-release) below.

## In-game usage

After loading a map, `meta list` should show:

```
[01] SourceMod              1.11.0  by AlliedModders LLC
[02] Suicide Survival Bots (MM)  2.8.1   by ss_bots
[03] SDK Tools              1.11.0  by AlliedModders LLC
```

Run **`ss_bot_help`** in the console at any time for a complete categorized command reference.

### Bot menu

Bind the menu to a free key once (the game remembers it), then manage the bots with the number keys 1-7:

```
bind b ss_bot_menu
```

It adds and removes bots, fills the server up automatically, sets difficulty and tactics, switches the bot AI, and shows, generates and saves waypoints. Press the key again to close it. On a listen server only the host may use it, on a dedicated server SourceMod admins with the config flag. The texts are English or German, depending on the player's language. Changes last until the game is closed; for permanent settings use `cfg/ss_bots_mm.cfg`. Adding or removing bots by hand switches the automatic fill (`ss_bot_quota`) off, because it would undo the change.

If the menu only shows up behind the ESC key, `gamedata/core.games/custom/suicidesurvival.txt` is missing.

The mod ships without the fonts for such menus, so the text stays invisible until you add them once to `resource/ClientScheme.res` (inside the `{` after `Fonts`, game closed). Every player who wants to use the menu needs this:

```
"MenuTextFont"        { "1" { "name" "Verdana" "tall" "9" "weight" "700" "antialias" "1" } }
"MenuItemFont"        { "1" { "name" "Verdana" "tall" "9" "weight" "700" "antialias" "1" } }
"MenuItemFontPulsing" { "1" { "name" "Verdana" "tall" "9" "weight" "700" "antialias" "1" } }
```

### Most-used commands

| Command | Description |
|---|---|
| `ss_bot_add [survivor\|suicider\|auto]` | Add one bot |
| `ss_bot_addmany <n> [team]` | Add several |
| `ss_bot_kickall` | Kick every bot we spawned |
| `ss_bot_list` | List bots + state |
| `ss_bot_ai [0\|1]` | Toggle AI |
| `ss_bot_preset easy\|medium\|hard` | Difficulty preset |
| `ss_waypoint_trace [0\|1]` | Auto-record waypoints while you walk |
| `ss_waypoint_visible [0\|1]` | Render waypoints as boxes |
| `ss_waypoint_save` | Persist waypoints to disk |
| `ss_bot_trail [0\|1]` | Color-coded breadcrumb trail per bot |
| `ss_bot_path [0\|1]` | Draw each bot's planned A\* route |
| `ss_waypoint_generate [spacing]` | Create waypoints automatically |
| `ss_waypoint_delete [index]` | Delete the nearest waypoint (or by index) |
| `ss_bot_telemetry 0\|1` | Write the analysis log (see Debugging) |
| `ss_bot_mark <text>` | Marker in the log at your position |
| `ss_botpush_status` | Show push parameters |
| `ss_botpush_debug 0\|1` | Verbose push log |

### Selected cvars

| ConVar | Default | Meaning |
|---|---|---|
| `ss_bot_quota` | 0 | Auto-fill server up to N players (0 = off) |
| `ss_bot_aim_error_deg` | 2.0 | Peak aim error in degrees |
| `ss_bot_reaction_ticks` | 15 | Reaction delay before first shot |
| `ss_bot_los_check` | 1 | Require LOS before firing |
| `ss_bot_target_assign` | 0 | 0 = always nearest, 1 = round-robin distribution |
| `ss_bot_suicider_detonate_range` | 150 | Detonation distance (about 220 is the edge of the blast and rarely kills) |
| `ss_bot_survivor_fire_range` | 2000 | Survivor max fire range |
| `ss_botpush_vel_per_tick` | 80 | Push velocity per tick (u/s) |
| `ss_botpush_max_speed` | 90 | Fastest speed (u/s) bots push a prop to, however many push it. 90 = like a human, 0 = no limit |
| `ss_botpush_radius` | 75 | Push sphere radius |
| `ss_botpush_curb_boost` | 90 | Vertical hop when prop stuck on curb |
| `ss_botpush_stuck_ticks` | 10 | Ticks before bot is flagged stuck → 360° radial push |
| `ss_bot_perception` | 1 | 1 = bots must see/hear enemies; 0 = they always know where everyone is |
| `ss_bot_fov_deg` / `ss_bot_hearing_range` / `ss_bot_memory_seconds` | 120 / 400 / 6 | Vision cone, hearing radius, how long a lost enemy is remembered |
| `ss_bot_skill_variance` | 0.3 | Per-bot spread of aim, reaction and speed |
| `ss_bot_flank_variance` | 0.6 | Suiciders spread over different routes |
| `ss_bot_suicider_zigzag` / `ss_bot_survivor_strafe_speed` | 180 / 160 | Sideways weave / dodge speed (0 = off) |
| `ss_bot_gunfire_hearing_range` | 1500 | Bots notice a shot fired within this range (0 = off) |
| `ss_bot_suicider_ambush` / `ss_bot_suicider_ambush_range` | 1 / 500 | A Suicider its target sees from afar first sneaks to a hidden spot beside or behind it (within the range), then rushes |
| `ss_bot_suicider_pincer` / `ss_bot_pincer_radius` / `ss_bot_pincer_wait_seconds` | 1 / 450 / 8 | Suiciders sharing a target spread around it at this distance, wait until all are in position (at most this long), then rush together |
| `ss_bot_footstep_hearing_range` | 800 | Bots hear a sprinting enemy within this range, wherever they look (0 = off). Suiciders don't sprint while sneaking up |
| `ss_bot_ammo_topup_threshold` / `ss_bot_ammo_topup_radius` | 4 / 400 | Survivors with at most this many bolts grab ammo lying this close on the way |
| `ss_bot_survivor_vantage` | 1 | Idle Survivors move to a nearby waypoint with wide sight lines (needs waypoints) |
| `ss_bot_team_tactics` | 0 | 1 = Suiciders wait for their pack (`ss_bot_pack_lead`, `ss_bot_pack_wait_seconds`), idle Survivors stay together (`ss_bot_survivor_group_distance`) |

Put your settings in `<mod>/cfg/ss_bots_mm.cfg`; the plugin executes it on every map start (template in this repo).

## Debugging: telemetry log + live commands

```
ss_bot_telemetry 1             # start logging (one file per map)
ss_bot_mark bot hangs at gate  # drop a marker at your position while playing
ss_bot_telemetry 0             # stop
```

The log goes to `<mod>/addons/ss_bots_mm/logs/<map>_<date>_<time>.jsonl`, one JSON object per line: a session header, the waypoint graph, a snapshot of every player each `ss_bot_telemetry_interval` ticks (bots: state, target, seen or not, believed position, current waypoint, route goal, intended movement, buttons, stuck counters, props pushed) and events (`target`, `repath`, `wp_reached`, `stuck`, `forget`, `wander`, `attack`, `death`, `spawn`, `mark`, `cmd`). It is flushed once per second, so it can be read while the game runs.

```
python tools/analyze_telemetry.py "<mod>/addons/ss_bots_mm/logs"            # newest log
python tools/analyze_telemetry.py <log.jsonl> --since 60 --bot Shrub_01     # last minute, one bot
```

prints a per-bot table, problem hotspots and findings (blocked bots, stuck loops, A* plans without route, split or isolated waypoints, target oscillation, attacks without sight) and saves a top-down PNG next to the log: waypoint graph, bot tracks, stuck/blocked/no-route spots, deaths and your marks. Requires Python 3 with matplotlib. Self-check: `python tools/test_analyze_telemetry.py`. Plugin math (A*, movement) has its own unit tests: in a VS x86 Native Tools prompt, `cd ss_bots_mm\tests` and `cl /nologo /EHsc /W4 /I.. test_bot_math.cpp && test_bot_math.exe`.

**Unattended test runs:** `tools/run_scenario.py` starts the mod's dedicated server (`srcds.exe`, no graphics) with `-condebug`, waits for the map, adds bots through the inbox, records telemetry, quits the server and prints the analysis. It exits with code 2 if the server crashed.

```
set SS_GAME_DIR=<folder with srcds.exe>
python tools/run_scenario.py --map ss_outback --suiciders 3 --survivors 3 --duration 120
python tools/run_scenario.py --map ss_garden2 --set ss_bot_waypoint_autogen=0 --cmd ss_waypoint_generate
```

**Regression suite:** `tools/regression.py` runs that scenario (waypoints on, 3 vs 3, 90 s) on every map in `waypoints/` and prints PASS/FAIL per map: no crash, at least one detonation and 80 % of them going off, at least 2 kills, no bot stuck more than 10 times a minute, at most 20 % A* plans without a route. A single run is noisy, so a failing map runs again and the majority of `--runs` (default 3) decides. Takes about 16 minutes when all pass; exit code 1 if a map failed. Self-check: `python tools/test_regression.py`.

**A/B test:** `tools/ab_test.py` runs each map with two cvar sets (`--a`, `--b`), `--runs` times each (default 3, 4 vs 2, 120 s), and prints the median Suicider kills, Survivor kills and detonations per map and overall. Self-check: `python tools/test_ab_test.py`.

**Batch waypoint generation:** `tools/generate_waypoints.py` generates waypoints for every installed map that has none (`--force`: all maps, old file kept as `.bak`; `--to-repo`: copy into `waypoints/`). The plugin already does this on the first load of such a map (`ss_bot_waypoint_autogen`); the script is for doing all maps in advance or after a generator change.

```
python tools/regression.py
python tools/regression.py --maps ss_outback ss_greenFog --duration 120
python tools/ab_test.py --a ss_bot_suicider_pincer=0 --b ss_bot_suicider_pincer=1 --maps ss_outback ss_castleyard_v2
python tools/generate_waypoints.py --force --to-repo
```

**Live commands:** lines written to `<mod>/addons/ss_bots_mm/cmd.txt` are executed as server console commands once per second (then the file is removed), e.g. `echo ss_bot_add suicider >> cmd.txt`. Turn off with `ss_bot_inbox 0`.

## Generating waypoints automatically

```
ss_waypoint_generate           # flood-fill from spawn points + live players (spacing: ss_bot_waypoint_gen_spacing, default 128)
ss_waypoint_visible 1          # check boxes + yellow links
ss_waypoint_save
```

The generator walks a grid outward from every spawn point (`info_player_*`) and live player. A grid step is accepted when a player hull fits (flat, or up a step/ledge of at most 72 u), lands on walkable floor (slope <= 45 deg, drop <= 200 u, no water) and a player can stand there. Players and pushable props are ignored. It replaces the current set and is not saved until `ss_waypoint_save`.

With `ss_bot_waypoints_enabled 1` and `ss_bot_waypoint_autogen 1` (default), a map **without** a waypoint file gets generated and saved automatically on its first frame. Expect a short hitch once per map.

Not detected: doors, ladders, jump-only routes, damage triggers (`trigger_hurt`). Fix those spots by hand: remove bad waypoints with `ss_waypoint_delete` (nearest to you, or by index from `ss_waypoint_list`) and add missing ones with the recorder below. If the log says it hit 2048 waypoints, raise `ss_bot_waypoint_gen_spacing`.

## Recording waypoints for a new map

```
ss_bot_ai 0                    # disable AI so nothing chases you
ss_waypoint_visible 1
ss_waypoint_trace 1            # start recording
# walk the map — focus on chokepoints, doorways, corners, narrow passes
ss_waypoint_trace 0            # stop
ss_waypoint_save               # write to disk
ss_bot_ai 1
```

File: `<mod>/addons/ss_bots_mm/waypoints/<mapname>.txt`. The release ships ready-made files for ss_an_arena_dev, ss_castleyard_v2, ss_garden2, ss_gardenpanic_b1, ss_greenfield, ss_greenFog, ss_outback, ss_park_final, ss_plaza_4, ss_siege_alpha_playable and ss_superGreen (repo folder `waypoints/`); extracting it overwrites your own files of the same name.

**Jump pads:** a `trigger_push` that throws players across a gap (e.g. the ballista on ss_siege_alpha_playable, from GameBanana) becomes a one-way link from the waypoint behind the pad to the predicted landing spot. Bots walk onto the pad on its center line and hold course while in the air. The server console logs each pad found (`jump pad at ...`).

Waypoint navigation is on by default; turn it off with `ss_bot_waypoints_enabled 0`.

**How routing works**: waypoints are linked automatically when they are at most `ss_bot_waypoint_link_distance` (default 256) apart and a player-sized box fits between them. Pushable props and players don't block a link; walls, static props and steps higher than 72 u do. A bot that can't see its target runs A\* from the waypoint nearest to it to the waypoint nearest to the target and walks the route, re-planning every `ss_bot_waypoint_repath_ticks` (default 33 ≈ 0.5 s). Bots with line-of-sight to their target skip the network entirely. If the graph has no route, the old nearest-toward-target pick is used.

**Placement strategy**: record **connected chains** along the routes bots should use — through doorways, around corners and obstacles — so every waypoint has a neighbor within 256 u. With `ss_waypoint_visible 1` the links are drawn as yellow lines (after recording is stopped); a waypoint without lines is isolated and needs a neighbor. Wide-open areas still need only a sparse chain.

## Distribution / GitHub release

### License situation

| Component | License | Can we bundle in our release? |
|---|---|---|
| Our plugin code (this repo) | PolyForm Noncommercial 1.0.0 (see `LICENSE`) | ✅ Yes — `LICENSE` file must travel with every copy, see "Required Notice" in `LICENSE` |
| Metamod:Source binary | GPL v3 + Valve exception | ✅ Yes — must include MM:S `LICENSE.txt` + link to source |
| SourceMod binary | GPL v3 + Valve exception | ✅ Yes — must include SM `LICENSE` + link to source |
| HL2 SDK | Valve SDK license | ❌ No (developer-only, also not needed at runtime) |
| Suicide Survival mod files | 2nd Sky proprietary | ❌ No — users provide their own copy |

**About our PolyForm Noncommercial license**: anyone can use, modify, and redistribute this for personal / hobby / educational use — including bundling with the noncommercial mods/tools listed above. Selling it or rolling it into a commercial product is not permitted. The license's "Required Notice" must travel with every copy (a one-line attribution pointing back to the source).

**About GPL bundling with our PolyForm code**: there is no conflict. GPL only triggers if MM:S/SM source code becomes part of a derived work that we then distribute. We don't ship MM:S/SM source — we just ship their compiled binaries next to ours, and each binary is an independent program loaded by the engine. That's "aggregate distribution" and is fine under both GPL and PolyForm.

**Recommendation**: link to the official Metamod:Source and SourceMod downloads in your release notes rather than bundling them. Reasons: (a) users get the freshest version and security fixes, (b) you avoid having to push a new release every time MM/SM update, (c) you sidestep any GPL-compliance edge cases.

If you do want a one-click "drop-in" bundle, include:
- The `LICENSE` / `LICENSE.txt` from each project
- A clear note in your `README` about each component's origin and a link to its source
- The exact version you bundled (so users can see what they're getting)

### Files to ship in the release ZIP

A minimal **runtime bundle** for end-users (the "just drop into your mod folder" archive) is:

```
ss_bots_release/
├── README.md                          ← yours, explaining what to do
├── LICENSE                            ← yours (MIT)
├── THIRD-PARTY-LICENSES.md            ← MM:S + SM license notices if bundling them
├── cfg/
│   └── ss_bots_mm.cfg                 ← optional settings, run on every map start
└── addons/
    ├── ss_bots_mm.dll                 ← compiled MM plugin (x86, 32-bit)
    ├── ss_bots_mm/waypoints/          ← waypoint files per map
    ├── metamod/
    │   └── ss_bots_mm.vdf             ← MM loader for our plugin
    └── sourcemod/
        ├── scripting/
        │   ├── ss_flagfix.sp          ← source (so users can re-compile)
        │   ├── ss_botpush.sp
        │   ├── ss_botmenu.sp
        │   └── ss_propobserve.sp
        ├── translations/ss_botmenu.phrases.txt
        ├── gamedata/core.games/custom/suicidesurvival.txt
        └── plugins/
            ├── ss_flagfix.smx         ← compiled SP plugin
            ├── ss_botpush.smx
            ├── ss_botmenu.smx
            └── ss_propobserve.smx
```

A separate **source bundle** (GitHub auto-generates this for tagged releases):

```
ss_bots_mm/        — full MM plugin source
sourcemod_plugins/ — .sp sources
README.md          README.de.md   LICENSE   .gitignore
```

### Optional: bundle Metamod:Source + SourceMod too

If you want a true one-archive install, add their distribution archives unzipped into the same `addons/` tree:

```
addons/
├── metamod.vdf                          ← from MM:S download
├── metamod/                             ← from MM:S download
│   ├── bin/server.dll                   ← MM:S core binary
│   └── ...
├── sourcemod/                           ← from SM download
│   ├── bin/...
│   ├── extensions/...
│   ├── gamedata/...
│   └── ...
└── (our files as above)
```

Include the redistributed projects' `LICENSE` files inside their respective folders. State the bundled versions in your `THIRD-PARTY-LICENSES.md` and link to their source repos.

## Troubleshooting

| Symptom | Fix |
|---|---|
| `meta list` doesn't show the plugin | `ss_bots_mm.vdf` must be in `addons/metamod/`, not `addons/` |
| Loads but says "Plugin requires newer Metamod version (17 > 16)" | Wrong Metamod build. `git checkout 4fe356b` in `metamod-source/` and rebuild |
| Bots don't move (`ctrl=no` in `ss_bot_list`) | `ss_flagfix.smx` isn't running. Check `sm plugins list` |
| Props don't move when bots push | Run `ss_botpush_status`: `offset` must be `ok` (else `ss_botpush.smx` isn't loaded) and `mode` must be `velocity` (force-mode is dampened to zero in SS) |
| Bots clip through trees / unpushable objects | Don't increase `ss_botpush_radius` past ~100; large values cause false-positive collisions |
| Bots get stuck between two props | Should auto-recover via 360° push after `ss_botpush_stuck_ticks` (default 10). Lower it to react faster |

## Credits & history

- **Plugin code**: PolyForm Noncommercial 1.0.0 — written by Mayo0x0 with the help of Claude (Anthropic)
- **Base scaffolding**: Metamod:Source sample plugin (zlib/MIT-like, AlliedModders LLC)
- **HL2 SDK**: Valve Corporation (build-time only)
- **Suicide Survival mod**: 2nd Sky (2008) — not redistributed by this project

This project is the result of a long forensic reverse-engineering session — the README in `docs/` walks through how we discovered SS uses the V32 vphysics interface, how we identified `m_pPhysicsObject` as a `FIELD_CUSTOM` datamap entry, and why `ApplyForceCenter` doesn't work on SS-spawned props (sleeping objects ignore force impulses, so we use `AddVelocity` instead).
