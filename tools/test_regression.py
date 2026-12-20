"""Self-check for regression.check(). Run: python test_regression.py"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import regression as rg


def bot(name, kills=0, stuck=0, alive_s=120.0, repaths=10, noroute=0, dets=()):
    return {"name": name, "kills": kills, "stuck": [[0, 0, 0]] * stuck, "alive_s": alive_s,
            "repaths": repaths, "noroute": [([0, 0, 0], [1, 1, 1])] * noroute, "det_latency": list(dets)}


good = {"bots": {2: bot("S", kills=2, dets=(0.5, 1.0)), 3: bot("V", kills=3)}}
fails, summary = rg.check(good, 0)
assert fails == [], fails
assert "det 2/2" in summary

bad = {"bots": {2: bot("S", stuck=30, noroute=8, dets=(None, 3.0, 1.0)), 3: bot("V")}}
fails, _ = rg.check(bad, 0)
assert any("detonations went off" in f for f in fails), fails
assert any("kills" in f for f in fails), fails
assert any("stuck 15.0/min" in f for f in fails), fails
assert any("without route" in f for f in fails), fails

assert rg.check(None, 2)[0] == ["server crashed"]
assert rg.check(good, 1)[0][0].startswith("setup failed")
assert rg.verdict(1, 0, 3) is True                                    # first pass decides
assert rg.verdict(0, 1, 3) is None and rg.verdict(1, 1, 3) is None    # run again
assert rg.verdict(2, 1, 3) is True
assert rg.verdict(0, 2, 3) is False and rg.verdict(1, 2, 3) is False
assert rg.verdict(1, 0, 1) is True and rg.verdict(0, 1, 1) is False
print("ok")
