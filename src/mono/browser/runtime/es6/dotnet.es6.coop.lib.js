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
    $Coop__deps: ["emscripten_get_now", "$ExitStatus", "malloc"],
    $Coop: {
        resume: [],             // by activity: the resolver of its park, or what starts it
        threads: new Map(),     // by pthread_t: { tid, stack, size, tls, busy, mail, name, dead }
        main: 0,
        scheduled: false,       // a pump is on its way
        running: false,         // an activity is on the CPU (or a microtask away from it)
        hops: 0,
        timer: null,
        timerAt: 0,
        channel: null,
        spare: [],              // stacks for the UI thread's second activity and up
        ui: 0,                  // the UI thread's own stack is in use by an activity

        init() {
            const x = wasmExports;
            Coop.main = x["mono_wasm_coop_ui_thread"]();
            x["mono_wasm_coop_init"](0);
            Coop.threads.set(Coop.main, { tid: Coop.main, stack: 0, size: 0, tls: x["mono_wasm_coop_ui_tls"](), busy: 0, mail: false, name: "UI" });
            Coop.channel = new MessageChannel();
            Coop.channel.port1.onmessage = () => { Coop.scheduled = false; Coop.pump(true); };
        },

        // One activity runs until it parks or ends, and both come back here. The resolver is called with the event loop's
        // stack or a parked wasm stack below it; either way the activity itself goes on in a microtask of its own.
        pump(fromLoop) {
            if (Coop.running || Coop.scheduled) return;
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
        spawn(t, run) {
            const x = wasmExports, id = x["mono_wasm_coop_activity_new"]();
            let stack = t.stack, size = t.size, own = false, spare = 0;
            t.busy++;
            const done = (error) => {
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
                if (t.tid === Coop.main) {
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
            const t = Coop.threads.get(tid);
            if (!t) return Promise.reject(new Error(`[coop] no thread 0x${tid.toString(16)}`));
            return new Promise((resolve, reject) => {
                const go = () => Coop.spawn(t, () => Coop.promising(name)(...args).then(resolve, (e) => { reject(e); throw e; }));
                if (t.busy && t.tid !== Coop.main) (t.calls ||= []).push(go); else go();
            });
        },
        // JavaScript run as thread tid between two activities: it may call into wasm but must not block.
        sync(tid, fn) {
            const t = Coop.threads.get(tid);
            wasmExports["mono_wasm_coop_enter_sync"](tid, t.stack, t.size, t.tls);
            try { return fn(); } finally { wasmExports["mono_wasm_coop_leave_sync"](); }
        },

        mail(tid) {
            const t = Coop.threads.get(tid);
            if (!t || t.mail) return;
            t.mail = true;
            // a thread that is busy finds its mail when it is done, as a worker does; the UI thread's may not wait for it
            if (!t.busy || tid === Coop.main) Coop.drain(t);
        },
        drain(t) {
            Coop.spawn(t, () => { t.mail = false; return Coop.promising("mono_wasm_coop_check_mailbox")(); });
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
});
#endif
