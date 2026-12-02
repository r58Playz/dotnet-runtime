#!/usr/bin/env python3
"""fe/xcstack.py <trace> <perf.map> <from_ms> <to_ms> <REGEX> [top] -- darwin, a Time Profiler capture (j2d/run --xcprof)
and V8's perf map, as fe/xcprof.py reads them: for the window's busiest thread, the samples whose stack holds a frame
matching REGEX, each counted by the nearest Java frame above it (caller side) and below it (toward the leaf). It answers
"which Java code is around this runtime frame": e.g. 'wj_call_interp_inner' names the JIT methods calling into
interpreted ones and what those call back (findings M94: the call-arity bail). from/to are wall ms (window.json's
batch_wall_ms)."""
import collections, re, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import xcprof as X
import xml.etree.ElementTree as ET
trace, mp, fm, tm, rx = sys.argv[1:6]; top = int(sys.argv[6]) if len(sys.argv) > 6 else 30
pm = X.PerfMap(mp); base = X.start_epoch_ms(trace)
lo, hi = (float(fm) - base) * 1e6, (float(tm) - base) * 1e6
root = ET.fromstring(X.export(trace, '/trace-toc/run[@number="1"]/data/table[@schema="time-profile"]'))
ids = {}
def reg(e):
    i = e.get("id")
    if i is not None: ids[i] = e
    for c in e: reg(c)
D = lambda e: ids.get(e.get("ref"), e) if e is not None else None
per = collections.defaultdict(list)
for row in root.iter("row"):
    cs = list(row)
    for c in cs: reg(c)
    t, th, bt = D(cs[0]), D(cs[1]), D(cs[-1])
    tt = int(t.text)
    if tt < lo or tt > hi or bt is None: continue
    fr = []
    for f in bt.iter("frame"):
        f = D(f); nm = f.get("name") or ""; ad = int(f.get("addr", "0"), 16)
        if nm.startswith("0x") or not nm:
            r = pm.lookup(ad); nm = X.STRIP.sub("", r[3:] if r and r.startswith("JS:") else r) if r else f"?{ad:#x}"
        fr.append(nm)
    per[th.get("fmt")].append(fr)
th = max(per, key=lambda k: len(per[k])); smp = per[th]; n = len(smp)
R = re.compile(rx); J = lambda s: "(" in s and not s.startswith(("mono_", "wj_", "interp_"))
pairs = collections.Counter(); hit = 0
for f in smp:
    idx = [i for i, x in enumerate(f) if R.search(x)]
    if not idx: continue
    hit += 1; i = idx[0]
    above = next((x for x in f[i + 1:] if J(x)), "-"); below = next((x for x in reversed(f[:i]) if J(x)), "-")
    pairs[(above, below)] += 1
print(f"{th}: {n} samples, {hit} ({hit / n:.1%}) through /{rx}/")
short = lambda s: re.sub(r"\s*\(.*", "", s.split(" ", 1)[-1])[-95:]
for (a, b), v in pairs.most_common(top):
    print(f"  {v / n:6.2%}  {short(a)}\n            -> {short(b)}")
