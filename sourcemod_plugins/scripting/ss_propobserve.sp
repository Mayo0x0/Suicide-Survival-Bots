// ss_propobserve.sp
//
// Watches a specific prop entity each tick and logs every change to its
// physics-relevant fields. Use this to record what changes when a HUMAN
// pushes the prop, then compare to what happens (or doesn't) when a bot
// pushes it.
//
// Usage:
//   ss_propobserve              -- pick nearest prop_physics* in front of you
//   ss_propobserve <entindex>   -- watch a specific entindex
//   ss_propobserve_stop         -- stop watching
//   ss_propobserve_status       -- show what's currently being watched
//
// Output goes to addons/sourcemod/logs/ AND to the in-game server console
// (server-host can see it directly).
//
// Compile: spcomp.exe ss_propobserve.sp

#pragma semicolon 1
#pragma newdecls required

#include <sourcemod>
#include <sdktools>

#define TICK_INTERVAL 0.0334  // ~30 Hz - fine-grained capture

public Plugin myinfo = {
	name        = "SS Prop Observer",
	author      = "ss_bots",
	description = "Records all physics-state changes on a chosen prop, for forensic comparison human-push vs bot-push",
	version     = "1.0.0",
	url         = ""
};

int g_iWatchedRef = INVALID_ENT_REFERENCE;
float g_vLastOrigin[3];
float g_vLastVelocity[3];
float g_vLastAngles[3];
float g_vLastAngVelocity[3];
bool  g_bHaveBaseline = false;
int   g_iTickCounter = 0;

public void OnPluginStart()
{
	RegConsoleCmd("ss_propobserve",        Cmd_Observe);
	RegConsoleCmd("ss_propobserve_stop",   Cmd_Stop);
	RegConsoleCmd("ss_propobserve_status", Cmd_Status);
	RegConsoleCmd("ss_propobserve_nearby", Cmd_Nearby);
	RegConsoleCmd("ss_propobserve_aim",    Cmd_AimTrace);

	CreateTimer(TICK_INTERVAL, Timer_Watch, _, TIMER_REPEAT);
}

// On a listen server the host's in-game `~` console often routes commands
// through the server (client=0). Fall back to the first real human client,
// which on a listen server is always the host.
int ResolveCaller(int client)
{
	if (client >= 1 && client <= MaxClients && IsClientInGame(client)) return client;
	for (int i = 1; i <= MaxClients; i++) {
		if (!IsClientInGame(i)) continue;
		if (IsFakeClient(i))    continue;
		return i; // listenserver host
	}
	return -1;
}

// Classes that we treat as "candidate prop" (lots of mods rename/extend).
// Anything that has m_vecOrigin AND can be moved (or even just observed).
bool IsCandidateProp(const char[] cls)
{
	if (StrContains(cls, "prop_physics") == 0)        return true;  // prop_physics, prop_physics_multiplayer, prop_physics_override
	if (StrContains(cls, "prop_dynamic") == 0)        return true;  // prop_dynamic, prop_dynamic_override
	if (StrContains(cls, "prop_ragdoll") == 0)        return true;
	if (StrEqual(cls, "func_physbox", false))         return true;
	if (StrEqual(cls, "func_physbox_multiplayer", false)) return true;
	if (StrEqual(cls, "func_breakable", false))       return true;
	if (StrEqual(cls, "func_breakable_surf", false))  return true;
	// SS-specific guesses — harmless if they don't exist
	if (StrContains(cls, "shrub", false) == 0)        return true;
	if (StrContains(cls, "bush", false) == 0)         return true;
	if (StrContains(cls, "tree", false) == 0)         return true;
	if (StrContains(cls, "ss_", false) == 0)          return true;
	return false;
}

// Find nearest candidate prop in front of the calling client.
int FindPropInFront(int client, float maxDist)
{
	if (client < 1 || !IsClientInGame(client)) return -1;

	float eye[3], ang[3], fwd[3];
	GetClientEyePosition(client, eye);
	GetClientEyeAngles(client, ang);
	GetAngleVectors(ang, fwd, NULL_VECTOR, NULL_VECTOR);
	NormalizeVector(fwd, fwd);

	int best = -1;
	float bestScore = 99999.0;

	int maxEnts = GetMaxEntities();
	for (int ent = MaxClients + 1; ent < maxEnts; ent++) {
		if (!IsValidEntity(ent)) continue;
		char cls[64];
		GetEntityClassname(ent, cls, sizeof(cls));
		if (!IsCandidateProp(cls)) continue;

		float propPos[3];
		GetEntPropVector(ent, Prop_Send, "m_vecOrigin", propPos);

		float toEnt[3];
		toEnt[0] = propPos[0] - eye[0];
		toEnt[1] = propPos[1] - eye[1];
		toEnt[2] = propPos[2] - eye[2];
		float dist = GetVectorLength(toEnt);
		if (dist > maxDist) continue;

		NormalizeVector(toEnt, toEnt);
		float dot = GetVectorDotProduct(fwd, toEnt);
		if (dot < 0.3) continue; // relaxed FOV (was 0.5)

		// Score: prefer close + in front (low dist, high dot)
		float score = dist - (dot * 200.0);
		if (score < bestScore) { bestScore = score; best = ent; }
	}
	return best;
}

// Trace from the client's eye and return whatever solid entity got hit.
int FindEntityUnderCrosshair(int client, float maxDist)
{
	if (client < 1 || !IsClientInGame(client)) return -1;

	float eye[3], ang[3], fwd[3], endPos[3];
	GetClientEyePosition(client, eye);
	GetClientEyeAngles(client, ang);
	GetAngleVectors(ang, fwd, NULL_VECTOR, NULL_VECTOR);
	NormalizeVector(fwd, fwd);
	endPos[0] = eye[0] + fwd[0] * maxDist;
	endPos[1] = eye[1] + fwd[1] * maxDist;
	endPos[2] = eye[2] + fwd[2] * maxDist;

	Handle tr = TR_TraceRayFilterEx(eye, endPos, MASK_SHOT, RayType_EndPoint,
		TraceFilter_NotClient, client);
	int hit = -1;
	if (TR_DidHit(tr)) hit = TR_GetEntityIndex(tr);
	delete tr;
	return hit;
}

public bool TraceFilter_NotClient(int ent, int contentsMask, any data)
{
	if (ent == view_as<int>(data)) return false;
	if (ent >= 1 && ent <= MaxClients) return false;
	return true;
}

// Diagnostic: list all entities near the client and their classnames.
public Action Cmd_Nearby(int client, int args)
{
	int caller = ResolveCaller(client);
	if (caller < 1) {
		ReplyToCommand(client, "[ss_propobserve] no real client in game to use as caller");
		return Plugin_Handled;
	}
	float eye[3];
	GetClientEyePosition(caller, eye);
	float maxDist = 300.0;
	if (args >= 1) {
		char arg[16]; GetCmdArg(1, arg, sizeof(arg));
		maxDist = StringToFloat(arg);
		if (maxDist <= 0.0) maxDist = 300.0;
	}

	ReplyToCommand(client, "[ss_propobserve] === nearby entities within %.0fu ===", maxDist);
	int count = 0;
	int maxEnts = GetMaxEntities();
	for (int ent = MaxClients + 1; ent < maxEnts; ent++) {
		if (!IsValidEntity(ent)) continue;
		float pos[3];
		if (!GetEntPropVector_Safe(ent, pos)) continue;
		float dx = pos[0]-eye[0], dy = pos[1]-eye[1], dz = pos[2]-eye[2];
		float dist = SquareRoot(dx*dx + dy*dy + dz*dz);
		if (dist > maxDist) continue;
		char cls[64];
		GetEntityClassname(ent, cls, sizeof(cls));
		ReplyToCommand(client, "  ent=%-4d dist=%6.1f cls=%s", ent, dist, cls);
		count++;
		if (count > 40) {
			ReplyToCommand(client, "  ... (more, truncated)");
			break;
		}
	}
	ReplyToCommand(client, "[ss_propobserve] %d entities in radius. Use ss_propobserve <entindex> to watch a specific one.", count);
	return Plugin_Handled;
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

public Action Cmd_Observe(int client, int args)
{
	int caller = ResolveCaller(client);
	int ent = -1;
	char chosenBy[32] = "";

	if (args >= 1) {
		char arg[16]; GetCmdArg(1, arg, sizeof(arg));
		ent = StringToInt(arg);
		Format(chosenBy, sizeof(chosenBy), "explicit-entindex");
	} else if (caller >= 1) {
		// 1st try: classname-prefix scan in front
		ent = FindPropInFront(caller, 400.0);
		if (ent > 0) Format(chosenBy, sizeof(chosenBy), "front-scan");
		// 2nd try: raw crosshair trace — works no matter the classname
		if (ent <= 0) {
			ent = FindEntityUnderCrosshair(caller, 400.0);
			if (ent > 0) Format(chosenBy, sizeof(chosenBy), "crosshair-trace");
		}
	} else {
		ReplyToCommand(client, "[ss_propobserve] no real client in game to use as caller");
		return Plugin_Handled;
	}

	if (ent <= 0 || !IsValidEntity(ent)) {
		ReplyToCommand(client, "[ss_propobserve] No valid entity found. Try: ss_propobserve_nearby — then ss_propobserve <entindex>");
		return Plugin_Handled;
	}
	char cls[64];
	GetEntityClassname(ent, cls, sizeof(cls));

	g_iWatchedRef    = EntIndexToEntRef(ent);
	g_bHaveBaseline  = false;
	g_iTickCounter   = 0;

	ReplyToCommand(client, "[ss_propobserve] watching ent=%d cls=%s (via %s) — push it now, all changes get logged",
		ent, cls, chosenBy);
	LogMessage("[ss_propobserve] ====== BEGIN OBSERVATION ent=%d cls=%s ======", ent, cls);
	PrintToServer("[ss_propobserve] watching ent=%d cls=%s", ent, cls);
	return Plugin_Handled;
}

// Standalone command: just trace what's under the crosshair and report it,
// without starting observation. Pure diagnostic.
public Action Cmd_AimTrace(int client, int args)
{
	int caller = ResolveCaller(client);
	if (caller < 1) {
		ReplyToCommand(client, "[ss_propobserve] no real client in game to use as caller");
		return Plugin_Handled;
	}
	int ent = FindEntityUnderCrosshair(caller, 600.0);
	if (ent <= 0) {
		ReplyToCommand(client, "[ss_propobserve] crosshair trace hit nothing (or world only) — caller=client%d", caller);
		return Plugin_Handled;
	}
	char cls[64];
	GetEntityClassname(ent, cls, sizeof(cls));
	float pos[3];
	GetEntPropVector_Safe(ent, pos);
	ReplyToCommand(client, "[ss_propobserve] crosshair → ent=%d cls=%s pos=(%.0f,%.0f,%.0f) (caller=client%d)",
		ent, cls, pos[0], pos[1], pos[2], caller);
	return Plugin_Handled;
}

public Action Cmd_Stop(int client, int args)
{
	if (g_iWatchedRef != INVALID_ENT_REFERENCE) {
		LogMessage("[ss_propobserve] ====== END OBSERVATION ======");
		PrintToServer("[ss_propobserve] stopped");
		g_iWatchedRef = INVALID_ENT_REFERENCE;
	}
	ReplyToCommand(client, "[ss_propobserve] stopped");
	return Plugin_Handled;
}

public Action Cmd_Status(int client, int args)
{
	if (g_iWatchedRef == INVALID_ENT_REFERENCE) {
		ReplyToCommand(client, "[ss_propobserve] not watching anything");
		return Plugin_Handled;
	}
	int ent = EntRefToEntIndex(g_iWatchedRef);
	if (ent == INVALID_ENT_REFERENCE) {
		ReplyToCommand(client, "[ss_propobserve] watched entity gone");
		g_iWatchedRef = INVALID_ENT_REFERENCE;
		return Plugin_Handled;
	}
	char cls[64];
	GetEntityClassname(ent, cls, sizeof(cls));
	float pos[3], vel[3];
	GetEntPropVector(ent, Prop_Send, "m_vecOrigin", pos);
	GetEntPropVector(ent, Prop_Data, "m_vecAbsVelocity", vel);
	ReplyToCommand(client, "[ss_propobserve] ent=%d cls=%s pos=(%.0f,%.0f,%.0f) vel=(%.0f,%.0f,%.0f)",
		ent, cls, pos[0], pos[1], pos[2], vel[0], vel[1], vel[2]);
	return Plugin_Handled;
}

public Action Timer_Watch(Handle timer)
{
	if (g_iWatchedRef == INVALID_ENT_REFERENCE) return Plugin_Continue;
	int ent = EntRefToEntIndex(g_iWatchedRef);
	if (ent == INVALID_ENT_REFERENCE || !IsValidEntity(ent)) {
		LogMessage("[ss_propobserve] watched entity gone, stopping");
		g_iWatchedRef = INVALID_ENT_REFERENCE;
		return Plugin_Continue;
	}

	g_iTickCounter++;

	float pos[3], vel[3], ang[3], angVel[3];
	GetEntPropVector(ent, Prop_Send, "m_vecOrigin",      pos);
	GetEntPropVector(ent, Prop_Data, "m_vecAbsVelocity", vel);
	GetEntPropVector(ent, Prop_Send, "m_angRotation",    ang);
	// Some props networking angular velocity — try, ignore if not present.
	angVel[0] = 0.0; angVel[1] = 0.0; angVel[2] = 0.0;
	if (HasEntProp(ent, Prop_Data, "m_vecAngVelocity"))
		GetEntPropVector(ent, Prop_Data, "m_vecAngVelocity", angVel);

	if (!g_bHaveBaseline) {
		g_vLastOrigin      = pos;
		g_vLastVelocity    = vel;
		g_vLastAngles      = ang;
		g_vLastAngVelocity = angVel;
		g_bHaveBaseline    = true;
		LogMessage("[ss_propobserve] T%-5d baseline pos=(%.1f,%.1f,%.1f) vel=(%.1f,%.1f,%.1f) ang=(%.1f,%.1f,%.1f)",
			g_iTickCounter, pos[0], pos[1], pos[2],
			vel[0], vel[1], vel[2], ang[0], ang[1], ang[2]);
		return Plugin_Continue;
	}

	// Detect significant change in any field.
	float posD  = GetVectorDistance(g_vLastOrigin,   pos);
	float velD  = GetVectorDistance(g_vLastVelocity, vel);
	float angD  = (FloatAbs(g_vLastAngles[0] - ang[0])
	             + FloatAbs(g_vLastAngles[1] - ang[1])
	             + FloatAbs(g_vLastAngles[2] - ang[2]));
	float aVelD = GetVectorDistance(g_vLastAngVelocity, angVel);

	bool changed = (posD > 0.05) || (velD > 0.5) || (angD > 0.5) || (aVelD > 0.5);
	if (!changed) return Plugin_Continue;

	LogMessage("[ss_propobserve] T%-5d dPos=%.2f pos=(%.1f,%.1f,%.1f) dVel=%.2f vel=(%.1f,%.1f,%.1f) dAng=%.2f angVelMag=%.2f",
		g_iTickCounter, posD, pos[0], pos[1], pos[2],
		velD, vel[0], vel[1], vel[2], angD, GetVectorLength(angVel));

	g_vLastOrigin      = pos;
	g_vLastVelocity    = vel;
	g_vLastAngles      = ang;
	g_vLastAngVelocity = angVel;
	return Plugin_Continue;
}
