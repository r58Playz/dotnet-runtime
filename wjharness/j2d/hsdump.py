#!/usr/bin/env python3
"""hsdump.py <rundir> <root-method-substring> [--full] [--min-ins K] [--all-roots]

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
rundir, want = a[0], a[1]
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
cand = [r for r in nms if want in short(names.get(r[3], '?'))]
if not cand: sys.exit(f"no nmethod whose root matches {want!r}")
c0 = run_counts(rundir); tid = c0['tid']; t0, t1 = json.load(open(os.path.join(rundir, 'window.json')))['window']
data = os.path.join(rundir, 'perf.data'); at = perfread.attrs(data)
def kind_of(x):
    if x['precise'] < 2: return None
    return 'ins' if 'instructions' in x['name'] else 'cyc' if 'cycles' in x['name'] else None
akind = {i: kind_of(x) for i, x in enumerate(at)}
cand.sort(key=lambda r: r[1]); cst = [r[1] for r in cand]
hits = {id(r): {'ins': collections.Counter(), 'cyc': collections.Counter()} for r in cand}
tot = collections.Counter()
for ai, ip, t, stid, chain, lbr in perfread.samples(data, tid=tid, t0=t0, t1=t1, want_chain=False, want_lbr=False):
    k = akind.get(ai)
    if not k: continue
    tot[k] += 1
    j = bisect.bisect_right(cst, ip) - 1
    while j >= 0 and j >= bisect.bisect_right(cst, ip) - 8:
        r = cand[j]
        if r[1] <= ip < r[1] + r[2] and r[0] <= t / 1e9 and (r[7] is None or r[7] > t / 1e9):
            hits[id(r)][k][ip - r[1]] += 1; break
        j -= 1
per = {k: c0['per_step']['instructions' if k == 'ins' else 'cycles'] / max(tot[k], 1) for k in ('ins', 'cyc')}
cand.sort(key=lambda r: -sum(hits[id(r)]['ins'].values()))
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
for r in (cand if allroots else cand[:1]):
    h = hits[id(r)]; ni = sum(h['ins'].values()) * per['ins']; nc = sum(h['cyc'].values()) * per['cyc']
    if not ni: continue
    root = short(names.get(r[3], '?'))
    print(f"== {root}: nmethod at {r[1]:#x}, {r[2]} B of code, loaded +{r[0]:.0f}s; in the window {ni / 1e3:.1f} k instructions / {nc / 1e3:.1f} k cycles a step")
    insns = []; off = 0; code = r[4]
    while off < len(code):
        got = False
        for i in md.disasm(code[off:], r[1] + off):
            insns.append(i); off = i.address - r[1] + i.size; got = True
        if not got or off < len(code): off += 1
    def frame(ip):
        k = bisect.bisect_right(r[5], ip)
        if k >= len(r[5]): return None
        return r[6][k]
    def bcname(mid, bci):
        if bci < 0: return 'entry'
        bc = bcodes.get(mid)
        return BC[bc[bci]] if bc is not None and bci < len(bc) and bc[bci] < len(BC) else '?'
    cls = collections.Counter(); clsc = collections.Counter(); bysite = collections.Counter(); bysitec = collections.Counter()
    bym = collections.Counter(); bymc = collections.Counter(); depth = {}
    for i in insns:
        o = i.address - r[1]; e = h['ins'].get(o, 0) * per['ins']; cy = h['cyc'].get(o, 0) * per['cyc']
        if not e and not cy: continue
        x = xcls(i); cls[x] += e; clsc[x] += cy
        fr = frame(i.address)
        if fr is None: key = ('(stub section)', '', '')
        else:
            mid, bci = fr[0]; key = (short(names.get(mid, '?')), bci, bcname(mid, bci)); depth[key[0]] = len(fr)
        bysite[key] += e; bysitec[key] += cy; bym[key[0]] += e; bymc[key[0]] += cy
    print("  by x86 class, k instructions (k cycles) a step: " + ", ".join(f"{x} {v / 1e3:.1f} ({clsc[x] / 1e3:.1f})" for x, v in cls.most_common(14)))
    print("  by inline frame (innermost method; depth = frames at that pc), k instructions (k cycles) a step:")
    for m, v in bym.most_common(30):
        print(f"    {v / 1e3:8.1f} ({bymc[m] / 1e3:7.1f})  d{depth.get(m, 0)}  {m}")
        sites = sorted(((k, e) for k, e in bysite.items() if k[0] == m), key=lambda z: -z[1])
        for k, e in sites[:10]:
            if e / 1e3 >= max(minins, 0.02 * v / 1e3):
                print(f"        {e / 1e3:8.1f} ({bysitec[k] / 1e3:7.1f})    bci {k[1]:>4} {k[2]}")
    if full:
        print("  disassembly (k executions a step | k cycles a step | bytecode):")
        for i in insns:
            o = i.address - r[1]; e = h['ins'].get(o, 0) * per['ins'] / 1e3; cy = h['cyc'].get(o, 0) * per['cyc'] / 1e3
            fr = frame(i.address); lab = ''
            if fr is not None:
                mid, bci = fr[0]; lab = f"{short(names.get(mid, '?')).split('.')[-1]}@{bci} {bcname(mid, bci)}" + (f" <{len(fr)}>" if len(fr) > 1 else '')
            if e >= minins or cy >= minins or '--everything' in a:
                print(f"    {o:6x}  {e:8.1f} {cy:8.1f}  {i.mnemonic:8s} {i.op_str:42s} ; {lab}")
