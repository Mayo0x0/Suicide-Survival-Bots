/**
 * ai.cpp - per-bot AI: perception, targeting, aim, stuck recovery, movement (DriveBot).
 */

#include "bot_common.h"

ConVar ss_bot_gunfire_hearing_range("ss_bot_gunfire_hearing_range", "1500", 0,
	"Bots notice an enemy that fires a shot within this range (u), wherever they look. 0 = off.");
ConVar ss_bot_survivor_vantage("ss_bot_survivor_vantage", "1", 0,
	"Survivors with no known enemy move to the nearby waypoint with the widest view (needs waypoints).");
ConVar ss_bot_vantage_radius("ss_bot_vantage_radius", "800", 0,
	"How far (u) a Survivor walks to reach a better vantage point.");
ConVar ss_bot_team_tactics("ss_bot_team_tactics", "0", 0,
	"1 = Suiciders far ahead of their pack wait for it; Survivors with no known enemy stay with their group.");
ConVar ss_bot_pack_lead("ss_bot_pack_lead", "500", 0,
	"Team tactics: a Suicider this much (u) closer to the target than its nearest packmate waits.");
ConVar ss_bot_pack_wait_seconds("ss_bot_pack_wait_seconds", "5", 0,
	"Team tactics: longest a Suicider waits for its pack.");
ConVar ss_bot_survivor_group_distance("ss_bot_survivor_group_distance", "400", 0,
	"Team tactics: an idle Survivor farther than this (u) from its nearest teammate walks over.");
ConVar ss_bot_suicider_ambush("ss_bot_suicider_ambush", "1", 0,
	"Suiciders their target sees from afar first sneak to a hidden spot beside or behind it, then rush (needs waypoints).");
ConVar ss_bot_suicider_ambush_range("ss_bot_suicider_ambush_range", "500", 0,
	"Ambush: the hidden spot lies within this range (u) of the target; closer than this the Suicider rushes.");
ConVar ss_bot_ammo_topup_threshold("ss_bot_ammo_topup_threshold", "4", 0,
	"Survivors with at most this many bolts pick up ammo lying within ss_bot_ammo_topup_radius on the way.");
ConVar ss_bot_ammo_topup_radius("ss_bot_ammo_topup_radius", "400", 0,
	"How far (u) a Survivor detours for a top-up (see ss_bot_ammo_topup_threshold). 0 = off.");
ConVar ss_bot_suicider_pincer("ss_bot_suicider_pincer", "1", 0,
	"Suiciders sharing a target spread around it, wait until all are in position, then rush together (needs waypoints).");
ConVar ss_bot_pincer_radius("ss_bot_pincer_radius", "450", 0,
	"Pincer: distance (u) from the target at which the attackers take position.");
ConVar ss_bot_pincer_wait_seconds("ss_bot_pincer_wait_seconds", "8", 0,
	"Pincer: longest the attackers take to get into position before they rush anyway.");
ConVar ss_bot_footstep_hearing_range("ss_bot_footstep_hearing_range", "800", 0,
	"Bots hear a sprinting enemy within this range (u), wherever they look. 0 = off.");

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
	m_iAmbushWp[client]           = -1;
	m_iPincerWp[client]           = -1;
	m_iPincerUntil[client]        = 0;
	m_bPincerReady[client]        = false;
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
	// victim, and recovery would release the detonation. Unless a wall is
	// between them: then pressing on gets nowhere (ss_greenFog hedges).
	int tgt = m_iCurrentTarget[client];
	edict_t *te = (tgt > 0 && tgt < MAX_SS_PLAYERS) ? PEntityOfEntIndex(tgt) : NULL;
	IPlayerInfo *tpi = (te && !te->IsFree()) ? playerinfomanager->GetPlayerInfo(te) : NULL;
	if (tpi && !PlayerDead(tpi)
		&& WpDist(tpi->GetAbsOrigin(), pi->GetAbsOrigin()) < ss_bot_suicider_detonate_range.GetFloat() * 1.5f
		&& (m_bDetonating[client] || HasLineOfSight(client, tgt))) {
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
		if (m_bStuckBackoff[client]) {
			// Same spot again: pressing on failed, walk away from the blocker.
			cmd.viewangles.y = m_flStuckAwayYaw[client];
			cmd.sidemove     = m_iStuckStrafeDir[client] * 120.0f;
		} else {
			cmd.viewangles.y += 3.0f;
		}
		if (cmd.viewangles.y > 180.0f) cmd.viewangles.y -= 360.0f;

		if (m_iStuckRecoveryTicks[client] == 0) {
			m_iStuckFailCount[client] = 0;
			m_bStuckBackoff[client]   = false;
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
	// Horizontal only: hopping on the spot against a post isn't progress.
	float moved = sqrtf(dx*dx + dy*dy);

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
	float hitYaw     = 0.0f;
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
						hitYaw      = yaws[yo];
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
			// Stuck again where the last recovery started: it didn't help. Back
			// off from the blocker and route around the node the bot was heading for.
			int tick = gpGlobals->tickcount;
			bool repeat = tick - m_iLastStuckTick[client] < (int)(5.0f / TickInterval())
				&& WpDist(cur, m_vLastStuckPos[client]) < 96.0f;
			m_vLastStuckPos[client]  = cur;
			m_iLastStuckTick[client] = tick;
			m_bStuckBackoff[client]  = repeat;
			if (repeat) {
				m_flStuckAwayYaw[client] = hitPushable ? hitYaw + 180.0f
					: atan2f(-m_flMoveDirY[client], -m_flMoveDirX[client]) * 180.0f / (float)M_PI;
				if (m_flStuckAwayYaw[client] > 180.0f) m_flStuckAwayYaw[client] -= 360.0f;
				// The link from the node we're at to the one we can't reach is
				// bad (a ledge too high, a prop): no route uses it for a while.
				int to = m_iFollowingWaypoint[client];
				int from = (to >= 0 && to < m_iWaypointCount) ? Waypoints_FindNearest(cur) : -1;
				if (from >= 0 && from != to) Waypoints_BlockLink(from, to, 60.0f);
				m_iRepathTick[client] = 0;
			}
			{
				const char *blk = "?";
				edict_t *be = hitEntIdx > 0 ? PEntityOfEntIndex(hitEntIdx) : NULL;
				if (be && be->GetClassName()) blk = be->GetClassName();
				char blkJ[96];
				Tel("{\"t\":%d,\"ev\":\"stuck\",\"id\":%d,\"pos\":[%.0f,%.0f,%.0f],\"moved\":%.1f,"
					"\"prog\":%.1f,\"pushable\":%d,\"blocker\":%s,\"backoff\":%d}",
					gpGlobals->tickcount, client, cur.x, cur.y, cur.z, moved, progress,
					hitPushable ? 1 : 0, JsonStr(blk, blkJ, sizeof(blkJ)), repeat ? 1 : 0);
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

// Compute pitch/yaw from `fromPos` toward `toPos`.
void VectorToAngles(const Vector &delta, QAngle &out)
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

// View yaw in degrees: eye angles (what the bot really looks at), body angles as fallback.
float ViewYaw(int client, IPlayerInfo *pi)
{
	QAngle ang;
	if (!GetPlayerEyeAngles(client, ang)) ang = pi->GetAbsAngles();
	return ang.y;
}

// Is `pos` inside the bot's horizontal view cone (ss_bot_fov_deg)?
bool InViewCone(int client, IPlayerInfo *pi, const Vector &myPos, const Vector &pos)
{
	float yaw = ViewYaw(client, pi) * (float)M_PI / 180.0f;
	float dx = pos.x - myPos.x, dy = pos.y - myPos.y;
	float hd = sqrtf(dx*dx + dy*dy);
	if (hd < 1.0f) return true;
	float cosHalfFov = cosf(ss_bot_fov_deg.GetFloat() * 0.5f * (float)M_PI / 180.0f);
	return (dx * cosf(yaw) + dy * sinf(yaw)) / hd >= cosHalfFov;
}

// Horizontal speed (u/s) from m_vecVelocity; 0 if the offsets are unknown.
static float PlayerSpeed2D(edict_t *e)
{
	int ox = g_SSBotsPlugin.m_iVelXOffset, oy = g_SSBotsPlugin.m_iVelYOffset;
	CBaseEntity *ent = (e && e->GetUnknown()) ? e->GetUnknown()->GetBaseEntity() : NULL;
	if (!ent || ox == INVALID_OFFSET || oy == INVALID_OFFSET) return 0.0f;
	float vx = *(float *)((char *)ent + ox), vy = *(float *)((char *)ent + oy);
	return sqrtf(vx*vx + vy*vy);
}

// Move along world-space velocity (vx, vy) while the view (aim) stays where
// it is: project onto the view's forward and right axes.
static void SetMoveVec(CBotCmd &cmd, float vx, float vy)
{
	botmath::WorldToMove(cmd.viewangles.y, vx, vy, cmd.forwardmove, cmd.sidemove);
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

// Hop knee-high obstacles in the world-space move direction (vx, vy).
static void AutoJump(int client, int tick, const Vector &myPos, float vx, float vy, CBotCmd &cmd)
{
	float speed2 = vx*vx + vy*vy;
	if (ss_bot_autojump.GetInt() && speed2 > 2500.0f && ((client + tick) & 7) == 0) {
		float len = sqrtf(speed2);
		if (ObstacleNeedsJump(myPos, vx / len, vy / len))
			cmd.buttons |= IN_JUMP;
	}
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
	float steps = ss_bot_footstep_hearing_range.GetFloat();

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (i == client) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi) || pi->GetTeamIndex() != enemyTeam) continue;
		Vector p = pi->GetAbsOrigin();
		float d = WpDist(p, myPos);
		bool sensed = d <= hear;
		// Sprinting is loud: running speed is 190, sprint 320.
		if (!sensed && d <= steps && PlayerSpeed2D(e) > 250.0f) sensed = true;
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
// Whose memory of `enemy` the bot uses: its own, or a teammate's if fresher (team callouts).
int SSBotsPlugin::MemorySource(int client, int enemy)
{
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
	return src;
}

// Ticks since the bot (or the teammate it trusts) last sensed `enemy`.
int SSBotsPlugin::MemoryAge(int client, int enemy)
{
	return gpGlobals->tickcount - m_iLastSeenTick[MemorySource(client, enemy)][enemy];
}

bool SSBotsPlugin::GetBelievedPos(int client, int enemy, Vector &outPos)
{
	int src = MemorySource(client, enemy);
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
// Hearing gunfire, vantage points, team helpers
//======================================================================

// Entindex of a player's active weapon, 0 if unknown.
int SSBotsPlugin::GetActiveWeapon(int client)
{
	if (m_iActiveWeaponOffset == INVALID_OFFSET) return 0;
	edict_t *e = PEntityOfEntIndex(client);
	CBaseEntity *ent = (e && !e->IsFree() && e->GetUnknown()) ? e->GetUnknown()->GetBaseEntity() : NULL;
	if (!ent) return 0;
	unsigned int handle = *(unsigned int *)((char *)ent + m_iActiveWeaponOffset);
	int idx = (int)(handle & ((1 << 11) - 1)); // CHandle: low 11 bits = entindex
	edict_t *we = (idx > 0 && idx < MAX_EDICTS) ? PEntityOfEntIndex(idx) : NULL;
	return (we && !we->IsFree()) ? idx : 0;
}

int SSBotsPlugin::GetWeaponClip(int weapon)
{
	if (m_iClip1Offset == INVALID_OFFSET || weapon <= 0) return -1;
	edict_t *we = PEntityOfEntIndex(weapon);
	CBaseEntity *wep = (we && !we->IsFree() && we->GetUnknown()) ? we->GetUnknown()->GetBaseEntity() : NULL;
	if (!wep) return -1;
	int clip = *(int *)((char *)wep + m_iClip1Offset);
	return (clip >= 0 && clip < 1000) ? clip : -1;
}

// A shot shows up as the active weapon's clip going down (works for humans
// too). Enemies of the shooter within hearing range learn where it is.
void SSBotsPlugin::HearGunfire()
{
	float range = ss_bot_gunfire_hearing_range.GetFloat();
	int tick = gpGlobals->tickcount;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		IPlayerInfo *pi = (e && !e->IsFree()) ? playerinfomanager->GetPlayerInfo(e) : NULL;
		if (!pi || !pi->IsConnected() || PlayerDead(pi)) { m_iLastClipWeapon[i] = 0; continue; }
		int wep  = GetActiveWeapon(i);
		int clip = GetWeaponClip(wep);
		// Same weapon as last frame and fewer rounds: fired (a switch or reload doesn't count).
		bool fired = wep && wep == m_iLastClipWeapon[i] && clip >= 0 && clip < m_iLastClip[i];
		m_iLastClipWeapon[i] = wep;
		m_iLastClip[i]       = clip;
		if (!fired || range <= 0.0f) continue;

		Vector p = pi->GetAbsOrigin();
		int team = pi->GetTeamIndex(), heard = 0;
		for (int b = 1; b < MAX_SS_PLAYERS && b <= gpGlobals->maxClients; b++) {
			if (!m_bIsOurBot[b] || b == i) continue;
			edict_t *be = PEntityOfEntIndex(b);
			IPlayerInfo *bpi = (be && !be->IsFree()) ? playerinfomanager->GetPlayerInfo(be) : NULL;
			if (!bpi || PlayerDead(bpi)) continue;
			int bt = bpi->GetTeamIndex();
			if (bt == team || (bt != TEAM_SUICIDERS && bt != TEAM_SURVIVORS)) continue;
			if (WpDist(p, bpi->GetAbsOrigin()) > range) continue;
			m_iLastSeenTick[b][i] = tick;
			m_vLastSeenPos[b][i]  = p;
			heard++;
		}
		Tel("{\"t\":%d,\"ev\":\"gunfire\",\"id\":%d,\"pos\":[%.0f,%.0f,%.0f],\"heard\":%d}",
			tick, i, p.x, p.y, p.z, heard);
	}
}

// Nearest living teammate (humans included); 0 if none.
int SSBotsPlugin::NearestTeammate(int client, int team, const Vector &myPos, float &outDist, Vector &outPos)
{
	int best = 0;
	outDist = 1.0e18f;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (i == client) continue;
		edict_t *e = PEntityOfEntIndex(i);
		IPlayerInfo *pi = (e && !e->IsFree()) ? playerinfomanager->GetPlayerInfo(e) : NULL;
		if (!pi || PlayerDead(pi) || pi->GetTeamIndex() != team) continue;
		float d = WpDist(pi->GetAbsOrigin(), myPos);
		if (d < outDist) { outDist = d; best = i; outPos = pi->GetAbsOrigin(); }
	}
	return best;
}

// Best-scored vantage waypoint within ss_bot_vantage_radius, kept for 15s.
int SSBotsPlugin::PickVantage(int client, const Vector &myPos)
{
	int tick = gpGlobals->tickcount;
	int cur = m_iVantageWp[client];
	if (cur >= m_iWaypointCount) cur = -1;
	if (cur >= 0 && tick < m_iVantageUntil[client]) return cur;
	float radius = ss_bot_vantage_radius.GetFloat();
	int best = -1;
	float bestScore = -1.0f;
	for (int i = 0; i < m_iWaypointCount; i++) {
		if (m_flWpVantage[i] < 0.0f || m_WpLinkCount[i] == 0) continue; // not scored yet / unreachable
		float d = WpDist(m_Waypoints[i], myPos);
		if (d > radius) continue;
		float score = m_flWpVantage[i] - 0.1f * d / radius; // nearer wins near-ties
		if (score > bestScore) { bestScore = score; best = i; }
	}
	m_iVantageWp[client]    = best;
	m_iVantageUntil[client] = tick + (int)(15.0f / TickInterval());
	if (best >= 0)
		Tel("{\"t\":%d,\"ev\":\"vantage\",\"id\":%d,\"wp\":%d,\"score\":%.2f}",
			tick, client, best, m_flWpVantage[best]);
	return best;
}

// Hidden approach for a Suicider: a waypoint within ambush range of the
// target that the target can't see, behind it preferred. -1 = none (rush).
int SSBotsPlugin::PickAmbushWaypoint(int client, int target, const Vector &myPos, const Vector &tgtPos)
{
	edict_t *te = PEntityOfEntIndex(target);
	IPlayerInfo *tpi = te ? playerinfomanager->GetPlayerInfo(te) : NULL;
	if (!tpi || !enginetrace || m_iWaypointCount == 0) return -1;
	if (m_bWpGraphDirty) Waypoints_BuildGraph();
	float yaw = ViewYaw(target, tpi) * (float)M_PI / 180.0f;
	float fx = cosf(yaw), fy = sinf(yaw);
	float rushR = ss_bot_suicider_ambush_range.GetFloat();
	// Cheap score for every node, keep the best K; trace and route only those.
	const int K = 12;
	int cand[K]; float candScore[K]; int n = 0;
	for (int i = 0; i < m_iWaypointCount; i++) {
		if (m_WpLinkCount[i] == 0 || m_iWpComp[i] != m_iWpMainComp) continue;
		const Vector &w = m_Waypoints[i];
		float dx = w.x - tgtPos.x, dy = w.y - tgtPos.y;
		float hd = sqrtf(dx*dx + dy*dy);
		if (hd < rushR * 0.4f || hd > rushR) continue;
		float score = -(dx*fx + dy*fy) / hd - WpDist(w, myPos) / 2000.0f; // behind it, short detour
		if (n == K && score <= candScore[K - 1]) continue;
		int j = (n < K) ? n++ : K - 1;
		while (j > 0 && candScore[j - 1] < score) { cand[j] = cand[j - 1]; candScore[j] = candScore[j - 1]; j--; }
		cand[j] = i; candScore[j] = score;
	}
	CWaypointLinkFilter filter;
	for (int k = 0; k < n; k++) {
		Ray_t ray;
		ray.Init(tgtPos + Vector(0, 0, 64), m_Waypoints[cand[k]] + Vector(0, 0, 48));
		trace_t tr;
		enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
		if (tr.fraction >= 0.99f) continue; // in plain view
		if (Waypoints_NextOnPath(myPos, m_Waypoints[cand[k]]) == -1) continue;
		return cand[k];
	}
	return -1;
}

// Reachable waypoint about `radius` from the target in direction `angle` (rad).
int SSBotsPlugin::PickFlankWaypoint(const Vector &myPos, const Vector &tgtPos, float angle, float radius)
{
	if (m_iWaypointCount == 0) return -1;
	if (m_bWpGraphDirty) Waypoints_BuildGraph();
	float fx = cosf(angle), fy = sinf(angle);
	int best = -1;
	float bestScore = 1.0e18f;
	for (int i = 0; i < m_iWaypointCount; i++) {
		if (m_WpLinkCount[i] == 0 || m_iWpComp[i] != m_iWpMainComp) continue;
		const Vector &w = m_Waypoints[i];
		float dx = w.x - tgtPos.x, dy = w.y - tgtPos.y;
		float hd = sqrtf(dx*dx + dy*dy);
		if (hd < radius * 0.6f || hd > radius * 1.4f || fabsf(w.z - tgtPos.z) > 200.0f) continue;
		if ((dx*fx + dy*fy) / hd < 0.7f) continue; // within ~45 deg of the wanted side
		float score = fabsf(hd - radius) - 200.0f * (dx*fx + dy*fy) / hd;
		if (score < bestScore) { bestScore = score; best = i; }
	}
	if (best < 0 || Waypoints_NextOnPath(myPos, m_Waypoints[best]) == -1) return -1;
	// Prefer a spot the target can't see: retry with only hidden ones within 150u of the best.
	if (enginetrace) {
		CWaypointLinkFilter filter;
		Vector eye = tgtPos + Vector(0, 0, 64);
		int hidden = -1;
		float hBest = 1.0e18f;
		for (int i = 0; i < m_iWaypointCount; i++) {
			if (m_WpLinkCount[i] == 0 || m_iWpComp[i] != m_iWpMainComp) continue;
			float d = WpDist(m_Waypoints[i], m_Waypoints[best]);
			if (d > 150.0f || d >= hBest) continue;
			Ray_t ray;
			ray.Init(eye, m_Waypoints[i] + Vector(0, 0, 48));
			trace_t tr;
			enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
			if (tr.fraction < 0.99f) { hidden = i; hBest = d; }
		}
		if (hidden >= 0 && Waypoints_NextOnPath(myPos, m_Waypoints[hidden]) != -1) best = hidden;
	}
	return best;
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
			// A fresh contact beats a remembered spot: an old memory that looks
			// closer led to A->B->A flip-flops (walk to B's empty spot, forget, back).
			const int fresh = 16; // perception refreshes every 4 ticks
			bool keepFresh = perception && MemoryAge(client, cur) <= fresh && MemoryAge(client, target) > fresh;
			if (age < ss_bot_target_hold_ticks.GetInt() || !muchCloser || keepFresh) {
				target = cur;
				dist   = curDist;
			}
		}
	}

	// A pincer needs everyone on the same target: keep it while it is still known.
	if (m_iPincerUntil[client] && target != m_iCurrentTarget[client] && targetable(m_iCurrentTarget[client]))
		target = m_iCurrentTarget[client];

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
			bool tooLong = now - m_flSeekStartTime[client] > (m_bSeekTopup[client] ? 8.0f : 20.0f); // a top-up is optional
			// Ammo found on the way (bolts back above the threshold) ends the trip too.
			if (gone || reached || tooLong
				|| bolts > (m_bSeekTopup[client] ? ss_bot_ammo_topup_threshold.GetInt() : threshold)) {
				if (reached || tooLong) {
					IgnorePickup(client, seek, 30.0f);
				}
				Tel("{\"t\":%d,\"ev\":\"ammo_drop\",\"id\":%d,\"ent\":%d,\"why\":\"%s\",\"bolts\":%d}",
					tick, client, seek, gone ? "gone" : reached ? "reached" : tooLong ? "timeout" : "full", bolts);
				m_iSeekingPickupEnt[client] = 0;
			}
		}

		// Low ammo but no target pickup? Search for one. Running lowish: grab
		// one close by (checked twice a second, the scan walks all entities).
		bool low   = bolts <= threshold;
		bool topup = !low && bolts <= ss_bot_ammo_topup_threshold.GetInt()
			&& ss_bot_ammo_topup_radius.GetFloat() > 0.0f && (tick + client) % 33 == 0;
		if (m_iSeekingPickupEnt[client] == 0 && (low || topup)) {
			Vector pickPos;
			int ent = FindNearestEntityByClassnamePrefix("item_ammo_", myPos,
				low ? ss_bot_ammo_search_radius.GetFloat() : ss_bot_ammo_topup_radius.GetFloat(), pickPos, client);
			if (ent <= 0 && bolts == 0) // empty: any pickup on the map beats none
				ent = FindNearestEntityByClassnamePrefix("item_ammo_", myPos, 0.0f, pickPos, client);
			if (ent > 0) {
				m_iSeekingPickupEnt[client] = ent;
				m_vSeekingPickupPos[client] = pickPos;
				m_flSeekStartTime[client]   = now;
				m_iRepathTick[client]       = 0;
				m_bSeekTopup[client]        = !low;
				Tel("{\"t\":%d,\"ev\":\"ammo_seek\",\"id\":%d,\"ent\":%d,\"bolts\":%d,\"topup\":%d,\"pos\":[%.0f,%.0f,%.0f]}",
					tick, client, ent, bolts, low ? 0 : 1, pickPos.x, pickPos.y, pickPos.z);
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
			AutoJump(client, tick, myPos, dx * speed, dy * speed, cmd);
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
			// No enemy known: stay with the group (team tactics), else take up a
			// nearby vantage point; once there, hold and sweep the view.
			Vector goal;
			bool move = false;
			if (ss_bot_team_tactics.GetInt()) {
				float md;
				int mate = NearestTeammate(client, team, myPos, md, goal);
				move = mate && md > ss_bot_survivor_group_distance.GetFloat();
			}
			if (!move && ss_bot_survivor_vantage.GetInt() && ss_bot_waypoints_enabled.GetInt() && m_iWaypointCount > 0) {
				int v = PickVantage(client, myPos);
				if (v >= 0 && WpDist(m_Waypoints[v], myPos) > ss_bot_waypoint_reach_distance.GetFloat()) {
					goal = m_Waypoints[v];
					move = true;
				}
			}
			if (move) {
				Vector moveTo = goal;
				NavigateToward(client, team, myPos, goal, moveTo);
				float dx, dy;
				if (FlatDir(myPos, moveTo, dx, dy)) {
					VectorToAngles(Vector(dx, dy, 0.0f), cmd.viewangles);
					float speed = ss_bot_survivor_advance_speed.GetFloat() * skillSpeed;
					SetMoveVec(cmd, dx * speed, dy * speed);
					m_Dbg[client].vx = dx * speed;
					m_Dbg[client].vy = dy * speed;
					m_flMoveDirX[client] = dx; m_flMoveDirY[client] = dy; m_iMoveDirTick[client] = tick;
					AutoJump(client, tick, myPos, dx * speed, dy * speed, cmd);
				}
				m_flLastForwardmove[client] = cmd.forwardmove;
				m_flLastSidemove[client]    = cmd.sidemove;
				SendBotCmd(client, ctrl, cmd, BOTSTATE_HOLD);
				return;
			}
			// Hold: sweep the view to spot attackers.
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
		if (team == TEAM_SUICIDERS && m_iAmbushWp[client] >= 0) {
			// routed to the ambush spot below
		} else if (ss_bot_waypoint_skip_los.GetInt() && visible && !RouteNeedsJump(client, myPos, tgtPos)) {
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

			// Pincer: Suiciders sharing a target spread around it (the first one
			// keeps its side, the others take the rest), wait until all are in
			// position, then rush together.
			bool pincerHold = false, sneak = false;
			if (ss_bot_suicider_pincer.GetInt() && !m_bDetonating[client]
				&& ss_bot_waypoints_enabled.GetInt() && m_iWaypointCount > 0) {
				float R = ss_bot_pincer_radius.GetFloat();
				// Only attackers already near the target: far ones made the others wait in vain.
				float nearR = R * 3.5f;
				int att[MAX_SS_PLAYERS], k = 0, rank = 0;
				for (int m = 1; m < MAX_SS_PLAYERS && m <= gpGlobals->maxClients; m++) {
					if (!m_bIsOurBot[m] || m_iCurrentTarget[m] != target) continue;
					if (m != client) {
						edict_t *me = PEntityOfEntIndex(m);
						IPlayerInfo *mpi = (me && !me->IsFree()) ? playerinfomanager->GetPlayerInfo(me) : NULL;
						if (!mpi || PlayerDead(mpi) || mpi->GetTeamIndex() != TEAM_SUICIDERS || m_bDetonating[m]) continue;
						if (WpDist(mpi->GetAbsOrigin(), realPos) > nearR) continue;
					} else rank = k;
					att[k++] = m;
				}
				int &pw = m_iPincerWp[client];
				bool go = m_iPincerGo[target] && tick - m_iPincerGo[target] < (int)(2.0f / TickInterval());
				bool leave = false;
				if (k >= 2 && !go && !m_iPincerUntil[client] && tick >= m_iPincerCooldown[client]
					&& realDist > R * 1.3f && realDist <= nearR) {
					m_iPincerUntil[client] = tick + (int)(ss_bot_pincer_wait_seconds.GetFloat() / TickInterval());
					m_bPincerReady[client] = false;
					m_iAmbushWp[client]    = -1;
					pw = -1;
					if (rank > 0) {
						edict_t *le = PEntityOfEntIndex(att[0]);
						Vector lp = playerinfomanager->GetPlayerInfo(le)->GetAbsOrigin();
						float a = atan2f(lp.y - realPos.y, lp.x - realPos.x) + rank * 2.0f * (float)M_PI / k;
						pw = PickFlankWaypoint(myPos, realPos, a, R);
						if (pw < 0) { m_iPincerUntil[client] = 0; m_iPincerCooldown[client] = tick + (int)(3.0f / TickInterval()); }
					}
					if (m_iPincerUntil[client]) {
						m_iRepathTick[client] = 0;
						Tel("{\"t\":%d,\"ev\":\"pincer\",\"id\":%d,\"tgt\":%d,\"rank\":%d,\"n\":%d,\"wp\":%d,\"rd\":%.0f}",
							tick, client, target, rank, k, pw, realDist);
					}
				} else if (m_iPincerUntil[client] && (k < 2 || go)) leave = true;
				if (m_iPincerUntil[client] && !leave) {
					bool ready = rank == 0 ? realDist <= R * 1.15f
						: pw >= 0 && pw < m_iWaypointCount
						  && WpDist(m_Waypoints[pw], myPos) < ss_bot_waypoint_reach_distance.GetFloat() * 1.5f;
					m_bPincerReady[client] = ready;
					bool all = ready;
					for (int j = 0; j < k && all; j++)
						if (att[j] != client && m_iPincerUntil[att[j]] && !m_bPincerReady[att[j]]) all = false;
					const char *why = all ? "ready"
						: tick >= m_iPincerUntil[client] ? "timeout"
						: realDist < R * 0.5f ? "close"
						: (rank > 0 && pw >= m_iWaypointCount) ? "graph" : NULL;
					if (why) {
						m_iPincerGo[target] = tick;
						Tel("{\"t\":%d,\"ev\":\"pincer_go\",\"id\":%d,\"tgt\":%d,\"why\":\"%s\",\"n\":%d}",
							tick, client, target, why, k);
						leave = true;
					} else {
						sneak = true;
						// Standing still in the target's view only gets us shot: wait out of sight.
						bool seen = visible && InViewCone(target, tgtPI, realPos, myPos);
						if (ready && seen) {
							sneak = false; // carry on as a normal approach
						} else if (ready) {
							pincerHold = true;
							vx = vy = 0.0f;
						} else if (rank > 0) {
							moveTarget = m_Waypoints[pw];
							NavigateToward(client, team, myPos, m_Waypoints[pw], moveTarget);
							FlatDir(myPos, moveTarget, mdx, mdy);
							vx = mdx * speed;
							vy = mdy * speed;
							useWaypoint = true;
						}
						if (sneak) m_bProgressIntent[client] = false;
					}
				}
				if (leave) {
					pw = -1;
					m_iPincerUntil[client]    = 0;
					m_bPincerReady[client]    = false;
					m_iPincerCooldown[client] = tick + (int)(6.0f / TickInterval()); // committed
					m_iRepathTick[client]     = 0;
				}
			}

			// Seen from afar: sneak to a spot the target can't see (behind it if
			// possible), rush once in range, there, or when the target looks away.
			if (ss_bot_suicider_ambush.GetInt() && !m_bDetonating[client] && !m_iPincerUntil[client]
				&& ss_bot_waypoints_enabled.GetInt() && m_iWaypointCount > 0) {
				float rushR = ss_bot_suicider_ambush_range.GetFloat();
				int &aw = m_iAmbushWp[client];
				bool watched = visible && InViewCone(target, tgtPI, realPos, myPos);
				if (aw < 0 && watched && realDist > rushR * 1.2f && tick >= m_iAmbushCooldown[client]) {
					aw = PickAmbushWaypoint(client, target, myPos, realPos);
					m_iAmbushCooldown[client] = tick + (int)(3.0f / TickInterval()); // don't rescan every tick
					if (aw >= 0) {
						m_iAmbushUntil[client] = tick + (int)(10.0f / TickInterval());
						m_iAmbushLookAway[client] = tick;
						m_iRepathTick[client]  = 0;
						Tel("{\"t\":%d,\"ev\":\"ambush\",\"id\":%d,\"tgt\":%d,\"wp\":%d,\"rd\":%.0f}",
							tick, client, target, aw, realDist);
					}
				}
				if (aw >= 0) {
					if (InViewCone(target, tgtPI, realPos, myPos)) m_iAmbushLookAway[client] = tick;
					// Looking away for 0.5s, not a view flicker (strafe, aim noise).
					bool turned = tick - m_iAmbushLookAway[client] > (int)(0.5f / TickInterval());
					const char *why = aw >= m_iWaypointCount ? "graph"
						: realDist <= rushR ? "range"
						: WpDist(m_Waypoints[aw], myPos) < ss_bot_waypoint_reach_distance.GetFloat() ? "reached"
						: tick >= m_iAmbushUntil[client] ? "timeout"
						: turned ? "turned" : NULL;
					if (why) {
						Tel("{\"t\":%d,\"ev\":\"rush\",\"id\":%d,\"tgt\":%d,\"why\":\"%s\",\"rd\":%.0f}",
							tick, client, target, why, realDist);
						aw = -1;
						m_iAmbushCooldown[client] = tick + (int)(6.0f / TickInterval()); // committed
						m_iRepathTick[client]     = 0;
					} else {
						moveTarget = m_Waypoints[aw];
						NavigateToward(client, team, myPos, m_Waypoints[aw], moveTarget);
						FlatDir(myPos, moveTarget, mdx, mdy);
						vx = mdx * speed;
						vy = mdy * speed;
						useWaypoint = true; // no zigzag on the way
						m_bProgressIntent[client] = false;
					}
				}
			}

			// Team tactics: far ahead of the pack -> wait for it, aim stays on the target.
			bool packWait = false;
			if (ss_bot_team_tactics.GetInt() && !m_bDetonating[client] && realDist > 600.0f) {
				float mateDist = 1.0e18f;
				for (int m = 1; m < MAX_SS_PLAYERS && m <= gpGlobals->maxClients; m++) {
					if (m == client || !m_bIsOurBot[m]) continue;
					edict_t *me = PEntityOfEntIndex(m);
					IPlayerInfo *mpi = (me && !me->IsFree()) ? playerinfomanager->GetPlayerInfo(me) : NULL;
					if (!mpi || PlayerDead(mpi) || mpi->GetTeamIndex() != TEAM_SUICIDERS) continue;
					float d = WpDist(mpi->GetAbsOrigin(), tgtPos);
					if (d < mateDist) mateDist = d;
				}
				bool ahead = mateDist < 1.0e17f && mateDist - dist > ss_bot_pack_lead.GetFloat();
				if (!ahead) m_iPackWaitStart[client] = 0;
				else {
					if (!m_iPackWaitStart[client]) m_iPackWaitStart[client] = tick;
					packWait = tick - m_iPackWaitStart[client]
						< (int)(ss_bot_pack_wait_seconds.GetFloat() / TickInterval());
				}
				if (packWait) {
					vx = vy = 0.0f;
					m_bProgressIntent[client] = false;
				}
			}

			// Weave while closing in on a target that can shoot back.
			float zig = ss_bot_suicider_zigzag.GetFloat();
			if (zig > 0.0f && visible && !useWaypoint && !packWait && !pincerHold
				&& dist > ss_bot_suicider_detonate_range.GetFloat() * 1.5f) {
				int period = ss_bot_suicider_zigzag_ticks.GetInt();
				if (period < 10) period = 10;
				float phase = 2.0f * (float)M_PI * (float)((tick + m_iRouteSeed[client]) % period) / (float)period;
				float lat = zig * sinf(phase);
				vx += -mdy * lat;
				vy +=  mdx * lat;
			}

			// No sprint while sneaking up: sprinting is loud (ss_bot_footstep_hearing_range).
			if (ss_bot_suicider_sprint.GetInt() && !sneak && m_iAmbushWp[client] < 0
				&& dist <= ss_bot_suicider_sprint_range.GetFloat())
				cmd.buttons |= IN_SPEED;

			// Once committed, keep the trigger held: releasing it (target switch,
			// a blocked view for a tick) aborts the detonation.
			float detRange = ss_bot_suicider_detonate_range.GetFloat();
			if (realDist > detRange * 2.0f) m_bDetonating[client] = false;
			// A pushable prop (bush, crate) between us is no cover from the blast:
			// without this, bot and target stood face to face forever on ss_greenFog.
			bool blastClear = canFire;
			if (!blastClear && realDist <= detRange && enginetrace) {
				Ray_t ray;
				ray.Init(myPos + Vector(0, 0, 48), realPos + Vector(0, 0, 48));
				CWaypointLinkFilter filter;
				trace_t tr;
				enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
				blastClear = tr.fraction >= 0.99f;
			}
			if (!m_bDetonating[client] && realDist <= detRange && ReactionReady(client) && blastClear) {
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

	AutoJump(client, tick, myPos, vx, vy, cmd);

	// Remember intent for next-frame stuck detection.
	m_flLastForwardmove[client] = cmd.forwardmove;
	m_flLastSidemove[client]    = cmd.sidemove;

	SendBotCmd(client, ctrl, cmd, target ? BOTSTATE_COMBAT : BOTSTATE_SEARCH);
}

