#!/usr/bin/env node
// chrome-engine.mjs -- a "JavaScript engine" for BenchmarkDotNet's WasmToolchain that runs the benchmark app in a
// browser page instead of a shell (d8 / node), so every wasm arm of the dotnet/performance comparison runs in the same
// pinned Chrome: ours (a multithreaded mono runtime, which needs a cross-origin-isolated page) and CoreCLR-wasm.
//
// BenchmarkDotNet starts it once per benchmark process as
//   chrome-engine.mjs [--wasmArgs ...] --module <publish>/wwwroot/main.mjs -- --run <Program>.dll <bdn args...>
// with the working directory at that wwwroot (WasmSettings.DefaultArgumentFormatter, WasmExecutor.CreateProcess).
// It serves the wwwroot with COOP/COEP from 127.0.0.1, opens a fresh headless Chrome (one browser per process, as
// lib/browser.mjs requires) on a page that hands the arguments to main.mjs, forwards the page's console to stdout,
// and exits with the code main.mjs prints as `__BDN_EXIT__ <code>` (bench/dnperf/benchmark-main.mjs, passed to BDN as
// --wasmMainJsTemplate). IPC with the BDN host is the WebSocket main.mjs opens to --ipcPort, as under node.
//
// The page's clock is performance.now(), 5 us granular when cross-origin isolated (as every arm's page is). BDN's
// pilot divides by it: when 16 invocations of a near-empty case fit in one tick it reads 0 ns, its invocation estimate
// overflows (a pilot measurement with Operations < 0) and it times 16 invocations an iteration at 0 or 5 us. Such a
// case is not a measurement; the dnperf round's compare.py drops it (2026-12-06, CoreCLR R2R arms only).
//
// Environment:
//   WJB_RUNTIME_OPTIONS  JSON array of runtime options (withRuntimeOptions), e.g. the app's jiterpreter flags
//   WJB_ENV              JSON object of environment variables for the runtime (withEnvironmentVariable)
//   WJB_CONFIG           JSON object for the loader's withConfig. The CoreCLR arms need {"maxParallelDownloads":4}
//                        when assemblies are R2R wasm modules: CoreCLR's loader (src/native/libs/Common/JavaScript/
//                        loader/assets.ts, fetchWebcil) keeps each such download's slot, its response unread, until the
//                        main module supplies memory, and its throttle allows 16. Chrome allows 6 HTTP/1.1 connections a
//                        host, so five multi-MB bodies held open starve the import of dotnet.native.js itself and the
//                        page waits forever (per-assembly R2R, 2026-12-06). 4 held + the main wasm leaves a connection.
//   WJB_MT_SHIM=1        a multithreaded runtime: main.mjs delivers host messages through mt-shim/BdnMtShim.cs
//   WJB_JIT_DUMP=1       ours: main.mjs runs Main through runMain (no exit) and then prints mono_wasm_jit_liveness and
//                        mono_wasm_jit_dump_stats (after dotnet.run()'s exit a dump prints nothing)
//   WJB_JS_FLAGS         extra V8 flags, comma-separated, appended to --js-flags
//   WJB_LOG              a file every page line is appended to as well (with the benchmark's arguments as a header)
//   WJB_HEADFUL=1        show the browser window
//   WJB_TRACE=1          log every request the page makes, and its completion, with the time since start (to WJB_LOG)
//   CHROME_BIN           the browser (lib/paths.mjs resolves the pinned one from machine.env)
import { createServer } from "http";
import { createReadStream, statSync, appendFileSync } from "fs";
import { join, normalize, extname, dirname, resolve } from "path";
import { launchChrome, connect, attachPage } from "../../lib/browser.mjs";

const argv = process.argv.slice(2);
const mi = argv.indexOf("--module");
const sep = argv.indexOf("--");
if (mi < 0 || sep < 0 || sep < mi) {
  console.error("usage: chrome-engine.mjs [engine args] --module <main.mjs> -- <application args>");
  process.exit(2);
}
const mainPath = resolve(argv[mi + 1]);
const appArgs = argv.slice(sep + 1);
const root = dirname(mainPath);

// BDN's capability probe (WasmExecutor.ProbeWebSocketSupportAsync): a page always has WebSocket.
if (appArgs.includes("--getSupportsWebSocket")) {
  process.stdout.write("supportsWebSocket: true\n", () => process.exit(0));
} else {
  await run();
}

function parseJson(name, fallback) {
  const v = process.env[name];
  if (!v) return fallback;
  try { return JSON.parse(v); } catch (e) { console.error(`chrome-engine: ${name} is not JSON: ${e.message}`); process.exit(2); }
}

async function run() {
  const runtimeOptions = parseJson("WJB_RUNTIME_OPTIONS", []);
  const env = parseJson("WJB_ENV", {});
  const config = parseJson("WJB_CONFIG", {});
  const logFile = process.env.WJB_LOG || "";
  const log = (line) => { if (logFile) try { appendFileSync(logFile, line + "\n"); } catch { } };
  log(`\n==== ${new Date().toISOString()} ${appArgs.join(" ")}`);

  const TYPES = {
    ".html": "text/html", ".js": "text/javascript", ".mjs": "text/javascript", ".wasm": "application/wasm",
    ".json": "application/json", ".dat": "application/octet-stream", ".dll": "application/octet-stream",
    ".pdb": "application/octet-stream", ".txt": "text/plain", ".map": "application/json", ".symbols": "text/plain",
  };
  const INDEX = `<!doctype html><meta charset="utf-8"><title>bdn</title><script type="module">
const q = new URLSearchParams(location.search);
globalThis.__bdnArgs = JSON.parse(q.get("args") || "[]");
globalThis.__bdnRuntimeOptions = JSON.parse(q.get("ro") || "[]");
globalThis.__bdnEnv = JSON.parse(q.get("env") || "{}");
globalThis.__bdnConfig = JSON.parse(q.get("cfg") || "{}");
globalThis.__bdnMtShim = q.get("mt") === "1";
globalThis.__bdnJitDump = q.get("dump") === "1";
try { await import("./main.mjs"); }
catch (e) { console.error("__BDN_ERROR__ " + (e && e.stack ? e.stack : e)); console.log("__BDN_EXIT__ 1"); }
</script>`;
  const headers = {
    "Cross-Origin-Opener-Policy": "same-origin",
    "Cross-Origin-Embedder-Policy": "require-corp",
    "Cross-Origin-Resource-Policy": "same-origin",
    "Cache-Control": "no-store",
  };
  const t0 = Date.now();
  const trace = process.env.WJB_TRACE === "1" ? (line) => log(`[+${Date.now() - t0} ms] ${line}`) : null;
  const server = createServer((req, res) => {
    const rel = normalize(decodeURIComponent(req.url.split("?")[0])).replace(/^(\.\.[/\\])+/, "");
    if (trace) { trace(`GET ${rel}`); res.on("finish", () => trace(`done ${res.statusCode} ${rel}`)); }
    if (rel === "/" || rel === "/__bdn_index.html") {
      res.writeHead(200, { ...headers, "content-type": "text/html" });
      res.end(INDEX);
      return;
    }
    const p = join(root, rel);
    let size;
    try { const st = statSync(p); if (!st.isFile()) throw new Error("not a file"); size = st.size; }
    catch { res.writeHead(404, headers); res.end(); return; }
    res.writeHead(200, { ...headers, "content-type": TYPES[extname(p)] || "application/octet-stream", "content-length": size });
    createReadStream(p).pipe(res);
  });
  await new Promise((r) => server.listen(0, "127.0.0.1", r));
  const port = server.address().port;

  const jsFlags = ["--stack-trace-limit=64", ...(process.env.WJB_JS_FLAGS || "").split(",").filter(Boolean)];
  const browser = launchChrome({
    headless: process.env.WJB_HEADFUL !== "1",
    gl: false,
    // launchChrome already passes --js-flags=--stack-trace-limit=64; a second --js-flags replaces it, so repeat it.
    extraArgs: [`--js-flags=${jsFlags.join(",")}`],
  });
  let exiting = false;
  const finish = (code, why) => {
    if (exiting) return;
    exiting = true;
    if (why) { process.stderr.write(`chrome-engine: ${why}\n`); log(`chrome-engine: ${why}`); }
    try { browser.kill(); } catch { }
    try { server.close(); } catch { }
    process.stdout.write("", () => process.exit(code));
  };
  for (const sig of ["SIGTERM", "SIGINT", "SIGHUP"]) process.on(sig, () => finish(143, `got ${sig}`));
  browser.proc.on("exit", (c) => finish(1, `the browser exited (${c}) before the app did`));

  const conn = await connect(await browser.wsUrl);
  const sessionId = await attachPage(conn);
  conn.on((m) => {
    if (m.sessionId !== sessionId) return;
    if (m.method === "Runtime.consoleAPICalled") {
      const text = (m.params.args || []).map((a) => a.value ?? a.description ?? "").join(" ");
      const ex = /^__BDN_EXIT__ (-?\d+)/.exec(text);
      if (ex) { log(text); finish(Number(ex[1])); return; }
      if (trace) trace(text); else log(text);
      const stream = (m.params.type === "error" || m.params.type === "warning") ? process.stderr : process.stdout;
      stream.write(text + "\n");
    } else if (m.method === "Runtime.exceptionThrown") {
      const d = m.params.exceptionDetails || {};
      const text = `[page exception] ${d.exception?.description ?? d.text ?? ""}`;
      log(text);
      process.stderr.write(text + "\n");
    } else if (m.method === "Inspector.targetCrashed") {
      finish(1, "the page crashed");
    } else if (m.method === "Log.entryAdded") {
      const e = m.params.entry || {};
      if (e.level === "error") { const t = `[page log] ${e.text} ${e.url ?? ""}`; log(t); process.stderr.write(t + "\n"); }
    }
  });
  await conn.send("Runtime.enable", {}, sessionId);
  await conn.send("Log.enable", {}, sessionId);
  await conn.send("Inspector.enable", {}, sessionId);
  const q = new URLSearchParams({ args: JSON.stringify(appArgs), ro: JSON.stringify(runtimeOptions), env: JSON.stringify(env), cfg: JSON.stringify(config), mt: process.env.WJB_MT_SHIM === "1" ? "1" : "0", dump: process.env.WJB_JIT_DUMP === "1" ? "1" : "0" });
  const nav = await conn.send("Page.navigate", { url: `http://127.0.0.1:${port}/__bdn_index.html?${q}` }, sessionId);
  if (nav.__error || nav.errorText) finish(1, `navigation failed: ${JSON.stringify(nav.__error || nav.errorText)}`);
}
