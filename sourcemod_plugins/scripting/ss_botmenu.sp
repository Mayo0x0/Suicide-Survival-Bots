// ss_botmenu.sp  -  In-game menu for managing the bots.
//
//   ss_bot_menu     open / close the menu, e.g.  bind b ss_bot_menu
//
// Only drives the commands and cvars of the ss_bots_mm plugin. Every page has at
// most 7 entries: the mod binds the keys 1-7 only, so SourceMod's usual 8/9/0
// (back/next/exit) would not work.
//
// Needs gamedata/core.games/custom/suicidesurvival.txt, else the menu only shows
// up behind the ESC key. The client needs the fonts MenuTextFont and MenuItemFont in
// resource/ClientScheme.res, which the mod lacks: without them the menu is invisible.
//
// Compile: spcomp.exe ss_botmenu.sp

#pragma semicolon 1
#pragma newdecls required

#include <sourcemod>

#define TEAM_SUICIDERS 2
#define TEAM_SURVIVORS 3

public Plugin myinfo = {
    name        = "SS Bot Menu",
    author      = "ss_bots",
    description = "In-game menu for managing the bots",
    version     = "1.0.0",
    url         = ""
};

bool g_bOpen[MAXPLAYERS + 1];

public void OnPluginStart()
{
    LoadTranslations("ss_botmenu.phrases");
    RegConsoleCmd("ss_bot_menu", Cmd_Menu, "Open or close the bot menu (bind b ss_bot_menu)");
}

public void OnClientDisconnect(int client)
{
    g_bOpen[client] = false;
}

// The host of a listen server is always client 1; elsewhere admins only.
bool MayUse(int client)
{
    return (!IsDedicatedServer() && client == 1)
        || CheckCommandAccess(client, "ss_bot_menu", ADMFLAG_CONFIG, true);
}

Action Cmd_Menu(int client, int args)
{
    // The host's own commands can arrive as client 0; the host is always client 1.
    if (client == 0 && !IsDedicatedServer()) client = 1;
    if (client < 1 || !IsClientInGame(client)) {
        PrintToServer("[SS Bots] ss_bot_menu needs a player in the game.");
        return Plugin_Handled;
    }
    if (!MayUse(client)) {
        PrintToChat(client, "[SS Bots] %T", "No access", client);
    } else if (g_bOpen[client]) {
        g_bOpen[client] = false;
        CancelClientMenu(client);
        ClosePanel(client);
    } else {
        ShowPage(client, "main");
        PrintToServer("[SS Bots] bot menu for client %d: %s", client, g_bOpen[client] ? "open" : "could not be shown");
    }
    return Plugin_Handled;
}

// Cancelling a menu does not take it off the screen, an empty short one does.
void ClosePanel(int client)
{
    Panel p = new Panel();
    p.DrawText(" ");
    p.Send(client, Handler_Ignore, 1);
    delete p;
}

int Handler_Ignore(Menu menu, MenuAction action, int client, int item) { return 0; }

int CountBots(int team)
{
    int n = 0;
    for (int i = 1; i <= MaxClients; i++)
        if (IsBot(i) && GetClientTeam(i) == team) n++;
    return n;
}

bool IsBot(int i)
{
    return IsClientInGame(i) && IsFakeClient(i) && !IsClientSourceTV(i);
}

int CvarInt(const char[] name)
{
    ConVar cv = FindConVar(name);
    return cv == null ? 0 : cv.IntValue;
}

// ---- Pages -----------------------------------------------------------
// The info string of an entry is what DoAction() runs; a leading '>' opens a page.

void Entry(Menu m, int client, const char[] info, const char[] phrase, const char[] suffix = "")
{
    char text[128];
    Format(text, sizeof(text), "%T%s", phrase, client, suffix);
    m.AddItem(info, text);
}

void Toggle(Menu m, int client, const char[] cvar, const char[] phrase, const char[] command = "")
{
    char info[64], suffix[32];
    bool on = CvarInt(cvar) != 0;
    Format(info, sizeof(info), "%s %d", command[0] ? command : cvar, on ? 0 : 1);
    Format(suffix, sizeof(suffix), ": %T", on ? "On" : "Off", client);
    Entry(m, client, info, phrase, suffix);
}

void ShowPage(int client, const char[] page)
{
    Menu m = new Menu(Handler_Page);
    m.Pagination = MENU_NO_PAGINATION;
    m.ExitButton = false;
    m.SetTitle("%T\n ", "Title", client, CountBots(TEAM_SUICIDERS), CountBots(TEAM_SURVIVORS));

    if (StrEqual(page, "bots")) {
        Entry(m, client, "ss_bot_add suicider", "Add suicider");
        Entry(m, client, "ss_bot_add survivor", "Add survivor");
        Entry(m, client, "ss_bot_addmany 4 auto", "Add four");
        Entry(m, client, "kick 2", "Remove suicider");
        Entry(m, client, "kick 3", "Remove survivor");
        Entry(m, client, "ss_bot_kickall", "Remove all");
    } else if (StrEqual(page, "quota")) {
        int quota = CvarInt("ss_bot_quota");
        Entry(m, client, "ss_bot_quota 0", "Off", quota <= 0 ? "  <" : "");
        for (int n = 4; n <= 16; n += 4) {
            char info[32], text[64];
            Format(info, sizeof(info), "ss_bot_quota %d", n);
            Format(text, sizeof(text), "%T%s", "Players", client, n, quota == n ? "  <" : "");
            m.AddItem(info, text, n > MaxClients ? ITEMDRAW_DISABLED : ITEMDRAW_DEFAULT);
        }
        char team[16];
        ConVar cv = FindConVar("ss_bot_quota_team");
        if (cv != null) cv.GetString(team, sizeof(team));
        if (StrEqual(team, "suicider"))
            Entry(m, client, "ss_bot_quota_team survivor", "Team suicider");
        else if (StrEqual(team, "survivor"))
            Entry(m, client, "ss_bot_quota_team auto", "Team survivor");
        else
            Entry(m, client, "ss_bot_quota_team suicider", "Team auto");
    } else if (StrEqual(page, "skill")) {
        // Presets only set cvars; the reaction time tells them apart (30 / 15 / 5).
        int r = CvarInt("ss_bot_reaction_ticks");
        Entry(m, client, "ss_bot_preset easy", "Easy", r == 30 ? "  <" : "");
        Entry(m, client, "ss_bot_preset medium", "Medium", r == 15 ? "  <" : "");
        Entry(m, client, "ss_bot_preset hard", "Hard", r == 5 ? "  <" : "");
    } else if (StrEqual(page, "tactics")) {
        Toggle(m, client, "ss_bot_suicider_ambush", "Ambush");
        Toggle(m, client, "ss_bot_suicider_pincer", "Pincer");
        Toggle(m, client, "ss_bot_survivor_vantage", "Vantage");
        Toggle(m, client, "ss_bot_survivor_retreat", "Retreat");
        Toggle(m, client, "ss_bot_team_tactics", "Team tactics");
        Toggle(m, client, "ss_bot_perception", "Perception");
    } else if (StrEqual(page, "waypoints")) {
        Entry(m, client, "ss_waypoint_visible", "Show waypoints");
        Entry(m, client, "ss_bot_path", "Show routes");
        Entry(m, client, "ss_bot_trail", "Show trails");
        Entry(m, client, "ss_waypoint_generate", "Generate waypoints");
        Entry(m, client, "ss_waypoint_save", "Save waypoints");
        Entry(m, client, "ss_waypoint_reload", "Reload waypoints");
    } else {
        Entry(m, client, ">bots", "Add and remove");
        Entry(m, client, ">quota", "Fill server");
        Entry(m, client, ">skill", "Difficulty");
        Toggle(m, client, "ss_bot_ai_enabled", "Bot AI", "ss_bot_ai");
        Entry(m, client, ">tactics", "Tactics");
        Entry(m, client, ">waypoints", "Waypoints");
        Entry(m, client, "close", "Close");
    }
    // Back is always key 7 (an invisible spacer still takes up its key).
    if (!StrEqual(page, "main")) {
        while (m.ItemCount < 6) m.AddItem("", "", ITEMDRAW_NOTEXT);
        Entry(m, client, ">main", "Back");
    }
    // Remember the page for reopening it after an action.
    m.AddItem(page, "", ITEMDRAW_IGNORE);
    g_bOpen[client] = m.Display(client, MENU_TIME_FOREVER);
}

int Handler_Page(Menu menu, MenuAction action, int client, int item)
{
    if (action == MenuAction_End) {
        delete menu;
    } else if (action == MenuAction_Cancel) {
        // Also fires when another page replaces this one; ShowPage() sets it again after.
        g_bOpen[client] = false;
    } else if (action == MenuAction_Select) {
        char info[64], page[16];
        menu.GetItem(item, info, sizeof(info));
        menu.GetItem(menu.ItemCount - 1, page, sizeof(page));
        g_bOpen[client] = false;
        if (StrEqual(info, "close") || !MayUse(client)) return 0;
        if (info[0] == '>') {
            ShowPage(client, info[1]);
            return 0;
        }
        DoAction(client, info);
        // The command runs at the end of the frame: show the page with the new values after that.
        DataPack pack;
        CreateDataTimer(0.2, Timer_Reopen, pack, TIMER_FLAG_NO_MAPCHANGE);
        pack.WriteCell(GetClientUserId(client));
        pack.WriteString(page);
    }
    return 0;
}

Action Timer_Reopen(Handle timer, DataPack pack)
{
    char page[16];
    pack.Reset();
    int client = GetClientOfUserId(pack.ReadCell());
    pack.ReadString(page, sizeof(page));
    if (client > 0 && IsClientInGame(client) && !g_bOpen[client]) ShowPage(client, page);
    return Plugin_Stop;
}

void DoAction(int client, const char[] info)
{
    // The quota would undo any bot added or removed by hand.
    bool byHand = StrContains(info, "ss_bot_add") == 0 || StrContains(info, "kick") == 0
        || StrEqual(info, "ss_bot_kickall");
    if (byHand && CvarInt("ss_bot_quota") > 0) {
        ServerCommand("ss_bot_quota 0");
        if (client > 0) PrintToChat(client, "[SS Bots] %T", "Quota off", client);
    }
    if (StrContains(info, "kick ") == 0) {
        int team = StringToInt(info[5]);
        for (int i = MaxClients; i >= 1; i--) {
            if (IsBot(i) && GetClientTeam(i) == team) {
                ServerCommand("kickid %d", GetClientUserId(i));
                return;
            }
        }
        return;
    }
    ServerCommand("%s", info);
}
