#!/usr/bin/env python3
"""tier/wcompose.py <capture dir> <teavm .wasm> [--keys K1,K2,...] [--top N] -- the static COMPOSITION of ours' functions
against TeaVM's, method by method, in wasm: body bytes, locals, and opcode counts by class.

Inputs: a ledger/capture.py output directory (capture.tsv + mods/, from a run with MONO_WASM_JIT_CAPTURE=1; take it with
--no-attr --knob MONO_WASM_JIT_CAPTURE=1, since --attr adds MONO_WASM_JIT_ORIGIN, whose section changes the modules, R460) and
TeaVM's module (its name section names every function `meth_<pkg>_<Class>_<method>`).

Ours' copy of a method is the one that runs in the window: its body in the LAST B4 group module (kind `b`) that holds it,
else the last tier-2 module (`m2`), else tier 1 (`m1`). A method is matched by `Class_method` (fe/footprint.py's key;
overloads and inner classes merge approximately -- the largest body of a key is kept on each side).

Opcode classes: call (call <funcidx>, split into module-local / import), call_indirect, load, store, atomic (0xfe),
br_if, br, br_table, if, local (get / set / tee), global (get / set), const, try (try_table / throw / throw_ref), other.

--keys prints those methods (e.g. the hottest by cycles from fe/cycfn); --top N (default 30) prints the N keys whose
body is largest in ours among those present on both sides, then population totals over every matched key.

Ours against ours: when the second argument is a capture DIRECTORY, it is read as ours too (two knob settings of the same
build), the columns read first/second, the hot set is the methods in a B4 group on both sides, and the --top list is the keys
whose live body differs most in bytes (first - second)."""
import collections, os, re, sys


def uleb(b, i):
    r = s = 0
    while True:
        x = b[i]; i += 1
        r |= (x & 0x7f) << s; s += 7
        if x < 0x80:
            return r, i


def sleb(b, i):
    r = s = 0
    while True:
        x = b[i]; i += 1
        r |= (x & 0x7f) << s; s += 7
        if not (x & 0x80):
            if s < 64 and (x & 0x40):
                r |= -(1 << s)
            return r, i


# immediates per opcode, as a tuple of tokens: u uleb, S sleb, b blocktype, m memarg, f4 / f8 float bytes, br br_table,
# vt select's type vector, tt try_table, x1 one byte
IMM = {}
for o in (0x00, 0x01, 0x05, 0x0b, 0x0f, 0x1a, 0x1b, 0x0a, 0x19): IMM[o] = ()
for o in (0x02, 0x03, 0x04, 0x06): IMM[o] = ('b',)
for o in (0x0c, 0x0d, 0x10, 0x07, 0x08, 0x09, 0x18): IMM[o] = ('u',)
IMM[0x0e] = ('br',); IMM[0x11] = ('u', 'u'); IMM[0x12] = ('u',); IMM[0x13] = ('u', 'u'); IMM[0x1f] = ('tt',)
IMM[0x1c] = ('vt',)
for o in range(0x20, 0x27): IMM[o] = ('u',)
for o in range(0x28, 0x3f): IMM[o] = ('m',)
for o in (0x3f, 0x40): IMM[o] = ('u',)
IMM[0x41] = ('S',); IMM[0x42] = ('S',); IMM[0x43] = ('f4',); IMM[0x44] = ('f8',)
for o in range(0x45, 0xc5): IMM.setdefault(o, ())
IMM[0xd0] = ('x1',); IMM[0xd1] = (); IMM[0xd2] = ('u',)


def klass(op, nimports, target=None):
    if op == 0x10:
        return 'call:import' if target is not None and target < nimports else 'call:local'
    if op in (0x12,):
        return 'call:local'
    if op in (0x11, 0x13):
        return 'call_indirect'
    if 0x28 <= op <= 0x35:
        return 'load'
    if 0x36 <= op <= 0x3e:
        return 'store'
    if op == 0x0d: return 'br_if'
    if op == 0x0c: return 'br'
    if op == 0x0e: return 'br_table'
    if op == 0x04: return 'if'
    if 0x20 <= op <= 0x22: return 'local'
    if op in (0x23, 0x24): return 'global'
    if 0x41 <= op <= 0x44: return 'const'
    if op in (0x1f, 0x08, 0x0a, 0x06, 0x07, 0x09, 0x18, 0x19): return 'try'
    return 'other'


def ops(b, i, end, nimports):
    c = collections.Counter()
    while i < end:
        op = b[i]; i += 1
        if op == 0xfc:
            sub, i = uleb(b, i); c['other'] += 1
            if sub in (8, 12, 14): _, i = uleb(b, i)
            if sub in (8, 9, 10, 11, 12, 13, 14, 15, 16, 17): _, i = uleb(b, i)
            if sub == 10: _, i = uleb(b, i)
            continue
        if op == 0xfe:
            sub, i = uleb(b, i); c['atomic'] += 1
            if sub == 0x03: i += 1
            else: _, i = uleb(b, i); _, i = uleb(b, i)
            continue
        if op == 0xfd:
            sub, i = uleb(b, i); c['other'] += 1
            return c, False                              # SIMD: not decoded; stop counting this body
        kind = IMM.get(op)
        if kind is None:
            return c, False
        tgt = None
        for k in kind:
            if k == "u":
                v, i = uleb(b, i)
                if tgt is None: tgt = v
            elif k == "S": _, i = sleb(b, i)
            elif k == "b":
                if b[i] == 0x40 or b[i] in (0x7f, 0x7e, 0x7d, 0x7c, 0x7b, 0x70, 0x6f, 0x69): i += 1
                else: _, i = sleb(b, i)
            elif k == "m":
                a, i = uleb(b, i)
                if a & 0x40: _, i = uleb(b, i)           # multi-memory index
                _, i = uleb(b, i)
            elif k == "f4": i += 4
            elif k == "f8": i += 8
            elif k == "x1": i += 1
            elif k == "br":
                n, i = uleb(b, i)
                for _ in range(n + 1): _, i = uleb(b, i)
            elif k == "vt":
                n, i = uleb(b, i); i += n
            elif k == "tt":
                if b[i] == 0x40 or b[i] in (0x7f, 0x7e, 0x7d, 0x7c, 0x70, 0x6f): i += 1
                else: _, i = sleb(b, i)
                n, i = uleb(b, i)
                for _ in range(n):
                    kk = b[i]; i += 1
                    if kk in (0x00, 0x01): _, i = uleb(b, i)
                    _, i = uleb(b, i)
        c[klass(op, nimports, tgt)] += 1
    return c, True


def module_funcs(path):
    """[(name, body bytes, locals, Counter, decoded)] for every defined function of one module."""
    b = open(path, 'rb').read()
    i = 8; nimports = 0; names = {}; bodies = []
    while i < len(b):
        sid = b[i]; i += 1
        slen, i = uleb(b, i); end = i + slen
        if sid == 2:
            n, j = uleb(b, i)
            for _ in range(n):
                l, j = uleb(b, j); j += l
                l, j = uleb(b, j); j += l
                k = b[j]; j += 1
                if k == 0x00: _, j = uleb(b, j); nimports += 1
                elif k == 0x01: j += 1; fl = b[j]; j += 1; _, j = uleb(b, j); j = (uleb(b, j)[1] if fl & 1 else j)
                elif k == 0x02:
                    fl = b[j]; j += 1; _, j = uleb(b, j)
                    if fl & 1: _, j = uleb(b, j)
                elif k == 0x03: j += 2
                elif k == 0x04: j += 1; _, j = uleb(b, j)
        elif sid == 10:
            n, j = uleb(b, i)
            for _ in range(n):
                blen, j = uleb(b, j); bend = j + blen
                ng, k = uleb(b, j); nl = 0
                for _ in range(ng):
                    cnt, k = uleb(b, k); nl += cnt; k += 1
                bodies.append((blen, nl, k, bend))
                j = bend
        elif sid == 0:
            nl, j = uleb(b, i); nm = b[j:j + nl]; j += nl
            if nm == b'name':
                while j < end:
                    sub = b[j]; j += 1
                    sl, j = uleb(b, j); se = j + sl
                    if sub == 1:
                        cnt, k = uleb(b, j)
                        for _ in range(cnt):
                            idx, k = uleb(b, k); l, k = uleb(b, k)
                            names[idx] = b[k:k + l].decode('utf8', 'replace'); k += l
                    j = se
        i = end
    out = []
    for fi, (blen, nl, start, bend) in enumerate(bodies):
        c, ok = ops(b, start, bend, nimports)
        out.append((names.get(nimports + fi, f'f{nimports + fi}'), blen, nl, c, ok))
    return out


def mkey(name):
    n = name[3:] if name.startswith('JS:') else name
    n = re.sub(r'-\d+-(turbofan|liftoff)$', '', n)
    if n.startswith('meth_'):
        parts = n.split('_')[2:]
        return '_'.join(parts) if parts else n
    cut = n.find(' (')
    if cut < 0 or ':' not in n[:cut]:
        return n
    cm = n[:cut].rsplit(' ', 1)[-1]
    cls, _, meth = cm.partition(':')
    cls = cls.rsplit('.', 1)[-1].replace('/', '_').replace('$', '_')
    meth = meth.replace('<default>', '').replace('$', '_')   # IKVM's default-method helper; lambda$x$0 is TeaVM's lambda_x_0
    return f'{cls}_{meth}'


RANK = {'b': 3, 'm2': 2, 'm1': 1}


def ours(capdir):
    """{key: (bytes, locals, Counter, kind, name)} -- the live copy of each method (see the docstring)."""
    rows = [l.rstrip('\n').split('\t') for l in open(os.path.join(capdir, 'capture.tsv'))]
    best = {}
    for seq, r in enumerate(rows):
        if len(r) < 2 or r[0] == 'sha16':
            continue
        sha, kind = r[0], r[1]
        if kind not in RANK:
            continue
        for name, blen, nl, c, ok in module_funcs(os.path.join(capdir, 'mods', sha + '.wasm')):
            k = mkey(name)
            cand = (RANK[kind], seq, blen)          # highest tier kind, then the latest module, then the largest body
            if k not in best or cand > best[k][5]:
                best[k] = (blen, nl, c, kind, name, cand)
    return best


def teavm(path):
    best = {}
    for name, blen, nl, c, ok in module_funcs(path):
        if not name.startswith('meth_'):
            continue
        k = mkey(name)
        if k not in best or blen > best[k][0]:
            best[k] = (blen, nl, c, 'tv', name, None)
    return best


COLS = ('call:local', 'call:import', 'call_indirect', 'load', 'store', 'atomic', 'br_if', 'if', 'local', 'global', 'const', 'try')


def row(k, a, t):
    def f(x, col):
        return x[2].get(col, 0) if x else 0
    print(f"  {k[:46]:<46} {a[0] if a else 0:>7} {t[0] if t else 0:>7} {(a[0] / t[0]) if a and t and t[0] else float('nan'):5.1f}x "
          f"{a[1] if a else 0:>5} {t[1] if t else 0:>4}  " +
          ' '.join(f"{f(a, c):>4}/{f(t, c):<4}" for c in COLS) + (f"  [{a[3]}]" if a else ''))


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        print(__doc__); sys.exit(2)
    keys = a[a.index('--keys') + 1].split(',') if '--keys' in a else []
    top = int(a[a.index('--top') + 1]) if '--top' in a else 30
    two = os.path.isdir(a[1])
    O, T = ours(a[0]), (ours(a[1]) if two else teavm(a[1]))
    hdr = (f"  {'method (Class_method)':<46} {'ours B':>7} {'tv B':>7} {'ratio':>6} {'locs':>5} {'locs':>4}  " +
           ' '.join(f"{c[:9]:>9}" for c in COLS) + "   (each column ours/tv)")
    print(f"ours: {len(O)} methods; TeaVM: {len(T)}; both: {len(set(O) & set(T))}")
    if keys:
        print("== the given keys"); print(hdr)
        for k in keys:
            row(k, O.get(k), T.get(k))
    both = [k for k in O if k in T]
    if two:
        hot = [k for k in both if O[k][3] == 'b' and T[k][3] == 'b']
        print(f"== the {top} hot (B4 on both sides) keys whose body differs most, first - second"); print(hdr)
        for k in sorted(hot, key=lambda k: -abs(O[k][0] - T[k][0]))[:top]:
            row(k, O[k], T[k])
    else:
        hot = [k for k in both if O[k][3] == 'b']
        print(f"== the {top} largest bodies of ours present in both"); print(hdr)
        for k in sorted(both, key=lambda k: -O[k][0])[:top]:
            row(k, O[k], T[k])
    for label, sel in (('every matched method', both), ('matched, ours from a B4 group (the hot set)', hot)):
        so = collections.Counter(); st = collections.Counter(); bo = bt = 0
        for k in sel:
            so.update(O[k][2]); st.update(T[k][2]); bo += O[k][0]; bt += T[k][0]
        print(f"== totals, {label}: {len(sel)} methods, bytes {bo} vs {bt} ({bo / max(1, bt):.2f}x)")
        print('  ' + '  '.join(f"{c} {so[c]}/{st[c]} ({so[c] / max(1, st[c]):.2f}x)" for c in COLS + ('br', 'br_table', 'other')))


if __name__ == '__main__':
    main()
