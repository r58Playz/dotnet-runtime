#!/usr/bin/env python3
"""codeimage.py <game.log> [<game2.log>] -- MONO_WASM_JIT_CODE_IMAGE records: what a body has in it that belongs to one session.
codeimage.py pack <out.bin> <game.log>... -- the saved bodies (& 4) as a file for MONO_WASM_JIT_CODE_IMAGE_FILE.
codeimage.py names <out.txt> <of> <game.log>... -- their methods' names, for a build to make their code itself (interp-prebuild.inc): those
  whose assembly the regular expression <of> matches, and those out.txt has already.
codeimage.py prepared <game.log> <out> -- the methods a start with IKVM_PREPARE_METHODS=print called, as the file the next prepares (interp-prepare.inc).
codeimage.py unit <code.bin> <dir>/<name> -- the same bodies as one module whose bytes never change (wjharness/codeunit),
  <name>.<hash>.wasm, for the page to compile, and <name>.<hash>.bin, for MONO_WASM_JIT_CODE_IMAGE_FILE in <code.bin>'s place.
  --names: with the methods' names, for a profile (the hash differs, so the browser's cached code does too).

One log: bodies by tier, their run-specific immediates by kind, and the unnamed ones by the IR opcode that wrote them (a
body with one cannot be saved). Two logs, of two sessions: for each method both compiled at the same tier, the bytes with
the named immediates and the holes taken out. `equal` also has equal names. Same operators with a different number left in
is a run-specific value nobody named -- or a profile-dependent one -- and is listed by operator; different operators mean
the two sessions compiled different code (another inlining or prediction), which says nothing either way."""
import base64, collections, hashlib, os, re, shutil, struct, subprocess, sys, tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'lib'))
import wasmops

RELOC = ['type_u', 'type_s', 'indirect', 'helper', 'helper_ci', 'aot', 'call', 'self', 'global', 'img_gate', 'img_indirect', 'aux']
Const = collections.namedtuple('Const', 'off len enc kind val delta op desc')


def ulebs(v):
    out = bytearray()
    while True:
        b = v & 0x7f; v >>= 7
        out.append(b | (0x80 if v else 0))
        if not v:
            return bytes(out)


def texts(log, tag):
    """The printed records with this tag, put together from their pieces, in the order they finished."""
    parts, short = collections.defaultdict(dict), 0
    rx = re.compile(tag + r'\t(\d+)\t(\d+)\t(\d+)\t(.*)$')
    with open(log, errors='replace') as f:
        for line in f:
            if tag + '\t' not in line:
                continue
            line = line.rstrip('\n')
            k = line.rfind('", source: ')
            line = line[line.index(tag + '\t'):k if k >= 0 else len(line)].split('IKVM_CLASS\t')[0]   # another thread's text can share the line
            m = rx.match(line)
            if not m:
                short += 1; continue
            i, piece, n = int(m[1]), int(m[2]), int(m[3])
            parts[i][piece] = m[4]
            if len(parts[i]) == n:
                whole = parts.pop(i)
                yield ''.join(whole[p] for p in range(n)).split('\t')
    if parts or short:
        print(f'{log}: incomplete: {len(parts)} records, {short} unreadable lines')


def records(log):
    """(name, tier, {f/g/e: (bytes, [Const], [(off, kind, tpool, index)])}), in the order the bodies finished"""
    out = []
    for t in texts(log, 'WASM_JIT_CI'):
        bufs = {}
        end = t.index('assume') if 'assume' in t else len(t)
        for b in range(3, end - 3, 4):
            cs = [Const(*map(int, c[:3]), c[3], int(c[4]), int(c[5]), c[6], c[7]) for c in (x.split(',', 7) for x in t[b + 2].split(';') if x)]
            rl = [tuple(map(int, x.split(','))) for x in t[b + 3].split(';') if x]
            bufs[t[b]] = (base64.b64decode(t[b + 1]), cs, rl)
        out.append((t[0], int(t[1]), bufs))
    return out


def pack(out, logs):
    """One body per method, the highest tier's last one. Layout: mini-wasm-codeimage.inc WjCiHdr, WjCiEnt."""
    best, why, sessions, words = {}, collections.Counter(), set(), set()
    for log in logs:
        with open(log, errors='replace') as f:
            for m in (re.search(r'WASM_JIT_CIH\t([0-9a-f]{16})(?:\t([0-9a-f]+))?', l) for l in f if 'WASM_JIT_CIH' in l):
                if m:
                    sessions.add(m[1]); words.add(int(m[2] or '0', 16))
        for t in texts(log, 'WASM_JIT_CIB'):
            if len(t) != 6 or t[4] == 'ok' and base64.b64decode(t[5][:8])[:4] != b'WIB2':
                why[-1, 'unreadable'] += 1
                continue
            name, tier, key, nd, verdict, blob = t
            why[int(tier), verdict] += 1
            if verdict != 'ok' or not int(key, 16):
                continue
            k = int(key, 16)
            if k in best and best[k][0] > int(tier):
                continue
            best[k] = (int(tier), base64.b64decode(blob, validate=True), name, int(nd))
    if len(sessions) != 1:
        sys.exit(f'the logs are of {len(sessions)} kinds of session ({", ".join(sorted(sessions))}): a file holds one')
    body, index, at = bytearray(), bytearray(), 24 + 16 * len(best)
    for k in sorted(best):
        blob = best[k][1]
        index += struct.pack('<QII', k, at + len(body), len(blob))
        body += blob
    with open(out + '.part', 'wb') as f:
        f.write(struct.pack('<8sQII', b'WJCI0002', int(sessions.pop(), 16), len(best), words.pop()) + index + body)
    with open(out + '.names', 'w') as f:
        f.writelines(best[k][2].replace('\n', ' ') + '\n' for k in sorted(best))
    os.replace(out + '.part', out)
    tiers = collections.Counter(t for t, *_ in best.values())
    print(f'{out}: {len(best)} bodies ({", ".join(f"tier {t}: {n}" for t, n in sorted(tiers.items()))}), {os.path.getsize(out) / 1e6:.2f} MB, '
          f'{sum(1 for b in best.values() if b[3])} with a guard on a run-time class')
    for (t, v), n in sorted(why.items(), key=lambda x: -x[1]):
        print(f'  tier {t}: {v} {n}')


def names_of(out, of, logs):
    """OF is matched against the assemblies a method's name has, its type's and those of what it is generic over, with a space between them.
    Versions are left out, as a build is of what it finds."""
    of, found = re.compile(of), set()
    if os.path.exists(out):
        found.update(open(out).read().splitlines())
    had = len(found)
    for log in logs:
        with open(log, errors='replace') as f:
            for m in (re.search(r'WASM_JIT_CIN\t(.+)\t\.(?="|\s*$)', line) for line in f if 'WASM_JIT_CIN\t' in line):
                if m:
                    name = re.sub(r', Version=[\d.]+, Culture=[\w-]+, PublicKeyToken=\w+', '', m[1])
                    if of.search(' '.join(re.findall(r', ([\w.-]+)', name))):
                        found.add(name)
    with open(out, 'w') as f:
        f.writelines(x + '\n' for x in sorted(found))
    by = collections.Counter(x.split('\t')[0].rsplit(', ', 1)[-1] for x in found)
    print(f'{out}: {len(found)} methods, {len(found) - had} of them new, of {len(by)} assemblies: ' + ', '.join(f'{a} {n}' for a, n in by.most_common(8)))


def prepared(log, out):
    parts, total = {}, 0
    with open(log, errors='replace') as f:
        for m in (re.search(r'METHODS\t(\d+)\t(\d+)\t([A-Za-z0-9+/=]+)\t\.', line) for line in f if 'METHODS\t' in line):
            if m:
                parts[int(m[1])] = m[3]; total = int(m[2])
    text = ''.join(parts[k] for k in sorted(parts))
    if not total or len(text) != total:
        sys.exit(f'{log}: incomplete, {len(text)} of {total}')
    data = base64.b64decode(text)
    magic, version, images, methods = struct.unpack_from('<4I', data)
    if magic != 0x50524A57 or len(data) != 16 + 20 * images + 8 * methods:
        sys.exit(f'{log}: not a list of methods')
    with open(out, 'wb') as f:
        f.write(data)
    print(f'{out}: {methods} methods of {images} assemblies')


WORDS = 1 << 19   # mini-wasm-codeimage.inc WJ_CU_WORDS


def unit(code, out, named):
    here = os.path.dirname(os.path.abspath(__file__))
    src, inc, mono = (os.path.join(here, '..', *p) for p in (('codeunit', 'codeunit.c'), ('enctest',), ('..', 'src', 'mono', 'mono', 'mini')))
    with tempfile.TemporaryDirectory() as d:
        tool = os.path.join(here, '..', 'codeunit', 'codeunit')   # in the runtime's zip (FNA-WASM-Build build-dotnet.sh), which has not the sources
        if os.path.exists(src):
            tool = d + '/codeunit'
            subprocess.run([os.environ.get('CC', 'cc'), '-g', '-O2', '-Wno-unused-function', '-I' + inc, '-I' + mono, '-o', tool, src], check=True)
        r = subprocess.run([tool, code, d + '/u.wasm', d + '/u.bin', str(WORDS)] + ([code + '.names'] if named else []),
                           check=True, stdout=subprocess.PIPE, text=True)
        h = hashlib.sha256(open(d + '/u.wasm', 'rb').read()).hexdigest()[:12]
        for x in ('.wasm', '.bin'):
            shutil.copyfile(d + '/u' + x, f'{out}.{h}{x}')
        print(r.stdout.replace(d + '/u.', f'{out}.{h}.'), end='')


def canon(buf):
    """The body as operators, [(offset, bytes)], each named immediate written as 0 and each hole as a fixed form of its kind."""
    data, cs, rl = buf
    out, at = bytearray(b'\0'), 0
    cuts = sorted([(c.off, 1, c) for c in cs] + [(r[0], 0, r) for r in rl], key=lambda x: (x[0], x[1]))
    for off, is_const, x in cuts:
        out += data[at:off]; at = off
        if is_const:
            out += b'\0'; at = off + x.len
        else:
            k, tp = RELOC[x[1]], ulebs(x[2])
            out += {'type_u': tp, 'type_s': b'\x40', 'indirect': b'\x11' + tp + b'\0', 'global': ulebs(x[3]), 'img_gate': b'\x41\0',
                    'img_indirect': b'\x11' + tp + b'\0', 'aux': b'\x12\0', 'self': b'\x10\0'}.get(k) or b'\x10' + ulebs(1000 + x[1])
    out += data[at:]
    ops = [o for o, _ in wasmops.ops(bytes(out))] + [len(out)]
    return [bytes(out[a:b]) for a, b in zip(ops, ops[1:])]


def names(buf):
    return [(c.kind, c.delta, c.desc) for c in buf[1]]


def one(recs, title):
    kinds, un, bad = collections.Counter(), collections.Counter(), collections.Counter()
    size = wire = 0
    for name, tier, bufs in recs:
        n = 0
        for data, cs, rl in bufs.values():
            size += len(data); wire += sum(c.len for c in cs)
            for c in cs:
                kinds[c.kind] += 1
                if c.kind == 'UNNAMED':
                    n += 1; un[c.op, 'offset' if c.enc == 2 else 'const'] += 1
        bad[tier, n > 0] += 1
    print(f'{title}: {len(recs)} bodies, {size / 1e6:.1f} MB, {wire / 1e6:.2f} MB of it named immediates')
    print('  by tier: ' + ', '.join(f'tier {t} {"with unnamed" if b else "clean"} {n}' for (t, b), n in sorted(bad.items())))
    print('  kinds: ' + ', '.join(f'{k} {n}' for k, n in kinds.most_common()))
    if un:
        print('  unnamed by opcode: ' + ', '.join(f'{o} {w} {n}' for (o, w), n in un.most_common(25)))


def two(a, b, show):
    A, B = collections.defaultdict(list), collections.defaultdict(list)
    for r in a: A[r[0], r[1]].append(r[2])
    for r in b: B[r[0], r[1]].append(r[2])
    res, left, ex = collections.Counter(), collections.Counter(), collections.defaultdict(list)
    for key in A.keys() & B.keys():
        best = None
        for x in A[key][-3:]:
            for y in B[key][-3:]:
                if x.keys() != y.keys():
                    v = (3, None)
                else:
                    cx, cy = {k: canon(x[k]) for k in x}, {k: canon(y[k]) for k in y}
                    if cx == cy:
                        v = (0 if all(names(x[k]) == names(y[k]) for k in x) else 1, (x, y))
                    elif all(len(cx[k]) == len(cy[k]) and all(p[0] == q[0] for p, q in zip(cx[k], cy[k])) for k in cx):
                        v = (2, [(p, q) for k in cx for p, q in zip(cx[k], cy[k]) if p != q])
                    else:
                        v = (3, None)
                if best is None or v[0] < best[0]:
                    best = v
        what = ['equal', 'equal bytes, names differ', 'same operators, a number differs', 'different code'][best[0]]
        res[key[1], what] += 1
        if best[0] == 2:
            for p, q in best[1]:
                left[p[0]] += 1
                ex[p[0]].append((key[0], p.hex(), q.hex()))
        elif best[0] == 1:
            for k in best[1][0]:
                for p, q in zip(names(best[1][0][k]), names(best[1][1][k])):
                    if p != q:
                        left['name ' + p[0]] += 1; ex['name ' + p[0]].append((key[0], p, q))
    print(f'compiled in both: {len(A.keys() & B.keys())} (only one: {len(A.keys() ^ B.keys())})')
    for (t, w), n in sorted(res.items()):
        print(f'  tier {t}: {w} {n}')
    for op, n in left.most_common():
        print(f'  {op if isinstance(op, str) else f"operator 0x{op:02x}"}: {n}')
        for e in ex[op][:show]:
            print('     ', *e)


if __name__ == '__main__':
    if sys.argv[1] == 'pack':
        sys.exit(pack(sys.argv[2], sys.argv[3:]))
    if sys.argv[1] == 'names':
        sys.exit(names_of(sys.argv[2], sys.argv[3], sys.argv[4:]))
    if sys.argv[1] == 'prepared':
        sys.exit(prepared(*sys.argv[2:4]))
    if sys.argv[1] == 'unit':
        a = [x for x in sys.argv[2:] if x != '--names']
        sys.exit(unit(a[0], a[1], len(a) < len(sys.argv) - 2))
    logs = [records(p) for p in sys.argv[1:3]]
    for p, r in zip(sys.argv[1:], logs):
        one(r, p)
    if len(logs) == 2:
        two(*logs, int(os.environ.get('SHOW', '4')))
