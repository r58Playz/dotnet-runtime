# bench/ -- the benchmarks' sources and the pinned TeaVM

Everything the cross-runtime benchmarks run is built from here; nothing comes from a TeaVM checkout's samples any more
(until 2026-11-18 the jbox2d sources and `ikvm-bench` lived in `$TEAVM_DIR/samples/benchmark`). Built artifacts go to
`$WJ_STATE/arms/`; `j2d/run` drives every arm.

```
bench/
  teavm-cli.sh        builds the pinned TeaVM into $WJ_STATE/arms/teavm-cli/ (see "TeaVM" below)
  teavm.sh            runs it: wj bench/teavm -t wasm -O 3 -p <cp> ... <main class>
  teavm-patch-edit.sh edit the newest TeaVM patch in teavm-cli.sh's worktree (begin / save)
  teavm-patches/      0001.. patches to TeaVM 9be5eca57, applied in order (each file says why and what codegen it touches)
  teavm-classlib/     JDK classes TeaVM's classlib lacks, compiled into its classlib module (single-threaded
                      java.util.concurrent, FileChannel, HexFormat, MessageDigest, ...; wjteavm.Background)
  jbox2d/             the jbox2d fixed-work kernel: src/ (Scene + drivers), web/, build.sh
  mctick/             Minecraft 26.2's server tick: src/ (all arms), src-jvm/, src-launch/ (ours), src-teavm/,
                      teavm-patch/ (build-time bytecode patches), web/, build.sh, build-teavm.sh
  mcgen/              Minecraft 26.2's world generation, over mctick's sources: src/ (all arms), src-jvm/, src-teavm/,
                      build.sh
  osr/                MONO_WASM_JIT_OSR's positive control: osrtest.jar (Java loops + a C# library), see "osr"
  vsb/                a store-buffer litmus for Java volatile under IKVM + the JIT (MONO_WASM_JIT_VOLATILE_LOAD), see "vsb"
  mathx/              an edge-value check for IKVM_MATH_INTRINSICS (floor / ceil and the bit counts), see "mathx"
  conform/            C# the JIT gets from .NET and IKVM but not from Java: checked arithmetic, stackalloc, structs, finally. `wj bench/conform/build`
                      runs it in Node against the served app, ~20 s
  coop/               threads, collections, files, fork and messages in a page without SharedArrayBuffer (WasmCoopThreads), and the same threads
                      on the ordinary runtime. `wj bench/coop/build [--threads]`, then `wj bench/coop/run [DIR]`: five configurations, ~40 s
  chaflip/            a late-flip litmus for CHA: a class that overrides a hot inlined call loads mid-run, see "chaflip"
  dnperf/             dotnet/performance's MicroBenchmarks in a browser page: chrome-engine.mjs (a BenchmarkDotNet
                      wasm engine), benchmark-main.mjs (BDN's main.mjs template + hooks), mt-shim/ (see "dnperf")
```

## jbox2d

`wj bench/jbox2d/build [--install]` writes `$WJ_STATE/arms/j2d/`: `bench.jar` (ours, HotSpot, CheerpJ; class files 52,
byte-identical to the jar the R180-R527 rounds ran, sha256 eabfcc8c... in ikvmcraft's `public/`) and `teavm-full/`,
`teavm-simple/` (TeaVM linear-memory wasm at optimization FULL / SIMPLE, the R180 arms A / B, schedule from
`?args=W,S,N`). `--install` copies the jar to ikvmcraft and the CheerpJ arm. Run: `wj j2d/run tvfull|tvsimple|hs25|ours
<outdir> --schedule 600,200,60 --window-batches 40,60 --no-perf` (the R440 protocol). Checksum after 12,600 steps:
`-8730375734842757503` on every arm.

## mctick

The server half of Minecraft 26.2 as a fixed-work benchmark: load the 262n save (peaceful), join the save's player
through vanilla's own spawn path (`PrepareSpawnTask`) on a connection that drops packets (`NullConnection`: it answers
keep-alives and chunk-batch acks as a client does), run ticks back to back, time batches. View and simulation distance
are the seed's (12, 12). A batch's time is the whole server thread between ticks (client packets, the tick, main-thread
and chunk tasks); `tick-only` is `tickServer` alone. The checksum (game time, chunk count, entities by type) is not
stable across runs: vanilla seeds its level RNGs from `System.nanoTime`. Gate a run on the end state instead: on 262n,
`overworld 2601 chunks`, `chunk packets 637`, ~250-265 entities, and `chunk origins: 841 full chunks: 841 from the
save, 0 regenerated` with every ring's entities loaded (2026-11-19, all three arms).

Every arm does the same work only because of two rules in `BenchServer` / `Mctick.Ticker`; keep them:

* **every queued main-thread task is due** (`BenchServer.shouldRun`). A real server runs its queue in the time left
  after a tick; this loop has none and never advances `nextTickTimeNanos`, so MinecraftServer held each task until it
  was 3 ticks old. ServerLevel runs entity deserialization on the server's queue, one chunk a run, and HotSpot (like
  ours, whose IO results also come from other threads) had loaded the entities of 197 of 841 full chunks after 600
  ticks, ~100 entities instead of ~250. On TeaVM every executor is the server thread, so `server.execute` ran inline
  and it loaded everything: the arms were measuring different worlds.
* **between ticks, drain until quiet** (TeaVM: background queue and server tasks alternate until the queue is empty,
  at most 64 rounds; `ticks whose between-tick drain hit its cap` should read 0 after loading). One pass per tick left
  every background -> main-thread hop to the next tick, and chunk loading took ~3x the ticks.

`wj bench/mctick/build [--install] [--no-teavm]` writes `$WJ_STATE/arms/mctick/`: `cp-jvm.txt` (HotSpot / CoreCLR:
client.jar + the vanilla libraries from the native stage `sa262n`), `mctick.jar` (ours: `?bench&jar=mctick.jar` on a copy
of the 262n seed, whose OPFS holds 26.2 and the save; `Launch` builds the class path there) and `teavm-full/`
(FULL); `wj bench/mctick/build-teavm -O 1` adds `teavm-simple/` (SIMPLE, the `tvsimple` arm), and
`python3 bench/mctick/split-teavm.py <a tvfull set-A, -D or -L run> [--inline-runtime] [--sp-global] [--mode M]` puts
TeaVM's code in OUR call layout and co-locates it (run any output with `wj j2d/run tvsplit --tv-dir DIR`): every Java
function the run executed in a module of its own (`--mode function`) or grouped (`class`, `edges`, `classedges`, `hot`,
`one`; `--cap` bytes), TeaVM's allocStack / type checks inlined into them (`--inline-runtime`), its stack pointer an
imported mutable global like our `s.p` (`--sp-global`). `wasmrw.py` is the rewriter it uses (decode, inline, move a
memory word into a global, install split functions in table 0); `lbredges.py` reads a set-L run (`--events L`: the
branch stack filtered to calls) into the edge and heat profiles `edges` / `classedges` / `hot` need.
`--js-flags-extra=--no-wasm-inlining` on `tvfull` turns V8's inliner off.
Run: `wj j2d/run ours|hs25|tvfull|tvsimple|tvsplit|clrrelink|clrclassic|clr <outdir> --bench mctick [--schedule W,S,N]` (default
6000,100,20, window 10,20; 2000,100,20 before 2026-11-20). `ours` gets `MONO_WASM_JIT_B4_QUIET=0` unless a `--knob` sets it:
with B4's quiet gate a run this short never frames a co-location group, and the game's Q60 window measures the framed
state (mctick, 2026-11-20, n=3: 13.06 -> 12.04 ms/tick, cycles -8.0%, both disjoint). Numbers for ours before that date
are WITHOUT co-location. The `clr*` arms are IKVM on native CoreCLR 10 with the same `cp-jvm.txt` (`$WJ_STATE/arms/
ikvm-clr10*`, see their READMEs): `clrrelink` is our IKVM configuration with a MonoMod relink backend, `clrclassic`
eager linking, `clr` our switches with generation 1 kept; they boot in ~3.5 min (join), so budget the timeout.

### The TeaVM arm

Same `src/` as the JVM arms, plus:

* **one thread, no coroutines.** TeaVM's linear-memory backend runs threads as coroutines and coroutine-transforms every
  method that can reach a suspending one. Minecraft reached them through `BlockableEventLoop.waitForTasks`'s
  `Thread.yield`, `MinecraftServer.halt`'s `Thread.join` and a debug server's `Thread.sleep`: 94,471 methods would have
  been transformed. So executors post to one queue (`wjteavm.Background`, run between ticks by `Platform.drainBackground`
  where the JVM arms' pool threads run the same tasks concurrently), every blocking wait runs queued work until its
  condition holds, and `teavm-patch/PatchClasses.java` rewrites every `Thread.yield/sleep/join` and `Object.wait` in
  client.jar and the libraries into calls to that queue. TeaVM's `-Dwj.asyncReport` (patch 0004) must then report only
  `Object.monitorEnterWait`, which every single-threaded TeaVM program with `synchronized` has.
* **files and resources** come from `mctick-data.zip` (client.jar's `data/`, the lang files, `version.json`, the save),
  which the page hands to the module and `Platform.init` unpacks into TeaVM's in-memory file system; class-path
  resources are served from `/res/` (patch 0003).
* **shadows** (`src-teavm/`, ahead of client.jar on TeaVM's class path): a console slf4j logger (no log4j), netty's
  `PlatformDependent` / `RefCnt` / `TypeParameterMatcher` / `VarHandleByteBufferAccess` / `ByteBufUtil` allocator
  (netty's own sources, Apache 2.0, with the Unsafe / VarHandle / generic-reflection paths TeaVM cannot link replaced),
  OSHI's `SystemInfo`, an inert `jar` file system provider. Minecraft's own classes are changed only by bytecode patches
  at build time (`PatchClasses`, which documents each), so no Mojang code is in this repository.
* **heap**: `--max-heap 1600` MB. TeaVM's memory layout is int arithmetic and must fit in 2 GiB with the GC's tables.

## mcgen

### What it measures

World generation as the server runs it, on one thread, as a fixed-work benchmark (findings M94).

- Boot is mctick's: the 262n save, registries, `GenServer` (mctick's BenchServer), and no player.
- Then a corridor of fresh terrain is generated in +x from chunk (2500, 0), 16 chunks wide.
- A batch adds a loading ticket (`PLAYER_LOADING`: FULL, never ticking) to each chunk of the next column. It then runs
  server ticks and their tasks until every chunk of the column is FULL.
- That covers ChunkMap's whole pyramid: structure starts and references, biomes, noise, surface, carvers, features,
  light, spawn, full, and unloading behind the corridor.
- Untimed, after each batch: the column before last loses its tickets, the column is digested, and the band around the
  front is marked saved, so unloading chunks are never serialized or written.
- The per-unit figure is ms (or cycles) per FULL chunk.

### Building and running

- `wj bench/mcgen/build [--install] [--no-teavm]` writes `$WJ_STATE/arms/mcgen/`:
  - `classes/`, `cp-jvm.txt`;
  - `mcgen.jar` (Launch with `wjbench/mctick/main.txt` = Mcgen);
  - `teavm-full/` (mctick's build-teavm.sh with `--main wjbench.mctick.Mcgen --extra-src`).
- Run: `wj j2d/run ours|hs<N>|tvfull|clr* <dir> --bench mcgen --schedule W,16,N --window-batches A,B`.
  - The schedule is warm-up batches, chunks a batch, batches.
  - `--gen-status S` brings each batch only to status S (biomes, noise, surface, carvers, features, light, ...). The
    per-chunk cost of a step is the difference between two statuses' runs over the same columns; shift `--jprop
    mcgen.x0=` by the warm-up so every status's window covers the same columns.
  - `--jprop mcgen.digests=true` prints a digest a batch (ours, HotSpot).
- Protocol on the N100 proxy: `--schedule 200,16,45 --window-batches 5,45`. Ours' warm-up must outlast consolidation's
  settle (+200-280 s there). Read window.json's `consol`.

### One thread on every arm

- **TeaVM** already runs every executor on its one thread.
- **The JVM arms** (src-jvm `GenPool`):
  - Nothing can be put into a `net.minecraft` package: **client.jar is signed**, and the JVM refuses a class whose signer
    differs from its package's.
  - So `max.bg.threads=1` gives Util's background ForkJoinPool one worker, and that worker is parked inside a task of its
    own.
  - The bench thread runs the pool's queue through `ForkJoinPool.awaitQuiescence(0)`.
  - The IO pool keeps its threads, because worldgen joins IO futures.
  - `IOWorker.isOldChunkAround` joins a background task once a region. `Corridor.prewarm` fills that cache before each
    batch, on a helper thread, while the bench thread drains.
- Two traps:
  - `MinecraftServer.setAutoSave(false)` sets every level's `noSave`, and ChunkMap then never unloads.
  - A ticket below FULL keeps a chunk but does not generate it. `--gen-status` requests the status through
    `ChunkHolder.scheduleChunkGenerationTask`.

### Gate: the biome checksum

- `[bench] checksum` digests 4 x 4 x 4 noise-biome samples a chunk. It is equal across runs and arms at a given schedule
  (`6790577392584263798` at 200,16,45).
- `[mcgen] surface digest` is information only. Features that cross chunk borders land in generation order, and on the
  JVM arms IO completions arrive at their own times, so two HotSpot runs disagree.

### HotSpot and CoreCLR arms on another machine

- `build.sh --libs-dir DIR` builds the JVM class path from the jars in DIR instead of the stage's cp.txt. Use it where
  the stage names another user's home, as on the N100 proxy.
- `j2d/permethod.py` reads per-method cycles of an `--events EM` run of a JVM or CLR arm whose perf map was moved into the
  run directory:
  - HotSpot: `JAVA_TOOL_OPTIONS=-XX:+UnlockDiagnosticVMOptions -XX:+DumpPerfMapAtExit`;
  - CoreCLR: `DOTNET_PerfMapEnabled=1 DOTNET_EnableWriteXorExecute=0`, or every sample lands on CoreCLR's memfd double
    mapping;
  - macOS has no perf map: `-Dmcgen.codelist=<file>` writes HotSpot's compiled-method ranges.

## TeaVM

`teavm-cli.sh` pins **9be5eca57** (2026-02-24): TeaVM removed its linear-memory wasm backend in the next commit,
d83fab4ae ("Remove legacy Wasm and WASI backends"), so master and every release from 0.14.0 emit only wasm-gc, JavaScript
and C, and this pin is the newest linear-memory TeaVM there is. The build runs in a worktree of `$TEAVM_DIR` under
`$WJ_RUNS/.tmp/teavm-cli-src`, applies `teavm-patches/*.patch`, copies `teavm-classlib/` into the classlib module,
and repairs three defects of the shaded CLI jar at the pin (see the script). `BUILD.txt` beside the jar lists the
patches and hashes. The patches, in short:

| patch | what | codegen |
|---|---|---|
| 0001 | inverted null check in generic-reflection dependency linking (every program reaching generic reflection crashed the compiler) | none |
| 0002 | upstream's points-to memory fixes (55692a84a 9089fe100 00c0c9b6d bbc601ccb 7c35d97ec): mctick's analysis did not finish in 12 GB before | reachability / devirtualization may differ |
| 0003 | JDK methods TeaVM's classlib lacks; class-path resources from the VFS; UUID as the JDK's two longs | only where reached |
| 0004 | `-Dwj.asyncReport`: list reachable suspending methods with a caller chain | none |
| 0005 | reflection on the low-level target answers "none" instead of linking unimplemented natives; `Array.get/set` | only those methods |
| 0006 | vtable default-method resolution (still wrong upstream), `ConcurrentMap.computeIfAbsent`, upstream 7883fc417, `DecimalFormat` prefix-only negative pattern, no GC reference type for `WeakReference` on this target | where the old behaviour was wrong |
| 0007 | the low-level GC traces object monitors (header word) and re-encodes them when a Monitor moves (upstream fixed only the C target, f30b56fea) | the GC's own code |
| 0008 | `ServiceLoader` allocated its result with the service class instead of its array class: heap corruption | that runtime method |
| 0009 | low-level classlib: `getEnumConstants` returns an `E[]`, `RandomAccessFile` creates and no longer truncates (region files read back empty and every chunk regenerated, silently), `Path.of(URI)`, `Files.find`, default `Path` iterator / equals / resolve, `getSuperclass` | those methods |
| 0010 | a class initializer initializes its nearest initializing superclass first (JLS 12.4.2): "Duplicate id value for 0!" | one call per class initializer |
| 0011 | FULL: the inliner's devirtualization did not count the SPECIAL calls it created, so a method could lose its program while called; a declared method without a program is now `unreachable` (was an empty body: invalid wasm for `BlockStateBase.isAir`) and the build prints `wj: methods declared without a program: N` (1 on mctick, `OptionalLong.isPresent`, unreferenced) | methods wrongly dropped are emitted |
| 0012 | `ClassInitElimination` took an interface call as proof the interface was initialized; at FULL an inlined `Hopper.getSuckAabb()` then read `SUCK_AABB` before `Hopper.<clinit>` (NPE on the first hopper tick) | interface init checks after an interface call are kept |

After changing any of them: `wj bench/teavm-cli --force`, then rebuild the arms (`wj bench/jbox2d/build`,
`wj bench/mctick/build`).

**Variants** are experiments on TeaVM itself, kept apart from the reference arm. `wj bench/teavm-cli --variant NAME`
applies `teavm-variants/NAME/*.patch` after 0001-0012 and writes `$WJ_STATE/arms/teavm-cli-NAME/` (its own worktree,
`teavm-cli-src-NAME`); `wj bench/mctick/build-teavm --variant NAME` builds the mctick arm with that jar into
`$WJ_STATE/arms/mctick/teavm-full-NAME/`, which `j2d/run tvfull ... --tv-dir <that dir>` runs. Build a control variant from
the same tree too: the 2026-11-23 reference arm and a 2026-12-04 build of the same patches differ by 940 KB outside the code
section. Each patch file starts with a paragraph saying what it changes and in which generated code.

| variant | what | result |
|---|---|---|
| `seg` | sgen marksweep's layout: objects up to 8 KB bump-allocated in 64 KB blocks of one size class (23 classes) | mctick on Gracemont: L1D misses +7%, field miss rate 6.4 -> 7.5%, cycles level (g52, findings "tvseg") |
| `gccount` | stock allocation plus `seg`'s collection counter: its control | |

## dnperf

dotnet/performance's MicroBenchmarks, run by BenchmarkDotNet as that repo's CI runs them, with every wasm arm in the pinned
Chrome instead of d8 / node (findings M96, `runs/2026-12-06-dnperf`, whose `run-arm.sh` is the launcher and names each
arm's SDK, packs and knobs). Pass BDN

```
--wasmEngine <bench/dnperf/chrome-engine.mjs> --wasmMainJsTemplate <bench/dnperf/benchmark-main.mjs>
```

and for a multithreaded mono runtime (ours) `--msbuild-arguments /p:WasmEnableThreads=true
/p:CustomAfterMicrosoftCommonTargets=<bench/dnperf/mt-shim/BdnMtShim.targets>` with `WJB_MT_SHIM=1`: BDN's main.mjs
delivers host messages through a synchronous JSExport, which a multithreaded runtime refuses on the page thread.
chrome-engine.mjs's header lists its environment (`WJB_RUNTIME_OPTIONS`, `WJB_ENV`, `WJB_CONFIG`, `WJB_JIT_DUMP`,
`WJB_TRACE`, ...). Two traps it documents: CoreCLR's per-assembly R2R deadlocks the page at load unless
`WJB_CONFIG={"maxParallelDownloads":4}`, and the page clock is 5 us granular, so BDN's pilot overflows on near-empty
cases (`Operations < 0` in a case's pilot measurements: not a measurement).

## osr

`wj bench/osr/build [--install]` writes `$WJ_STATE/arms/osr/osrtest.jar` and `expected.txt` (build.sh's header has the
details). Every phase is a loop whose activation outlives a tier change -- interpreter -> JIT, tier 1 -> tier 2, loops
inside try / catch / finally, and generic C# shapes (struct locals with references, Span, a generic instantiation, ref
locals, a struct return, foreach, using) in osrcs.dll, run by AppDomain.ExecuteAssembly. Run it with
`wj j2d/run ours <dir> --jar osrtest.jar --no-perf --no-attr --dumps --window-batches 1,13` (add
`--knob MONO_WASM_JIT_OSR=0` for the control arm): the checksum and every `[osr-cs]` line must equal expected.txt, and
`[wasm-jit osr]` counts the transfers and names the first refusals.

## mathx

`wj bench/mathx/build [--install]` writes `$WJ_STATE/arms/mathx/mathx.jar`. Each batch hashes `Math` / `StrictMath`
`floor` / `ceil` and `Integer` / `Long` `numberOfTrailingZeros` / `numberOfLeadingZeros` / `bitCount` over fixed edge
values and pseudo-random inputs (raw bit patterns with NaNs and subnormals, every magnitude, halves). The checksum is the
hash, so it must equal HotSpot's: -9079374641702988230 at the defaults (200,000 inputs, 20 batches; JDK 21 and 25, JIT
and `-Xint` agree, 2026-12-17). A batch whose hash differs from the first is printed and zeroes the checksum, so a tier
change that alters a result fails the run. Run it with `wj j2d/run ours <dir> --jar mathx.jar --no-perf --no-attr
--window-batches 1,20`, once with `--knob IKVM_MATH_INTRINSICS=0` (the calls) for the same checksum.

## chaflip

`wj bench/chaflip/build [--rounds N] [--install]` writes `$WJ_STATE/arms/chaflip/chaflip.jar` (8 rounds by default).
Each round spins a hot static method that calls a virtual method no loaded class overrides, on an object read from a
volatile field, and checks each answer against the object's own `kind`; after `chaflip.flipms` (6000 ms) a second
thread loads the overriding class by name and publishes an instance of it, so CHA flips while the spinner runs. A round
passes with 0 wrong dispatches and both classes seen; the checksum is N when every round passes, else 0. Run it with
`wj j2d/run ours <dir> --jar chaflip.jar --no-perf --no-attr --window-batches 1,8`. On 2026-12-18 (f8e4effc7b0, n=1 a
side) HotSpot 25 and our defaults read 8 of 8, and `--knob MONO_WASM_JIT_CHA_TRUST=1` (no guards: the positive
control) 0 of 8, every call after the flip wrong (~240 M a round). A guard-free design must pass it and must fail it
with its flip protocol disabled.

## vsb

`wj bench/vsb/build [--install]` writes `$WJ_STATE/arms/vsb/vsb.jar` (`--install` copies it to the app's `private/`: not
while another run is in flight). One pair of threads runs Dekker's store-buffer test, each round `store X; load Y`
against `store Y; load X`, the three tests interleaved by round (a pair per test let thread placement set each rate),
and counts the outcome Java forbids for volatiles (both loads 0). `vh` (a VarHandle array element and
a volatile field: IKVM's unprefixed-store intrinsics and its barrier merge) and `field` (two volatile fields) must read
0; `plain` is the positive control and must not (x86 reorders a store after a later load). Run it with
`wj j2d/run ours <dir> --jar vsb.jar --no-perf --no-attr --dumps --window-batches 1,10` and read `[vsb] total` and
`[wasm-jit volatile]`; `--knob MONO_WASM_JIT_VOLATILE_LOAD=4` (unsound: it unfences volatile stores too) is the check
that `field` can fail. The checksum is the forbidden count of the volatile tests, so it is 0 on every correct arm,
HotSpot's included (`java -jar vsb.jar`). Two things kept the volatile tests from failing at all (2026-12-07): fields
of a class lazy class loading had not loaded are reached through dynamic binders, calls that fence (they are the main
class's own now); and the litmus threads' loops ran in the interpreter after their first activation, whose barriers are
real fences, until MONO_WASM_JIT_OSR_PROMOTE (a transfer makes the next call compile the method). On a runtime without
it, `field` reads 0 even at VOLATILE_LOAD=4: read the plain control AND a mode-4 run before trusting a 0.
