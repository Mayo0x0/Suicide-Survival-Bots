// ss_botpush.sp  v2.5.0
//
// Helper for the VPhysics prop push in ss_bots_mm.
//
// Bots push props by adding velocity to the prop's IPhysicsObject, which
// lives in CBaseEntity::m_pPhysicsObject. That field is a FIELD_CUSTOM
// (DEFINE_PHYSPTR), and only SourceMod knows its datamap offset for SS's
// server.dll. This plugin looks the offset up once per map and hands it to
// the MM plugin (ss_bot_push_physoffset); the push loop itself runs there.
//
// Also greets human players with a short how-to.
//
// Compile: spcomp.exe ss_botpush.sp

#pragma semicolon 1
#pragma newdecls required

#include <sourcemod>

public Plugin myinfo = {
	name        = "SS Bot VPhysics Push (offset helper)",
	author      = "ss_bots",
	description = "Reports the m_pPhysicsObject datamap offset to ss_bots_mm, which pushes props for bots",
	version     = "2.5.0",
	url         = ""
};

public void OnPluginStart()
{
	// Keeps an existing cfg/sourcemod/plugin.ss_botpush.cfg working: the
	// ss_botpush_* cvars it sets now belong to ss_bots_mm.
	AutoExecConfig(true, "plugin.ss_botpush");
}

// Also runs on a late load while a map is up.
public void OnMapStart()
{
	// Worldspawn (entity 0) is a CBaseEntity; the offset is the same for every entity.
	int offset = FindDataMapInfo(0, "m_pPhysicsObject");
	if (offset <= 0) {
		LogError("[ss_botpush] m_pPhysicsObject not found in datamap; bots won't push props");
		return;
	}
	ServerCommand("ss_bot_push_physoffset %d", offset);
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
	PrintToChat(client, "\x04[SS Bots]\x01 v2.5.0 running. Type \x04ss_bot_help\x01 in console for commands.");
	PrintToChat(client, "\x04[SS Bots]\x01 Quick start: \x04ss_bot_add suicider\x01 / \x04ss_bot_add survivor\x01 / \x04ss_bot_kickall\x01");
	return Plugin_Stop;
}
