#!/usr/bin/env python3
"""fe/annot.py <rundir> <name substring> [--events k1,k2,...] [--min N] [--rec N] -- one function's x86 from the run's jitdump,
each instruction annotated with the bench thread's in-window samples, scaled to events a step (a tick for mctick).

The record shown is the one holding the most in-window samples of the first event among the records whose name holds the
substring (`--rec N` shows the N-th instead; the others are listed at the end). Events are keys as j2d/counts.py names them
(`cycles`, `instructions`, `loads`, `stores`, `near_call` from --events EI; `l1_miss` ... from EM); default: every event the
capture holds that has a key, `cycles` first. A line is starred when any of its values reaches --min thousand a step (1.0).

PEBS events (loads, stores under EI / EM) land on the instruction itself; the others skid to a later one, so read their
columns by neighbourhood. Needs a capture taken with a jitdump (EI / EM / EL), and capstone (the harness venv has it).
Promoted from g42's /tmp/annotm.py (2026-12-05)."""
import collections, glob, json, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
sys.path.insert(0, os.path.join(HERE, "..", "j2d"))
import perfread  # noqa: E402
from jitindex import JitIndex  # noqa: E402
from counts import run_counts, key_of  # noqa: E402
try:
    import capstone
except ImportError:
    sys.exit('fe/annot.py needs capstone (use the harness venv\'s python3)')


def main():
    a = sys.argv[1:]
    if len(a) < 2 or a[0] in ('-h', '--help'):
        sys.exit(__doc__)
    rd, sub = a[0], a[1]
    mn = float(a[a.index('--min') + 1]) if '--min' in a else 1.0
    rec = int(a[a.index('--rec') + 1]) if '--rec' in a else 0
    want = a[a.index('--events') + 1].split(',') if '--events' in a else None
    c = run_counts(rd)
    w = json.load(open(os.path.join(rd, 'window.json')))
    t0, t1 = w['window']
    pd = os.path.join(rd, 'perf.data')
    at = perfread.attrs(pd)
    evk = {}
    for i, x in enumerate(at):
        k = key_of(x['name'])
        if k and (want is None or k in want):
            evk[i] = (k, x['period'])
    keys = sorted({k for k, _ in evk.values()}, key=lambda k: (want.index(k) if want else (k != 'cycles', k)))
    if not keys:
        sys.exit(f'{rd}: none of {want} in perf.data')
    idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rd, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    if not idx:
        sys.exit(f'{rd}: no jitdump')
    cnt = collections.defaultdict(collections.Counter)
    recs = {}
    for s in perfread.samples(pd, t0=t0, t1=t1, want_chain=False, want_lbr=False, want_addr=False):
        ai, ip, t, stid = s[0], s[1], s[2], s[3]
        if stid != c['tid'] or ai not in evk:
            continue
        for j in idx:
            r = j.at(ip, int(t))
            if r >= 0:
                break
        else:
            continue
        if sub not in j.name(r):
            continue
        K = (j.name(r), j.start[r])
        recs.setdefault(K, (j, r))
        ev, per = evk[ai]
        cnt[K][(ip - j.start[r], ev)] += per / c['steps']
    if not cnt:
        sys.exit(f'{rd}: no in-window samples in a record named like {sub!r}')
    best = sorted(cnt, key=lambda k: -sum(v for (o, e), v in cnt[k].items() if e == keys[0]))
    key = best[min(rec, len(best) - 1)]
    j, r = recs[key]
    cc = cnt[key]
    code = j.code(r)
    tot = collections.Counter()
    for (o, e), v in cc.items():
        tot[e] += v
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    print(f"## {rd} {j.name(r)[:160]} ({len(code)} B x86): " + "  ".join(f"{e} {tot[e] / 1e3:.1f}k" for e in keys))
    print("         " + "  ".join(f"{e[:6]:>6}" for e in keys))
    for ins in md.disasm(code, 0):
        vals = [cc.get((ins.address, e), 0) for e in keys]
        mark = "  ".join(f"{v / 1e3:6.1f}" if v else "      " for v in vals)
        hot = any(v / 1e3 >= mn for v in vals)
        print(f"{'*' if hot else ' '} {ins.address:6x}  {mark}  {ins.mnemonic} {ins.op_str}")
    if len(best) > 1:
        print("other records:", [(i, recs[k][0].name(recs[k][1])[:70], round(sum(v for (o, e), v in cnt[k].items() if e == keys[0]) / 1e3, 1))
                                 for i, k in enumerate(best) if k != key][:6])


if __name__ == '__main__':
    main()
