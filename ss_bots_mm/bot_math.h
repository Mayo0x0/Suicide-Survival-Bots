/**
 * bot_math.h - SDK-free math behind the bot AI, so it can be unit-tested
 * outside the game (tests/test_bot_math.cpp).
 */
#ifndef _INCLUDE_SS_BOTS_MATH_H_
#define _INCLUDE_SS_BOTS_MATH_H_

#include <math.h>

namespace botmath {

static const float kPi = 3.14159265358979f;

// World-space velocity (vx, vy) -> CBotCmd forwardmove/sidemove for a view
// facing yawDeg. Source axes: forward = (cos, sin), right = (sin, -cos);
// positive sidemove moves right.
inline void WorldToMove(float yawDeg, float vx, float vy, float &forward, float &side)
{
	float yaw = yawDeg * kPi / 180.0f;
	float fx = cosf(yaw), fy = sinf(yaw);
	forward = vx * fx + vy * fy;
	side    = vx * fy - vy * fx;
}

// Stable pseudo-random value in [0,1) per (seed, node): the same bot keeps
// preferring the same detour.
inline float NodeNoise(int seed, int node)
{
	unsigned int h = (unsigned int)seed * 2654435761u ^ (unsigned int)node * 40503u;
	h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
	return (h & 0xFFFF) / 65536.0f;
}

inline float Dist3(const float *a, const float *b)
{
	float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
	return sqrtf(dx*dx + dy*dy + dz*dz);
}

// A* from start to goal over `count` points with directed links. The cost of
// entering node b is dist * (1 + variance * NodeNoise(seed, b)) >= dist, so the
// euclidean heuristic stays admissible. Writes the route start..goal to
// outPath (capacity >= count) and returns its length; 0 if goal is unreachable.
// Not reentrant: scratch space is static per instantiation.
template <int MAXN, int MAXL>
int AStarRoute(int count, const float (*pos)[3], const int (*links)[MAXL], const int *linkCount,
	int start, int goal, int seed, float variance, int *outPath)
{
	if (start < 0 || goal < 0 || start >= count || goal >= count || count > MAXN) return 0;
	static float g[MAXN];
	static int   came[MAXN];
	static bool  closed[MAXN];
	for (int i = 0; i < count; i++) { g[i] = 1.0e18f; came[i] = -1; closed[i] = false; }

	// Binary min-heap on f = g + h with lazy deletion. Each relaxation pushes
	// once, so the heap never exceeds links + 1.
	struct HeapItem { float f; int node; };
	static HeapItem heap[MAXN * MAXL + 1];
	int hn = 0;
	auto push = [&](float f, int node) {
		int h = hn++;
		heap[h].f = f; heap[h].node = node;
		while (h > 0) {
			int p = (h - 1) / 2;
			if (heap[p].f <= heap[h].f) break;
			HeapItem t = heap[p]; heap[p] = heap[h]; heap[h] = t; h = p;
		}
	};

	g[start] = 0.0f;
	push(Dist3(pos[start], pos[goal]), start);
	while (hn > 0) {
		int cur = heap[0].node;
		heap[0] = heap[--hn];
		for (int h = 0;;) {
			int l = 2*h + 1, r = l + 1, m = h;
			if (l < hn && heap[l].f < heap[m].f) m = l;
			if (r < hn && heap[r].f < heap[m].f) m = r;
			if (m == h) break;
			HeapItem t = heap[m]; heap[m] = heap[h]; heap[h] = t; h = m;
		}
		if (closed[cur]) continue;
		closed[cur] = true;
		if (cur == goal) break;
		for (int k = 0; k < linkCount[cur]; k++) {
			int nb = links[cur][k];
			if (nb < 0 || nb >= count || closed[nb]) continue;
			float cost = Dist3(pos[cur], pos[nb]);
			if (variance > 0.0f) cost *= 1.0f + variance * NodeNoise(seed, nb);
			float ng = g[cur] + cost;
			if (ng < g[nb]) {
				g[nb] = ng;
				came[nb] = cur;
				push(ng + Dist3(pos[nb], pos[goal]), nb);
			}
		}
	}
	if (!closed[goal]) return 0;

	int n = 0;
	for (int v = goal; v != -1; v = came[v]) n++;
	int k = n;
	for (int v = goal; v != -1; v = came[v]) outPath[--k] = v;
	return n;
}

} // namespace botmath

#endif // _INCLUDE_SS_BOTS_MATH_H_
