#!/usr/bin/env python3
"""fe/dupload.py <rundir> [--event loads] [--top N] -- x64 V8's doubled compare loads, by function, from a capture with a jitdump.

V8 folds a single-use wasm load into `cmp [mem], x` without removing the load itself when the load can trap (every load not at a
constant address below the module's declared memory minimum: findings 2026-12-05, MONO_WASM_JIT_MEM_MIN), so the code reads
`mov r, [m]; cmp [m], x` with the register value dead. This finds those pairs (a load into a register, then within two
instructions a cmp / test reading the same memory operand) in every JIT record holding in-window samples of the bench thread,
and sums the event's samples on both members. With a PEBS load event (`loads` under EI / EM / ES) each retired load lands on its
own instruction, so half the pairs' sum is the duplicate loads a step (a tick for mctick). Kinds: `const` (`[rdi+K]`, the memory
base plus a constant: what MEM_MIN removes) and `field` (a register-based address). Needs capstone (the harness venv)."""
import collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
sys.path.insert(0, os.path.join(HERE, "..", "j2d"))
import perfread  # noqa: E402
from jitindex import JitIndex  # noqa: E402
from counts import run_counts, key_of  # noqa: E402
try:
    import capstone
except ImportError:
    sys.exit('fe/dupload.py needs capstone (use the harness venv\'s python3)')

LOADS = ('mov', 'movzx', 'movsx', 'movsxd')
MEM = re.compile(r'(?:byte|word|dword|qword) ptr (\[[^\]]+\])')
CONST = re.compile(r'^\[r\w+ \+ 0x[0-9a-f]+\]$')


def pairs(code):
    """[(load offset, compare offset, kind)] in one record's x86."""
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    ins = [(i.address, i.mnemonic, i.op_str) for i in md.disasm(code, 0)]
    out = []
    for k, (a, mn, ops) in enumerate(ins):
        if mn not in LOADS or 'ptr' in ops.split(',')[0]:
            continue
        m = MEM.search(ops)
        if not m:
            continue
        mem = m.group(1)
        for j in (k + 1, k + 2):
            if j < len(ins) and ins[j][1] in ('cmp', 'test') and mem in ins[j][2]:
                out.append((a, ins[j][0], 'const' if CONST.match(mem) else 'field'))
                break
    return out


def main():
    a = sys.argv[1:]
    if not a or a[0] in ('-h', '--help'):
        sys.exit(__doc__)
    rd = a[0]
    ev = a[a.index('--event') + 1] if '--event' in a else 'loads'
    top = int(a[a.index('--top') + 1]) if '--top' in a else 15
    c = run_counts(rd)
    t0, t1 = json.load(open(os.path.join(rd, 'window.json')))['window']
    pd = os.path.join(rd, 'perf.data')
    want = {i: x['period'] for i, x in enumerate(perfread.attrs(pd)) if key_of(x['name']) == ev}
    if not want:
        sys.exit(f'{rd}: no {ev} event in perf.data')
    idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rd, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    if not idx:
        sys.exit(f'{rd}: no jitdump')
    per = collections.defaultdict(collections.Counter)   # (dump, record) -> offset -> events a step
    tot = 0.0
    recs = {}
    for s in perfread.samples(pd, t0=t0, t1=t1, want_chain=False, want_lbr=False, want_addr=False):
        ai, ip, t, stid = s[0], s[1], s[2], s[3]
        if stid != c['tid'] or ai not in want:
            continue
        v = want[ai] / c['steps']
        tot += v
        for di, j in enumerate(idx):
            r = j.at(ip, int(t))
            if r >= 0:
                K = (di, j.start[r], r)
                recs[K] = (j, r)
                per[K][ip - j.start[r]] += v
                break
    kinds = collections.Counter(); sites = collections.Counter(); byfn = collections.Counter(); jit = 0.0
    for K, cnt in per.items():
        j, r = recs[K]
        jit += sum(cnt.values())
        for la, ca, kind in pairs(j.code(r)):
            v = cnt.get(la, 0) + cnt.get(ca, 0)
            kinds[kind] += v / 2; sites[kind] += 1; byfn[j.name(r)[:110]] += v / 2
    d = sum(kinds.values())
    print(f"## {rd}: {ev} {tot / 1e3:.1f}k a step, {jit / 1e3:.1f}k in JIT records; doubled compare loads {d / 1e3:.1f}k a step "
          f"({d / max(tot, 1) * 100:.1f}% of all {ev})")
    for k in ('const', 'field'):
        print(f"   {k:5s} {kinds[k] / 1e3:8.1f}k a step at {sites[k]} sites in sampled records")
    for n, v in byfn.most_common(top):
        print(f"   {v / 1e3:8.1f}k  {n}")


if __name__ == '__main__':
    main()
