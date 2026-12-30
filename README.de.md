# Suicide Survival Bots

> 🇬🇧 [English version](README.md)

KI-Bots für [**Suicide Survival**](https://www.moddb.com/mods/suicide-survival), den Source-Mod für Half-Life 2: Deathmatch (HL2DM) von 2nd Sky aus dem Jahr 2008. Spiele den Mod offline gegen Bots oder fülle deinen Server auf, wenn Mitspieler fehlen.

**[Neueste Version herunterladen](https://github.com/Mayo0x0/Suicide-Survival-Bots/releases/latest)** · [Installation](#installation-in-den-mod) · [Verwendung im Spiel](#verwendung-im-spiel)

Suicide Survival kam ohne Bot-Support, und der Quellcode der `server.dll` ist nie veröffentlicht worden. Dieses Projekt fügt voll autonome Bots hinzu — sie spawnen, navigieren, zielen, schießen, sprengen sich selbst, schieben Physik-Props beiseite, und wechseln dynamisch das Ziel — via einer Kombination aus Metamod:Source-Plugin (C++) und kleinen SourceMod-Hilfsplugins (SourcePawn).

## Status

- ✅ **Phase 1**: Bots joinen den Server, spawnen ins richtige Team (Suiciders / Survivors)
- ✅ **Phase 2**: Autonomes Verhalten — laufen, zielen, schießen, Selbst-Detonation, Respawn
- ✅ Aim-Streuung + Reaktionszeit-Simulation
- ✅ Dynamisches Re-Targeting (immer nächster Feind, mit Anti-Jitter-Hysterese)
- ✅ Stuck-Detection mit 360°-Radial-Push als Recovery
- ✅ Auto-Jump während Recovery (über Bordsteine drüber)
- ✅ Survivor-Munitionssuche
- ✅ Line-of-Sight-Check vor Schuss / Detonation
- ✅ Quota-System (Server automatisch mit Bots auffüllen)
- ✅ Schwierigkeitsgrad-Presets (`easy`/`medium`/`hard`)
- ✅ Waypoint-System mit In-Game-Recorder + Visualisierung
- ✅ **Direkter VPhysics-Push** — Bots schieben Physik-Props (Büsche, Kisten) realistisch (forensisch reverse-engineered)
- ✅ Pro-Prop „Curb-Hop" — auf Bordsteinen festgeklemmte Props bekommen einen einmaligen Vertikal-Schubs
- ✅ A\*-Pfadfindung über einen automatisch verknüpften Waypoint-Graphen, automatische Waypoint-Erzeugung
- ✅ Wahrnehmung — Bots müssen Gegner sehen (Sichtfeld + Sichtlinie) oder hören, merken sich die letzte Position und suchen
- ✅ Bot-Persönlichkeit (Streuung von Zielen / Reaktion / Tempo), Suicider-Zickzack + Flankieren + Hinterhalt aus der Deckung + Zangenangriff, Laufgeräusche hören, Survivor-Ausweichen + Rückzug
- ✅ Gezieltes Springen über kniehohe Hindernisse
- ✅ Bots hören Schüsse, reagieren auf Treffer; Survivor beziehen Aussichtspunkte mit weitem Schussfeld
- ✅ Teamtaktik (eingebaut, standardmäßig aus): Suicider warten auf ihr Rudel, untätige Survivor bleiben zusammen
- ✅ Unbeaufsichtigte Testläufe auf einem dedizierten Server ohne Grafik (`tools/run_scenario.py`), Regressionstest über alle Maps (`tools/regression.py`), A/B-Vergleich von Cvar-Sätzen (`tools/ab_test.py`)

## Architektur

Suicide Survival ist ein 2008er HL2:DM-Mod mit eigener closed-source `server.dll`. Das macht Botting überraschend schmerzhaft:

| Hindernis | Workaround |
|---|---|
| SourceMod-Hooks installieren sich nicht zuverlässig (keine passenden Gamedata) | Bots stattdessen aus einem Metamod-Plugin steuern |
| `engine->CreateFakeClient()` setzt `FL_FAKECLIENT` nicht auf der Player-Entity → `IBotManager::GetBotController()` liefert NULL | Kleines SourceMod-Plugin (`ss_flagfix.smx`) hookt `OnClientPutInServer` und setzt das Flag direkt via `SetEntProp` |
| `IBotManager::CreateBot()` crasht den Mod | Nur `engine->CreateFakeClient()` + Flag-Fix verwenden |
| Kein SDKCall-Support — `AcceptEntityInput`, `TeleportEntity`, `ActivateEntity` failen alle | Komplett umgehen; nur direkte Netprop-Writes und direkte vphysics-Calls |
| Engine's `PerformObstaclePushaway` ist nicht in SS einkompiliert, Bots können keine Props schieben | `ss_botpush.smx` ermittelt einmal pro Map den Datamap-Offset von `m_pPhysicsObject` (`FindDataMapInfo`); das MM-Plugin liest damit den Zeiger jedes Props und ruft `IPhysicsObject::AddVelocity()` direkt auf |
| Welche `IPhysicsObject`-Interface-Version benutzt SS? V30 oder V32? | Einmalig ermittelt, indem Mass über beide vtable-Layouts ausgelesen wurde: SS nutzt V32 |

```
Suicide Survival Server
├── bin/server.dll              (Custom 2008, keine Sources — unverändert)
├── addons/
│   ├── metamod.vdf             ← lädt MM:S
│   ├── metamod/                ← Metamod:Source 1.11
│   │   └── ss_bots_mm.vdf      ← lädt unser Plugin
│   ├── ss_bots_mm.dll          ← C++ MM Plugin (dieses Projekt)
│   └── sourcemod/              ← SourceMod 1.11
│       └── plugins/
│           ├── ss_flagfix.smx     ← FL_FAKECLIENT-Setter (essenziell)
│           ├── ss_botpush.smx     ← übergibt den Physik-Offset ans MM-Plugin (nötig fürs Schieben)
│           ├── ss_botmenu.smx     ← Bot-Menü im Spiel (`ss_bot_menu`)
│           └── ss_propobserve.smx ← forensischer Prop-Observer (optional)
```

## Repository-Layout

```
suicide_survival_bots/
├── README.md                   (Englisch, primär)
├── README.de.md                (diese Datei)
├── LICENSE                     (PolyForm Noncommercial 1.0.0 — unser Code)
├── .gitignore
├── ss_bots_mm/                 ← MM-Plugin-Sources (in git)
│   ├── ss_bots_mm.cpp          ← Plugin-Kern: Laden, Hooks, Frame-Loop, Bot-Verwaltung, Cvars
│   ├── ai.cpp                  ← Wahrnehmung, Zielwahl, Stuck-Recovery, Bewegung
│   ├── waypoints.cpp           ← Waypoints, A*-Graph, Erzeugung, Routenanzeige
│   ├── push.cpp                ← VPhysics-Prop-Schieben
│   ├── telemetry.cpp           ← Telemetrie-Log + cmd.txt-Eingang
│   ├── commands.cpp            ← Konsolenbefehle, ss_bot_help
│   ├── ss_bots_mm.h / bot_common.h ← gemeinsame Includes, Cvars, Helfer, Trace-Filter
│   ├── bot_math.h              ← SDK-freie Mathematik (A*, Bewegung) - mit Unit-Tests
│   ├── tests/test_bot_math.cpp ← Unit-Tests für bot_math.h
│   ├── engine_wrappers.h
│   ├── ss_bots_mm.vdf
│   ├── product.version
│   ├── AMBuildScript
│   └── configure.py
├── cfg/ss_bots_mm.cfg          ← Einstellungs-Vorlage (in git)
├── waypoints/                  ← Flood-Fill-Waypoints für 11 Maps (in git, im Release enthalten)
├── tools/                      ← Telemetrie-Analyse (Python) + Selbsttest
├── sourcemod_plugins/          ← SP-Plugin-Sources (in git)
│   ├── scripting/              ← ss_flagfix.sp, ss_botpush.sp, ss_botmenu.sp, ss_propobserve.sp
│   ├── translations/
│   └── gamedata/
├── metamod-source/             ← extern, NICHT in git (per Setup geklont)
└── hl2sdk-orangebox/           ← extern, NICHT in git (per Setup geklont)
```

## Build-Voraussetzungen

- Windows 10 / 11
- **Visual Studio 2022 Community** mit Workload "Desktop development with C++" (32-bit Toolset reicht)
- **Python 3.10+** mit pip
- **Git**
- Eine Suicide-Survival-Installation (Steam AppID 218 / HL2:DM-basiert)

## Erst-Setup

```cmd
:: AMBuild-Build-System installieren
pip install git+https://github.com/alliedmodders/ambuild.git --user

:: Externe Abhängigkeiten klonen (NICHT in git)
git clone https://github.com/alliedmodders/metamod-source.git
git clone --branch orangebox https://github.com/alliedmodders/hl2sdk.git hl2sdk-orangebox

:: Wichtig: metamod-source auf v16-API-kompatiblen Commit zurücksetzen
::          (passt zur Metamod-Binary im Mod, dev-build 1221)
cd metamod-source
git fetch --unshallow
git checkout 4fe356b
cd ..
```

## MM-Plugin bauen

Im **VS 2022 x86 Native Tools Command Prompt** (wichtig — nicht die normale cmd):

```cmd
cd ss_bots_mm
mkdir build
cd build
python ..\configure.py --sdks=ep2 --enable-optimize
ambuild
```

Erfolgreicher Build legt `build/ss_bots_mm/ss_bots_mm.dll` an (~800 KB).

## SourcePawn-Plugins bauen

Der SourceMod-Compiler `spcomp.exe` liegt in `<mod>/addons/sourcemod/scripting/`. Nach dem Kopieren der `.sp`-Dateien dorthin:

```cmd
cd "<mod>\addons\sourcemod\scripting"
spcomp.exe ss_flagfix.sp     -o "..\plugins\ss_flagfix.smx"
spcomp.exe ss_botpush.sp     -o "..\plugins\ss_botpush.smx"
spcomp.exe ss_botmenu.sp     -o "..\plugins\ss_botmenu.smx"
spcomp.exe ss_propobserve.sp -o "..\plugins\ss_propobserve.smx"
```

## Installation in den Mod

Pfad anpassen falls nötig:

```cmd
set SS_DIR=C:\pfad\zu\SuicideSurvival\SuicideSurvival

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
:: Anschließend die .sp-Dateien wie oben kompilieren.
```

Zusätzlich brauchst du Metamod:Source und SourceMod selbst im Mod installiert — siehe [Distribution](#distribution--github-release) unten.

## Verwendung im Spiel

Nach dem Map-Load zeigt `meta list`:

```
[01] SourceMod              1.11.0  by AlliedModders LLC
[02] Suicide Survival Bots (MM)  2.8.1   by ss_bots
[03] SDK Tools              1.11.0  by AlliedModders LLC
```

**`ss_bot_help`** in der Konsole zeigt jederzeit die vollständige kategorisierte Befehls-Referenz.

### Bot-Menü

Das Menü einmal auf eine freie Taste legen (das Spiel merkt sie sich) und die Bots danach mit den Zifferntasten 1-7 verwalten:

```
bind b ss_bot_menu
```

Es fügt Bots hinzu und entfernt sie, füllt den Server automatisch auf, stellt Schwierigkeit und Taktik ein, schaltet die Bot-KI und zeigt, erzeugt und speichert Waypoints. Dieselbe Taste schließt es wieder. Auf einem Listen-Server darf es nur der Gastgeber benutzen, auf einem dedizierten Server SourceMod-Admins mit Config-Recht. Die Texte sind je nach Sprache des Spielers deutsch oder englisch. Änderungen gelten, bis das Spiel beendet wird; dauerhafte Einstellungen gehören in `cfg/ss_bots_mm.cfg`. Bots von Hand hinzuzufügen oder zu entfernen schaltet das automatische Auffüllen (`ss_bot_quota`) ab, weil es die Änderung sonst rückgängig machen würde.

Erscheint das Menü nur hinter der ESC-Taste, fehlt `gamedata/core.games/custom/suicidesurvival.txt`.

Dem Mod fehlen die Schriften für solche Menüs. Der Text bleibt unsichtbar, bis du sie einmal in `resource/ClientScheme.res` einträgst (in die `{` nach `Fonts`, bei geschlossenem Spiel). Das braucht jeder Spieler, der das Menü benutzen will:

```
"MenuTextFont"        { "1" { "name" "Verdana" "tall" "9" "weight" "700" "antialias" "1" } }
"MenuItemFont"        { "1" { "name" "Verdana" "tall" "9" "weight" "700" "antialias" "1" } }
"MenuItemFontPulsing" { "1" { "name" "Verdana" "tall" "9" "weight" "700" "antialias" "1" } }
```

### Häufigste Befehle

| Befehl | Beschreibung |
|---|---|
| `ss_bot_add [survivor\|suicider\|auto]` | Einzelnen Bot hinzufügen |
| `ss_bot_addmany <n> [team]` | Mehrere auf einmal |
| `ss_bot_kickall` | Alle vom Plugin gespawnten Bots kicken |
| `ss_bot_list` | Bots + Status auflisten |
| `ss_bot_ai [0\|1]` | KI ein/aus |
| `ss_bot_preset easy\|medium\|hard` | Schwierigkeitsgrad |
| `ss_waypoint_trace [0\|1]` | Waypoints beim Laufen auto-aufzeichnen |
| `ss_waypoint_visible [0\|1]` | Waypoints als Boxen rendern |
| `ss_waypoint_save` | Waypoints auf Disk speichern |
| `ss_bot_trail [0\|1]` | Farbiger Brotkrumen-Pfad pro Bot |
| `ss_botpush_status` | Push-Parameter anzeigen |
| `ss_botpush_debug 0\|1` | Verbose Push-Log |
| `ss_bot_path [0\|1]` | Geplante A\*-Route jedes Bots zeichnen |
| `ss_waypoint_generate [abstand]` | Waypoints automatisch erzeugen |
| `ss_waypoint_delete [index]` | Nächsten Waypoint löschen (oder per Index) |
| `ss_bot_telemetry 0\|1` | Analyse-Log schreiben (siehe Debugging) |
| `ss_bot_mark <text>` | Markierung im Log an deiner Position |

### Ausgewählte cvars

| ConVar | Default | Bedeutung |
|---|---|---|
| `ss_bot_quota` | 0 | Server bis auf N Spieler auto-auffüllen (0 = aus) |
| `ss_bot_aim_error_deg` | 2.0 | Peak Aim-Streuung in Grad |
| `ss_bot_reaction_ticks` | 15 | Reaktions-Delay bis erster Schuss |
| `ss_bot_los_check` | 1 | LOS-Pflicht vor Schuss |
| `ss_bot_target_assign` | 0 | 0 = immer nearest, 1 = Round-Robin-Verteilung |
| `ss_bot_suicider_detonate_range` | 150 | Detonations-Distanz (bei etwa 220 liegt der Rand der Explosion, tötet kaum) |
| `ss_bot_survivor_fire_range` | 2000 | Survivor max. Feuer-Distanz |
| `ss_botpush_vel_per_tick` | 80 | Push-Geschwindigkeit pro Tick (u/s) |
| `ss_botpush_max_speed` | 90 | Höchstgeschwindigkeit (u/s), auf die Bots ein Prop schieben, egal wie viele schieben. 90 = wie ein Mensch, 0 = keine Grenze |
| `ss_botpush_radius` | 75 | Push-Sphere-Radius |
| `ss_botpush_curb_boost` | 90 | Vertikal-Hop wenn Prop am Bordstein hängt |
| `ss_botpush_stuck_ticks` | 10 | Ticks bis Bot als stuck markiert → 360°-Radial-Push |
| `ss_bot_perception` | 1 | 1 = Bots müssen Gegner sehen/hören; 0 = sie wissen immer, wo alle sind |
| `ss_bot_fov_deg` / `ss_bot_hearing_range` / `ss_bot_memory_seconds` | 120 / 400 / 6 | Sichtfeld, Hörweite, wie lange ein verlorener Gegner im Gedächtnis bleibt |
| `ss_bot_skill_variance` | 0.3 | Streuung von Zielen, Reaktion und Tempo pro Bot |
| `ss_bot_flank_variance` | 0.6 | Suicider verteilen sich auf verschiedene Routen |
| `ss_bot_suicider_zigzag` / `ss_bot_survivor_strafe_speed` | 180 / 160 | Seitliches Zickzack / Ausweichen (0 = aus) |
| `ss_bot_gunfire_hearing_range` | 1500 | Bots bemerken Schüsse in diesem Umkreis (0 = aus) |
| `ss_bot_suicider_ambush` / `ss_bot_suicider_ambush_range` | 1 / 500 | Ein Suicider, den sein Ziel von weitem sieht, schleicht erst zu einer verdeckten Stelle neben oder hinter dem Ziel (innerhalb der Reichweite) und stürmt dann |
| `ss_bot_suicider_pincer` / `ss_bot_pincer_radius` / `ss_bot_pincer_wait_seconds` | 1 / 450 / 8 | Suicider mit demselben Ziel verteilen sich in diesem Abstand um es herum, warten bis alle in Position sind (höchstens so lange) und stürmen dann gemeinsam |
| `ss_bot_footstep_hearing_range` | 800 | Bots hören einen sprintenden Gegner in diesem Umkreis, egal wohin sie schauen (0 = aus). Suicider sprinten nicht, während sie sich anschleichen |
| `ss_bot_ammo_topup_threshold` / `ss_bot_ammo_topup_radius` | 4 / 400 | Survivor mit höchstens so vielen Bolts nehmen Munition in dieser Nähe im Vorbeigehen mit |
| `ss_bot_survivor_vantage` | 1 | Untätige Survivor gehen zu einem nahen Waypoint mit weitem Schussfeld (braucht Waypoints) |
| `ss_bot_team_tactics` | 0 | 1 = Suicider warten auf ihr Rudel (`ss_bot_pack_lead`, `ss_bot_pack_wait_seconds`), untätige Survivor bleiben zusammen (`ss_bot_survivor_group_distance`) |

Eigene Einstellungen gehören in `<mod>/cfg/ss_bots_mm.cfg`; das Plugin führt die Datei bei jedem Mapstart aus (Vorlage im Repo).

## Debugging: Telemetrie-Log + Live-Befehle

```
ss_bot_telemetry 1             # Logging starten (eine Datei pro Map)
ss_bot_mark Bot hängt am Tor   # beim Spielen eine Markierung an deiner Position setzen
ss_bot_telemetry 0             # stoppen
```

Das Log landet in `<mod>/addons/ss_bots_mm/logs/<map>_<datum>_<zeit>.jsonl`, ein JSON-Objekt pro Zeile: ein Session-Kopf, der Waypoint-Graph, alle `ss_bot_telemetry_interval` Ticks ein Schnappschuss jedes Spielers (Bots: Zustand, Ziel, gesehen oder nicht, vermutete Position, aktueller Waypoint, Routenziel, gewollte Bewegung, Tasten, Stuck-Zähler, geschobene Props) und Ereignisse (`target`, `repath`, `wp_reached`, `stuck`, `forget`, `wander`, `attack`, `death`, `spawn`, `mark`, `cmd`). Es wird einmal pro Sekunde auf Platte geschrieben und lässt sich daher mitlesen, während das Spiel läuft.

```
python tools/analyze_telemetry.py "<mod>/addons/ss_bots_mm/logs"            # neuestes Log
python tools/analyze_telemetry.py <log.jsonl> --since 60 --bot Shrub_01     # letzte Minute, ein Bot
```

gibt eine Tabelle pro Bot, Problemstellen und Befunde aus (blockierte Bots, Stuck-Schleifen, A\*-Planungen ohne Route, geteilter oder isolierter Waypoint-Graph, Ziel-Flackern, Angriffe ohne Sicht) und speichert neben dem Log ein PNG in Draufsicht: Waypoint-Graph, Bot-Spuren, Stuck-/Blockier-/Keine-Route-Stellen, Tode und deine Markierungen. Braucht Python 3 mit matplotlib. Selbsttest: `python tools/test_analyze_telemetry.py`. Die Plugin-Mathematik (A\*, Bewegung) hat eigene Unit-Tests: in einer VS-x86-Native-Tools-Eingabeaufforderung `cd ss_bots_mm\tests` und `cl /nologo /EHsc /W4 /I.. test_bot_math.cpp && test_bot_math.exe`.

**Unbeaufsichtigte Testläufe:** `tools/run_scenario.py` startet den dedizierten Server des Mods (`srcds.exe`, ohne Grafik) mit `-condebug`, wartet auf die Map, fügt Bots über den Befehlseingang hinzu, zeichnet Telemetrie auf, beendet den Server und gibt die Auswertung aus. Bei einem Serverabsturz endet es mit Exit-Code 2.

```
set SS_GAME_DIR=<Ordner mit srcds.exe>
python tools/run_scenario.py --map ss_outback --suiciders 3 --survivors 3 --duration 120
python tools/run_scenario.py --map ss_garden2 --set ss_bot_waypoint_autogen=0 --cmd ss_waypoint_generate
```

**Regressionstest:** `tools/regression.py` lässt dieses Szenario (Waypoints an, 3 gegen 3, 90 s) auf jeder Map aus `waypoints/` laufen und meldet je Map PASS/FAIL: kein Absturz, mindestens eine Zündung und davon 80 % ausgelöst, mindestens 2 Kills, kein Bot öfter als 10-mal pro Minute festgefahren, höchstens 20 % A*-Pläne ohne Route. Ein einzelner Lauf schwankt stark, deshalb läuft eine durchgefallene Map erneut, und die Mehrheit von `--runs` (Standard 3) entscheidet. Dauert etwa 16 Minuten, wenn alles besteht; Exit-Code 1, wenn eine Map durchfällt. Selbsttest: `python tools/test_regression.py`.

**A/B-Test:** `tools/ab_test.py` lässt jede Map mit zwei Cvar-Sätzen (`--a`, `--b`) je `--runs`-mal laufen (Standard 3, 4 gegen 2, 120 s) und gibt den Median der Suicider-Kills, Survivor-Kills und Zündungen je Map und insgesamt aus. Selbsttest: `python tools/test_ab_test.py`.

**Waypoints für alle Maps erzeugen:** `tools/generate_waypoints.py` erzeugt Waypoints für jede installierte Map ohne Waypoint-Datei (`--force`: alle Maps, alte Datei bleibt als `.bak`; `--to-repo`: nach `waypoints/` kopieren). Das Plugin macht das beim ersten Laden einer solchen Map ohnehin (`ss_bot_waypoint_autogen`); das Skript ist dafür da, alle Maps vorab oder nach einer Änderung am Generator neu zu erzeugen.

```
python tools/regression.py
python tools/regression.py --maps ss_outback ss_greenFog --duration 120
python tools/ab_test.py --a ss_bot_suicider_pincer=0 --b ss_bot_suicider_pincer=1 --maps ss_outback ss_castleyard_v2
python tools/generate_waypoints.py --force --to-repo
```

**Live-Befehle:** Zeilen in `<mod>/addons/ss_bots_mm/cmd.txt` werden einmal pro Sekunde als Server-Konsolenbefehle ausgeführt (danach wird die Datei gelöscht), z.B. `echo ss_bot_add suicider >> cmd.txt`. Abschalten mit `ss_bot_inbox 0`.

## Waypoints automatisch erzeugen

```
ss_waypoint_generate           # Flutfüllung ab Spawnpunkten + lebenden Spielern (Abstand: ss_bot_waypoint_gen_spacing, Standard 128)
ss_waypoint_visible 1          # Boxen + gelbe Verbindungen prüfen
ss_waypoint_save
```

Der Generator tastet sich von jedem Spawnpunkt (`info_player_*`) und jedem lebenden Spieler aus im Raster nach außen. Ein Rasterschritt wird übernommen, wenn eine Spieler-Box hindurchpasst (eben oder über eine Stufe/Kante bis 72 u), auf begehbarem Boden landet (Neigung <= 45°, Absturz <= 200 u, kein Wasser) und ein Spieler dort stehen kann. Spieler und schiebbare Props werden ignoriert. Die aktuellen Waypoints werden ersetzt und erst mit `ss_waypoint_save` gespeichert.

Mit `ss_bot_waypoints_enabled 1` und `ss_bot_waypoint_autogen 1` (Standard) wird für eine Map **ohne** Waypoint-Datei im ersten Frame automatisch erzeugt und gespeichert. Einmal pro Map gibt es dabei einen kurzen Ruckler.

Nicht erkannt werden: Türen, Leitern, Wege, die nur per Sprung gehen, Schadenszonen (`trigger_hurt`). Diese Stellen von Hand korrigieren: falsche Waypoints mit `ss_waypoint_delete` entfernen (der dir nächste, oder per Index aus `ss_waypoint_list`), fehlende mit dem Recorder unten ergänzen. Meldet das Log das Limit von 2048 Waypoints, `ss_bot_waypoint_gen_spacing` erhöhen.

## Waypoints für eine neue Map aufnehmen

```
ss_bot_ai 0                    # KI aus, damit dich nichts jagt
ss_waypoint_visible 1
ss_waypoint_trace 1            # Aufzeichnung starten
# Map ablaufen — Fokus auf Chokepoints, Türen, Ecken, schmale Pfade
ss_waypoint_trace 0            # stoppen
ss_waypoint_save               # auf Disk schreiben
ss_bot_ai 1
```

Datei: `<mod>/addons/ss_bots_mm/waypoints/<mapname>.txt`. Das Release enthält fertige Dateien für ss_an_arena_dev, ss_castleyard_v2, ss_garden2, ss_gardenpanic_b1, ss_greenfield, ss_greenFog, ss_outback, ss_park_final, ss_plaza_4, ss_siege_alpha_playable und ss_superGreen (Repo-Ordner `waypoints/`); beim Entpacken werden eigene Dateien mit gleichem Namen überschrieben.

**Startfelder:** Ein `trigger_push`, der Spieler über eine Lücke schleudert (z. B. die Balliste auf ss_siege_alpha_playable, von GameBanana), wird zu einer Einweg-Verbindung vom Waypoint hinter dem Feld zum berechneten Landepunkt. Bots laufen auf der Mittellinie auf das Feld und halten im Flug Kurs. Die Serverkonsole meldet jedes gefundene Feld (`jump pad at ...`).

Die Waypoint-Navigation ist standardmäßig an; ausschalten mit `ss_bot_waypoints_enabled 0`.

**So funktioniert das Routing**: Waypoints werden automatisch verbunden, wenn sie höchstens `ss_bot_waypoint_link_distance` (Standard 256) auseinander liegen und eine spielergroße Box dazwischen passt. Schiebbare Props und Spieler blockieren keine Verbindung; Wände, statische Props und Stufen über 72 u schon. Ein Bot ohne Sichtkontakt zum Ziel berechnet per A\* die Route vom Waypoint, der ihm am nächsten ist, zum Waypoint, der dem Ziel am nächsten ist, und läuft sie ab. Neu geplant wird alle `ss_bot_waypoint_repath_ticks` (Standard 33 ≈ 0,5 s). Bots mit Sichtkontakt zum Ziel überspringen das Netz komplett. Findet der Graph keine Route, greift die alte Auswahl „nächster Waypoint Richtung Ziel“.

**Platzierungs-Strategie**: **Zusammenhängende Ketten** entlang der Wege aufnehmen, die Bots nutzen sollen — durch Türen, um Ecken und Hindernisse —, sodass jeder Waypoint einen Nachbarn innerhalb von 256 u hat. Mit `ss_waypoint_visible 1` werden die Verbindungen als gelbe Linien gezeichnet (sobald die Aufnahme gestoppt ist); ein Waypoint ohne Linien ist isoliert und braucht einen Nachbarn. Offene Flächen brauchen weiterhin nur eine lockere Kette.

## Distribution / GitHub Release

### Lizenz-Situation

| Komponente | Lizenz | Dürfen wir in unserem Release bundeln? |
|---|---|---|
| Unser Plugin-Code (dieses Repo) | PolyForm Noncommercial 1.0.0 (siehe `LICENSE`) | ✅ Ja — `LICENSE`-Datei muss bei jeder Kopie dabei sein, siehe „Required Notice" in `LICENSE` |
| Metamod:Source Binary | GPL v3 + Valve-Exception | ✅ Ja — muss MM:S `LICENSE.txt` + Link auf Quelle enthalten |
| SourceMod Binary | GPL v3 + Valve-Exception | ✅ Ja — muss SM `LICENSE` + Link auf Quelle enthalten |
| HL2 SDK | Valve SDK Lizenz | ❌ Nein (nur für Entwicklung, runtime nicht nötig) |
| Suicide Survival Mod-Dateien | 2nd Sky proprietär | ❌ Nein — User bringen ihre eigene Kopie mit |

**Zu unserer PolyForm-Noncommercial-Lizenz**: jeder darf das für private / Hobby- / Bildungs-Zwecke nutzen, modifizieren und weiterverbreiten — auch zusammen mit den oben gelisteten Tools / Mods. Verkaufen oder in ein kommerzielles Produkt einbauen ist nicht erlaubt. Die „Required Notice" der Lizenz muss bei jeder Kopie dabei sein (eine einzeilige Attribution mit Link zur Quelle).

**Zu GPL-Bundling mit unserem PolyForm-Code**: es gibt keinen Konflikt. GPL greift nur wenn MM:S/SM-Quellcode Teil eines abgeleiteten Werks würde das wir dann distributieren. Wir liefern keinen MM:S/SM-Source aus — wir liefern nur deren kompilierte Binaries neben unseren, und jede Binary ist ein unabhängiges Programm das von der Engine geladen wird. Das ist „aggregierte Distribution" und ist sowohl unter GPL als auch unter PolyForm erlaubt.

**Empfehlung**: In den Release-Notes auf die offiziellen Metamod:Source- und SourceMod-Downloads verlinken, statt sie zu bündeln. Gründe: (a) User bekommen die frischste Version und Security-Fixes, (b) du musst nicht jedes Mal ein neues Release pushen wenn MM/SM updaten, (c) du umgehst alle GPL-Compliance-Grenzfälle.

Wenn du trotzdem ein One-Click-„Drop-in"-Bundle willst, dann unbedingt:
- Die `LICENSE` / `LICENSE.txt` jedes Projekts mitliefern
- Im `README` klar kennzeichnen, woher jede Komponente kommt und wo deren Source-Repo liegt
- Die exakte gebundlete Version nennen (damit der User weiß was er bekommt)

### Was muss ins Release-ZIP

Ein minimales **Runtime-Bundle** für End-User (das „einfach in den Mod-Ordner kopieren"-Archiv):

```
ss_bots_release/
├── README.md                          ← deins, erklärt was zu tun ist
├── LICENSE                            ← deins (MIT)
├── THIRD-PARTY-LICENSES.md            ← MM:S + SM Lizenz-Notices falls gebundlet
├── cfg/
│   └── ss_bots_mm.cfg                 ← optional settings, run on every map start
└── addons/
    ├── ss_bots_mm.dll                 ← kompiliertes MM-Plugin (x86, 32-bit)
    ├── ss_bots_mm/waypoints/          ← Waypoint-Dateien pro Map
    ├── metamod/
    │   └── ss_bots_mm.vdf             ← MM-Loader für unser Plugin
    └── sourcemod/
        ├── scripting/
        │   ├── ss_flagfix.sp          ← Source (damit User neu kompilieren kann)
        │   ├── ss_botpush.sp
        │   ├── ss_botmenu.sp
        │   └── ss_propobserve.sp
        ├── translations/ss_botmenu.phrases.txt
        ├── gamedata/core.games/custom/suicidesurvival.txt
        └── plugins/
            ├── ss_flagfix.smx         ← kompiliertes SP-Plugin
            ├── ss_botpush.smx
            ├── ss_botmenu.smx
            └── ss_propobserve.smx
```

Ein separates **Source-Bundle** (wird von GitHub für getaggte Releases automatisch erzeugt):

```
ss_bots_mm/        — voller MM-Plugin-Source
sourcemod_plugins/ — .sp-Quellen
README.md          README.de.md   LICENSE   .gitignore
```

### Optional: Metamod:Source + SourceMod mitbundeln

Wenn du wirklich ein Ein-Archiv-Install willst, packe deren entpackte Distributions-Archive in den gleichen `addons/`-Tree:

```
addons/
├── metamod.vdf                          ← aus MM:S Download
├── metamod/                             ← aus MM:S Download
│   ├── bin/server.dll                   ← MM:S Core-Binary
│   └── ...
├── sourcemod/                           ← aus SM Download
│   ├── bin/...
│   ├── extensions/...
│   ├── gamedata/...
│   └── ...
└── (unsere Dateien wie oben)
```

`LICENSE`-Dateien der jeweiligen Projekte in den entsprechenden Ordnern mitliefern. Gebundlete Versionen in deinem `THIRD-PARTY-LICENSES.md` nennen und auf deren Source-Repos verlinken.

## Troubleshooting

| Symptom | Fix |
|---|---|
| `meta list` zeigt das Plugin nicht | `ss_bots_mm.vdf` muss in `addons/metamod/` sein, nicht in `addons/` |
| Lädt aber sagt „Plugin requires newer Metamod version (17 > 16)" | Falsche Metamod-Version. `git checkout 4fe356b` in `metamod-source/` und neu bauen |
| Bots bewegen sich nicht (`ctrl=no` in `ss_bot_list`) | `ss_flagfix.smx` läuft nicht. Mit `sm plugins list` prüfen |
| Props bewegen sich nicht wenn Bots schieben | `ss_botpush_status`: `offset` muss `ok` sein (sonst ist `ss_botpush.smx` nicht geladen) und `mode` muss `velocity` sein (force-mode wird in SS auf 0 gedämpft) |
| Bots clippen durch Bäume / unpushbare Objekte | `ss_botpush_radius` nicht über ~100 erhöhen; große Werte verursachen False-Positive-Kollisionen |
| Bots verkanten sich zwischen zwei Props | Sollte nach `ss_botpush_stuck_ticks` (default 10) automatisch via 360°-Push recovern. Senken um schneller zu reagieren |

## Credits & Geschichte

- **Plugin-Code**: PolyForm Noncommercial 1.0.0 — geschrieben von Mayo0x0 mit Hilfe von Claude (Anthropic)
- **Basis-Scaffolding**: Metamod:Source Sample Plugin (zlib/MIT-artig, AlliedModders LLC)
- **HL2 SDK**: Valve Corporation (nur Build-Zeit)
- **Suicide Survival Mod**: 2nd Sky (2008) — wird von diesem Projekt nicht redistributiert

Dieses Projekt ist das Ergebnis einer langen forensischen Reverse-Engineering-Session — wie wir entdeckt haben dass SS das V32-vphysics-Interface benutzt, wie wir `m_pPhysicsObject` als `FIELD_CUSTOM` datamap-Eintrag identifiziert haben, und warum `ApplyForceCenter` auf SS-gespawnten Props nicht funktioniert (schlafende Objekte ignorieren Force-Impulse, daher nutzen wir stattdessen `AddVelocity`).
