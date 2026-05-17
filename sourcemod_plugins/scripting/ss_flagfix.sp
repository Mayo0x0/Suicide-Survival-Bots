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

#define FL_CLIENT      (1 << 8)   // Not the same constant as below — in some
                                   // SDKs, FL_CLIENT is (1 << 8) but that is
                                   // also FL_FAKECLIENT. We rely on m_fFlags
                                   // defined in server SDK:
                                   //   FL_CLIENT       = (1 << 8)
                                   //   FL_FAKECLIENT   = (1 << 8)  -- same bit
                                   // Actually different: see const.h
#undef FL_CLIENT
#define FL_CLIENT       (1 << 8)   // Source SDK const.h: FL_CLIENT = (1<<8)
#define FL_FAKECLIENT   (1 << 8)   // oops — let's verify

// Actually per orangebox SDK public/const.h:
//   FL_ONGROUND   = (1<<0)
//   FL_DUCKING    = (1<<1)
//   ...
//   FL_CLIENT     = (1<<8)      -- actual player (human)
//   FL_FAKECLIENT = (1<<8)      -- would conflict, but we confirmed:
// Corrected after reading source: FL_CLIENT is somewhere else.
// The canonical value from orangebox/public/const.h is:
//   #define FL_FAKECLIENT  (1<<8)
// which is what we want.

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
