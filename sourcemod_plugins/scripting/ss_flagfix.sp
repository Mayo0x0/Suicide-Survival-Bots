// ss_flagfix.sp  -  Helper: set FL_FAKECLIENT on any fake client at connect
// time. Needed because Suicide Survival's engine bridge does not reliably set
// this flag on m_fFlags, which causes IBotManager::GetBotController() to
// return NULL (CBasePlayer::IsBot() returns false). Without a valid
// IBotController, our C++ Metamod plugin cannot drive the bot.
//
// Compile: spcomp.exe ss_flagfix.sp

#pragma semicolon 1
#pragma newdecls required

#include <sourcemod>

public Plugin myinfo = {
    name        = "SS Bot FakeClient Flag Fix",
    author      = "ss_bots",
    description = "Ensure FL_FAKECLIENT is set on m_fFlags for all fake clients",
    version     = "1.0.0",
    url         = ""
};

public void OnClientPutInServer(int client)
{
    if (!IsFakeClient(client)) return;

    int flags = GetEntProp(client, Prop_Data, "m_fFlags");
    int want  = (1 << 8);  // FL_FAKECLIENT

    if (!(flags & want)) {
        SetEntProp(client, Prop_Data, "m_fFlags", flags | want);
        LogMessage("[ss_flagfix] set FL_FAKECLIENT on client %d (was %d)",
            client, flags);
    } else {
        LogMessage("[ss_flagfix] client %d already has FL_FAKECLIENT (flags=%d)",
            client, flags);
    }
}
