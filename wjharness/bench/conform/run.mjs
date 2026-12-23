// node run.mjs WWW DLL IKVMCRAFT [NAME=VALUE...] -- runs a .NET program in the app served from WWW, in Node (IKVMCRAFT's prebuild/), with the
// page's settings and these variables. See build.sh.
import { readFileSync } from "node:fs";
import { basename, resolve } from "node:path";
const [, , www, dll, app, ...settings] = process.argv; // browser.mjs takes `process` away
const file = basename(dll), program = readFileSync(dll).toString("base64");
const { APP, exit } = await import(resolve(app, "prebuild/browser.mjs"));
const { environment, jitVariable, runtimeOptions, wasmJit } = await import(resolve(app, "frontend/src/dotnet/settings.ts"));
const { dotnet } = await import(resolve(www, "_framework/dotnet.js"));
const variables = { ...environment, ...Object.fromEntries(Object.entries(wasmJit).map(([name, value]) => [jitVariable(name), String(value)])), ...Object.fromEntries(settings.map((x) => x.split(/=(.*)/s))) };
let builder = dotnet
	.withConfig({ pthreadPoolInitialSize: 16, resources: { assembly: [{ virtualPath: file, name: file }] } })
	.withModuleConfig({ onAbort: () => exit(1) })
	.withResourceLoader((type, name) => (type === "dotnetjs" ? null : name === file ? `data:application/octet-stream;base64,${program}` : `${APP}_framework/${name}`))
	.withRuntimeOptions(runtimeOptions);
for (const [name, value] of Object.entries(variables)) builder = builder.withEnvironmentVariable(name, value);
const runtime = await builder.create();
const code = await runtime.runMain(file, []);
await new Promise((done) => setTimeout(done, 300)); // what threads printed last
exit(code);
