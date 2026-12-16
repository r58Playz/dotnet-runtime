#!/usr/bin/env python3
"""fe/l1isites.py <rundir> ... -- where the bench thread's L1i misses land (j2d/run --events F: PEBS
frontend_retired.l1i_miss, each sample at the IP of the retired instruction whose fetch missed), as misses a tick and a
share, by:
  jit / main wasm, TurboFan or Liftoff  (jitdump records; main = the app's own module, function index >= 20000)
    entry   the 64-byte line holding the function's first instruction (what a call lands on)
    body    any other line
  jump table   an IP in no record but between wasm records (perf has no mmap for wasm code: V8 reserves code spaces
               PROT_NONE and commits them later), and 8 mod 16 or a far-jump slot: every module-local `call <funcidx>`
               lands on its callee's jump-table slot first (RelocInfo::WASM_CALL, v8 src/wasm/wasm-code-manager.cc)
  native       anything else (chromium's text, embedded builtins)
Also icache_data.stalls cycles and completed iTLB walks a tick, which the shares can be read against (proportional: a miss is not a fixed cost)."""
import bisect, collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
import perfread  # noqa: E402
from jitindex import JitIndex  # noqa: E402
from counts import run_counts  # noqa: E402

for d in sys.argv[1:]:
    c = run_counts(d); w = json.load(open(os.path.join(d, "window.json"))); t0, t1 = w["window"]
    tid, steps = c["tid"], c["steps"]
    idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(d, "jit*.dump")), key=os.path.getsize, reverse=True)]
    # the span of wasm code: sorted starts/ends of every wasm record, to tell a jump-table IP from native text
    ws = sorted((j.start[r], j.end[r]) for j in idx for r in range(j.n) if re.search(r"-\d+-(turbofan|liftoff)$", j.name(r)))
    wstarts = [a for a, _ in ws]
    def near_wasm(ip):
        k = bisect.bisect_right(wstarts, ip)
        lo = ws[k - 1][1] if k else None; hi = ws[k][0] if k < len(ws) else None
        return (lo is not None and ip - lo < (1 << 20)) or (hi is not None and hi - ip < (1 << 20))
    pd = os.path.join(d, "perf.data")
    at = perfread.attrs(pd)
    ev = {i: (x["name"], x["period"]) for i, x in enumerate(at)}
    l1i = {i for i, (n, _) in ev.items() if "l1i_miss" in n}
    stall = {i for i, (n, _) in ev.items() if "icache_data.stalls" in n}
    walks = {i for i, (n, _) in ev.items() if "itlb_misses.walk_completed" in n}
    cycles = {i for i, (n, _) in ev.items() if re.search(r"/cycles(,|/|$)", n)}
    if not l1i: sys.exit(f"{d}: no frontend_retired.l1i_miss event (take it with --events F)")
    cls = collections.Counter(); tot = 0; st = 0; cy = 0; wk = 0
    lines = collections.defaultdict(collections.Counter)
    for s in perfread.samples(pd, t0=t0, t1=t1, want_chain=False, want_lbr=False):
        ai, ip, t, stid = s[:4]
        if stid != tid: continue
        if ai in stall: st += ev[ai][1]; continue
        if ai in walks: wk += ev[ai][1]; continue
        if ai in cycles: cy += ev[ai][1]; continue
        if ai not in l1i: continue
        p = ev[ai][1]; tot += p
        g = None
        for j in idx:
            r = j.at(ip, int(t))
            if r >= 0:
                m = re.search(r"-(\d+)-(turbofan|liftoff)$", j.name(r))
                if m:
                    who = ("main " if int(m.group(1)) >= 20000 else "jit ") + m.group(2)
                    g = (who, "entry" if (ip >> 6) == (j.start[r] >> 6) else "body")
                else:
                    g = ("v8 " + j.name(r).split(":")[0][:12], "")
                break
        if g is None:
            if near_wasm(ip):
                g = ("jump table", "8 mod 16" if ip % 16 == 8 else "0 mod 16")
            else:
                g = ("native", "")
        cls[g] += p; lines[g][ip >> 6] += p
    print(f"== {d}: {c['steps']} ticks; L1i misses {tot / steps / 1e3:.1f} k a tick; icache_data.stalls {st / steps / 1e6:.2f} M "
          f"cycles a tick; iTLB walks {wk / steps / 1e3:.1f} k a tick; cycles {cy / steps / 1e6:.2f} M a tick")
    for g, v in cls.most_common():
        print(f"   {g[0]:16s} {g[1]:9s} {v / steps / 1e3:8.1f} k a tick  {v / tot * 100:5.1f}%   distinct lines {len(lines[g]):6d}")
    jt = sum(v for g, v in cls.items() if g[0] == "jump table")
    en = sum(v for g, v in cls.items() if g[1] == "entry")
    print(f"   jump-table slots {jt / tot * 100:.1f}% of L1i misses; function entry lines {en / tot * 100:.1f}%")
