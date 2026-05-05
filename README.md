# Suicide Survival Bots

Bots für den Half-Life 2 Deathmatch Mod **Suicide Survival** (2nd Sky, 2008).

Das Repo enthält:
- `ss_bots_mm/` — ein Metamod:Source Plugin in C++, das Bots spawnen und steuern kann
- `ss_flagfix.sp` (im Game-Install) — ein kleines SourceMod-Hilfsplugin (Quelle wird im Mod-Ordner abgelegt, nicht hier)

## Status

- ✅ **Phase 1**: Bots joinen den Server, spawnen ins richtige Team (Suiciders / Survivors)
- ✅ **Phase 2**: Autonomes Verhalten — laufen, zielen, schießen, sich selbst sprengen, respawnen
- ✅ Aim-Streuung + Reaktionszeit
- ✅ Ziel-Aufteilung (Round-Robin), dynamisches Retargeting nach Bedrohung
- ✅ Stuck-Detection mit Push-Recovery (schiebt Physik-Props beiseite)
- ✅ Survivor-Munitionssuche
- ✅ Line-of-Sight-Check vor Schuss
- ✅ Quota-System (Bot-Server-Auffüllung)
- ✅ Difficulty-Presets (`easy`/`medium`/`hard`)
- ✅ Waypoint-System mit In-Game-Editor + Visualisierung
- ⏳ Vollständige A\*-Navigation (Waypoints sind aktuell "nearest-neighbor", nicht graphbasiert)

## Architektur

Suicide Survival ist eine 2008er HL2:DM-Mod mit eigener `server.dll`, ohne öffentlichen Quellcode. Das macht Bots überraschend schwer:

- SourceMod-Hooks installieren sich nicht zuverlässig (kein passendes Gamedata-Match)
- `engine->CreateFakeClient()` setzt `FL_FAKECLIENT` nicht zuverlässig auf der Player-Entity → `IBotManager::GetBotController()` gibt NULL zurück
- `IBotManager::CreateBot()` ist im Mod kaputt (crasht beim Spawn auf ungültiger Position)

Lösungspfad:
1. **Kleines SourceMod-Plugin** (`ss_flagfix.smx`) hookt `OnClientPutInServer` und setzt `FL_FAKECLIENT` per `SetEntProp` auf `m_fFlags` — damit `IsBot()` true zurückgibt und Controller verfügbar werden.
2. **C++ Metamod-Plugin** (`ss_bots_mm.dll`) macht den Rest: Bot-Spawn via `engine->CreateFakeClient`, Antrieb via `IBotController::RunPlayerMove(CBotCmd)` jeden Tick.

```
Suicide Survival Server
├── server.dll  (Custom 2008, keine Sources)
├── addons/metamod/             ← Metamod:Source 1.11
├── addons/sourcemod/           ← SourceMod 1.11
│   └── plugins/ss_flagfix.smx  ← FL_FAKECLIENT-Setter
├── addons/ss_bots_mm.dll       ← unser Bot-Plugin
└── addons/metamod/ss_bots_mm.vdf
```

## Verzeichnis-Layout

```
suicide_survival_bots/
├── README.md                  (diese Datei)
├── .gitignore
├── ss_bots_mm/                ← unsere Plugin-Sources (in git)
│   ├── ss_bots_mm.cpp
│   ├── ss_bots_mm.h
│   ├── engine_wrappers.h
│   ├── ss_bots_mm.vdf
│   ├── product.version
│   ├── AMBuildScript
│   └── configure.py
├── metamod-source/            ← extern, NICHT in git (siehe Setup)
└── hl2sdk-orangebox/          ← extern, NICHT in git (siehe Setup)
```

## Voraussetzungen

- Windows 10/11
- **Visual Studio 2022 Community** mit Workload "Desktop development with C++" (32-bit-Toolset reicht)
- **Python 3.10+** mit pip
- **Git**
- Eine Suicide-Survival-Installation

## Erst-Setup (einmalig)

Im Repo-Root:

```cmd
:: AMBuild-Build-System installieren
pip install git+https://github.com/alliedmodders/ambuild.git --user

:: Externe Abhängigkeiten klonen (NICHT in git, per .gitignore)
git clone https://github.com/alliedmodders/metamod-source.git
git clone --branch orangebox https://github.com/alliedmodders/hl2sdk.git hl2sdk-orangebox

:: Wichtig: metamod-source auf v16-API-kompatiblen Commit zurücksetzen
::          (passt zur Metamod-Installation in der Mod, dev-Build 1221)
cd metamod-source
git fetch --unshallow
git checkout 4fe356b
cd ..
```

## Plugin bauen

Im **VS 2022 x86 Native Tools Command Prompt** (wichtig — nicht die normale Konsole):

```cmd
cd ss_bots_mm
mkdir build
cd build
python ..\configure.py --sdks=ep2 --enable-optimize
%APPDATA%\..\Local\Packages\PythonSoftwareFoundation.Python.3.13_qbz5n2kfra8p0\LocalCache\local-packages\Python313\Scripts\ambuild.exe
```

(Pfad zu `ambuild.exe` evtl. anpassen je nach Python-Installation.)

Erfolgreicher Build legt `build/ss_bots_mm/ss_bots_mm.dll` an.

## In den Mod kopieren

Pfad anpassen falls bei dir anders. Beispiel:

```cmd
set SS_DIR=C:\Spiele\GameVault\Installations\(1)Suicide Survival\Files\SuicideSurvival\SuicideSurvival

:: Plugin-Binary
copy /y ss_bots_mm\ss_bots_mm.dll                    "%SS_DIR%\addons\"

:: VDF-Loader (einmalig)
copy /y ss_bots_mm\ss_bots_mm.vdf                    "%SS_DIR%\addons\metamod\"
```

`addons/metamod.vdf` (für Metamod selbst) und `addons/sourcemod/plugins/ss_flagfix.smx` müssen separat installiert sein. Siehe Memory-Notizen in `.claude/memories/` für die initiale Setup-Beschreibung.

## Verwendung im Spiel

Nach dem Map-Load `meta list` zeigt:

```
[01] SourceMod
[02] Suicide Survival Bots (MM)  1.4.0   by ss_bots
[03] SDK Tools
```

### Konsolen-Befehle

| Befehl | Beschreibung |
|---|---|
| `ss_bot_add [survivor\|suicider\|auto]` | Einzelnen Bot hinzufügen |
| `ss_bot_addmany <n> [team]` | Mehrere Bots auf einmal |
| `ss_bot_kickall` | Alle vom Plugin gespawnten Bots kicken |
| `ss_bot_list` | Aktuelle Bots + Status anzeigen |
| `ss_bot_ai [0\|1]` | KI an/aus (Bots bleiben Dummys bei 0) |
| `ss_bot_preset easy\|medium\|hard` | Schwierigkeitsgrad als Preset |
| `ss_waypoint_trace [0\|1]` | Auto-Waypoint-Aufzeichnung beim Laufen |
| `ss_waypoint_visible [0\|1]` | Waypoints als grüne Boxen anzeigen |
| `ss_waypoint_add` | Einzelnen Waypoint an deiner Position |
| `ss_waypoint_save` | Waypoints in Datei speichern |
| `ss_waypoint_clear` | Alle Waypoints im RAM löschen |
| `ss_waypoint_reload` | Aus Datei neu laden |
| `ss_waypoint_list` | Alle Waypoints listen |

### Wichtige cvars (Auswahl)

| ConVar | Default | Bedeutung |
|---|---|---|
| `ss_bot_quota` | 0 | Auto-Auffüllung auf N Spieler (0 = aus) |
| `ss_bot_quota_team` | auto | Quota-Bot-Team |
| `ss_bot_aim_error_deg` | 2.0 | Max. Aim-Streuung beim Ziel-Acquire |
| `ss_bot_reaction_ticks` | 15 | Frames Wartezeit vor erstem Schuss |
| `ss_bot_los_check` | 1 | LOS-Prüfung vor Schuss/Detonation |
| `ss_bot_target_assign` | 1 | Round-Robin-Zielaufteilung Suiciders |
| `ss_bot_retarget_threat_range` | 500 | Wechsel zu nächstem Feind in dieser Range |
| `ss_bot_target_hold_ticks` | 20 | Hysterese: Min-Halten eines Ziels |
| `ss_bot_suicider_speed` | 320 | Suicider-Vorwärts-Speed |
| `ss_bot_suicider_detonate_range` | 220 | Distanz für Selbst-Detonation |
| `ss_bot_suicider_sprint` | 1 | IN_SPEED beim Annähern |
| `ss_bot_suicider_sprint_range` | 900 | Sprint nur unter dieser Distanz |
| `ss_bot_survivor_fire_range` | 2000 | Max. Schuss-Distanz Survivor |
| `ss_bot_survivor_backup_range` | 500 | Distanz, ab der Survivor zurückweicht |
| `ss_bot_ammo_low_threshold` | 2 | Bolt-Anzahl, ab der Ammo-Suche startet |
| `ss_bot_ammo_search_radius` | 5000 | Radius für Ammo-Pickup-Suche |
| `ss_bot_stuck_min_move` | 2.0 | Min-Bewegung zwischen Stuck-Checks |
| `ss_bot_stuck_progress_min` | 8.0 | Min-Fortschritt zum Ziel |
| `ss_bot_stuck_pushable_multiplier` | 3 | Toleranz-Faktor gegen pushable Props |
| `ss_bot_stuck_push_nudge` | 3.0 | Push-Geschwindigkeit im Recovery (u/Tick) |
| `ss_bot_waypoints_enabled` | 0 | Waypoint-Navigation an/aus |

`developer 1` ggf. setzen falls Waypoint-Visualisierung unsichtbar bleibt.

## Workflows

### Spielfertigen Server starten

```
ss_bot_preset medium
ss_bot_quota 8
```

### Waypoints für eine Map setzen (per Trace)

```
ss_bot_ai 0                    # KI aus, damit kein Chaos
ss_waypoint_clear
ss_waypoint_visible 1
ss_waypoint_trace 1            # Aufzeichnung an
# ... wichtige Pfade ablaufen, alle ~96u wird automatisch ein Punkt gesetzt ...
ss_waypoint_trace 0            # pausieren falls nötig
ss_waypoint_save               # in Datei
ss_bot_waypoints_enabled 1     # Bots dürfen sie nutzen
ss_bot_ai 1                    # KI wieder an
```

Speicherort: `<mod>/addons/ss_bots_mm/waypoints/<mapname>.txt` — direkt mit Editor anpassbar.

## Troubleshooting

**`meta list` zeigt das Plugin nicht** — VDF nicht im richtigen Ordner. Muss `addons/metamod/ss_bots_mm.vdf` sein, nicht `addons/ss_bots_mm.vdf`.

**Plugin lädt mit "Plugin requires newer Metamod version (17 > 16)"** — installierte Metamod-Build hat API v16. `metamod-source` auf Commit `4fe356b` checkouten und neu bauen (siehe Setup).

**Bots bewegen sich nicht (`ctrl=no` in `ss_bot_list`)** — `ss_flagfix.smx` läuft nicht. Mit `sm plugins list` prüfen. SourceMod muss vor unserem Plugin geladen sein. Map neu laden hilft.

**`CreateBot` crasht** — bekannt: `IBotManager::CreateBot` der SS-`server.dll` ist defekt. Wir verwenden ausschließlich `engine->CreateFakeClient` + Flag-Fix.

**Bots zwischen zwei Bäumen festgenagelt** — sollte mit v1.4 nicht mehr passieren. Falls doch: `ss_bot_stuck_debug 1` aktivieren, Logs prüfen. `ss_bot_stuck_push_nudge` testweise erhöhen (z.B. auf 5).

## Lizenz / Credits

- Plugin-Code: Public Domain
- Basis: Metamod:Source Sample Plugin (Public Domain, AlliedModders LLC)
- HL2 SDK: Valve Corporation
- Suicide Survival Mod: 2nd Sky (2008)

## Roadmap (mögliche nächste Schritte)

- A\*-Pfadfindung über Waypoint-Graph statt Nearest-Heuristik
- Suicider-Camouflage (Crouchen während Annäherung)
- Bot-Namen-Pool (statt nur `Shrub_NN` / `Gnome_NN`)
- Squad-Koordination (Survivors decken Sektoren ab)
- "Hearing"-Simulation (Bots reagieren auf Schuss-Geräusche von Teamkollegen)
