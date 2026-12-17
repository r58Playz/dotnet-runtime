#!/usr/bin/env python3
"""density.py <rundir> [--top N] -- how much machine code the bench thread's hot path is spread over, for ours (jitdump
records) or a HotSpot arm captured with the j2dagent (nmethods). In-window PEBS cycle samples of the bench thread.

Per function: its code size; the 64-byte lines that carry 99% of its cycles ("hot lines"); the extent from its first to its
last hot line; density = hot lines / extent lines (1.0 = the hot path is contiguous; low = cold code between the hot
pieces). Whole thread: functions, code bytes, hot lines, extent lines and 4 KB pages that carry 50 / 90 / 99% of the JIT
code's cycles. Reads only; one run."""
import bisect, collections, glob, json, os, re, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402,F401 -- every harness code dir on sys.path
import perfread
from counts import run_counts
a = sys.argv[1:]; rd = a[0]; top = int(a[a.index('--top') + 1]) if '--top' in a else 25
c0 = run_counts(rd); tid = c0['tid']; t0, t1 = json.load(open(os.path.join(rd, 'window.json')))['window']
pd = os.path.join(rd, 'perf.data'); at = perfread.attrs(pd)
cyc = {i for i, x in enumerate(at) if 'cycles' in x['name'] and x.get('precise', 0) >= 2}
per = None
fn = {}          # key -> [name, size, Counter(offset -> samples), abs start]
tot = 0; injit = 0
hs = os.path.exists(os.path.join(rd, 'j2dagent.txt'))
if hs:
    names = {}; nms = []
    with open(os.path.join(rd, 'j2dagent.txt'), errors='replace') as f:
        for line in f:
            c = line[:1]
            if c == 'M':
                _, t, ad, sz, mid = line.split(); nms.append([int(t) / 1e9, int(ad, 16), int(sz), int(mid), None])
            elif c == 'N':
                _, i, n = line.rstrip('\n').split(' ', 2); names[int(i)] = n
            elif c == 'U':
                _, t, ad = line.split()
                for r in nms:
                    if r[1] == int(ad, 16) and r[4] is None and r[0] <= int(t) / 1e9: r[4] = int(t) / 1e9
    nms.sort(key=lambda r: r[1]); cst = [r[1] for r in nms]
    def look(ip, t):
        j = bisect.bisect_right(cst, ip) - 1; lo = j - 12
        while j >= 0 and j >= lo:
            r = nms[j]
            if r[1] <= ip < r[1] + r[2] and r[0] <= t / 1e9 and (r[4] is None or r[4] > t / 1e9):
                return ('n', j), names.get(r[3], '?'), r[2], r[1]
            j -= 1
        return None
else:
    from jitindex import JitIndex
    idx = [JitIndex(p) for p in sorted(glob.glob(os.path.join(rd, 'jit*.dump')), key=os.path.getsize, reverse=True)]
    anytime = bool(os.environ.get('ANYTIME'))
    def look(ip, t):
        for j in idx:
            r = j.at(ip, int(t))
            if r < 0 and anytime:
                k = bisect.bisect_right(j.start, ip) - 1          # a record logged after it started running (mcgen)
                if k >= 0 and j.start[k] <= ip < j.start[k] + len(j.code(k)): r = k
            if r >= 0:
                nm = j.name(r)
                if not nm.endswith(('-turbofan', '-liftoff')): return None      # wasm code only (V8 names it `JS:<kind> <name>-<n>-<tier>`)
                return (id(j), r), nm, len(j.code(r)), j.start[r]
        return None
for s in perfread.samples(pd, tid=tid, t0=t0, t1=t1, want_chain=False, want_lbr=False):
    ai, ip, t = s[0], s[1], s[2]
    if ai not in cyc: continue
    tot += 1
    h = look(ip, t)
    if not h: continue
    injit += 1
    k, nm, sz, st = h
    e = fn.get(k)
    if e is None: e = fn[k] = [nm, sz, collections.Counter(), st]
    e[2][ip - st] += 1
scale = c0['per_step']['cycles'] / max(tot, 1) / 1e6          # M cycles a step per sample
rows = []
for k, (nm, sz, offs, st) in fn.items():
    n = sum(offs.values())
    lines = collections.Counter()
    for o, v in offs.items(): lines[(st + o) >> 6] += v
    acc = 0; hot = []
    for ln, v in lines.most_common():
        hot.append(ln); acc += v
        if acc >= 0.99 * n: break
    ext = max(hot) - min(hot) + 1
    rows.append((n, nm, sz, len(hot), ext, hot))
rows.sort(key=lambda r: -r[0])
print(f"## {rd}: {'HotSpot nmethods' if hs else 'ours, jitdump records'}; bench thread {c0['per_step']['cycles'] / 1e6:.2f} M cycles a step, "
      f"{injit / max(tot, 1) * 100:.1f}% of its cycle samples in {'nmethods' if hs else 'wasm JIT code'}; {len(rows)} functions sampled")
print(f"  {'cover':>6s} {'functions':>9s} {'code KB':>9s} {'hot lines':>9s} {'= KB':>7s} {'extent lines':>12s} {'= KB':>7s} {'density':>7s} {'4K pages':>8s}")
acc = 0; k = 0; marks = [0.5, 0.9, 0.99]; code = 0; hl = 0; el = 0; pages = set()
for n, nm, sz, nh, ext, hot in rows:
    acc += n; k += 1; code += sz; hl += nh; el += ext; pages.update(l >> 6 for l in hot)
    while marks and acc >= marks[0] * injit:
        print(f"  {marks[0] * 100:5.0f}% {k:9d} {code / 1024:9.0f} {hl:9d} {hl * 64 / 1024:7.0f} {el:12d} {el * 64 / 1024:7.0f} {hl / el:7.2f} {len(pages):8d}")
        marks.pop(0)
print(f"\n  {'M cyc':>6s} {'size B':>7s} {'hot lines':>9s} {'extent':>7s} {'density':>7s}  function")
for n, nm, sz, nh, ext, hot in rows[:top]:
    nm = re.sub(r'-\d+-(turbofan|liftoff)$', '', nm)
    print(f"  {n * scale:6.2f} {sz:7d} {nh:9d} {ext:7d} {nh / ext:7.2f}  {nm[-110:]}")
