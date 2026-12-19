/**
 * telemetry.cpp - JSON-lines telemetry log and the cmd.txt command inbox.
 */

#include "bot_common.h"

//======================================================================
// Telemetry (JSON Lines) + command inbox
//
// With ss_bot_telemetry 1 the plugin writes one JSON object per line to
// <mod>/addons/ss_bots_mm/logs/<map>_<date>_<time>.jsonl:
//   session  once per file: map, version, tick interval, key cvars
//   graph    waypoint nodes + A* links (again whenever the graph is rebuilt)
//   bot/plr  per-player snapshot every ss_bot_telemetry_interval ticks
//   events   target, repath, wp_reached, stuck, forget, wander, attack,
//            death, spawn, mark, cmd
// tools/analyze_telemetry.py turns a log into a summary + top-down PNG.
//
// The inbox (ss_bot_inbox 1) runs console commands written to
// <mod>/addons/ss_bots_mm/cmd.txt, once per second. Only someone with
// access to the server's files can write there.
//======================================================================

ConVar ss_bot_telemetry("ss_bot_telemetry", "0", 0,
	"1 = write a JSON-lines bot log to addons/ss_bots_mm/logs/ (analyze with tools/analyze_telemetry.py).");
ConVar ss_bot_telemetry_interval("ss_bot_telemetry_interval", "8", 0,
	"Ticks between per-player snapshots in the telemetry log (8 ~= 0.12s).");
ConVar ss_bot_telemetry_max_mb("ss_bot_telemetry_max_mb", "200", 0,
	"Stop writing a telemetry file once it reaches this size (MB).");
ConVar ss_bot_inbox("ss_bot_inbox", "1", 0,
	"Execute console commands written to addons/ss_bots_mm/cmd.txt (checked once per second).");

static const char *kBotStateNames[] = { "idle", "search", "combat", "ammo", "stuck", "hold" };

static void MakeAddonPath(char *out, size_t n, const char *rel)
{
	char gameDir[256] = "";
	engine->GetGameDir(gameDir, sizeof(gameDir));
	snprintf(out, n, "%s%saddons/ss_bots_mm/%s", gameDir, gameDir[0] ? "/" : "", rel);
}

void SSBotsPlugin::Tel(const char *fmt, ...)
{
	if (!m_pTel) return;
	va_list ap;
	va_start(ap, fmt);
	int w = vfprintf(m_pTel, fmt, ap);
	va_end(ap);
	fputc('\n', m_pTel);
	if (w > 0) m_lTelBytes += w + 1;
	if (m_lTelBytes > (long)(ss_bot_telemetry_max_mb.GetFloat() * 1024.0f * 1024.0f)) {
		fprintf(m_pTel, "{\"t\":%d,\"ev\":\"limit\"}\n", gpGlobals->tickcount);
		Msg("[SS Bots] telemetry hit ss_bot_telemetry_max_mb, stopped: %s\n", m_szTelPath);
		TelClose();
		m_bTelFull = true; // don't reopen until telemetry is toggled or the map changes
	}
}

void SSBotsPlugin::TelOpen()
{
	char gameDir[256] = "", dir[512];
	engine->GetGameDir(gameDir, sizeof(gameDir));
	if (gameDir[0]) {
		snprintf(dir, sizeof(dir), "%s/addons", gameDir);                MKDIR(dir);
		snprintf(dir, sizeof(dir), "%s/addons/ss_bots_mm", gameDir);     MKDIR(dir);
		snprintf(dir, sizeof(dir), "%s/addons/ss_bots_mm/logs", gameDir); MKDIR(dir);
	}
	time_t now = time(NULL);
	char stamp[32] = "00000000_000000", rel[160];
	struct tm *lt = localtime(&now);
	if (lt) strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", lt);
	snprintf(rel, sizeof(rel), "logs/%s_%s.jsonl", m_szLoadedMap, stamp);
	MakeAddonPath(m_szTelPath, sizeof(m_szTelPath), rel);

	for (int i = 0; i < MAX_SS_PLAYERS; i++) m_iTelDeaths[i] = m_iTelFrags[i] = -1;
	m_pTel = fopen(m_szTelPath, "w");
	if (!m_pTel) {
		Msg("[SS Bots] telemetry: cannot open %s\n", m_szTelPath);
		m_bTelFull = true;
		return;
	}
	setvbuf(m_pTel, NULL, _IOFBF, 64 * 1024);
	m_lTelBytes = 0;
	Msg("[SS Bots] telemetry -> %s\n", m_szTelPath);

	char mapJ[96];
	Tel("{\"t\":%d,\"ev\":\"session\",\"map\":%s,\"version\":\"%s\",\"tick_interval\":%.5f,"
		"\"interval\":%d,\"cvars\":{\"perception\":%d,\"waypoints_enabled\":%d,\"fov\":%.0f,"
		"\"hearing\":%.0f,\"memory_s\":%.1f,\"reach\":%.0f,\"link_distance\":%.0f,"
		"\"detonate_range\":%.0f,\"fire_range\":%.0f,\"stuck_fail_threshold\":%d,\"autojump\":%d}}",
		gpGlobals->tickcount, JsonStr(m_szLoadedMap, mapJ, sizeof(mapJ)), GetVersion(), TickInterval(),
		ss_bot_telemetry_interval.GetInt(), ss_bot_perception.GetInt(), ss_bot_waypoints_enabled.GetInt(),
		ss_bot_fov_deg.GetFloat(), ss_bot_hearing_range.GetFloat(), ss_bot_memory_seconds.GetFloat(),
		ss_bot_waypoint_reach_distance.GetFloat(), ss_bot_waypoint_link_distance.GetFloat(),
		ss_bot_suicider_detonate_range.GetFloat(), ss_bot_survivor_fire_range.GetFloat(),
		ss_bot_stuck_fail_threshold.GetInt(), ss_bot_autojump.GetInt());
	if (m_bWpGraphDirty) Waypoints_BuildGraph(); // logs the graph itself
	else TelGraph();
	fflush(m_pTel);
}

void SSBotsPlugin::TelClose()
{
	if (!m_pTel) return;
	fclose(m_pTel);
	m_pTel = NULL;
}

void SSBotsPlugin::TelGraph()
{
	if (!m_pTel) return;
	// One (possibly long) line; written piecewise to avoid a huge buffer.
	int w = fprintf(m_pTel, "{\"t\":%d,\"ev\":\"graph\",\"nodes\":[", gpGlobals->tickcount);
	for (int i = 0; i < m_iWaypointCount; i++)
		w += fprintf(m_pTel, "%s[%.0f,%.0f,%.0f]", i ? "," : "",
			m_Waypoints[i].x, m_Waypoints[i].y, m_Waypoints[i].z);
	w += fprintf(m_pTel, "],\"links\":[");
	bool first = true;
	for (int i = 0; i < m_iWaypointCount; i++)
		for (int k = 0; k < m_WpLinkCount[i]; k++) {
			w += fprintf(m_pTel, "%s[%d,%d]", first ? "" : ",", i, m_WpLinks[i][k]);
			first = false;
		}
	w += fprintf(m_pTel, "]}\n");
	if (w > 0) m_lTelBytes += w;
}

void SSBotsPlugin::TelSnapshot()
{
	if (!m_pTel) return;
	int tick = gpGlobals->tickcount;
	char nameJ[96];
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || !pi->IsConnected()) continue;
		Vector p = pi->GetAbsOrigin();
		JsonStr(pi->GetName(), nameJ, sizeof(nameJ));
		if (!m_bIsOurBot[i]) {
			Tel("{\"t\":%d,\"ev\":\"plr\",\"id\":%d,\"n\":%s,\"team\":%d,\"alive\":%d,\"bot\":%d,\"pos\":[%.0f,%.0f,%.0f]}",
				tick, i, nameJ, pi->GetTeamIndex(), PlayerDead(pi) ? 0 : 1, pi->IsFakeClient() ? 1 : 0,
				p.x, p.y, p.z);
			continue;
		}
		const BotDebug &d = m_Dbg[i];
		char goal[64] = "null", wp[16];
		if (m_bPathGoalValid[i])
			snprintf(goal, sizeof(goal), "[%.0f,%.0f,%.0f]", m_vPathGoal[i].x, m_vPathGoal[i].y, m_vPathGoal[i].z);
		snprintf(wp, sizeof(wp), "%d", m_iFollowingWaypoint[i]);
		Tel("{\"t\":%d,\"ev\":\"bot\",\"id\":%d,\"n\":%s,\"team\":%d,\"alive\":%d,\"pos\":[%.0f,%.0f,%.0f],"
			"\"yaw\":%.0f,\"st\":\"%s\",\"tgt\":%d,\"vis\":%d,\"bel\":[%.0f,%.0f,%.0f],\"rd\":%.0f,"
			"\"wp\":%s,\"goal\":%s,\"mv\":[%.0f,%.0f],\"btn\":%d,\"fail\":%d,\"rec\":%d,\"push\":%d,"
			"\"ammo\":%d,\"seek\":%d,\"hp\":%d,\"obs\":%d}",
			tick, i, nameJ, pi->GetTeamIndex(), PlayerDead(pi) ? 0 : 1, p.x, p.y, p.z,
			ViewYaw(i, pi), kBotStateNames[d.state], m_iCurrentTarget[i], d.visible ? 1 : 0,
			d.believed.x, d.believed.y, d.believed.z, d.realDist,
			wp, goal, d.vx, d.vy, d.buttons, m_iStuckFailCount[i], m_iStuckRecoveryTicks[i], d.pushes,
			pi->GetTeamIndex() == TEAM_SURVIVORS ? GetBotBoltCount(i) : -1, m_iSeekingPickupEnt[i],
			pi->GetHealth(), pi->IsObserver() ? 1 : 0);
		m_Dbg[i].pushes = 0;
	}
}

// Every frame: open/close the log as the cvar says, flush once a second,
// write death/spawn events and periodic snapshots.
void SSBotsPlugin::TelFrame()
{
	int tick = gpGlobals->tickcount;
	bool want = ss_bot_telemetry.GetInt() != 0 && m_szLoadedMap[0];
	if (!want) m_bTelFull = false;
	if (want && !m_pTel && !m_bTelFull) TelOpen();
	else if (!want && m_pTel) TelClose();
	if (!m_pTel) return;

	// Deaths and kills come from the engine's score counters: SS respawns a
	// killed Survivor within the same frame, so "alive -> dead" is never seen.
	// The death position is where the player was on the previous frame.
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		IPlayerInfo *pi = (e && !e->IsFree()) ? playerinfomanager->GetPlayerInfo(e) : NULL;
		if (!pi || !pi->IsConnected()) { m_iTelDeaths[i] = m_iTelFrags[i] = -1; continue; }
		int deaths = pi->GetDeathCount(), frags = pi->GetFragCount();
		Vector p = pi->GetAbsOrigin();
		if (m_iTelDeaths[i] >= 0 && deaths > m_iTelDeaths[i]) {
			Vector dp = m_vTelLastPos[i];
			Tel("{\"t\":%d,\"ev\":\"death\",\"id\":%d,\"team\":%d,\"pos\":[%.0f,%.0f,%.0f]}",
				tick, i, pi->GetTeamIndex(), dp.x, dp.y, dp.z);
		}
		if (m_iTelFrags[i] >= 0 && frags > m_iTelFrags[i]) {
			Tel("{\"t\":%d,\"ev\":\"kill\",\"id\":%d,\"team\":%d,\"n\":%d}",
				tick, i, pi->GetTeamIndex(), frags - m_iTelFrags[i]);
		}
		m_iTelDeaths[i]  = deaths; // also re-baselines after a reset / new player
		m_iTelFrags[i]   = frags;
		m_vTelLastPos[i] = p;
	}

	int interval = ss_bot_telemetry_interval.GetInt();
	if (interval < 1) interval = 1;
	if (tick % interval == 0) TelSnapshot();
	if (m_pTel && tick >= m_iTelNextFlushTick) {
		fflush(m_pTel); // lets someone tail the log live
		m_iTelNextFlushTick = tick + (int)(1.0f / TickInterval());
	}
}

// Records what DriveBot decided this tick, logs attack presses, and sends the command.
void SSBotsPlugin::SendBotCmd(int client, IBotController *ctrl, CBotCmd &cmd, int state)
{
	BotDebug &d = m_Dbg[client];
	d.state = state;
	if ((cmd.buttons & IN_ATTACK) && !(d.buttons & IN_ATTACK) && m_pTel) {
		Tel("{\"t\":%d,\"ev\":\"attack\",\"id\":%d,\"tgt\":%d,\"rd\":%.0f,\"vis\":%d}",
			gpGlobals->tickcount, client, m_iCurrentTarget[client], d.realDist, d.visible ? 1 : 0);
	}
	// Duck once airborne: a plain jump clears ~21u, a crouch-jump ~56u (crates, ledges).
	int tick = gpGlobals->tickcount;
	if ((cmd.buttons & IN_JUMP) && !(d.buttons & IN_JUMP)) m_iJumpTick[client] = tick;
	int air = tick - m_iJumpTick[client];
	if (air >= 2 && air <= 24) cmd.buttons |= IN_DUCK;
	d.buttons = cmd.buttons;
	ctrl->RunPlayerMove(&cmd);
}

void SSBotsPlugin::PollInbox()
{
	if (!ss_bot_inbox.GetInt()) return;
	char path[512], work[512];
	MakeAddonPath(path, sizeof(path), "cmd.txt");
	MakeAddonPath(work, sizeof(work), "cmd.processing");
	// Rename first: whatever gets appended meanwhile lands in a fresh cmd.txt.
	remove(work);
	if (rename(path, work) != 0) return;
	FILE *fp = fopen(work, "r");
	if (!fp) return;
	char line[256], lineJ[300];
	int n = 0;
	while (fgets(line, sizeof(line), fp) && n < 64) {
		size_t len = strlen(line);
		while (len && (line[len-1] == '\n' || line[len-1] == '\r' || line[len-1] == ' ')) line[--len] = '\0';
		if (!len || line[0] == '#' || (line[0] == '/' && line[1] == '/')) continue;
		Msg("[SS Bots] inbox: %s\n", line);
		Tel("{\"t\":%d,\"ev\":\"cmd\",\"line\":%s}", gpGlobals->tickcount, JsonStr(line, lineJ, sizeof(lineJ)));
		char cmdline[260];
		snprintf(cmdline, sizeof(cmdline), "%s\n", line);
		engine->ServerCommand(cmdline);
		n++;
	}
	fclose(fp);
	remove(work);
}

CON_COMMAND(ss_bot_mark, "Write a marker into the telemetry log at your position: ss_bot_mark <text>")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (!g_SSBotsPlugin.m_pTel) {
		Msg("[SS Bots] telemetry is off (ss_bot_telemetry 1)\n");
		return;
	}
	Vector pos(0, 0, 0);
	GetCallerPosition(pos);
	char textJ[300];
	g_SSBotsPlugin.Tel("{\"t\":%d,\"ev\":\"mark\",\"pos\":[%.0f,%.0f,%.0f],\"text\":%s}",
		gpGlobals->tickcount, pos.x, pos.y, pos.z, JsonStr(args.ArgS(), textJ, sizeof(textJ)));
	Msg("[SS Bots] mark written at (%.0f, %.0f, %.0f)\n", pos.x, pos.y, pos.z);
}

