#!/usr/bin/env python3
"""j2d/cells.py <outdir> --arm NAME[:K=V,K=V...] --arm ... [--cells tP,tE,gP,gE] [--n 3] [--dry-run] [--run-arg ARG]...
-- the four-cell knob A/B on the Minecraft benches, within one binary (findings 2026-12-16, "measurements for a plan"):

  tP  mctick on the P-cores ($WJ_PCPUS, --events A) with transparent huge pages off (j2d/thpoff.py: users have none, and
      this box's THP=always flatters a P-core timing by ~4-5%, CLAUDE.md "Huge pages confound")
  tE  mctick on one E cluster (--events E), the N100 proxy
  gP  mcgen on the P-cores
  gE  mcgen on one E cluster
mctick runs `--schedule 40000,100,50 --window-batches 10,50`, mcgen `--schedule 200,16,45 --window-batches 5,45`, both
`--no-jitdump --no-attr --timeout 7200` (timing only; take captures separately). The E cluster is $J2D_ECLUSTER, else the
first four CPUs of $WJ_ECPUS.

The first --arm is the control. Each round runs every cell, and in each cell every arm, in the round's order: rounds go
forward, reverse, reverse, forward, ... (two arms at --n 3: A B  B A  B A, CLAUDE.md's protocol). `wj fit 30` before
each run. A run is <outdir>/<cell>/<arm>-<k>; next to it <arm>-<k>.counts (j2d/counts) and <arm>-<k>.gate (j2d/cellgate).
A run with a .gate file is not run again, so the same command resumes a stopped session. Every run appends a line to
<outdir>/runs.log, and <outdir>/summary.txt is rewritten after each: per cell and arm, n gate-ok runs, mean (range) of
ms, cycles, instructions, IPC, L1 misses and calls, each arm against the control, and the control's own spread
(max-min over mean). A run is flagged `VOID?` when its instructions are within 2% of its arm's median and its IPC is
more than 15% below the arm's median IPC (contention outside preflight's view: `eg6-d`, 2026-12-16), and left out of
the means.

Decision rule (the plan's): a default changes only if one cell gains by more than its control's spread and no cell is
worse than +1% in mean cycles. This tool prints the numbers; it does not decide."""
import json, os, re, statistics as st, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
args = sys.argv[1:]
if not args or args[0].startswith('-'):
    sys.exit(__doc__)
OUT = os.path.abspath(args[0])
arms, extra, cells, n, dry = [], [], ['tP', 'tE', 'gP', 'gE'], 3, False
i = 1
while i < len(args):
    a = args[i]
    if a == '--arm':
        name, _, kv = args[i + 1].partition(':')
        if not re.fullmatch(r'[A-Za-z0-9_.]+', name):
            sys.exit(f'arm name {name!r}: letters, digits, _ and . only')
        # a comma starts the next knob only before KEY=, so a value may hold commas (MONO_WASM_JIT_EH_DROP's list)
        arms.append((name, [k for k in re.split(r',(?=[A-Za-z_][A-Za-z0-9_]*=)', kv) if k]))
        i += 2
    elif a == '--cells':
        cells = args[i + 1].split(','); i += 2
    elif a == '--n':
        n = int(args[i + 1]); i += 2
    elif a == '--run-arg':
        extra.append(args[i + 1]); i += 2
    elif a == '--dry-run':
        dry = True; i += 1
    else:
        sys.exit(f'unknown argument {a}\n' + __doc__)
if len(arms) < 1 or len({a for a, _ in arms}) != len(arms):
    sys.exit('need one or more --arm, names distinct')
for k in (kk for _, kv in arms for kk in kv):
    if '=' not in k:
        sys.exit(f'knob {k!r} is not K=V')


def cpulist(s):
    out = []
    for part in filter(None, (s or '').split(',')):
        lo, _, hi = part.partition('-')
        out += list(range(int(lo), int(hi or lo) + 1))
    return out


PC = os.environ.get('WJ_PCPUS', '')
EC = os.environ.get('J2D_ECLUSTER') or ','.join(str(c) for c in cpulist(os.environ.get('WJ_ECPUS', ''))[:4])
LIGHT = os.environ.get('WJ_CENSUS_CPUS', '')
BENCH = {'t': ['--bench', 'mctick', '--schedule', '40000,100,50', '--window-batches', '10,50'],
         'g': ['--bench', 'mcgen', '--schedule', '200,16,45', '--window-batches', '5,45']}
for c in cells:
    if c not in ('tP', 'tE', 'gP', 'gE'):
        sys.exit(f'unknown cell {c}')
    if c[1] == 'P' and not PC:
        sys.exit('WJ_PCPUS is empty: run this through `wj`')
    if c[1] == 'E' and not EC:
        sys.exit('no E cluster: set J2D_ECLUSTER (or WJ_ECPUS)')


def order(r):
    names = [a for a, _ in arms]
    return names[::-1] if r % 4 in (1, 2) else names


def light(cmd):
    return (['taskset', '-c', LIGHT] if LIGHT else []) + cmd


def run_one(cell, arm, knobs, k):
    d = os.path.join(OUT, cell)
    rd = os.path.join(d, f'{arm}-{k}')
    gate_f, counts_f = rd + '.gate', rd + '.counts'
    if os.path.exists(gate_f):
        return
    cmd = ['wj', 'j2d/run', 'ours', rd] + BENCH[cell[0]] + ['--events', 'A' if cell[1] == 'P' else 'E',
                                                           '--no-jitdump', '--no-attr', '--timeout', '7200']
    for kv in knobs:
        cmd += ['--knob', kv]
    cmd += extra
    if cell == 'tP':
        cmd = ['python3', os.path.join(HERE, 'thpoff.py')] + cmd
    env = dict(os.environ, J2D_CPUS=PC if cell[1] == 'P' else EC)
    if dry:
        print(f"J2D_CPUS={env['J2D_CPUS']} {' '.join(cmd)}")
        return
    os.makedirs(d, exist_ok=True)
    fit = subprocess.run(['wj', 'fit', '30'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode
    t0 = time.time()
    if os.path.exists(rd):   # a run that died before its gate: keep it, run again beside it
        os.rename(rd, f'{rd}.dead{int(t0)}')
    with open(rd + '.log', 'w') as lf:
        lf.write(f"J2D_CPUS={env['J2D_CPUS']} {' '.join(cmd)}\n"); lf.flush()
        rc = subprocess.run(cmd, env=env, stdout=lf, stderr=subprocess.STDOUT).returncode
    cnt = subprocess.run(light(['wj', 'j2d/counts', rd]), capture_output=True, text=True).stdout
    line = next((l for l in cnt.splitlines() if 'ms/step' in l), '')
    open(counts_f, 'w').write(line + '\n')
    g = subprocess.run(light(['python3', os.path.join(HERE, 'cellgate.py'), rd]), capture_output=True, text=True)
    gl = g.stdout.strip() if rc == 0 else f'{os.path.basename(rd)} FAIL rc={rc}; ' + g.stdout.strip()
    open(gate_f, 'w').write(gl + '\n')
    with open(os.path.join(OUT, 'runs.log'), 'a') as f:
        f.write(f"[{time.strftime('%Y-%m-%dT%H:%M:%S')}] {cell} {arm}-{k} rc={rc}{'' if fit == 0 else ' (not fit after 30 min)'}"
                f" {round(time.time() - t0)} s | {re.sub(r' +', ' ', line.strip())} | {gl}\n")


PAT = {'ms': r'([\d.]+) ms/step', 'instr': r'instr ([\d.]+) M', 'cyc': r'cyc ([\d.]+) M', 'ipc': r'IPC ([\d.]+)',
       'l1k': r'l1_miss=([\d.]+)k', 'callk': r'near_call=([\d.]+)k'}


def summary():
    out = [f'# {OUT}  ({time.strftime("%Y-%m-%d %H:%M")}); arms: ' + '; '.join(f"{a} {' '.join(kv) or '(defaults)'}" for a, kv in arms)]
    for cell in cells:
        d = os.path.join(OUT, cell)
        rows = {}
        for a, _ in arms:
            for k in range(1, n + 1):
                g, c = os.path.join(d, f'{a}-{k}.gate'), os.path.join(d, f'{a}-{k}.counts')
                if not os.path.exists(g):
                    continue
                gl, cl = open(g).read(), open(c).read() if os.path.exists(c) else ''
                r = {key: float(m.group(1)) for key, p in PAT.items() if (m := re.search(p, cl))}
                rows.setdefault(a, []).append((k, ' ok ' in f' {gl} ' and 'FAIL' not in gl, r))
        out.append(f'\n## {cell}')
        base = None
        for a, _ in arms:
            okr = [(k, r) for k, ok, r in rows.get(a, []) if ok and 'cyc' in r and 'ipc' in r and 'instr' in r]
            bad = [k for k, ok, r in rows.get(a, []) if not ok or 'cyc' not in r]
            void = []
            if okr:
                mi, mp = st.median(r['instr'] for _, r in okr), st.median(r['ipc'] for _, r in okr)
                void = [k for k, r in okr if abs(r['instr'] / mi - 1) < 0.02 and r['ipc'] < 0.85 * mp]
            good = [r for k, r in okr if k not in void]
            if not good:
                out.append(f'{a:10s} n=0' + (f'  failed: {bad}' if bad else '') + (f'  VOID? (IPC) runs {void}' if void else ''))
                continue
            m = {key: st.mean(r[key] for r in good if key in r) for key in PAT if any(key in r for r in good)}
            rng = {key: (min(r[key] for r in good if key in r), max(r[key] for r in good if key in r)) for key in m}
            s = f'{a:10s} n={len(good)} ' + '  '.join(f'{key} {m[key]:.3f} ({rng[key][0]:.3f}-{rng[key][1]:.3f})' for key in ('ms', 'cyc', 'instr', 'ipc') if key in m)
            s += '  ' + '  '.join(f'{key} {m[key]:.0f}' for key in ('l1k', 'callk') if key in m)
            if base is None:
                base = m
                s += f"  | control spread: cyc {100 * (rng['cyc'][1] - rng['cyc'][0]) / m['cyc']:.1f}%, ms {100 * (rng['ms'][1] - rng['ms'][0]) / m['ms']:.1f}%"
            else:
                s += '  | vs control: ' + ' '.join(f'{key} {100 * (m[key] / base[key] - 1):+.1f}%' for key in ('cyc', 'ms', 'instr', 'l1k', 'callk') if key in m and key in base and base[key])
            if bad:
                s += f'  failed: {bad}'
            if void:
                s += f'  VOID? (IPC) runs {void}'
            out.append(s)
    open(os.path.join(OUT, 'summary.txt'), 'w').write('\n'.join(out) + '\n')
    return '\n'.join(out)


if not dry:
    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(OUT, 'session.txt'), 'a') as f:
        f.write(f"[{time.strftime('%Y-%m-%dT%H:%M:%S')}] {' '.join(sys.argv)}  (P {PC}, E {EC})\n")
for r in range(n):
    for cell in cells:
        for a in order(r):
            run_one(cell, a, dict(arms)[a], r + 1)
            if not dry:
                summary()
if not dry:
    print(summary())
