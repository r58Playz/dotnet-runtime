// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.
/* eslint-disable no-undef */

"use strict";

// Coop threads (WasmCoopThreads=true): the JavaScript half of src/mono/mono/utils/mono-wasm-coop.c, which describes the
// design. It replaces the parts of emscripten's libpthread.js that start workers and post messages to them, and is empty
// unless the program is linked with -sJSPI.

// -- this javascript file is evaluated by emcc during compilation! --

#if JSPI && PTHREADS
addToLibrary({
    // Every export it calls is an EMSCRIPTEN_KEEPALIVE of the C half: the linker cannot see a name read off wasmExports.
    $Coop__deps: ["emscripten_get_now", "emscripten_futex_wake", "$ExitStatus", "$Asyncify", "malloc"],
    // coop_park is the one import that may suspend. emscripten would wrap every library function marked __async: a stack that
    // one of those suspended leaves the CPU without the scheduler, its registers still loaded. They are plain imports here,
    // and tell whoever waits for them that they are done as they do for a thread: a proxy context, a futex, Coop.finish.
    $Coop__postset: `Asyncify.instrumentWasmImports = (imports) => {
        for (const x in imports) {
            if (imports[x] === _coop_park) imports[x] = new WebAssembly.Suspending(_coop_park);
            // all but these four begin with a proxy context
            else if (/^_wasmfs_(opfs|jsimpl_async)_(?!free_file$|free_directory$|close_blob$|get_size_blob$)/.test(x) || x === "_wasmfs_jsimpl_async_free_file") imports[x] = Coop.owned(imports[x]);
        }
        return imports;
    };`,
    $Coop: {
        resume: [],             // by activity: the resolver of its park, or what starts it
        threads: new Map(),     // by pthread_t: { tid, stack, size, tls, busy, mail, name, dead }
        main: 0,
        scheduled: false,       // a pump is on its way
        running: false,         // an activity is on the CPU (or a microtask away from it)
        halted: false,          // the program failed: nothing runs any more
        hops: 0,
        timer: null,
        timerAt: 0,
        channel: null,
        owner: new Map(),       // of a proxied call in progress: the thread it was proxied to
        spare: [],              // stacks for the UI thread's second activity and up
        ui: 0,                  // the UI thread's own stack is in use by an activity
        // Fork. JavaScript that has state of its own beside the heap: { name, busy?(): string, save?(transfer, pid),
        // restore?(value), ended?(pid) }. save's value is posted to the child, whose restore gets it before any wasm runs there;
        // while busy() names something, the program is not forked. ended is called in the parent when the child is gone.
        atFork: [],
        peers: new Map(),       // by pid, 0 the parent: { port, queues, code }
        children: 0,
        why: "",
        startChild: null,       // dotnet.runtime.js: (message, transfer) => the child's Worker

        // An address that comes from wasm without the linker's conversion (from an export, or before an import's own) is negative
        // above 2 GB. Everything here is keyed by the unsigned one.
        self: () => wasmExports["mono_wasm_coop_self"]() >>> 0,

        init() {
            const x = wasmExports;
            Coop.main = x["mono_wasm_coop_ui_thread"]();
            x["mono_wasm_coop_init"](0);
            Coop.threads.set(Coop.main, { tid: Coop.main, stack: 0, size: 0, tls: x["mono_wasm_coop_ui_tls"](), busy: 0, mail: false, name: "UI" });
            Coop.start();
        },
        start() {
            const x = wasmExports;
            if (typeof _emscripten_proxy_finish !== "undefined") {
                const finish = _emscripten_proxy_finish;
                _emscripten_proxy_finish = (ctx) => {
                    const tid = Coop.owner.get(ctx >>> 0);
                    Coop.owner.delete(ctx >>> 0);
                    if (tid === undefined || tid === Coop.self()) finish(ctx); else Coop.sync(tid, () => finish(ctx));
                };
            }
            Coop.channel = new MessageChannel();
            Coop.channel.port1.onmessage = () => { Coop.scheduled = false; Coop.pump(true); };
        },

        // One activity runs until it parks or ends, and both come back here. The resolver is called with the event loop's
        // stack or a parked wasm stack below it; either way the activity itself goes on in a microtask of its own.
        pump(fromLoop) {
            if (Coop.running || Coop.scheduled || Coop.halted) return;
            const now = _emscripten_get_now(), id = wasmExports["mono_wasm_coop_next"](now, fromLoop ? 1 : 0);
            if (id > 0) {
                const r = Coop.resume[id];
                Coop.resume[id] = undefined;
                Coop.running = true;
                r();
            } else if (id < 0) {
                Coop.hops++;
                Coop.scheduled = true;
                Coop.channel.port2.postMessage(0);
            } else {
                Coop.arm(now);
            }
        },
        arm(now) {
            const ms = wasmExports["mono_wasm_coop_next_timer"](now);
            if (ms < 0) return;
            const at = now + ms;
            if (Coop.timer !== null) {
                if (Coop.timerAt <= at + 0.5) return;
                clearTimeout(Coop.timer);
            }
            Coop.timerAt = at;
            // a nested setTimeout is held to 4 ms: a wait shorter than that turns the event loop over instead
            if (ms < 4) {
                Coop.timer = null;
                Coop.scheduled = true;
                Coop.channel.port2.postMessage(0);
            } else {
                Coop.timer = setTimeout(() => { Coop.timer = null; if (!Coop.running && !Coop.scheduled) Coop.pump(true); }, ms - 1);
            }
        },
        parked(id) {
            return (resolve) => { Coop.resume[id] = resolve; Coop.running = false; Coop.pump(false); };
        },

        // Starts `run`, which calls one promising export, as an activity of thread t. ready: it waits its turn.
        // on: the UI thread's activity gets this { top, size } for a stack
        spawn(t, run, on) {
            const x = wasmExports, id = x["mono_wasm_coop_activity_new"](t.tid === Coop.main ? 1 : 0);
            let stack = t.stack, size = t.size, own = false, spare = 0;
            t.busy++;
            const done = (error) => {
                // a thread that has exited has no mailbox any more, though it is here until it is joined
                if (!Coop.self()) t.mail = false;
                x["mono_wasm_coop_leave"](id, own ? 1 : 0);
                Coop.running = false;
                if (own) Coop.ui = 0;
                if (spare) Coop.spare.push(spare);
                t.busy--;
                if (error !== undefined && error !== "unwind" && !(error instanceof ExitStatus)) {
                    err(`[coop] thread 0x${t.tid.toString(16)} (${t.name}) died: ${error.stack || error}`);
                    Coop.failed?.(error);
                }
                if (!t.busy) {
                    if (t.dead) Coop.free(t); else if (t.mail) Coop.drain(t); else t.calls?.shift()?.();
                }
                Coop.pump(false);
            };
            Coop.resume[id] = () => {
                if (on) {
                    stack = on.top;
                    size = on.size;
                } else if (t.tid === Coop.main) {
                    if (!Coop.ui) {
                        own = true;
                        Coop.ui = id;
                        stack = size = 0;
                    } else {
                        size = 1 << 20;
                        spare = Coop.spare.pop() || _malloc(size);
                        stack = spare + size;
                    }
                }
                t.at = id;
                x["mono_wasm_coop_enter"](t.tid, stack, size, t.tls);
                let p;
                try { p = run(); } catch (e) { done(e); return; }
                p.then(() => done(undefined), (e) => done(e === undefined ? "unwind" : e));
            };
            x["mono_wasm_coop_ready"](id);
        },
        free(t) {
            Coop.threads.delete(t.tid);
            wasmExports["mono_wasm_coop_thread_free"](t.tid);
        },
        promising(name) {
            const p = Coop.promising;
            return (p.cache ||= {})[name] ||= WebAssembly.promising(wasmExports[name]);
        },

        // For the page and dotnet.runtime.js: an export run as thread tid, which may block. A thread that is busy gets to it
        // when its activity ends; the UI thread runs it on a stack of its own.
        call(tid, name, ...args) {
            const t = Coop.threads.get(tid >>> 0);
            if (!t) return Promise.reject(new Error(`[coop] no thread 0x${tid.toString(16)}`));
            return new Promise((resolve, reject) => {
                const go = () => Coop.spawn(t, () => Coop.promising(name)(...args).then(resolve, (e) => { reject(e); throw e; }));
                if (t.busy && t.tid !== Coop.main) (t.calls ||= []).push(go); else go();
            });
        },
        // The same on the UI thread and a stack the caller owns, which no two activities may be on at once.
        callOn(on, name, ...args) {
            return new Promise((resolve, reject) => {
                Coop.spawn(Coop.threads.get(Coop.main), () => Coop.promising(name)(...args).then(resolve, (e) => { reject(e); throw e; }), on);
            });
        },
        // For JavaScript that answers a blocked wasm caller later, struct { volatile int32_t done, result; }: the caller waits
        // for `done` with emscripten_futex_wait.
        finish(op, result) {
            HEAP32[(op + 4) >> 2] = result;
            HEAP32[op >> 2] = 1;
            _emscripten_futex_wake(op, 1);
        },
        // f(ctx, ...) answers a call proxied to the running thread, and calls _emscripten_proxy_finish(ctx) later, from the
        // event loop. That unlinks ctx, which is on the caller's stack, from a list the thread has in a pthread key: as the
        // UI thread it would leave the list pointing into a stack that has moved on.
        owned(f) {
            return (ctx, ...rest) => { Coop.owner.set(ctx >>> 0, Coop.self()); return f(ctx, ...rest); };
        },
        // JavaScript run as thread tid between two activities: it may call into wasm but must not block.
        sync(tid, fn) {
            const t = Coop.threads.get(tid >>> 0);
            wasmExports["mono_wasm_coop_enter_sync"](tid, t.stack, t.size, t.tls);
            try { return fn(); } finally { wasmExports["mono_wasm_coop_leave_sync"](); }
        },

        mail(tid) {
            const t = Coop.threads.get(tid);
            if (!t || t.mail) return;
            t.mail = true;
            // a thread that is busy finds its mail when it is done, as a worker does; the UI thread's may not wait for it
            if (!t.busy || t.tid === Coop.main) Coop.drain(t);
        },
        drain(t) {
            Coop.spawn(t, () => { t.mail = false; return Coop.promising("mono_wasm_coop_check_mailbox")(); });
        },

        // What a copy of the heap would hold one half of.
        unquiet() {
            if (Coop.owner.size) return `${Coop.owner.size} proxied calls`;
            for (const t of Coop.threads.values()) {
                if (t.mail) return `mail for ${t.name}`;
                if (t.tid === Coop.main && t.busy) return "the UI thread";
            }
            for (const h of Coop.atFork) {
                const what = h.busy?.();
                if (what) return `${h.name}: ${what}`;
            }
            return "";
        },
        fork(child, arg, end) {
            Coop.why = Coop.unquiet();
            if (Coop.why) return 0;
            const begin = performance.now(), pid = ++Coop.children, chunks = [], state = {}, piece = 1 << 26;
            for (let at = 0; at < end; at += piece) chunks.push(HEAPU8.slice(at, Math.min(end, at + piece)).buffer);
            const transfer = [...chunks];
            for (const h of Coop.atFork) if (h.save) state[h.name] = h.save(transfer, pid);
            const threads = [...Coop.threads.values()].map(({ tid, stack, size, tls, busy, at, name }) => ({ tid, stack, size, tls, busy, at, name }));
            const self = Coop.self();
            const port = Coop.startChild({ pid, child, arg, end, chunks, state, threads, self, main: Coop.main, module: wasmModule }, transfer);
            Coop.link(pid, port);
            port.onerror = (ev) => { err(`[fork] child ${pid}: ${ev.message || "its worker failed"}`); Coop.ended(pid, 134); };
            out(`[fork] child ${pid}: ${(end / 1048576).toFixed(0)} MiB and ${threads.length} threads in ${(performance.now() - begin).toFixed(0)} ms, for ${threads.find((t) => t.tid === self)?.name}`);
            return pid;
        },
        // The child's half of init: `m` is what fork posted, and the heap is already the copy.
        adopt(m) {
            const x = wasmExports;
            Coop.main = m.main;
            for (const t of m.threads) Coop.threads.set(t.tid, { ...t, busy: 0, mail: false });
            Coop.start();
            x["mono_wasm_coop_fork_init"]();
            Coop.link(0, globalThis);
            for (const data of m.backlog) Coop.peers.get(0).port.onmessage({ data });
            for (const h of Coop.atFork) h.restore?.(m.state[h.name]);
            Coop.sync(m.self, () => x["mono_wasm_coop_fork_self"]());
            for (const { tid, busy, at, stack, size, tls } of m.threads) {
                if (!busy || tid === m.self) continue;
                const t = Coop.threads.get(tid);
                t.busy = 1;             // it frees itself on its own stack
                x["mono_wasm_coop_fork_abandon"](tid, at, stack, size, tls);
                t.busy = 0;
                if (t.dead) Coop.free(t);
            }
        },
        // before the instance is made: its memory is the parent's
        adoptMemory(m) {
            const need = Math.ceil(m.end / 65536) - (wasmMemory.buffer.byteLength / 65536);
            if (need > 0) wasmMemory.grow(need);
            updateMemoryViews();
            let at = 0;
            while (m.chunks.length) {
                const chunk = new Uint8Array(m.chunks.shift());
                HEAPU8.set(chunk, at);
                at += chunk.length;
            }
        },
        link(pid, port) {
            const peer = { port, queues: new Map(), code: undefined };
            Coop.peers.set(pid, peer);
            port.onmessage = ({ data }) => {
                if (data.ipc) {
                    const [channel, bytes] = data.ipc;
                    if (!peer.queues.has(channel)) peer.queues.set(channel, []);
                    peer.queues.get(channel).push(bytes);
                    wasmExports["mono_wasm_coop_ipc_wake"](pid, channel);
                } else if (data.print !== undefined) {
                    (data.error ? err : out)(data.print);
                } else if (data.exit !== undefined) {
                    Coop.ended(pid, data.exit);
                }
            };
        },
        ended(pid, code) {
            const peer = Coop.peers.get(pid);
            if (peer.code !== undefined) return;
            peer.code = code;
            peer.port.terminate?.();
            for (const h of Coop.atFork) h.ended?.(pid);
            wasmExports["mono_wasm_coop_ipc_wake"](pid, -1);
        },

        // The program failed. Its children hear that it is gone, as they would from a pipe: what they still have to save is
        // theirs to save.
        halt(code) {
            Coop.halted = ABORT = true;
            for (const { port, code: ended } of Coop.peers.values()) if (ended === undefined) port.postMessage({ exit: code });
        },

        stats() {
            const a = wasmExports["mono_wasm_coop_stats_addr"]();
            return { switches: Number(HEAP64[a >> 3]), preempted: Number(HEAP64[(a + 8) >> 3]), noSwitchBroken: Number(HEAP64[(a + 16) >> 3]),
                waiting: HEAP32[(a + 24) >> 2], ready: HEAP32[(a + 28) >> 2], hops: Coop.hops, threads: [...Coop.threads.values()].map((t) => `${t.tid.toString(16)}:${t.name}:${t.busy}`) };
        },
    },

    coop_park__deps: ["$Coop"],
    coop_park__async: true,
    coop_park__sig: "vi",
    coop_park: (id) => new Promise(Coop.parked(id)),
    coop_kick__deps: ["$Coop"],
    coop_kick__sig: "v",
    coop_kick: () => {
        if (Coop.running || Coop.scheduled) return;
        Coop.scheduled = true;
        queueMicrotask(() => { Coop.scheduled = false; Coop.pump(false); });
    },
    coop_note_tls__deps: ["$Coop"],
    coop_note_tls__sig: "vpp",
    coop_note_tls: (tid, tls) => { Coop.threads.get(tid).tls = tls; },

    coop_fork__deps: ["$Coop"],
    coop_fork__sig: "ippp",
    coop_fork: (child, arg, end) => Coop.fork(child, arg, end >>> 0),
    coop_fork_refused__deps: ["$Coop"],
    coop_fork_refused__sig: "v",
    coop_fork_refused: () => err(`[fork] refused: ${Coop.why || "other threads were still running"}`),
    coop_child_status__deps: ["$Coop"],
    coop_child_status__sig: "iip",
    coop_child_status: (pid, code) => {
        const peer = Coop.peers.get(pid);
        if (!peer) return -{{{ cDefs.ESRCH }}};
        if (peer.code === undefined) return 0;
        if (code) HEAP32[code >> 2] = peer.code;
        return 1;
    },
    coop_ipc_post__deps: ["$Coop"],
    coop_ipc_post__sig: "iiipi",
    coop_ipc_post: (pid, channel, data, length) => {
        const peer = Coop.peers.get(pid);
        if (!peer || peer.code !== undefined) return -{{{ cDefs.EPIPE }}};
        const bytes = HEAPU8.slice(data >>> 0, (data >>> 0) + length).buffer;
        peer.port.postMessage({ ipc: [channel, bytes] }, [bytes]);
        return 0;
    },
    coop_ipc_take__deps: ["$Coop", "malloc"],
    coop_ipc_take__sig: "iiip",
    coop_ipc_take: (pid, channel, data) => {
        const peer = Coop.peers.get(pid), queue = peer?.queues.get(channel);
        if (!queue?.length) return !peer || peer.code !== undefined ? -{{{ cDefs.EPIPE }}} : -{{{ cDefs.EAGAIN }}};
        const bytes = new Uint8Array(queue.shift()), copy = bytes.length ? _malloc(bytes.length) : 0;
        if (copy) HEAPU8.set(bytes, copy);
        HEAPU32[data >> 2] = copy;
        return bytes.length;
    },

    // ---- libpthread.js ----
    __pthread_create_js__deps: ["$Coop"],
    __pthread_create_js: (tid, attr, startRoutine, arg) => {
        const t = { tid, stack: HEAPU32[(tid + {{{ C_STRUCTS.pthread.stack }}}) >> 2], size: HEAPU32[(tid + {{{ C_STRUCTS.pthread.stack_size }}}) >> 2], tls: 0, busy: 0, mail: false, name: "new" };
        Coop.threads.set(tid, t);
        Coop.spawn(t, () => Coop.promising("mono_wasm_coop_thread_main")(startRoutine, arg));
        return 0;
    },
    // a detached thread calls this for itself, still on its own stack, and `done` frees it; pthread_join calls it for a
    // thread that is off its stack, or a microtask from it
    _emscripten_thread_cleanup__deps: ["$Coop"],
    _emscripten_thread_cleanup: (tid) => {
        const t = Coop.threads.get(tid);
        t.dead = true;
        if (!t.busy) Coop.free(t);
    },
    _emscripten_notify_mailbox_postmessage__deps: ["$Coop"],
    _emscripten_notify_mailbox_postmessage: (target, current) => Coop.mail(target),
    _emscripten_thread_mailbox_await: (tid) => {},

    // ---- what would go around the scheduler ----
    // A library that asks sleeps through asyncify where it can (SDL_Delay, the swap); the answer sends it down its threaded
    // path. mono-wasm-coop.c has emscripten_sleep for the others.
    emscripten_has_asyncify: () => 0,
    // polls the proxy queue in case the main thread is too busy to relay a message; nothing is relayed here
    _wasmfs_thread_utils_heartbeat: (queue) => {},
});
#endif
