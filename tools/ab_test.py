#!/usr/bin/env python3
"""A/B test: run the same bot scenario with two cvar sets and compare outcomes.

Each map runs --runs times per variant (A and B alternate, so a slow PC or a
warm cache hits both alike). Per map and in total it prints the median per
run of Suicider kills, Survivor kills and detonations.

Example (is the pincer attack an improvement?):
  python ab_test.py --game-dir "C:/Games/SuicideSurvival" \\
      --a ss_bot_suicider_pincer=0 --b ss_bot_suicider_pincer=1 \\
      --maps ss_outback ss_castleyard_v2 --runs 3
"""
import argparse
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_scenario  # noqa: E402

TEAM_SUICIDERS, TEAM_SURVIVORS = 2, 3
METRICS = ("suicider_kills", "survivor_kills", "detonations")


def metrics(res):
    """One run's analyze() result -> {metric: value}."""
    bots = res["bots"].values()
    return {
        "suicider_kills": sum(b["kills"] for b in bots if b["team"] == TEAM_SUICIDERS),
        "survivor_kills": sum(b["kills"] for b in bots if b["team"] == TEAM_SURVIVORS),
        "detonations": sum(len(b.get("det_latency", [])) for b in bots),
    }


def medians(runs):
    """List of metrics() dicts -> {metric: median}, empty dict for no runs."""
    return {k: statistics.median(r[k] for r in runs) for k in METRICS} if runs else {}


def fmt(m):
    return "  ".join(f"{k} {m[k]:5.1f}" for k in METRICS) if m else "no successful run"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game-dir", default=os.environ.get("SS_GAME_DIR"))
    ap.add_argument("--maps", nargs="+", required=True)
    ap.add_argument("--a", action="append", default=[], metavar="CVAR=VALUE", help="variant A cvars")
    ap.add_argument("--b", action="append", default=[], metavar="CVAR=VALUE", help="variant B cvars")
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--suiciders", type=int, default=4)
    ap.add_argument("--survivors", type=int, default=2)
    ap.add_argument("--duration", type=float, default=120)
    args = ap.parse_args()
    if not args.game_dir:
        sys.exit("--game-dir (or env SS_GAME_DIR) is required")

    allruns = {"A": [], "B": []}
    for m in args.maps:
        runs = {"A": [], "B": []}
        for i in range(args.runs):
            for label, sets in (("A", args.a), ("B", args.b)):
                code, res = run_scenario.run(argparse.Namespace(
                    game_dir=args.game_dir, map=m, suiciders=args.suiciders, survivors=args.survivors,
                    duration=args.duration, set=["ss_bot_waypoints_enabled=1"] + sets,
                    cmd=[], port=27099, png=None), verbose=False)
                if code != 0 or not res:
                    print(f"{m} {label} run {i + 1}: failed (exit {code})", flush=True)
                    continue
                r = metrics(res)
                runs[label].append(r)
                print(f"{m} {label} run {i + 1}: {fmt(r)}", flush=True)
        for label in runs:
            allruns[label] += runs[label]
            print(f"  {m:<24} {label} median  {fmt(medians(runs[label]))}", flush=True)

    print(f"\nAll maps, median per run (A = {' '.join(args.a) or 'defaults'}, B = {' '.join(args.b) or 'defaults'}):")
    for label in ("A", "B"):
        print(f"  {label} ({len(allruns[label])} runs)  {fmt(medians(allruns[label]))}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
