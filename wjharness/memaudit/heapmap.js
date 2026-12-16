/* The GC heap's layout, evaluated IN THE PAGE over CDP (j2d/run --heapmap, at the window's start). Returns a JSON string
 * {"heapmap": {nursery: [lo, hi], blockSize, arenas: [[base, nblocks, [obj size of each block]]], los: [[LOSObject,
 * size]]}} in linear-memory offsets: the format j2d/addrregion.py reads from <rundir>/heapmap.json, which splits wasm:heap
 * into wasm:nursery, wasm:major<=64 / <=512 / >512 (by the block's object size) and wasm:los, leaving wasm:malloc.
 *
 * Addresses (A) come from the served build's DWARF (memaudit/heapaddrs.py). Read without a lock while the game runs: a
 * block's size can change under the walk (an EMPTY block holds the free-list link where obj_size sits, read as-is). The
 * script refuses unless ms_block_size reads 16 or 64 KiB (64 on wasm: MS_BLOCK_SIZE_MIN, sgen-marksweep.c), which is what a
 * stale address table looks like.
 * After R520's census.js heap map (2026-10-30), with emscripten 6's heap view (Module.wasmMemory is gone). */
(async function heapmap(A) {
  const W = globalThis.wasm;
  let u8 = null;
  try { u8 = W.runtime.localHeapViewU8(); } catch (e) { u8 = W && W.Module && W.Module.HEAPU8; }
  if (!u8) return JSON.stringify({ err: "no heap view" });
  const u32 = new Uint32Array(u8.buffer, 0, u8.buffer.byteLength >>> 2), u16 = new Uint16Array(u8.buffer, 0, u8.buffer.byteLength >>> 1);
  const R = (a) => u32[a >>> 2];
  const t0 = performance.now();
  const bs = R(A.ms_block_size);
  if (bs !== 16384 && bs !== 65536) return JSON.stringify({ err: `ms_block_size reads ${bs}: a stale address table?` });
  const ns = R(A.sgen_nursery_start), ne = R(A.sgen_nursery_end);
  const ap = R(A.ms_arenas), an = R(A.ms_arenas_n), arenas = [];
  let blocks = 0;
  for (let i = 0; i < an && i < 1000000; i++) {
    const base = R(ap + 8 * i), nb = R(ap + 8 * i + 4);
    if (!base || nb > 65536) continue;
    const sizes = [];
    for (let j = 0; j < nb; j++) sizes.push(u16[(base + j * bs) >>> 1]);
    arenas.push([base, nb, sizes]); blocks += nb;
  }
  const L = A.sgen_los_object_array_list, next = R(L + 136), los = [];
  for (let i = 0; i < next && i < 10000000; i++) {
    const b = 31 - Math.clz32(i + 32) - 5, off = i - (1 << (b + 5)) + 32;
    const bp = R(L + 4 * b);
    if (!bp) continue;
    const p = R(bp + 4 * off) & ~7;
    if (!p) continue;
    los.push([p, R(p) & ~7]);
  }
  /* The census (2026-12-15): every major slot's first word, masked of sgen's tag bits -- a live object's vtable, a free
   * slot's free-list link or 0 -- run-length encoded per block, then the LOS objects' (their data starts 8 bytes in, after
   * LOSObject's size and mod-union pointer). Words become indices into `words`; memaudit/census.py names them from the
   * run's WJ_AM vt lines (MONO_WASM_JIT_ADDRMAP=1). skip is MS_BLOCK_SKIP for 64 KiB blocks on wasm32: MSBlockInfo is 24
   * bytes plus 256 mark words, rounded to 16 = 1056 (sgen-marksweep.c); census.py checks it by the share of slots that
   * read a known vtable. Stream: per block, slot count then (index, run) pairs; then per LOS object its index. */
  const skip = bs === 65536 ? 1056 : 528, idx = new Map(), words = [], out = [];
  const id = (w) => { let i = idx.get(w); if (i === undefined) { i = words.length; idx.set(w, i); words.push(w); } return i; };
  for (const [base, nb, sizes] of arenas)
    for (let j = 0; j < nb; j++) {
      const sz = sizes[j], b0 = base + j * bs;
      const n = sz >= 8 ? Math.floor((bs - skip) / sz) : 0;
      out.push(n);
      let cur = -1, run = 0;
      for (let k = 0; k < n; k++) {
        const w = id(u32[(b0 + skip + k * sz) >>> 2] & ~7);
        if (w === cur) run++; else { if (run) out.push(cur, run); cur = w; run = 1; }
      }
      if (run) out.push(cur, run);
    }
  for (const [p] of los) out.push(id(u32[(p + 8) >>> 2] & ~7));
  const raw = new Uint8Array(new Uint32Array(out).buffer);
  const gz = new Uint8Array(await new Response(new Blob([raw]).stream().pipeThrough(new CompressionStream("gzip"))).arrayBuffer());
  let bin = ""; for (let i = 0; i < gz.length; i += 32768) bin += String.fromCharCode.apply(null, gz.subarray(i, i + 32768));
  return JSON.stringify({ heapmap: { nursery: [ns, ne], blockSize: bs, arenas, los },
    census: { skip, words, stream: btoa(bin) },
    stats: { arenas: arenas.length, blocks, los: los.length, losBytes: los.reduce((s, x) => s + x[1], 0), words: words.length,
      streamBytes: raw.length, gzBytes: gz.length, ms: +(performance.now() - t0).toFixed(1), heapBytes: u8.buffer.byteLength } });
})
