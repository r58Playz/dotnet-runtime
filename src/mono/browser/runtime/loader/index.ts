// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

import WasmCoopThreads from "consts:wasmCoopThreads";

import type { DotnetHostBuilder } from "../types";
import { mono_exit } from "./exit";
import { verifyEnvironment } from "./polyfills";
import { HostBuilder, createEmscripten } from "./run";

// export external API
const dotnet: DotnetHostBuilder = new HostBuilder();
const exit = mono_exit;
const legacyEntrypoint = createEmscripten;

verifyEnvironment();

dotnet.withConfig(/*! dotnetBootConfig */{});

// for a page that serves both kinds of build: this one needs no cross-origin isolation, and has one CPU whatever the machine has
const coopThreads: boolean = WasmCoopThreads;

export { dotnet, exit, coopThreads };
export default legacyEntrypoint;
