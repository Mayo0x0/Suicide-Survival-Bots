"""Self-check for analyze_telemetry.py on a small synthetic log. Run: python test_analyze_telemetry.py"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_telemetry as at


def bot(t, pos, mv=(0, 0), st="combat", vis=1, alive=1):
    return {"t": t, "ev": "bot", "id": 2, "n": "Shrub_01", "team": 2, "alive": alive, "pos": list(pos),
            "st": st, "vis": vis, "mv": list(mv), "push": 1}


events = [
    {"t": 0, "ev": "session", "map": "ss_test", "version": "x", "tick_interval": 0.015, "interval": 8,
     "cvars": {"waypoints_enabled": 1}},
    # Two linked pairs (two parts) plus one isolated node.
    {"t": 0, "ev": "graph", "nodes": [[0, 0, 0], [100, 0, 0], [1000, 0, 0], [1100, 0, 0], [5000, 0, 0]],
     "links": [[0, 1], [1, 0], [2, 3]]},
]
t = 0
for i in range(40):                      # moving along x
    t += 8
    events.append(bot(t, (i * 10, 0, 0), mv=(300, 0)))
for _ in range(40):                      # wants to move, doesn't: blocked
    t += 8
    events.append(bot(t, (390, 0, 0), mv=(300, 0)))
events += [
    {"t": t, "ev": "stuck", "id": 2, "pos": [390, 0, 0], "moved": 0.5, "prog": 0, "pushable": 0, "blocker": "?"},
    {"t": t, "ev": "repath", "id": 2, "pos": [390, 0, 0], "goal": [1000, 0, 0], "res": -1, "next": 2},
    {"t": t, "ev": "attack", "id": 2, "tgt": 3, "rd": 100, "vis": 0},
    {"t": t, "ev": "mark", "pos": [390, 0, 0], "text": "stuck at wall"},
    {"t": t + 8, "ev": "death", "id": 2, "pos": [390, 0, 0]},
]

with tempfile.TemporaryDirectory() as d:
    log = os.path.join(d, "ss_test.jsonl")
    with open(log, "w", encoding="utf-8") as f:
        for e in events:
            f.write(json.dumps(e) + "\n")
        f.write('{"t": 9999, "ev": "bot", "id"')  # half-written live line must be ignored
    assert at.resolve_log(d) == log

    res = at.analyze(at.load(log))
    gs = res["graph_stats"]
    assert gs["nodes"] == 5 and gs["isolated"] == [4] and gs["components"] == 3, gs
    b = res["bots"][2]
    assert b["alive_samples"] == 80, b["alive_samples"]
    assert len(b["blocked"]) == 40, len(b["blocked"])      # every stationary sample (390 -> 390)
    assert len(b["stuck"]) == 1 and len(b["noroute"]) == 1 and b["attacks_unseen"] == 1
    assert abs(b["distance"] - 390) < 1e-6, b["distance"]
    text = " ".join(res["findings"])
    for needle in ("isolated", "split into 2 parts", "blocked"):
        assert needle in text, (needle, res["findings"])
    assert "without seeing" not in text  # a committed Suicider keeps pressing on purpose
    assert res["marks"] and res["marks"][0][2] == "stuck at wall"

    since = at.analyze(at.load(log), since=0.5)            # last 0.5s only = ~4 samples
    assert since["bots"][2]["alive_samples"] <= 5, since["bots"][2]["alive_samples"]

    report = at.report(res)
    assert "Shrub_01" in report and "Findings:" in report
    png = os.path.join(d, "out.png")
    at.plot(res, png)
    assert os.path.getsize(png) > 10000

print("ok")
