// pagestacks.mjs [PORT] -- the wasm stack of every worker of a running harness page, over CDP (default 9333): each is paused, printed and resumed. For a run that
// makes no progress: threads that all wait, with an exception in the console, did not deadlock. A worker with nothing to run answers late or not at all.
const port = process.argv[2] ?? 9333;
const { webSocketDebuggerUrl } = await (await fetch(`http://127.0.0.1:${port}/json/version`)).json();
const ws = new WebSocket(webSocketDebuggerUrl); await new Promise((r) => (ws.onopen = r));
let id = 0; const wait = new Map(); const names = {};
const send = (method, params = {}, sessionId) => new Promise((r) => { ws.send(JSON.stringify({ id: ++id, method, params, sessionId })); wait.set(id, r); });
ws.onmessage = ({ data }) => {
	const m = JSON.parse(data);
	if (m.id) return wait.get(m.id)?.(m.result ?? m.error);
	if (m.method === "Target.attachedToTarget") {
		const { sessionId, targetInfo } = m.params; names[sessionId] = targetInfo.title || targetInfo.url;
		if (targetInfo.type === "worker") { send("Debugger.enable", {}, sessionId); send("Debugger.pause", {}, sessionId); }
	} else if (m.method === "Debugger.paused") {
		console.log(`\n== ${names[m.sessionId]}\n` + m.params.callFrames.map((f) => "  " + (f.functionName || `? ${f.url?.slice(-40)}:${f.location.lineNumber}:${f.location.columnNumber}`)).join("\n"));
		send("Debugger.resume", {}, m.sessionId);
	}
};
const { targetInfos } = await send("Target.getTargets");
const page = targetInfos.find((t) => t.type === "page" && t.url.startsWith("https://localhost"));
const { sessionId } = await send("Target.attachToTarget", { targetId: page.targetId, flatten: true });
await send("Target.setAutoAttach", { autoAttach: true, waitForDebuggerOnStart: false, flatten: true }, sessionId);
setTimeout(() => process.exit(0), 12000);
