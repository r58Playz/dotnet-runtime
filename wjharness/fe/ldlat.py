#!/usr/bin/env python3
"""fe/ldlat.py <rundir> [<rundir> ...] [--top N] [--json] -- where an x86 run's SLOW loads come from: PEBS load latency
(j2d/run --events LL: cpu_core mem-loads with ldlat=30 behind mem-loads-aux, -d -W, a jitdump), on the P-cores.

Every sample is one retired load that took >= 30 cycles from dispatch to data, with its linear address, its latency,
its data source and its IP. Scaled to a step (samples x period / steps), each table gives two numbers:
  loads  such loads a step
  cyc    the sum of their latencies a step (latency cycles, NOT stall cycles: overlapping misses each count in full, so
         cyc / the run's l1d_miss_stall_cycles is the overlap the core found; compare arms on both)
and a mean latency. Golden Cove's PEBS weight holds two latencies (PERF_SAMPLE_WEIGHT_STRUCT): var2 (`ins_lat` in perf
script), the load's whole latency from dispatch to completion, which the ldlat threshold is compared against, and var1
(`weight`), the cache access part. `cyc` sums var2; `cache` is var1's mean, so the difference is time the load waited
for something other than the cache that served it (a page walk, an in-flight line, a blocked address, a lock;
2026-12-19: L1 hits with var1 5 and var2 32-99 pass ldlat=30). Cuts:
  level  where the data came from (PERF_MEM_LVLNUM, else PERF_MEM_LVL): L1, LFB (a line already in flight), L2, L3 by
         snoop (none / hit / hitm: modified in another core / fwd), RAM; and whether the load's address missed the STLB
         (a page walk); `block` the load's PERF_MEM_BLK (data: store forwarding failed; addr: an address conflict
         with an older store, e.g. 4K aliasing) and PERF_MEM_LOCK (a locked access)
  region j2d/addrregion.py's name of the data address (wasm:heap / wasm:static / wasm:sstack, v8 trusted data, ...),
         as fe/emiss.py; and its x86 operand FORM (emiss.form_of: field, hdr, const, far, neg, inst:mem, cpt, reg)
  owner  with MONO_WASM_JIT_ADDRMAP=1's WJ_AM lines in game.log (ours): vt / static / cha / obj, per form
  fn     the jitdump record; then the top instructions
  lines  how concentrated the RAM-served loads are: distinct 64-byte lines and 4 KB pages, and the share the hottest
         1,000 / 10,000 lines hold (a few hot lines = a placement lever; a flat tail = footprint)
With two runs of different arms, `--vs` prints the level and form tables side by side (first arm minus second), and
`--join` the latency by Java method (ours' and TeaVM's jitdump names keyed as runs/2026-12-14-clrjoin/tvjoin.py does).
`--fn <name substring> [--rank N]` prints instead the most-sampled matching function's live x86 (its jitdump record), each
instruction with its slow loads a step, their latency cycles and the levels that served them.
Read j2d/counts.py's `throttled` for the run first: a throttled ldlat event undercounts."""
import collections, json, os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401
import perfread
import addrregion
from counts import run_counts
import emiss

# PERF_MEM_* (include/uapi/linux/perf_event.h)
LVL = [(0x08, 'L1'), (0x10, 'LFB'), (0x20, 'L2'), (0x40, 'L3'), (0x80, 'RAM'), (0x100, 'RAM-rem'), (0x400, 'cache-rem'),
       (0x1000, 'IO'), (0x2000, 'UC')]
LVLNUM = {1: 'L1', 2: 'L2', 3: 'L3', 4: 'L4', 0xb: 'any-cache', 0xc: 'LFB', 0xd: 'RAM', 0xe: 'PMEM'}


def level(ds):
    lvl = (ds >> 5) & 0x3fff
    num = (ds >> 33) & 0xf
    name = LVLNUM.get(num)
    if name is None:
        name = next((n for b, n in LVL if lvl & b), 'NA')
    if name == 'L3':
        snp = (ds >> 19) & 0x1f
        snpx = (ds >> 38) & 0x3
        if snp & 0x10:
            name = 'L3 hitm'
        elif snpx & 0x1:
            name = 'L3 fwd'
        elif snp & 0x4:
            name = 'L3 snoop-hit'
        else:
            name = 'L3'
    return name


def block(ds):
    blk = (ds >> 40) & 0x7
    lck = (ds >> 24) & 0x3
    k = 'data' if blk & 0x2 else 'addr' if blk & 0x4 else '-'
    return k + ('+lock' if lck & 0x2 else '')


def walked(ds):
    tlb = (ds >> 26) & 0x7f
    return bool(tlb & 0x20) or (bool(tlb & 0x4) and not tlb & 0x2)


def analyse(rundir):
    c = run_counts(rundir)
    if not c['ok']:
        return None
    w = json.load(open(os.path.join(rundir, 'window.json')))
    t0, t1 = w['window']
    tid, steps = c['tid'], c['steps']
    R = addrregion.Regions(rundir)
    arm = str(w.get('arm', ''))
    if 'ours' not in arm:
        R.sp_init = None
    D = emiss.Dumps(rundir)
    gl = os.path.join(rundir, 'game.log')
    AM = emiss.AddrMap(gl) if os.path.exists(gl) else None
    if AM is not None and AM.n == 0:
        AM = None
    at = perfread.attrs(os.path.join(rundir, 'perf.data'))
    ev = {i: x['period'] for i, x in enumerate(at) if 'ldlat' in x['name'] and 'aux' not in x['name']}
    if not ev:
        sys.exit(f"{rundir}: no ldlat event (run it with j2d/run --events LL)")
    K = lambda: collections.Counter()  # noqa: E731
    lv_n, lv_c, rf_n, rf_c, rf_ram, ow_c, fn_c, fn_ram, ins_c, walk_n, walk_c = K(), K(), K(), K(), K(), K(), K(), K(), K(), K(), K()
    lv_k, bk_n, bk_c = K(), K(), K()
    ip_n, ip_c, ip_lv, rec_of = K(), K(), collections.defaultdict(collections.Counter), {}
    ram_lines, ram_pages = K(), K()
    nsamp = 0
    for ai, ip, t, stid, _ch, _lbr, (ad, ds, wt) in perfread.samples(os.path.join(rundir, 'perf.data'), t0=t0, t1=t1,
                                                                      want_chain=False, want_lbr=False, want_addr=True,
                                                                      want_weight=True):
        if stid != tid or ai not in ev:
            continue
        nsamp += 1
        cl = wt & 0xffffffff
        lat = (wt >> 32) & 0xffff or cl
        v = ev[ai] / steps
        lv = level(ds)
        lv_k[lv] += v * cl
        bk = block(ds); bk_n[bk] += v; bk_c[bk] += v * lat
        region = R.name(ad) if ad else 'noaddr'
        j, r = D.at(ip, int(t))
        if r < 0:
            name, txt, mem = 'native', '?', None
        else:
            name = j.name(r)
            txt, mem = D.insn(j, r, ip)
        f = emiss.form_of(region, mem)
        lv_n[lv] += v; lv_c[lv] += v * lat
        rf_n[(region, f)] += v; rf_c[(region, f)] += v * lat
        if lv == 'RAM':
            rf_ram[(region, f)] += v; fn_ram[name] += v
            if ad:
                ram_lines[ad >> 6] += v; ram_pages[ad >> 12] += v
        wk = walked(ds)
        walk_n[wk] += v; walk_c[wk] += v * lat
        if AM is not None and region.startswith('wasm'):
            ow_c[(f, AM.owner(ad - R.base))] += v * lat
        fn_c[name] += v * lat
        ins_c[(name, f, txt)] += v * lat
        if r >= 0:
            ip_n[(name, ip)] += v; ip_c[(name, ip)] += v * lat; ip_lv[(name, ip)][lv] += v
            if name not in rec_of:
                rec_of[name] = (j, r)
    ps = c['per_step']
    return dict(ip_n=ip_n, ip_c=ip_c, ip_lv=ip_lv, rec_of=rec_of, D=D, rundir=rundir, arm=arm, steps=steps, nsamp=nsamp, cycles=ps.get('cycles', 0), instr=ps.get('instructions', 0),
                lv_n=lv_n, lv_c=lv_c, rf_n=rf_n, rf_c=rf_c, rf_ram=rf_ram, ow_c=ow_c, fn_c=fn_c, fn_ram=fn_ram, ins_c=ins_c,
                walk_n=walk_n, walk_c=walk_c, lv_k=lv_k, bk_n=bk_n, bk_c=bk_c, ram_lines=ram_lines, ram_pages=ram_pages, am=AM.n if AM else 0,
                throttles=c['throttles'])


def conc(cnt, ks):
    tot = sum(cnt.values()) or 1
    vs = sorted(cnt.values(), reverse=True)
    return [sum(vs[:k]) / tot for k in ks]


def show(a, top):
    print(f"== {a['rundir']} ({a['arm']}): {a['steps']} steps, {a['nsamp']} samples, throttled {a['throttles'] or 0}; "
          f"cycles {a['cycles']/1e6:.2f} M, instructions {a['instr']/1e6:.2f} M a step")
    tn, tc = sum(a['lv_n'].values()), sum(a['lv_c'].values())
    print(f"  loads >= 30 cycles: {tn/1e3:.1f} k a step, latency {tc/1e6:.2f} M cycles a step, mean {tc/max(tn,1):.0f}")
    print(f"  {'level':14s} {'k loads':>9s} {'M cyc':>8s} {'mean':>6s} {'cache':>6s} {'cyc%':>6s}")
    for k in sorted(a['lv_c'], key=lambda k: -a['lv_c'][k]):
        n = max(a['lv_n'][k], 1)
        print(f"  {k:14s} {a['lv_n'][k]/1e3:9.1f} {a['lv_c'][k]/1e6:8.2f} {a['lv_c'][k]/n:6.0f} {a['lv_k'][k]/n:6.0f} {100*a['lv_c'][k]/max(tc,1):6.1f}")
    for k in sorted(a['bk_c'], key=lambda k: -a['bk_c'][k]):
        print(f"  block {k:8s} {a['bk_n'][k]/1e3:9.1f} {a['bk_c'][k]/1e6:8.2f} {a['bk_c'][k]/max(a['bk_n'][k],1):6.0f}")
    for wk in (True, False):
        print(f"  {'STLB miss' if wk else 'STLB hit':14s} {a['walk_n'][wk]/1e3:9.1f} {a['walk_c'][wk]/1e6:8.2f} {a['walk_c'][wk]/max(a['walk_n'][wk],1):6.0f}")
    print(f"  {'region':16s} {'form':10s} {'k loads':>9s} {'M cyc':>8s} {'mean':>6s} {'k RAM':>7s}")
    for k in sorted(a['rf_c'], key=lambda k: -a['rf_c'][k])[:top]:
        print(f"  {k[0]:16s} {k[1]:10s} {a['rf_n'][k]/1e3:9.1f} {a['rf_c'][k]/1e6:8.2f} {a['rf_c'][k]/max(a['rf_n'][k],1):6.0f} {a['rf_ram'][k]/1e3:7.2f}")
    if a['am']:
        print("  linear memory by form x owner (M latency cycles a step):")
        for k in sorted(a['ow_c'], key=lambda k: -a['ow_c'][k])[:12]:
            print(f"    {k[0]:10s} {k[1]:8s} {a['ow_c'][k]/1e6:8.2f}")
    nl, npg = len(a['ram_lines']), len(a['ram_pages'])
    c1k, c10k = conc(a['ram_lines'], (1000, 10000))
    print(f"  RAM-served loads: {sum(a['ram_lines'].values())/1e3:.1f} k a step over {nl} sampled lines / {npg} pages; "
          f"the hottest 1,000 lines hold {100*c1k:.0f}%, 10,000 {100*c10k:.0f}%")
    print(f"  top functions by latency cycles (M a step; k RAM loads):")
    for k in sorted(a['fn_c'], key=lambda k: -a['fn_c'][k])[:top]:
        print(f"    {a['fn_c'][k]/1e6:7.3f} {a['fn_ram'][k]/1e3:7.2f}  {k[:110]}")
    print(f"  top instructions by latency cycles:")
    for k in sorted(a['ins_c'], key=lambda k: -a['ins_c'][k])[:top]:
        print(f"    {a['ins_c'][k]/1e6:7.3f}  {k[1]:9s} {k[2][:44]:44s} {k[0][:70]}")


def vs(a, b):
    print(f"== {a['arm']} ({os.path.basename(a['rundir'])}) against {b['arm']} ({os.path.basename(b['rundir'])}), a step")
    print(f"  {'level':14s} {'k loads':>15s} {'M cyc':>15s}")
    for k in sorted(set(a['lv_c']) | set(b['lv_c']), key=lambda k: -(a['lv_c'][k] - b['lv_c'][k])):
        print(f"  {k:14s} {a['lv_n'][k]/1e3:7.1f} {b['lv_n'][k]/1e3:7.1f} {a['lv_c'][k]/1e6:7.2f} {b['lv_c'][k]/1e6:7.2f}  {(a['lv_c'][k]-b['lv_c'][k])/1e6:+.2f}")
    fa, fb = collections.Counter(), collections.Counter()
    for (rg, f), v in a['rf_c'].items():
        fa[f] += v
    for (rg, f), v in b['rf_c'].items():
        fb[f] += v
    print(f"  {'form':10s} {'M cyc':>15s}")
    for k in sorted(set(fa) | set(fb), key=lambda k: -(fa[k] - fb[k])):
        print(f"  {k:10s} {fa[k]/1e6:7.2f} {fb[k]/1e6:7.2f}  {(fa[k]-fb[k])/1e6:+.2f}")


def strip(nm):
    return re.sub(r'-\d+-(turbofan|liftoff)$', '', nm)


SAME = ('net.minecraft.', 'com.mojang.', 'com.google.', 'it.unimi.')
SAME_TV = ('nm', 'cm', 'cg', 'iu')


def okey(nm):
    """ours' jitdump name -> package initials + class + method (runs/2026-12-14-clrjoin/tvjoin.py's key)"""
    m = re.match(r'(?:\S+ )?(\S+):(\S+) \(', strip(nm))
    if not m:
        return None
    cls, meth = m.group(1), m.group(2)
    if not cls.startswith(SAME) or meth.startswith('__<') or '::' in meth or meth.startswith('lambda$'):
        return None
    meth = {'.ctor': '_init_', '.cctor': '_clinit_'}.get(meth.replace('<default>', '').replace('<piim>', ''), meth)
    parts = cls.replace('/', '$').split('.')
    return f"{''.join(p[0] for p in parts[:-1])}_{parts[-1].replace('$', '_')}_{meth}"


def tkey(nm):
    """TeaVM's jitdump name (meth_<pkg initials>_<Class>_<method>[_N]) -> the same key"""
    m = re.match(r'(?:JS:)?meth_([a-z]+)_(.*)$', strip(nm))
    if not m or not m.group(1).startswith(SAME_TV) or 'lambda' in m.group(2):
        return None
    return f"{m.group(1)}_{re.sub(r'_\d+$', '', m.group(2)).replace('__init_', '_init_')}"


def keyed(a):
    kf = okey if 'ours' in a['arm'] else tkey
    c, ram = collections.Counter(), collections.Counter()
    for nm, v in a['fn_c'].items():
        k = kf(nm)
        if k:
            c[k] += v; ram[k] += a['fn_ram'][nm]
    return c, ram


def join(a, b, top):
    """per Java method (Minecraft and its libraries, which both arms run from the same bytecode): latency cycles a step"""
    ca, ra = keyed(a); cb, rb = keyed(b)
    print(f"== by Java method, {a['arm']} against {b['arm']} (M latency cycles a step; k RAM loads); keyed share of each arm's "
          f"total: {sum(ca.values())/max(sum(a['fn_c'].values()),1):.0%} / {sum(cb.values())/max(sum(b['fn_c'].values()),1):.0%}")
    print(f"  {'excess':>7s} {a['arm'][:6]:>7s} {b['arm'][:6]:>7s} {'RAM a':>6s} {'RAM b':>6s}  method")
    for k in sorted(set(ca) | set(cb), key=lambda k: -(ca[k] - cb[k]))[:top]:
        print(f"  {(ca[k]-cb[k])/1e6:+7.3f} {ca[k]/1e6:7.3f} {cb[k]/1e6:7.3f} {ra[k]/1e3:6.2f} {rb[k]/1e3:6.2f}  {k}")
    print(f"  methods both run: {len(set(ca) & set(cb))}; {a['arm']} only {len(set(ca) - set(cb))} "
          f"({sum(ca[k] for k in set(ca) - set(cb))/1e6:.2f} M), {b['arm']} only {len(set(cb) - set(ca))} "
          f"({sum(cb[k] for k in set(cb) - set(ca))/1e6:.2f} M; inlined into a caller on the other arm, or not run)")


def fnview(a, sub, rank=0):
    """one function's live x86 (the jitdump record), each instruction with its slow loads a step, their latency and level"""
    cands = sorted((n for n in a['fn_c'] if sub in n), key=lambda n: -a['fn_c'][n])
    if len(cands) <= rank:
        print(f"  no sampled function matches {sub!r}"); return
    nm = cands[rank]
    j, r = a['rec_of'][nm]
    code = j.code(r); base = j.start[r]
    print(f"== {a['arm']}: {nm} ({len(code)} B of x86; {a['fn_c'][nm]/1e6:.3f} M latency cycles, {a['fn_ram'][nm]/1e3:.2f} k RAM loads a step)")
    for i in emiss.MD.disasm(code, base):
        k = (nm, i.address)
        n, c = a['ip_n'].get(k, 0), a['ip_c'].get(k, 0)
        lv = a['ip_lv'].get(k)
        lvs = ' '.join(f"{l}:{100*x/n:.0f}%" for l, x in lv.most_common(3)) if lv else ''
        mark = '*' if c >= 1e4 else ' '
        print(f" {mark}{i.address - base:6x} {n/1e3:7.2f} {c/1e6:7.3f}  {i.mnemonic:8s} {i.op_str[:52]:52s} {lvs}")
    if len(cands) > 1:
        print("  other matches: " + '; '.join(f"{n[:60]} {a['fn_c'][n]/1e6:.3f}" for n in cands[1:6]))


def main():
    a = sys.argv[1:]
    top = int(a[a.index('--top') + 1]) if '--top' in a else 25
    runs = [x for i, x in enumerate(a) if not x.startswith('--') and not (i and a[i - 1] in ('--top', '--fn', '--rank'))]
    res = [r for r in (analyse(d) for d in runs) if r]
    for r in res:
        if '--fn' not in a and '--join' not in a:
            show(r, top)
        if '--json' in a:
            out = {k: (v if not isinstance(v, collections.Counter) else {str(kk): vv for kk, vv in v.items()}) for k, v in r.items()
                   if k not in ('ram_lines', 'ram_pages', 'ins_c', 'ip_n', 'ip_c', 'ip_lv', 'rec_of', 'D')}
            json.dump(out, open(os.path.join(r['rundir'], 'ldlat.json'), 'w'), indent=1)
    if '--fn' in a:
        sub = a[a.index('--fn') + 1]
        for r in res:
            fnview(r, sub, int(a[a.index('--rank') + 1]) if '--rank' in a else 0)
        return
    if '--join' in a and len(res) == 2:
        join(res[0], res[1], top)
    if '--vs' in a and len(res) == 2:
        vs(res[0], res[1])


if __name__ == '__main__':
    main()
