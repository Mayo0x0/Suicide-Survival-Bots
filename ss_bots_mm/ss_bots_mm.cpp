/**
 * ss_bots_mm.cpp
 *
 * Metamod:Source plugin that drives fake-client bots for Suicide Survival.
 * Calls IBotController::RunPlayerMove each server tick with a synthesized
 * CBotCmd. See README / plan file for the full rationale.
 *
 * Features:
 *   - Spawn/kick bots via console commands
 *   - Autonomous combat (Suicider rushes + detonates; Survivor aims + fires)
 *   - Death-aware respawn nudging (press-release cycle + jointeam fallback)
 *   - Conditional Suicider sprint (IN_SPEED only when target within range)
 *   - Survivor ammo awareness (detect low XBow bolts -> path to item_ammo_*)
 *   - Per-map waypoint system for navigation around obstacles
 */

#include "bot_common.h"

// Hook declarations
SH_DECL_HOOK3_void(IServerGameDLL, ServerActivate, SH_NOATTRIB, 0, edict_t *, int, int);
SH_DECL_HOOK6(IServerGameDLL, LevelInit,          SH_NOATTRIB, 0, bool,
	char const *, char const *, char const *, char const *, bool, bool);
SH_DECL_HOOK1_void(IServerGameDLL, GameFrame,     SH_NOATTRIB, 0, bool);
SH_DECL_HOOK0_void(IServerGameDLL, LevelShutdown, SH_NOATTRIB, 0);
SH_DECL_HOOK1_void(IServerGameClients, ClientDisconnect, SH_NOATTRIB, 0, edict_t *);
SH_DECL_HOOK1_void(IServerGameClients, SetCommandClient, SH_NOATTRIB, 0, int);

// Entindex of the client whose command is executing (0 = server console) and
// the tick it was set, so a stale value from an earlier command is ignored.
int g_iCommandClient     = 0;
int g_iCommandClientTick = -1;

// Global state
SSBotsPlugin g_SSBotsPlugin;

IVEngineServer     *engine             = NULL;
IServerGameDLL     *server             = NULL;
IServerGameClients *gameclients        = NULL;
IServerPluginHelpers *helpers          = NULL;
IPlayerInfoManager *playerinfomanager  = NULL;
IBotManager        *botmanager         = NULL;
IEngineTrace       *enginetrace        = NULL;
IVDebugOverlay     *debugoverlay       = NULL;
IServerPluginCallbacks *vsp_callbacks  = NULL;
ICvar              *icvar              = NULL;
CGlobalVars        *gpGlobals          = NULL;

// ConVars: combat
ConVar ss_bot_ai_enabled("ss_bot_ai_enabled", "1", 0,
	"Enable AI for our bots.");
ConVar ss_bot_suicider_speed("ss_bot_suicider_speed", "320", 0,
	"Forward speed of a Suicider bot closing in (u/s).");
ConVar ss_bot_suicider_detonate_range("ss_bot_suicider_detonate_range", "150", 0,
	"Distance at which a Suicider bot triggers +attack to detonate.");
ConVar ss_bot_suicider_sprint("ss_bot_suicider_sprint", "1", 0,
	"Suicider bots hold +speed while closing in (0 = walk only).");
ConVar ss_bot_suicider_sprint_range("ss_bot_suicider_sprint_range", "900", 0,
	"Only sprint when target is within this range (u). Outside -> walk.");
ConVar ss_bot_survivor_fire_range("ss_bot_survivor_fire_range", "2000", 0,
	"Max distance at which a Survivor bot fires.");
ConVar ss_bot_survivor_backup_range("ss_bot_survivor_backup_range", "500", 0,
	"Distance at which a Survivor bot starts backing away.");
ConVar ss_bot_survivor_back_speed("ss_bot_survivor_back_speed", "200", 0,
	"Backup speed of a Survivor bot retreating (u/s).");
ConVar ss_bot_survivor_advance_speed("ss_bot_survivor_advance_speed", "200", 0,
	"Forward speed of a Survivor bot when navigating via waypoints toward a target it can't see directly (u/s).");
ConVar ss_bot_waypoint_skip_los("ss_bot_waypoint_skip_los", "1", 0,
	"If 1 and the bot has direct line-of-sight to its target, skip the waypoint network and walk straight at it.");
ConVar ss_bot_respawn_ticks("ss_bot_respawn_ticks", "25", 0,
	"Frames between 'jointeam' respawn nudges (25 ~= 0.38s, above rate limit).");
ConVar ss_bot_los_check("ss_bot_los_check", "1", 0,
	"Require line-of-sight before firing / detonating (0 = always fire).");

// ConVars: aim noise + reaction time
ConVar ss_bot_aim_error_deg("ss_bot_aim_error_deg", "2.0", 0,
	"Peak aim error in degrees applied at the moment a bot acquires a new target.");
ConVar ss_bot_aim_converge_ticks("ss_bot_aim_converge_ticks", "30", 0,
	"Ticks over which aim error decays to 0 (30 ~= 0.45s).");
ConVar ss_bot_reaction_ticks("ss_bot_reaction_ticks", "15", 0,
	"Ticks to hold fire after acquiring a new target (15 ~= 0.22s).");

// ConVars: target allocation
ConVar ss_bot_target_assign("ss_bot_target_assign", "0", 0,
	"1 = Suiciders round-robin distribute across Survivors. 0 (default) = always pick nearest enemy, re-evaluated every tick.");
ConVar ss_bot_retarget_threat_range("ss_bot_retarget_threat_range", "99999.0", 0,
	"If any enemy is within this distance, override current target with nearest. Default 99999 = always retarget to nearest.");
ConVar ss_bot_perception("ss_bot_perception", "1", 0,
	"1 = bots only know enemies they have seen (FOV + line of sight) or heard nearby, and search for hidden ones. 0 = old omniscient targeting.");
ConVar ss_bot_fov_deg("ss_bot_fov_deg", "120", 0,
	"Bot field of view in degrees (horizontal).");
ConVar ss_bot_vision_range("ss_bot_vision_range", "4000", 0,
	"Max distance (u) at which a bot can spot an enemy.");
ConVar ss_bot_hearing_range("ss_bot_hearing_range", "400", 0,
	"Enemies closer than this (u) are noticed through walls / behind the bot.");
ConVar ss_bot_memory_seconds("ss_bot_memory_seconds", "6", 0,
	"How long a bot remembers an enemy's last known position after losing sight.");
ConVar ss_bot_team_share("ss_bot_team_share", "1", 0,
	"Bots share what they saw with bots on their team (freshest sighting wins).");
ConVar ss_bot_search_hint_radius("ss_bot_search_hint_radius", "800", 0,
	"Suiciders with no known enemy search waypoints within this radius of the nearest Survivor (a rough hunch, not a position). 0 = random waypoints.");
ConVar ss_bot_skill_variance("ss_bot_skill_variance", "0.3", 0,
	"Per-bot spread of aim error / reaction time (+-30% at 0.3) and move speed (+-7.5%). Sampled when a bot is added.");
ConVar ss_bot_flank_variance("ss_bot_flank_variance", "0.6", 0,
	"Suicider route noise: each bot weighs waypoints differently, so they spread over different routes. 0 = all take the shortest.");
ConVar ss_bot_suicider_zigzag("ss_bot_suicider_zigzag", "180", 0,
	"Sideways speed (u/s) of a Suicider weaving while it runs at a visible target. 0 = straight.");
ConVar ss_bot_suicider_zigzag_ticks("ss_bot_suicider_zigzag_ticks", "50", 0,
	"Ticks per full zigzag cycle.");
ConVar ss_bot_survivor_strafe_speed("ss_bot_survivor_strafe_speed", "160", 0,
	"Sideways speed (u/s) a Survivor dodges with while it can see its target. 0 = no strafing.");
ConVar ss_bot_survivor_strafe_min_ticks("ss_bot_survivor_strafe_min_ticks", "40", 0,
	"Minimum ticks before a strafing Survivor changes direction.");
ConVar ss_bot_survivor_strafe_max_ticks("ss_bot_survivor_strafe_max_ticks", "100", 0,
	"Maximum ticks before a strafing Survivor changes direction.");
ConVar ss_bot_survivor_retreat("ss_bot_survivor_retreat", "1", 0,
	"Survivors under threat retreat to the neighboring waypoint farthest from the enemy instead of backpedaling straight.");
ConVar ss_bot_autojump("ss_bot_autojump", "1", 0,
	"Jump over knee-high obstacles in the movement direction (not over pushable props).");
ConVar ss_bot_retarget_margin("ss_bot_retarget_margin", "0.25", 0,
	"Nearest-enemy mode: switch targets only if the new enemy is this much closer (0.25 = 25%). Stops flip-flopping between two enemies at similar range.");
ConVar ss_bot_target_hold_ticks("ss_bot_target_hold_ticks", "8", 0,
	"Minimum ticks (~0.12s at 66Hz) a target is held before allowing another switch (hysteresis to avoid jitter).");

// ConVars: stuck detection
// NOTE: defaults are tuned so bots pushing physics props (slow small movement)
// are NOT flagged as stuck — tiny per-tick pushes accumulate over several
// checks. Only true wall-hangs trigger recovery.
ConVar ss_bot_stuck_enabled("ss_bot_stuck_enabled", "1", 0,
	"Enable stuck-on-wall recovery behavior.");
ConVar ss_bot_stuck_check_ticks("ss_bot_stuck_check_ticks", "33", 0,
	"Ticks between movement checks (33 ~= 0.5s).");
ConVar ss_bot_stuck_min_move("ss_bot_stuck_min_move", "2.0", 0,
	"Minimum distance (u) the bot must move between checks to not count as stuck.");
ConVar ss_bot_stuck_fail_threshold("ss_bot_stuck_fail_threshold", "5", 0,
	"Consecutive failed movement checks before entering recovery.");
ConVar ss_bot_stuck_pushable_multiplier("ss_bot_stuck_pushable_multiplier", "2", 0,
	"When forward trace hits an entity (movable prop), multiply the fail threshold by this. Lets bots push for longer before giving up.");
ConVar ss_bot_stuck_recovery_ticks("ss_bot_stuck_recovery_ticks", "30", 0,
	"Number of ticks spent in stuck-recovery (30 ~= 0.45s).");
ConVar ss_bot_push_jump_fail_count("ss_bot_push_jump_fail_count", "3", 0,
	"At this many consecutive stuck-fails, start adding IN_JUMP + IN_USE to try pushing/mantling obstacles.");
ConVar ss_bot_stuck_debug("ss_bot_stuck_debug", "0", 0,
	"Log diagnostic info when a bot enters stuck recovery.");
ConVar ss_bot_stuck_progress_min("ss_bot_stuck_progress_min", "8.0", 0,
	"Minimum progress (u) toward current target between checks; less = stuck.");

// ConVars: quota
ConVar ss_bot_quota("ss_bot_quota", "0", 0,
	"Total player count target (humans + bots). 0 = disabled.");
ConVar ss_bot_quota_check_seconds("ss_bot_quota_check_seconds", "3.0", 0,
	"How often (seconds) to check and top up to the quota.");
ConVar ss_bot_quota_team("ss_bot_quota_team", "auto", 0,
	"Team for quota-spawned bots: 'auto', 'survivor', or 'suicider'.");

// ConVars: waypoint trace & visualization
ConVar ss_bot_waypoint_trace_distance("ss_bot_waypoint_trace_distance", "96", 0,
	"In trace mode, drop a waypoint every time the tracer moves this far (u).");
ConVar ss_bot_waypoint_visible_radius("ss_bot_waypoint_visible_radius", "24", 0,
	"Half-size of the box drawn at each waypoint (u).");

// Bot trail debug visualization
ConVar ss_bot_trail_sample_distance("ss_bot_trail_sample_distance", "32", 0,
	"Record a trail point each time a bot has moved this many units from its last point.");
ConVar ss_bot_trail_box_radius("ss_bot_trail_box_radius", "8", 0,
	"Half-size of the box drawn at each trail point.");

// ConVars: ammo awareness
ConVar ss_bot_ammo_enabled("ss_bot_ammo_enabled", "1", 0,
	"Enable Survivor bot ammo-seeking behavior.");
ConVar ss_bot_ammo_low_threshold("ss_bot_ammo_low_threshold", "2", 0,
	"Survivor bots seek ammo when total bolts <= this.");
ConVar ss_bot_ammo_search_radius("ss_bot_ammo_search_radius", "1500", 0,
	"Search radius for nearest item_ammo_* pickup (u). With 0 bolts the whole map is searched.");
ConVar ss_bot_ammo_pickup_range("ss_bot_ammo_pickup_range", "30", 0,
	"Distance within which we consider a pickup 'reached' / touched.");
ConVar ss_bot_ammo_move_speed("ss_bot_ammo_move_speed", "320", 0,
	"Movement speed toward an ammo pickup (u/s).");

// ConVars: waypoint system
ConVar ss_bot_waypoints_enabled("ss_bot_waypoints_enabled", "1", 0,
	"Use waypoints for navigation (when target not directly reachable).");
ConVar ss_bot_waypoint_reach_distance("ss_bot_waypoint_reach_distance", "80", 0,
	"Distance at which a waypoint is considered reached.");
ConVar ss_bot_waypoint_link_distance("ss_bot_waypoint_link_distance", "256", 0,
	"Max distance (u) between two waypoints for an automatic A* link (needs a clear player-hull trace).");
ConVar ss_bot_waypoint_repath_ticks("ss_bot_waypoint_repath_ticks", "33", 0,
	"Ticks between A* route recomputations while following waypoints (33 ~= 0.5s).");
ConVar ss_bot_waypoint_autogen("ss_bot_waypoint_autogen", "1", 0,
	"If waypoints are enabled and the map has no waypoint file, generate one by flood-fill (once per map) and save it.");
ConVar ss_bot_waypoint_gen_spacing("ss_bot_waypoint_gen_spacing", "128", 0,
	"Grid spacing (u) for ss_waypoint_generate / autogen. Smaller = denser, max 2048 waypoints per map.");
ConVar ss_bot_waypoint_bias("ss_bot_waypoint_bias", "1.5", 0,
	"Scoring multiplier for waypoint-to-target distance when picking next WP.");

// JSON string literal (with quotes) for arbitrary text: escapes quotes,
// backslashes and control characters.
const char *JsonStr(const char *s, char *buf, size_t n)
{
	size_t o = 0;
	if (n < 3) return "\"\"";
	buf[o++] = '"';
	for (; s && *s && o + 7 < n; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') { buf[o++] = '\\'; buf[o++] = c; }
		else if (c < 0x20) o += snprintf(buf + o, n - o, "\\u%04x", c);
		else buf[o++] = c;
	}
	buf[o++] = '"';
	buf[o] = '\0';
	return buf;
}


// ConCommand base accessor — required to register commands from an MM plugin.
class BaseAccessor : public IConCommandBaseAccessor
{
public:
	bool RegisterConCommandBase(ConCommandBase *pCommandBase)
	{
		return META_REGCVAR(pCommandBase);
	}
} s_BaseAccessor;

PLUGIN_EXPOSE(SSBotsPlugin, g_SSBotsPlugin);

//======================================================================
// Load / Unload
//======================================================================

bool SSBotsPlugin::Load(PluginId id, ISmmAPI *ismm, char *error, size_t maxlen, bool late)
{
	PLUGIN_SAVEVARS();

	GET_V_IFACE_CURRENT(GetEngineFactory, engine,  IVEngineServer, INTERFACEVERSION_VENGINESERVER);
	GET_V_IFACE_CURRENT(GetEngineFactory, helpers, IServerPluginHelpers, INTERFACEVERSION_ISERVERPLUGINHELPERS);
	GET_V_IFACE_CURRENT(GetEngineFactory, icvar,   ICvar, CVAR_INTERFACE_VERSION);
	GET_V_IFACE_CURRENT(GetEngineFactory, enginetrace, IEngineTrace, INTERFACEVERSION_ENGINETRACE_SERVER);
	// Debug overlay is optional — used for waypoint visualization. If not
	// available, waypoints are invisible but everything else still works.
	debugoverlay = (IVDebugOverlay *)ismm->VInterfaceMatch(
		ismm->GetEngineFactory(), VDEBUG_OVERLAY_INTERFACE_VERSION);
	if (!debugoverlay)
		META_LOG(g_PLAPI, "[ss_bots] IVDebugOverlay not found; waypoints invisible.");
	GET_V_IFACE_ANY    (GetServerFactory, server,  IServerGameDLL, INTERFACEVERSION_SERVERGAMEDLL);
	GET_V_IFACE_ANY    (GetServerFactory, gameclients, IServerGameClients, INTERFACEVERSION_SERVERGAMECLIENTS);
	GET_V_IFACE_ANY    (GetServerFactory, playerinfomanager, IPlayerInfoManager, INTERFACEVERSION_PLAYERINFOMANAGER);
	GET_V_IFACE_ANY    (GetServerFactory, botmanager, IBotManager, INTERFACEVERSION_PLAYERBOTMANAGER);

	gpGlobals = ismm->GetCGlobals();

	META_LOG(g_PLAPI, "[ss_bots] plugin loading");

	for (int i = 0; i < MAX_SS_PLAYERS; i++)
		ResetBotState(i);
	m_iBotSerial           = 0;
	m_bAIEnabled           = true;
	m_flQuotaNextCheck     = 0.0f;
	m_bWaypointTraceActive = false;
	m_bWaypointsVisible    = false;
	m_iDebugDrawNextTick   = 0;
	m_vLastTracedPos.Init();
	m_bTrailsEnabled       = false;
	m_bPathsVisible        = false;
	m_iPhysObjOffset       = INVALID_OFFSET;
	m_iPushTickCount       = 0;
	m_iPushPropCacheTick   = -15;
	m_iPushPropCount       = 0;
	m_iPushCount           = 0;

	srand((unsigned int)time(NULL));

	m_iAmmoArrayOffset    = INVALID_OFFSET;
	m_iActiveWeaponOffset = INVALID_OFFSET;
	m_iClip1Offset        = INVALID_OFFSET;
	m_iPrimaryAmmoTypeOffset = INVALID_OFFSET;
	m_iEffectsOffset      = INVALID_OFFSET;
	m_iVelXOffset         = INVALID_OFFSET;
	m_iVelYOffset         = INVALID_OFFSET;
	m_iVelZOffset         = INVALID_OFFSET;
	m_iMaxspeedOffset     = INVALID_OFFSET;

	m_iWaypointCount = 0;
	m_szLoadedMap[0] = '\0';

	if ((vsp_callbacks = ismm->GetVSPInfo(NULL)) == NULL) {
		ismm->AddListener(this, this);
		ismm->EnableVSPListener();
	}

	SH_ADD_HOOK_MEMFUNC(IServerGameDLL, ServerActivate,   server, this, &SSBotsPlugin::Hook_ServerActivate, true);
	SH_ADD_HOOK_MEMFUNC(IServerGameDLL, LevelInit,        server, this, &SSBotsPlugin::Hook_LevelInit, true);
	SH_ADD_HOOK_MEMFUNC(IServerGameDLL, GameFrame,        server, this, &SSBotsPlugin::Hook_GameFrame, true);
	SH_ADD_HOOK_MEMFUNC(IServerGameDLL, LevelShutdown,    server, this, &SSBotsPlugin::Hook_LevelShutdown, false);
	SH_ADD_HOOK_MEMFUNC(IServerGameClients, ClientDisconnect, gameclients, this, &SSBotsPlugin::Hook_ClientDisconnect, true);
	SH_ADD_HOOK_MEMFUNC(IServerGameClients, SetCommandClient, gameclients, this, &SSBotsPlugin::Hook_SetCommandClient, false);

	g_pCVar = icvar;
	ConVar_Register(0, &s_BaseAccessor);

	META_LOG(g_PLAPI, "[ss_bots] plugin loaded OK");
	return true;
}

bool SSBotsPlugin::Unload(char *error, size_t maxlen)
{
	SH_REMOVE_HOOK_MEMFUNC(IServerGameDLL, ServerActivate,   server, this, &SSBotsPlugin::Hook_ServerActivate, true);
	SH_REMOVE_HOOK_MEMFUNC(IServerGameDLL, LevelInit,        server, this, &SSBotsPlugin::Hook_LevelInit, true);
	SH_REMOVE_HOOK_MEMFUNC(IServerGameDLL, GameFrame,        server, this, &SSBotsPlugin::Hook_GameFrame, true);
	SH_REMOVE_HOOK_MEMFUNC(IServerGameDLL, LevelShutdown,    server, this, &SSBotsPlugin::Hook_LevelShutdown, false);
	SH_REMOVE_HOOK_MEMFUNC(IServerGameClients, ClientDisconnect, gameclients, this, &SSBotsPlugin::Hook_ClientDisconnect, true);
	SH_REMOVE_HOOK_MEMFUNC(IServerGameClients, SetCommandClient, gameclients, this, &SSBotsPlugin::Hook_SetCommandClient, false);
	ConVar_Unregister();
	TelClose();
	return true;
}

bool SSBotsPlugin::Pause(char *error, size_t maxlen)   { return true; }
bool SSBotsPlugin::Unpause(char *error, size_t maxlen) { return true; }
void SSBotsPlugin::AllPluginsLoaded() {}
void SSBotsPlugin::OnVSPListening(IServerPluginCallbacks *iface) { vsp_callbacks = iface; }

void SSBotsPlugin::ResetBotState(int i)
{
	m_bIsOurBot[i]           = false;
	m_iDeadTicks[i]          = 0;
	m_iSeekingPickupEnt[i]   = 0;
	for (int k = 0; k < MAX_PICKUP_IGNORE; k++) {
		m_iPickupIgnoreEnt[i][k]    = 0;
		m_flPickupIgnoreUntil[i][k] = 0.0f;
	}
	m_flSeekStartTime[i]     = 0.0f;
	m_vSeekingPickupPos[i].Init();
	m_iFollowingWaypoint[i]  = -1;
	m_iCurrentTarget[i]      = 0;
	m_iTargetAcquiredTick[i] = 0;
	m_flAimErrorPitch[i]     = 0.0f;
	m_flAimErrorYaw[i]       = 0.0f;
	m_vLastPos[i].Init();
	m_iStuckCheckTickBase[i] = 0;
	m_iStuckFailCount[i]     = 0;
	m_iStuckRecoveryTicks[i] = 0;
	m_iStuckStrafeDir[i]     = 1;
	m_vLastStuckPos[i].Init();
	m_iJumpTick[i]           = kNeverSeen;
	m_iRouteJumpTick[i]      = kNeverSeen;
	m_iFlyTo[i]              = -1;
	m_iFlyUntil[i]           = 0;
	m_bRouteJump[i]          = false;
	m_iLastStuckTick[i]      = kNeverSeen;
	m_bStuckBackoff[i]       = false;
	m_flStuckAwayYaw[i]      = 0.0f;
	m_flLastDistToTarget[i]  = -1.0f;
	m_flLastForwardmove[i]   = 0.0f;
	m_flLastSidemove[i]      = 0.0f;
	m_iTrailIdx[i]           = 0;
	m_iTrailCount[i]         = 0;
	m_iRepathTick[i]         = 0;
	m_flSkillAim[i]          = 1.0f;
	m_flSkillReact[i]        = 1.0f;
	m_flSkillSpeed[i]        = 1.0f;
	m_iRouteSeed[i]          = 0;
	m_iStrafeDir[i]          = 1;
	m_iStrafeFlipTick[i]     = 0;
	m_iWanderWp[i]           = -1;
	m_iWanderUntilTick[i]    = 0;
	m_bDetonating[i]         = false;
	m_iLastHealth[i]         = 100;
	m_iLastClip[i]           = -1;
	m_iLastClipWeapon[i]     = 0;
	m_iVantageWp[i]          = -1;
	m_iVantageUntil[i]       = 0;
	m_iPackWaitStart[i]      = 0;
	m_iAmbushWp[i]           = -1;
	m_iAmbushUntil[i]        = 0;
	m_iAmbushCooldown[i]     = 0;
	m_iAmbushLookAway[i]     = 0;
	m_iPincerWp[i]           = -1;
	m_iPincerUntil[i]        = 0;
	m_iPincerCooldown[i]     = 0;
	m_bPincerReady[i]        = false;
	m_iPincerGo[i]           = 0;
	m_bSeekTopup[i]          = false;
	m_bProgressIntent[i]     = false;
	m_flMoveDirX[i]          = 0.0f;
	m_flMoveDirY[i]          = 0.0f;
	m_iMoveDirTick[i]        = kNeverSeen;
	m_bPathGoalValid[i]      = false;
	m_vPushBotLastPos[i].Init();
	m_iPushBotStuckTicks[i]  = 0;
	// Slot i is a new player: nobody has seen it, and it has seen nobody.
	for (int j = 0; j < MAX_SS_PLAYERS; j++) {
		m_iLastSeenTick[i][j] = kNeverSeen;
		m_iLastSeenTick[j][i] = kNeverSeen;
	}
}

void SSBotsPlugin::Hook_SetCommandClient(int index)
{
	g_iCommandClient     = index + 1; // engine passes a 0-based slot, -1 = server
	g_iCommandClientTick = gpGlobals ? gpGlobals->tickcount : -1;
	RETURN_META(MRES_IGNORED);
}

void SSBotsPlugin::Hook_ServerActivate(edict_t *pEdictList, int edictCount, int clientMax)
{
	for (int i = 0; i < MAX_SS_PLAYERS; i++)
		ResetBotState(i);
	m_flQuotaNextCheck = 0.0f;
	DiscoverOffsets();
	// Per-server settings for this plugin's cvars (cfg/ss_bots_mm.cfg, optional).
	engine->ServerCommand("exec ss_bots_mm.cfg\n");
}

bool SSBotsPlugin::Hook_LevelInit(const char *pMapName, char const *pMapEntities,
	char const *pOldLevel, char const *pLandmarkName, bool loadGame, bool background)
{
	META_LOG(g_PLAPI, "[ss_bots] level init: %s", pMapName ? pMapName : "?");
	if (pMapName && *pMapName) {
		strncpy(m_szLoadedMap, pMapName, sizeof(m_szLoadedMap) - 1);
		m_szLoadedMap[sizeof(m_szLoadedMap) - 1] = '\0';
		m_bAutoGenDone = Waypoints_LoadForMap(pMapName); // existing file wins over autogen
	}
	RETURN_META_VALUE(MRES_IGNORED, true);
}

void SSBotsPlugin::Hook_LevelShutdown(void)
{
	TelClose();          // next map gets its own log file
	m_bTelFull = false;
	for (int i = 0; i < MAX_SS_PLAYERS; i++)
		ResetBotState(i);
}

void SSBotsPlugin::Hook_ClientDisconnect(edict_t *pEntity)
{
	int idx = IndexOfEdict(pEntity);
	if (idx >= 0 && idx < MAX_SS_PLAYERS)
		ResetBotState(idx);
}

//======================================================================
// Utility
//======================================================================

bool SSBotsPlugin::IsValidClient(int client)
{
	if (client < 1 || client >= MAX_SS_PLAYERS) return false;
	edict_t *e = PEntityOfEntIndex(client);
	if (!e || e->IsFree()) return false;
	return true;
}

int SSBotsPlugin::AutoBalanceTeam()
{
	int n_sui = 0, n_sur = 0;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi) continue;
		int t = pi->GetTeamIndex();
		if (t == TEAM_SUICIDERS) n_sui++;
		else if (t == TEAM_SURVIVORS) n_sur++;
	}
	if (n_sui < n_sur) return TEAM_SUICIDERS;
	if (n_sur < n_sui) return TEAM_SURVIVORS;
	return TEAM_SUICIDERS;
}

int SSBotsPlugin::FindNearestEnemy(int client, int enemyTeam, float &outDist)
{
	edict_t *me = PEntityOfEntIndex(client);
	if (!me || me->IsFree()) { outDist = 0.0f; return 0; }
	IPlayerInfo *myPI = playerinfomanager->GetPlayerInfo(me);
	if (!myPI || PlayerDead(myPI)) { outDist = 0.0f; return 0; }
	Vector myPos = myPI->GetAbsOrigin();

	int best = 0;
	float bestDist2 = 1.0e18f;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (i == client) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi)) continue;
		if (pi->GetTeamIndex() != enemyTeam) continue;

		Vector p = pi->GetAbsOrigin();
		float dx = p.x - myPos.x, dy = p.y - myPos.y, dz = p.z - myPos.z;
		float d2 = dx*dx + dy*dy + dz*dz;
		if (d2 < bestDist2) { bestDist2 = d2; best = i; }
	}
	outDist = (best != 0) ? sqrtf(bestDist2) : 0.0f;
	return best;
}

//======================================================================
// SendProp offset discovery
//======================================================================

int SSBotsPlugin::FindSendPropOffset(SendTable *pTable, const char *propName, int baseOffset)
{
	if (!pTable) return INVALID_OFFSET;
	int num = pTable->GetNumProps();
	for (int i = 0; i < num; i++) {
		SendProp *pProp = pTable->GetProp(i);
		if (!pProp) continue;
		const char *pn = pProp->GetName();
		if (pn && !strcmp(pn, propName))
			return baseOffset + pProp->GetOffset();
		SendTable *child = pProp->GetDataTable();
		if (child) {
			int r = FindSendPropOffset(child, propName, baseOffset + pProp->GetOffset());
			if (r != INVALID_OFFSET) return r;
		}
	}
	return INVALID_OFFSET;
}

int SSBotsPlugin::FindSendPropForClass(const char *className, const char *propName)
{
	for (ServerClass *sc = server->GetAllServerClasses(); sc != NULL; sc = sc->m_pNext) {
		if (!sc->GetName()) continue;
		if (strcmp(sc->GetName(), className) != 0) continue;
		return FindSendPropOffset(sc->m_pTable, propName);
	}
	return INVALID_OFFSET;
}

void SSBotsPlugin::DiscoverOffsets()
{
	// m_iAmmo is typically on CBasePlayer. Try a few class names.
	m_iAmmoArrayOffset = FindSendPropForClass("CHL2MP_Player", "m_iAmmo");
	if (m_iAmmoArrayOffset == INVALID_OFFSET)
		m_iAmmoArrayOffset = FindSendPropForClass("CBasePlayer", "m_iAmmo");

	// m_hActiveWeapon on CBaseCombatCharacter / CBasePlayer.
	m_iActiveWeaponOffset = FindSendPropForClass("CHL2MP_Player", "m_hActiveWeapon");
	if (m_iActiveWeaponOffset == INVALID_OFFSET)
		m_iActiveWeaponOffset = FindSendPropForClass("CBasePlayer", "m_hActiveWeapon");

	// m_iClip1 on the active weapon's class. HL2 weapons inherit from
	// CBaseCombatWeapon. We cannot know the exact weapon class name, so
	// walk all classes looking for one that has m_iClip1.
	m_iClip1Offset = INVALID_OFFSET;
	for (ServerClass *sc = server->GetAllServerClasses(); sc != NULL; sc = sc->m_pNext) {
		int off = FindSendPropOffset(sc->m_pTable, "m_iClip1");
		if (off != INVALID_OFFSET) { m_iClip1Offset = off; break; }
	}
	m_iEffectsOffset = INVALID_OFFSET; // DT_BaseEntity: same offset on every entity
	for (ServerClass *sc = server->GetAllServerClasses(); sc != NULL; sc = sc->m_pNext) {
		int off = FindSendPropOffset(sc->m_pTable, "m_fEffects");
		if (off != INVALID_OFFSET) { m_iEffectsOffset = off; break; }
	}
	m_iPrimaryAmmoTypeOffset = INVALID_OFFSET;
	for (ServerClass *sc = server->GetAllServerClasses(); sc != NULL; sc = sc->m_pNext) {
		int off = FindSendPropOffset(sc->m_pTable, "m_iPrimaryAmmoType");
		if (off != INVALID_OFFSET) { m_iPrimaryAmmoTypeOffset = off; break; }
	}

	META_LOG(g_PLAPI, "[ss_bots] offsets: m_iAmmo=%d m_hActiveWeapon=%d m_iClip1=%d",
		m_iAmmoArrayOffset, m_iActiveWeaponOffset, m_iClip1Offset);

	// Player velocity (SENDINFO_VECTORELEM2 stores offsets as negatives via
	// -(int)offsetof — we take abs() for the real byte offset).
	int vx = FindSendPropForClass("CHL2MP_Player", "m_vecVelocity[0]");
	if (vx == INVALID_OFFSET) vx = FindSendPropForClass("CBasePlayer", "m_vecVelocity[0]");
	int vy = FindSendPropForClass("CHL2MP_Player", "m_vecVelocity[1]");
	if (vy == INVALID_OFFSET) vy = FindSendPropForClass("CBasePlayer", "m_vecVelocity[1]");
	int vz = FindSendPropForClass("CHL2MP_Player", "m_vecVelocity[2]");
	if (vz == INVALID_OFFSET) vz = FindSendPropForClass("CBasePlayer", "m_vecVelocity[2]");
	m_iVelXOffset = (vx != INVALID_OFFSET) ? (vx < 0 ? -vx : vx) : INVALID_OFFSET;
	m_iVelYOffset = (vy != INVALID_OFFSET) ? (vy < 0 ? -vy : vy) : INVALID_OFFSET;
	m_iVelZOffset = (vz != INVALID_OFFSET) ? (vz < 0 ? -vz : vz) : INVALID_OFFSET;

	int ms = FindSendPropForClass("CHL2MP_Player", "m_flMaxspeed");
	if (ms == INVALID_OFFSET) ms = FindSendPropForClass("CBasePlayer", "m_flMaxspeed");
	m_iMaxspeedOffset = ms;

	META_LOG(g_PLAPI, "[ss_bots] offsets: vel=(%d,%d,%d) maxspeed=%d",
		m_iVelXOffset, m_iVelYOffset, m_iVelZOffset, m_iMaxspeedOffset);
}

//======================================================================
// Entity iteration / queries
//======================================================================

// Iterate all edicts, find the nearest entity whose classname STARTS with
// `prefix`. Returns entindex or 0.
// Small per-bot list of pickups to skip for a while (several items can sit
// on one spot; remembering just one makes the bot ping-pong between them).
bool SSBotsPlugin::IsPickupIgnored(int client, int ent)
{
	float now = gpGlobals->realtime;
	for (int k = 0; k < MAX_PICKUP_IGNORE; k++)
		if (m_iPickupIgnoreEnt[client][k] == ent && now < m_flPickupIgnoreUntil[client][k]) return true;
	return false;
}

void SSBotsPlugin::IgnorePickup(int client, int ent, float seconds)
{
	int slot = 0; // reuse an expired slot, else overwrite the one expiring first
	for (int k = 1; k < MAX_PICKUP_IGNORE; k++)
		if (m_flPickupIgnoreUntil[client][k] < m_flPickupIgnoreUntil[client][slot]) slot = k;
	m_iPickupIgnoreEnt[client][slot]    = ent;
	m_flPickupIgnoreUntil[client][slot] = gpGlobals->realtime + seconds;
}

// Picked-up HL2 items stay as invisible entities (EF_NODRAW) until they respawn.
bool SSBotsPlugin::IsEntityHidden(edict_t *e)
{
	if (m_iEffectsOffset == INVALID_OFFSET || !e->GetUnknown()) return false;
	CBaseEntity *base = e->GetUnknown()->GetBaseEntity();
	if (!base) return false;
	const int EF_NODRAW = 0x020;
	return (*(int *)((char *)base + m_iEffectsOffset) & EF_NODRAW) != 0;
}

int SSBotsPlugin::FindNearestEntityByClassnamePrefix(const char *prefix,
	const Vector &pos, float maxDist, Vector &outPos, int ignoreFor)
{
	int best = 0;
	float bestDist2 = (maxDist > 0.0f) ? (maxDist * maxDist) : 1.0e18f;
	size_t prefixLen = strlen(prefix);

	int maxEnts = gpGlobals ? gpGlobals->maxEntities : MAX_EDICTS;
	for (int i = 0; i < maxEnts; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		const char *cls = e->GetClassName();
		if (!cls || strncmp(cls, prefix, prefixLen) != 0) continue;
		if (IsEntityHidden(e) || (ignoreFor > 0 && IsPickupIgnored(ignoreFor, i))) continue;
		if (ignoreFor > 0) { // another bot already heads there: leave it to them
			bool claimed = false;
			for (int c = 1; c < MAX_SS_PLAYERS && !claimed; c++)
				claimed = c != ignoreFor && m_iSeekingPickupEnt[c] == i;
			if (claimed) continue;
		}

		IServerEntity *se = e->GetIServerEntity();
		if (!se) continue;
		ICollideable *coll = e->GetCollideable();
		if (!coll) continue;
		Vector p = coll->GetCollisionOrigin();

		float dx = p.x - pos.x, dy = p.y - pos.y, dz = p.z - pos.z;
		float d2 = dx*dx + dy*dy + dz*dz;
		if (d2 < bestDist2) { bestDist2 = d2; best = i; outPos = p; }
	}
	return best;
}

// Traces from shooter eyes toward target eyes. Filter skips the shooter's
// own collision. If the trace reaches ~100% (no wall hit before target),
// LOS is clear. The target itself will cause an early stop (fraction slightly
// less than 1) but that still counts as LOS — check with a generous cutoff.
bool SSBotsPlugin::HasLineOfSight(int clientFrom, int clientTo)
{
	if (!enginetrace) return true; // fail open if trace iface missing

	edict_t *efrom = PEntityOfEntIndex(clientFrom);
	edict_t *eto   = PEntityOfEntIndex(clientTo);
	if (!efrom || !eto || efrom->IsFree() || eto->IsFree()) return false;

	IPlayerInfo *pifrom = playerinfomanager->GetPlayerInfo(efrom);
	IPlayerInfo *pito   = playerinfomanager->GetPlayerInfo(eto);
	if (!pifrom || !pito) return false;

	Vector vFrom = pifrom->GetAbsOrigin(); vFrom.z += 64.0f; // eye height
	Vector vTo   = pito->GetAbsOrigin();   vTo.z   += 48.0f; // upper body

	Ray_t ray;
	ray.Init(vFrom, vTo);

	CBotLOSFilter filter(efrom->GetIServerEntity(), eto->GetIServerEntity());
	trace_t tr;
	enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);

	// Both players are filtered out. A clear ray between them means nothing
	// else was hit -> LOS is clear. If the ray was stopped early by world or
	// a prop, something's in the way.
	return tr.fraction >= 0.99f;
}

// Bolts the bot has: reserve of the active weapon's ammo type + loaded clip.
// 999 when offsets are unknown, so the bot never goes ammo-seeking blindly.
int SSBotsPlugin::GetBotBoltCount(int client)
{
	if (m_iAmmoArrayOffset == INVALID_OFFSET) return 999;
	edict_t *e = PEntityOfEntIndex(client);
	if (!e || e->IsFree()) return 999;
	CBaseEntity *ent = e->GetUnknown() ? e->GetUnknown()->GetBaseEntity() : NULL;
	if (!ent) return 999;

	CBaseEntity *wep = NULL;
	if (m_iActiveWeaponOffset != INVALID_OFFSET) {
		// m_hActiveWeapon is a CHandle<> — 4 bytes, low 11 bits entindex.
		unsigned int handle = *(unsigned int *)((char *)ent + m_iActiveWeaponOffset);
		int weaponIdx = (int)(handle & ((1 << 11) - 1));
		edict_t *we = (weaponIdx > 0 && weaponIdx < MAX_EDICTS) ? PEntityOfEntIndex(weaponIdx) : NULL;
		if (we && !we->IsFree() && we->GetUnknown())
			wep = we->GetUnknown()->GetBaseEntity();
	}

	// m_iAmmo is int[MAX_AMMO_TYPES] in CBasePlayer; sanity caps avoid summing garbage.
	int total = 0;
	int *ammo = (int *)((char *)ent + m_iAmmoArrayOffset);
	int ammoType = (wep && m_iPrimaryAmmoTypeOffset != INVALID_OFFSET)
		? *(int *)((char *)wep + m_iPrimaryAmmoTypeOffset) : -1;
	if (ammoType >= 0 && ammoType < 32) {
		if (ammo[ammoType] > 0 && ammo[ammoType] < 1000) total += ammo[ammoType];
	} else {
		// Type unknown: sum every slot (exact while the crossbow is the only weapon).
		for (int i = 0; i < 32; i++)
			if (ammo[i] > 0 && ammo[i] < 1000) total += ammo[i];
	}

	if (wep && m_iClip1Offset != INVALID_OFFSET) {
		int clip = *(int *)((char *)wep + m_iClip1Offset);
		if (clip >= 0 && clip < 1000) total += clip;
	}
	return total;
}

//======================================================================
// Bot management
//======================================================================

void SSBotsPlugin::AddBot(int team)
{
	if (team != TEAM_SUICIDERS && team != TEAM_SURVIVORS)
		team = AutoBalanceTeam();

	m_iBotSerial++;
	char name[32];
	const char *prefix =
		(team == TEAM_SUICIDERS) ? "Shrub" :
		(team == TEAM_SURVIVORS) ? "Gnome" : "SSBot";
	MM_Format(name, sizeof(name), "%s_%02d", prefix, m_iBotSerial);

	edict_t *bot = engine->CreateFakeClient(name);
	if (!bot) {
		META_LOG(g_PLAPI, "[ss_bots] CreateFakeClient failed (server full?)");
		return;
	}

	int idx = IndexOfEdict(bot);
	if (idx <= 0 || idx >= MAX_SS_PLAYERS) {
		META_LOG(g_PLAPI, "[ss_bots] bot edict index out of range (%d)", idx);
		return;
	}
	ResetBotState(idx);
	m_bIsOurBot[idx] = true;
	float v = ss_bot_skill_variance.GetFloat();
	m_flSkillAim[idx]   = 1.0f + v * RandSigned();
	m_flSkillReact[idx] = 1.0f + v * RandSigned();
	m_flSkillSpeed[idx] = 1.0f + 0.25f * v * RandSigned();
	m_iRouteSeed[idx]   = rand();

	char cmd[64];
	MM_Format(cmd, sizeof(cmd), "jointeam %d", team);
	helpers->ClientCommand(bot, cmd);
	helpers->ClientCommand(bot, "spawn");

	META_LOG(g_PLAPI, "[ss_bots] added bot %s (idx=%d, team=%d)", name, idx, team);
}

int SSBotsPlugin::KickAllBots()
{
	int n = 0;
	for (int i = 1; i < MAX_SS_PLAYERS; i++) {
		if (!m_bIsOurBot[i]) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) { m_bIsOurBot[i] = false; continue; }

		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		int userID = pi ? pi->GetUserID() : 0;
		if (userID <= 0) {
			// Fallback: kick by name.
			const char *name = pi ? pi->GetName() : NULL;
			if (name && *name) {
				char kick[128];
				MM_Format(kick, sizeof(kick), "kick \"%s\" ss_bot_removed\n", name);
				engine->ServerCommand(kick);
				n++;
			}
			continue;
		}
		char kick[64];
		MM_Format(kick, sizeof(kick), "kickid %d ss_bot_removed\n", userID);
		engine->ServerCommand(kick);
		n++;
		// NOTE: do NOT clear m_bIsOurBot here — Hook_ClientDisconnect will do
		// that when the kick actually processes. If we cleared now, the
		// frame-loop AI would stop driving the bot before it actually
		// disconnects, and the bot would freeze in place for a frame or two.
	}
	// Flush queued ServerCommand buffer.
	engine->ServerExecute();
	return n;
}

void SSBotsPlugin::ListBots()
{
	Msg("[SS Bots] AI=%s  waypoints=%d  map=%s\n",
		m_bAIEnabled ? "ON" : "OFF",
		m_iWaypointCount, m_szLoadedMap);
	int n = 0;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi) continue;

		const char *name = pi->GetName() ? pi->GetName() : "?";
		int team = pi->GetTeamIndex();
		bool dead = PlayerDead(pi);
		IBotController *ctrl = botmanager->GetBotController(e);
		int bolts = -1;
		if (m_bIsOurBot[i] && team == TEAM_SURVIVORS)
			bolts = GetBotBoltCount(i);

		Msg("  [%d] %s bot=%d team=%d dead=%d ctrl=%s bolts=%d seek_ent=%d wp=%d\n",
			i, name, m_bIsOurBot[i] ? 1 : 0, team, dead ? 1 : 0,
			ctrl ? "yes" : "no", bolts,
			m_iSeekingPickupEnt[i], m_iFollowingWaypoint[i]);
		n++;
	}
	Msg("[SS Bots] %d client(s) listed.\n", n);
}

//======================================================================
// AI: each frame
//======================================================================

void SSBotsPlugin::Hook_GameFrame(bool simulating)
{
	if (!botmanager || !playerinfomanager) return;

	// An empty dedicated server doesn't simulate, so these run first and on
	// wall-clock time: otherwise quota and inbox could never add the first bot.
	float now = gpGlobals->realtime;
	if (now >= m_flQuotaNextCheck) {
		CheckQuota(); // runs even when AI is off (we still auto-add dummy bots)
		float sec = ss_bot_quota_check_seconds.GetFloat();
		m_flQuotaNextCheck = now + (sec < 0.5f ? 0.5f : sec);
	}
	if (now >= m_flInboxNextTime) {
		PollInbox();
		m_flInboxNextTime = now + 1.0f;
	}

	if (!simulating) return;

	// Waypoint tracing / visualization — run independently of AI.
	UpdateWaypointTrace();

	if (!m_bAutoGenDone && m_iWaypointCount == 0
		&& ss_bot_waypoints_enabled.GetInt() && ss_bot_waypoint_autogen.GetInt()) {
		m_bAutoGenDone = true;
		if (Waypoints_Generate(ss_bot_waypoint_gen_spacing.GetFloat()) > 0)
			Waypoints_SaveForMap();
	}
	SampleBotTrails();

	// Shared throttled redraw for waypoints + bot trails.
	if (gpGlobals->tickcount >= m_iDebugDrawNextTick) {
		DebugDrawWaypoints();
		DebugDrawBotTrails();
		DebugDrawBotPaths();
		m_iDebugDrawNextTick = gpGlobals->tickcount + 13; // ~0.2s
	}

	PushTick();
	if (ss_bot_perception.GetInt()) HearGunfire();
	if (ss_bot_survivor_vantage.GetInt() && ss_bot_waypoints_enabled.GetInt()) Waypoints_UpdateVantage(2);
	TelFrame();

	if (!m_bAIEnabled) return;

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (!m_bIsOurBot[i]) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi) continue;
		if (PlayerDead(pi)) {
			NudgeRespawn(i);
			continue;
		}
		m_iDeadTicks[i] = 0;
		DriveBot(i);
	}
}

void SSBotsPlugin::NudgeRespawn(int client)
{
	m_iDeadTicks[client]++;
	m_bDetonating[client] = false;

	edict_t *e = PEntityOfEntIndex(client);
	if (!e || e->IsFree()) return;
	IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
	if (!pi) return;
	IBotController *ctrl = botmanager ? botmanager->GetBotController(e) : NULL;

	int team = pi->GetTeamIndex();
	if (team != TEAM_SUICIDERS && team != TEAM_SURVIVORS) {
		team = AutoBalanceTeam();
	}

	int jointeamCadence = ss_bot_respawn_ticks.GetInt();
	if (jointeamCadence < 22) jointeamCadence = 22;
	if ((m_iDeadTicks[client] % jointeamCadence) == 0) {
		char cmd[64];
		MM_Format(cmd, sizeof(cmd), "jointeam %d", team);
		helpers->ClientCommand(e, cmd);
	}

	if (ctrl) {
		int phase = m_iDeadTicks[client] % 20;
		CBotCmd ucmd;
		ucmd.Reset();
		if (phase >= 15)
			ucmd.buttons = IN_ATTACK | IN_JUMP;
		m_Dbg[client].buttons = ucmd.buttons;
		ctrl->RunPlayerMove(&ucmd);
	}
}

// Maintain total-player quota by adding / kicking bots as needed.
void SSBotsPlugin::CheckQuota()
{
	int quota = ss_bot_quota.GetInt();
	if (quota <= 0) return;

	int humans = 0, bots = 0;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi) continue;
		if (pi->IsFakeClient()) bots++;
		else humans++;
	}

	int want = quota - humans;
	if (want < 0) want = 0;

	if (want > bots) {
		int need = want - bots;
		const char *team = ss_bot_quota_team.GetString();
		int teamNum = 0;
		if (team && (!stricmp(team, "survivor") || !stricmp(team, "survivors")))
			teamNum = TEAM_SURVIVORS;
		else if (team && (!stricmp(team, "suicider") || !stricmp(team, "suiciders")))
			teamNum = TEAM_SUICIDERS;
		for (int i = 0; i < need; i++) AddBot(teamNum);
	} else if (want < bots) {
		// Kick excess bots. Prefer ones we added (m_bIsOurBot = true).
		int excess = bots - want;
		for (int i = 1; i < MAX_SS_PLAYERS && excess > 0; i++) {
			if (!m_bIsOurBot[i]) continue;
			edict_t *e = PEntityOfEntIndex(i);
			if (!e || e->IsFree()) continue;
			IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
			if (!pi) continue;
			int userID = pi->GetUserID();
			if (userID > 0) {
				char kick[64];
				MM_Format(kick, sizeof(kick), "kickid %d ss_bot_quota\n", userID);
				engine->ServerCommand(kick);
				excess--;
			}
		}
		engine->ServerExecute();
	}
}

void SSBotsPlugin::ApplyDifficultyPreset(const char *level)
{
	if (!level || !*level) return;
	int col = !stricmp(level, "easy") ? 0 : !stricmp(level, "medium") ? 1 : !stricmp(level, "hard") ? 2 : -1;
	if (col < 0) {
		Msg("[SS Bots] Unknown difficulty '%s'. Use easy|medium|hard.\n", level);
		return;
	}
	// Detonation ranges from telemetry runs: ~220u sits at the edge of the
	// blast and rarely kills; ~150u gave the best Suicider kill/death ratio.
	struct Row { ConVar *cv; float v[3]; };
	const Row rows[] = {
		{ &ss_bot_aim_error_deg,           { 4.0f,   2.0f,   0.5f  } },
		{ &ss_bot_aim_converge_ticks,      { 45,     30,     15    } },
		{ &ss_bot_reaction_ticks,          { 30,     15,     5     } },
		{ &ss_bot_survivor_fire_range,     { 1200,   2000,   2500  } },
		{ &ss_bot_suicider_detonate_range, { 130,    150,    160   } },
		{ &ss_bot_suicider_speed,          { 260,    320,    340   } },
		{ &ss_bot_suicider_sprint_range,   { 500,    900,    1400  } },
		{ &ss_bot_fov_deg,                 { 90,     120,    150   } },
		{ &ss_bot_memory_seconds,          { 3,      6,      10    } },
		{ &ss_bot_hearing_range,           { 250,    400,    600   } },
		{ &ss_bot_skill_variance,          { 0.4f,   0.3f,   0.15f } },
		{ &ss_bot_survivor_strafe_speed,   { 0,      160,    200   } },
		{ &ss_bot_suicider_zigzag,         { 0,      180,    220   } },
	};
	for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
		rows[i].cv->SetValue(rows[i].v[col]);
	static const char *names[] = { "EASY", "MEDIUM", "HARD" };
	Msg("[SS Bots] difficulty = %s (skill variance applies to bots added from now on)\n", names[col]);
}

//======================================================================
// Plugin info strings
//======================================================================

const char *SSBotsPlugin::GetAuthor()      { return "ss_bots"; }
const char *SSBotsPlugin::GetName()        { return "Suicide Survival Bots (MM)"; }
const char *SSBotsPlugin::GetDescription() { return "Autonomous bots for Suicide Survival"; }
const char *SSBotsPlugin::GetURL()         { return ""; }
const char *SSBotsPlugin::GetLicense()     { return "Public Domain"; }
const char *SSBotsPlugin::GetVersion()     { return "2.8.0"; }
const char *SSBotsPlugin::GetDate()        { return __DATE__; }
const char *SSBotsPlugin::GetLogTag()      { return "SSBOTS"; }
