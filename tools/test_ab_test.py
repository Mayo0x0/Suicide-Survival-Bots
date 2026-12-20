"""Self-check for ab_test.metrics()/medians(). Run: python test_ab_test.py"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ab_test as ab


def bot(team, kills, dets=()):
    return {"team": team, "kills": kills, "det_latency": list(dets)}


res = {"bots": {1: bot(2, 3, (0.5, None)), 2: bot(2, 1, (1.0,)), 3: bot(3, 5), 4: bot(0, 9)}}
assert ab.metrics(res) == {"suicider_kills": 4, "survivor_kills": 5, "detonations": 3}

runs = [{"suicider_kills": k, "survivor_kills": 10, "detonations": 2} for k in (1, 7, 3)]
assert ab.medians(runs) == {"suicider_kills": 3, "survivor_kills": 10, "detonations": 2}
assert ab.medians([]) == {}
assert ab.fmt({}) == "no successful run"
print("ok")
