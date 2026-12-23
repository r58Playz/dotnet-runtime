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
/* A section of their own, all zero to begin with: a forked child has a new realm and zeroes the section (below). */
#define MONO_WASM_REALM __attribute__ ((section ("mono_wasm_realm")))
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

/* For the application, from the thread that draws: until its activity ends it goes before every other one that computes, and those keep
 * one turn in `share`. One at a time; a forked child begins with none. */
void mono_wasm_coop_foreground (int share);

/*
 * FORK: a child is a copy of the heap in a worker, with a new instance of the module and one thread, the one that forked,
 * running a function of its own on an empty stack. mono-wasm-coop.c describes it. mono_wasm_fork and what is below it are
 * for the application, called as P/Invokes or from its C.
 */

/* Runs in the child. SELF: as the thread that forked, before anything else is run, and it must not allocate managed
 * memory. RUNTIME: every other thread is gone, and managed code may run. */
typedef enum {
	MONO_WASM_FORK_SELF,
	MONO_WASM_FORK_RUNTIME
} MonoWasmForkPhase;
typedef void (*MonoWasmForkHook) (MonoWasmForkPhase phase);
void mono_wasm_coop_set_fork_hook (MonoWasmForkHook hook);
/* a dead thread is exiting in the child: what it held stays held, by an owner that is never seen again */
extern int32_t mono_wasm_coop_burying;

/* Copies the program. Waits up to timeout_ms for a moment at which every other thread is blocked, in a wait rather than in
 * the middle of something, and no proxied call or storage request is unanswered. Returns the child's id, or -EAGAIN if
 * there was none; in the child, `child (arg)` runs instead, and what it returns is the child's exit code. */
int mono_wasm_fork (int (*child) (void *), void *arg, int timeout_ms);
/* The exit code of a child through `code`: 0, or -ETIMEDOUT or -ESRCH */
int mono_wasm_fork_wait (int pid, int *code, int timeout_ms);
/* Messages between a program and its children: ordered in a channel, never dropped, not bounded. pid 0 is the parent.
 * send returns 0, or -EPIPE when the other is gone. receive returns the length and a malloc'ed copy (NULL for an empty one), or
 * -ETIMEDOUT, or -EPIPE when the other is gone and everything it sent was received; timeout_ms -1 waits. */
int mono_wasm_ipc_send (int pid, int channel, const void *data, int length);
int mono_wasm_ipc_receive (int pid, int channel, void **data, int timeout_ms);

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
