/**
 * commands.cpp - console commands and the ss_bot_help reference.
 */

#include "bot_common.h"

//======================================================================
// Console commands
//======================================================================

CON_COMMAND(ss_bot_add, "Add a bot: ss_bot_add [survivor|suicider|auto]")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	int team = 0;
	if (args.ArgC() >= 2) {
		const char *a = args.Arg(1);
		if (!stricmp(a, "survivor") || !stricmp(a, "survivors") || !strcmp(a, "3"))
			team = TEAM_SURVIVORS;
		else if (!stricmp(a, "suicider") || !stricmp(a, "suiciders") || !strcmp(a, "2"))
			team = TEAM_SUICIDERS;
	}
	g_SSBotsPlugin.AddBot(team);
}

CON_COMMAND(ss_bot_kickall, "Kick all our bots")
{
	int n = g_SSBotsPlugin.KickAllBots();
	Msg("[SS Bots] Kicked %d bot(s).\n", n);
}

CON_COMMAND(ss_bot_list, "List bots and state")
{
	g_SSBotsPlugin.ListBots();
}

CON_COMMAND(ss_bot_ai, "Toggle AI: ss_bot_ai [0|1]")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (args.ArgC() >= 2) {
		g_SSBotsPlugin.m_bAIEnabled = (atoi(args.Arg(1)) != 0);
		ss_bot_ai_enabled.SetValue(g_SSBotsPlugin.m_bAIEnabled ? 1 : 0);
	}
	Msg("[SS Bots] AI is %s\n", g_SSBotsPlugin.m_bAIEnabled ? "ENABLED" : "DISABLED");
}

CON_COMMAND(ss_bot_addmany, "Add several bots: ss_bot_addmany <count> [team]")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (args.ArgC() < 2) { Msg("Usage: ss_bot_addmany <count> [team]\n"); return; }
	int n = atoi(args.Arg(1));
	if (n < 1) n = 1;
	if (n > 16) n = 16;
	int team = 0;
	if (args.ArgC() >= 3) {
		const char *a = args.Arg(2);
		if (!stricmp(a, "survivor") || !stricmp(a, "survivors") || !strcmp(a, "3"))
			team = TEAM_SURVIVORS;
		else if (!stricmp(a, "suicider") || !stricmp(a, "suiciders") || !strcmp(a, "2"))
			team = TEAM_SUICIDERS;
	}
	for (int i = 0; i < n; i++) g_SSBotsPlugin.AddBot(team);
}

// ---- Waypoint commands ----

// Position of the player who typed the command. Falls back to the first live
// human (server console, or listen-server host whose commands arrive as the
// server).
bool GetCallerPosition(Vector &out)
{
	if (g_iCommandClient >= 1 && g_iCommandClientTick == gpGlobals->tickcount
		&& g_iCommandClient <= gpGlobals->maxClients) {
		edict_t *e = PEntityOfEntIndex(g_iCommandClient);
		IPlayerInfo *pi = (e && !e->IsFree()) ? playerinfomanager->GetPlayerInfo(e) : NULL;
		if (pi && !PlayerDead(pi) && !pi->IsFakeClient()) {
			out = pi->GetAbsOrigin();
			return true;
		}
	}
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi) || pi->IsFakeClient()) continue;
		out = pi->GetAbsOrigin();
		return true;
	}
	return false;
}

CON_COMMAND(ss_waypoint_add, "Add a waypoint at the first real player's current position")
{
	Vector pos;
	if (!GetCallerPosition(pos)) {
		Msg("[SS Bots] No live human player to place waypoint from.\n");
		return;
	}
	int idx = g_SSBotsPlugin.Waypoints_AddAtPos(pos);
	if (idx < 0) {
		Msg("[SS Bots] Waypoint list full (max %d).\n", MAX_WAYPOINTS);
	} else {
		Msg("[SS Bots] Added waypoint %d at (%.0f, %.0f, %.0f)\n",
			idx, pos.x, pos.y, pos.z);
	}
}

CON_COMMAND(ss_waypoint_delete, "Delete a waypoint: ss_waypoint_delete [index]. Without index: the one nearest to you (max 200u).")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	int idx;
	if (args.ArgC() >= 2) {
		idx = atoi(args.Arg(1));
	} else {
		Vector pos;
		if (!GetCallerPosition(pos)) {
			Msg("[SS Bots] No live human player to find a waypoint from.\n");
			return;
		}
		idx = g_SSBotsPlugin.Waypoints_FindNearest(pos, 200.0f);
	}
	Vector w = g_SSBotsPlugin.Waypoints_Get(idx);
	if (!g_SSBotsPlugin.Waypoints_Delete(idx)) {
		Msg("[SS Bots] No waypoint to delete (index out of range or none within 200u).\n");
		return;
	}
	Msg("[SS Bots] Deleted waypoint %d at (%.0f, %.0f, %.0f). %d left (not saved).\n",
		idx, w.x, w.y, w.z, g_SSBotsPlugin.m_iWaypointCount);
}

CON_COMMAND(ss_waypoint_save, "Save waypoints for current map")
{
	g_SSBotsPlugin.Waypoints_SaveForMap();
}

CON_COMMAND(ss_waypoint_clear, "Clear all waypoints (not saved)")
{
	g_SSBotsPlugin.Waypoints_Clear();
	Msg("[SS Bots] Waypoints cleared.\n");
}

CON_COMMAND(ss_waypoint_generate, "Replace waypoints with an automatic flood-fill from spawn points: ss_waypoint_generate [spacing]. Not saved until ss_waypoint_save.")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	float spacing = (args.ArgC() >= 2) ? (float)atof(args.Arg(1))
	                                   : ss_bot_waypoint_gen_spacing.GetFloat();
	g_SSBotsPlugin.Waypoints_Clear();
	g_SSBotsPlugin.Waypoints_Generate(spacing);
	Msg("[SS Bots] Check with ss_waypoint_visible 1, then ss_waypoint_save to keep them.\n");
}

CON_COMMAND(ss_waypoint_reload, "Reload waypoints from disk for current map")
{
	g_SSBotsPlugin.Waypoints_LoadForMap(g_SSBotsPlugin.m_szLoadedMap);
}

CON_COMMAND(ss_bot_preset, "Apply difficulty preset: ss_bot_preset easy|medium|hard")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (args.ArgC() < 2) {
		Msg("Usage: ss_bot_preset easy|medium|hard\n");
		return;
	}
	g_SSBotsPlugin.ApplyDifficultyPreset(args.Arg(1));
}

CON_COMMAND(ss_waypoint_trace, "Toggle waypoint-trace mode: ss_waypoint_trace [0|1]. Auto-drops waypoints at your position while active.")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	bool newState;
	if (args.ArgC() >= 2) {
		newState = (atoi(args.Arg(1)) != 0);
	} else {
		newState = !g_SSBotsPlugin.m_bWaypointTraceActive;
	}
	g_SSBotsPlugin.m_bWaypointTraceActive = newState;
	if (newState) {
		// Remember who records, and seed last-traced with their position so
		// we don't instantly drop a waypoint on top of an existing one.
		bool fromCaller = g_iCommandClient >= 1 && g_iCommandClientTick == gpGlobals->tickcount;
		g_SSBotsPlugin.m_iTraceClient = fromCaller ? g_iCommandClient : 0;
		Vector pos;
		if (GetCallerPosition(pos)) g_SSBotsPlugin.m_vLastTracedPos = pos;
		// Trace implies visibility.
		g_SSBotsPlugin.m_bWaypointsVisible = true;
	}
	Msg("[SS Bots] waypoint trace is %s%s\n",
		newState ? "ON" : "OFF (paused)",
		newState ? " — walk around to drop waypoints" : "");
}

CON_COMMAND(ss_bot_trail, "Toggle bot path-trail debug visualization: ss_bot_trail [0|1]. Drops a colored box at each bot's position every ~32 units they move.")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (args.ArgC() >= 2)
		g_SSBotsPlugin.m_bTrailsEnabled = (atoi(args.Arg(1)) != 0);
	else
		g_SSBotsPlugin.m_bTrailsEnabled = !g_SSBotsPlugin.m_bTrailsEnabled;
	if (!g_SSBotsPlugin.m_bTrailsEnabled)
		g_SSBotsPlugin.ClearBotTrails();
	Msg("[SS Bots] bot trails: %s%s\n",
		g_SSBotsPlugin.m_bTrailsEnabled ? "ON" : "OFF",
		g_SSBotsPlugin.m_bTrailsEnabled
			? " — each bot leaves a unique-colored breadcrumb trail"
			: " (cleared)");
}

CON_COMMAND(ss_bot_path, "Toggle drawing each bot's planned A* route: ss_bot_path [0|1]")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (args.ArgC() >= 2)
		g_SSBotsPlugin.m_bPathsVisible = (atoi(args.Arg(1)) != 0);
	else
		g_SSBotsPlugin.m_bPathsVisible = !g_SSBotsPlugin.m_bPathsVisible;
	Msg("[SS Bots] bot routes: %s\n", g_SSBotsPlugin.m_bPathsVisible
		? "ON (bot-colored lines from each bot to its goal; needs waypoints)" : "OFF");
}

CON_COMMAND(ss_bot_trail_clear, "Clear all recorded bot trail points without disabling tracking.")
{
	g_SSBotsPlugin.ClearBotTrails();
	Msg("[SS Bots] bot trails cleared\n");
}

CON_COMMAND(ss_waypoint_visible, "Toggle waypoint visualization: ss_waypoint_visible [0|1]")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (args.ArgC() >= 2)
		g_SSBotsPlugin.m_bWaypointsVisible = (atoi(args.Arg(1)) != 0);
	else
		g_SSBotsPlugin.m_bWaypointsVisible = !g_SSBotsPlugin.m_bWaypointsVisible;

	Msg("[SS Bots] waypoint visualization is %s\n",
		g_SSBotsPlugin.m_bWaypointsVisible ? "ON" : "OFF");
}

// Helper: read the player's eye-angle yaw/pitch via the m_angEyeAngles
// netprop (CHL2MP_Player). Falls back to body angles if not found.
bool GetPlayerEyeAngles(int idx, QAngle &out)
{
	// Try to find offsets once and cache them per call.
	static int sPitchOff = INVALID_OFFSET;
	static int sYawOff   = INVALID_OFFSET;
	static bool sLookedUp = false;
	if (!sLookedUp) {
		sLookedUp = true;
		sPitchOff = g_SSBotsPlugin.FindSendPropForClass("CHL2MP_Player", "m_angEyeAngles[0]");
		sYawOff   = g_SSBotsPlugin.FindSendPropForClass("CHL2MP_Player", "m_angEyeAngles[1]");
		if (sPitchOff == INVALID_OFFSET)
			sPitchOff = g_SSBotsPlugin.FindSendPropForClass("CBasePlayer", "m_angEyeAngles[0]");
		if (sYawOff == INVALID_OFFSET)
			sYawOff = g_SSBotsPlugin.FindSendPropForClass("CBasePlayer", "m_angEyeAngles[1]");
	}
	edict_t *e = PEntityOfEntIndex(idx);
	if (!e || e->IsFree()) return false;
	IServerUnknown *iu = e->GetUnknown(); if (!iu) return false;
	void *base = iu->GetBaseEntity();    if (!base) return false;
	if (sPitchOff == INVALID_OFFSET || sYawOff == INVALID_OFFSET) return false;
	out.x = *(float*)((char*)base + sPitchOff);
	out.y = *(float*)((char*)base + sYawOff);
	out.z = 0.0f;
	return true;
}

static void DescribeTraceHit(const trace_t &tr, const char *label)
{
	if (!(tr.fraction < 1.0f)) {
		Msg("  %s: NO HIT (frac=1.0)\n", label);
		return;
	}
	const char *cls = "(world)";
	int idx = 0;
	if (tr.m_pEnt) {
		IHandleEntity *ihe = (IHandleEntity *)tr.m_pEnt;
		idx = ihe->GetRefEHandle().GetEntryIndex();
		if (idx > 0 && idx < 2048) {
			edict_t *he = PEntityOfEntIndex(idx);
			if (he && he->GetClassName()) cls = he->GetClassName();
		} else {
			cls = "(worldspawn/static)";
		}
	}
	Msg("  %s: frac=%.3f endpos=(%.0f,%.0f,%.0f) ent=%d cls=%s\n",
		label, tr.fraction, tr.endpos.x, tr.endpos.y, tr.endpos.z, idx, cls);
}

CON_COMMAND(ss_bot_scan_forward, "Verbose: scan multiple traces forward from your eyes to find out what entities (or world) are in front. Useful for figuring out why pushable detection fails.")
{
	edict_t *me = NULL;
	IPlayerInfo *mePI = NULL;
	int meIdx = 0;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *te = PEntityOfEntIndex(i);
		if (!te || te->IsFree()) continue;
		IPlayerInfo *tpi = playerinfomanager->GetPlayerInfo(te);
		if (!tpi || tpi->IsFakeClient() || PlayerDead(tpi)) continue;
		me = te; mePI = tpi; meIdx = i; break;
	}
	if (!me || !mePI) { Msg("[SS Bots] No live human to trace from.\n"); return; }
	if (!enginetrace)  { Msg("[SS Bots] No engine trace.\n"); return; }

	// Try eye angles (real look direction) first, fall back to body angles.
	QAngle ang;
	bool gotEye = GetPlayerEyeAngles(meIdx, ang);
	if (!gotEye) ang = mePI->GetAbsAngles();
	Msg("[SS Bots scan] using %s angles pitch=%.1f yaw=%.1f\n",
		gotEye ? "EYE" : "BODY", ang.x, ang.y);

	float pitchRad = ang.x * (float)M_PI / 180.0f;
	float yawRad   = ang.y * (float)M_PI / 180.0f;
	Vector fwd(
		cosf(pitchRad) * cosf(yawRad),
		cosf(pitchRad) * sinf(yawRad),
		-sinf(pitchRad)
	);

	Vector eye = mePI->GetAbsOrigin(); eye.z += 64.0f;

	CBotLOSFilter filter(me->GetIServerEntity(), NULL);

	// Run trace pairs: each (z-offset-from-feet, content-mask) combination.
	// This shows us at what height + what content type the obstacle responds.
	struct ProbeDef { const char *label; float zHeight; unsigned int mask; };
	const ProbeDef probes[] = {
		{ "ray eye+MASK_SHOT       ", 64.0f, MASK_SHOT },
		{ "ray waist+MASK_SHOT     ", 32.0f, MASK_SHOT },
		{ "ray knee+MASK_SHOT      ", 16.0f, MASK_SHOT },
		{ "ray foot+MASK_SHOT      ",  4.0f, MASK_SHOT },
		{ "ray eye+MASK_PLAYERSOLID", 64.0f, MASK_PLAYERSOLID },
		{ "ray eye+MASK_SOLID      ", 64.0f, MASK_SOLID },
		{ "ray eye+MASK_ALL        ", 64.0f, MASK_ALL },
	};

	Vector basePos = mePI->GetAbsOrigin();
	for (int p = 0; p < (int)(sizeof(probes)/sizeof(probes[0])); p++) {
		Vector start = basePos; start.z += probes[p].zHeight;
		Vector end   = start + fwd * 200.0f;
		Ray_t ray; ray.Init(start, end);
		trace_t tr;
		enginetrace->TraceRay(ray, probes[p].mask, &filter, &tr);
		DescribeTraceHit(tr, probes[p].label);
	}

	// Hull trace: uses the standing player hull. Catches entities that a
	// thin ray might miss (e.g. tall thin posts to either side).
	Vector hullMins(-16.0f, -16.0f, 0.0f);
	Vector hullMaxs( 16.0f,  16.0f, 72.0f);
	Vector start = basePos; // feet
	Vector end   = start + fwd * 200.0f;
	Ray_t hray;
	hray.Init(start, end, hullMins, hullMaxs);
	trace_t htr;
	enginetrace->TraceRay(hray, MASK_PLAYERSOLID, &filter, &htr);
	DescribeTraceHit(htr, "hull player +MASK_PLAYERSOLID");
}

CON_COMMAND(ss_bot_los, "Show what blocks the bot sight line: ss_bot_los <from client> <to client>")
{
#if SOURCE_ENGINE <= SE_DARKMESSIAH
	CCommand args;
#endif
	if (args.ArgC() < 3 || !enginetrace) { Msg("Usage: ss_bot_los <from> <to>\n"); return; }
	int a = atoi(args.Arg(1)), b = atoi(args.Arg(2));
	if (a < 1 || b < 1 || a > gpGlobals->maxClients || b > gpGlobals->maxClients) { Msg("[SS Bots] bad client index\n"); return; }
	edict_t *ea = PEntityOfEntIndex(a), *eb = PEntityOfEntIndex(b);
	IPlayerInfo *pa = (ea && !ea->IsFree()) ? playerinfomanager->GetPlayerInfo(ea) : NULL;
	IPlayerInfo *pb = (eb && !eb->IsFree()) ? playerinfomanager->GetPlayerInfo(eb) : NULL;
	if (!pa || !pb) { Msg("[SS Bots] no such player\n"); return; }
	Ray_t ray;
	ray.Init(pa->GetAbsOrigin() + Vector(0, 0, 64), pb->GetAbsOrigin() + Vector(0, 0, 48));
	CBotLOSFilter filter(ea->GetIServerEntity(), eb->GetIServerEntity());
	trace_t tr;
	enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
	DescribeTraceHit(tr, "los MASK_SHOT");
	Msg("[SS Bots] HasLineOfSight=%d\n", g_SSBotsPlugin.HasLineOfSight(a, b) ? 1 : 0);
}

CON_COMMAND(ss_bot_dump_state, "Dump each bot's velocity/maxspeed/position. Useful to diagnose why push isn't working.")
{
	Msg("[SS Bots dump] offsets: vel=(%d,%d,%d) maxspeed=%d\n",
		g_SSBotsPlugin.m_iVelXOffset,
		g_SSBotsPlugin.m_iVelYOffset,
		g_SSBotsPlugin.m_iVelZOffset,
		g_SSBotsPlugin.m_iMaxspeedOffset);
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi) continue;
		if (!g_SSBotsPlugin.m_bIsOurBot[i] && !pi->IsFakeClient()) {
			// Also dump real human players for comparison.
		}
		IServerUnknown *iu = e->GetUnknown();
		void *baseEnt = iu ? (void *)iu->GetBaseEntity() : NULL;

		float vx = 0, vy = 0, vz = 0, ms = -1.0f;
		if (baseEnt) {
			if (g_SSBotsPlugin.m_iVelXOffset != INVALID_OFFSET)
				vx = *(float *)((char *)baseEnt + g_SSBotsPlugin.m_iVelXOffset);
			if (g_SSBotsPlugin.m_iVelYOffset != INVALID_OFFSET)
				vy = *(float *)((char *)baseEnt + g_SSBotsPlugin.m_iVelYOffset);
			if (g_SSBotsPlugin.m_iVelZOffset != INVALID_OFFSET)
				vz = *(float *)((char *)baseEnt + g_SSBotsPlugin.m_iVelZOffset);
			if (g_SSBotsPlugin.m_iMaxspeedOffset != INVALID_OFFSET)
				ms = *(float *)((char *)baseEnt + g_SSBotsPlugin.m_iMaxspeedOffset);
		}
		float vMag = sqrtf(vx*vx + vy*vy + vz*vz);
		Vector pos = pi->GetAbsOrigin();
		const char *name = pi->GetName() ? pi->GetName() : "?";
		bool ourBot = g_SSBotsPlugin.m_bIsOurBot[i];
		bool fake   = pi->IsFakeClient();
		bool dead   = PlayerDead(pi);
		int  team   = pi->GetTeamIndex();
		int  tgt    = g_SSBotsPlugin.m_iCurrentTarget[i];
		Msg("  [%d] %s ourBot=%d fake=%d dead=%d team=%d tgt=%d pos=(%.0f,%.0f,%.0f) vel=(%.0f,%.0f,%.0f) |v|=%.1f maxspeed=%.1f\n",
			i, name, ourBot ? 1 : 0, fake ? 1 : 0, dead ? 1 : 0,
			team, tgt, pos.x, pos.y, pos.z, vx, vy, vz, vMag, ms);
	}
}

CON_COMMAND(ss_bot_help, "Show a list of all SS Bots commands and tuning cvars")
{
	Msg("\n");
	Msg("================ SS Bots — Command Reference ================\n");
	Msg("\n");
	Msg("BOT MANAGEMENT\n");
	Msg("  ss_bot_add [survivor|suicider|auto]   Add one bot to chosen team\n");
	Msg("  ss_bot_addmany <n> [team]             Add several bots at once\n");
	Msg("  ss_bot_kickall                        Kick every bot we added\n");
	Msg("  ss_bot_list                           List all active bots\n");
	Msg("  ss_bot_ai [0|1]                       Toggle AI on/off\n");
	Msg("  ss_bot_preset easy|medium|hard        Apply difficulty preset\n");
	Msg("  ss_bot_menu                           In-game menu for all of this, on a key:\n");
	Msg("                                        bind b ss_bot_menu  (needs ss_botmenu.smx)\n");
	Msg("\n");
	Msg("WAYPOINTS — drop guide-points so bots can navigate around obstacles\n");
	Msg("  ss_waypoint_trace [0|1]               Toggle auto-drop mode (walk around\n");
	Msg("                                        with this on; waypoints are placed\n");
	Msg("                                        every ~96 units you walk)\n");
	Msg("  ss_waypoint_generate [spacing]        Auto-create waypoints by flood-fill from\n");
	Msg("                                        spawn points (replaces current set)\n");
	Msg("  ss_waypoint_add                       Manually drop ONE at your position\n");
	Msg("  ss_waypoint_delete [index]            Delete nearest waypoint (or by index)\n");
	Msg("  ss_waypoint_save                      Save waypoints for current map\n");
	Msg("  ss_waypoint_reload                    Reload from disk\n");
	Msg("  ss_waypoint_clear                     Erase all (not saved)\n");
	Msg("  ss_waypoint_list                      Print all loaded waypoints\n");
	Msg("  ss_waypoint_visible [0|1]             Show waypoints in-world as boxes\n");
	Msg("\n");
	Msg("PHYSICS PUSH (lets bots shove props out of the way)\n");
	Msg("  ss_botpush_status                     Show current push settings\n");
	Msg("  ss_botpush_enabled 0|1                Master switch\n");
	Msg("  ss_botpush_vel_per_tick <N>           Push strength per tick (default 80)\n");
	Msg("  ss_botpush_max_speed <N>              Fastest a pushed prop gets (default 90 = human, 0 = no limit)\n");
	Msg("  ss_botpush_radius <N>                 Push sphere radius (default 75)\n");
	Msg("  ss_botpush_curb_boost <N>             Vertical hop when prop stuck (default 90)\n");
	Msg("  ss_botpush_debug 0|1                  Verbose per-tick push log\n");
	Msg("  (needs ss_botpush.smx loaded: it reports the physics offset)\n");
	Msg("\n");
	Msg("DEBUG VISUALIZATION\n");
	Msg("  ss_bot_trail [0|1]                    Toggle colored breadcrumb trail per bot\n");
	Msg("  ss_bot_trail_clear                    Erase recorded trail points\n");
	Msg("  ss_bot_path [0|1]                     Draw each bot's planned A* route\n");
	Msg("  ss_bot_telemetry 0|1                  JSON-lines log -> addons/ss_bots_mm/logs/\n");
	Msg("  ss_bot_mark <text>                    Put a marker into the log at your position\n");
	Msg("  (commands in addons/ss_bots_mm/cmd.txt run once per second; ss_bot_inbox 0 = off)\n");
	Msg("  ss_bot_dump_state                     Dump each bot's pos/vel/target\n");
	Msg("  ss_bot_los <from> <to>                Show what blocks the sight line between two players\n");
	Msg("\n");
	Msg("AI TUNING (commonly adjusted)\n");
	Msg("  ss_bot_target_assign 0|1              0 = always nearest enemy (default)\n");
	Msg("                                        1 = round-robin distribute Suiciders\n");
	Msg("  ss_bot_suicider_detonate_range <N>    Closer than this -> Suicider detonates\n");
	Msg("  ss_bot_survivor_fire_range <N>        Max range Survivor opens fire\n");
	Msg("  ss_bot_aim_error_deg <N>              Aim noise in degrees (default 2)\n");
	Msg("  ss_bot_reaction_ticks <N>             Reaction delay in ticks\n");
	Msg("\n");
	Msg("PERCEPTION & TACTICS\n");
	Msg("  ss_bot_perception 0|1                 1 = bots must see/hear enemies (default)\n");
	Msg("  ss_bot_fov_deg / _vision_range / _hearing_range / _memory_seconds\n");
	Msg("  ss_bot_team_share 0|1                 Share sightings within the team\n");
	Msg("  ss_bot_search_hint_radius <N>         Suiciders search near the nearest Survivor\n");
	Msg("  ss_bot_skill_variance <N>             Per-bot spread of aim/reaction/speed\n");
	Msg("  ss_bot_flank_variance <N>             Suiciders spread over different routes\n");
	Msg("  ss_bot_suicider_zigzag <N>            Sideways weave speed (0 = off)\n");
	Msg("  ss_bot_suicider_ambush 0|1            Sneak to a hidden spot near the target before rushing\n");
	Msg("  ss_bot_suicider_pincer 0|1            Suiciders sharing a target surround it and rush together\n");
	Msg("  ss_bot_footstep_hearing_range <N>     Hear sprinting enemies within N units (0 = off)\n");
	Msg("  ss_bot_ammo_topup_threshold <N>       Grab nearby ammo at this many bolts or fewer\n");
	Msg("  ss_bot_survivor_strafe_speed <N>      Sideways dodge speed (0 = off)\n");
	Msg("  ss_bot_survivor_retreat 0|1           Retreat along waypoints when threatened\n");
	Msg("  ss_bot_autojump 0|1                   Jump knee-high obstacles\n");
	Msg("  ss_bot_gunfire_hearing_range <N>      Notice shots within N units (0 = off)\n");
	Msg("  ss_bot_survivor_vantage 0|1           Idle Survivors take up vantage points\n");
	Msg("  ss_bot_team_tactics 0|1               Pack attacks / Survivor groups (default off)\n");
	Msg("  Settings file: cfg/ss_bots_mm.cfg (executed on every map start)\n");
	Msg("\n");
	Msg("HOW TO RECORD WAYPOINTS FOR A NEW MAP\n");
	Msg("  1) Load the map.\n");
	Msg("  2) Console: ss_waypoint_visible 1   (so you can see them)\n");
	Msg("  3) Console: ss_waypoint_trace 1     (start auto-recording)\n");
	Msg("  4) Walk the map naturally — focus on choke points, corners, doorways,\n");
	Msg("     spots where bots tend to get stuck. Wide open ground doesn't need\n");
	Msg("     many waypoints; the bots walk straight when they have line of sight.\n");
	Msg("  5) Console: ss_waypoint_trace 0     (stop)\n");
	Msg("  6) Console: ss_waypoint_save\n");
	Msg("  7) File goes to addons/ss_bots_mm/waypoints/<mapname>.txt\n");
	Msg("\n");
	Msg("=============================================================\n");
	Msg("\n");
}

CON_COMMAND(ss_waypoint_list, "List all waypoints")
{
	Msg("[SS Bots] %d waypoint(s) on map %s:\n",
		g_SSBotsPlugin.m_iWaypointCount, g_SSBotsPlugin.m_szLoadedMap);
	for (int i = 0; i < g_SSBotsPlugin.m_iWaypointCount; i++) {
		Vector w = g_SSBotsPlugin.m_Waypoints[i];
		Msg("  [%d] (%.0f, %.0f, %.0f)\n", i, w.x, w.y, w.z);
	}
}

