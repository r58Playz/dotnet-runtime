// jbox2d three-way capture: ONE run of one arm under perf, windowed on the bench's own batch lines.
//
//   wj j2d/run <ours|teavm|hotspot> <outdir> [--events A|A4|B|C|CM|D|F|U|L|W|E|ET|EB|EF|EM|ED|EW|ES|EL|EI] [--timeout 240] [--no-attr]
//   wj j2d/run <ours|tvfull|hs<N>> <outdir> --bench mctick ...   the Minecraft 26.2 server tick (wjharness/bench/mctick):
//           the same arms, windows and event sets over mctick's batches of ticks instead of jbox2d's steps. ours runs
//           ?bench&jar=mctick.jar on a copy of the 262n seed (its OPFS holds 26.2 and the save), HotSpot runs
//           $WJ_STATE/arms/mctick/cp-jvm.txt on the native stage's save, TeaVM serves $WJ_STATE/arms/mctick/teavm-full.
//   wj j2d/run <ours|tvfull|hs<N>> <outdir> --bench mcgen ...    26.2's world generation (wjharness/bench/mcgen): mctick's
//           arms and protocol over $WJ_STATE/arms/mcgen (wj bench/mcgen/build), ?jar=mcgen.jar for ours; the schedule is
//           warm-up batches, chunks a batch, batches, and the per-unit figure is a chunk.
//           --schedule W,S,N is warmup ticks, ticks per batch, batches (default 6000,100,20; window 10,20). ours runs with
//           MONO_WASM_JIT_B4_QUIET=0 unless a --knob sets it: B4 (co-location) frames during the warm-up, the state the
//           game's Q60 window measures; with the quiet gate a run this short never frames a group (2026-11-20: -8% cycles).
//
// Arms (all pinned to the P-core threads 0-7, as natrun and the Minecraft census are -- R369):
//   ours    the ikvmcraft ?bench page (dev server :5021), the shipped runtime + MONO_WASM_JIT_ORIGIN/CAPTURE
//           (custom section + console capture only; enctest t9 shows they change no code). jitdump via --perf-prof.
//   tvfull  TeaVM linear-memory wasm, optimization FULL (R180 arm A); tvsimple: SIMPLE (arm B, passes off). Built by
//           wj bench/jbox2d/build into $WJ_STATE/arms/j2d/teavm-{full,simple} with the pinned TeaVM (bench/teavm-cli),
//           served from a local static server, schedule as ?args=W,S,N. Same chromium, same flags.
//           tvfull60 / tvsimple60 / teavm are the earlier builds (schedule compiled in; teavm = 2026-07-27, 600 batches).
//   hs8     java-8-openjdk (the log's reference JVM, and natrun's) on the same jar, with j2d/jvmti/j2dagent (set A)
//           writing every nmethod's code and pc -> (method, bci) map for j2d/hsledger.py.
//   hs21    java-21-openjdk, same. On 2026-10-03 JDK 8u504 runs this jar at ~0.51 ms/step against ~0.36 for JDK 21,
//           with 8.8 M assists.sse_avx_mix per run against 4 -- the same JDK 8 read 0.33 in early September, so the
//           box changed (see the round). --no-attr drops the agent / the wasm knobs (timing check).
//
// The perf process WRAPS the workload (perf record ... -- <cmd>), so every process and thread is followed from its
// first instruction: no renderer-pid race (perfrun.mjs's), and the jitdump mmap is seen.
//
// WINDOW: from the arrival of "[bench] batch 1/12" to the arrival of "[bench] batch 12/12" = batches 2..12 =
// 2200 steps of steady state. Times are CLOCK_MONOTONIC (process.hrtime), the clock `perf record -k 1` stamps.
// Writes <outdir>/{perf.data, jit-*.dump (wasm arms), game.log, window.json}.
import { spawn, execSync } from "child_process";
import { mkdirSync, rmSync, writeFileSync, appendFileSync, createWriteStream, existsSync, mkdtempSync, readdirSync, statSync, readFileSync } from "fs";
import { join, dirname, resolve } from "path";
import { tmpdir } from "os";
import { fileURLToPath } from "url";
import { connect, attachPage, consoleTap } from "../lib/browser.mjs";
import { driveLauncher, seedProfile } from "../lib/mcdrive.mjs";
import { ARMS, need, cfg, serveUrl, assertOutdir, tool, pinPrefix, angleBackend, IS_DARWIN } from "../lib/paths.mjs";
import { classifyLine, TERMINAL } from "../lib/verdict.mjs";

const HERE = dirname(fileURLToPath(import.meta.url));
const args = process.argv.slice(2);
const pos = args.filter((a) => !a.startsWith("--"));
const opt = (k, d) => {   // --k V or --k=V
  const i = args.indexOf(`--${k}`);
  if (i >= 0) return args[i + 1];
  const e = args.find((x) => x.startsWith(`--${k}=`));
  return e !== undefined ? e.slice(k.length + 3) : d;
};
const arm = pos[0], outdir = pos[1] && resolve(pos[1]);   // absolute: the workload runs with outdir as its cwd
const BENCH = opt("bench", "jbox2d");   // jbox2d | mctick | mcgen
if (!["jbox2d", "mctick", "mcgen"].includes(BENCH)) { console.error(`unknown --bench ${BENCH}`); process.exit(1); }
/* MC: a Minecraft 26.2 bench (mctick or mcgen: one launcher, one seed, one TeaVM page). MCD: its arms directory and jar
 * name; MAIN: its main class on the JVM arms; UNIT: what a batch's per-unit figure is */
const MC = BENCH === "mctick" || BENCH === "mcgen";
const GEN = BENCH === "mcgen";
const MCD = GEN ? "mcgen" : "mctick";
const MAIN = GEN ? "wjbench.mctick.Mcgen" : "wjbench.mctick.Mctick";
const UNIT = GEN ? "chunk" : MC ? "tick" : "step";
/* --gen-status S (mcgen): bring each batch to chunk status S instead of full (biomes, noise, surface, carvers, features,
 * light, ...): the 4th program argument on every arm; per-step cost is the difference between two statuses' runs */
const GEN_STATUS = GEN ? opt("gen-status") : undefined;

const TEAVM_DIRS = {   // served root of each TeaVM arm (all linear-memory wasm, WasmFixedWorkBenchmarkStarter)
  tvfull: () => join(ARMS(), "j2d", "teavm-full"),       // wj bench/jbox2d/build: optimization FULL, any schedule (?args)
  tvsimple: () => join(ARMS(), "j2d", "teavm-simple"),   // the same at SIMPLE
  // the gradle-sample builds of R180-R527 (TeaVM 9be5eca57 too), batch count compiled in: 60, or 600 for teavm
  tvfull60: () => join(ARMS(), "teavm-full60"),
  tvsimple60: () => join(ARMS(), "teavm-simple60"),
  teavm: () => join(ARMS(), "teavm-baseline"),           // 2026-07-27, 600 batches (stopped at 12)
};
const TEAVM_ARGS = new Set(["tvfull", "tvsimple"]);    // the arms that take the schedule at run time
if (MC) {   // mctick's TeaVM builds (wj bench/mctick/build-teavm [-O 1]); the jbox2d-only arms are refused below
  for (const k of Object.keys(TEAVM_DIRS)) delete TEAVM_DIRS[k];
  TEAVM_DIRS.tvfull = () => join(ARMS(), MCD, "teavm-full");       // optimization FULL
  TEAVM_DIRS.tvsimple = () => join(ARMS(), MCD, "teavm-simple");   // SIMPLE: no inlining, devirtualization or ADVANCED passes
  TEAVM_DIRS.tvsplit = () => join(ARMS(), MCD, "teavm-split");     // FULL, one module per executed function (bench/mctick/split-teavm.py)
}
/* CheerpJ (2026-11-04): cj<V> = CheerpJ's default engine (its JIT emits JavaScript), cjgc<V> = the experimental WasmGC
 * engine (cheerpjInit({wasmGC:true}), JIT emits wasm), on Java V (8/11/17/21/25). j2d/cheerpj/index.html loads the
 * loader from Leaning Technologies' CDN (--cj-loader, default 5.0) and runs j2d/cheerpj/bench.jar -- the same jar as
 * every other arm -- with the schedule as positional args, served cross-origin isolated like the TeaVM arms. */
const CJ = /^cj(gc)?(\d+)$/.exec(arm || "");
/* IKVM on native CoreCLR 10 (--bench mctick only): $WJ_STATE/arms/ikvm-clr10*'s jre/bin/java after one of its env files,
 * the IKVM configurations native/mcnative --ikvm runs (those READMEs): clr = the wasm app's switches (lazy linking; no
 * in-place relink on CoreCLR, so generation 1 stays), clrrelink = the same with the MonoMod relink backend (the closest
 * native analogue of ours), clrclassic = eager linking (upstream IKVM's mode, IKVM's best case). */
const CLR_ENVS = { clr: "ikvm-clr10/env.sh", clrrelink: "ikvm-clr10-relink/env-relink.sh", clrclassic: "ikvm-clr10/env-classic.sh" };
/* The same on .NET 11 with ikvmcraft's 2026-12-09 IKVM (their READMEs), every bench: clr11 = Microsoft's CoreCLR 11.0.0
 * (R517's patch redone), mono11 = this fork's mono built for linux-x64 with the interpreter compiled out (stock mono 11
 * cannot run this IKVM: RuntimeTypeBuilder.check_created); both classic linking. A trailing `s` (clr11s, mono11s, jbox2d
 * only) runs the jar's classes ikvmc'd ahead of time (jre/bin/ikvmc_j2dbench.dll, through jre/bin/j2dhost.dll), the
 * static counterpart of ours on ikvmcraft's j2dbench bundle. */
const CLR11_ENVS = { clr11: "ikvm-clr11/env-classic.sh", mono11: "ikvm-mono11/env-classic.sh",
  clr11lazy: "ikvm-clr11/env.sh", mono11lazy: "ikvm-mono11/env.sh" };
const CLR_STATIC = !MC && /^(clr11|mono11)s$/.test(arm || "");
const CLR = MC ? (CLR_ENVS[arm] || CLR11_ENVS[arm]) : CLR_STATIC ? CLR11_ENVS[arm.slice(0, -1)] : CLR11_ENVS[arm];
if (!(["ours", ...Object.keys(TEAVM_DIRS)].includes(arm) || /^hs\d+$/.test(arm || "") || CJ || CLR) || !outdir) {
  console.error("usage: run.mjs <ours|tvfull|tvsimple|tvfull60|tvsimple60|teavm|hs<N>|cj<V>|cjgc<V>|clr|clrrelink|clrclassic (mctick)|clr11|mono11|clr11lazy|mono11lazy|clr11s|mono11s (jbox2d)> <outdir> [--events A|A4|B|C|CM|D|F|U|L|W|E|ET|EB|EF|EM|ED|EW|ES|EL|EI] [--timeout S] [--no-attr] [--no-perf] [--no-jitdump] [--heapmap]"
    + " [--stop-after N] [--knob K=V (ours)] [--dumps (ours: dumpWasmJit at batch 1 and 12)] [--perf-extra 'ARGS'] [--js-flags-extra 'F1,F2' (browser arms: appended to V8's --js-flags)] [--tv-dir DIR (a TeaVM arm's served directory, e.g. a split-teavm.py output)] [--codemaps S (linux: renderer code mappings + VmData every S s)]");
  process.exit(1);
}
const SET = opt("events", "A");
const TIMEOUT = Number(opt("timeout", MC ? 1500 : 240)) * 1000;
const ATTR = !args.includes("--no-attr");
const CPUS = process.env.J2D_CPUS || cfg("WJ_PCPUS");   // the big cores (lib/paths.mjs autodetects them)
const PERF = !args.includes("--no-perf");          // timing-only: the workload alone, no perf in the tree
/* --no-jitdump: perf records the event set but V8 writes no jitdump (--perf-prof off). The counts (j2d/counts) need
 * none; the ledger and per-function readers do. A jitdump is ~2.3 GB a mctick run with a 9 MB image, and re-framing
 * churn made one 9.7 GB (2026-11-21): count-only timing batches pass this. */
const JITDUMP = !args.includes("--no-jitdump");
/* SCHEDULE W,S,N (default 600,200,12): warmup steps, steps per batch, batches. The window is batches WA+1..WB
 * (--window-batches WA,WB, default 1,12). R416: in the default schedule 45% of our JIT cycles in the window are
 * TIER-1 code -- the hottest methods (DynamicTree.query/insertLeaf, solveVelocityConstraints) get their tier-2 bodies
 * mid-window -- so a steady-state comparison runs 600,200,60 and reads batches 41..60. HotSpot gets the schedule as
 * the jar's positional args, ours as Java system properties bench.* (?jprop.*, read by IkvmBenchmarkStarter), TeaVM
 * by picking a build with that many batches (its schedule is compiled in). */
const SCHED = (opt("schedule", GEN ? "60,16,30" : MC ? "6000,100,20" : "600,200,12")).split(",").map(Number);
const [WA, WB] = (opt("window-batches", GEN ? "5,30" : MC ? "10,20" : "1,12")).split(",").map(Number);
const PROG_ARGS = [...SCHED.map(String), ...(GEN_STATUS ? [GEN_STATUS] : [])];   // the program's own arguments
const STOP_AFTER = Number(opt("stop-after", WB));
const DUMPS = args.includes("--dumps");             // ours: dumpWasmJit() at batch 1 and batch 12, so the LAST dump is the window
const PERF_EXTRA = (opt("perf-extra", "") || "").split(/\s+/).filter(Boolean);   // e.g. "-g" for fp call chains
const dumpQueue = [];  // end the run at this batch (teavm-baseline is a 600-batch build)
/* --heapmap (ours): memaudit/heapmap.js evaluated in the page at the window's first batch, written to <outdir>/heapmap.json,
 * which j2d/addrregion.py (fe/emiss.py) reads to split wasm:heap into the nursery, major blocks by object size, the LOS and
 * malloc. Addresses from the served build's DWARF (memaudit/heapaddrs.py). Added 2026-12-15 (findings, the THP addendums). */
const HEAPMAP = args.includes("--heapmap");
const heapQueue = [];
let heapExpr = null;
if (HEAPMAP) {
  if (arm !== "ours") { console.error("--heapmap reads sgen's own structures: arm ours only"); process.exit(2); }
  const A = execSync(`python3 ${JSON.stringify(join(HERE, "..", "memaudit", "heapaddrs.py"))}`, { encoding: "utf8" }).trim();
  heapExpr = `(${readFileSync(join(HERE, "..", "memaudit", "heapmap.js"), "utf8").trim()})(${A})`;
}
/* --xctrace (darwin, browser arms): the macOS stand-in for the perf event sets. At the first batch line, Instruments'
 * "CPU Counters" template attaches to the busiest renderer (mctick: at the first batch line; jbox2d, whose batches are
 * ~0.1 s against xctrace's seconds of start-up: at navigation); it stops after batch WB, and fe/xctrace.py reads every
 * thread's instructions and cycles over the window [batch WA, batch WB] by wall clock. The bench thread is the one
 * with the most cycles. window.json gets them as `xct`. */
const XCPROF_JIT = args.includes("--xcprof-jit");   // + V8's jitdump (code bytes) for fe/xchot.py; a mctick one is GBs
const XCPROF = args.includes("--xcprof") || XCPROF_JIT;   // the same capture with the Time Profiler template + V8's perf map: per-function time (fe/xcprof.py)
const XCT = args.includes("--xctrace") || XCPROF;
if (XCT && process.platform !== "darwin") { console.error("--xctrace is darwin-only (use the perf event sets)"); process.exit(1); }
let xct = null;
/* --xc-mode M: the CPU Counters counting mode (RecountDT's bottleneck.json: bottlenecks [default], processing, delivery,
 * l1d_miss_sampling, discarded_sampling, ...), passed as xctrace --recording-options */
const XC_MODE = opt("xc-mode");
const XC_JIT = args.includes("--xc-jit");   // keep V8's perf map and jitdump with a counters capture too (fe/xcmiss.py)
const batchWall = {};

/* EVENTS. Five general-purpose counters plus the two fixed ones is what this P-core schedules without
 * multiplexing (measured 2026-10-03: a sixth GP event drops every event to 50-88% coverage, which would make
 * samples x period undercount), and only if at most four of them are restricted to counters 0-3 (2026-12-19: the
 * first MA / MB / MC read 71-86% coverage; check a new set with `perf stat -e <set> <program>` and read the % column). THROTTLING is per TICK: CONFIG_HZ=1000 and max_sample_rate 3000 give each event at
 * most 3 samples per millisecond, and these arms retire ~12 G instr/s (IPC ~3) and ~4 G loads/s, so periods sized
 * for a per-SECOND budget (2,000,003 / 5,000,011 for instructions) still throttled hundreds of times inside a 2 s
 * window and undercounted instructions by up to 2x. Every event here is held to <= ~1 sample/ms on the fastest
 * arm; j2d/counts.py reports in-window throttles of the bench thread per event and they must read 0.
 * perf 7.2 honours `period=` inside cpu_core/.../. */
const C = cfg("WJ_PMU_CORE");   // these are Golden Cove event names (lib/paths.mjs: cpu_core on hybrid Intel)
const A = cfg("WJ_PMU_ATOM");   // set E's: Gracemont names (cpu_atom on hybrid Intel; empty without small cores)
const EVENTS = {
  A: [
    `${C}/instructions,period=20000003/upp`,         // PEBS, eventing IP
    `${C}/cycles,period=8000009/upp`,                // PEBS cycles: a stall lands on the instruction holding retirement
    `${C}/mem_load_retired.l1_miss,period=100003/upp`,
    `${C}/mem_load_retired.l2_miss,period=5003/upp`,
    `${C}/mem_load_retired.l3_miss,period=2003/upp`,
    `${C}/br_inst_retired.near_call,period=200003/u`,
    `${C}/mem_inst_retired.all_loads,period=8000009/u`,
  ],
  // A4: A with the L2 / L3 periods 4x coarser (2026-11-21): at A's periods TeaVM's mctick window throttled L2 (~600-1200)
  // and L3 (~250-2000) samples in its miss-dense chunk phase, which voids those counts (j2d/counts.py); quote L2 / L3
  // across arms from A4 runs.
  A4: [
    `${C}/instructions,period=20000003/upp`,
    `${C}/cycles,period=8000009/upp`,
    `${C}/mem_load_retired.l1_miss,period=100003/upp`,
    `${C}/mem_load_retired.l2_miss,period=20011/upp`,
    `${C}/mem_load_retired.l3_miss,period=8009/upp`,
    `${C}/br_inst_retired.near_call,period=200003/u`,
    `${C}/mem_inst_retired.all_loads,period=8000009/u`,
  ],
  B: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/mem_inst_retired.all_stores,period=4000037/u`,
    `${C}/dtlb_load_misses.walk_active,period=200003/u`,
    `${C}/dtlb_load_misses.walk_completed,period=2003/u`,
    `${C}/br_inst_retired.indirect,period=200003/u`,
    `${C}/icache_data.stalls,period=400009/u`,
  ],
  // D: where the cycles stall (mctick, 2026-11-19): B's dTLB and icache events throttled thousands of times a window on
  // ours at B's periods (a lower bound only), so these run 10x coarser; plus completed iTLB walks, mispredicted branches
  // and cycles with an L1D miss outstanding (memory_activity.stalls_l1d_miss).
  D: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/dtlb_load_misses.walk_active,period=2000003/u`,
    `${C}/itlb_misses.walk_completed,period=20011/u`,
    `${C}/icache_data.stalls,period=4000037/u`,
    `${C}/br_misp_retired.all_branches,period=200003/u`,
    `${C}/memory_activity.stalls_l1d_miss,period=4000037/u`,
  ],
  // W: where the P-cores' dTLB walks come from (fe/emiss.py --event stlb_miss), PEBS with data addresses (`-d`) and the
  // renderer's maps at the window's edges, as EW on the E-cores. Added 2026-12-15 for mctick without huge pages (findings,
  // the THP addendum: 2.8 M walk cycles a tick at 0% coverage). The period keeps the PEBS rate near 2 k samples / s at
  // ~100 k STLB-miss loads a tick.
  W: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/mem_inst_retired.stlb_miss_loads,period=10007/upp`,
    `${C}/dtlb_load_misses.walk_active,period=2000003/u`,
    `${C}/mem_load_retired.l1_miss,period=100003/upp`,
  ],
  // L: call edges (mctick split layouts, 2026-11-19): cycles at a coarse period with the branch stack filtered to calls
  // (-j any_call,u below), read by bench/mctick/lbredges.py into the edge profile split-teavm.py co-locates by.
  L: [
    `${C}/cycles,period=2000003/u`,
  ],
  // LB: which code executes (2026-12-20, findings note "which of ours' code runs"; read with fe/lbrexec): cycles with the
  // whole user branch stack (-j any,u below), so every sample carries the 32 last taken branches and with them the
  // straight-line ranges that ran between them; with a jitdump. ~2.3 k samples a second on a P-core, under this box's
  // perf_event_max_sample_rate (4000); perf.data is ~1 GB for a 40,000-tick mctick run of ours.
  LB: [
    `${C}/cycles,period=2000003/u`,
  ],
  // MA..MD, MP, MX: where the P-cores' load misses stall and why (2026-12-19, findings note "memory stalls against TeaVM, by
  // level and cause"), counted (/u), periods <= ~1 sample/ms on TeaVM's mctick. Five GP events schedule only when the
  // event codes allow it: mem_load_retired.*, mem_load_l3_*_retired.*, l2_rqsts.rfo_miss, ld_blocks.store_forward and
  // l1d_pend_miss.pending_cycles beside memory_activity.stalls_l2/l3 force multiplexing (perf stat on a pointer chase
  // showed 57-86% coverage; sampled counts then undercount). Each set below was checked at 100% coverage.
  // MA: cycles stalled with a demand miss outstanding at L1D / L2 / L3 (the level that serves it), misses in flight summed
  // over cycles, and cycles the store buffer was full.
  MA: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/memory_activity.stalls_l1d_miss,period=4000037/u`,
    `${C}/memory_activity.stalls_l2_miss,period=2000003/u`,
    `${C}/memory_activity.stalls_l3_miss,period=2000003/u`,
    `${C}/l1d_pend_miss.pending,period=20000003/u`,   // 8000009 throttled on TeaVM (2026-12-19)
    `${C}/resource_stalls.sb,period=2000003/u`,
  ],
  // MP: memory-level parallelism (l1d_pend_miss.pending / pending_cycles = misses in flight while any is), cycles the L1D
  // fill buffers were full, cycles stalled on stores.
  MP: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/l1d_pend_miss.pending_cycles,period=4000037/u`,
    `${C}/l1d_pend_miss.pending,period=20000003/u`,   // 8000009 throttled on TeaVM (2026-12-19)
    `${C}/l1d_pend_miss.fb_full,period=200003/u`,
    `${C}/memory_activity.stalls_l1d_miss,period=4000037/u`,
    `${C}/exe_activity.bound_on_stores,period=2000003/u`,
  ],
  // MB: where retired loads were served: a line already in flight (fill buffer), L2, L3, beyond L3 (four: these share
  // counters 0-3).
  MB: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/mem_load_retired.fb_hit,period=200003/u`,
    `${C}/mem_load_retired.l2_hit,period=100003/u`,
    `${C}/mem_load_retired.l3_hit,period=20011/u`,
    `${C}/mem_load_retired.l3_miss,period=8009/u`,
  ],
  // MX: L3 hits by snoop outcome (forwarded from another core's cache / snooped clean) and loads served by local DRAM,
  // beside every L1D miss.
  MX: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/mem_load_l3_hit_retired.xsnp_fwd,period=2003/u`,
    `${C}/mem_load_l3_hit_retired.xsnp_no_fwd,period=2003/u`,
    `${C}/mem_load_l3_miss_retired.local_dram,period=8009/u`,
    `${C}/mem_load_retired.l1_miss,period=100003/u`,
  ],
  // MC: L2 traffic and the prefetchers: demand data reads that miss L2 against all of them, lines the hardware
  // prefetcher brought in that left L2 unused, every line filled into L2, memory-ordering machine clears.
  MC: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/l2_rqsts.demand_data_rd_miss,period=20011/u`,
    `${C}/l2_rqsts.all_demand_data_rd,period=100003/u`,
    `${C}/l2_lines_out.useless_hwpf,period=20011/u`,
    `${C}/l2_lines_in.all,period=100003/u`,
    `${C}/machine_clears.memory_ordering,period=2003/u`,
  ],
  // MD: the L1-bound causes that are not misses, and stores: loads blocked by store forwarding, cycles the store buffer
  // was full, cycles stalled on stores, RFOs that missed L2, memory-ordering machine clears.
  MD: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/ld_blocks.store_forward,period=20011/u`,
    `${C}/resource_stalls.sb,period=2000003/u`,
    `${C}/exe_activity.bound_on_stores,period=2000003/u`,
    `${C}/l2_rqsts.rfo_miss,period=20011/u`,
    `${C}/machine_clears.memory_ordering,period=2003/u`,
  ],
  // MI: code's share of the L2 / L3 traffic (2026-12-20, the memory round: is ours' larger code a competitor for the L3
  // its data misses?): code reads that missed L2 against all of them, cycles the fetch stalled on an L1i miss, and data
  // demand reads that left the L2. No P-core event says which code reads DRAM served (ocr.demand_code_rd.* is cpu_atom
  // only here). Four GP events: a fifth, or itlb_misses.walk_active, multiplexes.
  MI: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/l2_rqsts.code_rd_miss,period=20011/u`,
    `${C}/l2_rqsts.all_code_rd,period=100003/u`,
    `${C}/icache_data.stalls,period=2000003/u`,
    `${C}/offcore_requests.demand_data_rd,period=100003/u`,
  ],
  // M3: which loads DRAM serves (fe/emiss.py --event l3_miss): PEBS with data addresses (-d), jitdump and maps, as W.
  // Precise and counted, unlike LL's load-latency facility, which tags one load at a time and so samples a subset whose
  // size depends on the load rate (2026-12-20: ~1,000 samples a window, 28 of them DRAM-served). Three events restricted
  // to counters 0-3, checked unmultiplexed. Periods give ~4 / 3 / 1.7 k samples a second on ours' mctick, under this
  // box's perf_event_max_sample_rate (4000): the counted sets' throttles were bursts above it.
  M3: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/mem_load_retired.l3_miss,period=1009/upp`,
    `${C}/mem_load_retired.l2_miss,period=4001/upp`,
    `${C}/mem_load_retired.l1_miss,period=40009/upp`,
  ],
  // LL: loads slower than 30 cycles, PEBS load latency (fe/ldlat.py): each sample carries the data address (-d), its
  // latency in cycles and data source (-W: L1 / fill buffer / L2 / L3 / DRAM, snoop, TLB) and the load's IP, with a
  // jitdump. The ldlat event opens only behind mem-loads-aux as group leader (2026-12-19; R417's attempt had no leader).
  LL: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `{${C}/mem-loads-aux,period=1000000007/u,${C}/mem-loads,ldlat=30,period=20011/upp}`,
  ],
  // F: where the front end misses (2026-12-13, findings note "a cheaper cross-module call"): retired instructions whose
  // fetch missed the L1i, PEBS, each at its own IP. With the jitdump, an IP in no record but inside wasm code is a
  // jump-table or far-jump-table slot: every module-local `call <funcidx>` goes through one (RelocInfo::WASM_CALL,
  // v8 src/wasm/wasm-code-manager.cc). Only one frontend_retired.* variant per run: they share MSR_PEBS_FRONTEND, and a
  // second one multiplexes. iTLB walks and icache stall cycles ride along as counts.
  F: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/frontend_retired.l1i_miss,period=100003/upp`,
    `${C}/itlb_misses.walk_completed,period=20011/u`,
    `${C}/icache_data.stalls,period=4000037/u`,
  ],
  // U: front-end resteers for branches the predictor did not know (2026-12-13, findings note "direct calls and the jump
  // table"): V8's jump-table slots are `jmp rel32` packed 8 bytes apart, and in a generated-code test two hot slots in
  // one line already cost 14 cycles a call in such resteers (jt.c in that run). PEBS frontend_retired.unknown_branch
  // at its IP, plus the resteers and their cycles as counts. The same MSR_PEBS_FRONTEND rule as F.
  U: [
    `${C}/instructions,period=20000003/u`,
    `${C}/cycles,period=8000009/u`,
    `${C}/frontend_retired.unknown_branch,period=100003/upp`,
    `${C}/baclears.any,period=200003/u`,
    `${C}/int_misc.unknown_branch_cycles,period=2000003/u`,
  ],
  // CM: set C for mctick (~0.5 M calls a tick at ~5.8 ms is ~86 M calls/s: C's 20011 would sample 4.3 a ms, over the
  // throttle, and more with V8's inlining off).
  CM: [
    `${C}/instructions,period=20000003/upp`,
    `${C}/cycles,period=8000009/upp`,
    `${C}/br_inst_retired.near_call,period=100003/upp`,
  ],
  // C: call sites, PEBS (R432). The eventing IP of a retired near call is the CALL itself, so samples land on the
  // caller's call instruction: wledger.py's calls_per_step column, per caller and call form. ~30 k calls/step at
  // ~0.6 ms/step is ~50 M calls/s, so 20011 keeps it near 2.5 samples/ms (the throttle is 3/ms).
  C: [
    `${C}/instructions,period=20000003/upp`,
    `${C}/cycles,period=8000009/upp`,
    `${C}/br_inst_retired.near_call,period=20011/upp`,
  ],
  // E: set A's questions on the SMALL cores (Gracemont names, $WJ_PMU_ATOM), for an arm pinned there (WJ_PCPUS on an E-cluster,
  // findings M92: the N100's core). A cpu_core event never counts while the thread runs on an E-core, so A on an E-core pin reads
  // 0. Gracemont has 6 GP counters + fixed instructions / cycles: five GP here, no multiplexing. Not PEBS (/u): the eventing-IP
  // forms are a P-core habit and untested here. Periods held to <= ~1 sample/ms at ~3.5 GHz and IPC ~1.
  E: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/mem_load_uops_retired.l1_miss,period=200003/u`,
    `${A}/mem_load_uops_retired.l2_miss,period=20011/u`,
    `${A}/mem_uops_retired.all_loads,period=8000009/u`,
    `${A}/br_inst_retired.near_call,period=200003/u`,
    `${A}/mem_bound_stalls.load,period=4000037/u`,
  ],
  // ET: Gracemont's top-down split, in allocation SLOTS (5 a cycle): front-end bound, bad speculation, back-end bound,
  // retiring, plus icache misses. E left ~7 M of ours' +12 M excess cycles a tick on mctick outside its load stalls (M92 l5).
  ET: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/topdown_fe_bound.all,period=20000003/u`,
    `${A}/topdown_bad_speculation.all,period=20000003/u`,
    `${A}/topdown_be_bound.all,period=20000003/u`,
    `${A}/topdown_retiring.all,period=20000003/u`,
    `${A}/icache.misses,period=200003/u`,
  ],
  // EB: ET's bad speculation by cause (M92 l6: 2x TeaVM's on mctick with half its calls), in slots (mispredicts vs machine
  // clears), then conditional and indirect mispredicts and memory-ordering clears, with a jitdump for fe/cycfn --event.
  // (machine_clears.count is a cpu_core name.)
  EB: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/topdown_bad_speculation.mispredict,period=20000003/u`,
    `${A}/topdown_bad_speculation.machine_clears,period=20000003/u`,
    `${A}/br_misp_retired.cond,period=100003/u`,
    `${A}/br_misp_retired.indirect,period=20011/u`,
    `${A}/machine_clears.memory_ordering,period=10007/u`,
  ],
  // EF: ET's front-end bound by cause, in slots: icache, iTLB, branch resteer, branch detect (latency) and decode bandwidth.
  EF: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/topdown_fe_bound.icache,period=20000003/u`,
    `${A}/topdown_fe_bound.itlb,period=20000003/u`,
    `${A}/topdown_fe_bound.branch_resteer,period=20000003/u`,
    `${A}/topdown_fe_bound.branch_detect,period=20000003/u`,
    `${A}/topdown_fe_bound.frontend_bandwidth,period=20000003/u`,
  ],
  // EM: where Gracemont's load misses land (fe/emiss.py), PEBS (/upp) with data addresses (`-d` is added for this set) and a
  // jitdump. The eventing IP is the load itself and the address its linear address; the renderer's /proc maps are copied at
  // the window's edges (maps-benchStart/-benchEnd.txt) so j2d/addrregion.py can name the region. Periods: ~1 sample/ms at
  // mctick's ~110 M L1D load misses / s (ours, M92 l5); all_loads is the address-carrying denominator.
  EM: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/mem_load_uops_retired.l1_miss,period=100003/upp`,
    `${A}/mem_load_uops_retired.l2_miss,period=10007/upp`,
    `${A}/mem_uops_retired.all_loads,period=8000009/upp`,
  ],
  // ED: Gracemont's back-end stall by cause, in cycles: retirement blocked behind the oldest load for any reason, behind an
  // L1D miss, a dTLB miss (an STLB hit) and a page walk (ld_head.*_at_ret), completed dTLB load walks (a count: walk_active
  // and walk_pending are cpu_core-only, and perf refuses the whole set on cpu_atom with them), and load stalls served by DRAM.
  // The 2026-11-19 P-core split put ours' dTLB walks at 8.6 against TeaVM's 1.8 M cycles a tick; no E set counted them.
  ED: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/ld_head.any_at_ret,period=4000037/u`,
    `${A}/ld_head.l1_miss_at_ret,period=4000037/u`,
    `${A}/ld_head.dtlb_miss_at_ret,period=2000003/u`,
    `${A}/ld_head.pgwalk_at_ret,period=2000003/u`,
    `${A}/dtlb_load_misses.walk_completed,period=20011/u`,
    `${A}/mem_bound_stalls.load_dram_hit,period=2000003/u`,
  ],
  // EW: where Gracemont's dTLB walks come from (fe/emiss --event stlb_miss), PEBS with data addresses as EM and a jitdump: loads
  // that missed the second-level TLB (each a page walk; ~55 k a tick on mctick against TeaVM's ~7 k, findings g57b), the completed
  // walks as a count, and the L1D misses as in EM.
  EW: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/mem_uops_retired.stlb_miss_loads,period=2003/upp`,
    `${A}/dtlb_load_misses.walk_completed,period=20011/u`,
    `${A}/mem_load_uops_retired.l1_miss,period=100003/upp`,
  ],
  // ES: where the stores go and whether they stall (fe/stores.py), PEBS with data addresses as EM and a jitdump: every store
  // sampled (~0.6-0.8 G stores / s on mctick at ~12 ms a tick: 400009 is ~1.5-2 k samples / s, under the 3,000 / s throttle), the L1D load misses as in EM, and
  // the cycles the scheduler held uops because the store buffer was full (and for any reason). The question (2026-12-05): how much
  // of ours' store traffic and L1D misses fall on the linear-memory frames (one pin slot per ref vreg, no slot sharing:
  // LivingEntity.baseTick's frame is 3,360 B), against TeaVM's shadow stack.
  ES: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/mem_uops_retired.all_stores,period=400009/upp`,
    `${A}/mem_load_uops_retired.l1_miss,period=100003/upp`,
    `${A}/mem_scheduler_block.st_buf,period=2000003/u`,
    `${A}/mem_scheduler_block.all,period=2000003/u`,
  ],
  // EL: EM with every LOAD sampled finely enough for jbox2d's short window (fe/emiss --event loads): ~3.4 G loads / s on
  // Gracemont (ours, M93 l13), so 2000003 stays under the 3-a-ms throttle; the L1D miss event as in EM.
  EL: [
    `${A}/instructions,period=20000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/mem_uops_retired.all_loads,period=2000003/upp`,
    `${A}/mem_load_uops_retired.l1_miss,period=100003/upp`,
  ],
  // EI: executed WORK by function (fe/cycfn.py --event instructions | loads | stores, --vs another arm), and a jitdump. E samples
  // instructions every 20 M, ~4 k samples a mctick window: too coarse to place a 2 M-a-tick difference between two arms of ours.
  // Here every 2 M (~1.8 k samples / s at ~3.6 G instructions / s), loads and stores PEBS at the same period (~600 / ~350 a
  // second on mctick), with data addresses and the window-edge maps as EM (fe/emiss --event all_loads: loads by region and form;
  // fe/stores: stores by region). The question (2026-12-05): which functions execute g59's +2.05 M instructions and +0.7 M loads
  // a tick of CHA_TRUST=0 over 2.
  EI: [
    `${A}/instructions,period=2000003/u`,
    `${A}/cycles,period=8000009/u`,
    `${A}/mem_uops_retired.all_loads,period=2000003/upp`,
    `${A}/mem_uops_retired.all_stores,period=2000003/upp`,
    `${A}/br_inst_retired.near_call,period=200003/u`,
  ],
}[SET];
if (!EVENTS) { console.error(`unknown event set ${SET}`); process.exit(1); }
if (/^E/.test(SET) && !A) { console.error("--events E* need a small-core PMU ($WJ_PMU_ATOM is empty on this machine)"); process.exit(1); }

assertOutdir(outdir);   // it is deleted and re-created below
rmSync(outdir, { recursive: true, force: true });
mkdirSync(outdir, { recursive: true });
const log = createWriteStream(join(outdir, "game.log"));
const mono = () => Number(process.hrtime.bigint()) / 1e9;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

const batchT = {}, batchMs = {};
let mean = null, checksum = null, done = false, failed = null, stoppedEarly = false;
let consol = null;   // see onLine
/* faults (lib/verdict.mjs classifyLine) seen in the page's lines: a terminal one ends the run at once; after any other, the
 * watchdog gives the bench FAULT_GRACE_MS of silence, not 120 s. Before 2026-11-30 a fault read "stall: no bench progress
 * for 120 s" (runs/2026-11-30-e9: four faults, every one named stall). */
const faults = [];
let faultWall = 0;
const FAULT_GRACE_MS = 60000;   // > an E-core warm-up's 500-tick progress interval (~18 s)
/* --done-rx RX: the run is over when a line matches (a jar that is not the benchmark, run with --jar) */
const DONE_RX = opt("done-rx") ? new RegExp(opt("done-rx")) : null;
let lastProgress = 0;   // Date.now() of the last [bench] / [mctick] line: the stall watchdog's clock
function onLine(text) {
  const t = mono();
  log.write(`${t.toFixed(6)}\t${text}\n`);
  if (DONE_RX && DONE_RX.test(text)) done = true;
  if (/\[bench\]|\[mctick\]|\[mcgen\]/.test(text)) lastProgress = Date.now();
  const fc = classifyLine(text.replace(/^\[\d\d:\d\d:\d\d\] \[[^\]]*\]: /, ""));
  if (fc) {
    if (!faultWall) faultWall = Date.now();
    if (faults.length < 8) faults.push({ ...fc, line: text.slice(0, 300) });
    if (fc.sev === TERMINAL) failed = failed || `fault ${fc.cls}: ${fc.key}`;
  }
  if (MC && /\[(mctick|mcgen)\] FAILED/.test(text)) failed = failed || `${faults.length ? `fault ${faults[0].cls}: ${faults[0].key}; ` : ""}${text.slice(text.search(/\[(mctick|mcgen)\]/), 200)}`;
  /* consolidation's ungated settle line: when the layout the window measures was fixed (window.json `consol`) */
  const cm = !consol && text.match(/\[wasm-jit consol\] settled at \+([\d.]+)s \((\d+) windows(, by the CONSOL_DEADLINE_S deadline)?\): plan of (\d+) groups/);
  if (cm) consol = { wall_ms: Date.now(), at_s: Number(cm[1]), by_deadline: Boolean(cm[3]), groups: Number(cm[4]) };
  if (!text.includes("[bench]")) return;
  if (DEMOTE && !demoted && /\[bench\] warmup /.test(text)) demoteTree();
  let m = text.match(/\[bench\] batch (\d+)\/(\d+): ([\d.]+) ms/);
  if (m) {
    batchT[Number(m[1])] = t; batchMs[Number(m[1])] = Number(m[3]); batchWall[Number(m[1])] = Date.now();
    if (XCT && !xct && MC && Number(m[1]) < WA) xct = startXct();   // jbox2d's batches are too short: it starts at navigation
    if (XCT && xct && Number(m[1]) === WB) stopXct();
    // stop at STOP_AFTER when the build runs more batches than that (teavm-baseline: 600; no checksum then)
    if (Number(m[1]) === STOP_AFTER && STOP_AFTER < Number(m[2])) { done = true; stoppedEarly = true; }
    if (DUMPS && (Number(m[1]) === WA || Number(m[1]) === WB)) dumpQueue.push(Number(m[1]));
    if (HEAPMAP && Number(m[1]) === WA) heapQueue.push(Number(m[1]));
    if ((SET === "EM" || SET === "EL" || SET === "ES" || SET === "EI" || SET === "EW" || SET === "W" || SET === "LL" || SET === "M3") && (Number(m[1]) === WA || Number(m[1]) === WB)) snapMaps(Number(m[1]) === WA ? "benchStart" : "benchEnd");
    if (PERF && process.platform === "linux" && (Number(m[1]) === WA || Number(m[1]) === WB)) snapThp(Number(m[1]) === WA ? "benchStart" : "benchEnd");
  }
  m = text.match(/\[bench\] mean ([\d.]+) ms\/(step|tick|chunk)/); if (m) mean = Number(m[1]);
  m = text.match(/\[bench\] checksum (-?\d+)/); if (m) { checksum = m[1]; done = true; }
  if (/LOAD FAILED/.test(text)) failed = text;
  if (MC && /\[mctick\] DISCONNECTED/.test(text)) failed = failed || text;
  if (CJ && /^\[cj\] (LOAD FAILED|exit)/.test(text) && checksum === null) failed = failed || text;
}

/* set EM: the busiest renderer's address map at a window edge, for j2d/addrregion.py (linux only: /proc) */
function snapMaps (tag) {
  try {
    const pid = busiestRenderer();
    if (pid) writeFileSync(join(outdir, `maps-${tag}.txt`), readFileSync(`/proc/${pid}/maps`));   // not copyFileSync: procfs reports size 0 and it copies nothing
    else onLine(`[j2d] maps-${tag}: no renderer found`);
  } catch (e) { onLine(`[j2d] maps-${tag}: ${e.message}`); }
}
/* every linux perf run, at the window's edges: how much of the busiest renderer is on transparent huge pages, and how many free
 * 2 MB blocks the kernel has (buddyinfo order 9). With THP `always` but defrag `defer+madvise`, a fault in a fragmented machine
 * falls back to 4 KB pages, and dTLB walks follow (findings g57b: 17% of a renderer's anonymous memory on huge pages, 0 free
 * order-9 blocks). Read thp.json with the run's counts before comparing walk-bound arms. */
function snapThp (tag) {
  try {
    const pid = busiestRenderer();
    const sm = pid ? readFileSync(`/proc/${pid}/smaps_rollup`, "utf8") : "";
    const kb = (k) => { const x = sm.match(new RegExp(`^${k}:\\s+(\\d+) kB`, "m")); return x ? Number(x[1]) : null; };
    const o9 = readFileSync("/proc/buddyinfo", "utf8").split("\n").filter((l) => /zone\s+(Normal|DMA32)/.test(l))
      .reduce((a, l) => a + (Number(l.trim().split(/\s+/)[13]) || 0), 0);
    const f = join(outdir, "thp.json");
    let j = {};
    try { j = JSON.parse(readFileSync(f, "utf8")); } catch {}
    j[tag] = { pid, rss_kb: kb("Rss"), anon_kb: kb("Anonymous"), anon_huge_kb: kb("AnonHugePages"), free_order9_blocks: o9 };
    writeFileSync(f, JSON.stringify(j, null, 1));
  } catch (e) { onLine(`[j2d] thp-${tag}: ${e.message}`); }
}
/* the renderer whose CPU is highest among the browser's descendants (ps; darwin has no /proc) */
function busiestRenderer () {
  const rows = execSync("ps -Ao pid=,ppid=,pcpu=,command=", { encoding: "utf8" }).split("\n").map((l) => l.trim().match(/^(\d+)\s+(\d+)\s+([\d.]+)\s+(.*)$/)).filter(Boolean)
    .map((m) => ({ pid: Number(m[1]), ppid: Number(m[2]), cpu: Number(m[3]), cmd: m[4] }));
  const kids = new Set([perf.pid]);
  for (let grew = true; grew;) { grew = false; for (const r of rows) if (kids.has(r.ppid) && !kids.has(r.pid)) { kids.add(r.pid); grew = true; } }
  const rend = rows.filter((r) => kids.has(r.pid) && /--type=renderer/.test(r.cmd)).sort((a, b) => b.cpu - a.cpu);
  return rend[0]?.pid;
}
function startXct () {
  const pid = busiestRenderer();
  if (!pid) { onLine("[j2d] xctrace: no renderer found"); return { failed: true }; }
  const out = join(outdir, XCPROF ? "profile.trace" : "counters.trace");
  const xopts = [];
  if (XC_MODE && !XCPROF) {
    const f = join(outdir, "xc-options.json");
    /* the whole object `xctrace record --show-recording-options` prints: a partial one fails to load ("missing") */
    writeFileSync(f, JSON.stringify({ "CPU Counters": { allEventsAndFormulas: [], configurationType: { guided: {} }, countingLevel: "EL0",
      pmiEventAliasOrMnemonic: "", pmiThreshold: 1000000, processBucketSize: 10, sampleByTime: !/_sampling$/.test(XC_MODE),
      selectedCountingMode: { analysisMode: "bottleneck", countingMode: XC_MODE }, useDebuggingInformation: false,
      useHighFrequencyForGuidedMode: false, useHighFrequencyForManualMode: false } }));
    xopts.push("--recording-options", f);
  }
  const p = spawn("xcrun", ["xctrace", "record", "--template", XCPROF ? "Time Profiler" : "CPU Counters", ...xopts, "--attach", String(pid), "--output", out, "--no-prompt"],
    { stdio: ["ignore", "pipe", "pipe"], detached: true });
  let tail = ""; p.stdout.on("data", (d) => { tail += d; }); p.stderr.on("data", (d) => { tail += d; });
  const st = { p, pid, out, exited: false, tail: () => tail.slice(-400) };
  p.on("exit", () => { st.exited = true; });
  onLine(`[j2d] xctrace: attached to renderer ${pid}`);
  return st;
}
/* --demote-at-warmup (darwin, browser arms): the E-core proxy without its warm-up. The browser runs unclamped (give it the
 * plain CHROME_BIN, not a `taskpolicy -c` wrapper) through boot and the warm-up; at the bench's `[bench] warmup` line every
 * process in its tree goes to PRIO_DARWIN_BG (`taskpolicy -b -p`), which on Apple silicon runs it on the E-cores only. The
 * timing window is then the small-cache proxy while the JIT warms up at P-core speed: its tier settles by consolidation's
 * test (~+130 s) rather than CONSOL_DEADLINE_S, so this measures E-core execution of P-core-warmed code, not an E-core
 * machine's own warm-up (findings M91). Read kcaps' GHz column to confirm the window ran at the E-cores' clock. */
const DEMOTE = args.includes("--demote-at-warmup");
if (DEMOTE && process.platform !== "darwin") { console.error("--demote-at-warmup is darwin-only"); process.exit(1); }
let demoted = false;
let demotedWall = null;
function demoteTree () {
  demoted = true; demotedWall = Date.now();
  const rows = execSync("ps -Ao pid=,ppid=", { encoding: "utf8" }).split("\n").map((l) => l.trim().split(/\s+/).map(Number)).filter((r) => r.length === 2);
  const tree = new Set([perf.pid]);
  for (let grew = true; grew;) { grew = false; for (const [p, pp] of rows) if (tree.has(pp) && !tree.has(p)) { tree.add(p); grew = true; } }
  let ok = 0; const bad = [];
  for (const p of tree) { try { execSync(`taskpolicy -b -p ${p}`, { stdio: "ignore" }); ok++; } catch { bad.push(p); } }
  onLine(`[j2d] demoted ${ok} of ${tree.size} browser processes to PRIO_DARWIN_BG (E-cores)${bad.length ? `; failed: ${bad.join(" ")}` : ""}`);
}
function stopXct () { if (xct?.p && !xct.stopping) { xct.stopping = true; try { xct.p.kill("SIGINT"); } catch { } } }

// ---------------------------------------------------------------- the workload command
let server = null, cmd, env = { ...process.env }, url = null;
const HS = /^hs\d+$/.test(arm);
if (HS && MC) {
  const cpFile = join(ARMS(), MCD, "cp-jvm.txt");   // wj bench/mctick/build, wj bench/mcgen/build
  if (!existsSync(cpFile)) { console.error(`no ${cpFile}: run wj bench/${MCD}/build`); process.exit(1); }
  const javaHome = need(`JAVA_HOME_${arm.slice(2)}`, `the ${arm} arm`);
  const agent = join(ARMS(), "jvmti", "libj2dagent.so");
  const save = join(cfg("WJ_STATE"), "native", opt("stage", "sa262n"), "template", "saves", "New World");
  cmd = [...pinPrefix(CPUS), join(javaHome, "bin", "java"), "-Xmx4g",
    ...(ATTR && SET === "A" ? ["-XX:+UnlockDiagnosticVMOptions", "-XX:+DebugNonSafepoints",
      `-agentpath:${agent}=${join(outdir, "j2dagent.txt")}`] : []),
    `-Dmctick.world=${save}`, `-Dmctick.work=${join(outdir, "work")}`,
    ...args.flatMap((x, i) => x === "--jprop" ? [`-D${args[i + 1]}`] : []),
    "-cp", readFileSync(cpFile, "utf8").trim(), MAIN, ...PROG_ARGS];
} else if (CLR) {
  const envFile = join(ARMS(), CLR), java = join(dirname(envFile), "jre", "bin", "java");
  const q = (x) => `'${String(x).replace(/'/g, "'\\''")}'`;
  if (!MC) {   // jbox2d: the jar (as the HotSpot arms run it), or its ikvmc'd DLL through j2dhost (CLR_STATIC)
    const jar = join(ARMS(), "j2d", "bench.jar"), host = join(dirname(envFile), "jre", "bin", "j2dhost.dll");
    if (!existsSync(envFile) || !existsSync(CLR_STATIC ? host : java) || !existsSync(jar)) { console.error(`no ${envFile}, ${CLR_STATIC ? host : java} or ${jar}`); process.exit(1); }
    cmd = [...pinPrefix(CPUS), "bash", "-c", `. ${q(envFile)} && exec `
      + (CLR_STATIC ? `"$DOTNET_ROOT/dotnet" ${q(host)}` : `${q(java)} -jar ${q(jar)}`) + ` ${PROG_ARGS.join(" ")}`];
  } else {
  const cpFile = join(ARMS(), MCD, "cp-jvm.txt");
  if (!existsSync(cpFile)) { console.error(`no ${cpFile}: run wj bench/${MCD}/build`); process.exit(1); }
  if (!existsSync(envFile) || !existsSync(java)) { console.error(`no ${envFile} or ${java}: see native/mcnative.sh --ikvm`); process.exit(1); }
  const save = join(cfg("WJ_STATE"), "native", opt("stage", "sa262n"), "template", "saves", "New World");
  cmd = [...pinPrefix(CPUS), "bash", "-c", `. ${q(envFile)} && exec ${q(java)} -Xmx4g ${q(`-Dmctick.world=${save}`)} `
    + `${q(`-Dmctick.work=${join(outdir, "work")}`)} -cp ${q(readFileSync(cpFile, "utf8").trim())} ${MAIN} `
    + PROG_ARGS.join(" ")];
  }
} else if (HS) {
  const jar = join(ARMS(), "j2d", "bench.jar");   // wj bench/jbox2d/build (its classes are byte-identical to ikvmcraft's public/bench.jar)
  if (!existsSync(jar)) { console.error(`no ${jar}: run wj bench/jbox2d/build`); process.exit(1); }
  const javaHome = need(`JAVA_HOME_${arm.slice(2)}`, `the ${arm} arm`);
  const agent = join(ARMS(), "jvmti", "libj2dagent.so");   // built by j2d/jvmti/build.sh
  /* j2d/jvmti/j2dagent: code bytes + inlining-aware pc maps at nmethod load, for j2d/hsledger.py. NOT
   * -XX:+PrintAssembly: that disassembles on the compiler thread and delays C2 -- JDK 21 read 0.50 ms/step under it
   * against 0.36 without, 69% of the window outside compiled code. The agent's cost is not measurable. */
  cmd = [...pinPrefix(CPUS), join(javaHome, "bin", "java"),
    ...(ATTR && SET === "A" ? ["-XX:+UnlockDiagnosticVMOptions", "-XX:+DebugNonSafepoints",
      `-agentpath:${agent}=${join(outdir, "j2dagent.txt")}`] : []),
    "-jar", jar, ...(opt("schedule") ? SCHED.map(String) : [])];
} else {
  if (arm === "ours") {
    // --base: another ikvmcraft dev server, e.g. rvcmp/jdk8's :5022 serving a saved IKVM flavor
    url = `${(opt("base") || serveUrl()).replace(/\/$/, "")}/?bench` + (ATTR ? "&wj.MONO_WASM_JIT_ORIGIN=1&wj.MONO_WASM_JIT_CAPTURE=1" : "")
      + args.flatMap((x, i) => x === "--knob" ? [`&wj.${args[i + 1]}`] : []).join("")   // --knob K=V (ours)
      + args.flatMap((x, i) => x === "--jprop" ? [`&jprop.${args[i + 1]}`] : []).join("")   // --jprop K=V: a Java system property (ours; -D on the JVM arms)
      + (MC && !args.some((x, i) => x === "--knob" && /^MONO_WASM_JIT_B4_QUIET=/.test(args[i + 1] || "")) ? "&wj.MONO_WASM_JIT_B4_QUIET=0" : "")
      + (MC ? `&jar=${MCD}.jar&jprop.mctick.world=${encodeURIComponent("/libsdl/minecraft/saves/New World")}`
          + `&jprop.mctick.work=${encodeURIComponent("/tmp/mctick")}&jprop.mctick.noexit=true`
          + (GEN ? `&jprop.mcgen.warmup=${SCHED[0]}&jprop.mcgen.chunks=${SCHED[1]}&jprop.mcgen.batches=${SCHED[2]}`
            : `&jprop.mctick.warmup=${SCHED[0]}&jprop.mctick.batchTicks=${SCHED[1]}&jprop.mctick.batches=${SCHED[2]}`)
          + (GEN_STATUS ? `&jprop.mcgen.status=${GEN_STATUS}` : "")
        : (opt("schedule") ? `&jprop.bench.warmup=${SCHED[0]}&jprop.bench.batchSteps=${SCHED[1]}&jprop.bench.batches=${SCHED[2]}` : "")
          + (opt("jar") ? `&jar=${encodeURIComponent(opt("jar"))}` : ""));   // --jar FILE: another jar from public/ (ours)
  } else {
    const port = 8000 + Math.floor(Math.random() * 900);
    server = spawn("node", [tool("serve-coep.mjs"), CJ ? `${join(HERE, "cheerpj")}:${join(ARMS(), "cheerpj")}` : (opt("tv-dir") || TEAVM_DIRS[arm]()), String(port)],
      { stdio: "ignore" });
    url = CJ ? `http://localhost:${port}/index.html?v=${CJ[2]}&gc=${CJ[1] ? 1 : 0}&loader=${opt("cj-loader", "5.0")}`
        + (opt("schedule") ? `&args=${SCHED.join(",")}` : "")
      : MC ? `http://localhost:${port}/mctick.html?args=${PROG_ARGS.join(",")}`
      : `http://localhost:${port}/teavm-wasm-fixed.html` + (TEAVM_ARGS.has(arm) && opt("schedule") ? `?args=${SCHED.join(",")}` : "");
    await sleep(800);
  }
  /* mctick on ours needs the 262n seed's OPFS (26.2's jars and the save): a reflink copy beside the run, never on /tmp
   * (lib/mcdrive.mjs seedProfile). Everything else gets an empty profile. */
  const prof = MC && arm === "ours" ? seedProfile(join(outdir, "profile"), { seed: "262n" })
    : mkdtempSync(join(tmpdir(), "wj-j2d-"));   // the wj- prefix is how preflight and reap recognise a harness browser
  /* lib/browser.mjs launchChrome's flag set (kept in step with mcdrive.mjs launchGame), plus --perf-prof for the
   * jitdump (code bytes for every compiled wasm function, which the ledger matches against d8). */
  cmd = [...pinPrefix(CPUS), process.env.CHROME_BIN || "/usr/bin/chromium",
    "--headless=new", "--remote-debugging-port=0", `--user-data-dir=${prof}`,
    "--no-first-run", "--no-default-browser-check", "--mute-audio", "--disable-dev-shm-usage", "--ignore-certificate-errors",
    "--no-sandbox", "--unlimited-storage", "--disable-extensions", "--disable-component-extensions-with-background-pages",
    "--disable-sync", "--disable-background-networking", "--disable-client-side-phishing-detection",
    "--disable-background-timer-throttling", "--disable-renderer-backgrounding", "--disable-backgrounding-occluded-windows",
    "--ignore-gpu-blocklist", "--use-gl=angle", `--use-angle=${angleBackend()}`,
    `--js-flags=--stack-trace-limit=64,--no-logfile-per-isolate,--logfile=+${XCPROF || XC_JIT ? ",--perf-basic-prof" : ""}${XCPROF_JIT || XC_JIT ? `,--perf-prof,--perf-prof-path=${outdir}` : ""}${opt("js-flags-extra") ? "," + opt("js-flags-extra") : ""}${PERF && JITDUMP && (SET === "A" || SET === "C" || SET === "CM" || SET === "D" || SET === "F" || SET === "U" || SET === "L" || SET === "EM" || SET === "EL" || SET === "ES" || SET === "EI" || SET === "EB" || SET === "EW" || SET === "W" || SET === "LL" || SET === "M3" || SET === "LB") ? `,--perf-prof,--perf-prof-path=${outdir}` : ""}`,  // jitdump only where a by-function reader needs it (A, C's call-site census, D's stalls by function, EB's mispredicts by function: fe/cycfn --event; EW and W, whose STLB-miss forms fe/emiss decodes from it, were missing until 2026-12-15); the logfile pair stops --perf-prof's implied --log writing isolate-*.log into the cwd (lib/mcdrive.mjs launchGame)
    "about:blank"];
  delete env.WAYLAND_DISPLAY; delete env.XDG_SESSION_TYPE;
  env.__J2D_PROFILE = prof;
}

const perfArgs = PERF ? ["record", "-q", "-k", "1", ...(SET === "L" ? ["-j", "any_call,u"] : SET === "LB" ? ["-j", "any,u"] : []), ...(SET === "EM" || SET === "EL" || SET === "ES" || SET === "EI" || SET === "EW" || SET === "W" || SET === "LL" || SET === "M3" ? ["-d"] : []), ...(SET === "LL" ? ["-W"] : []), ...PERF_EXTRA, "-e", EVENTS.join(","), "-o", join(outdir, "perf.data"), "--", ...cmd] : cmd;
const exe = PERF ? "perf" : perfArgs.shift();
writeFileSync(join(outdir, "cmd.txt"), [exe, ...perfArgs].join(" ") + "\n");
// detached: perf and the workload get their own process group, so the teardown signals exactly them. cwd outdir: the
// native arms' Minecraft writes logs/ into its cwd.
const perf = spawn(exe, perfArgs, { env, cwd: outdir, detached: true, stdio: ["ignore", "pipe", "pipe"] });
let perfErr = "", exited = false;
perf.on("exit", () => { exited = true; });

const t0 = Date.now();
/* --codemaps S (linux): every S seconds, the busiest renderer's executable mappings and VmData into codemaps.jsonl, with
 * the last batch seen. V8 gives every NativeModule its own code space (one `rwxp` mapping on x64 Linux, findings 2026-12-05
 * "THP is not the iTLB asymmetry"), so a count that only grows across re-frames says superseded JIT modules are not freed;
 * read it beside the run's [wasm-jit modfree] line (instance references per pthread). */
const CODEMAPS = Number(opt("codemaps", 0));
let codemapsTimer = null;
if (CODEMAPS > 0 && process.platform === "linux") {
  const f = join(outdir, "codemaps.jsonl");
  codemapsTimer = setInterval(() => {
    try {
      const pid = busiestRenderer();
      if (!pid) return;
      let rwx = 0, rwxKb = 0, xv8 = 0;
      for (const l of readFileSync(`/proc/${pid}/maps`, "utf8").split("\n")) {
        const m = l.match(/^([0-9a-f]+)-([0-9a-f]+) (\S{4}) /);
        if (!m) continue;
        if (m[3] === "rwxp") { rwx++; rwxKb += (parseInt(m[2], 16) - parseInt(m[1], 16)) / 1024; }
        if (m[3][2] === "x" && /\[anon:v8\]/.test(l)) xv8++;
      }
      const vd = readFileSync(`/proc/${pid}/status`, "utf8").match(/^VmData:\s+(\d+) kB/m);
      const bs = Object.keys(batchT).map(Number);
      appendFileSync(f, JSON.stringify({ t_s: Math.round((Date.now() - t0) / 100) / 10, pid, rwx_maps: rwx, rwx_kb: Math.round(rwxKb),
        x_anon_v8_maps: xv8, vmdata_kb: vd ? Number(vd[1]) : null, batch: bs.length ? Math.max(...bs) : 0 }) + "\n");
    } catch { }
  }, CODEMAPS * 1000);
}
if (HS || CLR) {
  let buf = "";
  const feed = (d) => { buf += d.toString(); let k; while ((k = buf.indexOf("\n")) >= 0) { onLine(buf.slice(0, k)); buf = buf.slice(k + 1); } };
  perf.stdout.on("data", feed);
  perf.stderr.on("data", (d) => { perfErr += d.toString(); feed(d); });
  while (!done && !exited && Date.now() - t0 < TIMEOUT) await sleep(100);
} else {
  perf.stdout.on("data", (d) => { perfErr += d.toString(); });
  const wsUrl = await new Promise((resolve, reject) => {
    const tm = setTimeout(() => reject(new Error("no CDP endpoint")), 30000);
    perf.stderr.on("data", (d) => {
      perfErr += d.toString();
      const m = perfErr.match(/ws:\/\/[^\s]+/);
      if (m) { clearTimeout(tm); resolve(m[0]); }
    });
  }).catch((e) => { failed = e.message; return null; });
  if (wsUrl) {
    const conn = await connect(wsUrl);
    const sid = await attachPage(conn);
    consoleTap(conn, sid, onLine);
    /* Workers' uncaught exceptions with their stacks (2026-11-23: three mctick runs died of "worker sent an error! ...
     * memory access out of bounds", which the page's ErrorEvent reports without one). Runtime only, no Debugger. */
    conn.on((m) => {
      if (m.method === "Target.attachedToTarget" && m.params?.targetInfo?.type === "worker") {
        const ws = m.params.sessionId;
        conn.send("Runtime.enable", {}, ws).catch(() => { });
        conn.send("Runtime.runIfWaitingForDebugger", {}, ws).catch(() => { });
      } else if (m.method === "Runtime.exceptionThrown" && m.sessionId && m.sessionId !== sid) {
        const d = m.params?.exceptionDetails;
        onLine(`[worker-exception] ${(d?.exception?.description || d?.text || "").replace(/\n/g, " | ").slice(0, 4000)}`);
      }
    });
    await conn.send("Target.setAutoAttach", { autoAttach: true, waitForDebuggerOnStart: false, flatten: true }, sid).catch(() => { });
    await conn.send("Runtime.enable", {}, sid);
    await conn.send("Page.enable", {}, sid);
    await conn.send("Page.navigate", { url }, sid);
    if (XCT && !MC && !xct) { await sleep(1500); xct = startXct(); }   // after the renderer for the page exists
    /* Since ikvmcraft 246560a (R514) ?bench boots through the launcher like the game: nothing runs until Play. The version
     * typed is irrelevant (?bench skips the Minecraft download check and runs bench.jar). */
    if (arm === "ours")
      await driveLauncher(conn, sid, MC ? "262n" : "mcsr", { log: onLine }).catch((e) => { failed = `launcher: ${e.message}`; });
    let dumps = 0;
    while (!done && !failed && Date.now() - t0 < TIMEOUT) {
      /* stall watchdog: once the bench has printed, 120 s without a [bench] / [mctick] line is a dead run (a worker
       * trap leaves the page alive and silent until TIMEOUT) */
      if (faultWall && Date.now() - Math.max(lastProgress, faultWall) > FAULT_GRACE_MS) { failed = `fault ${faults[0].cls}: ${faults[0].key} (no bench progress for ${Math.round((Date.now() - lastProgress) / 1000)} s after it)`; break; }
      if (lastProgress && Date.now() - lastProgress > 120000) { failed = `stall: no bench progress for ${Math.round((Date.now() - lastProgress) / 1000)} s`; break; }
      while (heapQueue.length && heapExpr) {
        const b = heapQueue.shift();
        const r = await conn.send("Runtime.evaluate", { expression: heapExpr, returnByValue: true, awaitPromise: true }, sid);
        const v = r.result?.value;
        if (typeof v === "string" && v.startsWith("{\"heapmap\"")) {
          writeFileSync(join(outdir, "heapmap.json"), v);
          onLine(`[j2d] heapmap at batch ${b}: ${JSON.stringify(JSON.parse(v).stats)}`);
        } else onLine(`[j2d] heapmap at batch ${b} failed: ${typeof v === "string" ? v.slice(0, 200) : JSON.stringify(r.__error ?? r.exceptionDetails ?? r.result)}`);
      }
      while (dumpQueue.length) {   // dump from here, not the console callback: the RPC needs the loop
        const b = dumpQueue.shift();
        const r = await conn.send("Runtime.evaluate", { expression: "globalThis.dumpWasmJit ? (globalThis.dumpWasmJit(), 1) : 0", returnByValue: true }, sid);
        onLine(`[j2d] dumpWasmJit at batch ${b}: ${r.result?.value ?? JSON.stringify(r.__error)}`); dumps++;
      }
      await sleep(50);
    }
    if (DUMPS && dumps === 0 && done) dumpQueue.push("end");   // a --jar run prints no batch lines: dump once at its end
    while (dumpQueue.length) {
      const b = dumpQueue.shift();
      const r = await conn.send("Runtime.evaluate", { expression: "globalThis.dumpWasmJit ? (globalThis.dumpWasmJit(), 1) : 0", returnByValue: true }, sid);
      onLine(`[j2d] dumpWasmJit at batch ${b}: ${r.result?.value ?? JSON.stringify(r.__error)}`); dumps++;
    }
    await sleep(DUMPS ? 3000 : 500);   // the dump's console lines arrive asynchronously
    try { conn.close(); } catch { }
  }
}

// ---------------------------------------------------------------- the counters capture: stop it before the browser goes
if (xct?.p) {
  stopXct();
  for (let i = 0; i < 1200 && !xct.exited; i++) await sleep(100);   // saving a long capture takes a while
  if (!xct.exited) { try { process.kill(-xct.p.pid, "SIGKILL"); } catch { } }
}
// ---------------------------------------------------------------- teardown: the whole group, then wait for perf
try { process.kill(-perf.pid, "SIGINT"); } catch { }
for (let i = 0; i < 300 && !exited; i++) await sleep(100);
if (!exited) { try { process.kill(-perf.pid, "SIGKILL"); } catch { } await sleep(500); }
if (codemapsTimer) clearInterval(codemapsTimer);
if (server) server.kill("SIGKILL");
// a failed mctick run keeps its seed copy: it holds the OPFS state at the failure (lib/mcdrive.mjs reapProfile)
if (env.__J2D_PROFILE && !(MC && (failed || checksum === null))) rmSync(env.__J2D_PROFILE, { recursive: true, force: true });
/* macOS leftovers (2026-11-23: 39 GB of them filled the disk): xctrace's temporary .ktrace, which outlives a SIGINTed
 * recording, and the code-sign clone Chrome makes of itself at launch and removes only on a clean exit. Only what this run
 * created (born after t0), and no clone a live process runs from. */
if (IS_DARWIN) {
  const T = tmpdir(), X = join(dirname(T.replace(/\/$/, "")), "X", "com.google.Chrome.code_sign_clone");
  let ps = ""; try { ps = execSync("ps -axo command=", { encoding: "utf8", maxBuffer: 64 << 20 }); } catch { }
  const mine = (f) => { try { return statSync(f).birthtimeMs >= t0 - 5000; } catch { return false; } };
  try { for (const n of readdirSync(T)) if (/^instruments.*\.ktrace$/.test(n) && mine(join(T, n)) && !/xctrace (record|export)/.test(ps)) rmSync(join(T, n), { recursive: true, force: true }); } catch { }
  try { for (const n of readdirSync(X)) if (n.startsWith("code_sign_clone.") && mine(join(X, n)) && !ps.includes(n)) rmSync(join(X, n), { recursive: true, force: true }); } catch { }
}
log.end();

/* CheerpJ flushes System.out only when the Java thread yields -- in this bench, at exit -- so every batch line arrives
 * at once and its arrival time says nothing. Rebuild the boundaries backwards from the checksum line (printed right after
 * the last batch) with the bench's own batch durations: batchT[i] = end of batch i. The error is the checksum + flush +
 * CDP latency (~ms against a multi-second window), and it shifts the window EARLIER, into batch WA's steady state. */
if (CJ && checksum !== null && batchT[WB]) {
  const tEnd = batchT[WB];
  for (let i = WB, t = tEnd; i >= 1 && batchMs[i] !== undefined; t -= batchMs[i] / 1000, i--) batchT[i] = t, batchT[i - 1] = t - batchMs[i] / 1000;
}
const steps = (WB - WA) * SCHED[1];
const ok = done && batchT[WA] && batchT[WB] && (checksum !== null || stoppedEarly);
const win = {
  bench: BENCH, arm, set: SET, attr: ATTR, perf: PERF, cpus: CPUS, ok: Boolean(ok), checksum, stopped_early: stoppedEarly, mean_ms_per_step: mean,
  window: ok ? [batchT[WA], batchT[WB]] : null, steps, schedule: SCHED, window_batches: [WA, WB],
  // the bench's own timing of the windowed batches (WA+1..WB)
  window_ms_per_step: ok ? Array.from({ length: WB - WA }, (_, i) => batchMs[WA + 1 + i]).reduce((s, v) => s + v, 0) / steps : null,
  batch_ms: batchMs, batch_wall_ms: batchWall, failed,   // batch_wall_ms: Date.now() at each batch line -- fe/xcprof.py --from-ms / --to-ms
  perf_stderr_tail: perfErr.slice(-600),
  /* settled before the window opened (null: no settle line -- a TeaVM arm, or CONSOL off); with --demote-at-warmup, before the
   * demotion too, or the window measured a layout still being framed */
  consol: consol ? { ...consol, before_window: ok ? consol.wall_ms < batchWall[WA] : null, before_demote: demotedWall ? consol.wall_ms < demotedWall : null } : null,
  demoted_wall_ms: demotedWall,
  faults,
};
if ((XCPROF || XC_JIT) && xct?.pid) {   // V8's map for the renderer, beside the capture; every map this browser wrote leaves /tmp
  const pm = `/tmp/perf-${xct.pid}.map`;
  if (existsSync(pm)) execSync(`cp ${JSON.stringify(pm)} ${JSON.stringify(join(outdir, "perf.map"))}`);
  /* the renderer's jitdump is the one fe/xchot.py reads; the browser's other processes wrote small ones beside it */
  if ((XCPROF_JIT || XC_JIT) && existsSync(join(outdir, `jit-${xct.pid}.dump`))) {
    execSync(`mv ${JSON.stringify(join(outdir, `jit-${xct.pid}.dump`))} ${JSON.stringify(join(outdir, "jit.dump"))}`);
    for (const f of readdirSync(outdir).filter((f) => /^jit-\d+\.dump$/.test(f))) rmSync(join(outdir, f));
  }
  for (const f of readdirSync("/tmp").filter((f) => /^perf-\d+\.map$/.test(f))) {
    const fp = join("/tmp", f); try { if (statSync(fp).mtimeMs >= t0 - 1000) rmSync(fp); } catch { }
  }
}
if (XCPROF && xct?.out && existsSync(xct.out) && existsSync(join(outdir, "perf.map")) && ok) {
  try {
    const txt = execSync(`python3 ${JSON.stringify(join(HERE, "..", "fe", "xcprof.py"))} ${JSON.stringify(xct.out)} ${JSON.stringify(join(outdir, "perf.map"))} --incl --top 80 --from-ms ${batchWall[WA]} --to-ms ${batchWall[WB]}`, { encoding: "utf8", maxBuffer: 1 << 26 });
    writeFileSync(join(outdir, "xcprof.txt"), txt);
    win.xcprof = txt.split("\n").slice(0, 12).join("\n");
  } catch (e) { win.xcprof = `error: ${String(e.message || e).slice(0, 300)}`; }
} else if (!XCPROF && xct?.out && existsSync(xct.out) && ok) {
  try {
    /* --by-pairs: xctrace.py returns its top rows, and ranked by extrapolated cycles a thread with a few clean pairs can
     * push the bench thread out of them (M91 e22 bm4-b) */
    const r = JSON.parse(execSync(`python3 ${JSON.stringify(join(HERE, "..", "fe", "xctrace.py"))} ${JSON.stringify(xct.out)} --json --by-pairs --from-ms ${batchWall[WA]} --to-ms ${batchWall[WB]}`, { encoding: "utf8", maxBuffer: 1 << 26 }));
    /* the bench thread: the most clean pairs (a short-lived worker can sort first; 2026-11-23, Chrome 158) */
    const b = (r.threads || []).reduce((m, t) => (!m || (t.pairs || 0) > (m.pairs || 0) ? t : m), null);
    /* its totals are the clean sums scaled by 1 / coverage, so a capture that sampled almost nothing extrapolates to
     * anything: bm4-b's best thread covered 0.03% of the window and read 178 M instructions a tick at IPC 3.2. A bench
     * thread runs the whole window (~0.95); under half is a failed capture, not a number. */
    const XCT_MIN_COVERAGE = 0.5;
    const bad = b && !(b.coverage >= XCT_MIN_COVERAGE);
    win.xct = { renderer: xct.pid, ...r, per: b && !bad ? { instructions: b.instructions / steps, cycles: b.cycles / steps, ipc: b.ipc, thread: b.thread, covered_s: b.span_s,
      coverage: b.coverage, window_s: (batchWall[WB] - batchWall[WA]) / 1000 } : null,
      ...(bad ? { error: `capture incomplete: the bench thread's clean pairs cover ${(100 * (b.coverage || 0)).toFixed(2)}% of the window (< ${100 * XCT_MIN_COVERAGE}%)` } : {}) };
    /* the counting capture is 150-300 MB a run and window.json now holds what it says: drop it unless asked to keep it
     * (--keep-trace, or a sampling mode, whose PCs fe/xcmiss.py reads) -- 2026-11-23, two full disks */
    if (b && !XC_JIT && !args.includes("--keep-trace") && !/_sampling$/.test(XC_MODE || "")) rmSync(xct.out, { recursive: true, force: true });
  } catch (e) { win.xct = { error: String(e.message || e).slice(0, 400), tail: xct.tail() }; }
} else if (xct) win.xct = { error: "no capture", tail: xct.tail?.() };
writeFileSync(join(outdir, "window.json"), JSON.stringify(win, null, 1) + "\n");
const dumps = existsSync(outdir) ? readdirSync(outdir).filter((f) => /^jit-\d+\.dump$/.test(f)) : [];
const sz = existsSync(join(outdir, "perf.data")) ? statSync(join(outdir, "perf.data")).size : 0;
console.log(`${arm} ${SET}: ${ok ? "ok" : "FAILED"} checksum ${checksum} mean ${mean} window ${win.window_ms_per_step?.toFixed(4)} ms/${UNIT}`
  + ` (${win.window ? (win.window[1] - win.window[0]).toFixed(2) : "?"} s) perf.data ${(sz / 1e6).toFixed(1)} MB, ${dumps.length} jitdump(s)`
  + (win.xct?.per ? ` | ${(win.xct.per.instructions / 1e6).toFixed(3)} M ins ${(win.xct.per.cycles / 1e6).toFixed(3)} M cyc /${UNIT} IPC ${win.xct.per.ipc?.toFixed(2)}` : win.xct?.error ? ` | xctrace: ${win.xct.error.slice(0, 120)}` : "")
  + (win.consol ? ` | consol +${win.consol.at_s}s${win.consol.by_deadline ? " (deadline)" : ""} ${win.consol.groups} groups`
    + (win.consol.before_window === false || win.consol.before_demote === false ? " AFTER THE WINDOW OPENED / THE DEMOTION: layout still framing" : "") : "")
  + (failed ? ` FAILED: ${failed}` : ""));
process.exit(ok ? 0 : 1);
