#!/usr/bin/env python3
"""hspurpose.py <rundir> [--incl <method-substring>] [--top N]  (parsing shared with hsdump.py; see below)

hsdump.py <rundir> <root-method-substring> [--full] [--min-ins K] [--all-roots]

A HotSpot arm captured with the j2dagent (j2d/run hs25 without --no-attr): the nmethod(s) of the root method named, with
the bench thread's PEBS samples in the window laid on them.
  1. totals a step, and by x86 class (read/hotinsn.py)
  2. by inline frame and bytecode: executed x86 instructions and cycles a step for each (innermost method, bci, bytecode)
  3. --full: the annotated disassembly (executions a step, cycles a step, the bytecode each instruction belongs to)
The parsing is j2d/hsledger.py's. Executions are instruction samples x period / steps, so +-1 instruction of skid."""
import bisect, collections, json, os, re, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401 -- every harness code dir on sys.path
import perfread  # noqa: E402
try:
    import capstone
except ImportError:
    sys.exit("capstone missing: python3 -m venv ~/.cache/wjharness-venv && ~/.cache/wjharness-venv/bin/pip install capstone, "
             "then run this with that venv's python")
from counts import run_counts
a = sys.argv[1:]
rundir = a[0]; want = ''
full = '--full' in a; allroots = '--all-roots' in a
minins = float(a[a.index('--min-ins') + 1]) if '--min-ins' in a else 0
BC = ("nop aconst_null iconst_m1 iconst_0 iconst_1 iconst_2 iconst_3 iconst_4 iconst_5 lconst_0 lconst_1 fconst_0 fconst_1 fconst_2 "
      "dconst_0 dconst_1 bipush sipush ldc ldc_w ldc2_w iload lload fload dload aload iload_0 iload_1 iload_2 iload_3 lload_0 lload_1 "
      "lload_2 lload_3 fload_0 fload_1 fload_2 fload_3 dload_0 dload_1 dload_2 dload_3 aload_0 aload_1 aload_2 aload_3 iaload laload "
      "faload daload aaload baload caload saload istore lstore fstore dstore astore istore_0 istore_1 istore_2 istore_3 lstore_0 "
      "lstore_1 lstore_2 lstore_3 fstore_0 fstore_1 fstore_2 fstore_3 dstore_0 dstore_1 dstore_2 dstore_3 astore_0 astore_1 astore_2 "
      "astore_3 iastore lastore fastore dastore aastore bastore castore sastore pop pop2 dup dup_x1 dup_x2 dup2 dup2_x1 dup2_x2 swap "
      "iadd ladd fadd dadd isub lsub fsub dsub imul lmul fmul dmul idiv ldiv fdiv ddiv irem lrem frem drem ineg lneg fneg dneg ishl "
      "lshl ishr lshr iushr lushr iand land ior lor ixor lxor iinc i2l i2f i2d l2i l2f l2d f2i f2l f2d d2i d2l d2f i2b i2c i2s lcmp "
      "fcmpl fcmpg dcmpl dcmpg ifeq ifne iflt ifge ifgt ifle if_icmpeq if_icmpne if_icmplt if_icmpge if_icmpgt if_icmple if_acmpeq "
      "if_acmpne goto jsr ret tableswitch lookupswitch ireturn lreturn freturn dreturn areturn return getstatic putstatic getfield "
      "putfield invokevirtual invokespecial invokestatic invokeinterface invokedynamic new newarray anewarray arraylength athrow "
      "checkcast instanceof monitorenter monitorexit wide multianewarray ifnull ifnonnull goto_w jsr_w").split()
def short(n):
    m = re.match(r'^L?([^;]*);?::([^(]*)', n)
    return (m.group(1).replace('/', '.') + '::' + m.group(2)) if m else n
names = {}; bcodes = {}; nms = []; cur = None
with open(os.path.join(rundir, 'j2dagent.txt'), errors='replace') as f:
    for line in f:
        c = line[:1]
        if c == 'P':
            _, pc, fr = line.split(' ', 2); cur[5].append(int(pc, 16))
            cur[6].append(tuple(tuple(int(v) for v in x.split(':')) for x in fr.strip().split(',')))
        elif c == 'C': cur[4] = bytes.fromhex(line[2:].strip())
        elif c == 'M':
            _, t, ad, sz, mid = line.split(); cur = [int(t) / 1e9, int(ad, 16), int(sz), int(mid), b'', [], [], None]; nms.append(cur)
        elif c == 'N':
            _, i, n = line.rstrip('\n').split(' ', 2); names[int(i)] = n
        elif c == 'B':
            _, i, h = line.split(); bcodes[int(i)] = bytes.fromhex(h)
        elif c == 'U':
            _, t, ad = line.split()
            for r in nms:
                if r[1] == int(ad, 16) and r[7] is None and r[0] <= int(t) / 1e9: r[7] = int(t) / 1e9
for r in nms:
    if r[5] != sorted(r[5]):
        z = sorted(zip(r[5], r[6])); r[5] = [p for p, _ in z]; r[6] = [f_ for _, f_ in z]
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
def xcls(i):
    """Intel syntax. HotSpot's frame is rsp-relative, r15 is the thread, r12 the heap base when references are compressed."""
    m, o = i.mnemonic, i.op_str
    if m == 'call': return 'call'
    if m == 'jmp': return 'jmp'
    if m[0] == 'j': return 'jcc'
    mem = '[' in o; sp = bool(re.search(r'\[(rsp|rbp)', o)); thr = '[r15' in o
    if m in ('cmp', 'test'):
        return 'cmp/test thread (poll, stack)' if thr else 'cmp/test spill' if sp else 'cmp/test mem' if mem else 'cmp/test reg'
    if m in ('mov', 'movzx', 'movsx', 'movsxd', 'movabs'):
        if not mem: return 'const' if m == 'movabs' or re.search(r', (0x)?[0-9a-f]+$', o) else 'reg move'
        if sp: return 'spill store' if '[' in o.split(',')[0] else 'spill reload'
        if thr: return 'thread load/store'
        return 'heap store' if '[' in o.split(',')[0] else 'heap load'
    if m == 'lea': return 'lea'
    if m in ('push', 'pop', 'ret', 'leave'): return 'frame push/pop/ret'
    if m.startswith('lock') or m in ('xchg', 'cmpxchg', 'xadd', 'mfence'): return 'atomic'
    if m.startswith(('v', 'cvt', 'sqrt', 'xorp', 'andp', 'ucomis', 'comis', 'adds', 'subs', 'muls', 'divs', 'pxor', 'movs', 'movap', 'movd', 'movq', 'round', 'maxs', 'mins')):
        return 'float'
    if m.startswith('nop'): return 'nop'
    return ('alu spill' if sp else 'alu mem') if mem else 'alu' 

# ---- hspurpose: every nmethod of the bench thread's window, by what each instruction is FOR.
# A C2 instruction's purpose is read from the bytecode its debug info names (-XX:+DebugNonSafepoints records) and its form:
#   a cmp/test and the jcc after it are one "branch pair", named by the bytecode (the program's own if, a null check at a
#   field / call / array bytecode, a type guard at an invoke, a type check at checkcast / instanceof, a bounds check at an
#   array bytecode, a poll, method entry); a heap load is the klass word (disp 8), or named by its bytecode.
# C2 moves and merges nodes, so read classes, not single sites.
incl = a[a.index('--incl') + 1] if '--incl' in a else None
top = int(a[a.index('--top') + 1]) if '--top' in a else 14
c0 = run_counts(rundir); tid = c0['tid']; t0, t1 = json.load(open(os.path.join(rundir, 'window.json')))['window']
data = os.path.join(rundir, 'perf.data'); at = perfread.attrs(data)
def kind_of(x):
    if x['precise'] < 2: return None
    return 'ins' if 'instructions' in x['name'] else 'cyc' if 'cycles' in x['name'] else None
akind = {i: kind_of(x) for i, x in enumerate(at)}
nms.sort(key=lambda r: r[1]); cst = [r[1] for r in nms]
hits = {}; tot = collections.Counter(); injit = collections.Counter()
for ai, ip, t, stid, chain, lbr in perfread.samples(data, tid=tid, t0=t0, t1=t1, want_chain=False, want_lbr=False):
    k = akind.get(ai)
    if not k: continue
    tot[k] += 1
    j = bisect.bisect_right(cst, ip) - 1; lo = j - 12
    while j >= 0 and j >= lo:
        r = nms[j]
        if r[1] <= ip < r[1] + r[2] and r[0] <= t / 1e9 and (r[7] is None or r[7] > t / 1e9):
            hits.setdefault(j, {'ins': collections.Counter(), 'cyc': collections.Counter()})[k][ip - r[1]] += 1; injit[k] += 1; break
        j -= 1
per = {k: c0['per_step']['instructions' if k == 'ins' else 'cycles'] / max(tot[k], 1) for k in ('ins', 'cyc')}
IFS = {'ifeq', 'ifne', 'iflt', 'ifge', 'ifgt', 'ifle', 'if_icmpeq', 'if_icmpne', 'if_icmplt', 'if_icmpge', 'if_icmpgt', 'if_icmple', 'if_acmpeq',
       'if_acmpne', 'ifnull', 'ifnonnull', 'goto', 'tableswitch', 'lookupswitch', 'lcmp', 'fcmpl', 'fcmpg', 'dcmpl', 'dcmpg', 'goto_w'}
def bcclass(b):
    if b == 'entry': return 'entry'
    if b in IFS: return 'if'
    if b.startswith('invoke'): return 'invoke'
    if b in ('getfield', 'getstatic'): return b
    if b in ('putfield', 'putstatic'): return b
    if b in ('checkcast', 'instanceof'): return 'typecheck'
    if b == 'aastore': return 'aastore'
    if b == 'arraylength': return 'arraylength'
    if len(b) == 6 and b.endswith('aload'): return 'xaload'
    if len(b) == 7 and b.endswith('astore'): return 'xastore'
    if b in ('new', 'newarray', 'anewarray', 'multianewarray'): return 'new'
    if b.endswith('return'): return 'return'
    if b.startswith('monitor'): return 'monitor'
    if b in ('idiv', 'irem', 'ldiv', 'lrem'): return 'div'
    if re.match(r'^[ilfda](load|store)(_\d)?$|^[ilfda]const|^(bi|si)push$|^ldc|^dup|^pop|^swap|^iinc$|^nop$', b): return 'local/const'
    if re.match(r'^[ilfd](add|sub|mul|neg|shl|shr|ushr|and|or|xor|div|rem)$|^[ilfd]2[ilfdbcs]$', b): return 'arith'
    return 'other'
def pair_purpose(c, bc):
    """c: the cmp/test instruction (or None: flags from an alu op), bc: the bytecode class at the jcc."""
    if c is None: return 'flags of an alu op'
    o = c.op_str; ops = [x.strip() for x in o.split(',')]
    if '[r15' in o or ops[0] == 'rsp': return 'poll / stack limit'
    zero = c.mnemonic == 'test' and len(ops) == 2 and ops[0] == ops[1]
    klass = bool(re.search(r'\[r\w+ \+ 8\]', o))
    if bc == 'entry': return 'method entry (inline-cache check, stack bang)'
    if bc == 'if': return "the program's own branch (if*, switch)"
    if bc == 'invoke': return 'call site: null check' if zero else 'call site: type guard (klass word)' if klass else 'call site: other compare'
    if bc in ('getfield', 'arraylength', 'monitor'): return 'null check (field, length, monitor)' if zero else 'field: other compare'
    if bc in ('putfield', 'putstatic', 'aastore'): return 'null check (field, length, monitor)' if zero and bc == 'putfield' else 'store: GC barrier / store check'
    if bc == 'typecheck': return 'type check: null test' if zero else 'type check: compare'
    if bc in ('xaload', 'xastore'): return 'array: null check' if zero else 'array: bounds check'
    if bc == 'new': return 'allocation (TLAB limit, init)'
    if bc == 'return': return 'poll / stack limit'
    return 'other (' + bc + ')'
def load_purpose(i, bc):
    o = i.op_str
    if re.search(r'\[r\w+ \+ 8\]', o): return 'klass word (object header)'
    if bc == 'getfield': return 'field'
    if bc == 'getstatic': return 'static'
    if bc == 'xaload': return 'array element'
    if bc == 'arraylength' or re.search(r'dword ptr \[r\w+ \+ 0x(c|10)\]$', o) and bc in ('xastore',): return 'array length'
    if bc == 'invoke': return 'at a call (vtable / itable / argument fields)'
    if bc == 'typecheck': return 'at a type check (supers, klass fields)'
    if bc == 'if': return "at the program's branch (operand loads folded there)"
    return 'other (' + bc + ')'
XI = collections.Counter(); XC = collections.Counter(); BP = collections.Counter(); BPC = collections.Counter(); BPJ = collections.Counter()
LP = collections.Counter(); LPC = collections.Counter(); SP = collections.Counter(); SPC = collections.Counter(); BCI = collections.Counter(); BCC = collections.Counter()
INN = collections.Counter(); INNC = collections.Counter(); ROOT = collections.Counter(); calls = collections.Counter(); T = collections.Counter()
for j, h in hits.items():
    r = nms[j]; code = r[4]
    offs = set(h['ins']) | set(h['cyc'])
    insns = []; off = 0
    while off < len(code):
        got = False
        for i in md.disasm(code[off:], r[1] + off):
            insns.append(i); off = i.address - r[1] + i.size; got = True
        if not got or off < len(code): off += 1
    def frames(ip):
        k = bisect.bisect_right(r[5], ip)
        return r[6][k] if k < len(r[5]) else None
    def bcname(mid, bci):
        if bci < 0: return 'entry'
        bc = bcodes.get(mid)
        return BC[bc[bci]] if bc is not None and bci < len(bc) and bc[bci] < len(BC) else '?'
    rootn = short(names.get(r[3], '?'))
    for n, i in enumerate(insns):
        o = i.address - r[1]
        if o not in offs: continue
        e = h['ins'].get(o, 0) * per['ins']; cy = h['cyc'].get(o, 0) * per['cyc']
        fr = frames(i.address)
        if incl is not None and not (fr and any(incl in short(names.get(m, '?')) for m, _ in fr)): continue
        T['ins'] += e; T['cyc'] += cy
        x = xcls(i); XI[x] += e; XC[x] += cy
        b = bcclass(bcname(*fr[0])) if fr else 'stub section'
        BCI[b] += e; BCC[b] += cy
        inn = short(names.get(fr[0][0], '?')) if fr else rootn + ' (stubs)'
        INN[inn] += e; INNC[inn] += cy; ROOT[rootn] += e
        if x == 'call': calls[b] += e
        if x.startswith('cmp/test') and n + 1 < len(insns) and insns[n + 1].mnemonic[0] == 'j' and insns[n + 1].mnemonic != 'jmp':
            p = pair_purpose(i, b); BP[p] += e; BPC[p] += cy
        elif x == 'jcc':
            pv = insns[n - 1] if n else None
            p = pair_purpose(pv if pv is not None and pv.mnemonic in ('cmp', 'test') else None, b); BP[p] += e; BPC[p] += cy; BPJ[p] += e
        elif x == 'heap load' or (x in ('alu mem', 'cmp/test mem', 'float') and '[' in i.op_str and not re.search(r'\[(rsp|rbp|rip)', i.op_str)):
            p = load_purpose(i, b) + ('' if x == 'heap load' else ' [as an operand]'); LP[p] += e; LPC[p] += cy
        elif x == 'heap store':
            p = {'putfield': 'field', 'putstatic': 'static', 'xastore': 'array element', 'aastore': 'array element', 'new': 'allocation (header, zeroing)'}.get(b, 'other (' + b + ')')
            SP[p] += e; SPC[p] += cy
M = 1e6
print(f"## {rundir}: thread {c0['per_step']['instructions'] / M:.2f} M instructions / {c0['per_step']['cycles'] / M:.2f} M cycles a step; in nmethods {injit['ins'] * per['ins'] / M:.2f} / {injit['cyc'] * per['cyc'] / M:.2f}"
      + (f"; with {incl!r} on the inline stack {T['ins'] / M:.3f} / {T['cyc'] / M:.3f}" if incl else ''))
def table(title, I, C, extra=None, n=40):
    print(title)
    for k, v in I.most_common(n):
        if v / M < 0.0005 * max(1, T['ins'] / M): continue
        print(f"  {v / M:9.3f} ({C[k] / M:8.3f})  {100 * v / max(T['ins'], 1):5.1f}%  " + (f"jcc {extra[k] / M:7.3f}  " if extra is not None else '') + k)
table("x86 class, M instructions (M cycles) a step:", XI, XC)
table("branch pairs (a jcc and the cmp/test before it) by purpose:", BP, BPC, BPJ)
table("heap loads by purpose:", LP, LPC)
table("heap stores by purpose:", SP, SPC)
table("by bytecode class:", BCI, BCC)
print(f"executed call instructions: {sum(calls.values()) / 1e3:.1f} k a step (" + ", ".join(f"{k} {v / 1e3:.1f}" for k, v in calls.most_common(5)) + ")")
table("by innermost method:", INN, INNC, n=top)
if incl:
    print("roots holding it, M instructions: " + ", ".join(f"{k.split('.')[-1]} {v / M:.3f}" for k, v in ROOT.most_common(8)))
