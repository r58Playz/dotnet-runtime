#!/usr/bin/env python3
"""wasmops.py -- a wasm function body's operators by coarse class, and d8's x86 of that body charged to them.

  ops(body)        -> [(offset from the body's start, kind)] for every operator; kind is one of block, if, br, br_if,
                      br_table, call, call_indirect, call_ref, eh, local, global.get, global.set, table, mem.load,
                      mem.store, const, mem.bulk, fence, atomic, other. `body` starts at the locals vector (the bytes
                      wasmmod.parse's funcs[fi]['start':'end'] give). SIMD is refused (ValueError), not guessed.
  x86(f)           -> [(pc, mnemonic, op_str, kind)] for a d8x86.py function (kind: read / write / rw / call / jcc /
                      pushpop / other); d8's "jump table" data lines are left out.
  charge(f, ops)   -> [(pc, mnemonic, op_str, kind, wasm kind)]: each instruction charged to the wasm operator at its
                      position (d8's --wasm-all-source-positions table: a position covers every pc up to the next; a
                      kind ending in `~` is a position inside an operator's immediates, 'none' before the first).

Promoted 2026-12-20 from runs/2026-12-19-mem/cgcmp.py (the 14-method d8 comparison against TeaVM FULL)."""
try:
    import capstone
    MD = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
except ImportError:
    MD = None   # only x86() needs it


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
        if x < 0x80:
            if x & 0x40:
                r -= 1 << s
            return r, i


def blocktype(b, i):
    if b[i] in (0x40, 0x7f, 0x7e, 0x7d, 0x7c, 0x7b, 0x70, 0x6f):
        return i + 1
    _, i = sleb(b, i); return i


def valtype(b, i):
    if b[i] in (0x63, 0x64):
        _, i = sleb(b, i + 1); return i
    return i + 1


def ops(body):
    """[(offset from body start, kind)] for every operator; kind is a coarse class"""
    b = body; i = 0
    n, i = uleb(b, i)
    for _ in range(n):
        _, i = uleb(b, i); i = valtype(b, i)
    out = []
    while i < len(b):
        o = i; op = b[i]; i += 1
        k = 'other'
        if op in (0x02, 0x03, 0x04, 0x06):
            i = blocktype(b, i); k = 'if' if op == 0x04 else 'block'
        elif op in (0x0c, 0x0d, 0x09, 0x18, 0xd5, 0xd6):
            _, i = uleb(b, i); k = 'br_if' if op in (0x0d, 0xd5, 0xd6) else 'br'
        elif op == 0x0e:
            n2, i = uleb(b, i)
            for _ in range(n2 + 1):
                _, i = uleb(b, i)
            k = 'br_table'
        elif op in (0x10, 0x12):
            _, i = uleb(b, i); k = 'call'
        elif op in (0x11, 0x13):
            _, i = uleb(b, i); _, i = uleb(b, i); k = 'call_indirect'
        elif op in (0x14, 0x15):
            _, i = uleb(b, i); k = 'call_ref'
        elif op in (0x08, 0x07):
            _, i = uleb(b, i); k = 'eh'
        elif op == 0x1f:
            i = blocktype(b, i)
            n2, i = uleb(b, i)
            for _ in range(n2):
                ck = b[i]; i += 1
                if ck in (0, 1):
                    _, i = uleb(b, i)
                _, i = uleb(b, i)
            k = 'eh'
        elif op == 0x1c:
            n2, i = uleb(b, i)
            for _ in range(n2):
                i = valtype(b, i)
        elif 0x20 <= op <= 0x22:
            _, i = uleb(b, i); k = 'local'
        elif op in (0x23, 0x24):
            _, i = uleb(b, i); k = 'global.get' if op == 0x23 else 'global.set'
        elif op in (0x25, 0x26):
            _, i = uleb(b, i); k = 'table'
        elif 0x28 <= op <= 0x3e:
            al, i = uleb(b, i)
            if al & 0x40:
                _, i = uleb(b, i)
            _, i = uleb(b, i); k = 'mem.load' if op <= 0x35 else 'mem.store'
        elif op in (0x3f, 0x40):
            _, i = uleb(b, i)
        elif op == 0x41:
            _, i = sleb(b, i); k = 'const'
        elif op == 0x42:
            _, i = sleb(b, i); k = 'const'
        elif op == 0x43:
            i += 4; k = 'const'
        elif op == 0x44:
            i += 8; k = 'const'
        elif op == 0xd0:
            _, i = sleb(b, i)
        elif op == 0xd2:
            _, i = uleb(b, i)
        elif op == 0xfc:
            sub, i = uleb(b, i)
            if sub in (8,):
                _, i = uleb(b, i); _, i = uleb(b, i)
            elif sub in (9, 13, 15, 16, 17):
                _, i = uleb(b, i)
            elif sub in (10, 12, 14):
                _, i = uleb(b, i); _, i = uleb(b, i)
            elif sub == 11:
                _, i = uleb(b, i)
            k = 'mem.bulk' if sub in (8, 10, 11) else 'other'
        elif op == 0xfe:
            sub, i = uleb(b, i)
            if sub == 3:
                i += 1; k = 'fence'
            else:
                al, i = uleb(b, i)
                if al & 0x40:
                    _, i = uleb(b, i)
                _, i = uleb(b, i); k = 'atomic'
        elif op == 0xfd:
            raise ValueError(f'SIMD at {o}')
        out.append((o, k))
    return out


def x86(f):
    """per instruction: (pc, mnemonic, op_str, kind) with kind in read / write / rw / call / jcc / other"""
    res = []
    for ins in MD.disasm(f['code'], 0):
        m, s = ins.mnemonic, ins.op_str
        if 'jump table' in s:
            continue
        if m.startswith('call'):
            k = 'call'
        elif m.startswith('j') and m != 'jmp':
            k = 'jcc'
        elif '[' in s and m != 'lea' and not m.startswith('nop'):
            first = s.split(',')[0]
            if '[' in first and (m.startswith('mov') or m.startswith('vmov') or m.startswith('set') or m.startswith('stos')):
                k = 'write'
            elif '[' in first and ',' in s and m not in ('cmp', 'test', 'bt', 'ucomiss', 'ucomisd', 'vucomiss', 'vucomisd'):
                k = 'rw'
            else:
                k = 'read'
        elif m in ('push', 'pop'):
            k = 'pushpop'
        else:
            k = 'other'
        res.append((ins.address, m, s, k))
    return res


def charge(f, body_ops):
    """each x86 instruction -> the wasm operator at its position (a position covers every pc up to the next)"""
    import bisect
    ppc, ppos = list(f['ppc']), list(f['ppos'])
    offs = [o for o, _ in body_ops]; kinds = [k for _, k in body_ops]
    out = []
    for pc, m, s, k in x86(f):
        j = bisect.bisect_right(ppc, pc) - 1
        wk = 'none'
        if j >= 0:
            pos = ppos[j]
            q = bisect.bisect_right(offs, pos) - 1
            if q >= 0 and offs[q] == pos:
                wk = kinds[q]
            elif q >= 0:
                wk = kinds[q] + '~'
        out.append((pc, m, s, k, wk))
    return out
