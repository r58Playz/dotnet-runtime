#!/usr/bin/env python3
"""check.py CODE.bin UNIT.wasm UNIT.bin -- is every member of a code unit the saved body it was made of?

Reads both formats on its own (nothing of codeunit.c) and walks each member next to its saved body, operator by operator: a
number of the recording's session must have become a load of the word its symbol fills, a call to a method one through the word
of that call, and everything else must be the same operator with the same immediates, function type or import. Also: the locals
are the saved ones and then the temporaries, the hints lie on the same branches, and each listed call site is a call of the
saved body with its IL offset. Prints counts; exits 1 at the first difference in more than 5 members."""
import collections, struct, sys

TYPE_U, TYPE_S, INDIRECT, HELPER, HELPER_CI, AOT, CALL, SELF, GLOBAL, GATE, IMG_IND, AUX = range(12)
VSLOW = 0x7f
IMPORTED_GLOBALS = 10
VT = {0x7f: 'i32', 0x7e: 'i64', 0x7d: 'f32', 0x7c: 'f64'}


class R:
    def __init__(self, b, at=0): self.b, self.at = b, at
    def u8(self): self.at += 1; return self.b[self.at - 1]
    def u(self):
        v = s = 0
        while True:
            c = self.u8(); v |= (c & 127) << s; s += 7
            if c < 128: return v
    def z(self): v = self.u(); return (v >> 1) ^ -(v & 1)
    def s(self):
        v = s = 0
        while True:
            c = self.u8(); v |= (c & 127) << s; s += 7
            if c < 128: return v - (1 << s) if c & 64 else v
    def raw(self, n): self.at += n; return self.b[self.at - n:self.at]


def ftype(r): n = r.u(); p = tuple(r.raw(n)); return p, r.u8()


def skip_type(r):
    t = r.u8()
    if t == 0x10: t = r.u8()
    if t in (0x11, 0x12): r.u(); r.u()
    elif t == 0x15:
        r.u(); r.u()
        for _ in range(r.u()): skip_type(r)
    elif t in (0x1d, 0x0f): skip_type(r)


def skip_method(r):
    k = chr(r.u8())
    if k == 'S': skip_method(r)
    elif k == 'M': r.u(); r.u()
    elif k == 'I':
        skip_method(r)
        for _ in range(2):
            for _ in range(r.u()): skip_type(r)
    else: raise ValueError('method ' + k)


def saved_buf(r):
    n = r.u()
    if not n: return None
    r.u(); r.u(); r.u()
    cs, at, left = [], 0, n
    for _ in range(r.u()):
        off = at + r.u(); ln, enc = r.u8(), r.u8(); cs.append((off, ln, enc, r.u(), r.u())); at = off + ln; left -= ln
    code, out, at = r.raw(left), bytearray(), 0
    p = 0
    for off, ln, *_ in cs + [(n, 0)]:
        out += code[p:p + off - at]; p += off - at; at = off + ln
        out += b'\0' * ln
    rl, at = [], 0
    for _ in range(r.u()):
        at += r.u(); kind, tp, il, inl = r.u(), r.u(), r.z(), r.u(); r.u(); r.u8(); x = None
        if kind == CALL: k = r.u(); x = bytes(r.raw(k - 1)) if k else None
        elif kind == VSLOW: x = (ftype(r), r.u())
        elif kind != SELF: x = r.u()
        rl.append((at, kind, tp, il, inl, x))
    hints, at = [], 0
    for _ in range(r.u()): at += r.u(); hints.append((at, r.u8()))
    return bytes(out), {c[0]: c for c in cs}, rl, hints


def prefix(r):
    b = {}
    assert r.raw(4) == b'WIB2'
    for _ in range(r.u()): r.raw(r.u()); r.raw(17)
    b['nsym'] = r.u(); r.raw(r.u()); skip_method(r)
    b['tier'], b['flags'] = r.u8(), r.u8()
    b['ft'] = ftype(r); b['loc'] = [(r.u(), r.u8()) for _ in range(4)]
    b['types'] = [b['ft'], ((0x7f, 0x7f), 0x40)] + [ftype(r) for _ in range(r.u())]
    r.z(); b['ng'] = r.u(); r.raw(r.u())
    return b


# operator -> how its immediates read: u, s, a = memarg, b = block type, or a function
IMM = {**{o: 'b' for o in (2, 3, 4)}, **{o: 'u' for o in (0x08, 0x0c, 0x0d, 0x10, 0x12, 0x20, 0x21, 0x22, 0x23, 0x24, 0x3f, 0x40, 0xd2)}, 0x11: 'uu', 0x13: 'uu',
       0x41: 's', 0x42: 's', 0xd0: 's', **{o: 'a' for o in range(0x28, 0x3f)}}
PLAIN = {0, 1, 5, 0x0a, 0x0b, 0x0f, 0x1a, 0x1b, 0xd1} | set(range(0x45, 0xc5))


def module(b):
    r, m = R(b, 8), collections.defaultdict(list)
    while r.at < len(b):
        i, n = r.u8(), r.u(); end = r.at + n
        if i == 1:
            for _ in range(r.u()):
                assert r.u8() == 0x60; p = tuple(r.raw(r.u())); k = r.u(); m['types'].append((p, r.u8() if k else 0x40))
        elif i == 2:
            for _ in range(r.u()):
                mod, nm, k = r.raw(r.u()).decode(), r.raw(r.u()).decode(), r.u8()
                if k == 0: m['imp'].append((int(nm), m['types'][r.u()])); assert mod == 'h'
                elif k == 1: r.u8(); f = r.u8(); r.u(); f & 1 and r.u()
                elif k == 2: f = r.u8(); r.u(); f & 1 and r.u()
                elif k == 3: r.u8(); r.u8(); m['gimp'].append(nm)
                elif k == 4: r.u8(); m['tag'] = m['types'][r.u()]
        elif i == 3: m['funcs'] = [m['types'][r.u()] for _ in range(r.u())]
        elif i == 6: m['nglob'] = r.u()
        elif i == 9:
            for _ in range(r.u()): assert r.u() == 1; r.u8(); m['elem'].append([r.u() for _ in range(r.u())])
        elif i == 10:
            for _ in range(r.u()): k = r.u(); m['code'].append((r.at, r.at + k)); r.at += k
        elif i == 0 and r.raw(r.u()) == b'metadata.code.branch_hint':
            m['hint'] = {}
            for _ in range(r.u()):
                f = r.u(); l = []
                for _ in range(r.u()): o = r.u(); assert r.u() == 1; l.append((o, r.u8()))
                m['hint'][f] = l
        r.at = end
    return m


class Diff(Exception): pass


def walk(b, buf, m, wasm, fi, mem, tot):
    """BUF, a saved buffer of body B, against function FI (defined number) of the unit. Returns [(offset of the call, il, inl)]."""
    code, cs, rl, hints = buf
    t0, t1 = m['code'][fi]
    r, o = R(wasm, t0), R(code)
    nparam, extra = len(m['funcs'][fi][0]), []
    loc = [(r.u(), r.u8()) for _ in range(r.u())]
    want = [x for x in b['loc'] if x[0]] if mem['part'] != 1 else []
    if loc[:len(want)] != want: raise Diff(f'locals {loc} {want}')
    at = nparam + sum(n for n, _ in want)
    for n, t in loc[len(want):]:
        if n != 1: raise Diff('temporaries')
        extra.append((at, t)); at += 1
    start, ri, hint, sites = r.at, 0, [], []
    H = dict(hints)

    def need(op, *imm):
        g = r.u8()
        if g != op: raise Diff(f'at {r.at - 1 - t0}: {g:#x} where {op:#x}')
        for i, v in enumerate(imm):
            k = r.s() if op in (0x41, 0x42) else r.u()
            if v is not None and k != v: raise Diff(f'at {r.at - t0}: {op:#x} immediate {i}: {k} not {v}')
        return True

    def word(w): need(0x41, 0); need(0x28, 2, mem['words'] + 4 * (mem['word0'] + w)); tot['words read'] += 1

    def number(c, off=None):
        _, _, enc, sym, delta = c
        need(0x41, 0); need(0x35 if enc == 1 else 0x28, 2, mem['words'] + 4 * (mem['word0'] + sym)); tot['numbers'] += 1
        if delta and off is None:
            d = delta if delta < 1 << 31 or enc == 1 else delta - (1 << 32)
            need(0x42 if enc == 1 else 0x41, d); need(0x7c if enc == 1 else 0x6a)

    def temp(t):
        g = r.u8(); i = r.u()
        if g != 0x21 or (i, t) not in extra: raise Diff(f'temporary {g:#x} {i} {t:#x} of {extra}')
        return i

    def hole(k):
        nonlocal ri
        if ri < len(rl) and rl[ri][0] == o.at and k(rl[ri][1]):
            ri += 1; return rl[ri - 1]

    def btype(raw):
        h = hole(lambda k: k in (TYPE_U, TYPE_S))
        if h:
            if m['types'][r.s()] != b['types'][h[2]]: raise Diff('block type')
            return True
        x = o.s(), r.s()
        if x[0] != x[1]: raise Diff('block type')

    while o.at < len(code) or ri < len(rl):
        while h := hole(lambda k: k not in (TYPE_U, TYPE_S, GLOBAL)):
            _, kind, tp, il, inl, x = h; ft = b['types'][tp]; tot['holes'] += 1
            here = lambda: sites.append((r.at - start, il, inl))
            if kind == GATE: need(0x41, 0); continue
            if kind in (INDIRECT, IMG_IND):
                here(); need(0x11, None, 0); r2 = R(wasm, start + sites[-1][0] + 1)
                if m['types'][r2.u()] != ft: raise Diff('indirect call type')
                continue
            if kind in (CALL, VSLOW):
                word(mem['next']); mem['next'] += 1; here(); need(0x11, None, 0); r2 = R(wasm, start + sites[-1][0] + 1)
                if m['types'][r2.u()] != ft: raise Diff('call type')
                mem['calls'].append((0, x) if kind == VSLOW else (1 + tp, x)); continue
            here(); g = r.u8(); f = r.u()
            if g != 0x10: raise Diff(f'call {g:#x}')
            ni = len(m['imp'])
            if kind == SELF: ok = f == ni + mem['ix']
            elif kind == AUX: ok = f == ni + mem['twin']
            else: ok = f < ni and m['imp'][f] == (x, ft)
            if not ok: raise Diff(f'call {kind} goes to {f}')
        if o.at >= len(code):
            if ri < len(rl): raise Diff('holes left')
            break
        if o.at in H: hint.append((r.at, H[o.at]))
        op = o.u8(); tot['operators'] += 1
        if op in (0x41, 0x42) and o.at in cs: c = cs[o.at]; o.at += c[1]; number(c); continue
        if IMM.get(op) == 'a' or op == 0xfe:
            sub = o.u() if op == 0xfe else None
            if sub == 3: need(op, 3); 
            if sub == 3:
                if o.u8() != r.u8(): raise Diff('fence')
                continue
            al = o.u()
            if o.at in cs:
                c = cs[o.at]; o.at += c[1]; keep = []
                if op == 0xfe:
                    wide = sub == 2 or sub >= 0x10 and ((sub - 0x10) % 7 == 1 or (sub - 0x10) % 7 >= 4)
                    keep = [0x7f] * (sub >= 0x48) + ([0x7e if wide else 0x7f] if sub >= 0x17 else [])
                elif op >= 0x36: keep = [{0x37: 0x7e, 0x38: 0x7d, 0x39: 0x7c, 0x3c: 0x7e, 0x3d: 0x7e, 0x3e: 0x7e}.get(op, 0x7f)]
                ts = [temp(t) for t in keep]
                number(c, 0); need(0x6a)
                for t in reversed(ts): need(0x20, t)
                off = c[4]; tot['addresses'] += 1
            else: off = o.u()
            need(op, *([sub] if op == 0xfe else []), al, off); continue
        if op in PLAIN: need(op); continue
        g = r.u8()
        if g != op: raise Diff(f'at {r.at - 1 - t0}: {g:#x} where {op:#x} (saved {o.at - 1})')
        if op in (0x23, 0x24) and (h := hole(lambda k: k == GLOBAL)):
            if r.u() != IMPORTED_GLOBALS + mem['g0'] + h[5]: raise Diff('global')
            continue
        how = IMM.get(op)
        if how == 'b': btype(0)
        elif how in ('u', 'uu', 's'):
            for _ in how:
                x = (o.s(), r.s()) if how == 's' else (o.u(), r.u())
                if x[0] != x[1]: raise Diff(f'{op:#x} immediate {x}')
        elif op == 0x0e:
            n = o.u()
            if [n] + [o.u() for _ in range(n + 1)] != [r.u() for _ in range(n + 2)]: raise Diff('br_table')
        elif op == 0x1f:
            btype(0); n = o.u()
            if n != r.u(): raise Diff('catches')
            for _ in range(n):
                k = o.u8(); a = [k] + [o.u() for _ in range(2 if k < 2 else 1)]
                if a != [r.u8()] + [r.u() for _ in range(len(a) - 1)]: raise Diff('catch')
        elif op in (0x43, 0x44):
            n = 4 if op == 0x43 else 8
            if o.raw(n) != r.raw(n): raise Diff('float')
        elif op == 0xfc:
            s = o.u(); n = 0 if s < 8 else 1 if s == 11 else 2
            if [s] + [o.u() for _ in range(n)] != [r.u() for _ in range(n + 1)]: raise Diff('0xfc')
        elif op == 0x1c:
            n = o.u()
            if [n] + [o.u8() for _ in range(n)] != [r.u() for _ in range(n + 1)]: raise Diff('select')
        else: raise Diff(f'operator {op:#x}')
    need(0x0b)
    if r.at != t1: raise Diff('something after the end')
    if mem['part'] != 1:
        got = [(t0 + x, v) for x, v in m['hint'].get(len(m['imp']) + fi, [])]
        if got != hint: raise Diff(f'hints {got[:4]} {hint[:4]}')
        tot['hints'] += len(got)
    return sites


def main():
    A, W, B = (open(p, 'rb').read() for p in sys.argv[1:4])
    m = module(W); n = struct.unpack_from('<I', A, 16)[0]
    at = 24 + 16 * n; words, nw, nm, ntw, mlen, ident = struct.unpack_from('<6I', B, at); members = [struct.unpack_from('<5I', B, at + 24 + 20 * i) for i in range(nm)]
    assert B[:8] == b'WJCU0001' and A[8:20] == B[8:20] and len(m['code']) == 2 * nm + ntw + 1, 'headers'
    flat = [f for e in m['elem'] for f in e]; ni = len(m['imp'])
    assert flat == [x for i in range(nm) for x in (ni + i, ni + nm + i)], 'segments'
    tot, bad, g0, tw, seen = collections.Counter(), 0, 0, 0, 0
    top = 0
    for i in range(n):
        (ka, oa, la), (kb, ob, lb) = struct.unpack_from('<QII', A, 24 + 16 * i), struct.unpack_from('<QII', B, 24 + 16 * i)
        assert ka == kb
        ra, rb = R(A, oa), R(B, ob); a, b = prefix(ra), prefix(rb)
        if not b['flags'] & 0x80:
            assert A[oa:oa + la] == B[ob:ob + lb]; tot['left whole'] += 1; continue
        assert {**a, 'flags': a['flags'] | 0x80} == b, 'prefix'
        bufs = [saved_buf(ra) for _ in range(3)]
        ix = rb.u(); assert ix == seen; seen += 1
        w0, fo, fs, go, gs = members[ix]; assert w0 >= top
        mem = dict(ix=ix, twin=2 * nm + tw, word0=w0, words=words, next=a['nsym'], calls=[], g0=g0)
        try:
            S = []
            for part, (buf, fi) in enumerate(zip(bufs, (ix, nm + ix, 2 * nm + tw))):
                mem['part'] = part
                S.append(walk(a, buf, m, W, fi, mem, tot) if buf else [])
                if part != 1 and buf:
                    off, st = (fo, fs) if part == 0 else (go, gs)
                    r = R(W, m['code'][fi][0]); [(r.u(), r.u8()) for _ in range(r.u())]
                    if (off, st) != (m['code'][fi][0], r.at): raise Diff('member offsets')
            calls = []
            for _ in range(rb.u()):
                t = rb.u()
                if t: k = rb.u(); calls.append((t, bytes(rb.raw(k - 1)) if k else None))
                else: calls.append((0, (ftype(rb), rb.u())))
            if calls != mem['calls']: raise Diff('calls listed')
            for part in (0, 2):
                q, l = 0, []
                for _ in range(rb.u()): q += rb.u(); l.append((q, rb.z(), rb.u())); rb.u()
                if l != S[part]: raise Diff(f'call sites {len(l)} {len(S[part])} {l[:3]} {S[part][:3]}')
                tot['call sites'] += len(l)
            if A[ra.at:oa + la] != B[rb.at:ob + lb]: raise Diff('what follows')
            top = w0 + mem['next']
        except Diff as e:
            bad += 1; print(f'member {ix} (entry {i}, part {mem["part"]}): {e}')
            if bad > 5: sys.exit(1)
        tot['members'] += 1; g0 += a['ng']; tw += bufs[2] is not None
    assert top <= nw
    print(', '.join(f'{k} {v}' for k, v in tot.items()) + f'; {bad} differ'); sys.exit(bad > 0)


main()
