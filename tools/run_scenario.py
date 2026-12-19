#!/usr/bin/env python3
"""Run an unattended bot test on a local dedicated server and analyze it.

Starts srcds.exe (no graphics) with -condebug, waits for the map, sends the
scenario through the plugin's command inbox (cmd.txt), records telemetry for
--duration seconds, quits the server and prints the analyze_telemetry report.
Exit code 2 if the server died during the run (crash), 1 on setup problems.

Example:
  python run_scenario.py --game-dir "C:/Games/SuicideSurvival" --map ss_outback \\
      --suiciders 3 --survivors 3 --duration 90 --set ss_bot_waypoints_enabled=1

--game-dir is the folder with srcds.exe (default: env SS_GAME_DIR).
"""
import argparse
import glob
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_telemetry as at  # noqa: E402

MOD = "SuicideSurvival"


def tail(path, n=40):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.readlines()[-n:]
    except OSError:
        return []


def wait_for(pred, timeout, proc, what):
    end = time.time() + timeout
    while time.time() < end:
        if proc.poll() is not None:
            return False
        if pred():
            return True
        time.sleep(0.5)
    print(f"timeout waiting for {what}")
    return False


def send(inbox, lines):
    # Appending is safe: the plugin renames cmd.txt before reading it.
    with open(inbox, "a", encoding="ascii") as f:
        for line in lines:
            f.write(line + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game-dir", default=os.environ.get("SS_GAME_DIR"))
    ap.add_argument("--map", default="ss_outback")
    ap.add_argument("--suiciders", type=int, default=3)
    ap.add_argument("--survivors", type=int, default=3)
    ap.add_argument("--duration", type=float, default=60, help="seconds of telemetry after bots joined")
    ap.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE", help="cvar before bots join")
    ap.add_argument("--cmd", action="append", default=[], help="extra console command after bots joined")
    ap.add_argument("--port", type=int, default=27099)
    ap.add_argument("--png", help="output image (default: next to the log)")
    args = ap.parse_args()
    if not args.game_dir:
        sys.exit("--game-dir (or env SS_GAME_DIR) is required")
    code, _ = run(args)
    return code


def run(args, verbose=True):
    """Run one scenario. Returns (exit code, analyze() result or None)."""
    srcds = os.path.join(args.game_dir, "srcds.exe")
    mod_dir = os.path.join(args.game_dir, MOD)
    console = os.path.join(mod_dir, "console.log")
    inbox = os.path.join(mod_dir, "addons", "ss_bots_mm", "cmd.txt")
    logs_dir = os.path.join(mod_dir, "addons", "ss_bots_mm", "logs")
    if not os.path.isfile(srcds):
        print(f"srcds.exe not found in {args.game_dir}")
        return 1, None
    for stale in (console, inbox):
        if os.path.exists(stale):
            os.remove(stale)

    started = time.time()
    proc = subprocess.Popen(
        [srcds, "-console", "-game", MOD, "-condebug", "-port", str(args.port),
         "+sv_lan", "1", "+maxplayers", str(max(2, args.suiciders + args.survivors + 1)), "+map", args.map],
        cwd=args.game_dir)
    print(f"srcds pid {proc.pid}, map {args.map}")
    crashed = False
    log = None
    try:
        def console_has(text):
            return any(text in line for line in tail(console, 400))

        if not wait_for(lambda: console_has("[ss_bots] level init"), 120, proc, "map load"):
            return (2 if proc.poll() is not None else 1), None
        time.sleep(2)  # let ss_botpush.smx report the physics offset

        send(inbox, [" ".join(kv.split("=", 1)) for kv in args.set]
             + ["ss_bot_telemetry 1",
                f"ss_bot_addmany {args.suiciders} suicider" if args.suiciders else "",
                f"ss_bot_addmany {args.survivors} survivor" if args.survivors else ""]
             + args.cmd)

        def new_log():
            files = [f for f in glob.glob(os.path.join(logs_dir, "*.jsonl")) if os.path.getmtime(f) >= started]
            return max(files, key=os.path.getmtime) if files else None

        if not wait_for(lambda: new_log() is not None, 30, proc, "telemetry log"):
            return (2 if proc.poll() is not None else 1), None
        log = new_log()
        print(f"recording {args.duration:.0f}s -> {log}")
        end = time.time() + args.duration
        while time.time() < end and proc.poll() is None:
            time.sleep(1)
        crashed = proc.poll() is not None
        if not crashed:
            send(inbox, ["ss_bot_telemetry 0", "quit"])
            try:
                proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                pass
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    if crashed:
        print("\n*** SERVER DIED DURING THE RUN. Last console lines:")
        print("".join(tail(console, 40)))
    plugin_lines = [l for l in tail(console, 5000) if "SS Bots" in l or "ss_bot" in l or "SSBOTS" in l]
    if plugin_lines and verbose:
        print("\nPlugin console output (last 25):")
        print("".join(plugin_lines[-25:]))
    res = None
    if log:
        res = at.analyze(at.load(log))
        res["log"] = log
        out = args.png or os.path.splitext(log)[0] + ".png"
        at.plot(res, out)
        if verbose:
            print(at.report(res))
            print(f"\nLog: {log}\nMap image: {out}")
    return (2 if crashed else 0), res

if __name__ == "__main__":
    sys.exit(main())
