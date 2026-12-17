#!/usr/bin/env python3
"""j2d/cellgate.py <rundir>... [--quiet] -- whether a `j2d/run ours` Minecraft-bench run counts, one line a run; exit 1 if any
run fails a gate. The gates (findings 2026-12-16, "measurements for a plan"):

  window.json   ok, faults [], consolidation settled before the window opened (consol.before_window: an uncolocated
                window reads ~1.3x slower on mctick, CLAUDE.md "mctick")
  game.log      no `[IKVM lazybody] stuck #N` (a hot method named there runs IKVM's generation-1 dispatch: R523)
  mcgen         the biome checksum is --checksum (default 6790577392584263798, every arm since 2026-12-12); the surface
                digest varies on the JVM arms and is not a gate
  mctick        the end state reads --chunks overworld chunks (default 2601) and entities within --entities (default
                220-250: 234-247 on every arm at 40,000 warm-up ticks, 2026-12-12); mctick's checksum is not a gate
Also printed, not gated: huge-page coverage at the window's start (thp.json; P-core timings move with it, CLAUDE.md
"Huge pages confound"), and the late CHA flips the run logged."""
import json, os, re, sys

args = sys.argv[1:]
def opt(name, default):
    return args[args.index(name) + 1] if name in args else default
CHECKSUM = opt('--checksum', '6790577392584263798')
CHUNKS = int(opt('--chunks', '2601'))
ELO, EHI = (int(x) for x in opt('--entities', '220-250').split('-'))
quiet = '--quiet' in args
runs = [a for i, a in enumerate(args) if not a.startswith('--') and (i == 0 or args[i - 1] not in ('--checksum', '--chunks', '--entities'))]
if not runs:
    sys.exit(__doc__)


def gate(rd):
    bad, info = [], []
    try:
        w = json.load(open(os.path.join(rd, 'window.json')))
    except (OSError, ValueError) as e:
        return [f'no window.json ({e.__class__.__name__})'], info, '?'
    bench = w.get('bench', '?')
    if not w.get('ok'):
        bad.append(f"ok={w.get('ok')} failed={w.get('failed')}")
    if w.get('faults'):
        bad.append(f"faults={w['faults']}")
    consol = w.get('consol') or {}
    if consol.get('before_window') is not True:
        bad.append(f"consolidation before the window={consol.get('before_window')} (at {consol.get('at_s')} s)")
    try:
        log = open(os.path.join(rd, 'game.log'), errors='replace').read()
    except OSError:
        log = ''
        bad.append('no game.log')
    stuck = len(re.findall(r'\[IKVM lazybody\] stuck #', log))
    if stuck:
        bad.append(f'stuck={stuck}')
    if bench == 'mcgen':
        cs = str(w.get('checksum') or (re.findall(r'checksum (-?\d+)', log) or ['-'])[-1])
        if cs != CHECKSUM:
            bad.append(f'checksum {cs}')
    elif bench == 'mctick':
        m = re.findall(r'end state: overworld (\d+) chunks (\d+) entities', log)
        if not m:
            bad.append('no end state')
        else:
            ch, en = (int(x) for x in m[-1])
            info.append(f'{ch} chunks {en} entities')
            if ch != CHUNKS or not ELO <= en <= EHI:
                bad.append(f'end state {ch} chunks {en} entities')
    try:
        t = json.load(open(os.path.join(rd, 'thp.json')))['benchStart']
        info.append(f"thp {round(100 * t['anon_huge_kb'] / max(t['anon_kb'], 1))}%")
    except (OSError, ValueError, KeyError):
        info.append('thp ?')
    info.append(f"flips {len(re.findall(r'guarded word flipped', log))}")
    if consol.get('at_s') is not None:
        info.append(f"consol {consol['at_s']} s")
    return bad, info, bench


fail = 0
for rd in runs:
    bad, info, bench = gate(rd)
    fail |= bool(bad)
    if not quiet or bad:
        print(f"{os.path.basename(os.path.normpath(rd)):24s} {bench:6s} {'FAIL ' + '; '.join(bad) if bad else 'ok'}  ({', '.join(info)})")
sys.exit(1 if fail else 0)
