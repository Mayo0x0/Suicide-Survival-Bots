/**
 * bot_common.h - shared by the ss_bots_mm source files: SDK includes,
 * engine interfaces, cvars, small helpers and trace filters.
 */
#ifndef _INCLUDE_SS_BOTS_COMMON_H_
#define _INCLUDE_SS_BOTS_COMMON_H_

#include "ss_bots_mm.h"
#include "bot_math.h"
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

extern IServerGameDLL         *server;
extern IServerGameClients     *gameclients;
extern IServerPluginHelpers   *helpers;
extern IPlayerInfoManager     *playerinfomanager;
extern IBotManager            *botmanager;
extern IEngineTrace           *enginetrace;
extern IVDebugOverlay         *debugoverlay;
extern ICvar                  *icvar;

// Entindex of the client whose command is executing and the tick it was set
// (IServerGameClients::SetCommandClient hook).
extern int g_iCommandClient;
extern int g_iCommandClientTick;

extern ConVar ss_bot_ai_enabled;
extern ConVar ss_bot_aim_converge_ticks;
extern ConVar ss_bot_aim_error_deg;
extern ConVar ss_bot_ammo_enabled;
extern ConVar ss_bot_ammo_low_threshold;
extern ConVar ss_bot_ammo_move_speed;
extern ConVar ss_bot_ammo_pickup_range;
extern ConVar ss_bot_ammo_search_radius;
extern ConVar ss_bot_autojump;
extern ConVar ss_bot_flank_variance;
extern ConVar ss_bot_fov_deg;
extern ConVar ss_bot_hearing_range;
extern ConVar ss_bot_inbox;
extern ConVar ss_bot_los_check;
extern ConVar ss_bot_memory_seconds;
extern ConVar ss_bot_perception;
extern ConVar ss_bot_push_jump_fail_count;
extern ConVar ss_bot_quota;
extern ConVar ss_bot_quota_check_seconds;
extern ConVar ss_bot_quota_team;
extern ConVar ss_bot_reaction_ticks;
extern ConVar ss_bot_respawn_ticks;
extern ConVar ss_bot_retarget_margin;
extern ConVar ss_bot_retarget_threat_range;
extern ConVar ss_bot_search_hint_radius;
extern ConVar ss_bot_skill_variance;
extern ConVar ss_bot_stuck_check_ticks;
extern ConVar ss_bot_stuck_debug;
extern ConVar ss_bot_stuck_enabled;
extern ConVar ss_bot_stuck_fail_threshold;
extern ConVar ss_bot_stuck_min_move;
extern ConVar ss_bot_stuck_progress_min;
extern ConVar ss_bot_stuck_pushable_multiplier;
extern ConVar ss_bot_stuck_recovery_ticks;
extern ConVar ss_bot_suicider_detonate_range;
extern ConVar ss_bot_suicider_speed;
extern ConVar ss_bot_suicider_sprint;
extern ConVar ss_bot_suicider_sprint_range;
extern ConVar ss_bot_suicider_zigzag;
extern ConVar ss_bot_suicider_zigzag_ticks;
extern ConVar ss_bot_survivor_advance_speed;
extern ConVar ss_bot_survivor_back_speed;
extern ConVar ss_bot_survivor_backup_range;
extern ConVar ss_bot_survivor_fire_range;
extern ConVar ss_bot_survivor_retreat;
extern ConVar ss_bot_survivor_strafe_max_ticks;
extern ConVar ss_bot_survivor_strafe_min_ticks;
extern ConVar ss_bot_survivor_strafe_speed;
extern ConVar ss_bot_target_assign;
extern ConVar ss_bot_target_hold_ticks;
extern ConVar ss_bot_team_share;
extern ConVar ss_bot_telemetry;
extern ConVar ss_bot_telemetry_interval;
extern ConVar ss_bot_telemetry_max_mb;
extern ConVar ss_bot_trail_box_radius;
extern ConVar ss_bot_trail_sample_distance;
extern ConVar ss_bot_vision_range;
extern ConVar ss_bot_waypoint_autogen;
extern ConVar ss_bot_waypoint_bias;
extern ConVar ss_bot_waypoint_gen_spacing;
extern ConVar ss_bot_waypoint_link_distance;
extern ConVar ss_bot_waypoint_reach_distance;
extern ConVar ss_bot_waypoint_repath_ticks;
extern ConVar ss_bot_waypoint_skip_los;
extern ConVar ss_bot_waypoint_trace_distance;
extern ConVar ss_bot_waypoint_visible_radius;
extern ConVar ss_bot_waypoints_enabled;
extern ConVar ss_botpush_cone_dot;
extern ConVar ss_botpush_curb_boost;
extern ConVar ss_bot_gunfire_hearing_range;
extern ConVar ss_bot_survivor_vantage;
extern ConVar ss_bot_vantage_radius;
extern ConVar ss_bot_team_tactics;
extern ConVar ss_bot_pack_lead;
extern ConVar ss_bot_pack_wait_seconds;
extern ConVar ss_bot_survivor_group_distance;
extern ConVar ss_botpush_curb_ticks;
extern ConVar ss_botpush_debug;
extern ConVar ss_botpush_enabled;
extern ConVar ss_botpush_force;
extern ConVar ss_botpush_height_off;
extern ConVar ss_botpush_max_per_bot;
extern ConVar ss_botpush_max_speed;
extern ConVar ss_botpush_min_bot_speed;
extern ConVar ss_botpush_radius;
extern ConVar ss_botpush_stuck_min;
extern ConVar ss_botpush_stuck_ticks;
extern ConVar ss_botpush_use_force;
extern ConVar ss_botpush_vel_per_tick;
extern ConVar ss_botpush_vertical;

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

// Vector::Length() needs mathlib (not linked), so distances are computed by hand.
static inline float WpDist(const Vector &a, const Vector &b)
{
	float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
	return sqrtf(dx*dx + dy*dy + dz*dz);
}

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

// Defined across the source files.
const char *JsonStr(const char *s, char *buf, size_t n);              // ss_bots_mm.cpp
void  VectorToAngles(const Vector &delta, QAngle &out);               // ai.cpp
float ViewYaw(int client, IPlayerInfo *pi);                           // ai.cpp
bool  InViewCone(int client, IPlayerInfo *pi, const Vector &myPos, const Vector &pos); // ai.cpp
bool  GetPlayerEyeAngles(int idx, QAngle &out);                       // commands.cpp
bool  GetCallerPosition(Vector &out);                                 // commands.cpp

#endif // _INCLUDE_SS_BOTS_COMMON_H_
