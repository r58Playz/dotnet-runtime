// BenchmarkDotNet's benchmark-main.mjs (BenchmarkDotNet src/BenchmarkDotNet/Templates, unchanged since 2026-10-17, so
// the same as the 0.16.0-nightly.20261029.662 dotnet/performance pins), with these additions for running in a browser
// page under chrome-engine.mjs (passed to BDN as --wasmMainJsTemplate):
//   * in a page, the application arguments come from globalThis.__bdnArgs (chrome-engine's index.html sets them);
//   * globalThis.__bdnRuntimeOptions / __bdnEnv, when set, go to the runtime (withRuntimeOptions /
//     withEnvironmentVariable): the arm's knob set (WJB_RUNTIME_OPTIONS / WJB_ENV in chrome-engine's environment);
//   * globalThis.__bdnConfig, when set, goes to withConfig (WJB_CONFIG): the CoreCLR arms pass maxParallelDownloads
//     (chrome-engine.mjs says why);
//   * with globalThis.__bdnMtShim (a multithreaded runtime), host messages go through mt-shim/BdnMtShim.cs;
//   * with globalThis.__bdnJitDump, Main runs through runMain (no exit) and the wasm JIT's mono_wasm_jit_dump_stats
//     runs after it;
//   * the exit code is printed as `__BDN_EXIT__ <code>`, which is how chrome-engine knows the process is done.
// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

import { dotnet } from "./_framework/dotnet.js";

// Capture v8 arguments at module scope before they're potentially modified
const v8args = typeof arguments !== "undefined" ? arguments : undefined;

const ENVIRONMENT_IS_NODE = typeof process == "object" && typeof process.versions == "object" && typeof process.versions.node == "string";
const ENVIRONMENT_IS_WEB_WORKER = typeof importScripts == "function";
const ENVIRONMENT_IS_WEB = typeof window == "object" || (ENVIRONMENT_IS_WEB_WORKER && !ENVIRONMENT_IS_NODE);

if (!ENVIRONMENT_IS_NODE && !ENVIRONMENT_IS_WEB && typeof globalThis.crypto === 'undefined') {
    // **NOTE** this is a simple insecure polyfill for JS shells (like v8/d8) that lack Web Crypto API.
    // /dev/random doesn't work on js shells, so define our own.
    globalThis.crypto = {
        getRandomValues: function (buffer) {
            for (let i = 0; i < buffer.length; i++)
                buffer[i] = (Math.random() * 256) | 0;
        }
    }
}

function getAppArgs() {
    // a browser page under chrome-engine.mjs
    if (ENVIRONMENT_IS_WEB && Array.isArray(globalThis.__bdnArgs))
        return globalThis.__bdnArgs.slice();

    // Node / Bun
    if (ENVIRONMENT_IS_NODE) {
        const argv = globalThis.process.argv ?? [];
        const sep = argv.indexOf("--");
        return sep >= 0 ? argv.slice(sep + 1) : argv.slice(2);
    }

    // v8/d8
    if (v8args !== undefined)
        return Array.from(v8args);

    // SpiderMonkey
    if (typeof scriptArgs !== "undefined")
        return Array.from(scriptArgs);

    // Windows Script Host / Chakra
    if (typeof WScript !== "undefined" && WScript.Arguments)
        return Array.from(WScript.Arguments);

    throw new Error("Unable to determine application arguments for the current runtime.");
}

const args = getAppArgs();

// Handle WebSocket capability probe
if (args.includes("--getSupportsWebSocket")) {
    let supportsWebSocket = false;

    // First check for native WebSocket support (browsers, some modern engines)
    if (typeof WebSocket !== "undefined") {
        supportsWebSocket = true;
    } else {
        // Try to import ws module (Node.js)
        try {
            await import("ws");
            supportsWebSocket = true;
        } catch (e) {
            // Neither native WebSocket nor ws module available
        }
    }

    console.log(`supportsWebSocket: ${supportsWebSocket}`);
    if (typeof process !== "undefined" && process.exit) {
        process.exit(0);
    } else if (typeof quit !== "undefined") {
        quit(0);
    } else if (typeof WScript !== "undefined") {
        WScript.Quit(0);
    }
    // Fallback: just return (script will end naturally)
    throw new Error("Exit after WebSocket probe");
}

let ipcPort = null;
let ipcDir = null;
for (let i = 0; i < args.length; i++) {
    if (args[i] === "--ipcPort" && args[i + 1]) {
        ipcPort = parseInt(args[i + 1], 10);
    } else if (args[i] === "--ipcDir" && args[i + 1]) {
        ipcDir = args[i + 1];
    }
}

const ipcEnabled = Number.isFinite(ipcPort) || ipcDir !== null;

class WebSocketTransport {
    constructor(url) {
        this.url = url;
        this.ws = null;
        this.onmessage = null;
        this.onerror = null;
        this.onclose = null;
    }

    async initialize() {
        // Try native WebSocket first, then try importing ws module
        if (typeof WebSocket !== "undefined") {
            this.ws = new WebSocket(this.url);
        } else {
            const { WebSocket } = await import("ws");
            this.ws = new WebSocket(this.url);
        }

        // Detect API style by checking for addEventListener method
        const useEventListeners = typeof this.ws.addEventListener === "function";

        // Setup event handlers with normalized API
        return new Promise((resolve, reject) => {
            const handleOpen = () => {
                console.log("IPC WebSocket connected");
                resolve();
            };

            const handleError = (err) => {
                console.error("IPC WebSocket error:", err);
                this.onerror?.(err);
                reject(err);
            };

            const handleClose = (codeOrEvent, reason) => {
                console.log("IPC WebSocket closed");
                const closeInfo = useEventListeners
                    ? { code: codeOrEvent.code, reason: codeOrEvent.reason }
                    : { code: codeOrEvent, reason };
                this.onclose?.(closeInfo);
            };

            const handleMessage = (dataOrEvent) => {
                const message = useEventListeners
                    ? (typeof dataOrEvent.data === "string" ? dataOrEvent.data : dataOrEvent.data.toString())
                    : dataOrEvent.toString();

                // Forward message to handler
                this.onmessage?.(message);
            };

            if (useEventListeners) {
                this.ws.addEventListener("open", handleOpen);
                this.ws.addEventListener("error", handleError);
                this.ws.addEventListener("close", handleClose);
                this.ws.addEventListener("message", handleMessage);
            } else {
                this.ws.on("open", handleOpen);
                this.ws.on("error", handleError);
                this.ws.on("close", handleClose);
                this.ws.on("message", handleMessage);
            }
        });
    }

    send(msg) {
        if (this.ws && this.ws.readyState === 1) {
            this.ws.send(msg);
        } else {
            console.warn("Tried to send before WebSocket was open:", msg);
        }
    }

    sendSignal(msg) {
        this.send(msg);
    }

    close() {
        this.ws?.close();
    }
}

class FileStdOutTransport {
    constructor(ipcDirectory) {
        this.ipcDirectory = ipcDirectory;
        this.ackCounter = 0;
        this.onmessage = null;
        this.onerror = null;
        this.onclose = null;
        this.cancellationCheckInterval = null;
    }

    async initialize() {
        // File-based transport is immediately ready
        // Start cancellation checking
        if (this.onmessage && typeof setInterval !== "undefined" && !this.cancellationCheckInterval) {
            this.cancellationCheckInterval = setInterval(() => {
                this.checkCancellation();
            }, 10);
        }
    }

    checkCancellation() {
        const cancelFile = `${this.ipcDirectory}/cancel.txt`;
        try {
            const content = read(cancelFile);
            if (content !== undefined && content !== null) {
                this.onmessage?.("CANCEL");
                return true;
            }
        } catch (e) {
            // File doesn't exist - not cancelled
        }
        return false;
    }

    send(msg) {
        // Send message to parent via stdout
        console.log(msg);
        this.checkCancellation();
    }

    sendSignal(msg) {
        // Send signal message to parent via stdout
        console.log(msg);

        // Wait for acknowledgment file in background
        const ackFile = `${this.ipcDirectory}/ack-${this.ackCounter++}.txt`;
        const sleepMs = 10;

        // Helper to sleep - works across different JS engines
        const sleep = (ms) => {
            if (typeof setTimeout !== "undefined") {
                // Node.js, browsers, some shells
                return new Promise(resolve => setTimeout(resolve, ms));
            } else if (typeof WScript !== "undefined" && WScript.Sleep) {
                // Windows Script Host
                WScript.Sleep(ms);
                return Promise.resolve();
            } else {
                // Fallback: busy wait (not ideal, but works everywhere)
                const start = Date.now();
                while (Date.now() - start < ms) {
                    // Busy wait
                }
                return Promise.resolve();
            }
        };

        // Poll for acknowledgment asynchronously and forward through onmessage
        (async () => {
            while (true) {
                // Check for cancellation while waiting
                if (this.checkCancellation()) {
                    return; // Exit early if cancelled
                }

                try {
                    // Try to read the acknowledgment file
                    const ackContent = read(ackFile);
                    if (ackContent !== undefined && ackContent !== null && ackContent !== "") {
                        // Forward acknowledgment through onmessage handler
                        this.onmessage?.(ackContent.trim());
                        return;
                    }
                } catch (e) {
                    // File doesn't exist yet, continue polling
                }

                await sleep(sleepMs);
            }
        })();
    }

    close() {
        if (this.cancellationCheckInterval) {
            clearInterval(this.cancellationCheckInterval);
            this.cancellationCheckInterval = null;
        }
    }
}

let transport = null;

if (ipcEnabled) {
    try {
        if (ipcPort !== null) {
            // WebSocket-based IPC (typically for Node.js, Bun, browsers)
            const wsUrl = `ws://localhost:${ipcPort}/child`;
            console.log("Using WebSocket IPC:", wsUrl);
            transport = new WebSocketTransport(wsUrl);
        } else if (ipcDir !== null) {
            // File-based IPC (typically for shell engines: v8/d8, SpiderMonkey, WSH/Chakra)
            console.log("Using file-based IPC:", ipcDir);
            transport = new FileStdOutTransport(ipcDir);
        }
    } catch (error) {
        console.error("Failed to initialize IPC:", error);
        throw error;
    }
} else {
    console.log("IPC disabled (no --ipcPort or --ipcDir provided)");
}

let builder = dotnet
    .withDiagnosticTracing(false)
    .withApplicationArguments(...args);
if (Array.isArray(globalThis.__bdnRuntimeOptions) && globalThis.__bdnRuntimeOptions.length)
    builder = builder.withRuntimeOptions(globalThis.__bdnRuntimeOptions);
for (const [k, v] of Object.entries(globalThis.__bdnEnv ?? {}))
    builder = builder.withEnvironmentVariable(k, String(v));
if (globalThis.__bdnConfig && Object.keys(globalThis.__bdnConfig).length)
    builder = builder.withConfig(globalThis.__bdnConfig);
const api = await builder.create();
const { setModuleImports, getAssemblyExports } = api;

if (ipcEnabled && transport) {
    const exports = await getAssemblyExports("BenchmarkDotNet");
    const jsHostExports = exports.BenchmarkDotNet.Engines.JsHost;

    setModuleImports("ipc", {
        sendToParent: msg => {
            transport.send(msg);
        },
        sendSignalToParent: msg => {
            transport.sendSignal(msg);
        }
    });

    // A multithreaded runtime (chrome-engine: WJB_MT_SHIM=1) may not take a synchronous C# call from the page thread:
    // deliver through the async export in mt-shim/BdnMtShim.cs, compiled into the generated assembly.
    let receive = (message) => jsHostExports.ReceiveMessage(message);
    if (globalThis.__bdnMtShim) {
        const shim = (await getAssemblyExports(api.getConfig().mainAssemblyName)).WjBench.BdnMtShim;
        receive = (message) => { shim.ReceiveMessageAsync(message).catch((e) => console.error("BdnMtShim:", e)); };
    }
    transport.onmessage = receive;

    await transport.initialize();
}

let exitCode = 1;
try {
    // ours (chrome-engine: WJB_JIT_DUMP=1) runs Main without exiting, so the wasm JIT's counters can be dumped from a
    // live runtime: dotnet.run() exits it (emscripten's exit terminates the pthreads and sets ABORT), and a dump called
    // after that printed nothing (pass p1, 2026-12-06). The browser is killed at __BDN_EXIT__ either way.
    exitCode = globalThis.__bdnJitDump
        ? await api.runMain()   // the config's mainAssemblyName and applicationArguments, as dotnet.run() passes
        : await dotnet.run();
} catch (e) {
    console.error("__BDN_ERROR__ " + (e && e.stack ? e.stack : e));
} finally {
    transport?.close();
    if (globalThis.__bdnJitDump) {
        try {
            const M = api.Module;
            if (typeof M?._mono_wasm_jit_dump_stats !== "function") console.error("jit dump: no export");
            else {
                // mono_wasm_jit_liveness (mini-wasm.c) reads state that exists with stats off: the WJC_* counters in
                // the dump read 0 unless MONO_WASM_JIT_STATS=1, which costs on hot paths, and is not set here.
                const lv = (i) => M._mono_wasm_jit_liveness(i);
                console.log(`[bdn wasm-jit liveness] auto=${lv(0)} threshold=${lv(1)} registered=${lv(2)} tableExhausted=${lv(3)} jitcallLeft=${lv(4)}`);
                M._mono_wasm_jit_dump_stats();
            }
        } catch (e) { console.error("jit dump:", e); }
        await new Promise((r) => setTimeout(r, 500));
    }
    if (ENVIRONMENT_IS_WEB)
        console.log("__BDN_EXIT__ " + exitCode);
}
