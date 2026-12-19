/**
 * waypoints.cpp - waypoint storage, A* graph and routing, automatic generation, waypoint/route debug drawing.
 */

#include "bot_common.h"

//======================================================================
// Waypoint system
//======================================================================

void SSBotsPlugin::Waypoints_Clear()
{
	m_iWaypointCount = 0;
	m_bWpGraphDirty  = true;
	m_iWpBlockedCount = 0;
	m_iWpJumpCount    = 0;
	for (int i = 0; i < MAX_SS_PLAYERS; i++)
		m_iFollowingWaypoint[i] = -1;
}

static void MakeWaypointPath(char *out, size_t outlen, const char *mapName)
{
	// Store at <mod>/addons/ss_bots_mm/waypoints/<map>.txt
	char gameDir[256] = "";
	engine->GetGameDir(gameDir, sizeof(gameDir));
	if (gameDir[0]) {
		snprintf(out, outlen, "%s/addons/ss_bots_mm/waypoints/%s.txt",
			gameDir, mapName);
	} else {
		snprintf(out, outlen, "addons/ss_bots_mm/waypoints/%s.txt", mapName);
	}
}

bool SSBotsPlugin::Waypoints_LoadForMap(const char *mapName)
{
	Waypoints_Clear();
	if (!mapName || !*mapName) return false;

	char path[512];
	MakeWaypointPath(path, sizeof(path), mapName);

	FILE *fp = fopen(path, "r");
	if (!fp) {
		META_LOG(g_PLAPI, "[ss_bots] no waypoints for %s (%s)", mapName, path);
		return false;
	}
	char line[256];
	while (fgets(line, sizeof(line), fp)) {
		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
		float x, y, z;
		if (sscanf(line, "wp %f %f %f", &x, &y, &z) == 3) {
			if (m_iWaypointCount < MAX_WAYPOINTS) {
				m_Waypoints[m_iWaypointCount].Init(x, y, z);
				m_iWaypointCount++;
			}
		}
	}
	fclose(fp);
	META_LOG(g_PLAPI, "[ss_bots] loaded %d waypoints for %s", m_iWaypointCount, mapName);
	return true;
}

bool SSBotsPlugin::Waypoints_SaveForMap()
{
	if (!m_szLoadedMap[0]) return false;
	char path[512];
	MakeWaypointPath(path, sizeof(path), m_szLoadedMap);

	// Make sure directory exists.
	char gameDir[256] = "";
	engine->GetGameDir(gameDir, sizeof(gameDir));
	if (gameDir[0]) {
		char dir[512];
		snprintf(dir, sizeof(dir), "%s/addons", gameDir);            MKDIR(dir);
		snprintf(dir, sizeof(dir), "%s/addons/ss_bots_mm", gameDir); MKDIR(dir);
		snprintf(dir, sizeof(dir), "%s/addons/ss_bots_mm/waypoints", gameDir); MKDIR(dir);
	}

	FILE *fp = fopen(path, "w");
	if (!fp) {
		Msg("[ss_bots] Waypoints_SaveForMap: cannot open %s\n", path);
		return false;
	}
	fprintf(fp, "# Waypoints for %s (auto-generated)\n", m_szLoadedMap);
	fprintf(fp, "# Format: wp <x> <y> <z>\n");
	for (int i = 0; i < m_iWaypointCount; i++) {
		fprintf(fp, "wp %.1f %.1f %.1f\n",
			m_Waypoints[i].x, m_Waypoints[i].y, m_Waypoints[i].z);
	}
	fclose(fp);
	Msg("[ss_bots] Saved %d waypoints to %s\n", m_iWaypointCount, path);
	return true;
}

int SSBotsPlugin::Waypoints_AddAtPos(const Vector &pos)
{
	if (m_iWaypointCount >= MAX_WAYPOINTS) return -1;
	m_Waypoints[m_iWaypointCount] = pos;
	int idx = m_iWaypointCount;
	m_iWaypointCount++;
	m_bWpGraphDirty = true;
	return idx;
}

// Swap-remove: order in the file carries no meaning, so the last waypoint
// takes the freed slot. Indices shift, hence bots drop their current node.
bool SSBotsPlugin::Waypoints_Delete(int idx)
{
	if (idx < 0 || idx >= m_iWaypointCount) return false;
	m_Waypoints[idx] = m_Waypoints[--m_iWaypointCount];
	m_bWpGraphDirty = true;
	for (int i = 0; i < MAX_SS_PLAYERS; i++) m_iFollowingWaypoint[i] = -1;
	return true;
}

int SSBotsPlugin::Waypoints_FindNearest(const Vector &pos, float maxDist)
{
	int best = -1;
	float bestDist2 = (maxDist > 0.0f) ? (maxDist * maxDist) : 1.0e18f;
	for (int i = 0; i < m_iWaypointCount; i++) {
		float dx = m_Waypoints[i].x - pos.x;
		float dy = m_Waypoints[i].y - pos.y;
		float dz = m_Waypoints[i].z - pos.z;
		float d2 = dx*dx + dy*dy + dz*dz;
		if (d2 < bestDist2) { bestDist2 = d2; best = i; }
	}
	return best;
}

// Heuristic: pick the waypoint that minimizes (dist_from_me + bias * dist_from_target).
// Favors waypoints between me and the target.
int SSBotsPlugin::Waypoints_FindBestTowardTarget(const Vector &myPos, const Vector &targetPos)
{
	int best = -1;
	float bestScore = 1.0e18f;
	float bias = ss_bot_waypoint_bias.GetFloat();
	for (int i = 0; i < m_iWaypointCount; i++) {
		const Vector &w = m_Waypoints[i];
		float dxm = w.x - myPos.x, dym = w.y - myPos.y, dzm = w.z - myPos.z;
		float dxt = w.x - targetPos.x, dyt = w.y - targetPos.y, dzt = w.z - targetPos.z;
		float dm = sqrtf(dxm*dxm + dym*dym + dzm*dzm);
		float dt = sqrtf(dxt*dxt + dyt*dyt + dzt*dzt);
		float score = dm + bias * dt;
		if (score < bestScore) { bestScore = score; best = i; }
	}
	return best;
}

Vector SSBotsPlugin::Waypoints_Get(int idx)
{
	if (idx >= 0 && idx < m_iWaypointCount) return m_Waypoints[idx];
	Vector v; v.Init(); return v;
}

// A directed link a->b exists if a player hull (raised by step height so
// curbs don't block) fits along the segment, and b isn't a climb the bot
// can't make.
static const float kWpMaxRise = 72.0f; // shortcut: fixed climb limit (jump onto crate ~56u); make a cvar if maps need taller steps

static bool WaypointLinkClear(const Vector &a, const Vector &b)
{
	if (b.z - a.z > kWpMaxRise) return false;
	Ray_t ray;
	ray.Init(a, b, Vector(-16.0f, -16.0f, 18.0f), Vector(16.0f, 16.0f, 72.0f));
	CWaypointLinkFilter filter;
	trace_t tr;
	enginetrace->TraceRay(ray, MASK_PLAYERSOLID, &filter, &tr);
	return !tr.startsolid && tr.fraction >= 1.0f;
}

static bool HasLink(const int *links, int count, int target)
{
	for (int k = 0; k < count; k++) if (links[k] == target) return true;
	return false;
}

struct WpCand { int idx; float d2; };
static int CompareCand(const void *a, const void *b)
{
	float da = ((const WpCand *)a)->d2, db = ((const WpCand *)b)->d2;
	return (da < db) ? -1 : (da > db) ? 1 : 0;
}

void SSBotsPlugin::Waypoints_BlockLink(int from, int to, float seconds)
{
	if (m_bWpGraphDirty || from < 0 || to < 0 || from >= m_iWaypointCount || to >= m_iWaypointCount) return;
	int *links = m_WpLinks[from];
	for (int k = 0; k < m_WpLinkCount[from]; k++) {
		if (links[k] != to) continue;
		if (m_iWpBlockedCount >= 32) return; // shortcut: 32 at once, oldest-first replacement if maps need more
		links[k] = links[--m_WpLinkCount[from]];
		BlockedLink &b = m_WpBlocked[m_iWpBlockedCount++];
		b.from = from; b.to = to; b.until = gpGlobals->tickcount + (int)(seconds / TickInterval());
		Tel("{\"t\":%d,\"ev\":\"link_block\",\"from\":%d,\"to\":%d}", gpGlobals->tickcount, from, to);
		return;
	}
}

void SSBotsPlugin::Waypoints_RestoreLinks()
{
	for (int i = 0; i < m_iWpBlockedCount; ) {
		BlockedLink &b = m_WpBlocked[i];
		if (gpGlobals->tickcount < b.until) { i++; continue; }
		if (b.from < m_iWaypointCount && b.to < m_iWaypointCount && m_WpLinkCount[b.from] < MAX_WP_LINKS
			&& !HasLink(m_WpLinks[b.from], m_WpLinkCount[b.from], b.to))
			m_WpLinks[b.from][m_WpLinkCount[b.from]++] = b.to;
		m_WpBlocked[i] = m_WpBlocked[--m_iWpBlockedCount];
	}
}

//----------------------------------------------------------------------
// Jump pads: a trigger_push that throws players across a gap becomes a
// link from the waypoint at the pad to the one where the throw lands.
//----------------------------------------------------------------------

// trigger_push keyvalues aren't readable at runtime: take them from the
// map's entity lump (BSP header: ident, version, lump 0 offset + length).
struct PushKV { Vector origin; bool hasOrigin; float speed; float pitch, yaw; };
static int ReadPushTriggers(const char *mapName, PushKV *out, int max)
{
	char gameDir[256] = "", path[512];
	engine->GetGameDir(gameDir, sizeof(gameDir));
	snprintf(path, sizeof(path), "%s/maps/%s.bsp", gameDir, mapName);
	FILE *fp = fopen(path, "rb");
	if (!fp) return 0;
	int hdr[4];
	if (fread(hdr, sizeof(int), 4, fp) != 4 || memcmp(hdr, "VBSP", 4) != 0
		|| hdr[2] <= 0 || hdr[3] <= 0 || hdr[3] > (16 << 20)) { fclose(fp); return 0; }
	char *buf = (char *)malloc(hdr[3] + 1);
	if (!buf) { fclose(fp); return 0; }
	fseek(fp, hdr[2], SEEK_SET);
	size_t got = fread(buf, 1, hdr[3], fp);
	fclose(fp);
	buf[got] = 0;
	int n = 0;
	for (char *p = buf; n < max && (p = strchr(p, '{')) != NULL; ) {
		char *end = strchr(p, '}');
		if (!end) break;
		*end = 0;
		auto val = [&](const char *key) -> const char * {
			char pat[64];
			snprintf(pat, sizeof(pat), "\"%s\" \"", key);
			const char *v = strstr(p, pat);
			return v ? v + strlen(pat) : NULL;
		};
		const char *v;
		if (strstr(p, "\"classname\" \"trigger_push\"")
			&& !((v = val("StartDisabled")) && atoi(v))) {
			PushKV &k = out[n];
			float roll;
			k.speed = (v = val("speed")) ? (float)atof(v) : 0.0f;
			k.pitch = k.yaw = 0.0f;
			if ((v = val("pushdir"))) sscanf(v, "%f %f %f", &k.pitch, &k.yaw, &roll);
			k.hasOrigin = (v = val("origin")) && sscanf(v, "%f %f %f", &k.origin.x, &k.origin.y, &k.origin.z) == 3;
			if (k.speed > 0.0f) n++;
		}
		p = end + 1;
	}
	free(buf);
	return n;
}

int SSBotsPlugin::Waypoints_AddJumpLinks()
{
	m_iWpJumpCount = 0;
	if (!m_szLoadedMap[0] || m_iWaypointCount == 0 || !enginetrace) return 0;
	static PushKV kv[16];
	int nkv = ReadPushTriggers(m_szLoadedMap, kv, 16);
	if (nkv == 0) return 0;
	ConVar *gv = icvar ? icvar->FindVar("sv_gravity") : NULL;
	float grav = gv ? gv->GetFloat() : 600.0f;
	int added = 0;
	for (int i = gpGlobals->maxClients + 1; i < gpGlobals->maxEntities && m_iWpJumpCount < 16; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree() || !e->GetClassName() || strcmp(e->GetClassName(), "trigger_push") || !e->GetCollideable())
			continue;
		Vector mins, maxs;
		e->GetCollideable()->WorldSpaceSurroundingBounds(&mins, &maxs);
		const PushKV *k = NULL; // the lump entry whose origin lies in this box, or the only one
		for (int j = 0; j < nkv && !k; j++)
			if (kv[j].hasOrigin && kv[j].origin.x >= mins.x - 1 && kv[j].origin.x <= maxs.x + 1
				&& kv[j].origin.y >= mins.y - 1 && kv[j].origin.y <= maxs.y + 1
				&& kv[j].origin.z >= mins.z - 1 && kv[j].origin.z <= maxs.z + 1)
				k = &kv[j];
		if (!k && nkv == 1) k = &kv[0];
		if (!k) continue;
		// Floor in the middle of the trigger (it may sit on a ramp inside the box).
		CWaypointLinkFilter filter;
		Vector pad((mins.x + maxs.x) * 0.5f, (mins.y + maxs.y) * 0.5f, mins.z);
		{
			Ray_t down;
			down.Init(Vector(pad.x, pad.y, maxs.z), Vector(pad.x, pad.y, mins.z - 64.0f));
			trace_t tr;
			enginetrace->TraceRay(down, MASK_PLAYERSOLID, &filter, &tr);
			if (!tr.startsolid && tr.fraction < 1.0f) pad = tr.endpos;
		}
		// Pads often sit in a chute: walk in from behind, on its center line.
		// Entry = 48u behind the box against the push direction, on the floor.
		float pr = k->pitch * (float)M_PI / 180.0f, yr = k->yaw * (float)M_PI / 180.0f;
		float fx = cosf(yr), fy = sinf(yr);
		float half = fabsf(fx) * (maxs.x - mins.x) * 0.5f + fabsf(fy) * (maxs.y - mins.y) * 0.5f;
		Vector entry(pad.x - fx * (half + 48.0f), pad.y - fy * (half + 48.0f), pad.z);
		{
			Ray_t down;
			down.Init(Vector(entry.x, entry.y, maxs.z), Vector(entry.x, entry.y, mins.z - 256.0f));
			trace_t tr;
			enginetrace->TraceRay(down, MASK_PLAYERSOLID, &filter, &tr);
			if (!tr.startsolid && tr.fraction < 1.0f) entry = tr.endpos;
		}
		int from = -1;
		float bestD = 400.0f;
		for (int w = 0; w < m_iWaypointCount; w++) {
			float d = WpDist(m_Waypoints[w], entry);
			if (d < bestD && WaypointLinkClear(m_Waypoints[w], entry)) { bestD = d; from = w; }
		}
		if (from < 0) {
			META_LOG(g_PLAPI, "[ss_bots] jump pad at (%.0f,%.0f,%.0f): no waypoint reaches its entry (%.0f,%.0f,%.0f)",
				pad.x, pad.y, pad.z, entry.x, entry.y, entry.z);
			continue;
		}

		// Throw a player hull from the pad (pitch < 0 is up) until it lands on a floor.
		Vector vel(cosf(pr) * cosf(yr), cosf(pr) * sinf(yr), -sinf(pr));
		vel *= k->speed;
		Vector pos = pad + Vector(0, 0, 2), land;
		bool landed = false;
		for (int s = 0; s < 200 && !landed; s++) { // 10 s in 0.05 s steps
			Vector next = pos + vel * 0.05f;
			vel.z -= grav * 0.05f;
			Ray_t ray;
			ray.Init(pos, next, Vector(-16, -16, 0), Vector(16, 16, 72));
			trace_t tr;
			enginetrace->TraceRay(ray, MASK_PLAYERSOLID, &filter, &tr);
			if (tr.startsolid || tr.fraction >= 1.0f) { pos = next; continue; }
			pos = tr.endpos;
			if (tr.plane.normal.z > 0.7f) { land = tr.endpos; landed = true; }
			else { vel.x = vel.y = 0.0f; } // hit a wall: drops down along it
		}
		int to = landed ? Waypoints_FindNearest(land, 300.0f) : -1;
		META_LOG(g_PLAPI, "[ss_bots] jump pad at (%.0f,%.0f,%.0f): %s (wp %d -> %d)", pad.x, pad.y, pad.z,
			landed ? "lands" : "no landing found", from, to);
		if (to < 0 || to == from) continue;
		if (!HasLink(m_WpLinks[from], m_WpLinkCount[from], to)) {
			if (m_WpLinkCount[from] >= MAX_WP_LINKS) m_WpLinkCount[from]--; // drop the farthest neighbor
			m_WpLinks[from][m_WpLinkCount[from]++] = to;
			added++;
		}
		JumpLink &jl = m_WpJump[m_iWpJumpCount++];
		jl.from = from; jl.to = to; jl.pad = pad; jl.entry = entry;
	}
	return added;
}

// Does the route from myPos to goal use a jump pad? Then walking straight
// at a target in sight would go over the edge. Re-checked twice a second.
bool SSBotsPlugin::RouteNeedsJump(int client, const Vector &myPos, const Vector &goal)
{
	if (m_iWpJumpCount == 0) return false;
	int tick = gpGlobals->tickcount;
	if (tick - m_iRouteJumpTick[client] < 33 && tick >= m_iRouteJumpTick[client]) return m_bRouteJump[client];
	m_iRouteJumpTick[client] = tick;
	static int path[MAX_WAYPOINTS];
	int len = 0;
	Waypoints_NextOnPath(myPos, goal, 0, 0.0f, path, &len);
	bool jump = false;
	for (int k = 1; k < len && !jump; k++)
		for (int j = 0; j < m_iWpJumpCount; j++)
			if (m_WpJump[j].from == path[k - 1] && m_WpJump[j].to == path[k]) jump = true;
	return m_bRouteJump[client] = jump;
}

void SSBotsPlugin::Waypoints_BuildGraph()
{
	m_bWpGraphDirty = false;
	m_iWpBlockedCount = 0; // links are rebuilt from scratch
	for (int i = 0; i < m_iWaypointCount; i++) m_WpLinkCount[i] = 0;
	if (!enginetrace) return;

	float maxD = ss_bot_waypoint_link_distance.GetFloat();
	float maxD2 = maxD * maxD;
	static WpCand cand[MAX_WAYPOINTS];
	int edges = 0;

	for (int i = 0; i < m_iWaypointCount; i++) {
		int n = 0;
		for (int j = 0; j < m_iWaypointCount; j++) {
			if (j == i) continue;
			float dx = m_Waypoints[j].x - m_Waypoints[i].x;
			float dy = m_Waypoints[j].y - m_Waypoints[i].y;
			float dz = m_Waypoints[j].z - m_Waypoints[i].z;
			float d2 = dx*dx + dy*dy + dz*dz;
			if (d2 <= maxD2) { cand[n].idx = j; cand[n].d2 = d2; n++; }
		}
		qsort(cand, n, sizeof(WpCand), CompareCand);

		// Nearest clear neighbors first, so the closest links win the slots.
		for (int c = 0; c < n && m_WpLinkCount[i] < MAX_WP_LINKS; c++) {
			int j = cand[c].idx;
			if (HasLink(m_WpLinks[i], m_WpLinkCount[i], j)) continue;
			if (!WaypointLinkClear(m_Waypoints[i], m_Waypoints[j])) continue;
			m_WpLinks[i][m_WpLinkCount[i]++] = j;
			edges++;
			// Add the reverse edge now (if climbable) so j doesn't retrace this pair.
			if (m_WpLinkCount[j] < MAX_WP_LINKS && !HasLink(m_WpLinks[j], m_WpLinkCount[j], i)
				&& m_Waypoints[i].z - m_Waypoints[j].z <= kWpMaxRise) {
				m_WpLinks[j][m_WpLinkCount[j]++] = i;
				edges++;
			}
		}
	}
	edges += Waypoints_AddJumpLinks();
	// Connected parts (union-find, links taken both ways). A stray island next
	// to a spawn would otherwise be "nearest" and make every route fail.
	auto root = [&](int x) { while (m_iWpComp[x] != x) x = m_iWpComp[x] = m_iWpComp[m_iWpComp[x]]; return x; };
	for (int i = 0; i < m_iWaypointCount; i++) m_iWpComp[i] = i;
	for (int i = 0; i < m_iWaypointCount; i++)
		for (int k = 0; k < m_WpLinkCount[i]; k++) {
			int a = root(i), b = root(m_WpLinks[i][k]);
			if (a != b) m_iWpComp[a] = b;
		}
	static int compSize[MAX_WAYPOINTS];
	for (int i = 0; i < m_iWaypointCount; i++) compSize[i] = 0;
	m_iWpMainComp = -1;
	for (int i = 0; i < m_iWaypointCount; i++) {
		m_iWpComp[i] = root(i);
		if (++compSize[m_iWpComp[i]] > (m_iWpMainComp < 0 ? 0 : compSize[m_iWpMainComp]))
			m_iWpMainComp = m_iWpComp[i];
	}
	META_LOG(g_PLAPI, "[ss_bots] waypoint graph: %d nodes, %d links, main part %d nodes",
		m_iWaypointCount, edges, m_iWpMainComp < 0 ? 0 : compSize[m_iWpMainComp]);
	// Vantage scores depend on the waypoint set: recompute from scratch.
	for (int i = 0; i < m_iWaypointCount; i++) m_flWpVantage[i] = -1.0f;
	m_iVantageNext = 0;
	TelGraph();
}

// A* from the waypoint nearest the bot to the waypoint nearest the target.
// Returns the first node on the route that is not already within reach,
// -2 when the bot is already at the goal node (walk straight at the target),
// -1 when the graph has no route.
int SSBotsPlugin::Waypoints_NextOnPath(const Vector &myPos, const Vector &targetPos, int seed,
	float variance, int *outPath, int *outLen)
{
	if (outLen) *outLen = 0;
	if (m_bWpGraphDirty) Waypoints_BuildGraph();
	// Endpoints must lie in the main part: an isolated node or stray island
	// nearest to the bot or target would make every route fail.
	auto nearestLinked = [&](const Vector &p) {
		int best = -1;
		float bestD2 = 1.0e18f;
		for (int i = 0; i < m_iWaypointCount; i++) {
			if (m_WpLinkCount[i] == 0 || m_iWpComp[i] != m_iWpMainComp) continue;
			float dx = m_Waypoints[i].x - p.x, dy = m_Waypoints[i].y - p.y, dz = m_Waypoints[i].z - p.z;
			float d2 = dx*dx + dy*dy + dz*dz;
			if (d2 < bestD2) { bestD2 = d2; best = i; }
		}
		return best;
	};
	int start = nearestLinked(myPos);
	int goal  = nearestLinked(targetPos);
	if (start < 0 || goal < 0) return -1;

	static_assert(sizeof(Vector) == 3 * sizeof(float), "m_Waypoints is read as float[3]");
	static int path[MAX_WAYPOINTS];
	int n = botmath::AStarRoute<MAX_WAYPOINTS, MAX_WP_LINKS>(m_iWaypointCount,
		(const float (*)[3])m_Waypoints, m_WpLinks, m_WpLinkCount, start, goal, seed, variance, path);
	if (n == 0) return -1;
	if (outPath && outLen) {
		for (int k = 0; k < n; k++) outPath[k] = path[k];
		*outLen = n;
	}
	// path is start..goal: the first node not already within reach is next.
	float reach = ss_bot_waypoint_reach_distance.GetFloat();
	for (int k = 0; k < n; k++)
		if (WpDist(m_Waypoints[path[k]], myPos) >= reach) return path[k];
	return -2;
}

// Sight-line score per waypoint (fraction of a fixed sample of other
// waypoints visible from eye height), for Survivor positioning. A few
// waypoints per frame: the traces are the expensive part.
void SSBotsPlugin::Waypoints_UpdateVantage(int budget)
{
	if (m_bWpGraphDirty || !enginetrace) return;
	const int kSamples = 48;
	for (; budget > 0 && m_iVantageNext < m_iWaypointCount; budget--, m_iVantageNext++) {
		int i = m_iVantageNext;
		Vector eye = m_Waypoints[i] + Vector(0, 0, 64);
		int seen = 0;
		for (int k = 0; k < kSamples; k++) {
			int j = (int)(((unsigned int)i * 7919u + (unsigned int)k * 104729u) % (unsigned int)m_iWaypointCount);
			if (j == i) continue;
			Ray_t ray;
			ray.Init(eye, m_Waypoints[j] + Vector(0, 0, 48));
			CWaypointLinkFilter filter;
			trace_t tr;
			enginetrace->TraceRay(ray, MASK_SHOT, &filter, &tr);
			if (tr.fraction >= 1.0f) seen++;
		}
		m_flWpVantage[i] = (float)seen / kSamples;
	}
}

//----------------------------------------------------------------------
// Automatic waypoint generation (flood-fill over walkable floor)
//----------------------------------------------------------------------

static const float kGenMaxDrop   = 200.0f; // deeper drops hurt / can't be climbed back
static const float kGenMinNormal = 0.7f;   // floor normal.z >= 0.7 ~ slope <= 45 deg

static void GenHullTrace(const Vector &from, const Vector &to, float top, trace_t &tr)
{
	Ray_t ray;
	ray.Init(from, to, Vector(-16.0f, -16.0f, 0.0f), Vector(16.0f, 16.0f, top));
	CWaypointLinkFilter filter;
	enginetrace->TraceRay(ray, MASK_PLAYERSOLID, &filter, &tr);
}

// Drops a standing hull from `from` straight down. True + `outFloor` if it
// lands on walkable, dry floor within maxDrop where a player can stand.
static bool GenFindFloor(const Vector &from, float maxDrop, Vector &outFloor)
{
	trace_t tr;
	GenHullTrace(from, from - Vector(0, 0, maxDrop), 54.0f, tr);
	if (tr.startsolid || tr.fraction >= 1.0f) return false;
	if (tr.plane.normal.z < kGenMinNormal) return false;
	Vector floor = tr.endpos;

	trace_t stand;
	GenHullTrace(floor + Vector(0, 0, 1), floor + Vector(0, 0, 1), 71.0f, stand);
	if (stand.startsolid) return false;

	if (enginetrace->GetPointContents(floor + Vector(0, 0, 8)) & (CONTENTS_WATER | CONTENTS_SLIME))
		return false;
	outFloor = floor;
	return true;
}

// Can a player get from floor point p one grid step along `step`? Tries a
// flat move at step height first, then a raised move (stairs / ledges up to
// kWpMaxRise). Lands on the floor below the end of the move.
static bool GenStep(const Vector &p, const Vector &step, Vector &outFloor)
{
	const float heights[2] = { 18.0f, kWpMaxRise };
	for (int h = 0; h < 2; h++) {
		Vector start = p + Vector(0, 0, heights[h]);
		trace_t tr;
		if (h > 0) {
			GenHullTrace(p + Vector(0, 0, 18.0f), start, 54.0f, tr); // headroom to climb
			if (tr.startsolid || tr.fraction < 1.0f) return false;
		}
		GenHullTrace(start, start + step, 54.0f, tr);
		if (tr.startsolid || tr.fraction < 1.0f) continue;
		return GenFindFloor(start + step, heights[h] + kGenMaxDrop, outFloor);
	}
	return false;
}

int SSBotsPlugin::Waypoints_Generate(float spacing)
{
	if (!enginetrace) return 0;
	if (spacing < 32.0f) spacing = 32.0f;
	int before = m_iWaypointCount;
	float dedupXY2 = (spacing * 0.5f) * (spacing * 0.5f);

	// Already covered? Same floor level (|dz| < 40) within half a grid step.
	auto covered = [&](const Vector &v) {
		for (int i = 0; i < m_iWaypointCount; i++) {
			float dx = m_Waypoints[i].x - v.x, dy = m_Waypoints[i].y - v.y;
			if (dx*dx + dy*dy < dedupXY2 && fabsf(m_Waypoints[i].z - v.z) < 40.0f) return true;
		}
		return false;
	};

	// Seeds: spawn points + every live player (covers maps with odd spawn
	// classnames). Same pass collects trigger_hurt boxes to keep out of.
	static Vector seeds[MAX_EDICTS];
	static Vector hurtMins[256], hurtMaxs[256];
	int nSeeds = 0, nHurt = 0;
	int maxEnts = gpGlobals->maxEntities;
	for (int i = 1; i < maxEnts && nSeeds < MAX_EDICTS; i++) {
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		const char *cls = e->GetClassName();
		if (cls && !strcmp(cls, "trigger_hurt") && e->GetCollideable() && nHurt < 256) {
			e->GetCollideable()->WorldSpaceSurroundingBounds(&hurtMins[nHurt], &hurtMaxs[nHurt]);
			nHurt++;
			continue;
		}
		bool isPlayer = (i <= gpGlobals->maxClients);
		if (!isPlayer && (!cls || strncmp(cls, "info_player_", 12) != 0)) continue;
		if (isPlayer) {
			IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
			if (!pi || PlayerDead(pi)) continue;
			seeds[nSeeds++] = pi->GetAbsOrigin();
		} else if (e->GetCollideable()) {
			seeds[nSeeds++] = e->GetCollideable()->GetCollisionOrigin();
		}
	}

	// Would a player standing at feet position v overlap a damage trigger?
	auto inHurt = [&](const Vector &v) {
		for (int k = 0; k < nHurt; k++) {
			if (v.x >= hurtMins[k].x - 16.0f && v.x <= hurtMaxs[k].x + 16.0f
				&& v.y >= hurtMins[k].y - 16.0f && v.y <= hurtMaxs[k].y + 16.0f
				&& v.z >= hurtMins[k].z - 72.0f && v.z <= hurtMaxs[k].z)
				return true;
		}
		return false;
	};

	// Breadth-first: m_Waypoints doubles as the queue (indices before..count).
	int queueHead = m_iWaypointCount;
	for (int s = 0; s < nSeeds && m_iWaypointCount < MAX_WAYPOINTS; s++) {
		Vector floor;
		if (!GenFindFloor(seeds[s] + Vector(0, 0, 16.0f), 256.0f, floor)) continue;
		if (covered(floor) || inHurt(floor)) continue;
		m_Waypoints[m_iWaypointCount++] = floor;

		while (queueHead < m_iWaypointCount && m_iWaypointCount < MAX_WAYPOINTS) {
			Vector p = m_Waypoints[queueHead++];
			for (int d = 0; d < 8 && m_iWaypointCount < MAX_WAYPOINTS; d++) {
				static const int dirs[8][2] = { {1,0},{-1,0},{0,1},{0,-1},{1,1},{1,-1},{-1,1},{-1,-1} };
				Vector step(dirs[d][0] * spacing, dirs[d][1] * spacing, 0.0f);
				Vector next;
				if (!GenStep(p, step, next)) continue;
				if (covered(next) || inHurt(next)) continue;
				m_Waypoints[m_iWaypointCount++] = next;
			}
		}
	}
	m_bWpGraphDirty = true;
	for (int i = 0; i < MAX_SS_PLAYERS; i++) m_iFollowingWaypoint[i] = -1;

	int added = m_iWaypointCount - before;
	Msg("[SS Bots] generated %d waypoint(s) from %d seed(s), spacing %.0f%s\n",
		added, nSeeds, spacing,
		m_iWaypointCount >= MAX_WAYPOINTS ? " -- HIT MAX_WAYPOINTS, raise ss_bot_waypoint_gen_spacing" : "");
	return added;
}

//======================================================================
// Debug visualization & waypoint trace mode
//======================================================================

void SSBotsPlugin::DebugDrawWaypoints()
{
	if (!debugoverlay) return;
	if (!m_bWaypointsVisible && !m_bWaypointTraceActive) return;
	// Note: tick gate is checked by the caller so waypoints + trails draw
	// in the same redraw cycle.

	float half = ss_bot_waypoint_visible_radius.GetFloat();
	Vector mins(-half, -half, -half);
	Vector maxs( half,  half,  half);
	QAngle ang(0,0,0);
	float duration = 0.3f; // overlap with next redraw every 0.2s
	for (int i = 0; i < m_iWaypointCount; i++) {
		debugoverlay->AddBoxOverlay(m_Waypoints[i], mins, maxs, ang,
			0, 255, 0, 64, duration); // green translucent box
	}

	// A* links as yellow lines. Not rebuilt while recording: every new
	// waypoint would retrigger all link traces.
	if (m_bWpGraphDirty && !m_bWaypointTraceActive) Waypoints_BuildGraph();
	if (m_bWpGraphDirty) return;
	Vector up(0, 0, 16);
	for (int i = 0; i < m_iWaypointCount; i++)
		for (int k = 0; k < m_WpLinkCount[i]; k++)
			debugoverlay->AddLineOverlay(m_Waypoints[i] + up, m_Waypoints[m_WpLinks[i][k]] + up,
				255, 220, 0, true, duration);
}

void SSBotsPlugin::ClearBotTrails()
{
	for (int i = 0; i < MAX_SS_PLAYERS; i++) {
		m_iTrailIdx[i]   = 0;
		m_iTrailCount[i] = 0;
	}
}

void SSBotsPlugin::SampleBotTrails()
{
	if (!m_bTrailsEnabled) return;
	float sampleDist2 = ss_bot_trail_sample_distance.GetFloat();
	sampleDist2 *= sampleDist2;
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (!m_bIsOurBot[i]) continue;
		edict_t *e = PEntityOfEntIndex(i);
		if (!e || e->IsFree()) continue;
		IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
		if (!pi || PlayerDead(pi)) continue;
		Vector pos = pi->GetAbsOrigin();
		if (m_iTrailCount[i] > 0) {
			int lastIdx = (m_iTrailIdx[i] + MAX_TRAIL - 1) % MAX_TRAIL;
			Vector last = m_TrailBuffer[i][lastIdx];
			float dx = pos.x - last.x;
			float dy = pos.y - last.y;
			float dz = pos.z - last.z;
			if ((dx*dx + dy*dy + dz*dz) < sampleDist2) continue;
		}
		m_TrailBuffer[i][m_iTrailIdx[i]] = pos;
		m_iTrailIdx[i] = (m_iTrailIdx[i] + 1) % MAX_TRAIL;
		if (m_iTrailCount[i] < MAX_TRAIL) m_iTrailCount[i]++;
	}
}

void SSBotsPlugin::DebugDrawBotTrails()
{
	if (!m_bTrailsEnabled) return;
	if (!debugoverlay) return;
	// Note: tick gate is checked by the caller so waypoints + trails draw
	// in the same redraw cycle.

	float half = ss_bot_trail_box_radius.GetFloat();
	Vector mins(-half, -half, -half);
	Vector maxs( half,  half,  half);
	QAngle ang(0,0,0);
	float duration = 0.3f;

	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (m_iTrailCount[i] == 0) continue;
		// Per-bot unique color derived from index so multiple bots' trails
		// are visually distinguishable.
		int r = (i * 73)  % 200 + 55;
		int g = (i * 137) % 200 + 55;
		int b = (i * 211) % 200 + 55;
		for (int t = 0; t < m_iTrailCount[i]; t++) {
			debugoverlay->AddBoxOverlay(m_TrailBuffer[i][t], mins, maxs, ang,
				r, g, b, 64, duration);
		}
	}
	// Note: m_iDebugDrawNextTick is also used by DebugDrawWaypoints; that
	// function will skip if we've already advanced it. We don't advance it
	// here because we want both waypoints and trails to redraw together.
}

void SSBotsPlugin::UpdateWaypointTrace()
{
	if (!m_bWaypointTraceActive) return;

	// Trace the player who started recording; else the first live human.
	Vector curPos;
	bool gotHuman = false;
	for (int pass = 0; pass < 2 && !gotHuman; pass++) {
		for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
			if (pass == 0 && i != m_iTraceClient) continue;
			edict_t *e = PEntityOfEntIndex(i);
			if (!e || e->IsFree()) continue;
			IPlayerInfo *pi = playerinfomanager->GetPlayerInfo(e);
			if (!pi || pi->IsFakeClient() || PlayerDead(pi)) continue;
			curPos = pi->GetAbsOrigin();
			gotHuman = true;
			break;
		}
	}
	if (!gotHuman) return;

	float dx = curPos.x - m_vLastTracedPos.x;
	float dy = curPos.y - m_vLastTracedPos.y;
	float dz = curPos.z - m_vLastTracedPos.z;
	float d  = sqrtf(dx*dx + dy*dy + dz*dz);

	float spacing = ss_bot_waypoint_trace_distance.GetFloat();
	if (d >= spacing) {
		int idx = Waypoints_AddAtPos(curPos);
		if (idx >= 0) {
			m_vLastTracedPos = curPos;
			Msg("[SS Bots] trace+ waypoint %d at (%.0f, %.0f, %.0f)\n",
				idx, curPos.x, curPos.y, curPos.z);
		}
	}
}

//======================================================================
// Navigation helpers
//======================================================================

// Route toward `goal` over the waypoint graph. True + `outMove` = next node
// to walk to; false = no waypoints in use, walk straight at the goal.
bool SSBotsPlugin::NavigateToward(int client, int team, const Vector &myPos, const Vector &goal, Vector &outMove)
{
	if (!ss_bot_waypoints_enabled.GetInt() || m_iWaypointCount == 0) {
		m_bPathGoalValid[client] = false;
		return false;
	}
	m_vPathGoal[client]      = goal;
	m_bPathGoalValid[client] = true;

	// Thrown by a jump pad: keep heading for the landing. Re-planning in the
	// air picks a node back where we came from, and air control turns us round.
	if (gpGlobals->tickcount < m_iFlyUntil[client]) {
		int t = m_iFlyTo[client];
		if (t >= 0 && t < m_iWaypointCount && WpDist(m_Waypoints[t], myPos) > 250.0f) {
			m_iFollowingWaypoint[client] = t;
			outMove = m_Waypoints[t];
			return true;
		}
		m_iFlyUntil[client]  = 0;
		m_iRepathTick[client] = 0;
	}

	int curWp = m_iFollowingWaypoint[client];
	if (curWp >= m_iWaypointCount) curWp = -1;
	bool reached = curWp >= 0
		&& WpDist(m_Waypoints[curWp], myPos) < ss_bot_waypoint_reach_distance.GetFloat();
	// Re-plan when the current node is reached or on a timer (the goal moves).
	if (reached)
		Tel("{\"t\":%d,\"ev\":\"wp_reached\",\"id\":%d,\"wp\":%d}", gpGlobals->tickcount, client, curWp);
	if (reached || gpGlobals->tickcount >= m_iRepathTick[client]) {
		Waypoints_RestoreLinks();
		float variance = (team == TEAM_SUICIDERS) ? ss_bot_flank_variance.GetFloat() : 0.0f;
		curWp = Waypoints_NextOnPath(myPos, goal, m_iRouteSeed[client], variance);
		int astar = curWp; // A* result before fallbacks, for the log
		if (curWp == -1) // no route in the graph: old greedy pick
			curWp = Waypoints_FindBestTowardTarget(myPos, goal);
		else if (curWp == -2) // already at the goal node: go straight
			curWp = -1;
		Tel("{\"t\":%d,\"ev\":\"repath\",\"id\":%d,\"pos\":[%.0f,%.0f,%.0f],\"goal\":[%.0f,%.0f,%.0f],\"res\":%d,\"next\":%d}",
			gpGlobals->tickcount, client, myPos.x, myPos.y, myPos.z, goal.x, goal.y, goal.z, astar, curWp);
		m_iFollowingWaypoint[client] = curWp;
		m_iRepathTick[client] = gpGlobals->tickcount + ss_bot_waypoint_repath_ticks.GetInt();
	}
	if (curWp < 0) return false;
	outMove = m_Waypoints[curWp];
	// Next hop is a throw: to the entry behind the pad, then straight onto it.
	for (int j = 0; j < m_iWpJumpCount; j++) {
		const JumpLink &jl = m_WpJump[j];
		if (jl.to != curWp || WpDist(jl.pad, myPos) > 600.0f) continue;
		float ax = jl.pad.x - jl.entry.x, ay = jl.pad.y - jl.entry.y;   // entry -> pad
		float bx = myPos.x - jl.entry.x, by = myPos.y - jl.entry.y;     // entry -> bot
		float al = sqrtf(ax*ax + ay*ay);
		float along = al > 1.0f ? (bx*ax + by*ay) / al : 0.0f;
		float off = al > 1.0f ? fabsf(bx*ay - by*ax) / al : 0.0f;       // distance from the center line
		outMove = (along > -8.0f && off < 12.0f) ? jl.pad : jl.entry;
		if (along > 48.0f && off < 40.0f) { // inside the pad: the throw starts
			m_iFlyTo[client]    = jl.to;
			m_iFlyUntil[client] = gpGlobals->tickcount + (int)(5.0f / TickInterval());
			Tel("{\"t\":%d,\"ev\":\"launch\",\"id\":%d,\"to\":%d}", gpGlobals->tickcount, client, jl.to);
		}
	}
	return true;
}

// Nearest waypoint or one of its neighbors that is clearly farther from the
// threat than the bot is now; -1 if none gains distance.
int SSBotsPlugin::PickRetreatWaypoint(const Vector &myPos, const Vector &threatPos)
{
	if (m_iWaypointCount == 0) return -1;
	if (m_bWpGraphDirty) Waypoints_BuildGraph();
	int n = Waypoints_FindNearest(myPos);
	if (n < 0) return -1;
	int best = -1;
	float bestD = WpDist(myPos, threatPos) + 32.0f;
	for (int k = -1; k < m_WpLinkCount[n]; k++) {
		int c = (k < 0) ? n : m_WpLinks[n][k];
		float d = WpDist(m_Waypoints[c], threatPos);
		if (d > bestD) { bestD = d; best = c; }
	}
	return best;
}

void SSBotsPlugin::DebugDrawBotPaths()
{
	if (!m_bPathsVisible || !debugoverlay || m_iWaypointCount == 0) return;
	static int path[MAX_WAYPOINTS];
	Vector up(0, 0, 24);
	for (int i = 1; i < MAX_SS_PLAYERS && i <= gpGlobals->maxClients; i++) {
		if (!m_bIsOurBot[i] || !m_bPathGoalValid[i]) continue;
		edict_t *e = PEntityOfEntIndex(i);
		IPlayerInfo *pi = (e && !e->IsFree()) ? playerinfomanager->GetPlayerInfo(e) : NULL;
		if (!pi || PlayerDead(pi)) continue;
		Vector pos = pi->GetAbsOrigin();
		float variance = (pi->GetTeamIndex() == TEAM_SUICIDERS) ? ss_bot_flank_variance.GetFloat() : 0.0f;
		int len = 0;
		Waypoints_NextOnPath(pos, m_vPathGoal[i], m_iRouteSeed[i], variance, path, &len);
		int r = (i * 73) % 200 + 55, g = (i * 137) % 200 + 55, b = (i * 211) % 200 + 55;
		Vector prev = pos + up;
		for (int k = 0; k < len; k++) {
			Vector next = m_Waypoints[path[k]] + up;
			debugoverlay->AddLineOverlay(prev, next, r, g, b, true, 0.3f);
			prev = next;
		}
		debugoverlay->AddLineOverlay(prev, m_vPathGoal[i] + up, r, g, b, true, 0.3f);
	}
}

