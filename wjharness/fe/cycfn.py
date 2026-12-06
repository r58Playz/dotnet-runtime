#!/usr/bin/env python3
"""fe/cycfn.py <rundir> [<rundir> ...] [--vs <rundir>[,<rundir> ...]] [--top N] [--full | --tier] [--event KEY] -- cycles a step by FUNCTION on the
bench thread inside window.json's window, from a `j2d/run --events EM` capture that kept its jitdump (the EM set samples
`cycles`, period 8000009, not PEBS: a sample may skid to a later instruction, so read functions, not instructions).

The rundirs before --vs are averaged as one arm. With --vs, the runs after it are a second arm and every function is ranked
by the difference, first arm minus second: lever E1 ranks lazy linking's residue per method this way (findings M95, plan
Phase 2), `<default runs> --vs <IKVM_LAZY_CLASS_LOADING=0 runs>`.

Names are the jitdump records' with V8's `-<n>-turbofan` / `-liftoff` suffix stripped, so one method's recompiles and
tiers merge, and then cut to `Class:method` (the return type and the parameter list dropped): under lazy linking a
signature carries erased types (`object modopt(__<Unloadable>...)`) where eager linking has the real ones, so the full
names of one method differ between the two arms. Overloads merge; `--full` keeps whole names. A sample outside every
record is `native` (V8 builtins, chromium, mono's C: unsymbolised here). A method present in one arm only is real
information (generation-1 dispatch stubs exist only under lazy linking), not a mismatch.

--tier keys every sample by the code's tier instead: `liftoff` / `turbofan` (a jitdump record with V8's suffix), `other jit`
(a record without one: JS, V8's own stubs) or `native`. Liftoff code in the window is wasm a worker has not tiered up yet,
or a module instantiated late (a re-frame, a late tier-2 publication).

--event KEY ranks another sampled event the same way, KEY as j2d/counts.py names it (`misp_cond`, `misp_indirect`,
`badspec_misp_slots` from --events EB; `icache_misses` from ET; `instructions`, `loads`, `stores`, `near_call` from EI, which
samples each every ~2 M so a difference of ~1 M a step between two arms of ours places): events a step by function. ET / EB
are not PEBS, and a mispredict's sample lands after the branch, so again functions, not instructions."""
import collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
import perfread  # noqa: E402
from jitindex import JitIndex  # noqa: E402
from counts import run_counts, key_of  # noqa: E402

SUFFIX = re.compile(r'-\d+-(turbofan|liftoff)$')
FULL = False
TIER = False
EVENT = None
TIERED = re.compile(r'-\d+-(turbofan|liftoff)$')


def method_key(name):
    """`JS:<return type> <Class>:<method> (<params>)` -> `<Class>:<method>`; anything without that shape unchanged."""
    if FULL:
        return name
    n = name[3:] if name.startswith('JS:') else name
    cut = n.find(' (')
    if cut < 0 or ':' not in n[:cut]:
        return name
    return n[:cut].rsplit(' ', 1)[-1]


def per_run(d):
    """{function: cycles a step} for one run, or None when the run is not ok."""
    c = run_counts(d)
    if not c['ok']:
        return None
    w = json.load(open(os.path.join(d, 'window.json')))
    t0, t1 = w['window']
    tid, steps = c['tid'], c['steps']
    idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(d, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    if not idx:
        sys.exit(f'{d}: no jitdump (a run taken with --no-jitdump cannot be read by function)')
    pd = os.path.join(d, 'perf.data')
    if EVENT:
        cyc = {i: x['period'] for i, x in enumerate(perfread.attrs(pd)) if key_of(x['name']) == EVENT}
        if not cyc:
            sys.exit(f'{d}: no {EVENT} event in perf.data')
    else:
        cyc = {i: x['period'] for i, x in enumerate(perfread.attrs(pd)) if x['name'].endswith('/cycles') or
               re.search(r'/cycles(,|/)', x['name'])}
    if not cyc:
        sys.exit(f'{d}: no cycles event in perf.data (take it with --events EM)')
    fn = collections.Counter()
    for s in perfread.samples(pd, t0=t0, t1=t1, want_chain=False, want_lbr=False):
        ai, ip, t, stid = s[:4]
        if stid != tid or ai not in cyc:
            continue
        name = 'native'
        for j in idx:
            r = j.at(ip, int(t))
            if r >= 0:
                if TIER:
                    m = TIERED.search(j.name(r))
                    name = m.group(1) if m else 'other jit'
                else:
                    name = method_key(SUFFIX.sub('', j.name(r)))
                break
        fn[name] += cyc[ai] / steps
    return fn


def arm(dirs):
    runs = []
    for d in dirs:
        f = per_run(d)
        if f is None:
            print(f'{d}: not ok, skipped')
            continue
        runs.append(f)
        print(f'{d}: {sum(f.values()) / 1e6:.2f} M {EVENT or "cycles"} a step')
    if not runs:
        sys.exit('no ok run in an arm')
    avg = collections.Counter()
    for f in runs:
        for k, v in f.items():
            avg[k] += v / len(runs)
    return avg


def main():
    global FULL, TIER, EVENT
    a = sys.argv[1:]
    EVENT = a[a.index('--event') + 1] if '--event' in a else None
    FULL = '--full' in a
    TIER = '--tier' in a
    top = int(a[a.index('--top') + 1]) if '--top' in a else 40
    vs = []
    if '--vs' in a:
        vs = [x for x in a[a.index('--vs') + 1].split(',') if x]
    skip = {'--top', '--vs', '--event'}
    dirs = [x for i, x in enumerate(a) if not x.startswith('--') and not (i and a[i - 1] in skip)]
    A = arm(dirs)
    ta = sum(A.values())
    if not vs:
        print(f'== {len(dirs)} run(s): {ta / 1e6:.2f} M {EVENT or "cycles"} a step')
        for k, v in A.most_common(top):
            print(f'  {v / 1e6:8.3f} M {v / ta:6.1%}  {k[:120]}')
        return
    B = arm(vs)
    tb = sum(B.values())
    print(f'== first arm {ta / 1e6:.2f} M, --vs arm {tb / 1e6:.2f} M {EVENT or "cycles"} a step: difference {(ta - tb) / 1e6:+.2f} M')
    keys = set(A) | set(B)
    diff = sorted(keys, key=lambda k: -(A[k] - B[k]))
    print(f'  largest excess in the first arm (M {EVENT or "cycles"} a step: first, --vs, difference, share of the total difference):')
    for k in diff[:top]:
        print(f'  {A[k] / 1e6:8.3f} {B[k] / 1e6:8.3f} {(A[k] - B[k]) / 1e6:+8.3f} {(A[k] - B[k]) / max(1, ta - tb):6.1%}  {k[:110]}')
    print('  largest excess in the --vs arm:')
    for k in diff[::-1][:min(top, 15)]:
        print(f'  {A[k] / 1e6:8.3f} {B[k] / 1e6:8.3f} {(A[k] - B[k]) / 1e6:+8.3f}  {k[:110]}')


if __name__ == '__main__':
    main()
