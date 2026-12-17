#!/usr/bin/env python3
"""hsmech.py <ours fn.tsv (xclass --tsv)> <K purpose.txt (hspurpose)> [<C2 purpose.txt>] -- one table, the same rows on each side.
ours: xclass.py's classes over JIT'd Java functions (names not starting JS:). HotSpot: hspurpose.py's classes over nmethods."""
import collections, re, sys
def ours(p):
    I = collections.Counter(); C = collections.Counter()
    for l in open(p):
        f = l.rstrip('\n').split('\t')
        if f[0].startswith('JS:'): continue
        I[f[1]] += float(f[2]) / 1e6; C[f[1]] += float(f[3]) / 1e6
    G = [('Java data loads', ('heap: load', 'heap elem@0: load', 'heap ref@0: load', 'heap: cmp/use', 'heap elem@0: cmp/use')),
         ('object header word (vtable / klass)', ('heap hdr: load', 'heap hdr: cmp/use')),
         ('class metadata (behind the header; at calls and type checks)', ('meta (via hdr): load', 'meta (via hdr): cmp/use')),
         ('words at constant addresses (guards, statics, poll flag)', ('const addr: load', 'const addr: cmp/use', 'poll/flag @0: load', 'poll/flag @0: cmp 0')),
         ('VM plumbing (V8 instance, tables, limits | HotSpot thread)', ('runtime: instance/tables/CPT', 'runtime: instance', 'runtime: rip-relative', 'runtime: tagged (cage)', 'v8: isolate/roots', 'v8: interrupt check', 'v8: stack check')),
         ('frame in linear memory (pins, EH record, zeroing)', ('frame: store reg', 'frame: store 0', 'frame: store const', 'frame: load', 'frame: cmp/rmw')),
         ('Java data stores', ('heap: store', 'heap hdr: store', 'heap elem@0: store', 'meta (via hdr): store', 'const addr: store')),
         ('register compares and conditional jumps', ('cmp/test reg', 'branch jcc')),
         ('unconditional jumps', ('jmp',)), ('spills and reloads', ('spill: reload/use', 'spill: store')), ('register moves, constants', ('reg move/extend', 'const materialise')),
         ('integer arithmetic, lea', ('alu', 'lea')), ('float', ('simd/float',)), ('native frame push / pop / ret', ('v8: frame push/pop/ret',)),
         ('call instructions', ('call: indirect', 'call: direct (rel32)')), ('atomics, nops', ())]
    return [(n, sum(I[x] for x in g), sum(C[x] for x in g)) for n, g in G], sum(I.values()), sum(C.values())
def hs(p):
    sec = None; X = {}; L = {}
    for l in open(p):
        if l.startswith('x86 class'): sec = X; continue
        if l.startswith('heap loads'): sec = L; continue
        if not l.startswith(' '): sec = None; continue
        m = re.match(r'\s+([\d.]+) \(\s*([\d.]+)\)\s+[\d.]+%\s+(.*)$', l)
        if m and sec is not None: sec[m.group(3).strip()] = (float(m.group(1)), float(m.group(2)))
    def x(*ks): return tuple(sum(X.get(k, (0, 0))[i] for k in ks) for i in (0, 1))
    def lp(pred): return tuple(sum(v[i] for k, v in L.items() if pred(k)) for i in (0, 1))
    kl = lp(lambda k: k.startswith('klass word')); meta = lp(lambda k: k.startswith(('at a call', 'at a type check')))
    allmem = x('heap load', 'alu mem', 'cmp/test mem')
    rows = [tuple(allmem[i] - kl[i] - meta[i] for i in (0, 1)), kl, meta, (0, 0), x('thread load/store', 'cmp/test thread (poll, stack)'), (0, 0), x('heap store'),
            x('cmp/test reg', 'jcc', 'cmp/test spill'), x('jmp'), x('spill reload', 'spill store', 'alu spill'), x('reg move', 'const'), x('alu', 'lea'), x('float'),
            x('frame push/pop/ret'), x('call'), x('atomic', 'nop')]
    return rows, sum(v[0] for v in X.values()), sum(v[1] for v in X.values())
o, oi, oc = ours(sys.argv[1]); cols = [hs(p) for p in sys.argv[2:]]
print(f"{'M instructions (M cycles) a step':62s} {'ours':>16s}" + "".join(f"{n:>18s}" for n in ('K', 'C2')[:len(cols)]) + "   ours - K")
for i, (n, a, b) in enumerate(o):
    k = cols[0][0][i]
    print(f"{n:62s} {a:7.2f} ({b:6.2f})" + "".join(f"  {c[0][i][0]:7.2f} ({c[0][i][1]:6.2f})" for c in cols) + f"   {a - k[0]:+7.2f} ({b - k[1]:+6.2f})")
print(f"{'total':62s} {oi:7.2f} ({oc:6.2f})" + "".join(f"  {c[1]:7.2f} ({c[2]:6.2f})" for c in cols) + f"   {oi - cols[0][1]:+7.2f} ({oc - cols[0][2]:+6.2f})")
