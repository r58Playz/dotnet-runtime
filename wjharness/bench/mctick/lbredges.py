#!/usr/bin/env python3
"""lbredges.py <rundir> -- the call-edge profile of a wasm arm from a j2d/run set-L run (cycles with the branch stack
filtered to user calls, -j any_call,u; V8 jitdump recorded): every LBR call record in the window, from-IP and to-IP mapped
to the functions holding them, counted per tick. Writes <rundir>/edges.tsv (caller, callee, calls a tick: an estimate,
LBR entries x the cycles period / ticks -- a weight for ranking, not an exact count) and <rundir>/hot.tsv (function,
M cycles a tick). Names are the wasm functions' name-section names (TeaVM's meth_...), V8's suffixes stripped.
For split-teavm.py --mode edges / classedges / hot: profile a layout in which every call is a real call (--mode
function), or V8's inlining hides the edges it inlined.
A module-local `call <funcidx>` targets the callee's jump-table slot, anonymous code V8 never logs (WasmCode::LogCode,
src/wasm/wasm-code-manager.cc), so its to-IP maps to nothing. Until 2026-12-15 those records were dropped: on co-located
mctick they were 62% of the bench thread's calls, and every edge weight was indirect calls only (findings, 2026-12-15
call-shape addendum). They are resolved by arithmetic: V8 puts function index i's slot at base + 8 * (i - imports) (x64
kJumpTableSlotSize, src/wasm/jump-table-assembler.h); a module's base is found where >= 20 distinct slots agree, each
slot's callee guessed from the function holding the next newer call record (or the sample IP); then every slot above a
base is named by the function `-<(T - base) / 8>-` whose code lies nearest above that base. The run prints how much of
the call weight it could not name."""
import collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'lib')); import paths  # noqa: E402,F401
import perfread  # noqa: E402
from jitindex import JitIndex  # noqa: E402

D = sys.argv[1]
w = json.load(open(os.path.join(D, 'window.json')))
t0, t1 = w['window']; ticks = w['steps']
idx = JitIndex(max(glob.glob(os.path.join(D, 'jit-*.dump')), key=os.path.getsize))
at = perfread.attrs(os.path.join(D, 'perf.data'))
cyc = {i: x['period'] for i, x in enumerate(at) if 'cycles' in x['name']}
SUF = re.compile(r'^JS:|-\d+-(turbofan|liftoff)$')
names = {}
def fn(ip, t):
    r = idx.at(ip, t)
    if r < 0:
        return None
    n = names.get(r)
    if n is None:
        n = names[r] = SUF.sub('', idx.name(r))
    return n
FIDX = re.compile(r'-(\d+)-(turbofan|liftoff)$')
edges = collections.Counter(); heat = collections.Counter(); tids = collections.Counter(); nlbr = 0
slots = collections.Counter()                     # (tid, caller, slot address) -> weight
basevote = collections.defaultdict(set)           # candidate base -> slots voting for it
for s in perfread.samples(os.path.join(D, 'perf.data'), t0=t0, t1=t1, want_chain=False, want_lbr=True):
    ai, ip, t, tid, _, lbr = s[:6]
    if ai not in cyc:
        continue
    tids[tid] += 1
    heat[(tid, fn(ip, t))] += cyc[ai]
    for k, e in enumerate(lbr or ()):
        a_, b_ = fn(e[0], t), fn(e[1], t)
        if a_ and b_:
            edges[(tid, a_, b_)] += cyc[ai]; nlbr += 1
        elif a_:
            T = e[1]; slots[(tid, a_, T)] += cyc[ai]
            rf = idx.at(ip if k == 0 else lbr[k - 1][0], t)
            if rf >= 0 and idx.start[rf] > T and fn(idx.start[rf], t) != a_:
                m = FIDX.search(idx.name(rf))
                if m:
                    basevote[T - 8 * int(m.group(1))].add(T)
tid = tids.most_common(1)[0][0]          # the bench thread: the busiest in the window
bases = sorted(b for b, ts in basevote.items() if len(ts) >= 20)
byf = collections.defaultdict(list)
for r in range(len(idx.start)):
    m = FIDX.search(idx.name(r))
    if m:
        byf[int(m.group(1))].append((idx.start[r], SUF.sub('', idx.name(r))))
callee = {}
def slot_callee(T):
    if T not in callee:
        callee[T] = None
        for B in bases:
            if T >= B and (T - B) % 8 == 0:
                c = sorted(x for x in byf.get((T - B) // 8, []) if B < x[0] < B + (1 << 30))
                if c:
                    callee[T] = c[0][1]; break
    return callee[T]
named = unnamed = 0.0
for (t_, a_, T), v in slots.items():
    b_ = slot_callee(T) if t_ == tid else None
    if b_:
        edges[(t_, a_, b_)] += v; named += v
    elif t_ == tid:
        unnamed += v
with open(os.path.join(D, 'edges.tsv'), 'w') as f:
    for (t_, a_, b_), v in sorted(edges.items(), key=lambda kv: -kv[1]):
        if t_ == tid:
            f.write(f'{a_}\t{b_}\t{v / ticks:.1f}\n')
with open(os.path.join(D, 'hot.tsv'), 'w') as f:
    for (t_, n), v in sorted(heat.items(), key=lambda kv: -kv[1]):
        if t_ == tid and n:
            f.write(f'{n}\t{v / ticks / 1e6:.4f}\n')
ne = sum(1 for k in edges if k[0] == tid)
tot = sum(v for (t_, _, _), v in edges.items() if t_ == tid) + unnamed
print(f'{D}: tid {tid}, {tids[tid]} cycles samples, {nlbr} call records mapped directly, {ne} distinct edges -> edges.tsv, hot.tsv')
print(f'  module-local calls (jump-table slots): {100 * (named + unnamed) / tot:.1f}% of the call weight; named through '
      f'{len(bases)} module base(s) {100 * named / tot:.1f}%, not named (left out of edges.tsv) {100 * unnamed / tot:.1f}%')
