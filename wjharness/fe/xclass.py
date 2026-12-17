#!/usr/bin/env python3
"""xclass.py <rundir>... [--top N] [--fn SUB] -- what the server thread's TurboFan JIT code executes, by purpose read off
the x86 itself (no ledger, so it covers the functions the ledger cannot map).

Each JIT record with in-window samples of the bench thread is disassembled (capstone) and every instruction classified:
V8 frame / stack check / interrupt check, spills, instance and runtime memory, our LINEAR-MEMORY FRAME (tracked from the
prologue's `and r32, 0xfffffff0` through register copies, `lea`, spill slots and reloads), constant addresses (CHA words,
statics), heap headers / fields, calls, branches, ALU. Per-instruction samples (instructions, cycles) are summed by class,
over several runs (each normalised to a tick). Patterns, also by samples:
  pinzero  a frame slot stored from a register and later stored 0 with no call in between (linear order, same function)
  multipin the same register stored into a second (third, ...) frame slot with no redefinition in between
The memory base is tracked from the instance (`mov r, [instance + 0x17]`, mb_flow: a dataflow over the CFG since 2026-12-16);
where a function has none it is the most common base of base+index*1 operands. The wasm address is the index."""
import collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401 -- every harness code dir on sys.path
import perfread  # noqa
from jitindex import JitIndex  # noqa
from counts import run_counts, key_of  # noqa
try:
    import capstone
except ImportError:
    sys.exit("capstone missing: python3 -m venv ~/.cache/wjharness-venv && ~/.cache/wjharness-venv/bin/pip install capstone, "
             "then run this with that venv's python")
from capstone import x86 as X  # noqa: E402

args = sys.argv[1:]
top = int(args[args.index('--top') + 1]) if '--top' in args else 25
fsub = args[args.index('--fn') + 1] if '--fn' in args else None
dump = '--dump' in args
runs = [a for i, a in enumerate(args) if not a.startswith('--') and (i == 0 or args[i - 1] not in ('--top', '--fn', '--tsv', '--itsv'))]

md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64); md.detail = True
R64 = {}
for n in ('ax', 'bx', 'cx', 'dx', 'si', 'di', 'bp', 'sp'):
    for v in ('r' + n, 'e' + n, n, n[0] + 'l' if n[1] == 'x' else n + 'l'):
        R64[v] = 'r' + n
for i in range(8, 16):
    for s in ('', 'd', 'w', 'b'):
        R64[f'r{i}{s}'] = f'r{i}'


def canon(md_, reg):
    return R64.get(md_.reg_name(reg), md_.reg_name(reg)) if reg else None


UNCOND = {'jmp', 'ret', 'ud2', 'int3', 'hlt'}


def fmtoff(o):
    return '' if o == 0 else f"+{o:#x}" if o > 0 else f"-{-o:#x}"

def mb_flow(insns, fbreg):
    """[(MB, IR, regs, slots)] before each instruction, by a forward dataflow over the function's CFG (meet = intersection):
    the registers holding the wasm memory start / the instance, and the registers and rbp slots holding frame base + c
    (as {reg: c}, {rbp displacement: c}).
    2026-12-16: the linear tracking in classify_function lost both at merges -- padding after an unconditional jump fell
    through into a rotated loop's header with the state of the code before the jump -- and from there every heap, frame,
    constant-address and poll access read as `runtime: instance/tables/CPT` (Climate$RTree$SubTree.search's whole inner
    loop), or a frame access as a heap one. XCLASS_OLDMB=1 keeps the old tracking."""
    n = len(insns)
    idx_of = {ins.address: k for k, ins in enumerate(insns)}
    succ = [[] for _ in range(n)]; eff = [None] * n; indirect = []
    for k, ins in enumerate(insns):
        m = ins.mnemonic; ops = ins.operands
        isj = ins.group(capstone.CS_GRP_JUMP)
        tgt = ops[0].imm if isj and ops and ops[0].type == X.X86_OP_IMM else None
        if tgt is not None and tgt in idx_of:
            succ[k].append(idx_of[tgt])
        if isj and tgt is None:
            indirect.append(k)
        if m not in UNCOND and k + 1 < n:
            succ[k].append(k + 1)
        if m == 'call':
            eff[k] = 'call'; continue
        if fbreg and ins.address == fbreg[0]:
            eff[k] = ('fb', fbreg[1]); continue
        try:
            _, wr = ins.regs_access()
        except capstone.CsError:
            wr = []
        written = frozenset(canon(md, r) for r in wr)
        mdst = src = sst = fr = None
        two = len(ops) == 2
        if m == 'mov' and two and ops[0].type == X.X86_OP_REG and ops[0].size == 8:
            mdst = canon(md, ops[0].reg); o1 = ops[1]
            if o1.type == X.X86_OP_MEM and not o1.mem.index and o1.mem.disp == 0x17:
                src = ('i', canon(md, o1.mem.base))
            elif o1.type == X.X86_OP_MEM and canon(md, o1.mem.base) == 'rbp' and not o1.mem.index:
                src = ('s', o1.mem.disp)
            elif o1.type == X.X86_OP_REG:
                src = ('r', canon(md, o1.reg))
        if m == 'mov' and two and ops[0].type == X.X86_OP_MEM and canon(md, ops[0].mem.base) == 'rbp' and not ops[0].mem.index \
                and ops[1].type == X.X86_OP_REG:
            sst = (ops[0].mem.disp, canon(md, ops[1].reg), ops[1].size == 8)
        elif ops and ops[0].type == X.X86_OP_MEM and canon(md, ops[0].mem.base) == 'rbp' and not ops[0].mem.index and m not in ('cmp', 'test'):
            sst = (ops[0].mem.disp, None, False)        # any other write to the slot
        # frame-offset effects, as classify_function's linear tracking has them
        if m in ('mov', 'movsxd') and two and ops[0].type == X.X86_OP_REG:
            d_ = canon(md, ops[0].reg)
            if ops[1].type == X.X86_OP_REG:
                fr = ('copy', d_, canon(md, ops[1].reg))
            elif ops[1].type == X.X86_OP_MEM and canon(md, ops[1].mem.base) == 'rbp' and not ops[1].mem.index:
                fr = ('load', d_, ops[1].mem.disp)
            else:
                fr = ('kill', d_)
        elif m in ('sub', 'add') and two and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_IMM:
            fr = ('addi', canon(md, ops[0].reg), ops[1].imm if m == 'add' else -ops[1].imm)
        elif m == 'lea' and two and ops[0].type == X.X86_OP_REG:
            mm = ops[1].mem
            fr = ('lea', canon(md, ops[0].reg), canon(md, mm.base), mm.disp) if not mm.index else ('kill', canon(md, ops[0].reg))
        elif m == 'mov' and two and ops[0].type == X.X86_OP_MEM and canon(md, ops[0].mem.base) == 'rbp' and ops[1].type == X.X86_OP_REG:
            fr = ('store', ops[0].mem.disp, canon(md, ops[1].reg))
        eff[k] = (written, mdst, src, sst, fr)

    E = frozenset()
    def step(k, st):
        e = eff[k]
        MB, IR, MS, IS, RG, SL = st
        if e == 'call':
            return (E, E, MS, IS, E, SL)
        if e[0] == 'fb':
            return (MB, IR, MS, IS, frozenset({(e[1], 0)}), SL)
        written, mdst, src, sst, fr = e
        kind = None
        if src:
            if src[0] == 'i': kind = 'M' if src[1] in IR else None
            elif src[0] == 's': kind = 'M' if src[1] in MS else 'I' if src[1] in IS else None
            else: kind = 'M' if src[1] in MB else 'I' if src[1] in IR else None
        if sst:
            d0, r1, w = sst
            MS = MS - {d0}; IS = IS - {d0}
            if w and r1 in MB: MS = MS | {d0}
            if w and r1 in IR: IS = IS | {d0}
        if written:
            MB = MB - written; IR = IR - written
        if kind == 'M': MB = MB | {mdst}
        elif kind == 'I': IR = IR | {mdst}
        if fr is not None or (written and any(r in written for r, _ in RG)):
            d = dict(RG); dst = None; newv = None
            if fr is not None:
                t = fr[0]
                if t == 'copy':
                    dst = fr[1]; newv = d.get(fr[2])
                elif t == 'load':
                    dst = fr[1]; newv = dict(SL).get(fr[2])
                elif t == 'kill':
                    dst = fr[1]
                elif t == 'addi':
                    if fr[1] in d: dst = fr[1]; newv = d[fr[1]] + fr[2]
                elif t == 'lea':
                    dst = fr[1]; newv = d[fr[2]] + fr[3] if fr[2] in d else None
                elif t == 'store':
                    sl = dict(SL)
                    if fr[2] in d: sl[fr[1]] = d[fr[2]]
                    else: sl.pop(fr[1], None)
                    SL = frozenset(sl.items())
            for r in written:
                if r != dst or newv is None:
                    d.pop(r, None)
            if dst and newv is not None:
                d[dst] = newv
            RG = frozenset(d.items())
        return (MB, IR, MS, IS, RG, SL)

    state = [None] * n
    state[0] = (E, frozenset({'rsi'}), E, frozenset({-0x10}), E, E)
    work = collections.deque([0])
    def run():
        while work:
            k = work.popleft()
            o = step(k, state[k])
            for s_ in succ[k]:
                old = state[s_]
                new = o if old is None or old == 'dead' else tuple(a & b for a, b in zip(old, o))
                if new != old:
                    state[s_] = new; work.append(s_)
    run()
    k = 0
    while k < n:                       # blocks no known edge reaches (jump-table targets): seed and continue
        if state[k] is None and (insns[k].mnemonic.startswith('nop') or insns[k].mnemonic in ('int3', 'ud2', 'hlt')):
            state[k] = 'dead'          # padding after an unconditional transfer: not a predecessor of what follows it
        elif state[k] is None:
            outs = [step(j, state[j]) for j in indirect if state[j] not in (None, 'dead')]
            if outs:
                st = outs[0]
                for o in outs[1:]:
                    st = tuple(a & b for a, b in zip(st, o))
            else:
                j = k - 1
                while j >= 0 and state[j] in (None, 'dead'):
                    j -= 1
                st = step(j, state[j]) if j >= 0 else state[0]
            state[k] = st; work.append(k); run()
        k += 1
    return [(E, E, {}, {}) if s_ == 'dead' else (s_[0], s_[1], dict(s_[4]), dict(s_[5])) for s_ in state]


APATH = {}
OLDMB = bool(os.environ.get('XCLASS_OLDMB'))

def classify_function(code):
    APATH.clear()
    """yield (offset, class, extra) for each instruction; extra carries pattern tags."""
    insns = list(md.disasm(code, 0))
    if not insns:
        return []
    # memory base: most common base of base+index*1
    bc = collections.Counter()
    for ins in insns:
        for op in ins.operands:
            if op.type == X.X86_OP_MEM and op.mem.index and op.mem.scale == 1 and op.mem.base:
                bc[canon(md, op.mem.base)] += 1
    membase = bc.most_common(1)[0][0] if bc else None
    targets = set()
    for ins in insns:
        if ins.group(capstone.CS_GRP_JUMP) and ins.operands and ins.operands[0].type == X.X86_OP_IMM:
            targets.add(ins.operands[0].imm)
    # frame base init: first `and r32, 0xfffffff0` in the first 64 instructions
    fbreg = None
    for ins in insns[:64]:
        if ins.mnemonic == 'and' and len(ins.operands) == 2 and ins.operands[0].type == X.X86_OP_REG \
                and ins.operands[1].type == X.X86_OP_IMM and (ins.operands[1].imm & 0xffffffff) == 0xfffffff0:
            fbreg = (ins.address, canon(md, ins.operands[0].reg))
            break
    regs = {}            # reg -> frame offset it holds (frame base + c)
    MB = set(); IR = {'rsi'}           # regs holding the memory start / the instance (dataflow from [instance + 0x17])
    mslots = set(); islots = {-0x10}   # rbp slots holding them (V8's prologue pushes the instance at rbp-0x10)
    msnap = {}
    PV = {}                            # reg -> 'h' (value of an offset-0 heap load: a vtable) / 'm' (loaded through one: metadata)
    PVsrc = {}                         # reg -> index in out of the offset-0 load that made it 'h'
    PP = {}                            # reg -> (path, offset): what a 'h'/'m' register points at, 'V' = an object header's value
    lastflag = None                    # (index in out, kind) of the last flag-setting instruction
    CA = set()                         # regs holding a computed address (lea with an index or a displacement): element / field addresses
    slots = {}           # rbp displacement -> frame offset
    snap = {}            # jump target -> regs at the first forward jump to it
    out = []
    last_pin = {}        # frame slot -> index in out of the last reg store to it (since last call)
    reg_store_slots = {}  # source reg -> slots it was stored to since its last def
    prev_uncond = False
    PRE = None if OLDMB else mb_flow(insns, fbreg)
    for k, ins in enumerate(insns):
        a = ins.address
        if a in targets and prev_uncond:
            regs = dict(snap.get(a, {}))
            if a in msnap:
                MB, IR = set(msnap[a][0]), set(msnap[a][1]); PV = dict(msnap[a][2]); PVsrc = {}; PP = dict(msnap[a][3])
        prev_uncond = ins.mnemonic in UNCOND
        if PRE is not None:
            MB, IR = set(PRE[k][0]), set(PRE[k][1]); regs = dict(PRE[k][2]); slots = dict(PRE[k][3])
        m = ins.mnemonic
        ops = ins.operands
        cls = None; tag = None; pvset = None; ppset = None; apath = None
        mem = next((op for op in ops if op.type == X.X86_OP_MEM), None)
        try:
            rd, wr = ins.regs_access()
        except capstone.CsError:
            rd, wr = [], []
        written = {canon(md, r) for r in wr}
        # ---- classification
        if m in ('push', 'pop') or (m in ('sub', 'add') and ops and ops[0].type == X.X86_OP_REG and canon(md, ops[0].reg) == 'rsp') \
                or (m == 'mov' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and canon(md, ops[0].reg) == 'rbp' and ops[1].type == X.X86_OP_REG) \
                or m in ('ret', 'leave'):
            cls = 'v8: frame push/pop/ret'
        elif m == 'call':
            cls = 'call: direct (rel32)' if ops and ops[0].type == X.X86_OP_IMM else 'call: indirect'
        elif mem is not None:
            b = canon(md, mem.mem.base); ix = canon(md, mem.mem.index)
            if MB:
                if ix in MB and b not in MB:
                    b, ix = ix, b          # memory start as the index register: swap so b is the base
                mb_here = b if b in MB else '\0none'
            else:
                mb_here = membase
            store = ops[0].type == X.X86_OP_MEM and m.startswith('mov')
            isload = (not store) and m.startswith('mov')
            if b in ('rbp', 'rsp'):
                cls = 'spill: store' if store else 'spill: reload/use'
            elif b == 'r13':
                if m == 'cmp' and ops[0].type == X.X86_OP_REG and canon(md, ops[0].reg) == 'rsp':
                    cls = 'v8: stack check'
                elif m == 'cmp' and ops[0].type == X.X86_OP_MEM and ops[0].size == 1:
                    cls = 'v8: interrupt check'
                else:
                    cls = 'v8: isolate/roots'
            elif b == mb_here and ix is not None and mem.mem.scale == 1 and ix in regs:
                off = regs[ix] + mem.mem.disp
                if store:
                    if ops[1].type == X.X86_OP_IMM:
                        cls = 'frame: store 0' if ops[1].imm == 0 else 'frame: store const'
                    else:
                        cls = 'frame: store reg'
                        src = canon(md, ops[1].reg)
                        last_pin[off] = len(out)
                        s = reg_store_slots.setdefault(src, set())
                        if s and off not in s:
                            tag = 'multipin'
                        s.add(off)
                    if ops[1].type == X.X86_OP_IMM and ops[1].imm == 0 and off in last_pin:
                        tag = 'pinzero'
                        out[last_pin[off]] = out[last_pin[off]][:2] + ('pinzero-pin', out[last_pin[off]][3])
                        del last_pin[off]
                    tag = tag or ('frame@%x' % off)
                elif isload:
                    cls = 'frame: load'
                else:
                    cls = 'frame: cmp/rmw'
            elif b == mb_here and ix is None:
                cls = 'const addr: ' + ('store' if store else 'load' if isload else 'cmp/use')
            elif b == mb_here and ix is not None and mem.mem.disp == 0 and m == 'cmp' and ops[0].type == X.X86_OP_MEM \
                    and ops[1].type == X.X86_OP_IMM and ops[1].imm == 0 and PV.get(ix) not in ('h', 'm'):
                cls = 'poll/flag @0: cmp 0'          # a vtable is never compared with 0: the safepoint word (POLL_LOCAL) or a flag
                if out and out[-1][1] == 'heap hdr: load' and out[-1][3].split(', ', 1)[-1] == ins.op_str.split(', ')[0]:
                    out[-1] = (out[-1][0], 'poll/flag @0: load', out[-1][2], out[-1][3])
            elif b == mb_here and ix is not None:
                hdr = mem.mem.disp == 0 and mem.mem.scale == 1 and ix not in CA and not (ops[0].type == X.X86_OP_REG and ops[0].size == 8) \
                    and m not in ('xchg', 'cmpxchg', 'xadd')
                what = 'meta (via hdr)' if PV.get(ix) in ('h', 'm') else 'heap hdr' if hdr else \
                    'heap elem@0' if mem.mem.disp == 0 else 'heap'
                cls = f'{what}: ' + ('store' if store else 'load' if isload else 'cmp/use')
                if what.startswith('meta'):
                    ps, po = PP.get(ix, ('?', 0)); apath = f"{ps}{fmtoff(po + mem.mem.disp)}"
                if isload and ops[0].type == X.X86_OP_REG:
                    pvset = (canon(md, ops[0].reg), 'm' if what.startswith('meta') else 'h' if hdr else None)
                    ppset = (pvset[0], (apath + '^', 0) if apath else ('V', 0) if hdr else None)
            elif m == 'lea':
                cls = 'lea'
            elif mem.mem.base == X.X86_REG_RIP:
                cls = 'runtime: rip-relative'
            elif b == 'r14' and ix is not None:
                cls = 'runtime: tagged (cage)'
            elif b in IR:
                cls = 'runtime: instance'
            else:
                cls = 'runtime: instance/tables/CPT'
        elif ins.group(capstone.CS_GRP_JUMP):
            cls = 'jmp' if m == 'jmp' else 'branch jcc'
        elif m in ('cmp', 'test'):
            cls = 'cmp/test reg'
        elif m in ('mov', 'movsxd', 'movzx', 'movsx') and len(ops) == 2 and ops[1].type == X.X86_OP_REG:
            cls = 'reg move/extend'
        elif m == 'mov' and len(ops) == 2 and ops[1].type == X.X86_OP_IMM:
            cls = 'const materialise'
        elif m.startswith('nop'):
            cls = 'nop'
        elif m.startswith(('v', 'cvt', 'xorp', 'movs', 'movap', 'movd', 'movq', 'ucomis', 'adds', 'subs', 'muls', 'divs', 'sqrt', 'andp', 'pxor')):
            cls = 'simd/float'
        else:
            cls = 'alu'
        out.append((a, cls, tag, ins.mnemonic + ' ' + ins.op_str))
        if apath:
            APATH[a] = apath
        # ---- branch purpose: the flag setter's kind
        if m in ('cmp', 'test'):
            if m == 'test' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG and ops[0].reg == ops[1].reg:
                fk = 'zero/null test'
            elif cls.startswith('poll'): fk = 'poll'
            elif cls.startswith('heap hdr'): fk = 'type guard (hdr)'
            elif cls.startswith('meta'): fk = 'meta check'
            elif cls.startswith('const'): fk = 'const word (CHA / static)'
            elif cls.startswith('runtime') and '+ 8]' in ins.op_str: fk = 'v8 call_indirect sig'
            elif cls.startswith('runtime'): fk = 'v8 runtime'
            elif cls == 'v8: stack check': fk = 'v8 stack check'
            elif cls == 'v8: interrupt check': fk = 'v8 interrupt check'
            elif cls.startswith('heap') and mem is not None and mem.mem.disp == 0xc: fk = 'array length?'
            elif cls.startswith(('heap', 'spill', 'frame')): fk = 'cmp with memory'
            elif len(ops) == 2 and ops[1].type == X.X86_OP_IMM and PV.get(canon(md, ops[0].reg) if ops[0].type == X.X86_OP_REG else None) == 'h': fk = 'type guard (reg)'
            else: fk = 'cmp reg'
            lastflag = (len(out) - 1, fk)
        elif m in ('add', 'sub', 'and', 'or', 'xor', 'inc', 'dec', 'neg', 'shl', 'shr', 'sar', 'imul'):
            lastflag = (len(out) - 1, 'alu flags')
        elif ins.group(capstone.CS_GRP_JUMP) and m != 'jmp' and lastflag:
            fk = lastflag[1]
            if fk in ('cmp reg', 'cmp with memory', 'array length?') and m in ('ja', 'jae', 'jb', 'jbe'):
                fk = 'unsigned (bounds?)'
            out[-1] = (out[-1][0], out[-1][1], 'br:' + fk, out[-1][3])
            i0 = lastflag[0]
            if i0 < len(out) - 1 and not (out[i0][2] or '').startswith('br:'):
                out[i0] = (out[i0][0], out[i0][1], 'br:' + fk, out[i0][3])
        # ---- frame-base tracking (after classification)
        if fbreg and a == fbreg[0]:
            regs = {fbreg[1]: 0}
            continue
        if m == 'call':
            regs = {}; last_pin.clear(); reg_store_slots.clear(); MB = set(); IR = set(); PV = {}; PVsrc = {}; CA = set()
            continue
        # a null test of an offset-0 load's value: it was a reference (a computed element / field address), not a vtable
        if m == 'test' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG \
                and canon(md, ops[0].reg) == canon(md, ops[1].reg) and PV.get(canon(md, ops[0].reg)) == 'h':
            r0 = canon(md, ops[0].reg)
            i0 = PVsrc.get(r0)
            if i0 is not None and out[i0][1].startswith('heap hdr'):
                out[i0] = (out[i0][0], out[i0][1].replace('heap hdr', 'heap ref@0'), out[i0][2], out[i0][3])
            PV.pop(r0, None); PVsrc.pop(r0, None)
        # vtable / metadata provenance through register moves
        pvsrc_from = None
        if m == 'mov' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG and canon(md, ops[1].reg) in PV:
            pvset = (canon(md, ops[0].reg), PV[canon(md, ops[1].reg)]); pvsrc_from = PVsrc.get(canon(md, ops[1].reg))
            ppset = (pvset[0], PP.get(canon(md, ops[1].reg)))
        elif m in ('add', 'sub') and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_IMM and canon(md, ops[0].reg) in PV:
            pvset = (canon(md, ops[0].reg), PV[canon(md, ops[0].reg)])          # a derived pointer (slot / IMT address)
            ps, po = PP.get(pvset[0], ('?', 0)); imm = ops[1].imm if ops[0].size == 8 else ((ops[1].imm + 2**31) % 2**32) - 2**31
            ppset = (pvset[0], (ps, po + (imm if m == 'add' else -imm)))
        elif m == 'lea' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and canon(md, ops[1].mem.base) in PV and not ops[1].mem.index:
            pvset = (canon(md, ops[0].reg), PV[canon(md, ops[1].mem.base)])
            ps, po = PP.get(canon(md, ops[1].mem.base), ('?', 0)); ppset = (pvset[0], (ps, po + ops[1].mem.disp))
        for r in written:
            PV.pop(r, None); PVsrc.pop(r, None); CA.discard(r); PP.pop(r, None)
        if m == 'lea' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and (ops[1].mem.index or ops[1].mem.disp) \
                and canon(md, ops[1].mem.base) not in ('rbp', 'rsp') and canon(md, ops[1].mem.base) not in PV:
            CA.add(canon(md, ops[0].reg))
        elif m in ('mov', 'movsxd') and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG and canon(md, ops[1].reg) in CA:
            CA.add(canon(md, ops[0].reg))
        if pvset and pvset[1]:
            PV[pvset[0]] = pvset[1]
            if ppset and ppset[1]:
                PP[ppset[0]] = ppset[1]
            if pvset[1] == 'h' and cls.startswith('heap hdr'):
                PVsrc[pvset[0]] = len(out) - 1
            elif pvset[1] == 'h' and pvsrc_from is not None:
                PVsrc[pvset[0]] = pvsrc_from
        # memory-start / instance dataflow
        mdst = None; mkind = None
        if m == 'mov' and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[0].size == 8:
            mdst = canon(md, ops[0].reg)
            o1 = ops[1]
            if o1.type == X.X86_OP_MEM and not o1.mem.index and o1.mem.disp == 0x17 and canon(md, o1.mem.base) in IR:
                mkind = 'M'
            elif o1.type == X.X86_OP_MEM and canon(md, o1.mem.base) == 'rbp' and not o1.mem.index:
                mkind = 'M' if o1.mem.disp in mslots else 'I' if o1.mem.disp in islots else None
            elif o1.type == X.X86_OP_REG:
                r1 = canon(md, o1.reg); mkind = 'M' if r1 in MB else 'I' if r1 in IR else None
        if m == 'mov' and len(ops) == 2 and ops[0].type == X.X86_OP_MEM and canon(md, ops[0].mem.base) == 'rbp' and not ops[0].mem.index \
                and ops[1].type == X.X86_OP_REG:
            r1 = canon(md, ops[1].reg); d0 = ops[0].mem.disp
            mslots.discard(d0); islots.discard(d0)
            if r1 in MB and ops[1].size == 8: mslots.add(d0)
            if r1 in IR and ops[1].size == 8: islots.add(d0)
        for r in written:
            MB.discard(r); IR.discard(r)
        if mdst and mkind == 'M': MB.add(mdst)
        if mdst and mkind == 'I': IR.add(mdst)
        if ins.group(capstone.CS_GRP_JUMP) and ops and ops[0].type == X.X86_OP_IMM and ops[0].imm > a:
            msnap.setdefault(ops[0].imm, (set(MB), set(IR), dict(PV), dict(PP)))
        newv = None; dst = None
        if m in ('mov', 'movsxd') and len(ops) == 2 and ops[0].type == X.X86_OP_REG:
            dst = canon(md, ops[0].reg)
            if ops[1].type == X.X86_OP_REG and canon(md, ops[1].reg) in regs:
                newv = regs[canon(md, ops[1].reg)]
            elif ops[1].type == X.X86_OP_MEM and canon(md, ops[1].mem.base) == 'rbp' and not ops[1].mem.index and ops[1].mem.disp in slots:
                newv = slots[ops[1].mem.disp]
        elif m in ('sub', 'add') and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_IMM \
                and canon(md, ops[0].reg) in regs:
            dst = canon(md, ops[0].reg)
            newv = regs[dst] + (ops[1].imm if m == 'add' else -ops[1].imm)
        elif m == 'lea' and len(ops) == 2 and ops[0].type == X.X86_OP_REG:
            dst = canon(md, ops[0].reg); mm = ops[1].mem
            if canon(md, mm.base) in regs and not mm.index:
                newv = regs[canon(md, mm.base)] + mm.disp
        elif m == 'mov' and len(ops) == 2 and ops[0].type == X.X86_OP_MEM and canon(md, ops[0].mem.base) == 'rbp' and ops[1].type == X.X86_OP_REG:
            r = canon(md, ops[1].reg)
            if r in regs:
                slots[ops[0].mem.disp] = regs[r]
            else:
                slots.pop(ops[0].mem.disp, None)
        for r in written:
            if r != dst or newv is None:
                regs.pop(r, None)
            reg_store_slots.pop(r, None)
        if dst and newv is not None:
            regs[dst] = newv
        if ins.group(capstone.CS_GRP_JUMP) and ops and ops[0].type == X.X86_OP_IMM and ops[0].imm > a:
            snap.setdefault(ops[0].imm, dict(regs))
    return out


tot = collections.defaultdict(collections.Counter)     # class -> {ins, cyc}
pat = collections.defaultdict(collections.Counter)
shp = collections.defaultdict(collections.Counter)
byfn = collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
byfull = collections.defaultdict(lambda: collections.defaultdict(collections.Counter))
shm = collections.defaultdict(collections.Counter)
brk = collections.defaultdict(collections.Counter)
metapath = collections.defaultdict(collections.Counter)
mpfn = collections.defaultdict(collections.Counter)
caddr = collections.Counter()
grand = collections.Counter()
nruns = 0
itsv = open(args[args.index('--itsv') + 1], 'w') if '--itsv' in args else None
for rd in runs:
    c = run_counts(rd)
    t0, t1 = json.load(open(os.path.join(rd, 'window.json')))['window']
    pd = os.path.join(rd, 'perf.data')
    at = perfread.attrs(pd)
    evk = {}
    for i, x in enumerate(at):
        k = key_of(x['name'])
        if k in ('instructions', 'cycles') and x.get('precise', 0) >= 2:
            evk[i] = ('ins' if k == 'instructions' else 'cyc', x['period'])
        elif k in ('l1_miss', 'l2_miss', 'l3_miss') and x.get('precise', 0) >= 2:
            evk[i] = (k[:2], x['period'])     # PEBS: the IP is the load itself
    idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rd, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    cnt = collections.defaultdict(collections.Counter)
    recs = {}
    for s in perfread.samples(pd, t0=t0, t1=t1, want_chain=False, want_lbr=False, want_addr=False):
        ai, ip, t, stid = s[0], s[1], s[2], s[3]
        if stid != c['tid'] or ai not in evk:
            continue
        ev, per = evk[ai]
        grand[ev] += per / c['steps']
        for j in idx:
            r = j.at(ip, int(t))
            if r >= 0:
                break
        else:
            continue
        nm = j.name(r)
        if not nm.endswith('-turbofan') or (fsub and fsub not in nm):
            continue
        K = (id(j), r)
        recs.setdefault(K, (j, r))
        cnt[K][(ip - j.start[r], ev)] += per / c['steps']
    for K, cc in cnt.items():
        j, r = recs[K]
        nm = re.sub(r'-\d+-turbofan$', '', j.name(r))
        fullnm = re.sub(r'^JS:\S+ ', '', nm)
        nm = fullnm[:70]
        for a, cls, tag, txt in classify_function(j.code(r)):
            vi = cc.get((a, 'ins'), 0); vc = cc.get((a, 'cyc'), 0)
            if itsv is not None and (vi or vc or any(cc.get((a, mk), 0) for mk in ('l1', 'l2', 'l3'))):
                itsv.write(f"{nruns}\t{fullnm}\t{a:x}\t{cls}\t{tag or ''}\t{txt}\t{vi:.0f}\t{vc:.0f}\t{cc.get((a, 'l1'), 0):.0f}\t{cc.get((a, 'l2'), 0):.0f}\t{cc.get((a, 'l3'), 0):.0f}\n")
            for mk in ('l1', 'l2', 'l3'):
                vm = cc.get((a, mk), 0)
                if vm:
                    tot[cls][mk] += vm; byfull[fullnm][cls][mk] += vm
                    if cls.startswith(('runtime', 'v8', 'call')):
                        shape = re.sub(r'\b(r(?:[89]|1[0-5])[dwb]?|[re]?(?:ax|bx|cx|dx|si|di)|[abcd]l|sil|dil)\b', 'R', txt)
                        shm[cls[:9] + ' ' + shape][mk] += vm
                    if cls.startswith('const addr') and mk == 'l1':
                        mm_ = re.search(r'\+ (0x[0-9a-f]+)\]', txt)
                        if mm_:
                            caddr[int(mm_.group(1), 16)] += vm
            if not (vi or vc):
                if dump and os.environ.get('XALL'):
                    print(f"{a:6x}    -      -    {cls:30s} {tag or ''} {txt}")
                continue
            tot[cls]['ins'] += vi; tot[cls]['cyc'] += vc
            if a in APATH:
                mp = metapath[APATH[a]]; mp['ins'] += vi; mp['cyc'] += vc; mp['l1'] += cc.get((a, 'l1'), 0)
                if cls.endswith('load'): mp['ld'] += vi
                mpfn[APATH[a]][nm] += vc
            byfn[nm][cls]['ins'] += vi; byfn[nm][cls]['cyc'] += vc
            byfull[fullnm][cls]['ins'] += vi; byfull[fullnm][cls]['cyc'] += vc
            if dump:
                print(f"{a:6x} {vi / 1e3:6.1f} {vc / 1e3:6.1f}  {cls:30s} {tag or ''} {txt}")
            if cls.startswith(('runtime', 'v8: frame')):
                shape = re.sub(r'\b(r(?:[89]|1[0-2]|1[45])[dwb]?|[re]?(?:ax|bx|cx|dx|si|di)|[abcd]l|sil|dil)\b', 'R', txt)
                shp[cls[:9] + ' ' + shape]['ins'] += vi; shp[cls[:9] + ' ' + shape]['cyc'] += vc
            if tag in ('pinzero', 'pinzero-pin', 'multipin'):
                pat[tag]['ins'] += vi; pat[tag]['cyc'] += vc
            if tag and tag.startswith('br:'):
                brk[tag[3:]]['ins'] += vi; brk[tag[3:]]['cyc'] += vc
                if cls.startswith('branch'): brk[tag[3:]]['jcc'] += vi
    nruns += 1

N = nruns
if '--tsv' in args:
    with open(args[args.index('--tsv') + 1], 'w') as f:
        for nm, d in byfull.items():
            for cls, v in d.items():
                f.write(f"{nm}\t{cls}\t{v['ins'] / N:.0f}\t{v['cyc'] / N:.0f}\t{v['l1'] / N:.0f}\t{v['l2'] / N:.0f}\t{v['l3'] / N:.0f}\n")
ti = sum(v['ins'] for v in tot.values()) / N; tc = sum(v['cyc'] for v in tot.values()) / N
print(f"## {N} run(s): whole thread {grand['ins'] / N / 1e6:.2f} M instructions / {grand['cyc'] / N / 1e6:.2f} M cycles a tick; "
      f"TurboFan JIT code {ti / 1e6:.2f} / {tc / 1e6:.2f}")
print(f"  {'class':34s} {'M ins':>7s} {'%':>5s} {'M cyc':>7s} {'%':>5s}")
groups = collections.Counter()
for cls, v in sorted(tot.items(), key=lambda kv: -kv[1]['cyc']):
    print(f"  {cls:34s} {v['ins'] / N / 1e6:7.2f} {v['ins'] / N / ti * 100:5.1f} {v['cyc'] / N / 1e6:7.2f} {v['cyc'] / N / tc * 100:5.1f}")
gm = {mk: sum(v[mk] for v in tot.values()) / N for mk in ('l1', 'l2', 'l3')}
print(f"  load misses in TurboFan code, k a tick: L1 {gm['l1'] / 1e3:.1f} (thread {grand['l1'] / N / 1e3:.1f}), L2 {gm['l2'] / 1e3:.1f} (thread {grand['l2'] / N / 1e3:.1f}), L3 {gm['l3'] / 1e3:.1f} (thread {grand['l3'] / N / 1e3:.1f})")
for cls, v in sorted(tot.items(), key=lambda kv: -kv[1]['l1']):
    if v['l1'] + v['l2'] + v['l3'] > 0:
        print(f"    {cls:34s} L1 {v['l1'] / N / 1e3:7.1f} k {v['l1'] / N / max(gm['l1'], 1) * 100:5.1f}%   L2 {v['l2'] / N / 1e3:6.1f} k   L3 {v['l3'] / N / 1e3:6.2f} k")
print("  metadata accesses by path from the object header (V = the header's value, ^ = loaded through), M ins / of which loads / M cyc / L1 k a tick:")
for k, v in sorted(metapath.items(), key=lambda kv: -kv[1]['cyc'])[:40]:
    print(f"    {v['ins'] / N / 1e6:6.3f} {v['ld'] / N / 1e6:6.3f} {v['cyc'] / N / 1e6:6.3f} {v['l1'] / N / 1e3:6.1f}  {k:28s} {', '.join(f for f, _ in mpfn[k].most_common(3))[:90]}")
print("  branches by purpose (the jcc and its flag setter), M ins / M of which jcc / M cyc a tick:")
for k, v in sorted(brk.items(), key=lambda kv: -kv[1]['ins']):
    print(f"    {v['ins'] / N / 1e6:6.2f}  {v['jcc'] / N / 1e6:6.2f}  {v['cyc'] / N / 1e6:6.2f}  {k}")
print("  L1 misses by V8-plumbing shape (k a tick):")
for k, v in sorted(shm.items(), key=lambda kv: -kv[1]['l1'])[:16]:
    print(f"    {v['l1'] / N / 1e3:6.1f}  L2 {v['l2'] / N / 1e3:5.1f}  L3 {v['l3'] / N / 1e3:5.2f}  {k}")
ca = sorted(caddr.items(), key=lambda kv: -kv[1]); tca = sum(caddr.values())
lines = collections.Counter(); pages = collections.Counter()
for ad, v in ca:
    lines[ad >> 6] += v; pages[ad >> 12] += v
def cover(cnt, f):
    acc = 0
    for i, (_, v) in enumerate(sorted(cnt.items(), key=lambda kv: -kv[1])):
        acc += v
        if acc >= f * tca: return i + 1
    return len(cnt)
print(f"  constant-address L1 misses: {tca / N / 1e3:.1f} k a tick over {len(caddr)} addresses, {len(lines)} lines, {len(pages)} pages;"
      f" 50%/90% of them in {cover(lines, .5)}/{cover(lines, .9)} lines, {cover(pages, .5)}/{cover(pages, .9)} pages")
print("    top:", ", ".join(f"{ad:#x} {v / N / 1e3:.1f}k" for ad, v in ca[:12]))
print("  patterns (M ins / M cyc a tick):", ", ".join(f"{k} {v['ins'] / N / 1e6:.2f} / {v['cyc'] / N / 1e6:.2f}" for k, v in pat.items()))
print(f"\n## top functions by cycles: M cyc a tick, and the share of each in frame stores / frame loads / spills / v8 checks")
fl = sorted(byfn.items(), key=lambda kv: -sum(v['cyc'] for v in kv[1].values()))[:top]
for nm, d in fl:
    c_ = sum(v['cyc'] for v in d.values()) / N; i_ = sum(v['ins'] for v in d.values()) / N
    def sh(pref, key='ins'):
        return sum(v[key] for k, v in d.items() if k.startswith(pref)) / N / max(i_ if key == 'ins' else c_, 1) * 100
    print(f"  {c_ / 1e6:5.2f} cyc {i_ / 1e6:5.2f} ins | frame st {sh('frame: store'):4.1f}% ld {sh('frame: load'):4.1f}% "
          f"spill {sh('spill'):4.1f}% v8 {sh('v8'):4.1f}% hdr {sh('heap hdr'):4.1f}% const {sh('const addr'):4.1f}% | {nm}")

print("\n## runtime / v8-frame instruction shapes (registers as R), M ins / M cyc a tick")
for k, v in sorted(shp.items(), key=lambda kv: -kv[1]['cyc'])[:40]:
    print(f"  {v['ins'] / N / 1e6:5.2f} {v['cyc'] / N / 1e6:5.2f}  {k}")
