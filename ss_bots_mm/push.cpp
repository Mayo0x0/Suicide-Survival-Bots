/**
 * push.cpp - bots shove physics props through VPhysics.
 */

#include "bot_common.h"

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
// A human pushes a bush at 80-90 u/s, 105 peak (ss_propobserve recording, ss_castleyard_v2).
ConVar ss_botpush_max_speed   ("ss_botpush_max_speed",     "90",   0, "Bots don't push a prop beyond this speed (u/s), however many push it. 90 = like a human. 0 = no limit.");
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
ConVar ss_botpush_curb_boost  ("ss_botpush_curb_boost",    "90",  0, "Upward velocity (u/s) for a prop stuck on a curb. 0 = off.");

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
	float maxSpeed  = ss_botpush_max_speed.GetFloat();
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
			float ux = stuck ? tx / dist : dirX;
			float uy = stuck ? ty / dist : dirY;
			float add = magnitude;
			if (maxSpeed > 0.0f) {
				Vector vel;
				phys->GetVelocity(&vel, NULL);
				float room = maxSpeed - (vel.x * ux + vel.y * uy);
				if (room <= 0.0f) continue; // already as fast as a human would push it
				if (!useForce && add > room) add = room;
			}
			float px = ux * add, py = uy * add;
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
	Msg("[ss_botpush] enabled=%d offset=%d (%s) mode=%s vel_per_tick=%.0f max_speed=%.0f force=%.0f radius=%.0f "
		"cone_dot=%.2f stuck_ticks=%d curb_boost=%.0f props_cached=%d pushes=%d\n",
		ss_botpush_enabled.GetInt(), g_SSBotsPlugin.m_iPhysObjOffset,
		g_SSBotsPlugin.m_iPhysObjOffset > 0 ? "ok" : "MISSING - is ss_botpush.smx loaded?",
		ss_botpush_use_force.GetInt() ? "force" : "velocity",
		ss_botpush_vel_per_tick.GetFloat(), ss_botpush_max_speed.GetFloat(), ss_botpush_force.GetFloat(), ss_botpush_radius.GetFloat(),
		ss_botpush_cone_dot.GetFloat(), ss_botpush_stuck_ticks.GetInt(), ss_botpush_curb_boost.GetFloat(),
		g_SSBotsPlugin.m_iPushPropCount, g_SSBotsPlugin.m_iPushCount);
}

