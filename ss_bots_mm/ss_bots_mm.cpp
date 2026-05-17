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
#include <server_class.h>
#include <dt_send.h>
#include <engine/IEngineTrace.h>
#include <engine/IVDebugOverlay.h>
#include <bspflags.h>
// We don't know whether SS's vphysics.dll uses V30 or V32 layout, so we
// include BOTH and let the operator pick at runtime via ss_bot_push_iface
// (0 = V32, 1 = V30). A diagnostic command (ss_bot_push_diag) reads Mass
// and IsAsleep through both interfaces; the one returning sensible values
// is the correct layout to use.
#include <vphysics_interface.h>
#include <vphysics_interfaceV30.h>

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
ConVar ss_bot_suicider_detonate_range("ss_bot_suicider_detonate_range", "220", 0,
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
ConVar ss_bot_stuck_fail_threshold("ss_bot_stuck_fail_threshold", "8", 0,
	"Consecutive failed movement checks before entering recovery.");
ConVar ss_bot_stuck_pushable_multiplier("ss_bot_stuck_pushable_multiplier", "3", 0,
	"When forward trace hits an entity (movable prop), multiply the fail threshold by this. Lets bots push for longer before giving up.");
ConVar ss_bot_stuck_recovery_ticks("ss_bot_stuck_recovery_ticks", "30", 0,
	"Number of ticks spent in stuck-recovery (30 ~= 0.45s).");
ConVar ss_bot_push_jump_fail_count("ss_bot_push_jump_fail_count", "3", 0,
	"At this many consecutive stuck-fails, start adding IN_JUMP + IN_USE to try pushing/mantling obstacles.");
ConVar ss_bot_stuck_debug("ss_bot_stuck_debug", "0", 0,
	"Log diagnostic info when a bot enters stuck recovery.");
ConVar ss_bot_stuck_progress_min("ss_bot_stuck_progress_min", "8.0", 0,
	"Minimum progress (u) toward current target between checks; less = stuck.");
ConVar ss_bot_stuck_push_nudge("ss_bot_stuck_push_nudge", "10.0", 0,
	"During recovery against a pushable prop, teleport the bot this many units/tick forward so the engine's collision resolver shoves the prop aside.");

// Push-assist code is retained for experimentation but disabled by default:
// extensive testing showed Suicide Survival's server.dll does NOT call
// PerformObstaclePushaway() and direct velocity writes to either the bot
// or the prop do not transfer to vphysics. Use waypoints to route bots
// around obstacles instead.
ConVar ss_bot_push_assist("ss_bot_push_assist", "0", 0,
	"(EXPERIMENTAL; OFF by default) Push-assist via velocity write. Does not actually push props in SS.");
ConVar ss_bot_push_assist_step("ss_bot_push_assist_step", "1.5", 0,
	"(unused while push_assist=0)");
ConVar ss_bot_push_assist_range("ss_bot_push_assist_range", "40.0", 0,
	"Forward trace distance (u) for detecting a pushable entity directly ahead.");
ConVar ss_bot_push_assist_min_forwardmove("ss_bot_push_assist_min_forwardmove", "50.0", 0,
	"Bot must have at least this much forwardmove intent before push-assist activates.");
ConVar ss_bot_push_maxspeed_boost("ss_bot_push_maxspeed_boost", "0", 0,
	"(unused while push_assist=0)");
ConVar ss_bot_push_velocity_boost("ss_bot_push_velocity_boost", "0", 0,
	"(unused while push_assist=0)");
ConVar ss_bot_push_debug("ss_bot_push_debug", "0", 0,
	"Log a line every tick that push-assist fires.");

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
ConVar ss_bot_ammo_pickup_range("ss_bot_ammo_pickup_range", "80", 0,
	"Distance within which we consider a pickup 'reached' / touched.");
ConVar ss_bot_ammo_move_speed("ss_bot_ammo_move_speed", "320", 0,
	"Movement speed toward an ammo pickup (u/s).");

// ConVars: waypoint system
ConVar ss_bot_waypoints_enabled("ss_bot_waypoints_enabled", "0", 0,
	"Use waypoints for navigation (when target not directly reachable).");
ConVar ss_bot_waypoint_reach_distance("ss_bot_waypoint_reach_distance", "80", 0,
	"Distance at which a waypoint is considered reached.");
ConVar ss_bot_waypoint_bias("ss_bot_waypoint_bias", "1.5", 0,
	"Scoring multiplier for waypoint-to-target distance when picking next WP.");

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

	// Init state
	for (int i = 0; i < MAX_SS_PLAYERS; i++) {
		m_bIsOurBot[i]              = false;
		m_iDeadTicks[i]             = 0;
		m_iSeekingPickupEnt[i]      = 0;
		m_iFollowingWaypoint[i]     = -1;
		m_vSeekingPickupPos[i].Init();
		m_iCurrentTarget[i]         = 0;
		m_iTargetAcquiredTick[i]    = 0;
		m_flAimErrorPitch[i]        = 0.0f;
		m_flAimErrorYaw[i]          = 0.0f;
		m_vLastPos[i].Init();
		m_iStuckCheckTickBase[i]    = 0;
		m_iStuckFailCount[i]        = 0;
		m_iStuckRecoveryTicks[i]    = 0;
		m_iStuckStrafeDir[i]        = 1;
		m_flLastDistToTarget[i]     = -1.0f;
		m_bStuckAgainstPushable[i]  = false;
		m_flLastForwardmove[i]      = 0.0f;
		m_flLastSidemove[i]         = 0.0f;
		m_flStuckPushDirX[i]        = 1.0f;
		m_flStuckPushDirY[i]        = 0.0f;
	}
	m_iBotSerial           = 0;
	m_bAIEnabled           = true;
	m_iQuotaNextCheckTick  = 0;
	m_bWaypointTraceActive = false;
	m_bWaypointsVisible    = false;
	m_iDebugDrawNextTick   = 0;
	m_vLastTracedPos.Init();
	m_bTrailsEnabled       = false;
	for (int i = 0; i < MAX_SS_PLAYERS; i++) {
		m_iTrailIdx[i]   = 0;
		m_iTrailCount[i] = 0;
	}

	srand((unsigned int)time(NULL));

	m_iAmmoArrayOffset    = INVALID_OFFSET;
	m_iActiveWeaponOffset = INVALID_OFFSET;
	m_iClip1Offset        = INVALID_OFFSET;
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
	ConVar_Unregister();
	return true;
}

bool SSBotsPlugin::Pause(char *error, size_t maxlen)   { return true; }
bool SSBotsPlugin::Unpause(char *error, size_t maxlen) { return true; }
void SSBotsPlugin::AllPluginsLoaded() {}
void SSBotsPlugin::OnVSPListening(IServerPluginCallbacks *iface) { vsp_callbacks = iface; }

void SSBotsPlugin::Hook_ServerActivate(edict_t *pEdictList, int edictCount, int clientMax)
{
	for (int i = 0; i < MAX_SS_PLAYERS; i++) {
		m_bIsOurBot[i]           = false;
		m_iDeadTicks[i]          = 0;
		m_iSeekingPickupEnt[i]   = 0;
		m_iFollowingWaypoint[i]  = -1;
		m_vSeekingPickupPos[i].Init();
		m_iCurrentTarget[i]      = 0;
		m_iTargetAcquiredTick[i] = 0;
		m_flAimErrorPitch[i]     = 0.0f;
		m_flAimErrorYaw[i]       = 0.0f;
		m_vLastPos[i].Init();
		m_iStuckCheckTickBase[i] = 0;
		m_iStuckFailCount[i]     = 0;
		m_iStuckRecoveryTicks[i] = 0;
	}
	m_iQuotaNextCheckTick = 0;
	DiscoverOffsets();
}

bool SSBotsPlugin::Hook_LevelInit(const char *pMapName, char const *pMapEntities,
	char const *pOldLevel, char const *pLandmarkName, bool loadGame, bool background)
{
	META_LOG(g_PLAPI, "[ss_bots] level init: %s", pMapName ? pMapName : "?");
	if (pMapName && *pMapName) {
		strncpy(m_szLoadedMap, pMapName, sizeof(m_szLoadedMap) - 1);
		m_szLoadedMap[sizeof(m_szLoadedMap) - 1] = '\0';
		Waypoints_LoadForMap(pMapName);
	}
	RETURN_META_VALUE(MRES_IGNORED, true);
}

void SSBotsPlugin::Hook_LevelShutdown(void)
{
	for (int i = 0; i < MAX_SS_PLAYERS; i++) {
		m_bIsOurBot[i]           = false;
		m_iDeadTicks[i]          = 0;
		m_iSeekingPickupEnt[i]   = 0;
		m_iFollowingWaypoint[i]  = -1;
		m_iCurrentTarget[i]      = 0;
		m_iStuckRecoveryTicks[i] = 0;
		m_iStuckFailCount[i]     = 0;
	}
}

void SSBotsPlugin::Hook_ClientDisconnect(edict_t *pEntity)
{
	int idx = IndexOfEdict(pEntity);
	if (idx >= 0 && idx < MAX_SS_PLAYERS) {
		m_bIsOurBot[idx]           = false;
		m_iDeadTicks[idx]          = 0;
		m_iSeekingPickupEnt[idx]   = 0;
		m_iFollowingWaypoint[idx]  = -1;
		m_iCurrentTarget[idx]      = 0;
		m_iStuckRecoveryTicks[idx] = 0;
		m_iStuckFailCount[idx]     = 0;
	}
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
	if (!myPI || myPI->IsDead()) { outDist = 0.0f; return 0; }
	Vector myPos = myPI->GetAbsOrigin();

	int best = 0;
	float bestDist2 = 1.0e18f;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (i == client) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || pi->IsDead()) continue;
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
int SSBotsPlugin::FindNearestEntityByClassnamePrefix(const char *prefix,
	const Vector &pos, float maxDist, Vector &outPos)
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

// Returns total XBow bolts the bot has (reserve + loaded clip).
// Falls back to 0 if offsets not discovered.
int SSBotsPlugin::GetBotBoltCount(int client)
{
	if (m_iAmmoArrayOffset == INVALID_OFFSET) return 999; // unknown -> never seek
	edict_t *e = PEntityOfEntIndex(client);
	if (!e || e->IsFree()) return 999;
	CBaseEntity *ent = e->GetUnknown() ? e->GetUnknown()->GetBaseEntity() : NULL;
	if (!ent) return 999;

	// m_iAmmo is an int[MAX_AMMO_TYPES] in CBasePlayer. We don't know which
	// index is XBowBolt for this mod, so sum the whole array. For a Survivor
	// whose only weapon is the bolt launcher this is effectively bolt count.
	int total = 0;
	int *ammo = (int *)((char *)ent + m_iAmmoArrayOffset);
	for (int i = 0; i < 32; i++) {
		if (ammo[i] > 0 && ammo[i] < 1000) // sanity cap (avoid reading garbage)
			total += ammo[i];
	}

	// Plus currently-loaded clip if we can find the active weapon.
	if (m_iActiveWeaponOffset != INVALID_OFFSET && m_iClip1Offset != INVALID_OFFSET) {
		// m_hActiveWeapon is a CHandle<> — 4 bytes, low 11 bits entindex.
		unsigned int *phandle = (unsigned int *)((char *)ent + m_iActiveWeaponOffset);
		int weaponIdx = (int)(*phandle & ((1 << 11) - 1));
		if (weaponIdx > 0 && weaponIdx < MAX_EDICTS) {
			edict_t *we = PEntityOfEntIndex(weaponIdx);
			if (we && !we->IsFree()) {
				CBaseEntity *wep = we->GetUnknown() ? we->GetUnknown()->GetBaseEntity() : NULL;
				if (wep) {
					int clip = *(int *)((char *)wep + m_iClip1Offset);
					if (clip >= 0 && clip < 1000) total += clip;
				}
			}
		}
	}
	return total;
}

//======================================================================
// Waypoint system
//======================================================================

void SSBotsPlugin::Waypoints_Clear()
{
	m_iWaypointCount = 0;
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
	return idx;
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
	m_bIsOurBot[idx]           = true;
	m_iDeadTicks[idx]          = 0;
	m_iSeekingPickupEnt[idx]   = 0;
	m_iFollowingWaypoint[idx]  = -1;
	m_iCurrentTarget[idx]      = 0;
	m_iStuckFailCount[idx]     = 0;
	m_iStuckRecoveryTicks[idx] = 0;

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
		bool dead = pi->IsDead();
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
	if (!simulating) return;
	if (!botmanager || !playerinfomanager) return;

	// Quota check runs even when AI is off (we still auto-add dummy bots).
	if (gpGlobals->tickcount >= m_iQuotaNextCheckTick) {
		CheckQuota();
		float sec = ss_bot_quota_check_seconds.GetFloat();
		if (sec < 0.5f) sec = 0.5f;
		m_iQuotaNextCheckTick = gpGlobals->tickcount + (int)(sec * 66.0f);
	}

	// Waypoint tracing / visualization — run independently of AI.
	UpdateWaypointTrace();
	SampleBotTrails();

	// Shared throttled redraw for waypoints + bot trails.
	if (gpGlobals->tickcount >= m_iDebugDrawNextTick) {
		DebugDrawWaypoints();
		DebugDrawBotTrails();
		m_iDebugDrawNextTick = gpGlobals->tickcount + 13; // ~0.2s
	}

	if (!m_bAIEnabled) return;

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (!m_bIsOurBot[i]) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi) continue;
		if (pi->IsDead()) {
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
		ctrl->RunPlayerMove(&ucmd);
	}
}

//======================================================================
// AI core: aim + movement + behavior
//======================================================================

// Returns a float in [-1, 1].
static inline float RandSigned() {
	return (rand() / (float)RAND_MAX) * 2.0f - 1.0f;
}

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
	if (!myPI || myPI->IsDead()) { outDist = 0.0f; return 0; }
	int myTeam = myPI->GetTeamIndex();
	Vector myPos = myPI->GetAbsOrigin();

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || pi->IsDead()) continue;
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
	m_iCurrentTarget[client]      = newTarget;
	m_iTargetAcquiredTick[client] = gpGlobals->tickcount;
	// Sample a fresh aim error offset for this target (persists until target changes).
	float err = ss_bot_aim_error_deg.GetFloat();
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
	return age >= ss_bot_reaction_ticks.GetInt();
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

		// During recovery, apply same velocity-boost approach as push-assist
		// (no SetAbsOrigin — that would clip through nearby non-pushable
		// trees / walls). Direction: toward current target if we have one,
		// otherwise the direction we last detected a pushable in.
		if (m_bStuckAgainstPushable[client]) {
			float dirX = m_flStuckPushDirX[client];
			float dirY = m_flStuckPushDirY[client];
			int target = m_iCurrentTarget[client];
			if (target > 0 && target < MAX_SS_PLAYERS) {
				edict_t *te = PEntityOfEntIndex(target);
				if (te && !te->IsFree()) {
					IPlayerInfo *tpi = playerinfomanager->GetPlayerInfo(te);
					if (tpi) {
						Vector tp = tpi->GetAbsOrigin();
						Vector mp = pi->GetAbsOrigin();
						float dx = tp.x - mp.x;
						float dy = tp.y - mp.y;
						float len = sqrtf(dx*dx + dy*dy);
						if (len > 1.0f) { dirX = dx / len; dirY = dy / len; }
					}
				}
			}
			IServerUnknown *iu = e->GetUnknown();
			void *baseEnt = iu ? (void *)iu->GetBaseEntity() : NULL;
			if (baseEnt && m_iMaxspeedOffset != INVALID_OFFSET) {
				float boost = ss_bot_push_maxspeed_boost.GetFloat();
				if (boost > 0.0f)
					*(float *)((char *)baseEnt + m_iMaxspeedOffset) = boost;
			}
			if (baseEnt && m_iVelXOffset != INVALID_OFFSET && m_iVelYOffset != INVALID_OFFSET) {
				float vboost = ss_bot_push_velocity_boost.GetFloat();
				if (vboost > 0.0f) {
					*(float *)((char *)baseEnt + m_iVelXOffset) = dirX * vboost;
					*(float *)((char *)baseEnt + m_iVelYOffset) = dirY * vboost;
				}
			}
		}

		if (m_iStuckRecoveryTicks[client] == 0) {
			m_iStuckFailCount[client]       = 0;
			m_bStuckAgainstPushable[client] = false;
		}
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
	bool progressFail = false;
	float progress = 0.0f;
	int curTarget = m_iCurrentTarget[client];
	if (curTarget > 0 && curTarget < MAX_SS_PLAYERS) {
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
						m_flStuckPushDirX[client] = fwd.x;
						m_flStuckPushDirY[client] = fwd.y;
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

	if (fail) {
		m_iStuckFailCount[client]++;
		if (m_iStuckFailCount[client] >= threshold) {
			m_iStuckRecoveryTicks[client]   = ss_bot_stuck_recovery_ticks.GetInt();
			m_iStuckStrafeDir[client]       = (rand() & 1) ? 1 : -1;
			m_bStuckAgainstPushable[client] = hitPushable;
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
	int nearest = FindNearestEnemy(client, enemyTeam, nearestDist);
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
		if (!pi || pi->IsDead()) continue;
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

	// Find the first live non-bot player — we trace their path.
	Vector curPos;
	bool gotHuman = false;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi) continue;
		if (pi->IsFakeClient()) continue;
		if (pi->IsDead()) continue;
		curPos = pi->GetAbsOrigin();
		gotHuman = true;
		break;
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
	if (!stricmp(level, "easy")) {
		ss_bot_aim_error_deg.SetValue(4.0f);
		ss_bot_aim_converge_ticks.SetValue(45);
		ss_bot_reaction_ticks.SetValue(30);
		ss_bot_survivor_fire_range.SetValue(1200);
		ss_bot_suicider_detonate_range.SetValue(190);
		ss_bot_suicider_speed.SetValue(260);
		ss_bot_suicider_sprint_range.SetValue(500);
		Msg("[SS Bots] difficulty = EASY\n");
	} else if (!stricmp(level, "medium")) {
		ss_bot_aim_error_deg.SetValue(2.0f);
		ss_bot_aim_converge_ticks.SetValue(30);
		ss_bot_reaction_ticks.SetValue(15);
		ss_bot_survivor_fire_range.SetValue(2000);
		ss_bot_suicider_detonate_range.SetValue(220);
		ss_bot_suicider_speed.SetValue(320);
		ss_bot_suicider_sprint_range.SetValue(900);
		Msg("[SS Bots] difficulty = MEDIUM\n");
	} else if (!stricmp(level, "hard")) {
		ss_bot_aim_error_deg.SetValue(0.5f);
		ss_bot_aim_converge_ticks.SetValue(15);
		ss_bot_reaction_ticks.SetValue(5);
		ss_bot_survivor_fire_range.SetValue(2500);
		ss_bot_suicider_detonate_range.SetValue(250);
		ss_bot_suicider_speed.SetValue(340);
		ss_bot_suicider_sprint_range.SetValue(1400);
		Msg("[SS Bots] difficulty = HARD\n");
	} else {
		Msg("[SS Bots] Unknown difficulty '%s'. Use easy|medium|hard.\n", level);
	}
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

	CBotCmd cmd;
	cmd.Reset();

	// Stuck detection applies to all bots. HandleStuck internally gates
	// fail-counting by the bot's movement intent (last frame's forwardmove/
	// sidemove), so a Survivor deliberately holding ground won't false-
	// positive.
	if (HandleStuck(client, cmd)) {
		ctrl->RunPlayerMove(&cmd);
		return;
	}

	float dist = 0.0f;
	int target;
	if (team == TEAM_SUICIDERS && ss_bot_target_assign.GetInt())
		target = FindAssignedEnemy(client, enemyTeam, dist);
	else
		target = FindNearestEnemy(client, enemyTeam, dist);

	// Dynamic retarget: if a non-selected enemy is within threat range,
	// switch to them (with hold-time hysteresis so we don't thrash).
	target = MaybeRetargetThreat(client, enemyTeam, target, dist);

	if (target != m_iCurrentTarget[client])
		OnTargetChanged(client, target);

	Vector myPos = pi->GetAbsOrigin();

	// -------- Survivor: ammo-seeking behavior --------
	if (team == TEAM_SURVIVORS && ss_bot_ammo_enabled.GetInt()) {
		int bolts = GetBotBoltCount(client);
		int threshold = ss_bot_ammo_low_threshold.GetInt();

		// Pick up current seek-pickup if in reach, or drop seek if ammo is full.
		if (m_iSeekingPickupEnt[client] != 0) {
			float dx = m_vSeekingPickupPos[client].x - myPos.x;
			float dy = m_vSeekingPickupPos[client].y - myPos.y;
			float dz = m_vSeekingPickupPos[client].z - myPos.z;
			float d = sqrtf(dx*dx + dy*dy + dz*dz);
			edict_t *pe = PEntityOfEntIndex(m_iSeekingPickupEnt[client]);
			bool stillThere = (pe && !pe->IsFree());
			if (!stillThere || d < ss_bot_ammo_pickup_range.GetFloat()
				|| bolts > threshold * 3) {
				m_iSeekingPickupEnt[client] = 0;
			}
		}

		// Low ammo but no target pickup? Search for one.
		if (m_iSeekingPickupEnt[client] == 0 && bolts <= threshold) {
			Vector pickPos;
			int ent = FindNearestEntityByClassnamePrefix("item_ammo_",
				myPos, ss_bot_ammo_search_radius.GetFloat(), pickPos);
			if (ent > 0) {
				m_iSeekingPickupEnt[client] = ent;
				m_vSeekingPickupPos[client] = pickPos;
			}
		}

		// If we are actively seeking, drive toward pickup instead of combat.
		if (m_iSeekingPickupEnt[client] != 0) {
			Vector dest = m_vSeekingPickupPos[client];
			Vector delta = dest - myPos;
			delta.z += 8.0f; // slight up-aim for floor items
			VectorToAngles(delta, cmd.viewangles);
			cmd.forwardmove = ss_bot_ammo_move_speed.GetFloat();
			cmd.buttons |= IN_SPEED; // hurry
			m_flLastForwardmove[client] = cmd.forwardmove;
			m_flLastSidemove[client]    = cmd.sidemove;
			ctrl->RunPlayerMove(&cmd);
			return;
		}
	}

	// -------- No enemy: idle --------
	if (target == 0) {
		ctrl->RunPlayerMove(&cmd);
		return;
	}

	// -------- Combat: aim at enemy --------
	edict_t *tgtEdict = PEntityOfEntIndex(target);
	IPlayerInfo *tgtPI = playerinfomanager->GetPlayerInfo(tgtEdict);
	if (!tgtPI) { ctrl->RunPlayerMove(&cmd); return; }
	Vector tgtPos = tgtPI->GetAbsOrigin();

	// -------- Waypoint navigation --------
	// Both teams can use waypoints. If the bot has direct LOS to its target,
	// the waypoint network is skipped — bot walks straight at the enemy.
	// Only when the target is hidden behind something does the waypoint
	// detour kick in. The view always stays on the actual enemy so we still
	// fire / detonate at them while navigating.
	Vector moveTarget = tgtPos;
	bool useWaypoint  = false;
	bool targetVisible = false;
	if (ss_bot_waypoints_enabled.GetInt() && m_iWaypointCount > 0) {
		bool skipForLOS = false;
		if (ss_bot_waypoint_skip_los.GetInt()) {
			targetVisible = HasLineOfSight(client, target);
			skipForLOS = targetVisible;
		}

		if (skipForLOS) {
			// Drop any current waypoint — direct path is clear.
			m_iFollowingWaypoint[client] = -1;
		} else {
			int curWp = m_iFollowingWaypoint[client];
			if (curWp >= 0 && curWp < m_iWaypointCount) {
				Vector wp = m_Waypoints[curWp];
				float dx = wp.x - myPos.x, dy = wp.y - myPos.y, dz = wp.z - myPos.z;
				float d = sqrtf(dx*dx + dy*dy + dz*dz);
				if (d < ss_bot_waypoint_reach_distance.GetFloat()) {
					m_iFollowingWaypoint[client] = -1;
					curWp = -1;
				}
			}
			if (curWp < 0) {
				// Pick best waypoint toward target — applies to both teams.
				curWp = Waypoints_FindBestTowardTarget(myPos, tgtPos);
				m_iFollowingWaypoint[client] = curWp;
			}
			if (curWp >= 0) {
				moveTarget = m_Waypoints[curWp];
				useWaypoint = true;
			}
		}
	}

	// View aim: always on the enemy (so we still fire when visible).
	Vector myEyes = myPos;  myEyes.z  += 64.0f;
	Vector tgtEye = tgtPos; tgtEye.z  += 48.0f;
	Vector aimDelta = tgtEye - myEyes;
	VectorToAngles(aimDelta, cmd.viewangles);
	ApplyAimNoise(client, cmd.viewangles);

	// -------- Per-team movement / attack --------
	// LOS check (expensive-ish ray trace) only when we might actually fire.
	bool losRequired = ss_bot_los_check.GetInt() != 0;

	if (team == TEAM_SUICIDERS) {
		// Movement direction: toward waypoint (if any) or toward enemy.
		// forwardmove moves along the player's forward axis (=yaw), so we
		// re-aim to the waypoint direction for movement when routing.
		if (useWaypoint) {
			Vector wpDelta = moveTarget - myPos;
			wpDelta.z = 0.0f;
			VectorToAngles(wpDelta, cmd.viewangles);
		}
		cmd.forwardmove = ss_bot_suicider_speed.GetFloat();

		// Conditional sprint: only when close enough to the actual enemy.
		if (ss_bot_suicider_sprint.GetInt()
			&& dist <= ss_bot_suicider_sprint_range.GetFloat())
			cmd.buttons |= IN_SPEED;

		// Detonate only if in range AND reaction-time passed AND LOS clear.
		if (dist <= ss_bot_suicider_detonate_range.GetFloat()
			&& ReactionReady(client)) {
			bool los = !losRequired || HasLineOfSight(client, target);
			if (los) cmd.buttons |= IN_ATTACK;
		}
	} else if (team == TEAM_SURVIVORS) {
		// Survivor behavior depends on whether they can see the target.
		//  - LOS clear + in fire range: hold ground, back up if too close, fire
		//  - LOS blocked + waypoint exists: advance along waypoint to reach LOS
		if (useWaypoint) {
			// Navigate around the obstacle. Re-aim yaw at the waypoint so
			// forwardmove drives us along the route (aim view still at enemy
			// for fire — see VectorToAngles call earlier in DriveBot).
			Vector wpDelta = moveTarget - myPos;
			wpDelta.z = 0.0f;
			VectorToAngles(wpDelta, cmd.viewangles);
			cmd.forwardmove = ss_bot_survivor_advance_speed.GetFloat();
		} else {
			// Direct LOS to target (or waypoints disabled). Hold/back up.
			if (dist <= ss_bot_survivor_backup_range.GetFloat())
				cmd.forwardmove = -ss_bot_survivor_back_speed.GetFloat();
		}

		// Fire only if in range AND reaction-time passed AND LOS clear.
		if (dist <= ss_bot_survivor_fire_range.GetFloat()
			&& ReactionReady(client)) {
			bool los = !losRequired || HasLineOfSight(client, target);
			if (los) cmd.buttons |= IN_ATTACK;
		}
	}

	// Continuous push assist — detect pushable in front. If found, we apply
	// the velocity/maxspeed boost AFTER RunPlayerMove so CGameMovement
	// can't clip it back to 0. The next entity-physics tick (which is
	// where player-vs-prop impulse actually gets applied) reads our
	// boosted m_vecVelocity and shoves the prop.
	bool   pushActive = false;
	Vector pushDir(0,0,0);
	if (ss_bot_push_assist.GetInt()
		&& enginetrace
		&& cmd.forwardmove > ss_bot_push_assist_min_forwardmove.GetFloat()) {
		QAngle curAng = pi->GetAbsAngles();
		const float yawOffsets[3] = { 0.0f, -25.0f, 25.0f };
		const float heights[3]    = { 8.0f, 32.0f, 56.0f };
		float probeDist = ss_bot_push_assist_range.GetFloat();
		for (int yo = 0; yo < 3 && !pushActive; yo++) {
			float yawRad = (curAng.y + yawOffsets[yo]) * (float)M_PI / 180.0f;
			Vector fwd(cosf(yawRad), sinf(yawRad), 0.0f);
			for (int h = 0; h < 3 && !pushActive; h++) {
				Vector start = pi->GetAbsOrigin(); start.z += heights[h];
				Vector end = start + fwd * probeDist;
				Ray_t ray;
				ray.Init(start, end);
				CBotLOSFilter filter(e->GetIServerEntity(), NULL);
				trace_t tr;
				enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
				if (tr.fraction < 1.0f && tr.m_pEnt != NULL) {
					IHandleEntity *ihe = (IHandleEntity *)tr.m_pEnt;
					int idx = ihe->GetRefEHandle().GetEntryIndex();
					if (idx > 0 && idx < 2048) {
						pushActive = true;
						pushDir = fwd;
					}
				}
			}
		}
		if (pushActive && ss_bot_push_debug.GetInt()) {
			const char *nm = pi->GetName() ? pi->GetName() : "?";
			Vector pos = pi->GetAbsOrigin();
			Msg("[ss_bots push] %s vel-boost dir=(%.2f,%.2f) at (%.0f,%.0f,%.0f)\n",
				nm, pushDir.x, pushDir.y, pos.x, pos.y, pos.z);
		}
	}

	// Remember intent for next-frame stuck detection.
	m_flLastForwardmove[client] = cmd.forwardmove;
	m_flLastSidemove[client]    = cmd.sidemove;

	ctrl->RunPlayerMove(&cmd);

	// Post-RunPlayerMove velocity write. See comment above.
	if (pushActive) {
		IServerUnknown *iu = e->GetUnknown();
		void *baseEnt = iu ? (void *)iu->GetBaseEntity() : NULL;
		if (baseEnt && m_iMaxspeedOffset != INVALID_OFFSET) {
			float boost = ss_bot_push_maxspeed_boost.GetFloat();
			if (boost > 0.0f)
				*(float *)((char *)baseEnt + m_iMaxspeedOffset) = boost;
		}
		if (baseEnt && m_iVelXOffset != INVALID_OFFSET
			&& m_iVelYOffset != INVALID_OFFSET) {
			float vboost = ss_bot_push_velocity_boost.GetFloat();
			if (vboost > 0.0f) {
				*(float *)((char *)baseEnt + m_iVelXOffset) = pushDir.x * vboost;
				*(float *)((char *)baseEnt + m_iVelYOffset) = pushDir.y * vboost;
			}
		}
	}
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

// Resolve caller position (the admin who typed the command). If no console
// attachment (server console), use (0,0,0) — caller should place bot first.
static bool GetCallerPosition(Vector &out)
{
	// On HL2DM dedicated, ConCommand handlers don't give us the sending
	// client directly. We iterate connected non-bot players and use the
	// first alive one. Good enough for a hand-placed waypoint workflow.
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || pi->IsDead()) continue;
		if (pi->IsFakeClient()) continue;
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

CON_COMMAND(ss_waypoint_save, "Save waypoints for current map")
{
	g_SSBotsPlugin.Waypoints_SaveForMap();
}

CON_COMMAND(ss_waypoint_clear, "Clear all waypoints (not saved)")
{
	g_SSBotsPlugin.Waypoints_Clear();
	Msg("[SS Bots] Waypoints cleared.\n");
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
		// Seed last-traced with current human pos so we don't instantly
		// drop a waypoint on top of an existing one.
		for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
			edict_t *e = PEntityOfEntIndex(i);
			if (!e || e->IsFree()) continue;
			IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
			if (!pi || pi->IsFakeClient() || pi->IsDead()) continue;
			g_SSBotsPlugin.m_vLastTracedPos = pi->GetAbsOrigin();
			break;
		}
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
		if (!tpi || tpi->IsFakeClient() || tpi->IsDead()) continue;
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
		bool dead   = pi->IsDead();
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
	Msg("  ss_waypoint_add                       Manually drop ONE at your position\n");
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
	Msg("\n");
	Msg("DEBUG VISUALIZATION\n");
	Msg("  ss_bot_trail [0|1]                    Toggle colored breadcrumb trail per bot\n");
	Msg("  ss_bot_trail_clear                    Erase recorded trail points\n");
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
	Msg("HOW TO RECORD WAYPOINTS FOR A NEW MAP\n");
	Msg("  1) Load the map.\n");
	Msg("  2) Console: ss_waypoint_visible 1   (so you can see them)\n");
	Msg("  3) Console: ss_waypoint_trace 1     (start auto-recording)\n");
	Msg("  4) Walk the map naturally — focus on choke points, corners, doorways,\n");
	Msg("     spots where bots tend to get stuck. Wide open ground doesn't need\n");
	Msg("     many waypoints; the bots walk straight when they have line of sight.\n");
	Msg("  5) Console: ss_waypoint_trace 0     (stop)\n");
	Msg("  6) Console: ss_waypoint_save\n");
	Msg("  7) File goes to addons/sourcemod/data/ss_bots_waypoints/<mapname>.txt\n");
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
// VPhysics direct-push bridge
//
// Companion SP plugin (ss_botpush.sp) reads the m_pPhysicsObject pointer
// from a prop entity via SourceMod's datamap-aware GetEntProp, then calls
// this CON_COMMAND with the pointer + force vector. We cast the pointer
// to IPhysicsObject* and apply the force directly. This is exactly what
// the engine itself does in CGameMovement::DoPushaway() — only we're
// triggering it from a bot's intent instead of from a real collision.
//
// SAFETY: the pointer comes from another plugin in the same process, but
// we still validate it as best we can (alignment, range, optional cookie).
//======================================================================

static int g_iPushAcceptedCount  = 0;
static int g_iPushRejectedCount  = 0;
static int g_iPushLastLogTick    = 0;

ConVar ss_bot_push_apply_log("ss_bot_push_apply_log", "0", 0,
	"Verbose log every push-apply call (very spammy).");
ConVar ss_bot_push_iface("ss_bot_push_iface", "0", 0,
	"vphysics interface layout: 0 = V32 (current orangebox header), 1 = V30 (older). Use ss_bot_push_diag to identify which one SS uses.");

static bool IsPointerPlausible(uintptr_t p)
{
	if (p == 0) return false;
	if (p & 3) return false;        // 4-byte aligned
	if (p < 0x00010000) return false; // too low (would be NULL page)
#if defined(_WIN64) || defined(__x86_64__)
	if (p > 0x7FFFFFFFFFFF) return false;
#else
	// 32-bit: anything fits in uintptr_t, sane heap is 0x10000..0xFFFFFFFF
	if (p == 0xFFFFFFFF) return false;
#endif
	return true;
}

// vphysics goes completely off the rails if you hand it NaN or Inf.
// Once that happens you get "Infinite angles/origin from vphysics" spam
// forever and the prop is unrecoverable without map reload. So we reject
// non-finite or absurd values *before* they reach ApplyForceCenter.
static inline bool IsFiniteForce(float fx, float fy, float fz)
{
	// NaN != NaN — classic IEEE trick that doesn't need cmath.
	if (fx != fx || fy != fy || fz != fz) return false;
	const float MAX = 1.0e8f;
	if (fx > MAX || fx < -MAX) return false;
	if (fy > MAX || fy < -MAX) return false;
	if (fz > MAX || fz < -MAX) return false;
	return true;
}

CON_COMMAND(ss_bot_push_apply,
	"Internal: ss_botpush.sp uses this. Args: <vphysptr> <fx> <fy> <fz>")
{
	if (args.ArgC() < 5) {
		Msg("ss_bot_push_apply: need <ptr> <fx> <fy> <fz>\n");
		return;
	}

	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	float fx = (float)atof(args.Arg(2));
	float fy = (float)atof(args.Arg(3));
	float fz = (float)atof(args.Arg(4));

	if (!IsPointerPlausible(rawPtr)) {
		g_iPushRejectedCount++;
		if (ss_bot_push_apply_log.GetBool())
			Msg("[ss_bot_push] reject ptr=0x%p (not plausible)\n", (void*)rawPtr);
		return;
	}
	if (!IsFiniteForce(fx, fy, fz)) {
		g_iPushRejectedCount++;
		Msg("[ss_bot_push] REJECT NaN/Inf force ptr=0x%p (%.3f,%.3f,%.3f)\n",
			(void*)rawPtr, fx, fy, fz);
		return;
	}

	void *pPhysRaw = (void*)rawPtr;
	Vector force(fx, fy, fz);
	if (ss_bot_push_iface.GetInt() == 1) {
		((VPhysicsInterfaceV30::IPhysicsObject*)pPhysRaw)->ApplyForceCenter(force);
	} else {
		((IPhysicsObject*)pPhysRaw)->ApplyForceCenter(force);
	}
	g_iPushAcceptedCount++;

	if (ss_bot_push_apply_log.GetBool()) {
		Msg("[ss_bot_push] applied (iface=%d) ptr=0x%p force=(%.1f,%.1f,%.1f)\n",
			ss_bot_push_iface.GetInt(), (void*)rawPtr, fx, fy, fz);
	}
}

CON_COMMAND(ss_bot_push_stats,
	"Show counters: how many push-apply calls accepted vs rejected")
{
	Msg("[ss_bot_push] accepted=%d rejected=%d\n",
		g_iPushAcceptedCount, g_iPushRejectedCount);
}

CON_COMMAND(ss_bot_push_addvel,
	"Internal alt: add velocity instead of force. Args: <vphysptr> <vx> <vy> <vz>")
{
	if (args.ArgC() < 5) {
		Msg("ss_bot_push_addvel: need <ptr> <vx> <vy> <vz>\n");
		return;
	}
	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	float vx = (float)atof(args.Arg(2));
	float vy = (float)atof(args.Arg(3));
	float vz = (float)atof(args.Arg(4));

	if (!IsPointerPlausible(rawPtr)) {
		g_iPushRejectedCount++;
		return;
	}
	if (!IsFiniteForce(vx, vy, vz)) {
		g_iPushRejectedCount++;
		Msg("[ss_bot_push] REJECT NaN/Inf velocity ptr=0x%p (%.3f,%.3f,%.3f)\n",
			(void*)rawPtr, vx, vy, vz);
		return;
	}
	void *pPhysRaw = (void*)rawPtr;
	Vector vel(vx, vy, vz);
	if (ss_bot_push_iface.GetInt() == 1) {
		((VPhysicsInterfaceV30::IPhysicsObject*)pPhysRaw)->AddVelocity(&vel, NULL);
	} else {
		((IPhysicsObject*)pPhysRaw)->AddVelocity(&vel, NULL);
	}
	g_iPushAcceptedCount++;
	if (ss_bot_push_apply_log.GetBool()) {
		Msg("[ss_bot_push] addvel (iface=%d) ptr=0x%p vel=(%.1f,%.1f,%.1f)\n",
			ss_bot_push_iface.GetInt(), (void*)rawPtr, vx, vy, vz);
	}
}

CON_COMMAND(ss_bot_push_wake,
	"Internal: wake up a vphysics object. Arg: <vphysptr>")
{
	if (args.ArgC() < 2) return;
	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	if (!IsPointerPlausible(rawPtr)) return;
	void *pPhysRaw = (void*)rawPtr;
	if (ss_bot_push_iface.GetInt() == 1) {
		((VPhysicsInterfaceV30::IPhysicsObject*)pPhysRaw)->Wake();
	} else {
		((IPhysicsObject*)pPhysRaw)->Wake();
	}
}

//----------------------------------------------------------------------
// Diagnostic: read back values via BOTH interfaces, log whichever returns
// something that looks plausible. The interface that returns:
//   IsAsleep ∈ {0,1}   AND
//   Mass    ∈ [0.01, 100000]
// is the right one for SS's vphysics.dll.
//----------------------------------------------------------------------
CON_COMMAND(ss_bot_push_diag,
	"Read mass/asleep via both V30 and V32 layout to detect which one SS uses. Arg: <vphysptr>")
{
	if (args.ArgC() < 2) {
		Msg("usage: ss_bot_push_diag <ptr>\n");
		return;
	}
	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	if (!IsPointerPlausible(rawPtr)) {
		Msg("[diag] ptr 0x%p not plausible\n", (void*)rawPtr);
		return;
	}
	void *pRaw = (void*)rawPtr;

	// V32 reads
	IPhysicsObject *v32 = (IPhysicsObject*)pRaw;
	bool  v32Static  = v32->IsStatic();
	bool  v32Asleep  = v32->IsAsleep();
	float v32Mass    = v32->GetMass();

	// V30 reads
	VPhysicsInterfaceV30::IPhysicsObject *v30 = (VPhysicsInterfaceV30::IPhysicsObject*)pRaw;
	bool  v30Static  = v30->IsStatic();
	bool  v30Asleep  = v30->IsAsleep();
	float v30Mass    = v30->GetMass();

	Msg("[diag] ptr=0x%p\n", pRaw);
	Msg("  V32 layout: IsStatic=%d IsAsleep=%d Mass=%.3f\n",
		(int)v32Static, (int)v32Asleep, v32Mass);
	Msg("  V30 layout: IsStatic=%d IsAsleep=%d Mass=%.3f\n",
		(int)v30Static, (int)v30Asleep, v30Mass);
	Msg("  -> use ss_bot_push_iface 0 for V32, 1 for V30. The layout whose Mass\n");
	Msg("     looks like a real number (0.1..1000 typical for a bush) is right.\n");
}

// State dump using ONLY safe-slot methods (slot < 30). High-slot methods
// vary per layout and crash if SS's vtable doesn't extend that far.
CON_COMMAND(ss_bot_push_diag_full,
	"Safe-slot state dump via both V30 and V32 layouts. Arg: <ptr>")
{
	if (args.ArgC() < 2) { Msg("usage: ss_bot_push_diag_full <ptr>\n"); return; }
	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	if (!IsPointerPlausible(rawPtr)) { Msg("[diag2] bad ptr\n"); return; }
	void *pRaw = (void*)rawPtr;

	IPhysicsObject *v32 = (IPhysicsObject*)pRaw;
	VPhysicsInterfaceV30::IPhysicsObject *v30 = (VPhysicsInterfaceV30::IPhysicsObject*)pRaw;

	// Only low-slot, bool/float-returning, void-arg methods:
	//   V32 slots used: 1 IsStatic, 2 IsAsleep, 29 GetMass
	//   V30 slots used: 1 IsStatic, 4 IsAsleep, 14 GetMass
	Msg("[diag-safe] ptr=0x%p\n", pRaw);
	Msg("  V32: IsStatic=%d  IsAsleep=%d  GetMass=%.4f\n",
		(int)v32->IsStatic(), (int)v32->IsAsleep(), v32->GetMass());
	Msg("  V30: IsStatic=%d  IsAsleep=%d  GetMass=%.4f\n",
		(int)v30->IsStatic(), (int)v30->IsAsleep(), v30->GetMass());
	Msg("  Interpretation:\n");
	Msg("    V32 Mass exactly 1.0000 = suspicious (default ctor value or hit wrong field)\n");
	Msg("    V30 Mass like 1.875 = looks like real measurement → V30 likely correct\n");
}

CON_COMMAND(ss_bot_push_enable_motion,
	"Force EnableMotion(true) + Wake on a vphys object. Args: <ptr> [iface 0|1]")
{
	if (args.ArgC() < 2) { Msg("usage: ss_bot_push_enable_motion <ptr> [iface]\n"); return; }
	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	int iface = (args.ArgC() >= 3) ? atoi(args.Arg(2)) : ss_bot_push_iface.GetInt();
	if (!IsPointerPlausible(rawPtr)) { Msg("[enable] bad ptr\n"); return; }
	void *pRaw = (void*)rawPtr;
	if (iface == 1) {
		auto p = (VPhysicsInterfaceV30::IPhysicsObject*)pRaw;
		p->EnableMotion(true);
		p->Wake();
	} else {
		auto p = (IPhysicsObject*)pRaw;
		p->EnableMotion(true);
		p->Wake();
	}
	Msg("[enable] motion+wake on 0x%p iface=%d\n", pRaw, iface);
}

CON_COMMAND(ss_bot_push_setvel,
	"Directly add to velocity (bypasses force/mass calc). Args: <ptr> <vx> <vy> <vz>")
{
	if (args.ArgC() < 5) { Msg("usage: ss_bot_push_setvel <ptr> <vx> <vy> <vz>\n"); return; }
	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	float vx = (float)atof(args.Arg(2));
	float vy = (float)atof(args.Arg(3));
	float vz = (float)atof(args.Arg(4));
	if (!IsPointerPlausible(rawPtr) || !IsFiniteForce(vx, vy, vz)) {
		Msg("[setvel] bad args\n"); return;
	}
	void *pRaw = (void*)rawPtr;
	Vector v(vx, vy, vz);
	// Use AddVelocity instead of SetVelocityInstantaneous because SetVI lives
	// at slot 50 in V32 — which in V30 layout maps to GetShadowPosition that
	// expects two pointer args and null-derefs if we pass NULL. AddVelocity
	// is at slot 52 (V32) / slot 44 (V30); slot 52 in V30 is GetCollide which
	// at worst returns garbage but doesn't crash.
	if (ss_bot_push_iface.GetInt() == 1) {
		auto p = (VPhysicsInterfaceV30::IPhysicsObject*)pRaw;
		p->Wake();
		p->AddVelocity(&v, NULL);
	} else {
		auto p = (IPhysicsObject*)pRaw;
		p->Wake();
		p->AddVelocity(&v, NULL);
	}
	if (ss_bot_push_apply_log.GetBool()) {
		Msg("[setvel] applied (iface=%d) ptr=0x%p vel=(%.1f,%.1f,%.1f)\n",
			ss_bot_push_iface.GetInt(), pRaw, vx, vy, vz);
	}
}

// Manual vtable-slot caller for emergency-debugging when neither V30 nor V32
// works. Calls vtable[slot](this, &vec) — most vphysics fns that take a single
// vector use this signature. Args: <ptr> <slot_index> <fx> <fy> <fz>
CON_COMMAND(ss_bot_push_vtcall,
	"Manual vtable slot caller. Args: <ptr> <slot> <fx> <fy> <fz>")
{
	if (args.ArgC() < 6) {
		Msg("usage: ss_bot_push_vtcall <ptr> <slot> <fx> <fy> <fz>\n");
		return;
	}
	uintptr_t rawPtr = (uintptr_t)strtoul(args.Arg(1), NULL, 10);
	int slot         = atoi(args.Arg(2));
	float fx         = (float)atof(args.Arg(3));
	float fy         = (float)atof(args.Arg(4));
	float fz         = (float)atof(args.Arg(5));
	if (!IsPointerPlausible(rawPtr)) { Msg("[vtcall] bad ptr\n"); return; }
	if (!IsFiniteForce(fx, fy, fz))  { Msg("[vtcall] bad force\n"); return; }
	if (slot < 0 || slot > 100)      { Msg("[vtcall] bad slot\n"); return; }

	Vector force(fx, fy, fz);
	void *pObj = (void*)rawPtr;
	void **vt = *(void***)pObj;
	void *fn = vt[slot];

	// Call as __thiscall void(const Vector&). MSVC x86 puts `this` in ECX
	// and `&force` on the stack. We use __fastcall with a dummy second arg
	// to trick the compiler into emitting ECX-this then push-arg.
	typedef void (__fastcall *FastCallVec)(void *, void *dummy, const Vector *);
	FastCallVec call = (FastCallVec)fn;
	call(pObj, NULL, &force);

	Msg("[vtcall] called slot=%d on ptr=0x%p with force=(%.1f,%.1f,%.1f)\n",
		slot, pObj, fx, fy, fz);
}

//======================================================================
// Plugin info strings
//======================================================================

const char *SSBotsPlugin::GetAuthor()      { return "ss_bots"; }
const char *SSBotsPlugin::GetName()        { return "Suicide Survival Bots (MM)"; }
const char *SSBotsPlugin::GetDescription() { return "Autonomous bots for Suicide Survival"; }
const char *SSBotsPlugin::GetURL()         { return ""; }
const char *SSBotsPlugin::GetLicense()     { return "Public Domain"; }
const char *SSBotsPlugin::GetVersion()     { return "1.7.0"; }
const char *SSBotsPlugin::GetDate()        { return __DATE__; }
const char *SSBotsPlugin::GetLogTag()      { return "SSBOTS"; }
