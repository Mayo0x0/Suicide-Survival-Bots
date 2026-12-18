/**
 * ss_bots_mm.h
 * Metamod:Source plugin for Suicide Survival bots.
 *
 * Provides autonomous bots by directly calling IBotController::RunPlayerMove
 * each server tick, bypassing SourceMod's hook system (which does not
 * install for Suicide Survival's custom server.dll).
 */

#ifndef _INCLUDE_SS_BOTS_MM_H_
#define _INCLUDE_SS_BOTS_MM_H_

#include <ISmmPlugin.h>
#include <iplayerinfo.h>
#include <sh_vector.h>
#include "engine_wrappers.h"

#if defined WIN32 && !defined snprintf
#define snprintf _snprintf
#endif

// Suicide Survival teams
#define TEAM_SPECTATOR  1
#define TEAM_SUICIDERS  2
#define TEAM_SURVIVORS  3

// UserCmd button flags (from hl2sdk/game/shared/in_buttons.h)
#define IN_ATTACK       (1 << 0)
#define IN_JUMP         (1 << 1)
#define IN_DUCK         (1 << 2)
#define IN_FORWARD      (1 << 3)
#define IN_BACK         (1 << 4)
#define IN_USE          (1 << 5)
#define IN_MOVELEFT     (1 << 9)
#define IN_MOVERIGHT    (1 << 10)
#define IN_ATTACK2      (1 << 11)
#define IN_SPEED        (1 << 17)

#define MAX_SS_PLAYERS  65          // Source engine hard max
#define MAX_WAYPOINTS   2048
#define MAX_WP_LINKS    8           // outgoing edges per waypoint
#define MAX_TRAIL       200         // per-bot trail ring buffer
#define INVALID_OFFSET  (-1)

class SSBotsPlugin : public ISmmPlugin, public IMetamodListener
{
public:
	bool Load(PluginId id, ISmmAPI *ismm, char *error, size_t maxlen, bool late);
	bool Unload(char *error, size_t maxlen);
	bool Pause(char *error, size_t maxlen);
	bool Unpause(char *error, size_t maxlen);
	void AllPluginsLoaded();

public: // IMetamodListener
	void OnVSPListening(IServerPluginCallbacks *iface);

public: // hooks
	void Hook_ServerActivate(edict_t *pEdictList, int edictCount, int clientMax);
	bool Hook_LevelInit(const char *pMapName, char const *pMapEntities,
		char const *pOldLevel, char const *pLandmarkName,
		bool loadGame, bool background);
	void Hook_GameFrame(bool simulating);
	void Hook_ClientDisconnect(edict_t *pEntity);
	void Hook_LevelShutdown(void);

public: // info
	const char *GetAuthor();
	const char *GetName();
	const char *GetDescription();
	const char *GetURL();
	const char *GetLicense();
	const char *GetVersion();
	const char *GetDate();
	const char *GetLogTag();

public: // bot management
	void AddBot(int team);
	int  KickAllBots();
	void ListBots();
	void DriveBot(int client);
	void NudgeRespawn(int client);
	int  FindNearestEnemy(int client, int enemyTeam, float &outDist);
	int  AutoBalanceTeam();
	bool IsValidClient(int client);
	void ResetBotState(int client);

public: // offset discovery (SendProp walking)
	void DiscoverOffsets();
	int  FindSendPropOffset(SendTable *pTable, const char *propName, int baseOffset = 0);
	int  FindSendPropForClass(const char *className, const char *propName);

public: // entity iteration / queries
	int  FindNearestEntityByClassnamePrefix(const char *prefix, const Vector &pos,
		float maxDist, Vector &outPos);
	int  GetBotBoltCount(int client); // loaded clip + reserve for XBowBolt
	bool HasLineOfSight(int clientFrom, int clientTo);

public: // AI-behavior helpers
	int  FindAssignedEnemy(int client, int enemyTeam, float &outDist);
	int  MaybeRetargetThreat(int client, int enemyTeam, int currentTarget, float &ioDist);
	void ApplyAimNoise(int client, QAngle &angles);
	bool ReactionReady(int client);
	bool HandleStuck(int client, CBotCmd &cmd); // true = recovery active, override normal drive
	void OnTargetChanged(int client, int newTarget);
	void CheckQuota();
	void ApplyDifficultyPreset(const char *level);

public: // debug visualization + waypoint trace
	void DebugDrawWaypoints();
	void DebugDrawBotTrails();
	void UpdateWaypointTrace();
	void SampleBotTrails();
	void ClearBotTrails();

public: // waypoint system
	void Waypoints_Clear();
	bool Waypoints_LoadForMap(const char *mapName);
	bool Waypoints_SaveForMap();
	int  Waypoints_AddAtPos(const Vector &pos);
	bool Waypoints_Delete(int idx);
	int  Waypoints_FindNearest(const Vector &pos, float maxDist = 0.0f);
	int  Waypoints_FindBestTowardTarget(const Vector &myPos, const Vector &targetPos);
	Vector Waypoints_Get(int idx);
	void Waypoints_BuildGraph();
	int  Waypoints_NextOnPath(const Vector &myPos, const Vector &targetPos); // node, -1 no route, -2 at goal
	int  Waypoints_Generate(float spacing); // flood-fill from spawn points; returns waypoints added

	// State (public so console-command callbacks can reach it)
	bool    m_bIsOurBot[MAX_SS_PLAYERS];
	int     m_iBotSerial;
	int     m_iDeadTicks[MAX_SS_PLAYERS];
	bool    m_bAIEnabled;

	// Per-bot behavior state
	int     m_iSeekingPickupEnt[MAX_SS_PLAYERS]; // 0 = not seeking, else entindex
	Vector  m_vSeekingPickupPos[MAX_SS_PLAYERS];
	int     m_iFollowingWaypoint[MAX_SS_PLAYERS]; // -1 = none, else index
	int     m_iRepathTick[MAX_SS_PLAYERS];        // tick at which the A* route is recomputed

	// Per-bot target tracking (for reaction time + aim convergence).
	int     m_iCurrentTarget[MAX_SS_PLAYERS];       // 0 = none
	int     m_iTargetAcquiredTick[MAX_SS_PLAYERS];  // gpGlobals->tickcount when target changed
	float   m_flAimErrorPitch[MAX_SS_PLAYERS];      // sampled per target
	float   m_flAimErrorYaw[MAX_SS_PLAYERS];

	// Per-bot stuck detection.
	Vector  m_vLastPos[MAX_SS_PLAYERS];
	int     m_iStuckCheckTickBase[MAX_SS_PLAYERS];  // tick when last movement check happened
	int     m_iStuckFailCount[MAX_SS_PLAYERS];      // consecutive failed movement checks
	int     m_iStuckRecoveryTicks[MAX_SS_PLAYERS];  // >0 = recovery active, decreases
	int     m_iStuckStrafeDir[MAX_SS_PLAYERS];      // -1 or +1 during recovery
	float   m_flLastDistToTarget[MAX_SS_PLAYERS];   // for progress-toward-target check
	float   m_flLastForwardmove[MAX_SS_PLAYERS];    // last frame's forwardmove — intent gate
	float   m_flLastSidemove[MAX_SS_PLAYERS];       // last frame's sidemove

	// Quota throttle.
	int     m_iQuotaNextCheckTick;

	// Waypoint trace mode (auto-drop waypoints as human walks around).
	bool    m_bWaypointTraceActive;
	Vector  m_vLastTracedPos;
	int     m_iDebugDrawNextTick;
	bool    m_bWaypointsVisible;

	// Per-bot path trail (ring buffer for debug visualization).
	Vector  m_TrailBuffer[MAX_SS_PLAYERS][MAX_TRAIL];
	int     m_iTrailIdx[MAX_SS_PLAYERS];    // next-write index in ring
	int     m_iTrailCount[MAX_SS_PLAYERS];  // saturating count up to MAX_TRAIL
	bool    m_bTrailsEnabled;

	// Discovered SendProp offsets (populated at LevelInit)
	int     m_iAmmoArrayOffset;      // CBasePlayer::m_iAmmo[0]
	int     m_iActiveWeaponOffset;   // CBaseCombatCharacter::m_hActiveWeapon
	int     m_iClip1Offset;          // CBaseCombatWeapon::m_iClip1
	int     m_iVelXOffset;           // CHL2MP_Player::m_vecVelocity[0] (abs)
	int     m_iVelYOffset;           // CHL2MP_Player::m_vecVelocity[1] (abs)
	int     m_iVelZOffset;           // CHL2MP_Player::m_vecVelocity[2] (abs)
	int     m_iMaxspeedOffset;       // CBasePlayer::m_flMaxspeed

	// Waypoint storage for current map
	Vector  m_Waypoints[MAX_WAYPOINTS];
	int     m_iWaypointCount;
	int     m_WpLinks[MAX_WAYPOINTS][MAX_WP_LINKS];
	int     m_WpLinkCount[MAX_WAYPOINTS];
	bool    m_bWpGraphDirty;                 // links rebuilt lazily after any waypoint change
	bool    m_bAutoGenDone;                  // autogen tried (or waypoint file existed) for this map
	char    m_szLoadedMap[64];
};

extern SSBotsPlugin g_SSBotsPlugin;

PLUGIN_GLOBALVARS();

#endif // _INCLUDE_SS_BOTS_MM_H_
