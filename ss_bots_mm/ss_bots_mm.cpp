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
ConVar ss_bot_target_assign("ss_bot_target_assign", "1", 0,
	"1 = Suiciders round-robin across Survivors. 0 = all pick nearest.");
ConVar ss_bot_retarget_threat_range("ss_bot_retarget_threat_range", "500.0", 0,
	"If any enemy is within this distance, override assigned target with nearest.");
ConVar ss_bot_target_hold_ticks("ss_bot_target_hold_ticks", "20", 0,
	"Minimum ticks a target is held before allowing another switch (hysteresis).");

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
ConVar ss_bot_stuck_push_nudge("ss_bot_stuck_push_nudge", "3.0", 0,
	"During recovery against a pushable prop, teleport the bot this many units/tick forward so the engine's collision resolver shoves the prop aside.");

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
	}
	m_iBotSerial           = 0;
	m_bAIEnabled           = true;
	m_iQuotaNextCheckTick  = 0;
	m_bWaypointTraceActive = false;
	m_bWaypointsVisible    = false;
	m_iDebugDrawNextTick   = 0;
	m_vLastTracedPos.Init();

	srand((unsigned int)time(NULL));

	m_iAmmoArrayOffset    = INVALID_OFFSET;
	m_iActiveWeaponOffset = INVALID_OFFSET;
	m_iClip1Offset        = INVALID_OFFSET;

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
	DebugDrawWaypoints();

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
		cmd.buttons    |= IN_JUMP;
		cmd.forwardmove = 250.0f;
		cmd.sidemove    = m_iStuckStrafeDir[client] * 250.0f;
		cmd.viewangles.y += 3.0f;
		if (cmd.viewangles.y > 180.0f) cmd.viewangles.y -= 360.0f;

		// Physical shove: while against a pushable, directly advance the
		// bot's abs origin by a few units per tick. The engine's player-vs-
		// prop collision pipeline turns this into applied force on the prop,
		// pushing it aside. This is the closest we can get to the physics
		// API without linking against server.dll symbols we don't have.
		if (m_bStuckAgainstPushable[client] && ctrl) {
			QAngle ang = pi->GetAbsAngles();
			float yawRad = ang.y * (float)M_PI / 180.0f;
			float step = ss_bot_stuck_push_nudge.GetFloat();
			Vector pos = pi->GetAbsOrigin();
			pos.x += cosf(yawRad) * step;
			pos.y += sinf(yawRad) * step;
			ctrl->SetAbsOrigin(pos);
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
	int pushJumpAt = ss_bot_push_jump_fail_count.GetInt();
	if (pushJumpAt > 0 && m_iStuckFailCount[client] >= pushJumpAt) {
		if ((gpGlobals->tickcount / 10) % 2 == 0)
			cmd.buttons |= IN_JUMP;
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

	// Forward-trace to detect pushable vs wall.
	bool hitPushable = false;
	if (enginetrace) {
		QAngle curAng = pi->GetAbsAngles();
		float yawRad = curAng.y * (float)M_PI / 180.0f;
		Vector forward(cosf(yawRad), sinf(yawRad), 0.0f);
		Vector start = cur; start.z += 32.0f;
		Vector end   = start + forward * 48.0f;
		Ray_t ray;
		ray.Init(start, end);
		CBotLOSFilter filter(e->GetIServerEntity(), NULL);
		trace_t tr;
		enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
		hitPushable = (tr.fraction < 1.0f && tr.m_pEnt != NULL);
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
				Msg("[ss_bots stuck] %s at (%.0f,%.0f,%.0f) moved=%.1f prog=%.1f pushable=%d -> recovery\n",
					name, cur.x, cur.y, cur.z, moved, progress, hitPushable ? 1 : 0);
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
	if (gpGlobals->tickcount < m_iDebugDrawNextTick) return;

	float half = ss_bot_waypoint_visible_radius.GetFloat();
	Vector mins(-half, -half, -half);
	Vector maxs( half,  half,  half);
	QAngle ang(0,0,0);
	float duration = 0.3f; // overlap with next redraw every 0.2s
	for (int i = 0; i < m_iWaypointCount; i++) {
		debugoverlay->AddBoxOverlay(m_Waypoints[i], mins, maxs, ang,
			0, 255, 0, 64, duration); // green translucent box
	}
	m_iDebugDrawNextTick = gpGlobals->tickcount + 13; // ~0.2s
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
	// If waypoints enabled, bot is currently far from target OR has been
	// following a waypoint, steer through waypoints first. Aim stays on enemy
	// so we still fire at them while moving between waypoints.
	Vector moveTarget = tgtPos;
	bool useWaypoint = false;
	if (ss_bot_waypoints_enabled.GetInt() && m_iWaypointCount > 0) {
		// Pick or keep a waypoint.
		int curWp = m_iFollowingWaypoint[client];
		if (curWp >= 0 && curWp < m_iWaypointCount) {
			// Check if we reached it.
			Vector wp = m_Waypoints[curWp];
			float dx = wp.x - myPos.x, dy = wp.y - myPos.y, dz = wp.z - myPos.z;
			float d = sqrtf(dx*dx + dy*dy + dz*dz);
			if (d < ss_bot_waypoint_reach_distance.GetFloat()) {
				m_iFollowingWaypoint[client] = -1;
				curWp = -1;
			}
		}
		if (curWp < 0 && team == TEAM_SUICIDERS) {
			// Suicider: always route through best waypoint toward target.
			curWp = Waypoints_FindBestTowardTarget(myPos, tgtPos);
			m_iFollowingWaypoint[client] = curWp;
		}
		if (curWp >= 0) {
			moveTarget = m_Waypoints[curWp];
			useWaypoint = true;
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
		// Survivor holds ground; backs up if Suicider is close.
		if (dist <= ss_bot_survivor_backup_range.GetFloat())
			cmd.forwardmove = -ss_bot_survivor_back_speed.GetFloat();

		// Fire only if in range AND reaction-time passed AND LOS clear.
		if (dist <= ss_bot_survivor_fire_range.GetFloat()
			&& ReactionReady(client)) {
			bool los = !losRequired || HasLineOfSight(client, target);
			if (los) cmd.buttons |= IN_ATTACK;
		}
	}

	// Remember intent for next-frame stuck detection.
	m_flLastForwardmove[client] = cmd.forwardmove;
	m_flLastSidemove[client]    = cmd.sidemove;

	ctrl->RunPlayerMove(&cmd);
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
// Plugin info strings
//======================================================================

const char *SSBotsPlugin::GetAuthor()      { return "ss_bots"; }
const char *SSBotsPlugin::GetName()        { return "Suicide Survival Bots (MM)"; }
const char *SSBotsPlugin::GetDescription() { return "Autonomous bots for Suicide Survival"; }
const char *SSBotsPlugin::GetURL()         { return ""; }
const char *SSBotsPlugin::GetLicense()     { return "Public Domain"; }
const char *SSBotsPlugin::GetVersion()     { return "1.4.0"; }
const char *SSBotsPlugin::GetDate()        { return __DATE__; }
const char *SSBotsPlugin::GetLogTag()      { return "SSBOTS"; }
