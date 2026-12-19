// t17 (runtime half): validate + execute the guarded-twin module t17.c framed. See t17.c.
import fs from 'node:fs';
import { execFileSync } from 'node:child_process';
let fails = 0, checks = 0;
const bad = (m) => { fails++; console.log('t17 FAIL: ' + m); };
const want = (what, got, exp) => { checks++; if (got !== exp) bad(`${what}: got ${got}, want ${exp}`); };
try { execFileSync('wasm-validate', ['--enable-all', 't17.wasm'], { stdio: 'pipe' }); }
catch (e) { bad(`t17.wasm: wasm-validate: ${(e.stderr || e.stdout || e.message).toString().trim()}`); }
const b = fs.readFileSync('t17.wasm');
const mod = new WebAssembly.Module(b);
// exports: f0..f2 and e0..e2 only, no twin
want('exports', WebAssembly.Module.exports(mod).map((x) => x.name).sort().join(','), 'e0,e1,e2,f0,f1,f2');
const leb = (u, p) => { let v = 0, s = 0, x; do { x = u[p.i++]; v |= (x & 0x7f) << s; s += 7; } while (x & 0x80); return v >>> 0; };
const str = (u, p) => { const n = leb(u, p); const r = Buffer.from(u.subarray(p.i, p.i + n)).toString(); p.i += n; return r; };
// the name section's function names
{
  const u = new Uint8Array(WebAssembly.Module.customSections(mod, 'name')[0]);
  const p = { i: 0 }, got = [];
  while (p.i < u.length) {
    const id = u[p.i++], n = leb(u, p), end = p.i + n;
    if (id === 1) { const c = leb(u, p); for (let k = 0; k < c; ++k) { const ix = leb(u, p); got.push(`${ix}=${str(u, p)}`); } }
    p.i = end;
  }
  want('names', got.join(';'), '0=m0;1=m1;2=m2;3=m0 [entry];4=m1 [entry];5=m2 [entry];6=m0 [G];7=m2 [G]');
}
// the branch hint section: increasing function indices, f0's and its twin's (function 6)
{
  const u = new Uint8Array(WebAssembly.Module.customSections(mod, 'metadata.code.branch_hint')[0]);
  const p = { i: 0 }, fn = [];
  const nf = leb(u, p);
  for (let k = 0; k < nf; ++k) {
    fn.push(leb(u, p));
    const nh = leb(u, p);
    for (let h = 0; h < nh; ++h) { leb(u, p); leb(u, p); p.i++; }
  }
  want('hinted functions', fn.join(','), '0,6');
}
const mem = new WebAssembly.Memory({ initial: 256, maximum: 65535, shared: true });
const g = (v) => new WebAssembly.Global({ value: 'i32', mutable: false }, v);
const imp = () => ({ m: { h: mem }, s: { p: new WebAssembly.Global({ value: 'i32', mutable: true }, 1 << 20), l: g(0), c: g(0), v: g(0), n: g(0), d: g(0), m: g(0), b: g(0), i: g(0), g: g(0) } });
let a;
try { a = new WebAssembly.Instance(mod, imp()).exports; } catch (e) { bad(`instantiate: ${e.message}`); }
if (a) {
  want('f0(5), U', a.f0(5), 5);
  want('f0(200), the twin on the member\'s global', a.f0(200), 1205);
  want('f0(1), U after the twin', a.f0(1), 1006);
  want('f0(0), its own twin not reached', a.f0(0), 1006);
  want('f0(100), the twin again', a.f0(100), 2106);
  want('f1(21)', a.f1(21), 42);
  want('f2(-2, 0.5), U', a.f2(-2n, 0.5), -1.5);
  want('f2(3, 0.5), the twin', a.f2(3n, 0.5), -2.5);
  // deep: a tail call must not grow the stack
  let s = 0; for (let k = 0; k < 100000; ++k) s += a.f2(1n, 1.0);
  want('f2 x 100000', s, 0);
}
console.log(`t17: ${checks} checks (twins by return_call, a twin on its member's globals, unexported, named, hints in order), ${fails} failures`);
process.exit(fails ? 1 : 0);
