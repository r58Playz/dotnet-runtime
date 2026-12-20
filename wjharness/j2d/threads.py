#!/usr/bin/env python3
"""j2d/threads.py -- who else runs during a j2d/run window: every thread's share of each event, by name and mapping.

  threads.py <rundir> [<rundir> ...] [--top N] [--jit]

counts.py reads the BENCH thread only, and its `thr` column is that thread's share of all cycles samples in the window.
This prints the rest: for each thread with samples inside window.json's window, its name (the last COMM record perf
saw for it), its events per step (samples x period / steps), and the mappings its cycles samples fall in (the
browser binary, a shared library, anonymous memory -- V8's JIT code and the wasm tiers -- or the kernel). The bench
is the busiest thread by cycles, as in counts.py. On a CPU whose cores share a cache (the E-core proxy's four cores
share one L2), another thread's traffic is the bench's misses; this is the instrument for that question."""
import collections, json, os, struct, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "lib")); import paths  # noqa: E402,F401 -- every harness code dir on sys.path
import glob, re
import perfread
from counts import key_of

KERNEL_IP = 0xffff800000000000


def comms(path):
    """tid -> the last COMM name perf recorded for it (a thread renames itself after it starts)."""
    mm = perfread._open(path)
    data_off, data_size = struct.unpack_from('<QQ', mm, 40)
    out = {}
    o, end = data_off, data_off + data_size
    while o < end:
        typ, _misc, sz = struct.unpack_from('<IHH', mm, o)
        if sz == 0:
            break
        if typ == perfread.PERF_RECORD_COMM:
            _pid, tid = struct.unpack_from('<II', mm, o + 8)
            nul = mm.find(b'\0', o + 16, o + sz)
            out[tid] = mm[o + 16:nul].decode('utf8', 'replace')
        o += sz
    return out


def region_of(ip, maps):
    if ip >= KERNEL_IP:
        return '[kernel]'
    for lo, hi, name in maps:
        if lo <= ip < hi:
            base = os.path.basename(name) if name else ''
            return base or '[anon]'
    return '[unmapped]'


def run_threads(rundir, top, jit=False):
    w = json.load(open(os.path.join(rundir, 'window.json')))
    if not w.get('ok') or not w.get('window'):
        return None
    t0, t1 = w['window']
    data = os.path.join(rundir, 'perf.data')
    at = perfread.attrs(data)
    keys = [key_of(x['name']) for x in at]
    cyc_ai = keys.index('cycles')
    names = comms(data)
    maps = sorted((lo, hi, nm) for _pid, lo, hi, _pg, nm in perfread.mmaps(data))
    per = collections.defaultdict(collections.Counter)      # tid -> attr -> samples
    where = collections.defaultdict(collections.Counter)    # tid -> region -> cycles samples
    fns = collections.defaultdict(collections.Counter)      # tid -> jitdump function -> cycles samples (--jit)
    dumps = []
    if jit:
        from jitindex import JitIndex
        dumps = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rundir, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    for ai, ip, t, tid, _ch, _lbr in perfread.samples(data, t0=t0, t1=t1, want_chain=False, want_lbr=False):
        per[tid][ai] += 1
        if ai == cyc_ai:
            where[tid][region_of(ip, maps)] += 1
            if dumps:
                for j in dumps:
                    r = j.at(ip, int(t))
                    if r >= 0:
                        fns[tid][re.sub(r'-\d+-(turbofan|liftoff)$', '', j.name(r))[:70]] += 1
                        break
                else:
                    fns[tid]['(no record: chromium / V8 / native)'] += 1
    steps = w['steps']
    tot = sum(per[t][cyc_ai] for t in per)
    bench = max(per, key=lambda t: per[t][cyc_ai])
    print(f"== {rundir} ({w['arm']}, {steps} steps, {t1 - t0:.1f} s): {len(per)} threads with samples; bench tid {bench}")
    shown = [k for k in ('cycles', 'instructions', 'l1_miss', 'l2_miss', 'l3_miss', 'local_dram', 'loads', 'load_stall_cycles', 'l2_lines_in', 'rfo_l2_miss') if k in keys]
    print(f"  {'tid':>8} {'name':<16} {'cyc%':>5}  " + '  '.join(f"{k:>12}" for k in shown) + "  where (cycles samples)")
    order = sorted(per, key=lambda t: -per[t][cyc_ai])
    rest = collections.Counter()
    for i, tid in enumerate(order):
        c = per[tid]
        vals = {k: c[keys.index(k)] * at[keys.index(k)]['period'] / steps for k in shown}
        if i >= top:
            for k in shown:
                rest[k] += vals[k]
            rest['_cyc'] += c[cyc_ai]
            continue
        wh = ', '.join(f"{r} {n / max(1, c[cyc_ai]):.0%}" for r, n in where[tid].most_common(3))
        tag = '*' if tid == bench else ' '
        print(f" {tag}{tid:>8} {names.get(tid, '?')[:16]:<16} {c[cyc_ai] / tot:5.1%}  " +
              '  '.join(f"{vals[k] / 1e3:10.1f} k" for k in shown) + f"  {wh}")
        if fns.get(tid):
            n = sum(fns[tid].values())
            print("             " + '; '.join(f"{v / n:.0%} {k}" for k, v in fns[tid].most_common(4)))
    if rest:
        print(f"  {'':>8} {'(the rest)':<16} {rest['_cyc'] / tot:5.1%}  " + '  '.join(f"{rest[k] / 1e3:10.1f} k" for k in shown))
    others = [t for t in per if t != bench]
    print("  all but the bench, per step: " + ', '.join(
        f"{k} {sum(per[t][keys.index(k)] for t in others) * at[keys.index(k)]['period'] / steps / 1e3:.1f} k" for k in shown))


def main():
    args = sys.argv[1:]
    top = 12
    jit = '--jit' in args
    args = [x for x in args if x != '--jit']
    if '--top' in args:
        i = args.index('--top'); top = int(args[i + 1]); del args[i:i + 2]
    if not args:
        print(__doc__); sys.exit(2)
    for d in args:
        run_threads(d, top, jit)


if __name__ == '__main__':
    main()
