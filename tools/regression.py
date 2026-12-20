#!/usr/bin/env python3
"""Regression suite: run a bot scenario on every map and check pass/fail limits.

Maps default to every waypoint file in the repo's waypoints/ folder. Each map
runs headless via run_scenario.run() with waypoints on (even if a cfg
turns them off); the limits are in LIMITS below. A single run is noisy, so a
failing map runs again: it passes when most of --runs (default 3) pass, and
stops as soon as the majority is decided (a first pass costs one run).
Exit code 0 when every map passed, 1 otherwise.

Example:
  python regression.py --game-dir "C:/Games/SuicideSurvival" --duration 90
  python regression.py --maps ss_outback ss_greenFog
"""
import argparse
import glob
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_scenario  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

LIMITS = {
    "min_detonations": 1,          # fights must happen at all
    "min_det_success": 0.8,        # share of detonations that went off within 2 s
    "min_kills": 2,
    "max_stuck_per_min": 10.0,     # worst single bot (6-9 is normal noise)
    "max_noroute_share": 0.2,      # A* plans without a route, all bots
}


def check(res, code, limits=LIMITS):
    """Return (failures, summary) for one map's analyze() result and exit code."""
    if code != 0 or res is None:
        return ["server crashed" if code == 2 else "setup failed (no map load / no telemetry)"], ""
    bots = res["bots"].values()
    fails = []
    dets = [x for b in bots for x in b.get("det_latency", [])]
    ok = sum(1 for x in dets if x is not None and x <= 2.0)
    kills = sum(b["kills"] for b in bots)
    repaths = sum(b["repaths"] for b in bots)
    noroute = sum(len(b["noroute"]) for b in bots)
    worst_stuck, worst_name = 0.0, "-"
    for b in bots:
        minutes = b.get("alive_s", 0.0) / 60.0
        if minutes >= 0.25 and len(b["stuck"]) / minutes > worst_stuck:
            worst_stuck, worst_name = len(b["stuck"]) / minutes, b["name"]
    if len(dets) < limits["min_detonations"]:
        fails.append(f"{len(dets)} detonations (< {limits['min_detonations']})")
    elif ok / len(dets) < limits["min_det_success"]:
        fails.append(f"only {ok}/{len(dets)} detonations went off")
    if kills < limits["min_kills"]:
        fails.append(f"{kills} kills (< {limits['min_kills']})")
    if worst_stuck > limits["max_stuck_per_min"]:
        fails.append(f"{worst_name} stuck {worst_stuck:.1f}/min")
    if repaths and noroute / repaths > limits["max_noroute_share"]:
        fails.append(f"{noroute}/{repaths} A* plans without route")
    summary = (f"det {ok}/{len(dets)}, kills {kills}, worst stuck {worst_stuck:.1f}/min, "
               f"noroute {noroute}/{repaths}")
    return fails, summary


def verdict(passes, fails, runs):
    """True/False once decided, else None (run again): a clean first pass is
    enough; after a failure the majority of `runs` decides."""
    need = runs // 2 + 1
    if passes >= need or (passes and not fails):
        return True
    if fails >= need or passes + fails >= runs:
        return False
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game-dir", default=os.environ.get("SS_GAME_DIR"))
    ap.add_argument("--maps", nargs="*", help="default: every waypoints/*.txt in the repo")
    ap.add_argument("--suiciders", type=int, default=3)
    ap.add_argument("--survivors", type=int, default=3)
    ap.add_argument("--duration", type=float, default=90)
    ap.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE")
    ap.add_argument("--runs", type=int, default=3, help="majority of this many runs decides a map (default 3)")
    args = ap.parse_args()
    if not args.game_dir:
        sys.exit("--game-dir (or env SS_GAME_DIR) is required")
    maps = args.maps or sorted(os.path.splitext(os.path.basename(p))[0]
                               for p in glob.glob(os.path.join(REPO, "waypoints", "*.txt")))

    results = []
    for m in maps:
        print(f"=== {m} ===", flush=True)
        npass = nfail = 0
        ok = None
        while ok is None:
            t = time.time()
            code, res = run_scenario.run(argparse.Namespace(
                game_dir=args.game_dir, map=m, suiciders=args.suiciders, survivors=args.survivors,
                duration=args.duration, set=["ss_bot_waypoints_enabled=1"] + args.set,  # also when a cfg turns them off
                cmd=[], port=27099, png=None), verbose=False)
            fails, summary = check(res, code)
            npass, nfail = npass + (not fails), nfail + bool(fails)
            ok = verdict(npass, nfail, args.runs)
            print(f"{'PASS' if not fails else 'FAIL'}  {summary}  ({time.time() - t:.0f}s)"
                  + "".join(f"\n      - {f}" for f in fails), flush=True)
            if fails:
                last_fail = (fails, summary, res["log"] if res else None)
        runs = f" [{npass}/{npass + nfail} runs passed]" if npass + nfail > 1 else ""
        if ok:
            results.append((m, [], summary + runs, None))
        else:
            results.append((m, last_fail[0], last_fail[1] + runs, last_fail[2]))

    print("\nSummary:")
    for m, fails, summary, log in results:
        print(f"  {'PASS' if not fails else 'FAIL'}  {m:<20} {summary}" + (f"\n        log {log}" if fails and log else ""))
    failed = sum(1 for _, f, _, _ in results if f)
    print(f"\n{len(results) - failed}/{len(results)} maps passed.")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
