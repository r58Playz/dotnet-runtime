#!/usr/bin/env python3
"""fe/callforms.py <rundir> ... -- the bench thread's retired calls by x86 form, from a `j2d/run --events CM` (or C) capture:
PEBS br_inst_retired.near_call lands on the call instruction itself (R432), so each sample is decoded from the jitdump's
code bytes at its IP:
  call rel32 -> jump-table slot   a module-local wasm `call <funcidx>` (V8 points every RelocInfo::WASM_CALL at the
                                  callee's jump-table slot, v8 src/wasm/wasm-code-manager.cc). Slots are 8 bytes, so a
                                  target 8 mod 16 is surely one; 0 mod 16 may also be a far-jump slot (a builtin). The two
                                  are not separable here: a few hot callees skew the 0 / 8 split (2026-12-13: 70/72 k in
                                  one run, 86/61 k in another). An LBR capture put builtins near 9% of these (findings
                                  note "a cheaper cross-module call").
  call [mem] / call reg           call_indirect, imports, call_ref (V8's code pointer table)
  other                           non-wasm callers (JS, builtins, native)
Calls a tick, from samples x period / ticks. Read two runs of one build with and without --no-wasm-inlining to see how
many calls V8's inliner removes."""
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
    pd = os.path.join(d, "perf.data")
    at = perfread.attrs(pd)
    calls = {i: x["period"] for i, x in enumerate(at) if "near_call" in x["name"]}
    cyc = {i: x["period"] for i, x in enumerate(at) if re.search(r"/cycles(,|/|$)", x["name"])}
    if not calls: sys.exit(f"{d}: no br_inst_retired.near_call event (take it with --events CM or C)")
    code = {}
    def decode(j, r, ip):
        k = (id(j), r)
        b = code.get(k)
        if b is None: b = code[k] = j.code(r)
        o = ip - j.start[r]; s = b[o:o + 7]
        if len(s) >= 5 and s[0] == 0xE8:
            return "rel32", ip + 5 + int.from_bytes(s[1:5], "little", signed=True)
        q = 0
        if s[:1] == b"\x3e": q = 1
        if q < len(s) and 0x40 <= s[q] <= 0x4F: q += 1
        if q + 1 < len(s) and s[q] == 0xFF and (s[q + 1] >> 3) & 7 == 2:
            return ("reg" if s[q + 1] >> 6 == 3 else "mem"), None
        return "?", None
    form = collections.Counter(); tot = 0; cy = 0
    for smp in perfread.samples(pd, t0=t0, t1=t1, want_chain=False, want_lbr=False):
        ai, ip, t, stid = smp[:4]
        if stid != tid: continue
        if ai in cyc: cy += cyc[ai]; continue
        if ai not in calls: continue
        p = calls[ai]; tot += p
        g = "other caller"
        for j in idx:
            r = j.at(ip, int(t))
            if r < 0: continue
            if not WASM.search(j.name(r)): break
            f, tgt = decode(j, r, ip)
            if f == "rel32":
                hit = any(jj.at(tgt, int(t)) >= 0 for jj in idx)
                g = "rel32 -> a record" if hit else ("rel32 -> slot 8 mod 16" if tgt % 16 == 8 else "rel32 -> slot 0 mod 16")
            elif f in ("mem", "reg"):
                g = f"call [{f}] (code pointer table)" if f == "mem" else "call reg"
            else:
                g = "undecoded"
            break
        form[g] += p
    jt8 = form["rel32 -> slot 8 mod 16"]; jt0 = form["rel32 -> slot 0 mod 16"]
    print(f"== {d}: {steps} ticks, {cy / steps / 1e6:.2f} M cycles a tick, {tot / steps / 1e3:.1f} k calls a tick")
    for g, v in form.most_common():
        print(f"   {g:34s} {v / steps / 1e3:8.1f} k a tick  {v / tot * 100:5.1f}%")
    print(f"   => call rel32 to a slot (module-local direct calls, a few builtins) {(jt8 + jt0) / steps / 1e3:.1f} k a tick "
          f"({(jt8 + jt0) / tot * 100:.1f}%); through the code pointer table {form['call [mem] (code pointer table)'] / steps / 1e3:.1f} k")
