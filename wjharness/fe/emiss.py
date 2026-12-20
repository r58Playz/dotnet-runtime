#!/usr/bin/env python3
"""fe/emiss.py <rundir> [<rundir> ...] [--top N] [--event l1_miss|l2_miss|all_loads|stlb_miss] [--json] [--consumers] -- where an x86 run's load misses land, by DATA REGION and by the
x86 MEMORY OPERAND of the load that missed (j2d/run --events EM: Gracemont PEBS with data addresses; findings M93).

Per run: the bench thread (j2d/counts.py's pick) inside window.json's window; every sample of an event whose name has
`l1_miss`, `l2_miss`, `all_loads` or `stlb_miss` (--events EW: a load that missed the STLB, i.e. a page walk), scaled to events a step (samples x period / steps). For each sample:
  region  j2d/addrregion.py's name of the data address (wasm:static / wasm:sstack / wasm:heap, v8 = trusted space:
          instance data and dispatch tables, v8-sandbox, v8-code, v8-ptrtable, native-stack, ...). Linear memory is
          the rw [anon:v8-sandbox] mapping nearest phases.json's heapMb, else the largest: name it right before trusting
          wasm:* (the `in_lm` check line prints the share of samples that land in it). TeaVM's arm has no
          dotnet.native.wasm, so it reads no wasm:static.
  form    the sampled instruction's memory operand (capstone, decoded from the jitdump's code bytes):
            const     [base + disp] with no index register, inside linear memory: an i32.const address (static
                      fields, CHA words, class-init words, counters)
            hdr       [base + index] with disp 0: a word at the start of what the index points to (object headers)
            field     [base + index + disp], 0 < disp < 4096 (an object field, a vtable slot near the start)
            neg       disp < 0 (vtable-relative class records, ...)
            far       disp >= 4096 (a table entry at a baked offset: PIC entries at site * ways * stride, ...)
            inst:mem  [rsi + 0x17]: the function's instance's memory start (rsi holds the instance in V8's wasm calls), read at
                      entry by every function that touches memory: misses when that instance's line is cold
            inst:other [rsi + disp], any other instance field (globals, tables, ...)
            cpt       an address in the code pointer table (call_indirect targets)
            reg       anything else outside linear memory (dispatch tables, the native stack, V8 objects)
            nomem     the sampled instruction has no memory operand (skid: a PEBS IP should not show this)
  fn      the jitdump record's name, or `native` outside every record (V8 builtins / chromium, unsymbolised)
With the run's game.log holding MONO_WASM_JIT_ADDRMAP=1's `WJ_AM` lines (every runtime vtable's allocation and static block,
every CHA word; findings M84), each linear-memory miss also gets an OWNER: vt (inside a vtable's allocation: IMT, class
record, slots), static, cha, or obj (anything else: SGen objects and the rest of malloc), printed per form for the L1D event.
--consumers (findings M95, lever E9): for the --event samples whose form is `hdr` (an object's first word, its vtable),
what the code does with the loaded value: the first later instruction that reads the load's register (one register copy
followed), classified as `cmp-imm` (an exact-vtable guard against a baked vtable), `cmp` (against a register / memory),
`deref+D` (a load through it at displacement D: the vtable's klass, a slot, the IMT: dispatch or a type check), `call`,
`test`, or `other`; printed with the top consumer instructions.
Prints, per event: region x form totals a step; then for the --event one (default the L1D miss) the top functions and, for `const`, how many
distinct 64-byte lines hold the samples (the packing question: few lines = a dense-arena lever) and the top lines."""
import bisect, collections, glob, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
import perfread
from jitindex import JitIndex
from counts import run_counts
import addrregion

try:
    import capstone
except ImportError:
    sys.exit("capstone missing: python3 -m venv ~/.cache/wjharness-venv && ~/.cache/wjharness-venv/bin/pip install capstone, "
             "then run this with that venv's python")

MD = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
MD.detail = True
EVKEYS = (('l1_miss', 'L1D miss'), ('l2_miss', 'L2 miss'), ('l3_miss', 'L3 miss'), ('all_loads', 'loads'), ('stlb_miss', 'STLB miss'))


class Dumps:
    def __init__(self, rundir):
        self.idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rundir, 'jit*.dump')), key=os.path.getsize, reverse=True)]
        self.cache = {}

    def at(self, ip, t):
        for j in self.idx:
            r = j.at(ip, t)
            if r >= 0:
                return j, r
        return None, -1

    def consumer(self, j, r, ip):
        """What the code does with the value the instruction at ip loads: (kind, text) of the first later instruction,
        within 12, that reads its destination register (one register-to-register copy followed)."""
        k = ('c', id(j), j.start[r], ip)
        v = self.cache.get(k)
        if v is not None:
            return v
        code = j.code(r); off = ip - j.start[r]
        ins = list(MD.disasm(code[off:off + 96], ip, 14))
        v = ('?', '?')
        if ins and ins[0].operands and ins[0].operands[0].type == capstone.x86.X86_OP_REG:
            want = {fam(ins[0].reg_name(ins[0].operands[0].reg))}
            for i in ins[1:]:
                rd, wr = i.regs_access()
                reads = {fam(i.reg_name(x)) for x in rd}
                if not (want & reads):
                    if want & {fam(i.reg_name(x)) for x in wr}:
                        break   # the register is overwritten before any use
                    continue
                kind = classify(i, want)
                if kind == 'copy' and len(want) < 3:
                    want = want | {fam(i.reg_name(i.operands[0].reg))}
                    continue
                v = (kind, f'{i.mnemonic} {i.op_str}')
                break
        self.cache[k] = v
        return v

    def insn(self, j, r, ip):
        """(mnemonic + operands text, mem operand (base, index, disp) or None)"""
        k = (id(j), j.start[r], ip)
        v = self.cache.get(k)
        if v is None:
            code = j.code(r)
            off = ip - j.start[r]
            v = ('?', None)
            for i in MD.disasm(code[off:off + 16], ip, 1):
                mem = None
                for o in i.operands:
                    if o.type == capstone.x86.X86_OP_MEM:
                        mem = (o.mem.base, o.mem.index, o.mem.disp)
                v = (f'{i.mnemonic} {i.op_str}', mem)
            self.cache[k] = v
        return v


RSI = capstone.x86.X86_REG_RSI


def fam(name):
    """x86 register family: eax/ax/al -> rax, r11d/r11w/r11b -> r11"""
    n = (name or '').lower()
    m = re.match(r'^(r\d+)[dwb]?$', n)
    if m:
        return m.group(1)
    base = {'eax': 'rax', 'ax': 'rax', 'al': 'rax', 'ebx': 'rbx', 'bx': 'rbx', 'bl': 'rbx', 'ecx': 'rcx', 'cx': 'rcx',
            'cl': 'rcx', 'edx': 'rdx', 'dx': 'rdx', 'dl': 'rdx', 'esi': 'rsi', 'si': 'rsi', 'sil': 'rsi', 'edi': 'rdi',
            'di': 'rdi', 'dil': 'rdi', 'ebp': 'rbp', 'bp': 'rbp', 'esp': 'rsp'}
    return base.get(n, n)


def classify(i, want):
    """the kind of use instruction i makes of a register in `want` (a loaded vtable word)"""
    mn = i.mnemonic
    for o in i.operands:
        if o.type == capstone.x86.X86_OP_MEM and (fam(i.reg_name(o.mem.index)) in want or fam(i.reg_name(o.mem.base)) in want):
            return f'deref+{o.mem.disp:#x}'
    if mn.startswith('cmp'):
        return 'cmp-imm' if any(o.type == capstone.x86.X86_OP_IMM for o in i.operands) else 'cmp'
    if mn.startswith('call'):
        return 'call'
    if mn.startswith('test'):
        return 'test'
    if mn == 'mov' and len(i.operands) == 2 and i.operands[0].type == capstone.x86.X86_OP_REG and i.operands[1].type == capstone.x86.X86_OP_REG:
        return 'copy'
    return 'other:' + mn


class AddrMap:
    def __init__(self, gamelog):
        iv = []; self.cha = set()
        for l in open(gamelog, errors='replace'):
            i = l.find('WJ_AM ')
            if i < 0:
                continue
            p = l[i:].split()
            try:
                if p[1] == 'vt':
                    al, asz = p[4].split('+'); dt, dsz = p[6].split('+')
                    iv.append((int(al, 16), int(al, 16) + int(asz), 'vt'))
                    if int(dsz) and dt not in ('(nil)', '0x0'):
                        iv.append((int(dt, 16), int(dt, 16) + int(dsz), 'static'))
                elif p[1] == 'cha':
                    self.cha.add(int(p[2], 16))
            except (ValueError, IndexError):
                continue
        iv.sort()
        self.iv = iv; self.starts = [x[0] for x in iv]; self.n = len(iv)

    def owner(self, off):
        if off in self.cha:
            return 'cha'
        j = bisect.bisect_right(self.starts, off) - 1
        while j >= 0 and off - self.starts[j] < (1 << 20):
            lo, hi, k = self.iv[j]
            if lo <= off < hi:
                return k
            j -= 1
        return 'obj'


def form_of(region, mem):
    if mem is None:
        return 'nomem'
    base, index, disp = mem
    if not region.startswith('wasm'):
        # V8's wasm calling convention keeps the instance (WasmTrustedInstanceData, tagged) in rsi: +0x17 is the memory
        # start, the field every function needing memory reads at entry; other rsi offsets are the instance's other fields
        if base == RSI and not index:
            return 'inst:mem' if disp == 0x17 else 'inst:other'
        if region == 'v8-ptrtable':
            return 'cpt'
        return 'reg'
    if not index or not base:
        return 'const'
    if disp == 0:
        return 'hdr'
    if disp < 0:
        return 'neg'
    return 'field' if disp < 4096 else 'far'


def analyse(rundir, top, focus='L1D miss', consumers=False):
    c = run_counts(rundir)
    if not c['ok']:
        return None
    w = json.load(open(os.path.join(rundir, 'window.json')))
    t0, t1 = w['window']
    tid, steps = c['tid'], c['steps']
    R = addrregion.Regions(rundir)
    if 'ours' not in str(w.get('arm', '')):
        R.sp_init = None
    D = Dumps(rundir)
    gl = os.path.join(rundir, 'game.log')
    AM = AddrMap(gl) if os.path.exists(gl) else None
    if AM is not None and AM.n == 0:
        AM = None
    owners = collections.Counter(); evk_per = {}
    at = perfread.attrs(os.path.join(rundir, 'perf.data'))
    evk = {}
    for i, x in enumerate(at):
        for k, nm in EVKEYS:
            if k in x['name']:
                evk[i] = (nm, x['period'])
    tot = {nm: collections.Counter() for _, nm in EVKEYS}
    fn = {nm: collections.Counter() for _, nm in EVKEYS}
    lines = collections.Counter(); alines = collections.Counter(); insns = collections.Counter(); in_lm = collections.Counter(); nsamp = collections.Counter()
    pages = collections.defaultdict(collections.Counter)   # the focus event by region, then 4 KB page
    ckind = collections.Counter(); ctext = collections.Counter(); cfn = collections.defaultdict(collections.Counter)
    for ai, ip, t, stid, _ch, _lbr, (ad, _ds) in perfread.samples(os.path.join(rundir, 'perf.data'), t0=t0, t1=t1,
                                                                   want_chain=False, want_lbr=False, want_addr=True):
        if stid != tid or ai not in evk:
            continue
        nm, per = evk[ai]
        evk_per[nm] = per
        nsamp[nm] += 1
        region = R.name(ad) if ad else 'noaddr'
        j, r = D.at(ip, int(t))
        if r < 0:
            name, txt, mem = 'native', '?', None
        else:
            name = j.name(r)
            txt, mem = D.insn(j, r, ip)
        f = form_of(region, mem)
        v = per / steps
        tot[nm][(region, f)] += v
        fn[nm][name] += v
        in_lm[nm] += region.startswith('wasm')
        if nm == focus:
            insns[(f, txt)] += v
            if ad:
                pages[region][ad >> 12] += v
            if AM is not None and region.startswith('wasm'):
                owners[(f, AM.owner(ad - R.base))] += v
            if f == 'const':
                lines[ad >> 6] += v
            if ad:
                alines[ad >> 6] += 1
            if consumers and f == 'hdr' and r >= 0:
                kind, ctxt = D.consumer(j, r, ip)
                kk = kind if not kind.startswith('deref') else ('deref+0 (klass)' if kind == 'deref+0x0' else kind)
                ckind[kk] += v; ctext[(kk, re.sub(r'0x[0-9a-f]{5,}', 'IMM', ctxt))] += v; cfn[kk][name] += v
    return dict(rundir=rundir, arm=w.get('arm'), steps=steps, tot=tot, fn=fn, lines=lines, alines=alines, per=evk_per.get(focus), insns=insns, in_lm=in_lm, pages=pages,
                nsamp=nsamp, lm=(R.base, R.lm_hi), sp_init=R.sp_init, owners=owners, focus=focus,
                am=AM.n if AM else 0, ckind=ckind, ctext=ctext, cfn=cfn)


def show(a, top):
    print(f"== {a['rundir']} ({a['arm']}) linear memory {a['lm'][0]:#x}-{a['lm'][1]:#x}, sp_init {a['sp_init']}")
    for _, nm in EVKEYS:
        t = a['tot'][nm]
        s = sum(t.values())
        if not s:
            continue
        print(f"  {nm}: {s/1e3:.1f} k a step ({a['nsamp'][nm]} samples; in linear memory {a['in_lm'][nm] / max(1, a['nsamp'][nm]):.0%})")
        byf = collections.Counter(); byr = collections.Counter()
        for (rg, f), v in t.items():
            byf[f] += v; byr[rg] += v
        print("    by form:   " + "  ".join(f"{f} {v/1e3:.1f}k ({v/s:.0%})" for f, v in byf.most_common()))
        print("    by region: " + "  ".join(f"{rg} {v/1e3:.1f}k ({v/s:.0%})" for rg, v in byr.most_common(8)))
    nm = a['focus']
    s = sum(a['tot'][nm].values()) or 1
    if a['owners']:
        print(f"  {nm} owners in linear memory (WJ_AM map, {a['am']} intervals), per form:")
        forms = collections.defaultdict(collections.Counter)
        for (f, o), v in a['owners'].items():
            forms[f][o] += v
        for f, c in sorted(forms.items(), key=lambda kv: -sum(kv[1].values())):
            t = sum(c.values())
            print(f"    {f:6s} {t/1e3:7.1f}k: " + "  ".join(f"{o} {v/1e3:.1f}k ({v/t:.0%})" for o, v in c.most_common()))
    pg = a.get('pages') or {}
    if pg:
        print(f"  {nm} by region over distinct 4 KB pages (sampled; pages holding 50 / 90%):")
        for rg, c in sorted(pg.items(), key=lambda kv: -sum(kv[1].values()))[:8]:
            t = sum(c.values()); srt = sorted(c.values(), reverse=True); acc = 0; cov = {}
            for i, v in enumerate(srt):
                acc += v
                for q in (0.5, 0.9):
                    if q not in cov and acc >= q * t:
                        cov[q] = i + 1
            print(f"    {rg:14s} {t/1e3:8.1f}k on {len(c):6d} pages: {cov.get(0.5)} / {cov.get(0.9)}")
    al = a.get('alines') or {}
    if al:
        # samples per distinct 64 B line. At period P, a line this event fetches every step is sampled ~steps / P times
        # in the window; a line it fetches once, with probability 1 / P. Many lines with one sample: cold data touched
        # rarely; lines with many: data the code reuses every step and the cache does not keep.
        hist = collections.Counter()
        for n in al.values():
            hist['1' if n == 1 else '2-3' if n < 4 else '4-15' if n < 16 else '16+'] += n
        ns = sum(al.values())
        exp = a['steps'] / a['per'] if a.get('per') else 0
        print(f"  {nm} samples by how often their 64 B line was sampled ({ns} samples on {len(al)} lines; a line fetched "
              f"every step would be sampled ~{exp:.0f} times): " + "  ".join(f"{k}x {hist[k]/ns:.0%}" for k in ('1', '2-3', '4-15', '16+')))
    print(f"  {nm} top functions:")
    for f, v in a['fn'][nm].most_common(top):
        print(f"    {v/1e3:8.1f}k {v/s:5.1%}  {f[:110]}")
    cl = a['lines']; cs = sum(cl.values())
    if cs:
        srt = sorted(cl.values(), reverse=True)
        acc = 0; cover = {}
        for i, v in enumerate(srt):
            acc += v
            for q in (0.5, 0.8, 0.9):
                if q not in cover and acc >= q * cs:
                    cover[q] = i + 1
        print(f"  const L1D misses {cs/1e3:.1f}k a step on {len(cl)} distinct lines; lines holding 50/80/90%: "
              f"{cover.get(0.5)}/{cover.get(0.8)}/{cover.get(0.9)}")
        lo = a['lm'][0]
        print("    top lines (linear-memory offset): " + "  ".join(f"{(ln << 6) - lo:#x} {v/1e3:.1f}k" for ln, v in cl.most_common(12)))
    print(f"  {nm} top instructions:")
    for (f, txt), v in a['insns'].most_common(top):
        print(f"    {v/1e3:8.1f}k {v/s:5.1%}  {f:6s} {txt}")
    ck = a.get('ckind')
    if ck:
        t = sum(ck.values())
        print(f"  hdr {nm}es by what consumes the loaded word ({t/1e3:.1f}k a step):")
        for k, v in ck.most_common(12):
            fns = ", ".join(f"{fn.split(' ', 1)[-1][:48]} {fv/1e3:.1f}k" for fn, fv in a['cfn'][k].most_common(3))
            print(f"    {v/1e3:8.1f}k {v/t:5.1%}  {k:18s} {fns}")
        print("    top consumer instructions:")
        for (k, txt), v in a['ctext'].most_common(top):
            print(f"      {v/1e3:8.1f}k  {k:18s} {txt}")


def main():
    args = sys.argv[1:]
    top = int(args[args.index('--top') + 1]) if '--top' in args else 20
    ev = args[args.index('--event') + 1] if '--event' in args else 'l1_miss'
    focus = dict(EVKEYS).get(ev, ev)
    js = '--json' in args
    dirs = [x for i, x in enumerate(args) if not x.startswith('--') and not (i and args[i - 1] in ('--top', '--event'))]
    for d in dirs:
        a = analyse(d, top, focus, consumers='--consumers' in args)
        if a is None:
            print(f'{d}: not ok'); continue
        show(a, top)
        if js:
            out = {k: v for k, v in a.items() if k in ('rundir', 'arm', 'steps', 'lm', 'sp_init')}
            out['tot'] = {nm: {f'{r}|{f}': v for (r, f), v in t.items()} for nm, t in a['tot'].items()}
            out['fn'] = {nm: dict(c.most_common(200)) for nm, c in a['fn'].items()}
            json.dump(out, open(os.path.join(d, 'emiss.json'), 'w'), indent=1)


if __name__ == '__main__':
    main()
