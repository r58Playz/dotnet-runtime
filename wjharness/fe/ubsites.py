#!/usr/bin/env python3
"""fe/ubsites.py <rundir> ... -- where the bench thread's unknown-branch resteers land, from a `j2d/run --events U` capture
(PEBS frontend_retired.unknown_branch at its IP, with baclears.any and int_misc.unknown_branch_cycles as counts): a branch
the predictor did not know, found by the decoder, which resteers the front end. V8's jump-table slots (`jmp rel32`, 8 bytes
apart) are the suspect: every module-local `call <funcidx>` goes through one. IPs are classified as
  jump table      in no jitdump record but between wasm records (8 mod 16: surely a jump-table slot)
  entry / body    a wasm function's first instruction, or anything else in it
  native          anything else
Which instruction the event tags (the unknown branch, or the first one after the resteer) is checked against generated
code in the findings note "direct calls and the jump table" (scratchpad/runs/2026-12-13-xmodcall/jt)."""
import bisect, collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
import perfread  # noqa: E402
from jitindex import JitIndex  # noqa: E402
from counts import run_counts  # noqa: E402

WASM = re.compile(r"-(\d+)-(turbofan|liftoff)$")

for d in sys.argv[1:]:
    c = run_counts(d); w = json.load(open(os.path.join(d, "window.json"))); t0, t1 = w["window"]
    tid, steps = c["tid"], c["steps"]
    idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(d, "jit*.dump")), key=os.path.getsize, reverse=True)]
    ws = sorted((j.start[r], j.end[r]) for j in idx for r in range(j.n) if WASM.search(j.name(r)))
    wst = [a for a, _ in ws]
    def near_wasm(ip):
        k = bisect.bisect_right(wst, ip)
        return (k and ip - ws[k - 1][1] < (1 << 20)) or (k < len(ws) and ws[k][0] - ip < (1 << 20))
    pd = os.path.join(d, "perf.data")
    at = perfread.attrs(pd)
    ev = {i: (x["name"], x["period"]) for i, x in enumerate(at)}
    def pick(s): return {i for i, (n, _) in ev.items() if s in n}
    ub, bac, ubc = pick("unknown_branch,"), pick("baclears"), pick("unknown_branch_cycles")
    ub -= ubc
    cyc = {i for i, (n, _) in ev.items() if re.search(r"/cycles(,|/|$)", n)}
    if not ub: sys.exit(f"{d}: no frontend_retired.unknown_branch event (take it with --events U)")
    cls = collections.Counter(); lines = collections.defaultdict(set); tot = 0; nb = 0; nc = 0; cy = 0
    for smp in perfread.samples(pd, t0=t0, t1=t1, want_chain=False, want_lbr=False):
        ai, ip, t, stid = smp[:4]
        if stid != tid: continue
        p = ev[ai][1]
        if ai in cyc: cy += p; continue
        if ai in bac: nb += p; continue
        if ai in ubc: nc += p; continue
        if ai not in ub: continue
        tot += p; g = None
        for j in idx:
            r = j.at(ip, int(t))
            if r >= 0:
                g = ("wasm entry" if ip == j.start[r] else "wasm body") if WASM.search(j.name(r)) else "v8 other"
                break
        if g is None:
            g = ("jump table 8 mod 16" if ip % 16 == 8 else "jump table 0 mod 16") if near_wasm(ip) else "native"
        cls[g] += p; lines[g].add(ip >> 6)
    print(f"== {d}: {steps} ticks, {cy / steps / 1e6:.2f} M cycles a tick; unknown-branch resteers {tot / steps / 1e3:.1f} k a "
          f"tick (PEBS), baclears.any {nb / steps / 1e3:.1f} k, int_misc.unknown_branch_cycles {nc / steps / 1e6:.2f} M a tick "
          f"({nc / max(cy, 1) * 100:.1f}% of cycles)")
    for g, v in cls.most_common():
        print(f"   {g:22s} {v / steps / 1e3:8.1f} k a tick  {v / tot * 100:5.1f}%   distinct lines {len(lines[g])}")
