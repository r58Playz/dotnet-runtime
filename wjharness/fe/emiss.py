#!/usr/bin/env python3
"""fe/emiss.py <rundir> [<rundir> ...] [--top N] [--json] -- where an x86 run's load misses land, by DATA REGION and by the
x86 MEMORY OPERAND of the load that missed (j2d/run --events EM: Gracemont PEBS with data addresses; findings M93).

Per run: the bench thread (j2d/counts.py's pick) inside window.json's window; every sample of an event whose name has
`l1_miss`, `l2_miss` or `all_loads`, scaled to events a step (samples x period / steps). For each sample:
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
Prints, per event: region x form totals a step; then for the L1D event the top functions and, for `const`, how many
distinct 64-byte lines hold the samples (the packing question: few lines = a dense-arena lever) and the top lines."""
import bisect, collections, glob, json, os, sys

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
EVKEYS = (('l1_miss', 'L1D miss'), ('l2_miss', 'L2 miss'), ('all_loads', 'loads'))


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


def analyse(rundir, top):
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
    at = perfread.attrs(os.path.join(rundir, 'perf.data'))
    evk = {}
    for i, x in enumerate(at):
        for k, nm in EVKEYS:
            if k in x['name']:
                evk[i] = (nm, x['period'])
    tot = {nm: collections.Counter() for _, nm in EVKEYS}
    fn = {nm: collections.Counter() for _, nm in EVKEYS}
    lines = collections.Counter(); insns = collections.Counter(); in_lm = collections.Counter(); nsamp = collections.Counter()
    for ai, ip, t, stid, _ch, _lbr, (ad, _ds) in perfread.samples(os.path.join(rundir, 'perf.data'), t0=t0, t1=t1,
                                                                   want_chain=False, want_lbr=False, want_addr=True):
        if stid != tid or ai not in evk:
            continue
        nm, per = evk[ai]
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
        if nm == 'L1D miss':
            insns[(f, txt)] += v
            if f == 'const':
                lines[ad >> 6] += v
    return dict(rundir=rundir, arm=w.get('arm'), steps=steps, tot=tot, fn=fn, lines=lines, insns=insns, in_lm=in_lm,
                nsamp=nsamp, lm=(R.base, R.lm_hi), sp_init=R.sp_init)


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
    nm = 'L1D miss'
    s = sum(a['tot'][nm].values()) or 1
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


def main():
    args = sys.argv[1:]
    top = int(args[args.index('--top') + 1]) if '--top' in args else 20
    js = '--json' in args
    dirs = [x for i, x in enumerate(args) if not x.startswith('--') and not (i and args[i - 1] == '--top')]
    for d in dirs:
        a = analyse(d, top)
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
