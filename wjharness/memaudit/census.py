#!/usr/bin/env python3
"""memaudit/census.py <rundir> [--top N] [--no-samples] -- the major heap and LOS by CLASS from j2d/run --heapmap's slot
census (memaudit/heapmap.js; needs MONO_WASM_JIT_ADDRMAP=1's `WJ_AM vt` lines in game.log to name vtables), and, with a
PEBS data-address capture (--events W / EW / EM), which classes the bench thread's STLB-miss and L1D-miss loads land on.

Prints: the check (the share of non-zero slot words that are known vtables: a wrong MS_BLOCK_SKIP reads ~0); bytes by
owner group (game / JDK / IKVM+CLR runtime / mod loader+tooling) and the top classes by bytes; per size class, the top
classes; then the classes by STLB-miss and L1D-miss loads a tick, with each class's bytes. The census is taken at the
window's first batch: an object allocated later reads as its slot's old word (usually free)."""
import base64, bisect, collections, gzip, json, os, re, struct, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); sys.path.insert(0, os.path.join(HERE, "..", "j2d")); sys.path.insert(0, os.path.join(HERE, "..", "fe"))
import paths  # noqa: E402,F401

args = sys.argv[1:]
D = [a for i, a in enumerate(args) if not a.startswith('--') and not (i and args[i - 1] == '--top')][0]
TOP = int(args[args.index('--top') + 1]) if '--top' in args else 25
J = json.load(open(os.path.join(D, 'heapmap.json')))
H, C = J['heapmap'], J.get('census')
if not C:
    sys.exit(f'{D}/heapmap.json has no census (an older heapmap.js)')
VT = {}
for line in open(os.path.join(D, 'game.log'), errors='replace'):
    m = re.search(r'WJ_AM vt (0x[0-9a-f]+) alloc \S+ data \S+ inst (-?\d+) (.+?)\s*$', line)
    if m:
        VT[int(m.group(1), 16)] = m.group(3)
if not VT:
    sys.exit('no WJ_AM vt lines in game.log: run with --knob MONO_WASM_JIT_ADDRMAP=1')
words = C['words']
raw = gzip.decompress(base64.b64decode(C['stream']))
S = struct.unpack(f'<{len(raw) // 4}I', raw)
bs, skip = H['blockSize'], C['skip']


def group(n):
    if re.match(r'(net\.minecraft|com\.mojang)\.', n): return 'game'
    if re.match(r'(it\.unimi|com\.google|org\.joml|io\.netty|org\.slf4j|org\.apache|com\.fasterxml)\.', n): return 'game libs'
    if re.match(r'(net\.fabricmc|org\.spongepowered|org\.objectweb|com\.llamalad7|wjbench)\.', n): return 'loader+tooling'
    if re.match(r'(java|javax|jdk|sun|com\.sun)\.', n): return 'JDK'
    if re.match(r'(IKVM|ikvm)\b', n): return 'IKVM'
    if re.match(r'(System|Mono|Microsoft|Internal)\b', n) or '<' in n: return 'CLR'
    return 'other'


# decode: slot -> word index per block, as a list of (base, size, [(idx, run)...]) in the arenas' order
blocks = []
p = 0
for base, nb, sizes in H['arenas']:
    for j in range(nb):
        n = S[p]; p += 1
        runs, got = [], 0
        while got < n:
            runs.append((S[p], S[p + 1])); got += S[p + 1]; p += 2
        blocks.append((base + j * bs, sizes[j], runs))
los = [(lp, sz, S[p + k]) for k, (lp, sz) in enumerate(H['los'])]
assert p + len(los) == len(S), (p, len(los), len(S))

cls_bytes = collections.Counter(); cls_n = collections.Counter(); by_sc = collections.defaultdict(collections.Counter)
known = unknown = free0 = 0
for b0, sz, runs in blocks:
    for wi, run in runs:
        w = words[wi]
        if w == 0:
            free0 += run; continue
        n = VT.get(w)
        if n is None:
            unknown += run; continue           # a free slot's free-list link (or an object of an unlogged vtable)
        known += run; cls_bytes[n] += run * sz; cls_n[n] += run; by_sc[sz][n] += run * sz
for lp, sz, wi in los:
    n = VT.get(words[wi])
    if n:
        cls_bytes[n] += sz; cls_n[n] += 1; by_sc['los'][n] += sz
print(f"{D}: {len(blocks)} blocks, {len(los)} LOS objects, {len(VT)} named vtables; slot words: known vtable {known}, "
      f"other non-zero {unknown}, zero {free0} -- check: {100 * known / max(1, known + unknown):.1f}% of non-zero words are vtables")
tot = sum(cls_bytes.values())
g = collections.Counter()
for n, b in cls_bytes.items():
    g[group(n)] += b
print(f"  live bytes by owner group (major + LOS, {tot / 2**20:.0f} MiB): " + ', '.join(f"{k} {v / 2**20:.1f} MiB ({100 * v / tot:.0f}%)" for k, v in g.most_common()))
print(f"  top {TOP} classes by bytes:")
for n, b in cls_bytes.most_common(TOP):
    print(f"    {b / 2**20:7.2f} MiB {cls_n[n]:9d} objs  [{group(n)}] {n}")
print("  per size class (MiB live): top classes")
sc_tot = {sc: sum(c.values()) for sc, c in by_sc.items()}
for sc in sorted(by_sc, key=lambda s: -sc_tot[s])[:14]:
    c = by_sc[sc]
    print(f"    {str(sc):>6} {sc_tot[sc] / 2**20:6.1f}: " + ', '.join(f"{n.split('.')[-1]} {b / 2**20:.1f}" for n, b in c.most_common(5)))

if '--no-samples' in args:
    sys.exit(0)
import perfread, addrregion  # noqa: E402
from counts import run_counts  # noqa: E402
cnt = run_counts(D); w = json.load(open(os.path.join(D, 'window.json'))); t0, t1 = w['window']
R = addrregion.Regions(D)
at = perfread.attrs(os.path.join(D, 'perf.data'))
ev = {i: ('stlb' if 'stlb_miss' in x['name'] else 'l1') for i, x in enumerate(at) if 'stlb_miss' in x['name'] or 'l1_miss' in x['name']}
per = {i: at[i]['period'] / cnt['steps'] for i in ev}
bstarts = sorted((b0, k) for k, (b0, _, _) in enumerate(blocks)); bkeys = [x[0] for x in bstarts]
lstarts = sorted((lp, k) for k, (lp, _, _) in enumerate(los)); lkeys = [x[0] for x in lstarts]
cum = []                                              # per block, cumulative run ends for slot -> run lookup
for b0, sz, runs in blocks:
    e, acc = [], 0
    for wi, run in runs:
        acc += run; e.append(acc)
    cum.append(e)


def cls_at(off):
    i = bisect.bisect_right(bkeys, off) - 1
    if i >= 0 and off < bkeys[i] + bs:
        k = bstarts[i][1]; b0, sz, runs = blocks[k]
        if off < b0 + skip or sz < 8:
            return 'block header', sz
        slot = (off - b0 - skip) // sz
        r = bisect.bisect_right(cum[k], slot)
        if r >= len(runs):
            return 'block tail', sz
        return VT.get(words[runs[r][0]], '(free at census)'), sz
    i = bisect.bisect_right(lkeys, off) - 1
    if i >= 0 and off < lkeys[i] + los[lstarts[i][1]][1] + 16:
        return VT.get(words[los[lstarts[i][1]][2]], '(LOS ?)'), 'los'
    nl, nh = H['nursery']
    return ('nursery', 'nursery') if nl <= off < nh else ('malloc', 'malloc')


hits = collections.defaultdict(collections.Counter)
for ai, ip, t, tid, _c, _l, (ad, _ds) in perfread.samples(os.path.join(D, 'perf.data'), t0=t0, t1=t1, want_chain=False, want_lbr=False, want_addr=True):
    if tid != cnt['tid'] or ai not in ev or not ad or not R.name(ad).startswith('wasm:'):
        continue
    n, sz = cls_at(ad - R.base)
    hits[ev[ai]][n] += per[ai]
for e, label in (('stlb', 'STLB-miss'), ('l1', 'L1D-miss')):
    h = hits[e]; T = sum(h.values())
    gg = collections.Counter()
    for n, v in h.items():
        gg[group(n) if n in cls_bytes else n] += v
    print(f"  {label} loads in linear memory {T / 1e3:.1f} k a tick, by group: " + ', '.join(f"{k} {v / 1e3:.1f}" for k, v in gg.most_common(9)))
    for n, v in h.most_common(TOP):
        print(f"    {v / 1e3:6.2f} k {100 * v / T:5.1f}%  {cls_bytes.get(n, 0) / 2**20:7.2f} MiB {cls_n.get(n, 0):8d} objs  {n}")
