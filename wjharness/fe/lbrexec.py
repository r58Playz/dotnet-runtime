#!/usr/bin/env python3
"""lbrexec.py -- which code a thread EXECUTES, from a capture's branch stacks (j2d/run --events LB: cycles with
`-j any,u`, a jitdump).

  lbrexec.py <rundir> [--cap <capdir>] [--tid N] [--window t0,t1] [--top N] [--json out.json]
  lbrexec.py <rundir> --names [--tid N] [--window t0,t1]      -> the executed JIT functions' names, for d8x86.py --only

Every sample carries the 32 last taken user branches. Between two consecutive ones the code ran straight through:
from the older branch's target to the newer branch's source, inclusive. Those ranges are the executed instructions,
each range counted once for every sample holding it.
* Ranges are mapped to the jitdump record live at the sample's time (jitindex.py). A range whose ends fall in different
  records, or that runs backwards, is counted as `broken` and dropped (an interrupt, or a record replaced at that
  address).
* Without --cap: executed instructions, distinct executed bytes and distinct 64 B lines by record class (JIT f,
  other wasm, V8 code, outside the jitdump).
* With --cap (ledger/capture.py + d8x86.py output for this run): each JIT record is matched to d8's compile of its
  captured function by layout (ledger.py's masked_equal), and every executed instruction is charged to the wasm
  operator at its position (lib/wasmops.py). The question it was written for (2026-12-20): how much of the x86 that
  call_indirect sequences and `s.p` writes (global.set) occupy actually runs, against the rest.
WEIGHTING: a sample's 31 ranges are the blocks just before a cycle-uniform sample point, so blocks ahead of slow
code are over-weighted (ledger.py's note on LBR cycles). Read the instruction shares as approximate and the coverage
(which bytes run at all, over the whole window) as exact for the code reached."""
import bisect, collections, glob, json, os, pickle, re, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "lib")); import paths  # noqa: E402,F401
import perfread  # noqa: E402
from jitindex import JitIndex  # noqa: E402

NAME_RE = re.compile(r'^JS:(.*)-(\d+)-(turbofan|liftoff)$')
MAXRANGE = 1 << 16


def opt(a, k, d=None):
    return a[a.index(k) + 1] if k in a else d


def bench_tid(data, t0, t1):
    by = collections.Counter()
    for ai, ip, t, tid, chain, lbr in perfread.samples(data, t0=t0, t1=t1, want_chain=False, want_lbr=False):
        by[tid] += 1
    return by.most_common(1)[0][0]


def collect(rundir, tid, t0, t1):
    """record -> Counter((start offset, end offset)) of executed ranges; plus totals"""
    data = os.path.join(rundir, 'perf.data')
    idx = JitIndex(max(glob.glob(os.path.join(rundir, 'jit-*.dump')), key=os.path.getsize))
    rng = collections.defaultdict(collections.Counter)
    st = collections.Counter()
    for ai, ip, t, stid, chain, lbr in perfread.samples(data, tid=tid, t0=t0, t1=t1, want_chain=False):
        if not lbr:
            st['no_lbr'] += 1
            continue
        st['samples'] += 1
        for k in range(len(lbr) - 1):
            s, e = lbr[k + 1][1], lbr[k][0]
            if e < s or e - s > MAXRANGE:
                st['broken'] += 1
                continue
            r = idx.at(s, t)
            if r < 0:
                st['outside'] += 1
                continue
            if e >= idx.end[r]:
                st['broken'] += 1
                continue
            rng[r][(s - idx.start[r], e - idx.start[r])] += 1
            st['ranges'] += 1
    return idx, rng, st


def decode_ranges(code, ranges):
    """{(so, eo): n} -> (per-offset execution counts, instruction lengths): each range decoded from its own start, so
    data inside the code (jump tables) cannot desynchronise a linear sweep"""
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    cnt = collections.Counter(); ln = {}; bad = 0
    for (so, eo), n in ranges.items():
        ok = False
        for ins in md.disasm(code[so:eo + 16], so):
            cnt[ins.address] += n; ln[ins.address] = ins.size
            if ins.address >= eo:
                ok = ins.address == eo
                break
        if not ok:
            bad += n
    return cnt, ln, bad


def rclass(nm):
    m = NAME_RE.match(nm)
    if m:
        return 'wasm'
    return 'v8'


def main():
    a = sys.argv[1:]
    rundir = a[0]
    w = json.load(open(os.path.join(rundir, 'window.json')))
    t0, t1 = (float(x) for x in opt(a, '--window').split(',')) if opt(a, '--window') else w['window']
    data = os.path.join(rundir, 'perf.data')
    tid = int(opt(a, '--tid')) if opt(a, '--tid') else bench_tid(data, t0, t1)
    idx, rng, st = collect(rundir, tid, t0, t1)
    if '--names' in a:
        hit = collections.Counter()
        for r, rr in rng.items():
            m = NAME_RE.match(idx.name(r))
            if m:
                hit[m.group(1)] += sum(rr.values())
        for nm, _ in hit.most_common():
            print(nm)
        return
    capdir = opt(a, '--cap')
    top = int(opt(a, '--top', '25'))
    steps = w.get('steps') or 1

    cap = collections.defaultdict(list)
    if capdir:
        import wasmmod, wasmops
        ip_ = os.path.join(capdir, 'index.tsv')
        if not os.path.exists(ip_):
            with open(ip_ + '.tmp', 'w') as f:
                for p in glob.glob(os.path.join(capdir, 'mods', '*.wasm')):
                    try:
                        mm = wasmmod.parse(open(p, 'rb').read())
                    except Exception:
                        continue
                    for fi, nm in mm.names.items():
                        f.write(f'{os.path.basename(p)[:-5]}\t{fi}\t{nm}\n')
            os.rename(ip_ + '.tmp', ip_)
        for l in open(ip_):
            sha, fi, nm = l.rstrip('\n').split('\t', 2)
            cap[(nm, int(fi))].append(sha)
    x86cache, modcache = {}, {}

    def d8fn(sha, fi):
        if sha not in x86cache:
            p = os.path.join(capdir, 'x86', sha + '.pkl')
            x86cache[sha] = pickle.load(open(p, 'rb')) if os.path.exists(p) else {}
        return x86cache[sha].get(fi)

    def masked_equal(code, fn):   # ledger.py's, verbatim in effect: layout equal, trailing immediates free
        fc = fn['code']
        if len(code) < len(fc):
            return False
        for pc, ln in zip(fn['ipc'], fn['ilen']):
            x, y = fc[pc:pc + ln], code[pc:pc + ln]
            if x == y:
                continue
            tail = 8 if (ln == 10 and (x[0] & 0xF8) == 0x48 and 0xB8 <= x[1] <= 0xBF) else 4
            if ln > tail and x[:ln - tail] == y[:ln - tail]:
                continue
            return False
        return True

    cls_ins = collections.Counter(); cls_bytes = collections.Counter(); cls_lines = collections.Counter()
    by_rec = collections.Counter(); badn = 0
    wk_exec = collections.Counter()      # wasm kind -> executed instructions (matched JIT records)
    wk_static = collections.Counter()    # wasm kind -> x86 bytes in matched records
    wk_ran = collections.Counter()       # wasm kind -> x86 bytes of instructions executed at least once
    wk_static_ins = collections.Counter(); wk_ran_ins = collections.Counter()
    match = collections.Counter()
    linebytes = collections.Counter()   # matched records: bytes of executed lines by what they hold
    per_fn = []
    for r, rr in rng.items():
        code = idx.code(r)
        cnt, ln, bad = decode_ranges(code, rr)
        badn += bad
        nm = idx.name(r)
        c = rclass(nm)
        m = NAME_RE.match(nm)
        fn = None
        if capdir and m:
            key = (m.group(1), int(m.group(2)))
            for sha in cap.get(key, ()):
                f_ = d8fn(sha, key[1])
                if f_ is not None and masked_equal(code, f_):
                    fn = (sha, key[1], f_)
                    break
            if key in cap:
                c = 'jit'
                match['matched' if fn else ('no_d8' if not any(d8fn(s, key[1]) for s in cap[key]) else 'unmatched')] += 1
        n = sum(cnt.values())
        cls_ins[c] += n
        cls_bytes[c] += sum(ln[o] for o in cnt)
        cls_lines[c] += len({(idx.start[r] + o) >> 6 for o in cnt} | {(idx.start[r] + o + ln[o] - 1) >> 6 for o in cnt})
        by_rec[(c, NAME_RE.sub(r'\1', nm))] += n
        if fn:
            sha, fi, f_ = fn
            if sha not in modcache:
                modcache[sha] = wasmmod.parse(open(os.path.join(capdir, 'mods', sha + '.wasm'), 'rb').read())
            M = modcache[sha]
            body = M.b[M.funcs[fi]['start']:M.funcs[fi]['end']]
            try:
                ch = wasmops.charge(f_, wasmops.ops(body))
            except ValueError:
                match['simd'] += 1
                continue
            fx = collections.Counter(); fs = collections.Counter(); fr = collections.Counter()
            pcs = [p for p, *_ in ch]
            for i, (pc, mn, s_, k, wk) in enumerate(ch):
                w_ = wk.rstrip('~')
                sz = (pcs[i + 1] if i + 1 < len(pcs) else len(f_['code'])) - pc
                fs[w_] += sz; wk_static_ins[w_] += 1
                e = cnt.get(pc, 0)
                if e:
                    fx[w_] += e; fr[w_] += sz; wk_ran_ins[w_] += 1
            wk_exec.update(fx); wk_static.update(fs); wk_ran.update(fr)
            per_fn.append((n, NAME_RE.sub(r'\1', nm), fs, fr, fx))
            # the bytes of every 64 B line that executed: executed, cold slow path (call_indirect / global.set /
            # call sequences that did not run), cold other, or no instruction (padding, constant pools, jump tables)
            base = idx.start[r]
            hot = set()
            for o in cnt:
                for b_ in range(o, o + ln[o]):
                    hot.add((base + b_) >> 6)
            covered = 0
            for i, (pc, mn, s_, k, wk) in enumerate(ch):
                sz = (pcs[i + 1] if i + 1 < len(pcs) else len(f_['code'])) - pc
                w_ = wk.rstrip('~')
                cat = 'executed' if cnt.get(pc, 0) else ('cold slow path' if w_ in ('call_indirect', 'global.set', 'call') else 'cold other')
                for b_ in range(pc, pc + sz):
                    if (base + b_) >> 6 in hot:
                        linebytes[cat] += 1; covered += 1
            linebytes['no instruction'] += len(hot) * 64 - covered

    tot = sum(cls_ins.values())
    print(f"{rundir}: tid {tid}, window {t1 - t0:.1f} s, {steps} steps; samples {st['samples']}, ranges {st['ranges']}, "
          f"outside the jitdump {st['outside']}, broken {st['broken']}, undecodable {badn}")
    print(f"\nexecuted (range-weighted) by record class; distinct bytes and 64 B lines executed in the window:")
    for c in sorted(cls_ins, key=lambda k: -cls_ins[k]):
        print(f"  {c:6s} {cls_ins[c] / max(tot, 1):6.1%}  {cls_bytes[c] / 1024:9.1f} KB  {cls_lines[c]:8d} lines")
    print(f"  all    {'':6s}  {sum(cls_bytes.values()) / 1024:9.1f} KB  {sum(cls_lines.values()):8d} lines")
    print(f"\ntop records by executed instructions:")
    for (c, nm), n in by_rec.most_common(top):
        print(f"  {n / max(tot, 1):6.2%}  {c:5s} {nm[:110]}")
    out = dict(rundir=rundir, tid=tid, window=[t0, t1], steps=steps, stats=dict(st), undecodable=badn,
               cls_ins=dict(cls_ins), cls_bytes=dict(cls_bytes), cls_lines=dict(cls_lines))
    if capdir:
        jt = sum(wk_exec.values())
        print(f"\nJIT records: {dict(match)}; matched records hold {jt / max(cls_ins['jit'], 1):.1%} of executed JIT "
              f"instructions")
        print(f"{'wasm op':14s} {'exec ins':>9s} {'static B':>9s} {'static %':>8s} {'ran B':>8s} {'ran/static':>10s} "
              f"{'ins ran/static':>14s}")
        S = sum(wk_static.values())
        for k in sorted(wk_static, key=lambda k: -wk_static[k]):
            print(f"{k:14s} {wk_exec[k] / max(jt, 1):9.1%} {wk_static[k]:9d} {wk_static[k] / max(S, 1):8.1%} "
                  f"{wk_ran[k]:8d} {wk_ran[k] / max(wk_static[k], 1):10.1%} {wk_ran_ins[k] / max(wk_static_ins[k], 1):14.1%}")
        sl = ('call_indirect', 'global.set')
        a_ = sum(wk_static[k] for k in sl); b_ = sum(wk_ran[k] for k in sl); e_ = sum(wk_exec[k] for k in sl)
        print(f"\ncall_indirect + global.set: {a_ / max(S, 1):.1%} of matched x86 bytes, {b_ / max(a_, 1):.1%} of those "
              f"bytes ever ran, {e_ / max(jt, 1):.1%} of executed JIT instructions; the rest: "
              f"{(sum(wk_ran.values()) - b_) / max(S - a_, 1):.1%} of bytes ran")
        L = sum(linebytes.values())
        print(f"\nmatched records' executed 64 B lines ({L // 64} lines): " + ", ".join(
            f"{k} {v / max(L, 1):.1%}" for k, v in linebytes.most_common()))
        print(f"\nhottest matched functions: executed share, x86 KB, ran KB, call_indirect+global.set KB static / ran, "
              f"their executed share")
        for n, nm, fs, fr, fx in sorted(per_fn, key=lambda x: -x[0])[:top]:
            s_all = sum(fs.values()); r_all = sum(fr.values()); x_all = sum(fx.values())
            s_sl = sum(fs[k] for k in sl); r_sl = sum(fr[k] for k in sl); x_sl = sum(fx[k] for k in sl)
            print(f"  {n / max(tot, 1):6.2%} {s_all / 1024:6.1f} {r_all / 1024:6.1f}  {s_sl / 1024:6.1f} / "
                  f"{r_sl / 1024:5.1f}  {x_sl / max(x_all, 1):6.1%}  {nm[:80]}")
        out.update(jit_match=dict(match), linebytes=dict(linebytes), wk_exec=dict(wk_exec), wk_static=dict(wk_static), wk_ran=dict(wk_ran))
    if opt(a, '--json'):
        json.dump(out, open(opt(a, '--json'), 'w'), indent=1)


if __name__ == '__main__':
    main()
