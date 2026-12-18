// Unit tests for bot_math.h (no SDK needed).
// Build + run (VS x86 Native Tools prompt, from this folder):
//   cl /nologo /EHsc /W4 /I.. test_bot_math.cpp && test_bot_math.exe
#include "bot_math.h"
#include <stdio.h>
#include <stdlib.h>

static int g_failed = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); g_failed++; } } while (0)
#define NEAR(a, b) (fabsf((a) - (b)) < 1e-3f)

static const int N = 16, L = 8;
static float pos[N][3];
static int links[N][L];
static int linkCount[N];

static void ResetGraph() { for (int i = 0; i < N; i++) { linkCount[i] = 0; pos[i][0] = pos[i][1] = pos[i][2] = 0; } }
static void Node(int i, float x, float y) { pos[i][0] = x; pos[i][1] = y; pos[i][2] = 0; }
static void Link(int a, int b) { links[a][linkCount[a]++] = b; }
static void Both(int a, int b) { Link(a, b); Link(b, a); }

static float RouteLength(const int *path, int n)
{
	float s = 0;
	for (int k = 1; k < n; k++) s += botmath::Dist3(pos[path[k - 1]], pos[path[k]]);
	return s;
}

static bool RouteValid(const int *path, int n, int start, int goal)
{
	if (n < 1 || path[0] != start || path[n - 1] != goal) return false;
	for (int k = 1; k < n; k++) {
		bool linked = false;
		for (int j = 0; j < linkCount[path[k - 1]]; j++) linked |= links[path[k - 1]][j] == path[k];
		if (!linked) return false;
	}
	return true;
}

static int Route(int start, int goal, int seed, float variance, int *path)
{
	return botmath::AStarRoute<N, L>(N, pos, links, linkCount, start, goal, seed, variance, path);
}

static void TestStraightLine()
{
	ResetGraph();
	for (int i = 0; i < 4; i++) Node(i, i * 100.0f, 0);
	Both(0, 1); Both(1, 2); Both(2, 3);
	int path[N];
	int n = Route(0, 3, 0, 0, path);
	CHECK(n == 4);
	CHECK(RouteValid(path, n, 0, 3));
	CHECK(Route(2, 2, 0, 0, path) == 1 && path[0] == 2); // already there
}

static void TestPicksShortest()
{
	// 0 -> 3 via 1 (short, straight) or via 2 (long detour).
	ResetGraph();
	Node(0, 0, 0); Node(1, 100, 0); Node(2, 100, 400); Node(3, 200, 0);
	Both(0, 1); Both(1, 3); Both(0, 2); Both(2, 3);
	int path[N];
	int n = Route(0, 3, 0, 0, path);
	CHECK(n == 3 && path[1] == 1);
}

static void TestUnreachableAndOneWay()
{
	ResetGraph();
	Node(0, 0, 0); Node(1, 100, 0); Node(2, 500, 0);
	Link(0, 1);                       // one-way 0 -> 1, node 2 isolated
	int path[N];
	CHECK(Route(0, 1, 0, 0, path) == 2);
	CHECK(Route(1, 0, 0, 0, path) == 0);   // can't go back against a one-way link
	CHECK(Route(0, 2, 0, 0, path) == 0);   // isolated
	CHECK(Route(-1, 2, 0, 0, path) == 0);  // bad index
}

static void TestVarianceSpreadsButStaysValid()
{
	// Grid 4x4 with 4-neighborhood: many equally short routes from corner to corner.
	ResetGraph();
	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 4; x++) Node(y * 4 + x, x * 100.0f, y * 100.0f);
	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 4; x++) {
			if (x < 3) Both(y * 4 + x, y * 4 + x + 1);
			if (y < 3) Both(y * 4 + x, (y + 1) * 4 + x);
		}
	int best[N], path[N], again[N];
	int nb = Route(0, 15, 0, 0, best);
	CHECK(nb == 7 && NEAR(RouteLength(best, nb), 600));
	int distinct = 0;
	for (int seed = 1; seed <= 20; seed++) {
		int n = Route(0, 15, seed, 1.0f, path);
		CHECK(RouteValid(path, n, 0, 15));
		CHECK(RouteLength(path, n) >= RouteLength(best, nb) - 1e-3f); // never shorter than optimal
		int m = Route(0, 15, seed, 1.0f, again);                      // same seed -> same route
		CHECK(m == n);
		bool same = true, differs = false;
		for (int k = 0; k < n && k < m; k++) { same &= path[k] == again[k]; differs |= path[k] != best[k]; }
		CHECK(same);
		distinct += differs;
	}
	CHECK(distinct > 0); // some seeds take another of the equally short routes
}

static void TestNodeNoise()
{
	for (int s = 0; s < 50; s++)
		for (int n = 0; n < 50; n++) {
			float v = botmath::NodeNoise(s, n);
			CHECK(v >= 0.0f && v < 1.0f);
			CHECK(v == botmath::NodeNoise(s, n));
		}
	CHECK(botmath::NodeNoise(1, 7) != botmath::NodeNoise(2, 7));
}

static void TestWorldToMove()
{
	float f, s;
	botmath::WorldToMove(0, 100, 0, f, s);   CHECK(NEAR(f, 100) && NEAR(s, 0));    // facing +x, move +x: forward
	botmath::WorldToMove(0, 0, -100, f, s);  CHECK(NEAR(f, 0) && NEAR(s, 100));    // right of +x is -y
	botmath::WorldToMove(0, -100, 0, f, s);  CHECK(NEAR(f, -100) && NEAR(s, 0));   // backwards
	botmath::WorldToMove(90, 0, 100, f, s);  CHECK(NEAR(f, 100) && NEAR(s, 0));    // facing +y
	botmath::WorldToMove(90, 100, 0, f, s);  CHECK(NEAR(f, 0) && NEAR(s, 100));    // right of +y is +x
	// Round trip for arbitrary angles: forward*fwd + side*right == world vector.
	for (int i = 0; i < 360; i += 17) {
		float vx = 37.0f * (i % 5) - 80.0f, vy = 23.0f * (i % 7) - 60.0f;
		botmath::WorldToMove((float)i, vx, vy, f, s);
		float yaw = i * botmath::kPi / 180.0f;
		float rx = f * cosf(yaw) + s * sinf(yaw);
		float ry = f * sinf(yaw) - s * cosf(yaw);
		CHECK(fabsf(rx - vx) < 1e-2f && fabsf(ry - vy) < 1e-2f);
	}
}

int main()
{
	TestStraightLine();
	TestPicksShortest();
	TestUnreachableAndOneWay();
	TestVarianceSpreadsButStaysValid();
	TestNodeNoise();
	TestWorldToMove();
	if (g_failed) { printf("%d check(s) failed\n", g_failed); return 1; }
	printf("all bot_math tests passed\n");
	return 0;
}
