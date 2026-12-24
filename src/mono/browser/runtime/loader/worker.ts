// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

import { MonoConfigInternal, PThreadInfo, WorkerToMainMessageType, monoMessageSymbol } from "../types/internal";
import { deep_merge_config, normalizeConfig } from "./config";
import { emscriptenModule, ENVIRONMENT_IS_WEB, loaderHelpers, runtimeHelpers } from "./globals";
import { mono_log_debug } from "./logging";

export function setupPreloadChannelToMainThread () {
    const channel = new MessageChannel();
    const workerPort = channel.port1;
    const mainPort = channel.port2;
    workerPort.addEventListener("message", (event) => {
        // the on-demand webcil wrappers (R529), read by driver.c mono_wasm_webcil_range_read_js
        if (event.data.webcilModules)
            (globalThis as any).__monoWebcilModules = event.data.webcilModules;
        if (event.data.codeUnit)
            (globalThis as any).__monoCodeUnit = event.data.codeUnit;
        // where the wasm JIT keeps the modules it emitted (mini-wasm-cold.inc)
        if (event.data.jitCold)
            (globalThis as any).__monoJitCold = event.data.jitCold;
        onMonoConfigReceived(event.data);
        workerPort.close();
        mainPort.close();
    }, { once: true });
    workerPort.start();
    // ask for config even before WASM is loaded
    self.postMessage({
        [monoMessageSymbol]: {
            monoCmd: WorkerToMainMessageType.preload,
            port: mainPort
        }
    }, [mainPort]);
}

let workerMonoConfigReceived = false;

// called when the main thread sends us the mono config
function onMonoConfigReceived (data: any): void {
    const config = JSON.parse(data.config) as MonoConfigInternal;
    const monoThreadInfo = JSON.parse(data.monoThreadInfo) as PThreadInfo;
    emscriptenModule.config = config;
    emscriptenModule.wasmModule = data.wasmModule;
    emscriptenModule.wasmMemory = data.wasmMemory;
    emscriptenModule.handlers = data.handlers;
    if (workerMonoConfigReceived) {
        mono_log_debug("mono config already received");
        return;
    }
    deep_merge_config(loaderHelpers.config, config);
    runtimeHelpers.monoThreadInfo = monoThreadInfo;
    normalizeConfig();
    mono_log_debug("mono config received");
    workerMonoConfigReceived = true;
    loaderHelpers.afterConfigLoaded.promise_control.resolve(loaderHelpers.config);

    if (ENVIRONMENT_IS_WEB && config.forwardConsole && typeof globalThis.WebSocket != "undefined") {
        loaderHelpers.setup_proxy_console("worker-idle", console, globalThis.location.origin);
    }
}

