#!/usr/bin/env python3
"""fe/stores.py <rundir> [<rundir> ...] [--top N] -- where the bench thread's stores go, and how many of its L1D load misses
fall on its stacks, in a j2d/run --events ES window (Gracemont: PEBS store and L1D-miss addresses, a jitdump).

Per run:
  stores    stores a step (all_stores samples x period), split by region (j2d/addrregion.py's names, with the linear-memory
            stack named first, see below), and the sampled distinct 64-byte lines and address span of each stack.
  l1 miss   the same split for mem_load_uops_retired.l1_miss.
  stalls    cycles a step the scheduler held uops on a full store buffer (mem_scheduler_block.st_buf) and for any reason.
  functions the functions (jitdump records, else `native`) that store most to the linear-memory stack.

The linear-memory stack is found from the samples, not from a map: the 64 KB bucket of linear memory holding the most of the
thread's stores, widened bucket by bucket while the next bucket holds at least 0.2% of them (a pthread stack is one malloc'd
block, its live part a few contiguous KB to a few hundred). On ours it holds the s.p frames (pin slots, the EH record, address
slots); on TeaVM its shadow stack. The native stack is the anonymous mapping (not V8's) holding the most stores outside linear
memory: V8's own frames and spills."""
import collections, glob, json, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
import perfread
from jitindex import JitIndex
from counts import run_counts, key_of
import addrregion

B = 1 << 16


def lm_stack(addrs, base, hi):
    """(lo, hi) of the linear-memory stack window, from store addresses (see the docstring)."""
    c = collections.Counter((a - base) // B for a in addrs if base <= a < hi)
    if not c:
        return None
    tot = sum(c.values())
    k0, _ = c.most_common(1)[0]
    lo = hi_ = k0
    while c.get(lo - 1, 0) >= 0.002 * tot:
        lo -= 1
    while c.get(hi_ + 1, 0) >= 0.002 * tot:
        hi_ += 1
    return base + lo * B, base + (hi_ + 1) * B


def analyse(rundir, top):
    c = run_counts(rundir)
    if not c['ok']:
        print(f"== {rundir}: not ok"); return
    w = json.load(open(os.path.join(rundir, 'window.json')))
    t0, t1 = w['window']; tid, steps = c['tid'], c['steps']
    at = perfread.attrs(os.path.join(rundir, 'perf.data'))
    keys = [key_of(x['name']) for x in at]
    if 'stores' not in keys:
        print(f"== {rundir}: no store samples (not an ES run)"); return
    period = {keys[i]: x['period'] for i, x in enumerate(at)}
    R = addrregion.Regions(rundir)
    dumps = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rundir, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    st, miss = [], []
    for ai, ip, t, stid, _ch, _lbr, (ad, _ds) in perfread.samples(os.path.join(rundir, 'perf.data'), t0=t0, t1=t1,
                                                                   want_chain=False, want_lbr=False, want_addr=True):
        if stid != tid or not ad:
            continue
        k = keys[ai]
        if k == 'stores':
            st.append((ip, int(t), ad))
        elif k == 'l1_miss':
            miss.append((ip, int(t), ad))
    win = lm_stack([a for _, _, a in st], R.base, R.lm_hi)
    nat = collections.Counter()
    for _, _, a in st:
        if not (R.base <= a < R.lm_hi):
            v = R.vma(a)
            if v and v[3] == '':
                nat[v] += 1
    nvma = nat.most_common(1)[0][0] if nat else None

    def region(a):
        if win and win[0] <= a < win[1]:
            return 'lm-stack'
        if nvma and nvma[0] <= a < nvma[1]:
            return 'native-stack'
        return R.name(a)
    ps = c['per_step']
    print(f"== {rundir} ({w.get('arm')}, {steps} steps): {ps.get('cycles', 0) / 1e6:.2f} M cycles, "
          f"{ps.get('instructions', 0) / 1e6:.2f} M instructions, {ps.get('stores', 0) / 1e6:.2f} M stores, "
          f"{ps.get('l1_miss', 0) / 1e3:.0f} k L1D misses a step")
    print(f"  stalls a step: store buffer full {ps.get('stbuf_block_cyc', 0) / 1e6:.2f} M cycles, scheduler blocked for any "
          f"reason {ps.get('sched_block_cyc', 0) / 1e6:.2f} M")
    for name, smp, ev in (('stores', st, 'stores'), ('l1 miss', miss, 'l1_miss')):
        n = len(smp)
        if not n:
            continue
        r = collections.Counter(region(a) for _, _, a in smp)
        scale = period[ev] / steps
        print(f"  {name}: {n} samples; by region (k a step, share): " + ', '.join(
            f"{k} {v * scale / 1e3:.0f} ({v / n:.0%})" for k, v in r.most_common(8)))
    for nm, rng in (('lm-stack', win), ('native-stack', nvma[:2] if nvma else None)):
        if not rng:
            continue
        a = [x for _, _, x in st if rng[0] <= x < rng[1]]
        if not a:
            continue
        lines = {x >> 6 for x in a}
        ml = [x for _, _, x in miss if rng[0] <= x < rng[1]]
        print(f"  {nm}: window {hex(rng[0])}-{hex(rng[1])}; stores sampled over {(max(a) - min(a)) / 1024:.0f} KB, "
              f"{len(lines)} distinct 64 B lines ({len(lines) * 64 / 1024:.0f} KB); its L1D-miss samples {len(ml)} over "
              f"{len({x >> 6 for x in ml})} lines")
        # how deep: the address span holding 50 / 90 / 99% of the stack's store samples, measured down from the top (stacks grow down)
        s = sorted(a, reverse=True); top_ = s[0]
        print("    store samples within " + ', '.join(
            f"{q:.0%} {(top_ - s[min(len(s) - 1, int(q * len(s)))]) / 1024:.1f} KB" for q in (0.5, 0.9, 0.99)) + " of the stack's top sample")
    if not win:
        return
    fn = collections.Counter(); fn_all = collections.Counter()
    for ip, t, a in st:
        name = 'native'
        for j in dumps:
            r = j.at(ip, t)
            if r >= 0:
                name = j.name(r); break
        fn_all[name] += 1
        if win[0] <= a < win[1]:
            fn[name] += 1
    tot = sum(fn.values())
    print(f"  functions storing to the lm-stack (share of its samples; that function's stores going there):")
    for name, v in fn.most_common(top):
        print(f"    {v / tot:6.1%}  {v / fn_all[name]:4.0%}  {name[:120]}")


def main():
    args = sys.argv[1:]
    top = 15
    if '--top' in args:
        i = args.index('--top'); top = int(args[i + 1]); del args[i:i + 2]
    if not args:
        print(__doc__); sys.exit(2)
    for d in args:
        analyse(d, top)


if __name__ == '__main__':
    main()
