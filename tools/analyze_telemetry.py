#!/usr/bin/env python3
"""Summarize an ss_bots_mm telemetry log and draw a top-down map.

The plugin writes the log with `ss_bot_telemetry 1` to
<mod>/addons/ss_bots_mm/logs/<map>_<date>_<time>.jsonl.

Usage:
  python analyze_telemetry.py LOG_OR_DIR [--since SECONDS] [--bot NAME_OR_ID] [--png OUT.png]

LOG_OR_DIR: a .jsonl file, or a folder (its newest .jsonl is used).
--since:    only the last N seconds (handy while the game is running).
--png:      where to save the map (default: next to the log, same name).
"""
import argparse
import glob
import json
import math
import os
import sys
from collections import Counter, defaultdict

BLOCKED_MOVE = 50.0   # intended speed (u/s) above which "not moving" means blocked
BLOCKED_DISP = 2.0    # displacement (u) per snapshot below which the bot didn't move
TELEPORT = 300.0      # displacement per snapshot above which it's a respawn, not motion
HOTSPOT_CELL = 128.0  # grid size (u) for clustering problem positions


def load(path):
    """JSON objects from a .jsonl file; a half-written last line (live log) is skipped."""
    events = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                events.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return events


def resolve_log(arg):
    if os.path.isdir(arg):
        logs = glob.glob(os.path.join(arg, "*.jsonl"))
        if not logs:
            sys.exit(f"no .jsonl logs in {arg}")
        return max(logs, key=os.path.getmtime)
    return arg


def dist2d(a, b):
    return math.hypot(a[0] - b[0], a[1] - b[1])


def hotspots(points, top=5):
    """Cluster positions on a grid; [(x, y, count)] busiest cells first."""
    cells = Counter((round(p[0] / HOTSPOT_CELL), round(p[1] / HOTSPOT_CELL)) for p in points)
    return [(cx * HOTSPOT_CELL, cy * HOTSPOT_CELL, n) for (cx, cy), n in cells.most_common(top)]


def graph_stats(graph):
    nodes = graph.get("nodes", []) if graph else []
    links = graph.get("links", []) if graph else []
    n = len(nodes)
    parent = list(range(n))

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    touched = set()
    for a, b in links:
        if 0 <= a < n and 0 <= b < n:
            touched.update((a, b))
            parent[find(a)] = find(b)
    sizes = Counter(find(i) for i in range(n))
    isolated = [i for i in range(n) if i not in touched]
    return {
        "nodes": n,
        "links": len(links),
        "isolated": isolated,
        "components": len(sizes),
        "largest_share": (max(sizes.values()) / n) if n else 0.0,
    }


def new_bot():
    return {
        "name": "?", "team": 0, "samples": 0, "alive_samples": 0, "states": Counter(),
        "distance": 0.0, "blocked": [], "stuck": [], "repaths": 0, "noroute": [], "at_goal": 0,
        "wp_reached": 0, "target_changes": 0, "attacks": 0, "attacks_unseen": 0, "deaths": [],
        "pushes": 0, "combat_samples": 0, "combat_visible": 0, "wander_unreachable": 0,
        "forgets": 0, "tracks": [[]], "last_pos": None,
    }


def analyze(events, since=None, bot_filter=None):
    session = next((e for e in events if e.get("ev") == "session"), {})
    dt = session.get("tick_interval") or 1.0 / 66.0
    interval = session.get("interval") or 8
    graph = None
    for e in events:
        if e.get("ev") == "graph":
            graph = e

    ticks = [e["t"] for e in events if "t" in e]
    if since and ticks:
        cutoff = max(ticks) - since / dt
        events = [e for e in events if e.get("t", 0) >= cutoff]
        ticks = [e["t"] for e in events if "t" in e]
    t0 = min(ticks) if ticks else 0

    def wanted(bid, name=None):
        if bot_filter is None:
            return True
        return str(bid) == str(bot_filter) or (name is not None and name == bot_filter)

    bots = defaultdict(new_bot)
    names = {}
    marks = []
    for e in events:
        ev = e.get("ev")
        bid = e.get("id")
        if ev == "bot":
            names[bid] = e.get("n", "?")
        if ev == "mark":
            marks.append(((e["t"] - t0) * dt, e.get("pos", [0, 0, 0]), e.get("text", "")))
            continue
        if bid is None or not wanted(bid, names.get(bid)):
            continue
        b = bots[bid]
        if ev == "bot":
            b["name"], b["team"] = e.get("n", "?"), e.get("team", 0)
            b["samples"] += 1
            pos = e["pos"]
            if not e.get("alive"):
                b["last_pos"] = None
                if b["tracks"][-1]:
                    b["tracks"].append([])
                continue
            b["alive_samples"] += 1
            b["states"][e.get("st", "?")] += 1
            if e.get("st") == "combat":
                b["combat_samples"] += 1
                b["combat_visible"] += 1 if e.get("vis") else 0
            b["pushes"] += e.get("push", 0)
            mv = math.hypot(*e.get("mv", [0, 0]))
            if b["last_pos"] is not None:
                d = dist2d(pos, b["last_pos"])
                if d > TELEPORT:
                    b["tracks"].append([])
                else:
                    b["distance"] += d
                    if mv > BLOCKED_MOVE and d < BLOCKED_DISP:
                        b["blocked"].append(pos)
            b["last_pos"] = pos
            b["tracks"][-1].append((pos[0], pos[1]))
        elif ev == "stuck":
            b["stuck"].append(e["pos"])
        elif ev == "repath":
            b["repaths"] += 1
            if e.get("res") == -1:
                b["noroute"].append((e.get("pos", [0, 0, 0]), e.get("goal", [0, 0, 0])))
            elif e.get("res") == -2:
                b["at_goal"] += 1
        elif ev == "wp_reached":
            b["wp_reached"] += 1
        elif ev == "target":
            b["target_changes"] += 1
        elif ev == "attack":
            b["attacks"] += 1
            b["attacks_unseen"] += 0 if e.get("vis") else 1
        elif ev == "death":
            b["deaths"].append(e["pos"])
        elif ev == "wander" and not e.get("reachable", 1):
            b["wander_unreachable"] += 1
        elif ev == "forget":
            b["forgets"] += 1

    gs = graph_stats(graph)
    sample_s = interval * dt
    findings = []
    cv = session.get("cvars", {})
    if cv.get("waypoints_enabled") and gs["nodes"] == 0:
        findings.append("Waypoints are enabled but the map has none (ss_waypoint_generate?).")
    if not cv.get("waypoints_enabled", 1):
        findings.append("ss_bot_waypoints_enabled is 0: bots never use the graph.")
    if gs["isolated"]:
        findings.append(f"{len(gs['isolated'])} isolated waypoint(s) without links "
                        f"(e.g. #{', #'.join(map(str, gs['isolated'][:8]))}).")
    if gs["components"] > 1:
        findings.append(f"Waypoint graph is split into {gs['components']} parts; the largest holds "
                        f"{gs['largest_share']:.0%} of the nodes. Routes between parts are impossible.")

    all_stuck, all_blocked, all_noroute = [], [], []
    for bid, b in sorted(bots.items()):
        alive_s = b["alive_samples"] * sample_s
        b["alive_s"] = alive_s
        all_stuck += b["stuck"]
        all_blocked += b["blocked"]
        all_noroute += [p for p, _ in b["noroute"]]
        if alive_s < 5:
            continue
        label = f"{b['name']} (#{bid})"
        blocked_share = len(b["blocked"]) / max(1, b["alive_samples"])
        if blocked_share > 0.15:
            spot = hotspots(b["blocked"], 1)[0]
            findings.append(f"{label}: blocked {blocked_share:.0%} of its alive time "
                            f"(wants to move, doesn't), mostly near ({spot[0]:.0f}, {spot[1]:.0f}).")
        minutes = alive_s / 60.0
        if len(b["stuck"]) / minutes > 1.0:
            findings.append(f"{label}: {len(b['stuck'])} stuck recoveries ({len(b['stuck']) / minutes:.1f}/min).")
        if b["repaths"] >= 5 and len(b["noroute"]) / b["repaths"] > 0.2:
            findings.append(f"{label}: {len(b['noroute'])} of {b['repaths']} A* plans found no route "
                            f"(graph gaps between bot and goal).")
        if b["target_changes"] / minutes > 20:
            findings.append(f"{label}: {b['target_changes'] / minutes:.0f} target switches/min (oscillation).")
        if b["combat_samples"] >= 20 and b["combat_visible"] / b["combat_samples"] < 0.2:
            findings.append(f"{label}: target visible in only {b['combat_visible'] / b['combat_samples']:.0%} "
                            f"of combat time (chasing memories / blocked view).")
        if b["attacks_unseen"]:
            findings.append(f"{label}: {b['attacks_unseen']} attack(s) without seeing the target.")
        if b["wander_unreachable"]:
            findings.append(f"{label}: {b['wander_unreachable']} search goal(s) picked without a route.")
        idle = b["states"]["idle"] / max(1, b["alive_samples"])
        if idle > 0.3:
            findings.append(f"{label}: idle {idle:.0%} of its alive time.")

    return {
        "session": session, "graph": graph, "graph_stats": gs, "bots": dict(bots), "marks": marks,
        "duration_s": ((max(ticks) - t0) * dt) if ticks else 0.0, "findings": findings,
        "stuck_hotspots": hotspots(all_stuck), "blocked_hotspots": hotspots(all_blocked),
        "noroute_hotspots": hotspots(all_noroute),
    }


def report(res):
    s, gs = res["session"], res["graph_stats"]
    out = [f"Map {s.get('map', '?')}  version {s.get('version', '?')}  span {res['duration_s']:.0f}s",
           f"Graph: {gs['nodes']} waypoints, {gs['links']} links, {len(gs['isolated'])} isolated, "
           f"{gs['components']} part(s)", ""]
    out.append(f"{'bot':<18}{'team':>5}{'alive s':>9}{'dist':>8}{'blocked':>9}{'stuck':>7}"
               f"{'repath':>8}{'noroute':>9}{'wp':>6}{'tgt/min':>9}{'atk':>5}{'death':>7}{'push':>7}  states")
    for bid, b in sorted(res["bots"].items()):
        alive_s = b.get("alive_s", 0.0)
        tpm = b["target_changes"] / (alive_s / 60.0) if alive_s > 0 else 0.0
        states = " ".join(f"{k}:{v / max(1, b['alive_samples']):.0%}" for k, v in b["states"].most_common())
        out.append(f"{b['name'][:17]:<18}{b['team']:>5}{alive_s:>9.0f}{b['distance']:>8.0f}"
                   f"{len(b['blocked']) / max(1, b['alive_samples']):>9.0%}{len(b['stuck']):>7}"
                   f"{b['repaths']:>8}{len(b['noroute']):>9}{b['wp_reached']:>6}{tpm:>9.1f}"
                   f"{b['attacks']:>5}{len(b['deaths']):>7}{b['pushes']:>7}  {states}")
    for title, key in (("Stuck hotspots", "stuck_hotspots"), ("Blocked hotspots", "blocked_hotspots"),
                       ("No-route hotspots", "noroute_hotspots")):
        if res[key]:
            out.append(f"\n{title} ({HOTSPOT_CELL:.0f}u cells): "
                       + ", ".join(f"({x:.0f},{y:.0f})x{n}" for x, y, n in res[key]))
    if res["marks"]:
        out.append("\nMarks:")
        out += [f"  {t:7.1f}s ({p[0]:.0f},{p[1]:.0f})  {txt}" for t, p, txt in res["marks"]]
    out.append("\nFindings:" if res["findings"] else "\nFindings: none")
    out += [f"  - {f}" for f in res["findings"]]
    return "\n".join(out)


def plot(res, out_path):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.collections import LineCollection

    fig, ax = plt.subplots(figsize=(13, 13), dpi=110)
    graph = res["graph"] or {}
    nodes = graph.get("nodes", [])
    links = [(nodes[a][:2], nodes[b][:2]) for a, b in graph.get("links", [])
             if a < len(nodes) and b < len(nodes)]
    if links:
        ax.add_collection(LineCollection(links, colors="#bbbbbb", linewidths=0.6, zorder=1))
    if nodes:
        iso = set(res["graph_stats"]["isolated"])
        ax.scatter([n[0] for i, n in enumerate(nodes) if i not in iso],
                   [n[1] for i, n in enumerate(nodes) if i not in iso], s=6, c="#888888", zorder=2,
                   label="waypoint")
        if iso:
            ax.scatter([nodes[i][0] for i in iso], [nodes[i][1] for i in iso], s=30, facecolors="none",
                       edgecolors="magenta", zorder=3, label="isolated waypoint")

    cmap = plt.get_cmap("tab10")
    for k, (bid, b) in enumerate(sorted(res["bots"].items())):
        color = cmap(k % 10)
        first = True
        for track in b["tracks"]:
            if len(track) > 1:
                ax.plot([p[0] for p in track], [p[1] for p in track], color=color, lw=1.1, alpha=0.75,
                        zorder=4, label=f"{b['name']} (#{bid})" if first else None)
                first = False

    def pts(key_points, **kw):
        if key_points:
            ax.scatter([p[0] for p in key_points], [p[1] for p in key_points], zorder=6, **kw)

    bots = res["bots"].values()
    pts([p for b in bots for p in b["blocked"]], s=8, c="gold", alpha=0.5, label="blocked")
    pts([p for b in bots for p in b["stuck"]], s=60, c="red", marker="x", label="stuck recovery")
    pts([p for b in bots for p, _ in b["noroute"]], s=40, c="orange", marker="^", label="no A* route")
    pts([p for b in bots for p in b["deaths"]], s=40, facecolors="none", edgecolors="black",
        label="death")
    for t, p, txt in res["marks"]:
        ax.scatter([p[0]], [p[1]], s=150, c="blue", marker="*", zorder=7)
        ax.annotate(f"{t:.0f}s {txt}", (p[0], p[1]), fontsize=8, color="blue", zorder=7)

    ax.set_aspect("equal", adjustable="datalim")
    ax.autoscale_view()
    ax.grid(True, lw=0.3, alpha=0.5)
    s = res["session"]
    ax.set_title(f"{s.get('map', '?')}  —  {res['duration_s']:.0f}s, {len(res['bots'])} bot(s)  (top-down, x/y)")
    ax.legend(loc="upper right", fontsize=8, markerscale=1.5)
    fig.tight_layout()
    fig.savefig(out_path)
    plt.close(fig)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log", help=".jsonl log or a folder of logs (newest is used)")
    ap.add_argument("--since", type=float, help="only the last N seconds")
    ap.add_argument("--bot", help="only this bot (entindex or name)")
    ap.add_argument("--png", help="output image (default: next to the log)")
    args = ap.parse_args()

    path = resolve_log(args.log)
    res = analyze(load(path), since=args.since, bot_filter=args.bot)
    print(f"Log: {path}")
    print(report(res))
    out = args.png or os.path.splitext(path)[0] + ".png"
    plot(res, out)
    print(f"\nMap image: {out}")


if __name__ == "__main__":
    main()
