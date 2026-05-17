// ss_botpush.sp  v2.0.0
//
// Direct VPhysics push for bots.
//
// Why the rewrite: forensic observation (ss_propobserve) proved that
// prop_physics_multiplayer is moved ONLY through VPhysics — m_vecAbsVelocity
// stays at 0 the entire time a human pushes a bush. The only way to move
// these props is to apply a force to their IPhysicsObject directly via
// ApplyForceCenter() — exactly what CGameMovement::DoPushaway does internally.
//
// Architecture:
//   1. This SP plugin scans for bots that are moving forward against a
//      pushable prop (front trace).
//   2. For each such (bot, prop) pair we read m_pPhysicsObject from the
//      prop's datamap (works because Source 2007 declares this field with
//      DEFINE_PHYSPTR(m_pPhysicsObject) and SourceMod exposes it via
//      Prop_Data accessors).
//   3. We hand the pointer + a force vector to the MM plugin via the
//      'ss_bot_push_apply' console command (registered in ss_bots_mm.cpp),
//      which casts to IPhysicsObject* and calls ApplyForceCenter().
//
// Compile: spcomp.exe ss_botpush.sp

#pragma semicolon 1
#pragma newdecls required

#include <sourcemod>
#include <sdktools>

#define TICK_INTERVAL  0.0667

public Plugin myinfo = {
	name        = "SS Bot VPhysics Push",
	author      = "ss_bots",
	description = "Directly applies vphysics force to props that bots push against, via ss_bots_mm bridge",
	version     = "2.0.0",
	url         = ""
};

ConVar g_cvEnabled;
ConVar g_cvForce;          // magnitude of force applied per tick (kg*in/s) — fallback only
ConVar g_cvVelPerTick;     // velocity (u/s) added to prop each tick when bot is pushing
ConVar g_cvRadius;         // sphere radius around bot in which we push props
ConVar g_cvHeightOffset;   // height offset for "bot center" used in distance check
ConVar g_cvMinBotSpeed;    // bot must be moving this fast for push to engage (0 = always)
ConVar g_cvConeDot;        // dot threshold for "in front of bot": 0 = 180°, 0.5 = 120°, 0.7 = 90°
ConVar g_cvVertical;       // add a small upward velocity component (helps over small lips)
ConVar g_cvUseForce;       // 0 = AddVelocity (works), 1 = ApplyForceCenter (sleeping props ignore it)
ConVar g_cvMaxPushPerBot;  // safety cap: max props one bot pushes per tick
ConVar g_cvDebug;          // verbose log

// Stuck-recovery (per bot)
ConVar g_cvStuckMoveTicks; // tick count below stuck-move-threshold triggers 360°-push
ConVar g_cvStuckMoveMin;   // bot must move this many u/s to NOT be considered stuck

// Curb-hop (per prop)
ConVar g_cvCurbStuckTicks; // a pushed prop that hasn't moved for this many ticks gets a vertical boost
ConVar g_cvCurbBoost;      // upward velocity (u/s) applied to props that look stuck on a curb

// Per-bot stuck state
float g_vBotLastPos[MAXPLAYERS+1][3];
int   g_iBotStuckTicks[MAXPLAYERS+1];

// Per-prop "is this prop being pushed but not moving?" tracking (curb-hop).
// MAX_EDICTS is 2048 on Source 2007.
#define MAX_PROP_TRACK 2049
float g_vPropLastPos[MAX_PROP_TRACK][3];
int   g_iPropStuckTicks[MAX_PROP_TRACK];
int   g_iPropLastSeenTick[MAX_PROP_TRACK];
int   g_iCurrentTick = 0;

public void OnPluginStart()
{
	g_cvEnabled      = CreateConVar("ss_botpush_enabled",      "1",     "Master switch.");
	g_cvForce        = CreateConVar("ss_botpush_force",        "5000",  "Force magnitude per tick (only if ss_botpush_use_force=1).");
	g_cvVelPerTick   = CreateConVar("ss_botpush_vel_per_tick", "80",    "Velocity (u/s) to ADD to each prop in cone, each tick.");
	g_cvRadius       = CreateConVar("ss_botpush_radius",       "75",    "Sphere radius around bot. All pushable props inside the radius AND inside the front cone get pushed.");
	g_cvHeightOffset = CreateConVar("ss_botpush_height_off",   "24",    "Vertical offset added to bot origin for distance check (so we measure from chest, not feet).");
	g_cvMinBotSpeed  = CreateConVar("ss_botpush_min_bot_speed","20",    "Bot must move at least this u/s for push to engage. 0 = always push regardless of motion.");
	g_cvConeDot      = CreateConVar("ss_botpush_cone_dot",     "0.0",   "Cone aperture: 0.0 = 180° (everything in front), 0.5 = 120°, 0.7 = 90°. Lower = wider. Bot in stuck-recovery overrides to -1 (360°).");
	g_cvVertical     = CreateConVar("ss_botpush_vertical",     "0",     "Constant upward velocity component for every push (default 0). Use ss_botpush_curb_boost for smart curb-hop instead.");
	g_cvUseForce     = CreateConVar("ss_botpush_use_force",    "0",     "0 = AddVelocity (recommended). 1 = ApplyForceCenter (gets dampened in SS).");
	g_cvMaxPushPerBot= CreateConVar("ss_botpush_max_per_bot",  "8",     "Safety cap: max number of props one bot can push in a single tick.");
	g_cvDebug        = CreateConVar("ss_botpush_debug",        "0",     "Verbose log of push attempts.");

	g_cvStuckMoveTicks = CreateConVar("ss_botpush_stuck_ticks", "10",   "After this many consecutive ticks of barely-moving, switch to 360° push (radial unstuck). 10 ~= 0.67s.");
	g_cvStuckMoveMin   = CreateConVar("ss_botpush_stuck_min",   "20",   "Bot is 'stuck' if it moves less than this many u/s horizontally.");

	g_cvCurbStuckTicks = CreateConVar("ss_botpush_curb_ticks", "5",     "Pushed prop that displaces < 0.5u for this many ticks gets a one-time upward boost. 5 ~= 0.33s.");
	g_cvCurbBoost      = CreateConVar("ss_botpush_curb_boost", "200",   "Upward velocity (u/s) added to a prop suspected to be stuck on a curb. 0 = disabled.");

	RegConsoleCmd("ss_botpush_dumpptr",   Cmd_DumpPtr,
		"Dump m_pPhysicsObject pointer for an entity. Args: [entindex]");
	RegConsoleCmd("ss_botpush_push_here", Cmd_PushHere,
		"Apply a manual VPhysics push to the prop you're looking at. Args: [magnitude]");
	RegConsoleCmd("ss_botpush_vel_here",  Cmd_VelHere,
		"Directly set velocity on the prop you're looking at (bypasses force calc). Args: [speed]");
	RegConsoleCmd("ss_botpush_enable_here", Cmd_EnableHere,
		"EnableMotion(true)+Wake on prop you're looking at. Run this if prop is frozen.");
	RegConsoleCmd("ss_botpush_status",    Cmd_Status,
		"Show plugin status + cvars");

	CreateTimer(TICK_INTERVAL, Timer_PushTick, _, TIMER_REPEAT);

	AutoExecConfig(true, "plugin.ss_botpush");
}

// Show a welcome banner to real players when they connect, so they know the
// bot system is loaded and where to look for commands.
public void OnClientPutInServer(int client)
{
	if (IsFakeClient(client)) return;
	// Delay 3s so the player is past the loading screen and chat is visible.
	CreateTimer(3.0, Timer_Welcome, GetClientUserId(client));
}

public Action Timer_Welcome(Handle timer, int userid)
{
	int client = GetClientOfUserId(userid);
	if (client < 1 || !IsClientInGame(client)) return Plugin_Stop;
	PrintToChat(client, "\x04[SS Bots]\x01 v2.0.0 running. Type \x04ss_bot_help\x01 in console for commands.");
	PrintToChat(client, "\x04[SS Bots]\x01 Quick start: \x04ss_bot_add suicider\x01 / \x04ss_bot_add survivor\x01 / \x04ss_bot_kickall\x01");
	return Plugin_Stop;
}

// Resolve listenserver-host (commands routed via server-console come in as client=0)
int ResolveCaller(int client)
{
	if (client >= 1 && client <= MaxClients && IsClientInGame(client)) return client;
	for (int i = 1; i <= MaxClients; i++) {
		if (!IsClientInGame(i)) continue;
		if (IsFakeClient(i))    continue;
		return i;
	}
	return -1;
}

// Cache the m_pPhysicsObject datamap offset. It's a FIELD_CUSTOM (type=11)
// because of DEFINE_PHYSPTR(), so GetEntProp(...Prop_Data...) refuses it.
// We use FindDataMapInfo to get the offset, then GetEntData to read raw bytes.
// Offset is identical for all entities that derive from CBaseEntity, so we
// cache it after first successful lookup.
int g_iPhysObjOffset = -1;

int GetPhysicsObjectPtr(int ent)
{
	if (g_iPhysObjOffset < 0) {
		g_iPhysObjOffset = FindDataMapInfo(ent, "m_pPhysicsObject");
		if (g_iPhysObjOffset < 0) return 0;
	}
	return GetEntData(ent, g_iPhysObjOffset, 4);
}

bool HasPhysicsObjectField(int ent)
{
	if (g_iPhysObjOffset >= 0) return true; // already discovered, all CBaseEntity have it
	g_iPhysObjOffset = FindDataMapInfo(ent, "m_pPhysicsObject");
	return g_iPhysObjOffset >= 0;
}

//----------------------------------------------------------------------
// Public diagnostic commands
//----------------------------------------------------------------------

public Action Cmd_DumpPtr(int client, int args)
{
	int ent = -1;
	if (args >= 1) {
		char arg[16]; GetCmdArg(1, arg, sizeof(arg));
		ent = StringToInt(arg);
	} else {
		int caller = ResolveCaller(client);
		if (caller >= 1) ent = FindTargetProp(caller, 400.0);
	}
	if (ent <= 0 || !IsValidEntity(ent)) {
		ReplyToCommand(client, "[ss_botpush] usage: ss_botpush_dumpptr [entindex]  (or aim at a prop and call without arg)");
		return Plugin_Handled;
	}
	char cls[64]; GetEntityClassname(ent, cls, sizeof(cls));
	if (!HasPhysicsObjectField(ent)) {
		ReplyToCommand(client, "[ss_botpush] ent=%d cls=%s -- no m_pPhysicsObject in datamap (offset lookup failed)", ent, cls);
		return Plugin_Handled;
	}
	int ptr = GetPhysicsObjectPtr(ent);
	ReplyToCommand(client, "[ss_botpush] ent=%d cls=%s m_pPhysicsObject=0x%08X (%d) offset=%d", ent, cls, ptr, ptr, g_iPhysObjOffset);
	return Plugin_Handled;
}

public Action Cmd_PushHere(int client, int args)
{
	int caller = ResolveCaller(client);
	if (caller < 1) { ReplyToCommand(client, "[ss_botpush] no real client"); return Plugin_Handled; }

	int ent = FindTargetProp(caller, 400.0);
	if (ent <= 0) { ReplyToCommand(client, "[ss_botpush] no pushable prop in front (both trace and cone scan failed)"); return Plugin_Handled; }
	char cls[64]; GetEntityClassname(ent, cls, sizeof(cls));
	if (!HasPhysicsObjectField(ent)) {
		ReplyToCommand(client, "[ss_botpush] ent=%d cls=%s -- no vphysics field (offset lookup failed)", ent, cls);
		return Plugin_Handled;
	}
	int ptr = GetPhysicsObjectPtr(ent);
	if (ptr == 0) {
		ReplyToCommand(client, "[ss_botpush] ent=%d cls=%s -- m_pPhysicsObject is NULL (entity has no physobject)", ent, cls);
		return Plugin_Handled;
	}

	float mag = g_cvForce.FloatValue;
	if (args >= 1) {
		char arg[16]; GetCmdArg(1, arg, sizeof(arg));
		mag = StringToFloat(arg);
	}

	// Direction = caller_eye -> prop_origin (deterministic, never NaN).
	float eye[3], propPos[3], dir[3];
	GetClientEyePosition(caller, eye);
	if (!GetEntPropVector_Safe(ent, propPos)) {
		ReplyToCommand(client, "[ss_botpush] couldn't read prop origin");
		return Plugin_Handled;
	}
	dir[0] = propPos[0] - eye[0];
	dir[1] = propPos[1] - eye[1];
	dir[2] = 0.0; // horizontal only — prevents launching into sky
	float len = GetVectorLength(dir);
	if (len < 1.0) {
		ReplyToCommand(client, "[ss_botpush] you are inside the prop, abort");
		return Plugin_Handled;
	}
	dir[0] /= len;
	dir[1] /= len;

	float fx = dir[0] * mag;
	float fy = dir[1] * mag;
	float fz = g_cvVertical.FloatValue;

	if (!IsFiniteForce(fx, fy, fz)) {
		ReplyToCommand(client, "[ss_botpush] force came out NaN/Inf — aborting (dir=%.3f,%.3f mag=%.0f)",
			dir[0], dir[1], mag);
		return Plugin_Handled;
	}

	char fxs[24], fys[24], fzs[24];
	FloatToString(fx, fxs, sizeof(fxs));
	FloatToString(fy, fys, sizeof(fys));
	FloatToString(fz, fzs, sizeof(fzs));
	ServerCommand("ss_bot_push_wake %d", ptr);
	ServerCommand("ss_bot_push_apply %d %s %s %s", ptr, fxs, fys, fzs);
	ReplyToCommand(client, "[ss_botpush] PUSH ent=%d ptr=0x%08X force=(%.1f,%.1f,%.1f) (toward prop, horizontal)",
		ent, ptr, fx, fy, fz);
	return Plugin_Handled;
}

bool IsFiniteForce(float fx, float fy, float fz)
{
	// SourcePawn doesn't have isnan; use the property NaN != NaN.
	if (fx != fx || fy != fy || fz != fz) return false;
	// Reject absurd magnitudes (anything > 1e8 corrupts vphysics).
	if (fx > 1.0e8 || fx < -1.0e8) return false;
	if (fy > 1.0e8 || fy < -1.0e8) return false;
	if (fz > 1.0e8 || fz < -1.0e8) return false;
	return true;
}

public Action Cmd_VelHere(int client, int args)
{
	int caller = ResolveCaller(client);
	if (caller < 1) { ReplyToCommand(client, "[ss_botpush] no real client"); return Plugin_Handled; }
	int ent = FindTargetProp(caller, 400.0);
	if (ent <= 0) { ReplyToCommand(client, "[ss_botpush] no pushable prop in front"); return Plugin_Handled; }
	if (!HasPhysicsObjectField(ent)) {
		ReplyToCommand(client, "[ss_botpush] ent=%d no vphysics field", ent);
		return Plugin_Handled;
	}
	int ptr = GetPhysicsObjectPtr(ent);
	if (ptr == 0) { ReplyToCommand(client, "[ss_botpush] m_pPhysicsObject NULL"); return Plugin_Handled; }

	float speed = 300.0;
	if (args >= 1) { char arg[16]; GetCmdArg(1, arg, sizeof(arg)); speed = StringToFloat(arg); }

	float eye[3], propPos[3], dir[3];
	GetClientEyePosition(caller, eye);
	GetEntPropVector_Safe(ent, propPos);
	dir[0] = propPos[0] - eye[0];
	dir[1] = propPos[1] - eye[1];
	dir[2] = 0.0;
	float len = GetVectorLength(dir);
	if (len < 1.0) { ReplyToCommand(client, "[ss_botpush] inside prop"); return Plugin_Handled; }
	dir[0] /= len; dir[1] /= len;

	float vx = dir[0] * speed;
	float vy = dir[1] * speed;
	float vz = 0.0;
	char vxs[24], vys[24], vzs[24];
	FloatToString(vx, vxs, sizeof(vxs));
	FloatToString(vy, vys, sizeof(vys));
	FloatToString(vz, vzs, sizeof(vzs));
	ServerCommand("ss_bot_push_setvel %d %s %s %s", ptr, vxs, vys, vzs);
	ReplyToCommand(client, "[ss_botpush] SETVEL ent=%d ptr=0x%08X vel=(%.1f,%.1f,%.1f)",
		ent, ptr, vx, vy, vz);
	return Plugin_Handled;
}

public Action Cmd_EnableHere(int client, int args)
{
	int caller = ResolveCaller(client);
	if (caller < 1) { ReplyToCommand(client, "[ss_botpush] no real client"); return Plugin_Handled; }
	int ent = FindTargetProp(caller, 400.0);
	if (ent <= 0) { ReplyToCommand(client, "[ss_botpush] no pushable prop in front"); return Plugin_Handled; }
	if (!HasPhysicsObjectField(ent)) {
		ReplyToCommand(client, "[ss_botpush] ent=%d no vphysics field", ent);
		return Plugin_Handled;
	}
	int ptr = GetPhysicsObjectPtr(ent);
	if (ptr == 0) { ReplyToCommand(client, "[ss_botpush] m_pPhysicsObject NULL"); return Plugin_Handled; }

	ServerCommand("ss_bot_push_enable_motion %d", ptr);
	ServerCommand("ss_bot_push_diag_full %d", ptr);
	ReplyToCommand(client, "[ss_botpush] enabled motion on ent=%d ptr=0x%08X (see console for diag)", ent, ptr);
	return Plugin_Handled;
}

public Action Cmd_Status(int client, int args)
{
	ReplyToCommand(client, "[ss_botpush] enabled=%d mode=%s vel_per_tick=%.0f force=%.0f radius=%.0f height_off=%.0f min_speed=%.0f vertical=%.0f debug=%d",
		g_cvEnabled.IntValue,
		g_cvUseForce.BoolValue ? "force" : "velocity",
		g_cvVelPerTick.FloatValue,
		g_cvForce.FloatValue,
		g_cvRadius.FloatValue,
		g_cvHeightOffset.FloatValue, g_cvMinBotSpeed.FloatValue,
		g_cvVertical.FloatValue, g_cvDebug.IntValue);
	return Plugin_Handled;
}

//----------------------------------------------------------------------
// Per-tick bot push loop
//----------------------------------------------------------------------

// Get the bot's preferred push direction (horizontal, normalized).
// - If bot is actively moving fast enough: use velocity direction.
// - Else: fall back to eye-angle forward (where the bot WANTS to go).
//   This is what lets a stuck bot still push the prop blocking it.
bool GetBotPushDirection(int bot, float minSpeed, float outDir[3])
{
	float vel[3];
	GetEntPropVector(bot, Prop_Data, "m_vecVelocity", vel);
	float spd = SquareRoot(vel[0]*vel[0] + vel[1]*vel[1]);

	if (spd >= minSpeed && spd > 0.01) {
		outDir[0] = vel[0] / spd;
		outDir[1] = vel[1] / spd;
		outDir[2] = 0.0;
		return true;
	}
	// Velocity too small — use intended direction from eye angles
	float ang[3], fwd[3];
	GetClientEyeAngles(bot, ang);
	GetAngleVectors(ang, fwd, NULL_VECTOR, NULL_VECTOR);
	fwd[2] = 0.0; // strip vertical so we never push UP or DOWN against gravity
	float flen = SquareRoot(fwd[0]*fwd[0] + fwd[1]*fwd[1]);
	if (flen < 0.01) return false; // looking straight up or down
	outDir[0] = fwd[0] / flen;
	outDir[1] = fwd[1] / flen;
	outDir[2] = 0.0;
	return true;
}

// Per-prop curb-stuck tracker. Updates the per-prop history and returns
// the upward velocity boost (in u/s) we should add this tick. Returns 0
// when the prop is moving fine, returns the boost value (e.g., 200) once
// when the prop has been pushed for N ticks without displacing.
float GetPropCurbBoost(int ent, int curbTicks, float curbBoost)
{
	if (ent < 0 || ent >= MAX_PROP_TRACK) return 0.0;
	if (curbBoost <= 0.0) return 0.0;

	float curPos[3];
	if (!GetEntPropVector_Safe(ent, curPos)) return 0.0;

	// Reset tracking if we haven't seen this ent recently (entindex got reused)
	if (g_iCurrentTick - g_iPropLastSeenTick[ent] > 30) {
		g_iPropStuckTicks[ent] = 0;
	}

	float dx = curPos[0] - g_vPropLastPos[ent][0];
	float dy = curPos[1] - g_vPropLastPos[ent][1];
	float dz = curPos[2] - g_vPropLastPos[ent][2];
	float displ = SquareRoot(dx*dx + dy*dy + dz*dz);

	g_vPropLastPos[ent][0] = curPos[0];
	g_vPropLastPos[ent][1] = curPos[1];
	g_vPropLastPos[ent][2] = curPos[2];
	g_iPropLastSeenTick[ent] = g_iCurrentTick;

	if (displ < 0.5) {
		g_iPropStuckTicks[ent]++;
	} else {
		g_iPropStuckTicks[ent] = 0;
	}

	if (g_iPropStuckTicks[ent] >= curbTicks) {
		// One-shot boost: reset counter so we wait before boosting again
		g_iPropStuckTicks[ent] = 0;
		return curbBoost;
	}
	return 0.0;
}

public Action Timer_PushTick(Handle timer)
{
	if (!g_cvEnabled.BoolValue) return Plugin_Continue;

	float radius     = g_cvRadius.FloatValue;
	float heightOff  = g_cvHeightOffset.FloatValue;
	float minSpeed   = g_cvMinBotSpeed.FloatValue;
	float coneDot    = g_cvConeDot.FloatValue;
	float vertical   = g_cvVertical.FloatValue;
	bool  useForce   = g_cvUseForce.BoolValue;
	float forceMag   = g_cvForce.FloatValue;
	float velPerTick = g_cvVelPerTick.FloatValue;
	int   maxPerBot  = g_cvMaxPushPerBot.IntValue;
	bool  debug      = g_cvDebug.BoolValue;
	int   stuckTicks = g_cvStuckMoveTicks.IntValue;
	float stuckMin   = g_cvStuckMoveMin.FloatValue;
	int   curbTicks  = g_cvCurbStuckTicks.IntValue;
	float curbBoost  = g_cvCurbBoost.FloatValue;
	float radSq      = radius * radius;

	g_iCurrentTick++;

	int maxEnts = GetMaxEntities();

	for (int c = 1; c <= MaxClients; c++) {
		if (!IsClientInGame(c)) continue;
		if (!IsFakeClient(c))   continue;
		if (!IsPlayerAlive(c))  continue;

		// Bot center (chest-height) and forward-push direction.
		float botPos[3];
		GetClientAbsOrigin(c, botPos);
		botPos[2] += heightOff;

		// ----- Bot-stuck detection -----
		float dx = botPos[0] - g_vBotLastPos[c][0];
		float dy = botPos[1] - g_vBotLastPos[c][1];
		float botMoved = SquareRoot(dx*dx + dy*dy);
		g_vBotLastPos[c][0] = botPos[0];
		g_vBotLastPos[c][1] = botPos[1];
		g_vBotLastPos[c][2] = botPos[2];

		// Per-tick movement < threshold means barely-moving. Each tick is
		// ~0.0667s so botMoved < (stuckMin * 0.0667) = stuckMin/15 per tick.
		if (botMoved < stuckMin * 0.0667) {
			g_iBotStuckTicks[c]++;
		} else {
			g_iBotStuckTicks[c] = 0;
		}
		bool botIsStuck = (g_iBotStuckTicks[c] >= stuckTicks);

		float pushDir[3];
		if (!GetBotPushDirection(c, minSpeed, pushDir)) continue;

		// Pre-compute the velocity/force vector we'll send for ALL props.
		// All props in cone get the SAME push vector (bot's intended direction).
		float ax, ay;
		float magnitude = useForce ? forceMag : velPerTick;
		ax = pushDir[0] * magnitude;
		ay = pushDir[1] * magnitude;
		if (!IsFiniteForce(ax, ay, 0.0)) continue;

		// Stuck bot: widen the cone to full 360° to push surrounding props
		// away — this dislodges wedge configurations where the bot is
		// trapped between two props that flank it.
		float effectiveCone = botIsStuck ? -1.0 : coneDot;

		int pushedCount = 0;

		// Sweep all server entities, push every pushable prop inside
		// sphere(radius) AND in front cone (dot >= coneDot).
		for (int ent = MaxClients + 1; ent < maxEnts; ent++) {
			if (pushedCount >= maxPerBot) break;
			if (!IsValidEntity(ent)) continue;

			char cls[64];
			GetEntityClassname(ent, cls, sizeof(cls));
			if (!IsCandidatePropClass(cls)) continue;

			float propPos[3];
			if (!GetEntPropVector_Safe(ent, propPos)) continue;

			float toEnt[3];
			toEnt[0] = propPos[0] - botPos[0];
			toEnt[1] = propPos[1] - botPos[1];
			toEnt[2] = 0.0; // horizontal only
			float distSq = toEnt[0]*toEnt[0] + toEnt[1]*toEnt[1];
			if (distSq > radSq) continue;
			if (distSq < 0.01) continue; // bot is inside the prop, skip

			float dist = SquareRoot(distSq);
			float dot = (toEnt[0]*pushDir[0] + toEnt[1]*pushDir[1]) / dist;
			if (dot < effectiveCone) continue; // prop is behind / outside cone

			if (!HasPhysicsObjectField(ent)) continue;
			int ptr = GetPhysicsObjectPtr(ent);
			if (ptr == 0) continue;

			// Per-prop push direction logic:
			// - When bot is stuck (360° mode): push prop AWAY from bot (radial outward)
			// - Otherwise: push in bot's forward direction (same for all props)
			float pax, pay;
			if (botIsStuck) {
				// Radial outward: toEnt is normalized direction from bot to prop
				pax = (toEnt[0] / dist) * magnitude;
				pay = (toEnt[1] / dist) * magnitude;
			} else {
				pax = ax;
				pay = ay;
			}

			// Vertical boost: constant cvar value + curb-hop if prop is stuck
			float paz = vertical;
			float boost = GetPropCurbBoost(ent, curbTicks, curbBoost);
			if (boost > 0.0) paz += boost;

			char paxs[24], pays[24], pazs[24];
			FloatToString(pax, paxs, sizeof(paxs));
			FloatToString(pay, pays, sizeof(pays));
			FloatToString(paz, pazs, sizeof(pazs));

			if (useForce) {
				ServerCommand("ss_bot_push_apply %d %s %s %s", ptr, paxs, pays, pazs);
			} else {
				ServerCommand("ss_bot_push_setvel %d %s %s %s", ptr, paxs, pays, pazs);
			}
			pushedCount++;

			if (debug) {
				char bnm[32]; GetClientName(c, bnm, sizeof(bnm));
				LogMessage("[ss_botpush] bot=%s%s -> ent=%d cls=%s dist=%.0f dot=%.2f %s=(%.0f,%.0f,%.0f)%s",
					bnm, botIsStuck ? "[STUCK]" : "",
					ent, cls, dist, dot,
					useForce ? "force" : "addvel", pax, pay, paz,
					boost > 0.0 ? " [CURB-HOP]" : "");
			}
		}
	}
	return Plugin_Continue;
}

//----------------------------------------------------------------------
// Helpers: forward trace from bot / client
//----------------------------------------------------------------------

int TraceForwardFromBot(int bot, float maxDist, float heightOff)
{
	float start[3], end[3], ang[3], fwd[3];
	GetClientAbsOrigin(bot, start);
	start[2] += heightOff;

	GetClientEyeAngles(bot, ang);
	GetAngleVectors(ang, fwd, NULL_VECTOR, NULL_VECTOR);
	NormalizeVector(fwd, fwd);
	end[0] = start[0] + fwd[0] * maxDist;
	end[1] = start[1] + fwd[1] * maxDist;
	end[2] = start[2] + fwd[2] * maxDist;

	Handle tr = TR_TraceRayFilterEx(start, end, MASK_SHOT_HULL, RayType_EndPoint,
		TraceFilter_NotSelf, bot);
	int hit = -1;
	if (TR_DidHit(tr)) hit = TR_GetEntityIndex(tr);
	delete tr;
	if (hit <= MaxClients) return -1; // hit world or another player
	return hit;
}

int TraceForwardEntity(int caller, float maxDist)
{
	float start[3], end[3], ang[3], fwd[3];
	GetClientEyePosition(caller, start);
	GetClientEyeAngles(caller, ang);
	GetAngleVectors(ang, fwd, NULL_VECTOR, NULL_VECTOR);
	NormalizeVector(fwd, fwd);
	end[0] = start[0] + fwd[0] * maxDist;
	end[1] = start[1] + fwd[1] * maxDist;
	end[2] = start[2] + fwd[2] * maxDist;

	Handle tr = TR_TraceRayFilterEx(start, end, MASK_SHOT, RayType_EndPoint,
		TraceFilter_NotSelf, caller);
	int hit = -1;
	if (TR_DidHit(tr)) hit = TR_GetEntityIndex(tr);
	delete tr;
	if (hit <= MaxClients) return -1;
	return hit;
}

// Class-name + cone fallback (works on SS where TraceRay frequently misses
// prop_physics_multiplayer — they may have a collision group that doesn't
// match MASK_SHOT). This is the same approach that worked for ss_propobserve.
bool IsCandidatePropClass(const char[] cls)
{
	if (StrContains(cls, "prop_physics") == 0) return true;
	if (StrContains(cls, "prop_dynamic") == 0) return true;
	if (StrEqual(cls, "func_physbox", false))  return true;
	if (StrEqual(cls, "func_physbox_multiplayer", false)) return true;
	if (StrEqual(cls, "func_breakable", false)) return true;
	return false;
}

int FindPushablePropInFront(int caller, float maxDist, float minDot = 0.5)
{
	float eye[3], ang[3], fwd[3];
	GetClientEyePosition(caller, eye);
	GetClientEyeAngles(caller, ang);
	GetAngleVectors(ang, fwd, NULL_VECTOR, NULL_VECTOR);
	NormalizeVector(fwd, fwd);

	int best = -1;
	float bestScore = 99999.0;
	int maxEnts = GetMaxEntities();
	for (int ent = MaxClients + 1; ent < maxEnts; ent++) {
		if (!IsValidEntity(ent)) continue;
		char cls[64];
		GetEntityClassname(ent, cls, sizeof(cls));
		if (!IsCandidatePropClass(cls)) continue;

		float propPos[3];
		if (!GetEntPropVector_Safe(ent, propPos)) continue;

		float toEnt[3];
		toEnt[0] = propPos[0] - eye[0];
		toEnt[1] = propPos[1] - eye[1];
		toEnt[2] = propPos[2] - eye[2];
		float dist = GetVectorLength(toEnt);
		if (dist > maxDist) continue;

		NormalizeVector(toEnt, toEnt);
		float dot = GetVectorDotProduct(fwd, toEnt);
		if (dot < minDot) continue;

		float score = dist - (dot * 200.0);
		if (score < bestScore) { bestScore = score; best = ent; }
	}
	return best;
}

bool GetEntPropVector_Safe(int ent, float pos[3])
{
	if (HasEntProp(ent, Prop_Send, "m_vecOrigin")) {
		GetEntPropVector(ent, Prop_Send, "m_vecOrigin", pos);
		return true;
	}
	if (HasEntProp(ent, Prop_Data, "m_vecAbsOrigin")) {
		GetEntPropVector(ent, Prop_Data, "m_vecAbsOrigin", pos);
		return true;
	}
	return false;
}

// Best-effort: trace first (lets you pick a specific prop you're aimed at),
// then fall back to cone scan (works when MASK_SHOT misses bushes).
int FindTargetProp(int caller, float maxDist)
{
	int ent = TraceForwardEntity(caller, maxDist);
	if (ent > 0) return ent;
	return FindPushablePropInFront(caller, maxDist, 0.4);
}

public bool TraceFilter_NotSelf(int ent, int contentsMask, any data)
{
	if (ent == view_as<int>(data)) return false;
	return true;
}
