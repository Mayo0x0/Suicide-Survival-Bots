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

#include "ss_bots_mm.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <stdarg.h>
#include <server_class.h>
#include <dt_send.h>
#include <engine/IEngineTrace.h>
#include <engine/IVDebugOverlay.h>
#include <bspflags.h>
// SS's vphysics.dll uses the V32 IPhysicsObject layout (verified by reading
// Mass back through the V30 and V32 vtables).
#include <vphysics_interface.h>

#if defined(_WIN32) || defined(WIN32)
#include <direct.h>  // _mkdir
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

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
static int g_iCommandClient     = 0;
static int g_iCommandClientTick = -1;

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

// Trace filter that skips two entities (shooter and target). This way a
// successfully completed ray (fraction ~= 1.0) means nothing is blocking
// the line between shooter and target.
class CBotLOSFilter : public CTraceFilter
{
public:
	IHandleEntity *m_pSkip1;
	IHandleEntity *m_pSkip2;
	CBotLOSFilter(IHandleEntity *s1, IHandleEntity *s2)
		: m_pSkip1(s1), m_pSkip2(s2) {}
	virtual bool ShouldHitEntity(IHandleEntity *pEntity, int /*mask*/)
	{
		return pEntity != m_pSkip1 && pEntity != m_pSkip2;
	}
};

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
ConVar ss_bot_ammo_search_radius("ss_bot_ammo_search_radius", "5000", 0,
	"Search radius for nearest item_ammo_* pickup (u).");
ConVar ss_bot_ammo_pickup_range("ss_bot_ammo_pickup_range", "30", 0,
	"Distance within which we consider a pickup 'reached' / touched.");
ConVar ss_bot_ammo_move_speed("ss_bot_ammo_move_speed", "320", 0,
	"Movement speed toward an ammo pickup (u/s).");

// ConVars: waypoint system
ConVar ss_bot_waypoints_enabled("ss_bot_waypoints_enabled", "0", 0,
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

// Returns a float in [-1, 1].
static inline float RandSigned() {
	return (rand() / (float)RAND_MAX) * 2.0f - 1.0f;
}

static inline float TickInterval() {
	return (gpGlobals && gpGlobals->interval_per_tick > 0.0f) ? gpGlobals->interval_per_tick : 1.0f / 66.0f;
}

static const int kNeverSeen = -1000000;

// SS keeps a killed player "alive" (IsDead() false) at 0 health for ~5s until
// it respawns, so health counts too: otherwise bots steer corpses and target them.
static inline bool PlayerDead(IPlayerInfo *pi)
{
	return pi->IsDead() || pi->GetHealth() <= 0;
}

// JSON string literal (with quotes) for arbitrary text: escapes quotes,
// backslashes and control characters.
static const char *JsonStr(const char *s, char *buf, size_t n)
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
// Waypoint system
//======================================================================

void SSBotsPlugin::Waypoints_Clear()
{
	m_iWaypointCount = 0;
	m_bWpGraphDirty  = true;
	for (int i = 0; i < MAX_SS_PLAYERS; i++)
		m_iFollowingWaypoint[i] = -1;
}

static void MakeWaypointPath(char *out, size_t outlen, const char *mapName)
{
	// Store at <mod>/addons/ss_bots_mm/waypoints/<map>.txt
	char gameDir[256] = "";
	engine->GetGameDir(gameDir, sizeof(gameDir));
	if (gameDir[0]) {
		snprintf(out, outlen, "%s/addons/ss_bots_mm/waypoints/%s.txt",
			gameDir, mapName);
	} else {
		snprintf(out, outlen, "addons/ss_bots_mm/waypoints/%s.txt", mapName);
	}
}

bool SSBotsPlugin::Waypoints_LoadForMap(const char *mapName)
{
	Waypoints_Clear();
	if (!mapName || !*mapName) return false;

	char path[512];
	MakeWaypointPath(path, sizeof(path), mapName);

	FILE *fp = fopen(path, "r");
	if (!fp) {
		META_LOG(g_PLAPI, "[ss_bots] no waypoints for %s (%s)", mapName, path);
		return false;
	}
	char line[256];
	while (fgets(line, sizeof(line), fp)) {
		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
		float x, y, z;
		if (sscanf(line, "wp %f %f %f", &x, &y, &z) == 3) {
			if (m_iWaypointCount < MAX_WAYPOINTS) {
				m_Waypoints[m_iWaypointCount].Init(x, y, z);
				m_iWaypointCount++;
			}
		}
	}
	fclose(fp);
	META_LOG(g_PLAPI, "[ss_bots] loaded %d waypoints for %s", m_iWaypointCount, mapName);
	return true;
}

bool SSBotsPlugin::Waypoints_SaveForMap()
{
	if (!m_szLoadedMap[0]) return false;
	char path[512];
	MakeWaypointPath(path, sizeof(path), m_szLoadedMap);

	// Make sure directory exists.
	char gameDir[256] = "";
	engine->GetGameDir(gameDir, sizeof(gameDir));
	if (gameDir[0]) {
		char dir[512];
		snprintf(dir, sizeof(dir), "%s/addons", gameDir);            MKDIR(dir);
		snprintf(dir, sizeof(dir), "%s/addons/ss_bots_mm", gameDir); MKDIR(dir);
		snprintf(dir, sizeof(dir), "%s/addons/ss_bots_mm/waypoints", gameDir); MKDIR(dir);
	}

	FILE *fp = fopen(path, "w");
	if (!fp) {
		Msg("[ss_bots] Waypoints_SaveForMap: cannot open %s\n", path);
		return false;
	}
	fprintf(fp, "# Waypoints for %s (auto-generated)\n", m_szLoadedMap);
	fprintf(fp, "# Format: wp <x> <y> <z>\n");
	for (int i = 0; i < m_iWaypointCount; i++) {
		fprintf(fp, "wp %.1f %.1f %.1f\n",
			m_Waypoints[i].x, m_Waypoints[i].y, m_Waypoints[i].z);
	}
	fclose(fp);
	Msg("[ss_bots] Saved %d waypoints to %s\n", m_iWaypointCount, path);
	return true;
}

int SSBotsPlugin::Waypoints_AddAtPos(const Vector &pos)
{
	if (m_iWaypointCount >= MAX_WAYPOINTS) return -1;
	m_Waypoints[m_iWaypointCount] = pos;
	int idx = m_iWaypointCount;
	m_iWaypointCount++;
	m_bWpGraphDirty = true;
	return idx;
}

// Swap-remove: order in the file carries no meaning, so the last waypoint
// takes the freed slot. Indices shift, hence bots drop their current node.
bool SSBotsPlugin::Waypoints_Delete(int idx)
{
	if (idx < 0 || idx >= m_iWaypointCount) return false;
	m_Waypoints[idx] = m_Waypoints[--m_iWaypointCount];
	m_bWpGraphDirty = true;
	for (int i = 0; i < MAX_SS_PLAYERS; i++) m_iFollowingWaypoint[i] = -1;
	return true;
}

int SSBotsPlugin::Waypoints_FindNearest(const Vector &pos, float maxDist)
{
	int best = -1;
	float bestDist2 = (maxDist > 0.0f) ? (maxDist * maxDist) : 1.0e18f;
	for (int i = 0; i < m_iWaypointCount; i++) {
		float dx = m_Waypoints[i].x - pos.x;
		float dy = m_Waypoints[i].y - pos.y;
		float dz = m_Waypoints[i].z - pos.z;
		float d2 = dx*dx + dy*dy + dz*dz;
		if (d2 < bestDist2) { bestDist2 = d2; best = i; }
	}
	return best;
}

// Heuristic: pick the waypoint that minimizes (dist_from_me + bias * dist_from_target).
// Favors waypoints between me and the target.
int SSBotsPlugin::Waypoints_FindBestTowardTarget(const Vector &myPos, const Vector &targetPos)
{
	int best = -1;
	float bestScore = 1.0e18f;
	float bias = ss_bot_waypoint_bias.GetFloat();
	for (int i = 0; i < m_iWaypointCount; i++) {
		const Vector &w = m_Waypoints[i];
		float dxm = w.x - myPos.x, dym = w.y - myPos.y, dzm = w.z - myPos.z;
		float dxt = w.x - targetPos.x, dyt = w.y - targetPos.y, dzt = w.z - targetPos.z;
		float dm = sqrtf(dxm*dxm + dym*dym + dzm*dzm);
		float dt = sqrtf(dxt*dxt + dyt*dyt + dzt*dzt);
		float score = dm + bias * dt;
		if (score < bestScore) { bestScore = score; best = i; }
	}
	return best;
}

Vector SSBotsPlugin::Waypoints_Get(int idx)
{
	if (idx >= 0 && idx < m_iWaypointCount) return m_Waypoints[idx];
	Vector v; v.Init(); return v;
}

// Vector::Length() needs mathlib (not linked), so distances are computed by hand.
static inline float WpDist(const Vector &a, const Vector &b)
{
	float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
	return sqrtf(dx*dx + dy*dy + dz*dz);
}

// Link traces ignore players and pushable props: bots shove those aside,
// so they must not cut the graph. World, static props and everything else block.
class CWaypointLinkFilter : public CTraceFilter
{
public:
	virtual bool ShouldHitEntity(IHandleEntity *pEntity, int /*mask*/)
	{
		int idx = pEntity->GetRefEHandle().GetEntryIndex();
		if (idx <= 0 || idx >= MAX_EDICTS) return true;
		if (idx <= gpGlobals->maxClients) return false;
		edict_t *e = PEntityOfEntIndex(idx);
		const char *cls = e ? e->GetClassName() : NULL;
		if (cls && (!strncmp(cls, "prop_physics", 12) || !strncmp(cls, "func_physbox", 12)))
			return false;
		return true;
	}
};

// A directed link a->b exists if a player hull (raised by step height so
// curbs don't block) fits along the segment, and b isn't a climb the bot
// can't make.
static const float kWpMaxRise = 72.0f; // shortcut: fixed climb limit (jump onto crate ~56u); make a cvar if maps need taller steps

static bool WaypointLinkClear(const Vector &a, const Vector &b)
{
	if (b.z - a.z > kWpMaxRise) return false;
	Ray_t ray;
	ray.Init(a, b, Vector(-16.0f, -16.0f, 18.0f), Vector(16.0f, 16.0f, 72.0f));
	CWaypointLinkFilter filter;
	trace_t tr;
	enginetrace->TraceRay(ray, MASK_PLAYERSOLID, &filter, &tr);
	return !tr.startsolid && tr.fraction >= 1.0f;
}

static bool HasLink(const int *links, int count, int target)
{
	for (int k = 0; k < count; k++) if (links[k] == target) return true;
	return false;
}

struct WpCand { int idx; float d2; };
static int CompareCand(const void *a, const void *b)
{
	float da = ((const WpCand *)a)->d2, db = ((const WpCand *)b)->d2;
	return (da < db) ? -1 : (da > db) ? 1 : 0;
}

void SSBotsPlugin::Waypoints_BuildGraph()
{
	m_bWpGraphDirty = false;
	for (int i = 0; i < m_iWaypointCount; i++) m_WpLinkCount[i] = 0;
	if (!enginetrace) return;

	float maxD = ss_bot_waypoint_link_distance.GetFloat();
	float maxD2 = maxD * maxD;
	static WpCand cand[MAX_WAYPOINTS];
	int edges = 0;

	for (int i = 0; i < m_iWaypointCount; i++) {
		int n = 0;
		for (int j = 0; j < m_iWaypointCount; j++) {
			if (j == i) continue;
			float dx = m_Waypoints[j].x - m_Waypoints[i].x;
			float dy = m_Waypoints[j].y - m_Waypoints[i].y;
			float dz = m_Waypoints[j].z - m_Waypoints[i].z;
			float d2 = dx*dx + dy*dy + dz*dz;
			if (d2 <= maxD2) { cand[n].idx = j; cand[n].d2 = d2; n++; }
		}
		qsort(cand, n, sizeof(WpCand), CompareCand);

		// Nearest clear neighbors first, so the closest links win the slots.
		for (int c = 0; c < n && m_WpLinkCount[i] < MAX_WP_LINKS; c++) {
			int j = cand[c].idx;
			if (HasLink(m_WpLinks[i], m_WpLinkCount[i], j)) continue;
			if (!WaypointLinkClear(m_Waypoints[i], m_Waypoints[j])) continue;
			m_WpLinks[i][m_WpLinkCount[i]++] = j;
			edges++;
			// Add the reverse edge now (if climbable) so j doesn't retrace this pair.
			if (m_WpLinkCount[j] < MAX_WP_LINKS && !HasLink(m_WpLinks[j], m_WpLinkCount[j], i)
				&& m_Waypoints[i].z - m_Waypoints[j].z <= kWpMaxRise) {
				m_WpLinks[j][m_WpLinkCount[j]++] = i;
				edges++;
			}
		}
	}
	META_LOG(g_PLAPI, "[ss_bots] waypoint graph: %d nodes, %d links", m_iWaypointCount, edges);
	TelGraph();
}

// A* from the waypoint nearest the bot to the waypoint nearest the target.
// Returns the first node on the route that is not already within reach,
// -2 when the bot is already at the goal node (walk straight at the target),
// -1 when the graph has no route.
// Stable pseudo-random value in [0,1) per (seed, node): same bot keeps preferring the same detour.
static inline float NodeNoise(int seed, int node)
{
	unsigned int h = (unsigned int)seed * 2654435761u ^ (unsigned int)node * 40503u;
	h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
	return (h & 0xFFFF) / 65536.0f;
}

int SSBotsPlugin::Waypoints_NextOnPath(const Vector &myPos, const Vector &targetPos, int seed,
	float variance, int *outPath, int *outLen)
{
	if (outLen) *outLen = 0;
	if (m_bWpGraphDirty) Waypoints_BuildGraph();
	// Endpoints must be linked: an isolated nearest node would make every route fail.
	auto nearestLinked = [&](const Vector &p) {
		int best = -1;
		float bestD2 = 1.0e18f;
		for (int i = 0; i < m_iWaypointCount; i++) {
			if (m_WpLinkCount[i] == 0) continue;
			float dx = m_Waypoints[i].x - p.x, dy = m_Waypoints[i].y - p.y, dz = m_Waypoints[i].z - p.z;
			float d2 = dx*dx + dy*dy + dz*dz;
			if (d2 < bestD2) { bestD2 = d2; best = i; }
		}
		return best;
	};
	int start = nearestLinked(myPos);
	int goal  = nearestLinked(targetPos);
	if (start < 0 || goal < 0) return -1;

	static float g[MAX_WAYPOINTS];
	static int   came[MAX_WAYPOINTS];
	static bool  closed[MAX_WAYPOINTS];
	for (int i = 0; i < m_iWaypointCount; i++) { g[i] = 1.0e18f; came[i] = -1; closed[i] = false; }

	// Binary min-heap on f = g + h with lazy deletion. Each relaxation pushes
	// once, so the heap never exceeds edges + 1.
	struct HeapItem { float f; int node; };
	static HeapItem heap[MAX_WAYPOINTS * MAX_WP_LINKS + 1];
	int hn = 0;
	auto push = [&](float f, int node) {
		int h = hn++;
		heap[h].f = f; heap[h].node = node;
		while (h > 0) {
			int p = (h - 1) / 2;
			if (heap[p].f <= heap[h].f) break;
			HeapItem t = heap[p]; heap[p] = heap[h]; heap[h] = t; h = p;
		}
	};

	g[start] = 0.0f;
	push(WpDist(m_Waypoints[start], m_Waypoints[goal]), start);
	while (hn > 0) {
		int cur = heap[0].node;
		heap[0] = heap[--hn];
		for (int h = 0;;) {
			int l = 2*h + 1, r = l + 1, m = h;
			if (l < hn && heap[l].f < heap[m].f) m = l;
			if (r < hn && heap[r].f < heap[m].f) m = r;
			if (m == h) break;
			HeapItem t = heap[m]; heap[m] = heap[h]; heap[h] = t; h = m;
		}
		if (closed[cur]) continue;
		closed[cur] = true;
		if (cur == goal) break;
		for (int k = 0; k < m_WpLinkCount[cur]; k++) {
			int nb = m_WpLinks[cur][k];
			if (closed[nb]) continue;
			// Cost >= distance, so the euclidean heuristic stays admissible.
			float cost = WpDist(m_Waypoints[cur], m_Waypoints[nb]);
			if (variance > 0.0f) cost *= 1.0f + variance * NodeNoise(seed, nb);
			float ng = g[cur] + cost;
			if (ng < g[nb]) {
				g[nb] = ng;
				came[nb] = cur;
				push(ng + WpDist(m_Waypoints[nb], m_Waypoints[goal]), nb);
			}
		}
	}
	if (!closed[goal]) return -1;

	static int path[MAX_WAYPOINTS];
	int n = 0;
	for (int v = goal; v != -1; v = came[v]) path[n++] = v; // goal ... start
	if (outPath && outLen) {
		for (int k = 0; k < n; k++) outPath[k] = path[n - 1 - k];
		*outLen = n;
	}
	float reach = ss_bot_waypoint_reach_distance.GetFloat();
	for (int k = n - 1; k >= 0; k--)
		if (WpDist(m_Waypoints[path[k]], myPos) >= reach) return path[k];
	return -2;
}

//----------------------------------------------------------------------
// Automatic waypoint generation (flood-fill over walkable floor)
//----------------------------------------------------------------------

static const float kGenMaxDrop   = 200.0f; // deeper drops hurt / can't be climbed back
static const float kGenMinNormal = 0.7f;   // floor normal.z >= 0.7 ~ slope <= 45 deg

static void GenHullTrace(const Vector &from, const Vector &to, float top, trace_t &tr)
{
	Ray_t ray;
	ray.Init(from, to, Vector(-16.0f, -16.0f, 0.0f), Vector(16.0f, 16.0f, top));
	CWaypointLinkFilter filter;
	enginetrace->TraceRay(ray, MASK_PLAYERSOLID, &filter, &tr);
}

// Drops a standing hull from `from` straight down. True + `outFloor` if it
// lands on walkable, dry floor within maxDrop where a player can stand.
static bool GenFindFloor(const Vector &from, float maxDrop, Vector &outFloor)
{
	trace_t tr;
	GenHullTrace(from, from - Vector(0, 0, maxDrop), 54.0f, tr);
	if (tr.startsolid || tr.fraction >= 1.0f) return false;
	if (tr.plane.normal.z < kGenMinNormal) return false;
	Vector floor = tr.endpos;

	trace_t stand;
	GenHullTrace(floor + Vector(0, 0, 1), floor + Vector(0, 0, 1), 71.0f, stand);
	if (stand.startsolid) return false;

	if (enginetrace->GetPointContents(floor + Vector(0, 0, 8)) & (CONTENTS_WATER | CONTENTS_SLIME))
		return false;
	outFloor = floor;
	return true;
}

// Can a player get from floor point p one grid step along `step`? Tries a
// flat move at step height first, then a raised move (stairs / ledges up to
// kWpMaxRise). Lands on the floor below the end of the move.
static bool GenStep(const Vector &p, const Vector &step, Vector &outFloor)
{
	const float heights[2] = { 18.0f, kWpMaxRise };
	for (int h = 0; h < 2; h++) {
		Vector start = p + Vector(0, 0, heights[h]);
		trace_t tr;
		if (h > 0) {
			GenHullTrace(p + Vector(0, 0, 18.0f), start, 54.0f, tr); // headroom to climb
			if (tr.startsolid || tr.fraction < 1.0f) return false;
		}
		GenHullTrace(start, start + step, 54.0f, tr);
		if (tr.startsolid || tr.fraction < 1.0f) continue;
		return GenFindFloor(start + step, heights[h] + kGenMaxDrop, outFloor);
	}
	return false;
}

int SSBotsPlugin::Waypoints_Generate(float spacing)
{
	if (!enginetrace) return 0;
	if (spacing < 32.0f) spacing = 32.0f;
	int before = m_iWaypointCount;
	float dedupXY2 = (spacing * 0.5f) * (spacing * 0.5f);

	// Already covered? Same floor level (|dz| < 40) within half a grid step.
	auto covered = [&](const Vector &v) {
		for (int i = 0; i < m_iWaypointCount; i++) {
			float dx = m_Waypoints[i].x - v.x, dy = m_Waypoints[i].y - v.y;
			if (dx*dx + dy*dy < dedupXY2 && fabsf(m_Waypoints[i].z - v.z) < 40.0f) return true;
		}
		return false;
	};

	// Seeds: spawn points + every live player (covers maps with odd spawn
	// classnames). Same pass collects trigger_hurt boxes to keep out of.
	static Vector seeds[MAX_EDICTS];
	static Vector hurtMins[256], hurtMaxs[256];
	int nSeeds = 0, nHurt = 0;
	int maxEnts = gpGlobals->maxEntities;
	for (int i = 1; i < maxEnts && nSeeds < MAX_EDICTS; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		const char *cls = e->GetClassName();
		if (cls && !strcmp(cls, "trigger_hurt") && e->GetCollideable() && nHurt < 256) {
			e->GetCollideable()->WorldSpaceSurroundingBounds(&hurtMins[nHurt], &hurtMaxs[nHurt]);
			nHurt++;
			continue;
		}
		bool isPlayer = (i <= gpGlobals->maxClients);
		if (!isPlayer && (!cls || strncmp(cls, "info_player_", 12) != 0)) continue;
		if (isPlayer) {
			IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
			if (!pi || PlayerDead(pi)) continue;
			seeds[nSeeds++] = pi->GetAbsOrigin();
		} else if (e->GetCollideable()) {
			seeds[nSeeds++] = e->GetCollideable()->GetCollisionOrigin();
		}
	}

	// Would a player standing at feet position v overlap a damage trigger?
	auto inHurt = [&](const Vector &v) {
		for (int k = 0; k < nHurt; k++) {
			if (v.x >= hurtMins[k].x - 16.0f && v.x <= hurtMaxs[k].x + 16.0f
				&& v.y >= hurtMins[k].y - 16.0f && v.y <= hurtMaxs[k].y + 16.0f
				&& v.z >= hurtMins[k].z - 72.0f && v.z <= hurtMaxs[k].z)
				return true;
		}
		return false;
	};

	// Breadth-first: m_Waypoints doubles as the queue (indices before..count).
	int queueHead = m_iWaypointCount;
	for (int s = 0; s < nSeeds && m_iWaypointCount < MAX_WAYPOINTS; s++) {
		Vector floor;
		if (!GenFindFloor(seeds[s] + Vector(0, 0, 16.0f), 256.0f, floor)) continue;
		if (covered(floor) || inHurt(floor)) continue;
		m_Waypoints[m_iWaypointCount++] = floor;

		while (queueHead < m_iWaypointCount && m_iWaypointCount < MAX_WAYPOINTS) {
			Vector p = m_Waypoints[queueHead++];
			for (int d = 0; d < 8 && m_iWaypointCount < MAX_WAYPOINTS; d++) {
				static const int dirs[8][2] = { {1,0},{-1,0},{0,1},{0,-1},{1,1},{1,-1},{-1,1},{-1,-1} };
				Vector step(dirs[d][0] * spacing, dirs[d][1] * spacing, 0.0f);
				Vector next;
				if (!GenStep(p, step, next)) continue;
				if (covered(next) || inHurt(next)) continue;
				m_Waypoints[m_iWaypointCount++] = next;
			}
		}
	}
	m_bWpGraphDirty = true;
	for (int i = 0; i < MAX_SS_PLAYERS; i++) m_iFollowingWaypoint[i] = -1;

	int added = m_iWaypointCount - before;
	Msg("[SS Bots] generated %d waypoint(s) from %d seed(s), spacing %.0f%s\n",
		added, nSeeds, spacing,
		m_iWaypointCount >= MAX_WAYPOINTS ? " -- HIT MAX_WAYPOINTS, raise ss_bot_waypoint_gen_spacing" : "");
	return added;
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

//======================================================================
// AI core: aim + movement + behavior
//======================================================================


// Round-robin: list alive Suiciders by index, find this bot's slot, pick
// Survivor at (slot % n_survivors). Pure positional allocation that keeps
// different Suiciders targeting different Survivors.
int SSBotsPlugin::FindAssignedEnemy(int client, int enemyTeam, float &outDist)
{
	// Collect alive enemies and my team-mates (same team).
	int enemies[MAX_SS_PLAYERS]; int n_enemies = 0;
	int mates[MAX_SS_PLAYERS];   int n_mates   = 0;

	edict_t *me = PEntityOfEntIndex(client);
	if (!me) { outDist = 0.0f; return 0; }
	IPlayerInfo *myPI = playerinfomanager->GetPlayerInfo(me);
	if (!myPI || PlayerDead(myPI)) { outDist = 0.0f; return 0; }
	int myTeam = myPI->GetTeamIndex();
	Vector myPos = myPI->GetAbsOrigin();

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi)) continue;
		int t = pi->GetTeamIndex();
		if (t == enemyTeam) { enemies[n_enemies++] = i; continue; }
		if (t == myTeam && m_bIsOurBot[i]) { mates[n_mates++] = i; }
	}

	if (n_enemies == 0) { outDist = 0.0f; return 0; }

	// Fallback: if I'm not in the teammate list (shouldn't happen), use nearest.
	int mySlot = -1;
	for (int i = 0; i < n_mates; i++) if (mates[i] == client) { mySlot = i; break; }
	if (mySlot < 0) return FindNearestEnemy(client, enemyTeam, outDist);

	int pick = enemies[mySlot % n_enemies];
	edict_t *pe = PEntityOfEntIndex(pick);
	IPlayerInfo *ppi = pe ? playerinfomanager->GetPlayerInfo(pe) : NULL;
	if (ppi) {
		Vector p = ppi->GetAbsOrigin();
		outDist = sqrtf((p.x-myPos.x)*(p.x-myPos.x)
		              + (p.y-myPos.y)*(p.y-myPos.y)
		              + (p.z-myPos.z)*(p.z-myPos.z));
	} else outDist = 0.0f;
	return pick;
}

void SSBotsPlugin::OnTargetChanged(int client, int newTarget)
{
	Tel("{\"t\":%d,\"ev\":\"target\",\"id\":%d,\"from\":%d,\"to\":%d}",
		gpGlobals->tickcount, client, m_iCurrentTarget[client], newTarget);
	m_iCurrentTarget[client]      = newTarget;
	m_iTargetAcquiredTick[client] = gpGlobals->tickcount;
	m_iRepathTick[client]         = 0; // new goal: plan a new route now
	// Sample a fresh aim error offset for this target (persists until target changes).
	float err = ss_bot_aim_error_deg.GetFloat() * m_flSkillAim[client];
	m_flAimErrorPitch[client] = RandSigned() * err;
	m_flAimErrorYaw[client]   = RandSigned() * err;
}

void SSBotsPlugin::ApplyAimNoise(int client, QAngle &angles)
{
	int converge = ss_bot_aim_converge_ticks.GetInt();
	if (converge < 1) converge = 1;
	int age = gpGlobals->tickcount - m_iTargetAcquiredTick[client];
	float decay = 1.0f - (float)age / (float)converge;
	if (decay < 0.0f) decay = 0.0f;
	angles.x += m_flAimErrorPitch[client] * decay;
	angles.y += m_flAimErrorYaw[client]   * decay;
}

bool SSBotsPlugin::ReactionReady(int client)
{
	int age = gpGlobals->tickcount - m_iTargetAcquiredTick[client];
	return age >= (int)(ss_bot_reaction_ticks.GetInt() * m_flSkillReact[client]);
}

// If the bot is stuck, override cmd with recovery motion and return true.
// Otherwise just updates internal tracking and returns false.
bool SSBotsPlugin::HandleStuck(int client, CBotCmd &cmd)
{
	if (!ss_bot_stuck_enabled.GetInt()) return false;

	edict_t *e = PEntityOfEntIndex(client);
	if (!e) return false;
	IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
	if (!pi) return false;
	IBotController *ctrl = botmanager ? botmanager->GetBotController(e) : NULL;

	// Up against the current target isn't stuck: a Suicider presses into its
	// victim, and recovery would release the detonation.
	int tgt = m_iCurrentTarget[client];
	edict_t *te = (tgt > 0 && tgt < MAX_SS_PLAYERS) ? PEntityOfEntIndex(tgt) : NULL;
	IPlayerInfo *tpi = (te && !te->IsFree()) ? playerinfomanager->GetPlayerInfo(te) : NULL;
	if (tpi && !PlayerDead(tpi)
		&& WpDist(tpi->GetAbsOrigin(), pi->GetAbsOrigin()) < ss_bot_suicider_detonate_range.GetFloat() * 1.5f) {
		m_iStuckRecoveryTicks[client] = 0;
		m_iStuckFailCount[client]     = 0;
		m_vLastPos[client]            = pi->GetAbsOrigin();
		m_iStuckCheckTickBase[client] = gpGlobals->tickcount;
		return false;
	}

	// -------- Continuing existing recovery --------
	if (m_iStuckRecoveryTicks[client] > 0) {
		m_iStuckRecoveryTicks[client]--;
		// NOTE (v1.8): we used to suppress IN_JUMP when stuck against a pushable
		// because the OLD push mechanism (engine PerformObstaclePushaway) needed
		// ground contact. Now ss_botpush.smx applies vphysics force directly to
		// the prop, so jumping doesn't break it — and a jump is exactly what we
		// need to mantle a curb the prop is wedged against. Pulse IN_JUMP every
		// few ticks so the bot rebounds upward whenever it lands.
		int rt = m_iStuckRecoveryTicks[client];
		if ((rt & 7) == 0) cmd.buttons |= IN_JUMP;
		cmd.forwardmove = 250.0f;
		cmd.sidemove    = m_iStuckStrafeDir[client] * 250.0f;
		cmd.viewangles.y += 3.0f;
		if (cmd.viewangles.y > 180.0f) cmd.viewangles.y -= 360.0f;

		if (m_iStuckRecoveryTicks[client] == 0)
			m_iStuckFailCount[client] = 0;
		return true;
	}

	// -------- Intent gate --------
	// Skip stuck tracking unless the bot had an intent to move last frame.
	// Otherwise stationary Survivors would spuriously trigger recovery.
	bool movingIntent = (fabsf(m_flLastForwardmove[client]) > 10.0f
		|| fabsf(m_flLastSidemove[client]) > 10.0f);

	// -------- Mid-stuck push-help (pre-recovery) --------
	// Previously we tapped IN_JUMP here to mantle. Removed because jumping
	// while pressing against a prop_physics lifts the bot off the ground,
	// which kills player-vs-prop push force. Now we only add IN_USE which
	// is harmless and might help mods that use +use for object interaction.
	int pushJumpAt = ss_bot_push_jump_fail_count.GetInt();
	if (pushJumpAt > 0 && m_iStuckFailCount[client] >= pushJumpAt) {
		cmd.buttons |= IN_USE;
	}

	// -------- Periodic check --------
	int interval = ss_bot_stuck_check_ticks.GetInt();
	if (interval < 5) interval = 5;
	int elapsed = gpGlobals->tickcount - m_iStuckCheckTickBase[client];
	if (elapsed < interval) return false;

	Vector cur = pi->GetAbsOrigin();
	float dx = cur.x - m_vLastPos[client].x;
	float dy = cur.y - m_vLastPos[client].y;
	float dz = cur.z - m_vLastPos[client].z;
	float moved = sqrtf(dx*dx + dy*dy + dz*dz);

	// Progress-to-target check catches wedged-between-bushes situations where
	// the bot wobbles (position changes a bit) but can't actually advance.
	// Only meaningful while the bot runs straight at its target: strafing,
	// retreating or routing around a wall barely changes that distance.
	bool progressFail = false;
	float progress = 0.0f;
	int curTarget = m_iCurrentTarget[client];
	if (!m_bProgressIntent[client]) m_flLastDistToTarget[client] = -1.0f;
	else if (curTarget > 0 && curTarget < MAX_SS_PLAYERS) {
		edict_t *te = PEntityOfEntIndex(curTarget);
		if (te && !te->IsFree()) {
			IPlayerInfo *tpi = playerinfomanager->GetPlayerInfo(te);
			if (tpi) {
				Vector tp = tpi->GetAbsOrigin();
				float curDist = sqrtf(
					(tp.x-cur.x)*(tp.x-cur.x)+(tp.y-cur.y)*(tp.y-cur.y)
					+(tp.z-cur.z)*(tp.z-cur.z));
				if (m_flLastDistToTarget[client] > 0.0f) {
					progress = m_flLastDistToTarget[client] - curDist;
					if (fabsf(progress) < ss_bot_stuck_progress_min.GetFloat())
						progressFail = true;
				}
				m_flLastDistToTarget[client] = curDist;
			}
		}
	}

	float minMove = ss_bot_stuck_min_move.GetFloat();
	bool positionFail = (moved < minMove);

	// Scan all 8 cardinal+diagonal directions at 3 heights = 24 probes. We
	// also do a hull-shaped probe at zero distance to detect when the bot
	// is already embedded in something. Detection succeeds if ANY probe
	// hits an entity with entindex > 0 (= not worldspawn / baked BSP).
	bool hitPushable = false;
	int  hitEntIdx   = -1;
	if (enginetrace) {
		const float yaws[8]    = { 0.0f, 45.0f, 90.0f, 135.0f, 180.0f, 225.0f, 270.0f, 315.0f };
		const float heights[3] = { 8.0f, 32.0f, 56.0f };
		for (int yo = 0; yo < 8 && !hitPushable; yo++) {
			float yawRad = yaws[yo] * (float)M_PI / 180.0f;
			Vector fwd(cosf(yawRad), sinf(yawRad), 0.0f);
			for (int h = 0; h < 3 && !hitPushable; h++) {
				Vector start = cur; start.z += heights[h];
				Vector end   = start + fwd * 60.0f;
				Ray_t ray;
				ray.Init(start, end);
				CBotLOSFilter filter(e->GetIServerEntity(), NULL);
				trace_t tr;
				enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
				if (tr.fraction < 1.0f && tr.m_pEnt != NULL) {
					IHandleEntity *ihe = (IHandleEntity *)tr.m_pEnt;
					int idx = ihe->GetRefEHandle().GetEntryIndex();
					if (idx > 0 && idx < 2048) {
						hitPushable = true;
						hitEntIdx   = idx;
					}
				}
			}
		}
	}

	int threshold = ss_bot_stuck_fail_threshold.GetInt();
	if (hitPushable) {
		int mult = ss_bot_stuck_pushable_multiplier.GetInt();
		if (mult < 1) mult = 1;
		threshold *= mult;
	}

	// Fail = intent to move + (position stagnant OR progress stalled).
	bool fail = movingIntent && (positionFail || progressFail);

	// Not even a unit of motion despite wanting to move: wedged in a player
	// or the world, not slowly shoving a prop. Recover after two checks.
	bool frozen = moved < 0.5f;
	if (fail) {
		m_iStuckFailCount[client]++;
		if (m_iStuckFailCount[client] >= threshold || (frozen && m_iStuckFailCount[client] >= 2)) {
			m_iStuckRecoveryTicks[client]   = ss_bot_stuck_recovery_ticks.GetInt();
			{
				const char *blk = "?";
				edict_t *be = hitEntIdx > 0 ? PEntityOfEntIndex(hitEntIdx) : NULL;
				if (be && be->GetClassName()) blk = be->GetClassName();
				char blkJ[96];
				Tel("{\"t\":%d,\"ev\":\"stuck\",\"id\":%d,\"pos\":[%.0f,%.0f,%.0f],\"moved\":%.1f,"
					"\"prog\":%.1f,\"pushable\":%d,\"blocker\":%s}",
					gpGlobals->tickcount, client, cur.x, cur.y, cur.z, moved, progress,
					hitPushable ? 1 : 0, JsonStr(blk, blkJ, sizeof(blkJ)));
			}
			m_iStuckStrafeDir[client]       = (rand() & 1) ? 1 : -1;
			if (ss_bot_stuck_debug.GetInt()) {
				const char *name = pi->GetName() ? pi->GetName() : "?";
				const char *blockerCls = "?";
				if (hitEntIdx > 0) {
					edict_t *be = PEntityOfEntIndex(hitEntIdx);
					if (be && be->GetClassName())
						blockerCls = be->GetClassName();
				}
				Msg("[ss_bots stuck] %s at (%.0f,%.0f,%.0f) moved=%.1f prog=%.1f pushable=%d (ent=%d cls=%s) -> recovery\n",
					name, cur.x, cur.y, cur.z, moved, progress,
					hitPushable ? 1 : 0, hitEntIdx, blockerCls);
			}
			m_iStuckFailCount[client] = 0;
		}
	} else {
		m_iStuckFailCount[client] = 0;
	}
	m_vLastPos[client] = cur;
	m_iStuckCheckTickBase[client] = gpGlobals->tickcount;
	return false;
}

// Override `current` target if a non-current enemy is within threat range.
// This makes bots react to attackers that sneak into close combat even when
// they'd "normally" be chasing a different (assigned) target.
// Respects target_hold hysteresis so we don't thrash between targets.
int SSBotsPlugin::MaybeRetargetThreat(int client, int enemyTeam, int current, float &ioDist)
{
	float threat = ss_bot_retarget_threat_range.GetFloat();
	if (threat <= 0.0f) return current;

	int age = gpGlobals->tickcount - m_iTargetAcquiredTick[client];
	if (age < ss_bot_target_hold_ticks.GetInt() && current != 0) return current;

	float nearestDist = 0.0f;
	int nearest = FindNearestTarget(client, enemyTeam, nearestDist);
	if (nearest <= 0) return current;

	if (nearest != current && nearestDist <= threat) {
		ioDist = nearestDist;
		return nearest;
	}
	return current;
}

//======================================================================
// Debug visualization & waypoint trace mode
//======================================================================

void SSBotsPlugin::DebugDrawWaypoints()
{
	if (!debugoverlay) return;
	if (!m_bWaypointsVisible && !m_bWaypointTraceActive) return;
	// Note: tick gate is checked by the caller so waypoints + trails draw
	// in the same redraw cycle.

	float half = ss_bot_waypoint_visible_radius.GetFloat();
	Vector mins(-half, -half, -half);
	Vector maxs( half,  half,  half);
	QAngle ang(0,0,0);
	float duration = 0.3f; // overlap with next redraw every 0.2s
	for (int i = 0; i < m_iWaypointCount; i++) {
		debugoverlay->AddBoxOverlay(m_Waypoints[i], mins, maxs, ang,
			0, 255, 0, 64, duration); // green translucent box
	}

	// A* links as yellow lines. Not rebuilt while recording: every new
	// waypoint would retrigger all link traces.
	if (m_bWpGraphDirty && !m_bWaypointTraceActive) Waypoints_BuildGraph();
	if (m_bWpGraphDirty) return;
	Vector up(0, 0, 16);
	for (int i = 0; i < m_iWaypointCount; i++)
		for (int k = 0; k < m_WpLinkCount[i]; k++)
			debugoverlay->AddLineOverlay(m_Waypoints[i] + up, m_Waypoints[m_WpLinks[i][k]] + up,
				255, 220, 0, true, duration);
}

void SSBotsPlugin::ClearBotTrails()
{
	for (int i = 0; i < MAX_SS_PLAYERS; i++) {
		m_iTrailIdx[i]   = 0;
		m_iTrailCount[i] = 0;
	}
}

void SSBotsPlugin::SampleBotTrails()
{
	if (!m_bTrailsEnabled) return;
	float sampleDist2 = ss_bot_trail_sample_distance.GetFloat();
	sampleDist2 *= sampleDist2;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (!m_bIsOurBot[i]) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi)) continue;
		Vector pos = pi->GetAbsOrigin();
		if (m_iTrailCount[i] > 0) {
			int lastIdx = (m_iTrailIdx[i] + MAX_TRAIL - 1) % MAX_TRAIL;
			Vector last = m_TrailBuffer[i][lastIdx];
			float dx = pos.x - last.x;
			float dy = pos.y - last.y;
			float dz = pos.z - last.z;
			if ((dx*dx + dy*dy + dz*dz) < sampleDist2) continue;
		}
		m_TrailBuffer[i][m_iTrailIdx[i]] = pos;
		m_iTrailIdx[i] = (m_iTrailIdx[i] + 1) % MAX_TRAIL;
		if (m_iTrailCount[i] < MAX_TRAIL) m_iTrailCount[i]++;
	}
}

void SSBotsPlugin::DebugDrawBotTrails()
{
	if (!m_bTrailsEnabled) return;
	if (!debugoverlay) return;
	// Note: tick gate is checked by the caller so waypoints + trails draw
	// in the same redraw cycle.

	float half = ss_bot_trail_box_radius.GetFloat();
	Vector mins(-half, -half, -half);
	Vector maxs( half,  half,  half);
	QAngle ang(0,0,0);
	float duration = 0.3f;

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (m_iTrailCount[i] == 0) continue;
		// Per-bot unique color derived from index so multiple bots' trails
		// are visually distinguishable.
		int r = (i * 73)  % 200 + 55;
		int g = (i * 137) % 200 + 55;
		int b = (i * 211) % 200 + 55;
		for (int t = 0; t < m_iTrailCount[i]; t++) {
			debugoverlay->AddBoxOverlay(m_TrailBuffer[i][t], mins, maxs, ang,
				r, g, b, 64, duration);
		}
	}
	// Note: m_iDebugDrawNextTick is also used by DebugDrawWaypoints; that
	// function will skip if we've already advanced it. We don't advance it
	// here because we want both waypoints and trails to redraw together.
}

void SSBotsPlugin::UpdateWaypointTrace()
{
	if (!m_bWaypointTraceActive) return;

	// Trace the player who started recording; else the first live human.
	Vector curPos;
	bool gotHuman = false;
	for (int pass = 0; pass < 2 && !gotHuman; pass++) {
		for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
			if (pass == 0 && i != m_iTraceClient) continue;
			edict_t *e = PEntityOfEntIndex(i);
			if (!e || e->IsFree()) continue;
			IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
			if (!pi || pi->IsFakeClient() || PlayerDead(pi)) continue;
			curPos = pi->GetAbsOrigin();
			gotHuman = true;
			break;
		}
	}
	if (!gotHuman) return;

	float dx = curPos.x - m_vLastTracedPos.x;
	float dy = curPos.y - m_vLastTracedPos.y;
	float dz = curPos.z - m_vLastTracedPos.z;
	float d  = sqrtf(dx*dx + dy*dy + dz*dz);

	float spacing = ss_bot_waypoint_trace_distance.GetFloat();
	if (d >= spacing) {
		int idx = Waypoints_AddAtPos(curPos);
		if (idx >= 0) {
			m_vLastTracedPos = curPos;
			Msg("[SS Bots] trace+ waypoint %d at (%.0f, %.0f, %.0f)\n",
				idx, curPos.x, curPos.y, curPos.z);
		}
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

// Compute pitch/yaw from `fromPos` toward `toPos`.
static void VectorToAngles(const Vector &delta, QAngle &out)
{
	float yaw, pitch;
	if (delta.x == 0.0f && delta.y == 0.0f) {
		yaw = 0.0f;
		pitch = (delta.z > 0.0f) ? 270.0f : 90.0f;
	} else {
		yaw = atan2f(delta.y, delta.x) * 180.0f / (float)M_PI;
		if (yaw < 0.0f) yaw += 360.0f;
		float horizLen = sqrtf(delta.x*delta.x + delta.y*delta.y);
		pitch = atan2f(-delta.z, horizLen) * 180.0f / (float)M_PI;
	}
	out.x = pitch;
	out.y = yaw;
	out.z = 0.0f;
}

static bool GetPlayerEyeAngles(int idx, QAngle &out); // defined with the console commands

// View yaw in degrees: eye angles (what the bot really looks at), body angles as fallback.
static float ViewYaw(int client, IPlayerInfo *pi)
{
	QAngle ang;
	if (!GetPlayerEyeAngles(client, ang)) ang = pi->GetAbsAngles();
	return ang.y;
}

// Is `pos` inside the bot's horizontal view cone (ss_bot_fov_deg)?
static bool InViewCone(int client, IPlayerInfo *pi, const Vector &myPos, const Vector &pos)
{
	float yaw = ViewYaw(client, pi) * (float)M_PI / 180.0f;
	float dx = pos.x - myPos.x, dy = pos.y - myPos.y;
	float hd = sqrtf(dx*dx + dy*dy);
	if (hd < 1.0f) return true;
	float cosHalfFov = cosf(ss_bot_fov_deg.GetFloat() * 0.5f * (float)M_PI / 180.0f);
	return (dx * cosf(yaw) + dy * sinf(yaw)) / hd >= cosHalfFov;
}

// Move along world-space velocity (vx, vy) while the view (aim) stays where
// it is: project onto the view's forward and right axes.
static void SetMoveVec(CBotCmd &cmd, float vx, float vy)
{
	float yaw = cmd.viewangles.y * (float)M_PI / 180.0f;
	float fx = cosf(yaw), fy = sinf(yaw);
	cmd.forwardmove = vx * fx + vy * fy;
	cmd.sidemove    = vx * fy - vy * fx; // right axis = (sin, -cos)
}

// Horizontal unit vector from `from` to `to`; false if they're on top of each other.
static bool FlatDir(const Vector &from, const Vector &to, float &dx, float &dy)
{
	dx = to.x - from.x; dy = to.y - from.y;
	float len = sqrtf(dx*dx + dy*dy);
	if (len < 1.0f) { dx = dy = 0.0f; return false; }
	dx /= len; dy /= len;
	return true;
}

// Knee-high blocker ahead with free space above it -> worth a jump.
// Players and pushable props are ignored (bots shove those instead).
static bool ObstacleNeedsJump(const Vector &pos, float dx, float dy)
{
	if (!enginetrace) return false;
	Vector fwd(dx * 40.0f, dy * 40.0f, 0.0f);
	CWaypointLinkFilter filter;
	trace_t low, high;
	Ray_t ray;
	Vector lowStart = pos + Vector(0, 0, 24.0f);
	ray.Init(lowStart, lowStart + fwd);
	enginetrace->TraceRay(ray, MASK_PLAYERSOLID, &filter, &low);
	if (low.fraction >= 1.0f) return false;
	Vector highStart = pos + Vector(0, 0, 60.0f);
	ray.Init(highStart, highStart + fwd);
	enginetrace->TraceRay(ray, MASK_PLAYERSOLID, &filter, &high);
	return high.fraction >= 1.0f;
}

//======================================================================
// Perception: bots only know enemies they have seen or heard
//======================================================================

void SSBotsPlugin::UpdatePerception(int client, int enemyTeam)
{
	edict_t *me = PEntityOfEntIndex(client);
	IPlayerInfo *mpi = (me && !me->IsFree()) ? playerinfomanager->GetPlayerInfo(me) : NULL;
	if (!mpi) return;
	Vector myPos = mpi->GetAbsOrigin();
	float hear = ss_bot_hearing_range.GetFloat();
	float vision = ss_bot_vision_range.GetFloat();

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (i == client) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi) || pi->GetTeamIndex() != enemyTeam) continue;
		Vector p = pi->GetAbsOrigin();
		float d = WpDist(p, myPos);
		bool sensed = d <= hear;
		if (!sensed && d <= vision)
			sensed = InViewCone(client, mpi, myPos, p) && HasLineOfSight(client, i);
		if (sensed) {
			m_iLastSeenTick[client][i] = gpGlobals->tickcount;
			m_vLastSeenPos[client][i]  = p;
		}
	}
}

// Where the bot believes `enemy` is: its real position if sensed in the last
// couple of perception updates, else where it was last seen. False once the
// memory has expired.
bool SSBotsPlugin::GetBelievedPos(int client, int enemy, Vector &outPos)
{
	// Own memory, or a teammate's if it is fresher (team callouts).
	int src = client;
	if (ss_bot_team_share.GetInt()) {
		edict_t *me = PEntityOfEntIndex(client);
		IPlayerInfo *mpi = (me && !me->IsFree()) ? playerinfomanager->GetPlayerInfo(me) : NULL;
		int myTeam = mpi ? mpi->GetTeamIndex() : 0;
		for (int m = 1; m < MAX_SS_PLAYERS && m <= gpGlobals->maxClients; m++) {
			if (m == client || !m_bIsOurBot[m] || m_iLastSeenTick[m][enemy] <= m_iLastSeenTick[src][enemy]) continue;
			edict_t *me2 = PEntityOfEntIndex(m);
			IPlayerInfo *pi2 = (me2 && !me2->IsFree()) ? playerinfomanager->GetPlayerInfo(me2) : NULL;
			if (pi2 && pi2->GetTeamIndex() == myTeam) src = m;
		}
	}
	int age = gpGlobals->tickcount - m_iLastSeenTick[src][enemy];
	if (age > (int)(ss_bot_memory_seconds.GetFloat() / TickInterval())) return false;
	if (age <= 8) {
		edict_t *e = PEntityOfEntIndex(enemy);
		IPlayerInfo *pi = (e && !e->IsFree()) ? playerinfomanager->GetPlayerInfo(e) : NULL;
		if (pi) { outPos = pi->GetAbsOrigin(); return true; }
	}
	outPos = m_vLastSeenPos[src][enemy];
	return true;
}

int SSBotsPlugin::FindNearestKnownEnemy(int client, int enemyTeam, float &outDist)
{
	edict_t *me = PEntityOfEntIndex(client);
	IPlayerInfo *mpi = (me && !me->IsFree()) ? playerinfomanager->GetPlayerInfo(me) : NULL;
	outDist = 0.0f;
	if (!mpi || PlayerDead(mpi)) return 0;
	Vector myPos = mpi->GetAbsOrigin();
	int best = 0;
	float bestDist = 1.0e18f;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (i == client) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi) || pi->GetTeamIndex() != enemyTeam) continue;
		Vector p;
		if (!GetBelievedPos(client, i, p)) continue;
		float d = WpDist(p, myPos);
		if (d < bestDist) { bestDist = d; best = i; }
	}
	if (best) outDist = bestDist;
	return best;
}

int SSBotsPlugin::FindNearestTarget(int client, int enemyTeam, float &outDist)
{
	if (!ss_bot_perception.GetInt()) return FindNearestEnemy(client, enemyTeam, outDist);
	return FindNearestKnownEnemy(client, enemyTeam, outDist);
}

//======================================================================
// Navigation helpers
//======================================================================

// Route toward `goal` over the waypoint graph. True + `outMove` = next node
// to walk to; false = no waypoints in use, walk straight at the goal.
bool SSBotsPlugin::NavigateToward(int client, int team, const Vector &myPos, const Vector &goal, Vector &outMove)
{
	if (!ss_bot_waypoints_enabled.GetInt() || m_iWaypointCount == 0) {
		m_bPathGoalValid[client] = false;
		return false;
	}
	m_vPathGoal[client]      = goal;
	m_bPathGoalValid[client] = true;

	int curWp = m_iFollowingWaypoint[client];
	if (curWp >= m_iWaypointCount) curWp = -1;
	bool reached = curWp >= 0
		&& WpDist(m_Waypoints[curWp], myPos) < ss_bot_waypoint_reach_distance.GetFloat();
	// Re-plan when the current node is reached or on a timer (the goal moves).
	if (reached)
		Tel("{\"t\":%d,\"ev\":\"wp_reached\",\"id\":%d,\"wp\":%d}", gpGlobals->tickcount, client, curWp);
	if (reached || gpGlobals->tickcount >= m_iRepathTick[client]) {
		float variance = (team == TEAM_SUICIDERS) ? ss_bot_flank_variance.GetFloat() : 0.0f;
		curWp = Waypoints_NextOnPath(myPos, goal, m_iRouteSeed[client], variance);
		int astar = curWp; // A* result before fallbacks, for the log
		if (curWp == -1) // no route in the graph: old greedy pick
			curWp = Waypoints_FindBestTowardTarget(myPos, goal);
		else if (curWp == -2) // already at the goal node: go straight
			curWp = -1;
		Tel("{\"t\":%d,\"ev\":\"repath\",\"id\":%d,\"pos\":[%.0f,%.0f,%.0f],\"goal\":[%.0f,%.0f,%.0f],\"res\":%d,\"next\":%d}",
			gpGlobals->tickcount, client, myPos.x, myPos.y, myPos.z, goal.x, goal.y, goal.z, astar, curWp);
		m_iFollowingWaypoint[client] = curWp;
		m_iRepathTick[client] = gpGlobals->tickcount + ss_bot_waypoint_repath_ticks.GetInt();
	}
	if (curWp < 0) return false;
	outMove = m_Waypoints[curWp];
	return true;
}

// Nearest waypoint or one of its neighbors that is clearly farther from the
// threat than the bot is now; -1 if none gains distance.
int SSBotsPlugin::PickRetreatWaypoint(const Vector &myPos, const Vector &threatPos)
{
	if (m_iWaypointCount == 0) return -1;
	if (m_bWpGraphDirty) Waypoints_BuildGraph();
	int n = Waypoints_FindNearest(myPos);
	if (n < 0) return -1;
	int best = -1;
	float bestD = WpDist(myPos, threatPos) + 32.0f;
	for (int k = -1; k < m_WpLinkCount[n]; k++) {
		int c = (k < 0) ? n : m_WpLinks[n][k];
		float d = WpDist(m_Waypoints[c], threatPos);
		if (d > bestD) { bestD = d; best = c; }
	}
	return best;
}

void SSBotsPlugin::DebugDrawBotPaths()
{
	if (!m_bPathsVisible || !debugoverlay || m_iWaypointCount == 0) return;
	static int path[MAX_WAYPOINTS];
	Vector up(0, 0, 24);
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (!m_bIsOurBot[i] || !m_bPathGoalValid[i]) continue;
		edict_t *e = PEntityOfEntIndex(i);
		IPlayerInfo *pi = (e && !e->IsFree()) ? playerinfomanager->GetPlayerInfo(e) : NULL;
		if (!pi || PlayerDead(pi)) continue;
		Vector pos = pi->GetAbsOrigin();
		float variance = (pi->GetTeamIndex() == TEAM_SUICIDERS) ? ss_bot_flank_variance.GetFloat() : 0.0f;
		int len = 0;
		Waypoints_NextOnPath(pos, m_vPathGoal[i], m_iRouteSeed[i], variance, path, &len);
		int r = (i * 73) % 200 + 55, g = (i * 137) % 200 + 55, b = (i * 211) % 200 + 55;
		Vector prev = pos + up;
		for (int k = 0; k < len; k++) {
			Vector next = m_Waypoints[path[k]] + up;
			debugoverlay->AddLineOverlay(prev, next, r, g, b, true, 0.3f);
			prev = next;
		}
		debugoverlay->AddLineOverlay(prev, m_vPathGoal[i] + up, r, g, b, true, 0.3f);
	}
}

void SSBotsPlugin::DriveBot(int client)
{
	edict_t *e = PEntityOfEntIndex(client);
	if (!e || e->IsFree()) return;
	IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
	if (!pi) return;
	IBotController *ctrl = botmanager->GetBotController(e);
	if (!ctrl) return;

	int team = pi->GetTeamIndex();
	int enemyTeam = (team == TEAM_SUICIDERS) ? TEAM_SURVIVORS :
	                (team == TEAM_SURVIVORS) ? TEAM_SUICIDERS : 0;
	if (enemyTeam == 0) return;

	int tick = gpGlobals->tickcount;
	bool perception = ss_bot_perception.GetInt() != 0;
	// Vision traces are the expensive part: each bot looks every 4th tick, staggered.
	if (perception && ((client + tick) & 3) == 0)
		UpdatePerception(client, enemyTeam);

	CBotCmd cmd;
	cmd.Reset();

	// Stuck detection applies to all bots. HandleStuck internally gates
	// fail-counting by the bot's movement intent (last frame's forwardmove/
	// sidemove), so a Survivor deliberately holding ground won't false-
	// positive.
	m_Dbg[client].visible  = false;
	m_Dbg[client].realDist = 0.0f;
	m_Dbg[client].vx = m_Dbg[client].vy = 0.0f;
	m_Dbg[client].believed.Init();

	if (HandleStuck(client, cmd)) {
		SendBotCmd(client, ctrl, cmd, BOTSTATE_STUCK);
		return;
	}
	// HandleStuck consumed last tick's value; set again below only when chasing.
	m_bProgressIntent[client] = false;

	Vector myPos = pi->GetAbsOrigin();
	float skillSpeed = m_flSkillSpeed[client];

	// Took damage: the bot now knows where the shooter roughly is (the nearest
	// enemy it has line of sight to, else the nearest one) and turns to it.
	int hp = pi->GetHealth();
	if (perception && hp < m_iLastHealth[client] && hp > 0) {
		int shooter = 0;
		float best = 1.0e18f;
		for (int pass = 0; pass < 2 && !shooter; pass++) {
			for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
				edict_t *ee = PEntityOfEntIndex(i);
				IPlayerInfo *epi = (ee && !ee->IsFree()) ? playerinfomanager->GetPlayerInfo(ee) : NULL;
				if (!epi || PlayerDead(epi) || epi->GetTeamIndex() != enemyTeam) continue;
				float d = WpDist(epi->GetAbsOrigin(), myPos);
				if (d < best && (pass == 1 || HasLineOfSight(client, i))) { best = d; shooter = i; }
			}
		}
		if (shooter) {
			edict_t *se = PEntityOfEntIndex(shooter);
			m_iLastSeenTick[client][shooter] = tick;
			m_vLastSeenPos[client][shooter]  = playerinfomanager->GetPlayerInfo(se)->GetAbsOrigin();
			Tel("{\"t\":%d,\"ev\":\"hurt\",\"id\":%d,\"hp\":%d,\"from\":%d}", tick, client, hp, shooter);
		}
	}
	m_iLastHealth[client] = hp;

	// Is `t` an alive enemy this bot may target (known, if perception is on)?
	auto targetable = [&](int t) -> bool {
		if (t <= 0 || t >= MAX_SS_PLAYERS) return false;
		edict_t *te = PEntityOfEntIndex(t);
		IPlayerInfo *tpi = (te && !te->IsFree()) ? playerinfomanager->GetPlayerInfo(te) : NULL;
		if (!tpi || PlayerDead(tpi) || tpi->GetTeamIndex() != enemyTeam) return false;
		Vector unused;
		return !perception || GetBelievedPos(client, t, unused);
	};

	float dist = 0.0f;
	int target;
	if (team == TEAM_SUICIDERS && ss_bot_target_assign.GetInt()) {
		target = FindAssignedEnemy(client, enemyTeam, dist);
		if (!targetable(target)) target = FindNearestTarget(client, enemyTeam, dist);
		// Threat override only matters here: in nearest mode the target already is the nearest.
		target = MaybeRetargetThreat(client, enemyTeam, target, dist);
	} else {
		target = FindNearestTarget(client, enemyTeam, dist);
		// Hysteresis: keep the current target during hold_ticks, and afterwards
		// unless the new one is clearly (retarget_margin) closer.
		int cur = m_iCurrentTarget[client];
		if (target != cur && targetable(cur)) {
			Vector cp;
			edict_t *ce = PEntityOfEntIndex(cur);
			IPlayerInfo *cpi = ce ? playerinfomanager->GetPlayerInfo(ce) : NULL;
			if (cpi) cp = cpi->GetAbsOrigin();
			if (perception) GetBelievedPos(client, cur, cp);
			float curDist = WpDist(cp, myPos);
			int age = tick - m_iTargetAcquiredTick[client];
			bool muchCloser = dist < curDist * (1.0f - ss_bot_retarget_margin.GetFloat());
			if (age < ss_bot_target_hold_ticks.GetInt() || !muchCloser) {
				target = cur;
				dist   = curDist;
			}
		}
	}

	if (target != m_iCurrentTarget[client])
		OnTargetChanged(client, target);

	// -------- Survivor: ammo-seeking behavior --------
	if (team == TEAM_SURVIVORS && ss_bot_ammo_enabled.GetInt()) {
		int bolts = GetBotBoltCount(client);
		int threshold = ss_bot_ammo_low_threshold.GetInt();

		float now = gpGlobals->realtime;
		// Drop the current pickup when it's gone, taken (hidden until respawn),
		// reached, unreachable for too long, or ammo is back up. A reached or
		// abandoned pickup is ignored for a while so the bot doesn't loop on it.
		int seek = m_iSeekingPickupEnt[client];
		if (seek != 0) {
			edict_t *pe = PEntityOfEntIndex(seek);
			bool gone    = !pe || pe->IsFree() || IsEntityHidden(pe);
			bool reached = WpDist(m_vSeekingPickupPos[client], myPos) < ss_bot_ammo_pickup_range.GetFloat();
			bool tooLong = now - m_flSeekStartTime[client] > 20.0f;
			if (gone || reached || tooLong || bolts > threshold * 3) {
				if (reached || tooLong) {
					IgnorePickup(client, seek, 30.0f);
				}
				Tel("{\"t\":%d,\"ev\":\"ammo_drop\",\"id\":%d,\"ent\":%d,\"why\":\"%s\",\"bolts\":%d}",
					tick, client, seek, gone ? "gone" : reached ? "reached" : tooLong ? "timeout" : "full", bolts);
				m_iSeekingPickupEnt[client] = 0;
			}
		}

		// Low ammo but no target pickup? Search for one.
		if (m_iSeekingPickupEnt[client] == 0 && bolts <= threshold) {
			Vector pickPos;
			int ent = FindNearestEntityByClassnamePrefix("item_ammo_",
				myPos, ss_bot_ammo_search_radius.GetFloat(), pickPos, client);
			if (ent > 0) {
				m_iSeekingPickupEnt[client] = ent;
				m_vSeekingPickupPos[client] = pickPos;
				m_flSeekStartTime[client]   = now;
				m_iRepathTick[client]       = 0;
				Tel("{\"t\":%d,\"ev\":\"ammo_seek\",\"id\":%d,\"ent\":%d,\"bolts\":%d,\"pos\":[%.0f,%.0f,%.0f]}",
					tick, client, ent, bolts, pickPos.x, pickPos.y, pickPos.z);
			}
		}

		// Actively seeking: walk the waypoint route to the pickup instead of fighting.
		if (m_iSeekingPickupEnt[client] != 0) {
			Vector dest = m_vSeekingPickupPos[client];
			Vector moveTo = dest;
			NavigateToward(client, team, myPos, dest, moveTo);
			float dx = 0.0f, dy = 0.0f;
			float speed = ss_bot_ammo_move_speed.GetFloat() * skillSpeed;
			if (FlatDir(myPos, moveTo, dx, dy))
				VectorToAngles(Vector(dx, dy, 0.0f), cmd.viewangles);

			// Still bolts left and an enemy in sight: shoot while running for ammo.
			edict_t *te = target ? PEntityOfEntIndex(target) : NULL;
			IPlayerInfo *tpi = te ? playerinfomanager->GetPlayerInfo(te) : NULL;
			if (tpi && bolts > 0) {
				Vector tp = tpi->GetAbsOrigin();
				float rd = WpDist(tp, myPos);
				bool seen = HasLineOfSight(client, target)
					&& (!perception || InViewCone(client, pi, myPos, tp));
				if (seen) {
					Vector eyes = myPos; eyes.z += 64.0f;
					Vector tgtEye = tp;  tgtEye.z += 48.0f;
					VectorToAngles(tgtEye - eyes, cmd.viewangles);
					ApplyAimNoise(client, cmd.viewangles);
					if (perception) {
						m_iLastSeenTick[client][target] = tick;
						m_vLastSeenPos[client][target]  = tp;
					}
					if (rd <= ss_bot_survivor_fire_range.GetFloat() && ReactionReady(client))
						cmd.buttons |= IN_ATTACK;
					m_Dbg[client].visible  = true;
					m_Dbg[client].believed = tp;
					m_Dbg[client].realDist = rd;
				}
			}

			SetMoveVec(cmd, dx * speed, dy * speed); // after aiming: movement is relative to the view
			m_Dbg[client].vx = dx * speed;
			m_Dbg[client].vy = dy * speed;
			if (dx || dy) { m_flMoveDirX[client] = dx; m_flMoveDirY[client] = dy; m_iMoveDirTick[client] = tick; }
			cmd.buttons |= IN_SPEED; // hurry
			m_flLastForwardmove[client] = cmd.forwardmove;
			m_flLastSidemove[client]    = cmd.sidemove;
			SendBotCmd(client, ctrl, cmd, BOTSTATE_AMMO);
			return;
		}
	}

	float vx = 0.0f, vy = 0.0f; // desired world-space move velocity

	if (target == 0) {
		// -------- Search: no enemy known --------
		if (perception && team == TEAM_SURVIVORS) {
			// Survivors hold their ground and sweep the view to spot attackers.
			cmd.viewangles.x = 0.0f;
			cmd.viewangles.y = ViewYaw(client, pi) + 3.0f;
			if (cmd.viewangles.y > 180.0f) cmd.viewangles.y -= 360.0f;
			m_bPathGoalValid[client]    = false;
			m_flLastForwardmove[client] = 0.0f;
			m_flLastSidemove[client]    = 0.0f;
			SendBotCmd(client, ctrl, cmd, BOTSTATE_HOLD);
			return;
		}
		Vector goal;
		bool haveGoal = false;
		if (perception) {
			if (ss_bot_waypoints_enabled.GetInt() && m_iWaypointCount > 0) {
				int w = m_iWanderWp[client];
				if (w < 0 || w >= m_iWaypointCount || tick >= m_iWanderUntilTick[client]
					|| WpDist(m_Waypoints[w], myPos) < ss_bot_waypoint_reach_distance.GetFloat()) {
					// Prefer a goal the graph can actually reach from here.
					bool reachable = false;
					// Suiciders get a hunch: search near the nearest Survivor, not anywhere.
					Vector hint;
					float hintR = ss_bot_search_hint_radius.GetFloat();
					bool haveHint = false;
					if (team == TEAM_SUICIDERS && hintR > 0.0f) {
						float d;
						int t = FindNearestEnemy(client, enemyTeam, d);
						edict_t *te = t ? PEntityOfEntIndex(t) : NULL;
						IPlayerInfo *tpi = te ? playerinfomanager->GetPlayerInfo(te) : NULL;
						if (tpi) { hint = tpi->GetAbsOrigin(); haveHint = true; }
					}
					for (int tries = 0; tries < 5 && !reachable; tries++) {
						w = -1;
						if (haveHint) { // random waypoint inside the hint circle (reservoir sample)
							int seen = 0;
							for (int i = 0; i < m_iWaypointCount; i++)
								if (WpDist(m_Waypoints[i], hint) < hintR && rand() % ++seen == 0) w = i;
						}
						if (w < 0) w = rand() % m_iWaypointCount;
						reachable = Waypoints_NextOnPath(myPos, m_Waypoints[w]) != -1;
					}
					Tel("{\"t\":%d,\"ev\":\"wander\",\"id\":%d,\"wp\":%d,\"reachable\":%d}",
						tick, client, w, reachable ? 1 : 0);
					m_iWanderWp[client]       = w;
					m_iWanderUntilTick[client] = tick + (int)(20.0f / TickInterval());
					m_iRepathTick[client]      = 0;
				}
				goal = m_Waypoints[w];
				haveGoal = true;
			} else {
				// No graph to search with: drift toward the nearest enemy so the
				// bot doesn't idle at spawn. It still won't aim or fire until it
				// actually sees someone.
				float d;
				int t = FindNearestEnemy(client, enemyTeam, d);
				edict_t *te = t ? PEntityOfEntIndex(t) : NULL;
				IPlayerInfo *tpi = te ? playerinfomanager->GetPlayerInfo(te) : NULL;
				if (tpi) { goal = tpi->GetAbsOrigin(); haveGoal = true; }
			}
		}
		if (!haveGoal) {
			m_bPathGoalValid[client] = false;
			SendBotCmd(client, ctrl, cmd, BOTSTATE_IDLE);
			return;
		}
		Vector moveTo = goal;
		NavigateToward(client, team, myPos, goal, moveTo);
		float dx, dy;
		if (FlatDir(myPos, moveTo, dx, dy)) {
			VectorToAngles(Vector(dx, dy, 0.0f), cmd.viewangles); // look where we walk
			float speed = (team == TEAM_SUICIDERS) ? ss_bot_suicider_speed.GetFloat()
			                                       : ss_bot_survivor_advance_speed.GetFloat();
			vx = dx * speed * skillSpeed;
			vy = dy * speed * skillSpeed;
		}
	} else {
		// -------- Combat --------
		edict_t *tgtEdict = PEntityOfEntIndex(target);
		IPlayerInfo *tgtPI = playerinfomanager->GetPlayerInfo(tgtEdict);
		if (!tgtPI) { SendBotCmd(client, ctrl, cmd, BOTSTATE_IDLE); return; }
		Vector realPos  = tgtPI->GetAbsOrigin();
		float  realDist = WpDist(realPos, myPos); // fire/detonate range: never at a memory
		// Seen = clear line of sight and (with perception) inside the view cone.
		bool visible = HasLineOfSight(client, target)
			&& (!perception || InViewCone(client, pi, myPos, realPos));
		Vector tgtPos = realPos;
		if (perception) {
			if (visible) {
				m_iLastSeenTick[client][target] = tick;
				m_vLastSeenPos[client][target]  = realPos;
			} else {
				GetBelievedPos(client, target, tgtPos);
				// At a stale last-known position and nobody's there: forget, search on.
				if (WpDist(tgtPos, myPos) < 100.0f && tick - m_iLastSeenTick[client][target] > 8) {
					// Stale for the whole team: drop every memory of that spot.
					for (int m = 1; m < MAX_SS_PLAYERS; m++)
						if (m == client || WpDist(m_vLastSeenPos[m][target], tgtPos) < 200.0f)
							m_iLastSeenTick[m][target] = kNeverSeen;
					Tel("{\"t\":%d,\"ev\":\"forget\",\"id\":%d,\"tgt\":%d,\"pos\":[%.0f,%.0f,%.0f]}",
						tick, client, target, tgtPos.x, tgtPos.y, tgtPos.z);
				}
			}
		}
		dist = WpDist(tgtPos, myPos);
		m_Dbg[client].visible  = visible;
		m_Dbg[client].believed = tgtPos;
		m_Dbg[client].realDist = realDist;

		// Waypoints only when the target is out of sight (or skip_los is off).
		Vector moveTarget = tgtPos;
		bool useWaypoint = false;
		if (ss_bot_waypoint_skip_los.GetInt() && visible) {
			m_iFollowingWaypoint[client] = -1;
			m_iRepathTick[client]        = 0; // re-plan as soon as LOS is lost
			m_bPathGoalValid[client]     = false;
		} else {
			useWaypoint = NavigateToward(client, team, myPos, tgtPos, moveTarget);
		}

		// Aim stays on the (believed) enemy position while we move.
		Vector myEyes = myPos;  myEyes.z += 64.0f;
		Vector tgtEye = tgtPos; tgtEye.z += 48.0f;
		VectorToAngles(tgtEye - myEyes, cmd.viewangles);
		ApplyAimNoise(client, cmd.viewangles);

		bool canFire = visible || !ss_bot_los_check.GetInt();
		float mdx, mdy, tdx, tdy;
		FlatDir(myPos, moveTarget, mdx, mdy);
		FlatDir(myPos, tgtPos, tdx, tdy);

		if (team == TEAM_SUICIDERS) {
			float speed = ss_bot_suicider_speed.GetFloat() * skillSpeed;
			vx = mdx * speed;
			vy = mdy * speed;
			m_bProgressIntent[client] = visible || !perception; // heading for the real target

			// Weave while closing in on a target that can shoot back.
			float zig = ss_bot_suicider_zigzag.GetFloat();
			if (zig > 0.0f && visible && !useWaypoint
				&& dist > ss_bot_suicider_detonate_range.GetFloat() * 1.5f) {
				int period = ss_bot_suicider_zigzag_ticks.GetInt();
				if (period < 10) period = 10;
				float phase = 2.0f * (float)M_PI * (float)((tick + m_iRouteSeed[client]) % period) / (float)period;
				float lat = zig * sinf(phase);
				vx += -mdy * lat;
				vy +=  mdx * lat;
			}

			if (ss_bot_suicider_sprint.GetInt()
				&& dist <= ss_bot_suicider_sprint_range.GetFloat())
				cmd.buttons |= IN_SPEED;

			// Once committed, keep the trigger held: releasing it (target switch,
			// a blocked view for a tick) aborts the detonation.
			float detRange = ss_bot_suicider_detonate_range.GetFloat();
			if (realDist > detRange * 2.0f) m_bDetonating[client] = false;
			if (!m_bDetonating[client] && realDist <= detRange && ReactionReady(client) && canFire) {
				m_bDetonating[client]    = true;
				m_iDetonateTick[client]  = tick;
				Tel("{\"t\":%d,\"ev\":\"detonate\",\"id\":%d,\"tgt\":%d,\"rd\":%.0f}", tick, client, target, realDist);
			}
			// The weapon fires on a fresh press and sometimes ignores one (seen in
			// telemetry: held 3s without going off, a new press fired at once).
			// So pulse it: released for 2 of every 32 ticks, starting released
			// in case the respawn nudge still holds the trigger.
			if (m_bDetonating[client] && ((tick - m_iDetonateTick[client]) & 31) >= 2)
				cmd.buttons |= IN_ATTACK;
		} else {
			if (useWaypoint) {
				// Target hidden: advance along the route to regain sight.
				float speed = ss_bot_survivor_advance_speed.GetFloat() * skillSpeed;
				vx = mdx * speed;
				vy = mdy * speed;
			} else if (dist <= ss_bot_survivor_backup_range.GetFloat()) {
				float speed = ss_bot_survivor_back_speed.GetFloat() * skillSpeed;
				int r = (ss_bot_survivor_retreat.GetInt() && ss_bot_waypoints_enabled.GetInt())
					? PickRetreatWaypoint(myPos, tgtPos) : -1;
				float rdx, rdy;
				if (r >= 0 && FlatDir(myPos, m_Waypoints[r], rdx, rdy)) {
					vx = rdx * speed;
					vy = rdy * speed;
				} else {
					vx = -tdx * speed;
					vy = -tdy * speed;
				}
			}

			// Dodge sideways while trading shots.
			float strafe = ss_bot_survivor_strafe_speed.GetFloat();
			if (strafe > 0.0f && visible && !useWaypoint) {
				if (tick >= m_iStrafeFlipTick[client]) {
					int lo = ss_bot_survivor_strafe_min_ticks.GetInt();
					int hi = ss_bot_survivor_strafe_max_ticks.GetInt();
					if (lo < 1) lo = 1;
					if (hi < lo) hi = lo;
					m_iStrafeDir[client]      = -m_iStrafeDir[client];
					m_iStrafeFlipTick[client] = tick + lo + rand() % (hi - lo + 1);
				}
				vx += -tdy * strafe * m_iStrafeDir[client];
				vy +=  tdx * strafe * m_iStrafeDir[client];
			}

			if (realDist <= ss_bot_survivor_fire_range.GetFloat()
				&& ReactionReady(client) && canFire)
				cmd.buttons |= IN_ATTACK;
		}
	}

	SetMoveVec(cmd, vx, vy);
	m_Dbg[client].vx = vx;
	m_Dbg[client].vy = vy;

	// Intended move direction feeds the prop push when the bot is blocked
	// (its view points at the enemy, not where it is going).
	float vlen = sqrtf(vx*vx + vy*vy);
	if (vlen > 1.0f) {
		m_flMoveDirX[client]  = vx / vlen;
		m_flMoveDirY[client]  = vy / vlen;
		m_iMoveDirTick[client] = tick;
	}

	// Hop knee-high obstacles in the direction we're actually moving.
	float speed2 = vx*vx + vy*vy;
	if (ss_bot_autojump.GetInt() && speed2 > 2500.0f && ((client + tick) & 7) == 0) {
		float len = sqrtf(speed2);
		if (ObstacleNeedsJump(myPos, vx / len, vy / len))
			cmd.buttons |= IN_JUMP;
	}

	// Remember intent for next-frame stuck detection.
	m_flLastForwardmove[client] = cmd.forwardmove;
	m_flLastSidemove[client]    = cmd.sidemove;

	SendBotCmd(client, ctrl, cmd, target ? BOTSTATE_COMBAT : BOTSTATE_SEARCH);
}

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
static bool GetCallerPosition(Vector &out)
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
static bool GetPlayerEyeAngles(int idx, QAngle &out)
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
	Msg("  ss_botpush_radius <N>                 Push sphere radius (default 75)\n");
	Msg("  ss_botpush_curb_boost <N>             Vertical hop when prop stuck (default 200)\n");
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
	Msg("  ss_bot_survivor_strafe_speed <N>      Sideways dodge speed (0 = off)\n");
	Msg("  ss_bot_survivor_retreat 0|1           Retreat along waypoints when threatened\n");
	Msg("  ss_bot_autojump 0|1                   Jump knee-high obstacles\n");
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

//======================================================================
// VPhysics push
//
// SS's server.dll never calls PerformObstaclePushaway, so bots can't shove
// props by walking into them. We do it ourselves: every ~0.067s each fake
// client adds velocity to the IPhysicsObject of every pushable prop in a
// cone in front of it (360 deg if the bot is stuck).
//
// The IPhysicsObject* lives in CBaseEntity::m_pPhysicsObject. Only SourceMod
// knows that datamap offset, so ss_botpush.smx hands it over once per map via
// ss_bot_push_physoffset; we then read the pointer from entity memory
// ourselves. No pointer ever travels through the console.
//======================================================================

ConVar ss_botpush_enabled     ("ss_botpush_enabled",       "1",    0, "Master switch for bot prop pushing.");
ConVar ss_botpush_force       ("ss_botpush_force",         "5000", 0, "Force magnitude per push tick (only if ss_botpush_use_force=1).");
ConVar ss_botpush_vel_per_tick("ss_botpush_vel_per_tick",  "80",   0, "Velocity (u/s) added to each prop in the cone, per push tick.");
ConVar ss_botpush_radius      ("ss_botpush_radius",        "75",   0, "Sphere radius around the bot in which props get pushed.");
ConVar ss_botpush_height_off  ("ss_botpush_height_off",    "24",   0, "Vertical offset added to bot origin for the distance check (chest, not feet).");
ConVar ss_botpush_min_bot_speed("ss_botpush_min_bot_speed","20",   0, "Below this speed (u/s) the push direction comes from the bot's view instead of its motion.");
ConVar ss_botpush_cone_dot    ("ss_botpush_cone_dot",      "0.0",  0, "Cone aperture: 0.0 = 180 deg, 0.5 = 120 deg, 0.7 = 90 deg. Stuck bots push 360 deg.");
ConVar ss_botpush_vertical    ("ss_botpush_vertical",      "0",    0, "Constant upward velocity added to every push.");
ConVar ss_botpush_use_force   ("ss_botpush_use_force",     "0",    0, "0 = AddVelocity (works in SS). 1 = ApplyForceCenter (sleeping props ignore it).");
ConVar ss_botpush_max_per_bot ("ss_botpush_max_per_bot",   "8",    0, "Max props one bot pushes per push tick.");
ConVar ss_botpush_debug       ("ss_botpush_debug",         "0",    0, "Log every push.");
ConVar ss_botpush_stuck_ticks ("ss_botpush_stuck_ticks",   "10",   0, "Push ticks of barely moving before the bot pushes 360 deg (10 ~= 0.67s).");
ConVar ss_botpush_stuck_min   ("ss_botpush_stuck_min",     "20",   0, "A bot moving slower than this (u/s) counts as barely moving.");
ConVar ss_botpush_curb_ticks  ("ss_botpush_curb_ticks",    "5",    0, "A pushed prop that hasn't moved for this many push ticks gets a one-shot upward boost.");
ConVar ss_botpush_curb_boost  ("ss_botpush_curb_boost",    "200",  0, "Upward velocity (u/s) for a prop stuck on a curb. 0 = off.");

static const float kPushIntervalSec = 0.0667f;

static bool IsPushablePropClass(const char *cls)
{
	if (!cls) return false;
	return !strncmp(cls, "prop_physics", 12) || !strncmp(cls, "prop_dynamic", 12)
		|| !strcmp(cls, "func_physbox") || !strcmp(cls, "func_physbox_multiplayer")
		|| !strcmp(cls, "func_breakable");
}

static bool IsPointerPlausible(uintptr_t p)
{
	if (p < 0x00010000) return false; // NULL page
	if (p & 3) return false;          // 4-byte aligned
	return p != (uintptr_t)-1;
}

// vphysics goes off the rails for good ("Infinite angles/origin") on NaN/Inf
// or absurd values, so those never reach it.
static inline bool IsFiniteVec(float x, float y, float z)
{
	if (x != x || y != y || z != z) return false;
	const float MAX = 1.0e8f;
	return x < MAX && x > -MAX && y < MAX && y > -MAX && z < MAX && z > -MAX;
}

IPhysicsObject *SSBotsPlugin::GetPhysicsObject(int ent)
{
	if (m_iPhysObjOffset <= 0) return NULL;
	edict_t *e = PEntityOfEntIndex(ent);
	if (!e || e->IsFree()) return NULL;
	IServerUnknown *iu = e->GetUnknown();
	CBaseEntity *base = iu ? iu->GetBaseEntity() : NULL;
	if (!base) return NULL;
	uintptr_t p = *(uintptr_t *)((char *)base + m_iPhysObjOffset);
	return IsPointerPlausible(p) ? (IPhysicsObject *)p : NULL;
}

void SSBotsPlugin::RebuildPushPropCache()
{
	m_iPushPropCount = 0;
	int maxEnts = gpGlobals->maxEntities;
	if (maxEnts > MAX_PUSH_TRACK) maxEnts = MAX_PUSH_TRACK;
	for (int ent = gpGlobals->maxClients + 1; ent < maxEnts; ent++) {
		edict_t *e = PEntityOfEntIndex(ent);
		if (!e || e->IsFree() || !IsPushablePropClass(e->GetClassName())) continue;
		if (!GetPhysicsObject(ent)) continue;
		m_iPushProps[m_iPushPropCount++] = ent;
	}
}

// One-shot upward boost for a prop that is pushed but not moving (wedged on a curb).
float SSBotsPlugin::PropCurbBoost(int ent, const Vector &pos)
{
	float boost = ss_botpush_curb_boost.GetFloat();
	if (boost <= 0.0f) return 0.0f;
	// Index not seen recently -> may have been reused by another entity.
	if (m_iPushTickCount - m_iPushPropLastSeen[ent] > 30) m_iPushPropStuckTicks[ent] = 0;
	float displ = WpDist(pos, m_vPushPropLastPos[ent]);
	m_vPushPropLastPos[ent]  = pos;
	m_iPushPropLastSeen[ent] = m_iPushTickCount;
	m_iPushPropStuckTicks[ent] = (displ < 0.5f) ? m_iPushPropStuckTicks[ent] + 1 : 0;
	if (m_iPushPropStuckTicks[ent] < ss_botpush_curb_ticks.GetInt()) return 0.0f;
	m_iPushPropStuckTicks[ent] = 0;
	return boost;
}

void SSBotsPlugin::PushTick()
{
	if (!ss_botpush_enabled.GetInt() || m_iPhysObjOffset <= 0) return;
	int every = (int)(kPushIntervalSec / TickInterval() + 0.5f);
	if (every < 1) every = 1;
	if (gpGlobals->tickcount % every) return;
	float dt = every * TickInterval();

	m_iPushTickCount++;
	if (m_iPushTickCount - m_iPushPropCacheTick >= 15) { // ~1s
		RebuildPushPropCache();
		m_iPushPropCacheTick = m_iPushTickCount;
	}

	float radius    = ss_botpush_radius.GetFloat();
	float radSq     = radius * radius;
	float heightOff = ss_botpush_height_off.GetFloat();
	float minSpeed  = ss_botpush_min_bot_speed.GetFloat();
	bool  useForce  = ss_botpush_use_force.GetInt() != 0;
	float magnitude = useForce ? ss_botpush_force.GetFloat() : ss_botpush_vel_per_tick.GetFloat();
	float vertical  = ss_botpush_vertical.GetFloat();
	int   maxPerBot = ss_botpush_max_per_bot.GetInt();
	bool  debug     = ss_botpush_debug.GetInt() != 0;

	for (int c = 1; c < MAX_SS_PLAYERS && c <= gpGlobals->maxClients; c++) {
		edict_t *be = PEntityOfEntIndex(c);
		if (!be || be->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(be);
		if (!pi || !pi->IsFakeClient() || PlayerDead(pi)) continue;

		Vector botPos = pi->GetAbsOrigin();
		botPos.z += heightOff;
		float mdx = botPos.x - m_vPushBotLastPos[c].x;
		float mdy = botPos.y - m_vPushBotLastPos[c].y;
		float moved = sqrtf(mdx*mdx + mdy*mdy);
		m_vPushBotLastPos[c] = botPos;
		m_iPushBotStuckTicks[c] = (moved < ss_botpush_stuck_min.GetFloat() * dt)
			? m_iPushBotStuckTicks[c] + 1 : 0;
		bool stuck = m_iPushBotStuckTicks[c] >= ss_botpush_stuck_ticks.GetInt();

		// Push along the bot's motion. If it barely moves (blocked): along
		// where our AI wants it to go, else where it looks. Jumps > 200u are
		// respawns/teleports, not motion.
		float dirX, dirY;
		if (moved / dt >= minSpeed && moved > 0.01f && moved < 200.0f) {
			dirX = mdx / moved; dirY = mdy / moved;
		} else if (m_bIsOurBot[c] && gpGlobals->tickcount - m_iMoveDirTick[c] <= 40) {
			dirX = m_flMoveDirX[c]; dirY = m_flMoveDirY[c];
		} else {
			QAngle ang;
			if (!GetPlayerEyeAngles(c, ang)) ang = pi->GetAbsAngles();
			float yaw = ang.y * (float)M_PI / 180.0f;
			dirX = cosf(yaw); dirY = sinf(yaw);
		}
		float cone = stuck ? -1.0f : ss_botpush_cone_dot.GetFloat();

		int pushed = 0;
		for (int p = 0; p < m_iPushPropCount && pushed < maxPerBot; p++) {
			int ent = m_iPushProps[p];
			edict_t *pe = PEntityOfEntIndex(ent);
			if (!pe || pe->IsFree() || !IsPushablePropClass(pe->GetClassName())) continue;
			ICollideable *coll = pe->GetCollideable();
			if (!coll) continue;
			Vector propPos = coll->GetCollisionOrigin();

			float tx = propPos.x - botPos.x, ty = propPos.y - botPos.y;
			float distSq = tx*tx + ty*ty;
			if (distSq > radSq || distSq < 0.01f) continue;
			float dist = sqrtf(distSq);
			float dot = (tx*dirX + ty*dirY) / dist;
			if (dot < cone) continue;

			IPhysicsObject *phys = GetPhysicsObject(ent);
			if (!phys) continue;

			// Stuck: push radially away from the bot to break wedges.
			float px = stuck ? tx / dist * magnitude : dirX * magnitude;
			float py = stuck ? ty / dist * magnitude : dirY * magnitude;
			float curb = PropCurbBoost(ent, propPos);
			float pz = vertical + curb;
			if (!IsFiniteVec(px, py, pz)) continue;

			Vector v(px, py, pz);
			phys->Wake();
			if (useForce) phys->ApplyForceCenter(v);
			else          phys->AddVelocity(&v, NULL);
			pushed++;
			if (c < MAX_SS_PLAYERS) m_Dbg[c].pushes++;
			m_iPushCount++;

			if (debug) {
				Msg("[ss_botpush] bot=%s%s -> ent=%d cls=%s dist=%.0f dot=%.2f %s=(%.0f,%.0f,%.0f)%s\n",
					pi->GetName() ? pi->GetName() : "?", stuck ? "[STUCK]" : "",
					ent, pe->GetClassName(), dist, dot, useForce ? "force" : "addvel",
					px, py, pz, curb > 0.0f ? " [CURB-HOP]" : "");
			}
		}
	}
}

CON_COMMAND(ss_bot_push_physoffset,
	"Internal: ss_botpush.smx reports the m_pPhysicsObject datamap offset. Arg: <offset>")
{
	if (args.ArgC() < 2) return;
	int off = atoi(args.Arg(1));
	// A CBaseEntity field: 4-byte aligned and well inside the object.
	if (off <= 0 || off >= 0x4000 || (off & 3)) {
		Msg("[ss_botpush] rejected m_pPhysicsObject offset %d\n", off);
		return;
	}
	if (off != g_SSBotsPlugin.m_iPhysObjOffset)
		META_LOG(g_PLAPI, "[ss_bots] m_pPhysicsObject offset = %d", off);
	g_SSBotsPlugin.m_iPhysObjOffset = off;
	g_SSBotsPlugin.m_iPushPropCacheTick = g_SSBotsPlugin.m_iPushTickCount - 15; // rebuild now
}

CON_COMMAND(ss_botpush_status, "Show bot prop-push status and settings")
{
	Msg("[ss_botpush] enabled=%d offset=%d (%s) mode=%s vel_per_tick=%.0f force=%.0f radius=%.0f "
		"cone_dot=%.2f stuck_ticks=%d curb_boost=%.0f props_cached=%d pushes=%d\n",
		ss_botpush_enabled.GetInt(), g_SSBotsPlugin.m_iPhysObjOffset,
		g_SSBotsPlugin.m_iPhysObjOffset > 0 ? "ok" : "MISSING - is ss_botpush.smx loaded?",
		ss_botpush_use_force.GetInt() ? "force" : "velocity",
		ss_botpush_vel_per_tick.GetFloat(), ss_botpush_force.GetFloat(), ss_botpush_radius.GetFloat(),
		ss_botpush_cone_dot.GetFloat(), ss_botpush_stuck_ticks.GetInt(), ss_botpush_curb_boost.GetFloat(),
		g_SSBotsPlugin.m_iPushPropCount, g_SSBotsPlugin.m_iPushCount);
}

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

//======================================================================
// Plugin info strings
//======================================================================

const char *SSBotsPlugin::GetAuthor()      { return "ss_bots"; }
const char *SSBotsPlugin::GetName()        { return "Suicide Survival Bots (MM)"; }
const char *SSBotsPlugin::GetDescription() { return "Autonomous bots for Suicide Survival"; }
const char *SSBotsPlugin::GetURL()         { return ""; }
const char *SSBotsPlugin::GetLicense()     { return "Public Domain"; }
const char *SSBotsPlugin::GetVersion()     { return "2.2.0"; }
const char *SSBotsPlugin::GetDate()        { return __DATE__; }
const char *SSBotsPlugin::GetLogTag()      { return "SSBOTS"; }
