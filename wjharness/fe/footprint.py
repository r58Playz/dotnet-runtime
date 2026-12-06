#!/usr/bin/env python3
"""fe/footprint.py <rundir> [<rundir> ...] [--vs <rundir>[,<rundir> ...]] -- the bench thread's code footprint and how its load misses spread over cache
sets, in a j2d/run --events EM window (Gracemont: PEBS data addresses + a jitdump).

Two questions for a CPU whose cores share a small L2 (the E-core proxy: 2 MB, 16-way, 2048 sets; L1D 32 KB, 8-way, 64 sets):

  code   how much x86 the window runs. Cycles samples of the bench thread are mapped to jitdump records (the function
         that ran); per arm: records with samples, their code bytes, and the bytes of the fewest records holding 50 / 90 /
         99% of the samples. Code competes with data for the unified L2, and its pages for the TLBs.
  sets   whether the misses concentrate on a few cache sets (conflict misses: many hot lines at one address modulo the
         set stride, as an allocator that aligns blocks and starts each block's objects at the same offset makes).
         For the L1D-miss and L2-miss events: the share of samples in the top 1 / 4 / 8 of the 64 L1D sets (address
         bits 6-11; uniform reads 1.6 / 6.3 / 12.5%) and the normalised entropy (1.0 = uniform); for addresses in linear
         memory, the same over the 1,024 lines of a 64 KB window (offset from linear memory's base modulo 65536: an
         SGen major block on wasm is 64 KB, findings 2026-12-05), whose top lines are printed with their offsets.
         L2 sets are physically indexed above bit 11, so only the L1D split is exact; the 64 KB split shows placement.

--vs (the code question only, no sets): the runs before it are one arm, the runs after it another (ours against TeaVM). Per
arm: distinct 64-byte code lines and 4 KB code pages holding a cycles sample (a lower bound on the hot lines, comparable
between arms with similar sample counts), then the methods ranked by the first arm's samples, each matched by
`Class_method` to the second arm's (ours `JS:<ret> <pkg>.<Class>:<method> (...)`, TeaVM `JS:meth_<pkg>_<Class>_<method>-<n>-
turbofan`; overloads and inner classes merge approximately): x86 bytes of the method's hottest record, its record count,
and its sampled lines, side by side.

The bench thread and window are j2d/counts.py's; linear memory is j2d/addrregion.py's."""
import collections, glob, json, math, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
import perfread
from jitindex import JitIndex
from counts import run_counts, key_of
import addrregion


def entropy(c, n):
    tot = sum(c.values())
    if not tot:
        return 0.0
    return -sum(v / tot * math.log(v / tot) for v in c.values() if v) / math.log(n)


def topshare(c, k):
    tot = sum(c.values())
    return sum(v for _, v in c.most_common(k)) / tot if tot else 0.0


def analyse(rundir):
    c = run_counts(rundir)
    if not c['ok']:
        print(f"== {rundir}: not ok"); return
    w = json.load(open(os.path.join(rundir, 'window.json')))
    t0, t1 = w['window']; tid, steps = c['tid'], c['steps']
    dumps = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rundir, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    R = addrregion.Regions(rundir)
    at = perfread.attrs(os.path.join(rundir, 'perf.data'))
    keys = [key_of(x['name']) for x in at]
    cyc = keys.index('cycles')
    miss = {i: k for i, k in enumerate(keys) if k in ('l1_miss', 'l2_miss')}
    rec = collections.Counter(); size = {}; native = 0; ncyc = 0
    sets = {k: collections.Counter() for k in miss.values()}
    sets_lm = {k: collections.Counter() for k in miss.values()}
    blk = {k: collections.Counter() for k in miss.values()}
    for ai, ip, t, stid, _ch, _lbr, (ad, _ds) in perfread.samples(os.path.join(rundir, 'perf.data'), t0=t0, t1=t1,
                                                                   want_chain=False, want_lbr=False, want_addr=True):
        if stid != tid:
            continue
        if ai == cyc:
            ncyc += 1
            for j in dumps:
                r = j.at(ip, int(t))
                if r >= 0:
                    k = (id(j), j.start[r], j.ts[r]); rec[k] += 1; size[k] = (j.size[r], j.name(r)); break
            else:
                native += 1
        elif ai in miss and ad:
            k = miss[ai]
            sets[k][(ad >> 6) & 63] += 1
            if R.base <= ad < R.lm_hi:
                sets_lm[k][(ad >> 6) & 63] += 1
                blk[k][((ad - R.base) & 0xffff) >> 6] += 1
    print(f"== {rundir} ({w.get('arm')}, {steps} steps)")
    tot = sum(rec.values())
    order = rec.most_common()
    print(f"  code: {ncyc} cycles samples, {native / max(1, ncyc):.1%} outside every jitdump record; {len(order)} records with "
          f"samples, {sum(size[k][0] for k, _ in order) / 1024:.0f} KB of x86")
    acc = 0; cut = iter((0.5, 0.9, 0.99)); want = next(cut); b = 0
    for i, (k, n) in enumerate(order):
        acc += n; b += size[k][0]
        while want is not None and acc >= want * tot:
            print(f"    {want:.0%} of the jitted samples: {i + 1} records, {b / 1024:.0f} KB")
            want = next(cut, None)
    print("    largest of the records holding 90%: " + ', '.join(
        f"{size[k][1][:48]} {size[k][0] / 1024:.0f} KB" for k, _ in sorted(order[:max(1, len(order) // 4)], key=lambda x: -size[x[0]][0])[:5]))
    for k in sets:
        s, sl, bl = sets[k], sets_lm[k], blk[k]
        n, nl = sum(s.values()), sum(sl.values())
        print(f"  {k}: {n} samples ({nl / max(1, n):.0%} in linear memory)")
        print(f"    L1D sets, all:            top1 {topshare(s, 1):.1%} top4 {topshare(s, 4):.1%} top8 {topshare(s, 8):.1%}  entropy {entropy(s, 64):.3f}")
        print(f"    L1D sets, linear memory:  top1 {topshare(sl, 1):.1%} top4 {topshare(sl, 4):.1%} top8 {topshare(sl, 8):.1%}  entropy {entropy(sl, 64):.3f}")
        print(f"    64 KB window lines (1,024): top8 {topshare(bl, 8):.1%} top32 {topshare(bl, 32):.1%} (uniform 0.8% / 3.1%)  entropy {entropy(bl, 1024):.3f}; "
              "top: " + ' '.join(f"{ln * 64:#06x} {v / max(1, nl):.1%}" for ln, v in bl.most_common(6)))


def mkey(name):
    """`Class_method` for ours' and TeaVM's jitdump names (see --vs)."""
    n = name[3:] if name.startswith('JS:') else name
    n = re.sub(r'-\d+-(turbofan|liftoff)$', '', n)
    if n.startswith('meth_'):                       # TeaVM: meth_<pkg abbrev>_<Class>[_<Inner>]_<method>
        parts = n.split('_')[2:]
        return '_'.join(parts) if parts else n
    cut = n.find(' (')
    if cut < 0 or ':' not in n[:cut]:
        return n
    cm = n[:cut].rsplit(' ', 1)[-1]                 # <pkg>.<Class>:<method>
    cls, _, meth = cm.partition(':')
    cls = cls.rsplit('.', 1)[-1].replace('/', '_').replace('$', '_')
    meth = meth.replace('<default>', '').replace('$', '_')   # IKVM's default-method helper; lambda$x$0 is TeaVM's lambda_x_0
    return f'{cls}_{meth}'


def code_arm(dirs):
    """Per arm: {method key: [samples, bytes of its hottest record, records, sampled lines]}, total lines, pages, samples."""
    meth = collections.defaultdict(lambda: [0, 0, 0, set()])
    lines, pages, tot = set(), set(), 0
    for d in dirs:
        c = run_counts(d)
        if not c['ok']:
            print(f"  {d}: not ok, skipped"); continue
        w = json.load(open(os.path.join(d, 'window.json')))
        t0, t1 = w['window']; tid = c['tid']
        dumps = [JitIndex(p) for p in sorted(glob.glob(os.path.join(d, 'jit*.dump')), key=os.path.getsize, reverse=True)]
        at = perfread.attrs(os.path.join(d, 'perf.data'))
        cyc = [key_of(x['name']) for x in at].index('cycles')
        rec = collections.Counter(); info = {}
        for ai, ip, t, stid, _ch, _lbr in perfread.samples(os.path.join(d, 'perf.data'), t0=t0, t1=t1,
                                                           want_chain=False, want_lbr=False):
            if stid != tid or ai != cyc:
                continue
            tot += 1
            for j in dumps:
                r = j.at(ip, int(t))
                if r >= 0:
                    k = (d, id(j), j.start[r], j.ts[r]); rec[k] += 1; info[k] = (j.size[r], mkey(j.name(r)))
                    lines.add((d, ip >> 6)); pages.add((d, ip >> 12))
                    meth[info[k][1]][3].add((d, ip >> 6))
                    break
        for k, n in rec.items():
            m = meth[info[k][1]]
            m[0] += n; m[2] += 1
            m[1] = max(m[1], info[k][0])
    n = max(1, len([d for d in dirs]))
    return meth, len(lines) / n, len(pages) / n, tot / n


def compare(a_dirs, b_dirs, top=40):
    A, la, pa, ta = code_arm(a_dirs)
    B, lb, pb, tb = code_arm(b_dirs)
    print(f"== code, {','.join(a_dirs)} against {','.join(b_dirs)} (per run)")
    print(f"  cycles samples {ta:.0f} vs {tb:.0f}; sampled 64 B code lines {la:.0f} vs {lb:.0f} ({la / max(1, lb):.2f}x); "
          f"sampled 4 KB code pages {pa:.0f} vs {pb:.0f} ({pa / max(1, pb):.2f}x)")
    sa, sb = sum(v[0] for v in A.values()), sum(v[0] for v in B.values())
    print(f"  {'method':<52} {'smp%':>5} {'smp%':>5}  {'KB':>6} {'KB':>6} {'x':>5}  {'recs':>4} {'recs':>4}  {'lines':>5} {'lines':>5}")
    for k, v in sorted(A.items(), key=lambda kv: -kv[1][0])[:top]:
        w = B.get(k)
        kb_b = w[1] / 1024 if w else 0
        print(f"  {k[:52]:<52} {v[0] / max(1, sa):5.1%} {(w[0] / max(1, sb) if w else 0):5.1%}  {v[1] / 1024:6.1f} {kb_b:6.1f} "
              f"{(v[1] / w[1] if w and w[1] else float('nan')):5.1f}  {v[2]:>4} {(w[2] if w else 0):>4}  "
              f"{len(v[3]) / len(a_dirs):5.0f} {(len(w[3]) / len(b_dirs) if w else 0):5.0f}")


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__); sys.exit(2)
    if '--vs' in args:
        i = args.index('--vs')
        compare(args[:i], [x for x in args[i + 1].split(',') if x])
        return
    for d in args:
        analyse(d)


if __name__ == '__main__':
    main()
