// wj bench/coop/run [DIR] [config ...] -- runs what build.sh published in the browser, once for each configuration. Exit code 0 if every check passed
// in each of them. DIR: default $WJ_STATE/arms/coop; one that ends in "threads" is served with COOP/COEP, the others without. Logs: DIR/<config>.log.
import { createServer } from "node:http";
import { existsSync, readFileSync, writeFileSync } from "node:fs";
import { extname, join, normalize } from "node:path";
import { attachPage, connect, consoleTap, launchChrome } from "../../lib/browser.mjs";
import { ARMS } from "../../lib/paths.mjs";

const CONFIGS = {
	default: "",
	hot: "MONO_WASM_JIT_THRESHOLD=20",
	nojit: "MONO_WASM_JIT_THRESHOLD=100000000&MONO_WASM_JIT_OSR=0",
	cpus4: "DOTNET_PROCESSOR_COUNT=4", // .NET's waits spin first
	high: "high=2100", // addresses above 2 GB, which are negative as int32
};
const TIMEOUT = 120_000;

const args = process.argv.slice(2);
const dir = args[0] && !(args[0] in CONFIGS) ? args.shift() : join(ARMS(), "coop");
if (!existsSync(join(dir, "index.html"))) {
	console.error(`run.mjs: nothing published in ${dir} (wj bench/coop/build)`);
	process.exit(1);
}
const isolated = /threads\/?$/.test(dir);
const types = { ".html": "text/html", ".js": "text/javascript", ".wasm": "application/wasm", ".json": "application/json" };
const server = createServer((request, response) => {
	const path = join(dir, normalize("/" + decodeURIComponent(request.url.split("?")[0])).replace(/\/$/, "/index.html"));
	if (!existsSync(path)) return response.writeHead(404).end();
	const headers = { "content-type": types[extname(path)] ?? "application/octet-stream" };
	if (isolated) Object.assign(headers, { "cross-origin-opener-policy": "same-origin", "cross-origin-embedder-policy": "require-corp" });
	response.writeHead(200, headers).end(readFileSync(path));
});
await new Promise((done) => server.listen(0, "127.0.0.1", done));

async function run(name) {
	const chrome = launchChrome({ gl: false }), lines = [];
	let timer;
	try {
		const browser = await connect(await chrome.wsUrl), page = await attachPage(browser);
		const ended = new Promise((done) => {
			timer = setTimeout(() => done("timeout"), TIMEOUT);
			consoleTap(browser, page, (line) => { lines.push(line); if (line.startsWith("EXIT ")) done(line.slice(5)); });
			browser.on((m) => {
				if (m.method === "Runtime.exceptionThrown") lines.push("EXCEPTION " + (m.params.exceptionDetails.exception?.description ?? m.params.exceptionDetails.text));
				if (m.method === "Inspector.targetCrashed") done("crashed");
			});
		});
		await browser.send("Runtime.enable", {}, page);
		await browser.send("Inspector.enable", {}, page);
		await browser.send("Page.navigate", { url: `http://127.0.0.1:${server.address().port}/?${CONFIGS[name]}` }, page);
		const exit = await ended;
		writeFileSync(join(dir, `${name}.log`), lines.join("\n") + "\n");
		const passed = lines.filter((l) => l.startsWith("ok ")).length, bad = lines.filter((l) => /^(FAIL|EXCEPTION) /.test(l));
		const good = exit === "0" && bad.length === 0 && lines.includes("ALL CHECKS PASSED");
		console.log(`${good ? "ok  " : "FAIL"} ${name}: ${passed} checks passed${good ? "" : `, exit ${exit}`}`);
		for (const line of bad) console.log("       " + line);
		return good;
	} finally {
		clearTimeout(timer);
		chrome.kill();
	}
}

let good = true;
for (const name of args.length ? args : Object.keys(CONFIGS)) good = (await run(name)) && good;
process.exit(good ? 0 : 1);
