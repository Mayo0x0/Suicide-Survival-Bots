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
// SS's vphysics.dll was identified as the V32 layout (Mass read back via both
// vtables). V30 stays selectable via ss_bot_push_iface 1 as a fallback.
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
	m_iQuotaNextCheckTick  = 0;
	m_bWaypointTraceActive = false;
	m_bWaypointsVisible    = false;
	m_iDebugDrawNextTick   = 0;
	m_vLastTracedPos.Init();
	m_bTrailsEnabled       = false;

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

void SSBotsPlugin::ResetBotState(int i)
{
	m_bIsOurBot[i]           = false;
	m_iDeadTicks[i]          = 0;
	m_iSeekingPickupEnt[i]   = 0;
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
}

void SSBotsPlugin::Hook_ServerActivate(edict_t *pEdictList, int edictCount, int clientMax)
{
	for (int i = 0; i < MAX_SS_PLAYERS; i++)
		ResetBotState(i);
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
		m_bAutoGenDone = Waypoints_LoadForMap(pMapName); // existing file wins over autogen
	}
	RETURN_META_VALUE(MRES_IGNORED, true);
}

void SSBotsPlugin::Hook_LevelShutdown(void)
{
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
}

// A* from the waypoint nearest the bot to the waypoint nearest the target.
// Returns the first node on the route that is not already within reach,
// -2 when the bot is already at the goal node (walk straight at the target),
// -1 when the graph has no route.
int SSBotsPlugin::Waypoints_NextOnPath(const Vector &myPos, const Vector &targetPos)
{
	if (m_bWpGraphDirty) Waypoints_BuildGraph();
	int start = Waypoints_FindNearest(myPos);
	int goal  = Waypoints_FindNearest(targetPos);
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
			float ng = g[cur] + WpDist(m_Waypoints[cur], m_Waypoints[nb]);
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

	// Seeds: spawn points + every live player (covers maps with odd spawn classnames).
	static Vector seeds[MAX_EDICTS];
	int nSeeds = 0;
	int maxEnts = gpGlobals->maxEntities;
	for (int i = 1; i < maxEnts && nSeeds < MAX_EDICTS; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		const char *cls = e->GetClassName();
		bool isPlayer = (i <= gpGlobals->maxClients);
		if (!isPlayer && (!cls || strncmp(cls, "info_player_", 12) != 0)) continue;
		if (isPlayer) {
			IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
			if (!pi || pi->IsDead()) continue;
			seeds[nSeeds++] = pi->GetAbsOrigin();
		} else if (e->GetCollideable()) {
			seeds[nSeeds++] = e->GetCollideable()->GetCollisionOrigin();
		}
	}

	// Breadth-first: m_Waypoints doubles as the queue (indices before..count).
	int queueHead = m_iWaypointCount;
	for (int s = 0; s < nSeeds && m_iWaypointCount < MAX_WAYPOINTS; s++) {
		Vector floor;
		if (!GenFindFloor(seeds[s] + Vector(0, 0, 16.0f), 256.0f, floor)) continue;
		if (covered(floor)) continue;
		m_Waypoints[m_iWaypointCount++] = floor;

		while (queueHead < m_iWaypointCount && m_iWaypointCount < MAX_WAYPOINTS) {
			Vector p = m_Waypoints[queueHead++];
			for (int d = 0; d < 8 && m_iWaypointCount < MAX_WAYPOINTS; d++) {
				static const int dirs[8][2] = { {1,0},{-1,0},{0,1},{0,-1},{1,1},{1,-1},{-1,1},{-1,-1} };
				Vector step(dirs[d][0] * spacing, dirs[d][1] * spacing, 0.0f);
				Vector next;
				if (!GenStep(p, step, next)) continue;
				if (covered(next)) continue;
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
		float tickInterval = gpGlobals->interval_per_tick > 0.0f ? gpGlobals->interval_per_tick : 1.0f / 66.0f;
		m_iQuotaNextCheckTick = gpGlobals->tickcount + (int)(sec / tickInterval);
	}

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
	if (team == TEAM_SUICIDERS && ss_bot_target_assign.GetInt()) {
		target = FindAssignedEnemy(client, enemyTeam, dist);
		// Threat override only matters here: in nearest mode the target already is the nearest.
		target = MaybeRetargetThreat(client, enemyTeam, target, dist);
	} else {
		target = FindNearestEnemy(client, enemyTeam, dist);
		// Hysteresis: keep a freshly acquired target for hold_ticks before switching.
		int cur = m_iCurrentTarget[client];
		int age = gpGlobals->tickcount - m_iTargetAcquiredTick[client];
		if (cur > 0 && cur < MAX_SS_PLAYERS && target != cur
			&& age < ss_bot_target_hold_ticks.GetInt()) {
			edict_t *ce = PEntityOfEntIndex(cur);
			IPlayerInfo *cpi = (ce && !ce->IsFree()) ? playerinfomanager->GetPlayerInfo(ce) : NULL;
			if (cpi && !cpi->IsDead() && cpi->GetTeamIndex() == enemyTeam) {
				target = cur;
				Vector d = cpi->GetAbsOrigin() - pi->GetAbsOrigin();
				dist = sqrtf(d.x*d.x + d.y*d.y + d.z*d.z);
			}
		}
	}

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

	// LOS ray trace is computed at most once per tick.
	int losState = -1;
	auto hasLOS = [&]() {
		if (losState < 0) losState = HasLineOfSight(client, target) ? 1 : 0;
		return losState == 1;
	};

	// -------- Waypoint navigation --------
	// Both teams can use waypoints. If the bot has direct LOS to its target,
	// the waypoint network is skipped — bot walks straight at the enemy.
	// Only when the target is hidden behind something does the waypoint
	// detour kick in. The view always stays on the actual enemy so we still
	// fire / detonate at them while navigating.
	Vector moveTarget = tgtPos;
	bool useWaypoint  = false;
	if (ss_bot_waypoints_enabled.GetInt() && m_iWaypointCount > 0) {
		bool skipForLOS = ss_bot_waypoint_skip_los.GetInt() && hasLOS();

		if (skipForLOS) {
			// Drop any current waypoint — direct path is clear. Re-plan as soon as LOS is lost.
			m_iFollowingWaypoint[client] = -1;
			m_iRepathTick[client] = 0;
		} else {
			int curWp = m_iFollowingWaypoint[client];
			if (curWp >= m_iWaypointCount) curWp = -1;
			bool reached = curWp >= 0
				&& WpDist(m_Waypoints[curWp], myPos) < ss_bot_waypoint_reach_distance.GetFloat();
			// Re-plan when the current node is reached or on a timer (the target moves).
			if (reached || gpGlobals->tickcount >= m_iRepathTick[client]) {
				curWp = Waypoints_NextOnPath(myPos, tgtPos);
				if (curWp == -1) // no route in the graph: old greedy pick
					curWp = Waypoints_FindBestTowardTarget(myPos, tgtPos);
				else if (curWp == -2) // already at the goal node: go straight at the target
					curWp = -1;
				m_iFollowingWaypoint[client] = curWp;
				m_iRepathTick[client] = gpGlobals->tickcount + ss_bot_waypoint_repath_ticks.GetInt();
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
			bool los = !losRequired || hasLOS();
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
			bool los = !losRequired || hasLOS();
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
	"vphysics interface layout: 0 = V32 (current orangebox header), 1 = V30 (older). SS uses V32.");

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

//======================================================================
// Plugin info strings
//======================================================================

const char *SSBotsPlugin::GetAuthor()      { return "ss_bots"; }
const char *SSBotsPlugin::GetName()        { return "Suicide Survival Bots (MM)"; }
const char *SSBotsPlugin::GetDescription() { return "Autonomous bots for Suicide Survival"; }
const char *SSBotsPlugin::GetURL()         { return ""; }
const char *SSBotsPlugin::GetLicense()     { return "Public Domain"; }
const char *SSBotsPlugin::GetVersion()     { return "2.1.0"; }
const char *SSBotsPlugin::GetDate()        { return __DATE__; }
const char *SSBotsPlugin::GetLogTag()      { return "SSBOTS"; }
