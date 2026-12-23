/**
 * \file
 * Coop threads (WasmCoopThreads=true): every pthread a JSPI coroutine in one JavaScript realm. See mono-wasm-coop.c.
 */

#ifndef __MONO_WASM_COOP_H__
#define __MONO_WASM_COOP_H__

#include <glib.h>
#include <stdint.h>

/*
 * State that belongs to a JavaScript realm: to its function table and the modules instantiated in it. A pthread has a
 * realm of its own (a worker), so there this is per-pthread state. Coop threads share one, and the state with it: what one
 * of them installs, all of them can call. MONO_WASM_REALM_SHARED is for code that ends a pthread's state with the pthread.
 */
#if defined (HOST_BROWSER) && defined (MONO_WASM_COOP_THREADS)
#define MONO_WASM_REALM
#define MONO_WASM_REALM_SHARED 1
#else
#define MONO_WASM_REALM __thread
#define MONO_WASM_REALM_SHARED 0
#endif

#if MONO_WASM_REALM_SHARED

/*
 * PREEMPTION IS A COUNTDOWN. No other thread runs while this one does, so nothing can raise a flag for a loop to see.
 * Managed code counts its polls down instead (one load, a subtraction and a store) and looks at the clock when they are
 * used up. Whoever wants the running thread's attention sooner (a GC, a publication) stores 0.
 *
 * The JIT's modules import the address of this struct as s.g (mini-wasm-publish.inc): the emitted poll reads `countdown`
 * at MONO_WASM_COOP_COUNTDOWN_OFFSET, and `action` holds the WJ_ACT_ bits its helper answers.
 */
typedef struct {
	volatile int32_t action;
	volatile int32_t countdown;
} MonoWasmCoopPoll;
#define MONO_WASM_COOP_COUNTDOWN_OFFSET 4

extern MonoWasmCoopPoll mono_wasm_coop_poll;

/* The end of a countdown, at a GC safepoint: gives the CPU up if the slice is over, in a GC-safe region, so that a
 * collection need not switch back here to suspend this thread. */
void mono_wasm_coop_poll_slow (void);

static inline gboolean
mono_wasm_coop_poll_due (void)
{
	int32_t n = mono_wasm_coop_poll.countdown - 1;
	mono_wasm_coop_poll.countdown = n;
	return n < 0;
}

/* Raised around a section no other thread may see half done although it never blocks by itself. The countdown does not
 * switch inside one; a wait that does is counted (no_switch_broken) and its stack printed. */
extern volatile int32_t mono_wasm_coop_no_switch;

/* Per-thread state that lives at one address for the whole realm: out () puts it away for the thread that is leaving the
 * CPU, in () brings it back for the one that is resuming. Both run with that thread's TLS. */
typedef void (*MonoWasmCoopHook) (void);
void mono_wasm_coop_set_switch_hooks (MonoWasmCoopHook out, MonoWasmCoopHook in);

typedef struct {
	int64_t switches;
	int64_t preempted;
	int64_t no_switch_broken;       /* must read 0 */
	int32_t waiting;
	int32_t ready;
} MonoWasmCoopStats;
const MonoWasmCoopStats *mono_wasm_coop_get_stats (void);

#endif /* MONO_WASM_REALM_SHARED */

#endif /* __MONO_WASM_COOP_H__ */
