// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

// Coop threads (WasmCoopThreads=true): every pthread is a JSPI coroutine in this one realm, scheduled by $Coop
// (es6/dotnet.es6.coop.lib.js, mono/utils/mono-wasm-coop.c). There are no workers, so the per-worker state of this directory
// (monoThreadInfo, pthread_self, runtimeHelpers.isManagedRunningOnCurrentThread...) is always the UI thread's, and what a
// worker would do as "its" thread goes through runtimeHelpers.coop:
//   call(tid, export, ...args)  runs one export as that thread, and may block it;
//   sync(tid, fn)               runs JavaScript as that thread, which may call into wasm but must not block.

import WasmCoopThreads from "consts:wasmCoopThreads";

import { CharPtr } from "../types/emscripten";
import { PThreadPtr } from "../types/internal";
import { loaderHelpers, mono_assert, runtimeHelpers } from "../globals";
import { get_next_js_handle } from "../gc-handles";
import { install_main_synchronization_context_async } from "../managed-exports";
import { mono_log_error } from "../logging";
import { start_runtime_coop } from "../startup";
import { utf8ToString } from "../strings";

function fail (what: string, err: any) {
    mono_log_error(what + " failed", err);
    loaderHelpers.mono_exit(1, err);
}

// before the first pthread: the wasm globals are the UI thread's and nothing is on its stack
export function init_coop_threads (): void {
    if (!WasmCoopThreads) return;
    mono_assert(runtimeHelpers.coop, "This build of dotnet runs its threads as coroutines: dotnet.native.js must be linked with -sJSPI.");
    runtimeHelpers.coop.init();
    runtimeHelpers.coop.failed = (err: any) => fail("A thread", err);
    runtimeHelpers.coop.startChild = start_fork_child;
}

// A forked child is this script in a worker of its own (loader/run.ts createEmscriptenFork, startup.ts configureForkStartup).
export function start_fork_child (message: any, transfer: Transferable[]): Worker {
    const G = globalThis as any;
    const worker = new Worker(loaderHelpers.scriptUrl, { name: "dotnet-fork-" + message.pid, type: "module" });
    message.config = JSON.stringify(runtimeHelpers.config);
    message.webcilModules = G.__monoWebcilModules;
    const { managedThreadTID, ioThreadTID, jiterpreterTableBase, proxyGCHandle } = runtimeHelpers;
    message.helpers = { managedThreadTID, ioThreadTID, jiterpreterTableBase, proxyGCHandle };
    message.nextJSHandle = get_next_js_handle();
    // what the page put there may be a promise, resolved long ago
    Promise.resolve(G.__monoCodeUnit).then((codeUnit) => worker.postMessage({ fork: { ...message, codeUnit } }, transfer));
    return worker;
}

// The deputy's start routine: the thread stays, with nothing on its stack, for what coop.call sends it.
export function start_deputy_coop (): never {
    (async () => {
        try {
            await start_runtime_coop();
            await runtimeHelpers.allAssetsInMemory.promise;
            const handle = await install_main_synchronization_context_async(runtimeHelpers.config.jsThreadBlockingMode!);
            runtimeHelpers.afterDeputyReady.promise_control.resolve(handle);
        } catch (err) {
            fail("start_deputy_coop()", err);
        }
    })();
    // same as emscripten_exit_with_live_runtime()
    throw "unwind";
}

export function start_io_thread_coop (): never {
    // the exported create function has not returned the id yet
    setTimeout(() => {
        runtimeHelpers.coop.call(runtimeHelpers.ioThreadTID, "mono_wasm_register_io_thread")
            .then(() => runtimeHelpers.afterIOStarted.promise_control.resolve(), (err) => fail("start_io_thread_coop()", err));
    }, 0);
    throw "unwind";
}

export function pump_synchronization_context_coop (tid: PThreadPtr): void {
    setTimeout(() => {
        if (!loaderHelpers.is_runtime_running()) return;
        runtimeHelpers.coop.call(tid, "mono_wasm_synchronization_context_pump").catch((err) => loaderHelpers.mono_exit(1, err));
    }, 0);
}

export function name_thread_coop (tid: PThreadPtr, name: CharPtr): void {
    const thread = runtimeHelpers.coop.threads.get((tid as any) >>> 0 as any);
    if (thread) thread.name = utf8ToString(name);
}

export function dump_threads_coop (): void {
    // eslint-disable-next-line no-console
    console.info("[coop] " + JSON.stringify(runtimeHelpers.coop.stats()));
}
