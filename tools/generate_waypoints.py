#!/usr/bin/env python3
"""Generate flood-fill waypoints for every installed map that has none.

For each <mod>/maps/*.bsp without <mod>/addons/ss_bots_mm/waypoints/<map>.txt
it starts the headless server (run_scenario.run), runs ss_waypoint_generate and
ss_waypoint_save, and reports the node count. --force regenerates all maps
(the old file is kept as <map>.txt.bak). --to-repo also copies the result into
the repo's waypoints/ folder.

Example:
  python generate_waypoints.py --game-dir "C:/Games/SuicideSurvival"
  python generate_waypoints.py --maps ss_newmap --spacing 96 --to-repo
"""
import argparse
import glob
import os
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_scenario  # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def count_nodes(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return sum(1 for line in f if line.startswith("wp "))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game-dir", default=os.environ.get("SS_GAME_DIR"))
    ap.add_argument("--maps", nargs="*", help="default: every installed map without waypoints")
    ap.add_argument("--force", action="store_true", help="also regenerate maps that have waypoints")
    ap.add_argument("--spacing", type=int, default=128)
    ap.add_argument("--to-repo", action="store_true", help="copy results into the repo's waypoints/")
    args = ap.parse_args()
    if not args.game_dir:
        sys.exit("--game-dir (or env SS_GAME_DIR) is required")
    mod = os.path.join(args.game_dir, run_scenario.MOD)
    wp_dir = os.path.join(mod, "addons", "ss_bots_mm", "waypoints")
    maps = args.maps or sorted(os.path.splitext(os.path.basename(p))[0]
                               for p in glob.glob(os.path.join(mod, "maps", "*.bsp")))
    todo = [m for m in maps if args.force or args.maps or not os.path.exists(os.path.join(wp_dir, m + ".txt"))]
    if not todo:
        print("every map already has waypoints (use --force to regenerate)")
        return 0

    failed = 0
    for m in todo:
        out = os.path.join(wp_dir, m + ".txt")
        had_old = os.path.exists(out)
        if had_old:
            shutil.copy2(out, out + ".bak")
            os.remove(out)  # so a failed run can't look like success
        print(f"=== {m} ===", flush=True)
        # One bot so the telemetry log the runner waits for gets written.
        code, _ = run_scenario.run(argparse.Namespace(
            game_dir=args.game_dir, map=m, suiciders=1, survivors=0, duration=5, port=27099, png=None,
            set=[], cmd=[f"ss_waypoint_generate {args.spacing}", "ss_waypoint_save"]), verbose=False)
        if code != 0 or not os.path.exists(out):
            failed += 1
            print(f"FAIL  exit {code}, no waypoint file" + (" (old one restored)" if had_old else ""))
            if had_old:
                shutil.copy2(out + ".bak", out)
            continue
        print(f"OK    {count_nodes(out)} waypoints -> {out}")
        if args.to_repo:
            shutil.copy2(out, os.path.join(REPO, "waypoints", m + ".txt"))
    print(f"\n{len(todo) - failed}/{len(todo)} maps generated.")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
