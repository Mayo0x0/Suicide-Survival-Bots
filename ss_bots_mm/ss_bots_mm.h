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

#include <stdio.h>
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
#define MAX_PICKUP_IGNORE 8         // pickups a bot remembers to skip
#define MAX_TRAIL       200         // per-bot trail ring buffer
#define INVALID_OFFSET  (-1)
#define MAX_PUSH_TRACK  2048        // edict slots tracked for prop pushing

class IPhysicsObject;

// What DriveBot did for a bot this tick (telemetry / debugging).
enum { BOTSTATE_IDLE, BOTSTATE_SEARCH, BOTSTATE_COMBAT, BOTSTATE_AMMO, BOTSTATE_STUCK, BOTSTATE_HOLD };
struct BotDebug
{
	int    state;
	int    buttons;     // last command's buttons (attack press detection)
	bool   visible;     // target seen this tick
	Vector believed;    // where the bot thinks its target is
	float  realDist;    // distance to the target's real position
	float  vx, vy;      // intended world-space move velocity
	int    pushes;      // props pushed since the last snapshot
};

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
	void Hook_SetCommandClient(int index);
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
		float maxDist, Vector &outPos, int ignoreFor = 0); // ignoreFor: skip that bot's ignored pickups
	bool IsPickupIgnored(int client, int ent);
	void IgnorePickup(int client, int ent, float seconds);
	bool IsEntityHidden(edict_t *e); // EF_NODRAW, e.g. a picked-up item waiting to respawn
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
	int  FindNearestTarget(int client, int enemyTeam, float &outDist); // perception-aware
	void UpdatePerception(int client, int enemyTeam);
	int  MemorySource(int client, int enemy);
	int  MemoryAge(int client, int enemy);
	bool GetBelievedPos(int client, int enemy, Vector &outPos);       // false = bot doesn't know it
	int  FindNearestKnownEnemy(int client, int enemyTeam, float &outDist);
	bool NavigateToward(int client, int team, const Vector &myPos, const Vector &goal, Vector &outMove);
	int  PickRetreatWaypoint(const Vector &myPos, const Vector &threatPos);
	int  PickAmbushWaypoint(int client, int target, const Vector &myPos, const Vector &tgtPos);
	int  PickFlankWaypoint(const Vector &myPos, const Vector &tgtPos, float angle, float radius);

public: // debug visualization + waypoint trace
	void DebugDrawWaypoints();
	void DebugDrawBotTrails();
	void DebugDrawBotPaths();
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
	// node, -1 no route, -2 at goal. variance > 0 adds stable per-seed node costs (flanking).
	int  Waypoints_NextOnPath(const Vector &myPos, const Vector &targetPos, int seed = 0,
		float variance = 0.0f, int *outPath = NULL, int *outLen = NULL);
	int  Waypoints_Generate(float spacing); // flood-fill from spawn points; returns waypoints added
	void Waypoints_BlockLink(int from, int to, float seconds); // a link bots got stuck on
	void Waypoints_RestoreLinks();                             // give expired blocks back
	int  Waypoints_AddJumpLinks();                             // links across trigger_push jump pads
	bool RouteNeedsJump(int client, const Vector &myPos, const Vector &goal); // cached per bot

	// State (public so console-command callbacks can reach it)
	bool    m_bIsOurBot[MAX_SS_PLAYERS];
	int     m_iBotSerial;
	int     m_iDeadTicks[MAX_SS_PLAYERS];
	bool    m_bAIEnabled;

	// Per-bot behavior state
	int     m_iSeekingPickupEnt[MAX_SS_PLAYERS]; // 0 = not seeking, else entindex
	int     m_iPickupIgnoreEnt[MAX_SS_PLAYERS][MAX_PICKUP_IGNORE];   // pickups to skip until ..._Until
	float   m_flPickupIgnoreUntil[MAX_SS_PLAYERS][MAX_PICKUP_IGNORE];
	float   m_flSeekStartTime[MAX_SS_PLAYERS];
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
	Vector  m_vLastStuckPos[MAX_SS_PLAYERS];        // where the last recovery started
	int     m_iJumpTick[MAX_SS_PLAYERS];            // tick of the last fresh jump press (crouch-jump)
	int     m_iLastStuckTick[MAX_SS_PLAYERS];
	bool    m_bStuckBackoff[MAX_SS_PLAYERS];        // repeat stuck: recovery walks away from the blocker
	float   m_flStuckAwayYaw[MAX_SS_PLAYERS];       // direction (deg) of that walk
	float   m_flLastDistToTarget[MAX_SS_PLAYERS];   // for progress-toward-target check
	float   m_flLastForwardmove[MAX_SS_PLAYERS];    // last frame's forwardmove — intent gate
	float   m_flLastSidemove[MAX_SS_PLAYERS];       // last frame's sidemove

	// Per-bot personality (sampled in AddBot) and tactics.
	float   m_flSkillAim[MAX_SS_PLAYERS];      // multiplier on aim error
	float   m_flSkillReact[MAX_SS_PLAYERS];    // multiplier on reaction ticks
	float   m_flSkillSpeed[MAX_SS_PLAYERS];    // multiplier on move speeds
	int     m_iRouteSeed[MAX_SS_PLAYERS];      // flank route noise + zigzag phase
	int     m_iStrafeDir[MAX_SS_PLAYERS];
	int     m_iStrafeFlipTick[MAX_SS_PLAYERS];
	int     m_iWanderWp[MAX_SS_PLAYERS];       // search target when no enemy is known
	int     m_iWanderUntilTick[MAX_SS_PLAYERS]; // pick a new search target after this
	bool    m_bDetonating[MAX_SS_PLAYERS];      // Suicider committed: hold IN_ATTACK until death
	int     m_iLastHealth[MAX_SS_PLAYERS];      // to notice being hit
	int     m_iLastClip[MAX_SS_PLAYERS];        // active weapon clip last frame (gunfire hearing), -1 unknown
	int     m_iLastClipWeapon[MAX_SS_PLAYERS];  // weapon that clip belongs to
	int     m_iVantageWp[MAX_SS_PLAYERS];       // Survivor's chosen vantage waypoint, -1 none
	int     m_iVantageUntil[MAX_SS_PLAYERS];    // re-pick after this tick
	int     m_iPackWaitStart[MAX_SS_PLAYERS];   // team tactics: tick a Suicider started waiting, 0 = not
	int     m_iAmbushWp[MAX_SS_PLAYERS];        // Suicider's hidden approach waypoint, -1 = rushing
	int     m_iAmbushUntil[MAX_SS_PLAYERS];     // give up the approach after this tick
	int     m_iAmbushCooldown[MAX_SS_PLAYERS];  // no new approach before this tick
	int     m_iAmbushLookAway[MAX_SS_PLAYERS];  // tick the target last looked our way during the approach
	int     m_iPincerWp[MAX_SS_PLAYERS];        // Suicider's flank waypoint in a pincer attack, -1 none
	int     m_iPincerUntil[MAX_SS_PLAYERS];     // pincer: rush anyway after this tick, 0 = not in a pincer
	int     m_iPincerCooldown[MAX_SS_PLAYERS];  // no new pincer before this tick
	bool    m_bPincerReady[MAX_SS_PLAYERS];     // in position, waiting for the others
	int     m_iPincerGo[MAX_SS_PLAYERS];        // per target: tick its attackers were told to rush
	bool    m_bSeekTopup[MAX_SS_PLAYERS];       // current ammo trip is an opportunistic top-up
	int     m_iDetonateTick[MAX_SS_PLAYERS];    // tick the detonation started
	bool    m_bProgressIntent[MAX_SS_PLAYERS]; // running straight at the target (stuck progress check)
	float   m_flMoveDirX[MAX_SS_PLAYERS];      // intended move direction (unit), for prop push
	float   m_flMoveDirY[MAX_SS_PLAYERS];
	int     m_iMoveDirTick[MAX_SS_PLAYERS];

	// Perception: tick/position at which bot [i] last saw or heard player [j].
	int     m_iLastSeenTick[MAX_SS_PLAYERS][MAX_SS_PLAYERS];
	Vector  m_vLastSeenPos[MAX_SS_PLAYERS][MAX_SS_PLAYERS];

	// ss_bot_path visualization: goal each bot currently routes to.
	bool    m_bPathsVisible;
	Vector  m_vPathGoal[MAX_SS_PLAYERS];
	bool    m_bPathGoalValid[MAX_SS_PLAYERS];

	// Prop pushing (VPhysics). Offset handed over by ss_botpush.smx.
	IPhysicsObject *GetPhysicsObject(int ent);
	void    RebuildPushPropCache();
	float   PropCurbBoost(int ent, const Vector &pos);
	void    PushTick();
	int     m_iPhysObjOffset;                 // CBaseEntity::m_pPhysicsObject
	int     m_iPushTickCount;
	int     m_iPushPropCacheTick;
	int     m_iPushProps[MAX_PUSH_TRACK];
	int     m_iPushPropCount;
	int     m_iPushCount;                     // total pushes (status)
	Vector  m_vPushBotLastPos[MAX_SS_PLAYERS];
	int     m_iPushBotStuckTicks[MAX_SS_PLAYERS];
	Vector  m_vPushPropLastPos[MAX_PUSH_TRACK];
	int     m_iPushPropStuckTicks[MAX_PUSH_TRACK];
	int     m_iPushPropLastSeen[MAX_PUSH_TRACK];

	// Telemetry + command inbox.
	BotDebug m_Dbg[MAX_SS_PLAYERS];
	int     m_iTelDeaths[MAX_SS_PLAYERS];     // last seen death/frag counters, -1 = unknown
	int     m_iTelFrags[MAX_SS_PLAYERS];
	Vector  m_vTelLastPos[MAX_SS_PLAYERS];
	FILE   *m_pTel;
	long    m_lTelBytes;
	bool    m_bTelFull;                       // size limit hit: don't reopen this map
	int     m_iTelNextFlushTick;
	char    m_szTelPath[512];
	float   m_flInboxNextTime;                // gpGlobals->realtime
	void    Tel(const char *fmt, ...);
	void    TelOpen();
	void    TelClose();
	void    TelGraph();
	void    TelSnapshot();
	void    TelFrame();
	void    SendBotCmd(int client, IBotController *ctrl, CBotCmd &cmd, int state);
	void    PollInbox();

	// Quota throttle.
	float   m_flQuotaNextCheck;               // gpGlobals->realtime

	// Waypoint trace mode (auto-drop waypoints as human walks around).
	bool    m_bWaypointTraceActive;
	int     m_iTraceClient;              // entindex recording waypoints (0 = first live human)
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
	int     m_iPrimaryAmmoTypeOffset; // CBaseCombatWeapon::m_iPrimaryAmmoType
	int     m_iEffectsOffset;         // CBaseEntity::m_fEffects
	int     m_iVelXOffset;           // CHL2MP_Player::m_vecVelocity[0] (abs)
	int     m_iVelYOffset;           // CHL2MP_Player::m_vecVelocity[1] (abs)
	int     m_iVelZOffset;           // CHL2MP_Player::m_vecVelocity[2] (abs)
	int     m_iMaxspeedOffset;       // CBasePlayer::m_flMaxspeed

	// Waypoint storage for current map
	Vector  m_Waypoints[MAX_WAYPOINTS];
	int     m_iWaypointCount;
	int     m_WpLinks[MAX_WAYPOINTS][MAX_WP_LINKS];
	int     m_WpLinkCount[MAX_WAYPOINTS];
	int     m_iWpComp[MAX_WAYPOINTS];        // connected-part root per waypoint (links taken both ways)
	int     m_iWpMainComp;
	struct BlockedLink { int from, to, until; };
	BlockedLink m_WpBlocked[32];
	int     m_iWpBlockedCount;
	struct JumpLink { int from, to; Vector pad, entry; }; // pad: trigger_push floor center; entry: walk-in point behind it
	JumpLink m_WpJump[16];
	int     m_iWpJumpCount;
	int     m_iFlyTo[MAX_SS_PLAYERS];                  // landing waypoint while thrown by a jump pad
	int     m_iFlyUntil[MAX_SS_PLAYERS];               // ...until this tick (or landed)
	int     m_iRouteJumpTick[MAX_SS_PLAYERS];          // RouteNeedsJump cache
	bool    m_bRouteJump[MAX_SS_PLAYERS];                   // root of the largest part; routes start and end there
	bool    m_bWpGraphDirty;                 // links rebuilt lazily after any waypoint change
	float   m_flWpVantage[MAX_WAYPOINTS];    // sight-line score 0..1, -1 = not computed yet
	int     m_iVantageNext;                  // next waypoint to score
	void    Waypoints_UpdateVantage(int budget);
	void    HearGunfire();
	int     GetActiveWeapon(int client);
	int     GetWeaponClip(int weapon);
	int     NearestTeammate(int client, int team, const Vector &myPos, float &outDist, Vector &outPos);
	int     PickVantage(int client, const Vector &myPos);
	bool    m_bAutoGenDone;                  // autogen tried (or waypoint file existed) for this map
	char    m_szLoadedMap[64];
};

extern SSBotsPlugin g_SSBotsPlugin;

PLUGIN_GLOBALVARS();

#endif // _INCLUDE_SS_BOTS_MM_H_
