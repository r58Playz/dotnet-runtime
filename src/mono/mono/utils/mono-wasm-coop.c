/**
 * \file
 * Coop threads: every pthread is a JSPI coroutine in ONE JavaScript realm (WasmCoopThreads=true, -sJSPI).
 *
 * No worker runs wasm, so nothing posts the shared memory and the page needs no cross-origin isolation. Emscripten's
 * libpthread stays as it is: what is replaced is what a thread is started, blocked and woken with, here and in
 * src/mono/browser/runtime/es6/dotnet.es6.coop.lib.js, which this file is one half of.
 *
 * AN ACTIVITY is one run of wasm on one stack: a thread's start routine, a drain of its mailbox, or a call the page makes
 * as that thread. It leaves the CPU only in coop_switch. At most one activity runs, and between activities the wasm
 * globals are the UI thread's, because an event handler may call into wasm at any time the event loop is running.
 *
 * What a switch saves is what the toolchain keeps per worker instance: the stack pointer, the stack limits, the TLS base
 * and pthread_self () with its two "main" flags. The runtime's own per-worker state is the JIT's, swapped through
 * mono_wasm_coop_set_switch_hooks.
 *
 * A wasm frame can be suspended only if no JavaScript frame lies between it and the activity's start. A wait below one
 * (a C callback out of a JavaScript library function) is a SuspendError; a wait from an event handler, with no activity at
 * all, is reported by coop_cannot_wait.
 *
 * FORK. One realm has one CPU. A second is had by copying the program into a worker (mono_wasm_fork), as an operating
 * system without threads would: memory is not shared afterwards, and what the two have to say to each other goes through
 * messages. The heap is copied and the module instantiated again, so every address and function pointer means the same. A
 * suspended stack is V8's and cannot be copied, which decides the rest:
 *   - the thread that forked goes on in a function of its own, on an empty stack;
 *   - a thread that was inside something is gone. Its exit runs in the child (coop_abandon), below the frames it was
 *     suspended in, so that the runtime forgets it; its locks stay locked;
 *   - a thread between two activities has nothing on its stack and lives on: WasmFS's, which answer proxied calls.
 * The child's realm is new: its function table holds what the module puts there, and the JIT's per-realm state
 * (MONO_WASM_REALM) is zeroed to say so. It installs what it calls from the bytes in the heap, as a new worker does in the
 * threaded build.
 */

#include "config.h"
#include <glib.h>
#include <mono/utils/mono-compiler.h>

#if defined (HOST_BROWSER) && defined (MONO_WASM_COOP_THREADS)

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <emscripten.h>
#include <emscripten/stack.h>
#include <emscripten/threading.h>
#include <mono/utils/mono-threads-coop.h>
#include <mono/utils/mono-wasm-coop.h>

/* emscripten's, not in a public header (system/lib/pthread, compiler-rt/stack_ops.S) */
extern void __set_thread_state (pthread_t self, int is_main_browser_thread, int is_main_runtime_thread, int can_block);
extern void _emscripten_stack_restore (uintptr_t sp);
extern void _emscripten_thread_exit (void *result);
extern void *_emscripten_tls_init (void);
extern void _emscripten_check_mailbox (void);
extern void _emscripten_thread_free_data (pthread_t t);
extern pthread_t emscripten_main_runtime_thread_id (void);

/* dotnet.es6.coop.lib.js */
extern void coop_park (int id);            /* suspends the calling activity until its resolver is called; the one Suspending import */
extern void coop_kick (void);              /* nothing is running and something became ready */
extern void coop_note_tls (pthread_t tid, void *tls);

__asm__ (".globaltype __tls_base, i32\n");

/* what follows is called by libpthread, which declares it, or by the JavaScript half */
#pragma clang diagnostic ignored "-Wmissing-prototypes"

typedef struct {
	uintptr_t sp, base, end;
	void *tls;
	pthread_t self;
} CoopRegs;

static CoopRegs coop_ui;                   /* the UI thread's, as it is between activities */
static uintptr_t coop_ui_top;              /* its stack pointer with nothing on its stack */

/* A thread variable that another file defines is reached through a global of the instance (wasm-ld's GOT.data.internal.<name>)
 * that holds its address, and that __wasm_init_tls sets: once an instance, which is once a thread where a thread has an instance.
 * Here every thread start would leave its own addresses behind for all the others, so a switch sets them, like the other registers.
 * The first to miss this was __wasm_lpad_context: a C++ catch read whether it matches from one thread and the personality function
 * had written it to another. Which variables have such a global is the linker's doing: scripts that link with this file compare the
 * name section of what they linked with the lists (ikvmcraft loader/coop/check-tls.py). */
#define COOP_TLS_GLOBAL(name) \
	__asm__ ("global.get __tls_base\n i32.const " #name "@TLSREL\n i32.add\n global.set " #name "@GOT@TLS\n")

/* the application's own, with the macro above */
__attribute__((weak)) void
mono_wasm_coop_app_tls (void)
{
}

static inline void
tls_globals_load (void)
{
	COOP_TLS_GLOBAL (__wasm_lpad_context);
	COOP_TLS_GLOBAL (__tls_locale);
	COOP_TLS_GLOBAL (__sig_pending);
	COOP_TLS_GLOBAL (mono_wasm_fence_word);
	COOP_TLS_GLOBAL (mono_wasm_jit_ci_only);
	COOP_TLS_GLOBAL (wasm_last_origin_section_len);
	mono_wasm_coop_app_tls ();
}

static inline void
regs_save (CoopRegs *r)
{
	r->sp = emscripten_stack_get_current ();
	r->base = emscripten_stack_get_base ();
	r->end = emscripten_stack_get_end ();
	r->tls = __builtin_wasm_tls_base ();
	r->self = pthread_self ();
}

static inline void
regs_load (const CoopRegs *r)
{
	void *tls = r->tls;
	int ui = r->self == coop_ui.self;
	__set_thread_state (r->self, ui, ui, 1);
	emscripten_stack_set_limits ((void *) r->base, (void *) r->end);
	__asm__ ("local.get %0\n global.set __tls_base\n" :: "r" (tls));
	tls_globals_load ();
	_emscripten_stack_restore (r->sp);
}

/* ---- ready activities, waits and timers ---- */

typedef struct CoopWait CoopWait;
struct CoopWait {
	CoopWait *next, *prev;             /* its bucket, oldest first */
	CoopWait *tnext, *tprev;           /* the timers, earliest first; tnext is NULL off the list */
	volatile void *addr;
	double deadline;
	int id;
	int result;
};

#define COOP_BUCKETS 256
#define COOP_MAX 4096                      /* activities at once; an id is in the ready queues at most once */

static CoopWait coop_bucket [COOP_BUCKETS];
static CoopWait coop_timers;

/* What is ready waits in one of three queues. `quick` goes first: threads that wait more than they run, for which a turn behind
 * everybody else's slice is most of what an operation takes (Minecraft hands every chunk it reads from one pool thread to
 * another). `busy` are the ones that compute. They have the CPU for one slice in every two at least, however many quick ones
 * there are. An activity's load tells them apart: the milliseconds it ran, less twice those it waited.
 *
 * `front` goes before the busy ones whatever it ran, and after the quick ones unless those kept it waiting for a turn. In it are the
 * UI thread's activities, for which other threads and the page wait, and the one that called mono_wasm_coop_foreground: it draws,
 * and a frame computes for longer than a slice, so that among the busy ones it would have one turn in so many. (It needs both:
 * Minecraft's main thread waits for a swap, which the UI thread does at the end of the frame's GL.) While there is a foreground the
 * busy ones have what it leaves, and one turn in as many as it said, half as long: what begins the next frame is an event, and the
 * event loop is not to wait for a whole slice either. */
typedef struct {
	int ring [COOP_MAX];
	unsigned head, tail;
} CoopQueue;
static CoopQueue coop_quick, coop_front, coop_busy;
static guint8 coop_is_front [COOP_MAX];
static int coop_foreground;                /* the activity that said it was, or 0 */
static int coop_busy_share = 2;            /* the busy ones have one turn in so many at least */
static float coop_load [COOP_MAX];
static double coop_left [COOP_MAX];        /* when it began to wait, and then when it was ready */
static double coop_busy_turn;              /* when a busy one last had its turn, or none wanted one */
static gboolean coop_due;                  /* the running one has its turn although others go before it */
#define COOP_LOAD_MAX 64                   /* a thread that computed for minutes is quick again after 32 ms of waiting */
static int coop_free_id [COOP_MAX], coop_nfree, coop_next_id = 1;
static int coop_nwait;                     /* waits in the buckets */
static uintptr_t coop_parked_sp [COOP_MAX]; /* by activity: its stack pointer where it is suspended */
static int coop_cur;                       /* the running activity, 0 between activities */
static gboolean coop_idle = TRUE;          /* the pump found nothing: a wake must kick it */
static double coop_slice_start;            /* when the running activity was resumed */
static double coop_loop_start;             /* when the event loop last had its turn */
static double coop_slice_ms = 8;
static double coop_turn_ms = 8;            /* a busy one's slice, and the event loop's longest wait: half of it beside a foreground */
static double coop_polled;                 /* when the running activity's countdown was last refilled */
static int32_t coop_polls = 4096;          /* the refill: adjusted until one lasts about half a millisecond */

MonoWasmCoopPoll mono_wasm_coop_poll;

volatile int32_t mono_wasm_coop_no_switch;
static MonoWasmCoopHook coop_hook_out, coop_hook_in;
static gboolean coop_ui_in;                /* the hooks' state is the UI thread's: the event loop is running */
static MonoWasmCoopStats coop_stats;

void
mono_wasm_coop_set_switch_hooks (MonoWasmCoopHook out, MonoWasmCoopHook in)
{
	coop_hook_out = out;
	coop_hook_in = in;
}

const MonoWasmCoopStats *
mono_wasm_coop_get_stats (void)
{
	return &coop_stats;
}

/* An activity is on the CPU again: what another one was asked for (a suspend, a publication) is this one's to answer. */
static inline void
coop_running (void)
{
	coop_polled = coop_slice_start;
	mono_wasm_coop_poll.countdown = mono_polling_required || mono_wasm_coop_poll.action ? 0 : coop_polls;
}

static void
ui_state_in (void)
{
	if (!coop_ui_in && coop_hook_in) {
		coop_hook_in ();
		coop_ui_in = TRUE;
	}
}

static void
ui_state_out (void)
{
	if (coop_ui_in) {
		coop_hook_out ();
		coop_ui_in = FALSE;
	}
}

static inline CoopWait *
bucket_of (volatile void *addr)
{
	uint32_t a = (uint32_t) (uintptr_t) addr >> 2;
	return &coop_bucket [(a ^ (a >> 8) ^ (a >> 16)) & (COOP_BUCKETS - 1)];
}

static inline gboolean
queue_empty (CoopQueue *q)
{
	return q->head == q->tail;
}

static inline gboolean
nothing_ready (void)
{
	return queue_empty (&coop_quick) && queue_empty (&coop_front) && queue_empty (&coop_busy);
}

static inline gboolean
busy_due (double now)
{
	return !queue_empty (&coop_busy) && now - coop_busy_turn >= coop_busy_share * coop_turn_ms;
}

static inline gboolean
front_due (double now)
{
	return !queue_empty (&coop_front) && now - coop_left [coop_front.ring [coop_front.head & (COOP_MAX - 1)]] >= coop_turn_ms;
}

static void
make_ready (int id, double now)
{
	CoopQueue *q = coop_is_front [id] ? &coop_front : coop_load [id] < coop_slice_ms ? &coop_quick : &coop_busy;
	g_assert (q->tail - q->head < COOP_MAX);
	q->ring [q->tail++ & (COOP_MAX - 1)] = id;
	coop_left [id] = now;
	if (coop_idle) {
		coop_idle = FALSE;
		coop_kick ();
	}
}

/* the running activity's slice, up to now */
static void
load_note (double now)
{
	coop_load [coop_cur] = MIN (COOP_LOAD_MAX, coop_load [coop_cur] + (float) (now - coop_slice_start));
	coop_slice_start = now;
}

static void
wait_finish (CoopWait *w, int result, double now)
{
	coop_load [w->id] = MAX (0, coop_load [w->id] - 2 * (float) (now - coop_left [w->id]));
	w->prev->next = w->next;
	w->next->prev = w->prev;
	if (w->tnext) {
		w->tprev->tnext = w->tnext;
		w->tnext->tprev = w->tprev;
	}
	coop_nwait--;
	w->result = result;
	make_ready (w->id, now);
}

static void
timers_run (double now)
{
	while (coop_timers.tnext != &coop_timers && coop_timers.tnext->deadline <= now)
		wait_finish (coop_timers.tnext, -ETIMEDOUT, now);
}

/* The one place an activity leaves the CPU. The locals live on the suspended stack. */
static void
coop_switch (void)
{
	CoopRegs r;
	int id = coop_cur;
	regs_save (&r);
	load_note (emscripten_get_now ());
	coop_left [id] = coop_slice_start;
	if (G_UNLIKELY (mono_wasm_coop_no_switch)) {
		/* a section that must be atomic for this realm (the JIT's admission) reached a wait: count it, and say where */
		if (coop_stats.no_switch_broken++ < 16)
			EM_ASM ({ console.error ("[coop] a switch inside a no-switch section: " + new Error ().stack); });
	}
	coop_stats.switches++;
	if (coop_hook_out)
		coop_hook_out ();
	if (r.base == coop_ui.base)
		coop_ui.sp = r.sp;         /* on the UI thread's own stack: an event handler's calls go below it */
	coop_parked_sp [id] = r.sp;
	coop_cur = 0;
	regs_load (&coop_ui);
	coop_park (id);
	if (r.base == coop_ui.base)
		coop_ui.sp = coop_ui_top;
	regs_load (&r);
	if (coop_hook_in)
		coop_hook_in ();
	coop_running ();
}

static void __attribute__ ((noreturn))
coop_cannot_wait (volatile void *addr)
{
	EM_ASM ({ console.error ("[coop] a blocking wait on 0x" + ($0 >>> 0).toString (16) + " outside an activity: " + new Error ().stack); }, addr);
	g_error ("a blocking wait on %p, called from the event loop, which cannot block", (void *) addr);
}

/* ---- what libpthread is built on ---- */

void *_emscripten_main_thread_futex;       /* defined beside the emscripten_futex_wake this file replaces */

int
emscripten_futex_wait (volatile void *addr, uint32_t val, double max_wait_ms)
{
	if (((intptr_t) addr & 3) != 0)
		return -EINVAL;
	if (*(volatile uint32_t *) addr != val)
		return -EWOULDBLOCK;
	if (!(max_wait_ms > 0)) {
		sched_yield ();
		return *(volatile uint32_t *) addr != val ? 0 : -ETIMEDOUT;
	}
	if (G_UNLIKELY (!coop_cur))
		coop_cannot_wait (addr);

	CoopWait w, *b = bucket_of (addr);
	w.addr = addr;
	w.id = coop_cur;
	w.result = 0;
	w.tnext = w.tprev = NULL;
	w.next = b;
	w.prev = b->prev;
	b->prev->next = &w;
	b->prev = &w;
	coop_nwait++;
	if (max_wait_ms < 1e12) {          /* INFINITY, and what callers use for it */
		w.deadline = emscripten_get_now () + max_wait_ms;
		CoopWait *at = coop_timers.tprev;
		while (at != &coop_timers && at->deadline > w.deadline)
			at = at->tprev;
		w.tnext = at->tnext;
		w.tprev = at;
		at->tnext->tprev = &w;
		at->tnext = &w;
	}
	coop_switch ();
	return w.result;
}

int
emscripten_futex_wake (volatile void *addr, int count)
{
	int n = 0;
	if (!addr || ((intptr_t) addr & 3) != 0 || count < 0)
		return -EINVAL;
	if (!coop_nwait)
		return 0;
	CoopWait *b = bucket_of (addr), *next;
	double now = 0;
	for (CoopWait *w = b->next; w != b && n < count; w = next) {
		next = w->next;
		if (w->addr == addr) {
			if (!n)
				now = emscripten_get_now ();
			wait_finish (w, 0, now);
			n++;
		}
	}
	return n;
}

/* Wakes a thread out of a wait so that it looks at its mailbox. The pump starts the UI thread's mail on a stack of its own
 * even while it waits, and another thread's when it is done, as a worker does. */
void
_emscripten_thread_notify (pthread_t target)
{
}

int
sched_yield (void)
{
	if (!coop_cur)
		return 0;
	double now = emscripten_get_now ();
	timers_run (now);
	load_note (now);
	/* What spins with a yield before it waits is on its way to a wait, and a quick thread makes way for quick ones only. If what it
	 * spins on is a busy one's to do, its load makes it one of those before long. One in front makes way for those whose turn is due. */
	gboolean busy = coop_load [coop_cur] >= coop_slice_ms;
	gboolean way = !queue_empty (&coop_quick) || (busy ? !queue_empty (&coop_front) : front_due (now)) ||
		(coop_is_front [coop_cur] ? busy_due (now) : busy && !queue_empty (&coop_busy));
	if (!way && now - coop_loop_start < coop_turn_ms)
		return 0;
	make_ready (coop_cur, now);
	coop_switch ();
	return 0;
}

void
mono_wasm_coop_poll_slow (void)
{
	double now = emscripten_get_now (), ran = now - coop_polled;
	/* an interpreted loop polls some ten times more slowly than a compiled one */
	if (ran < 0.25)
		coop_polls = MIN (coop_polls * 2, 1 << 20);
	else if (ran > 1)
		coop_polls = MAX (coop_polls / 2, 64);
	coop_polled = now;
	mono_wasm_coop_poll.countdown = coop_polls;
	if (!coop_cur || mono_wasm_coop_no_switch)
		return;
	ran = now - coop_slice_start;
	/* a busy one makes way for those that go before it sooner */
	gboolean busy = coop_load [coop_cur] >= coop_slice_ms, front = coop_is_front [coop_cur];
	gboolean others = !queue_empty (&coop_quick) || (!front && !queue_empty (&coop_front));
	if (ran < (busy && others && !coop_due ? coop_slice_ms / 4 : busy && !front ? coop_turn_ms : coop_slice_ms))
		return;
	timers_run (now);
	if (nothing_ready () && now - coop_loop_start < coop_turn_ms) {
		load_note (now);               /* nobody else wants it */
		return;
	}
	coop_stats.preempted++;
	MONO_ENTER_GC_SAFE;
	sched_yield ();
	MONO_EXIT_GC_SAFE;
}

/* the library's own is a suspending import */
void
emscripten_sleep (unsigned int ms)
{
	usleep (ms * 1000);
}

/*
 * Condition variables. musl links the waiters of one through nodes on their stacks, and a signal goes to the oldest: in a
 * forked child that is a thread that is gone, on a stack that has been freed. These are a sequence number and a futex, musl's
 * own scheme for a process-shared one. Nothing can come between reading the number and waiting on it here.
 */
#define COND_SEQ(c) (((volatile int32_t *) (c)) + 2)       /* _c_seq */
#define COND_CLOCK(c) (((int32_t *) (c)) [4])              /* _c_clock */

int
__pthread_cond_timedwait (pthread_cond_t *restrict c, pthread_mutex_t *restrict m, const struct timespec *restrict ts)
{
	double ms = INFINITY;
	int r = 0;
	if (ts) {
		struct timespec now;
		if (ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000 || clock_gettime (COND_CLOCK (c), &now))
			return EINVAL;
		ms = (double) (ts->tv_sec - now.tv_sec) * 1000 + (double) (ts->tv_nsec - now.tv_nsec) / 1e6;
	}
	int32_t seq = *COND_SEQ (c);
	int e = pthread_mutex_unlock (m);
	if (e)
		return e;
	if (ms > 0)
		r = emscripten_futex_wait (COND_SEQ (c), (uint32_t) seq, ms) == -ETIMEDOUT ? ETIMEDOUT : 0;
	else
		r = ETIMEDOUT;
	e = pthread_mutex_lock (m);
	return e ? e : r;
}

int
pthread_cond_timedwait (pthread_cond_t *restrict c, pthread_mutex_t *restrict m, const struct timespec *restrict ts)
{
	return __pthread_cond_timedwait (c, m, ts);
}

int
__private_cond_signal (pthread_cond_t *c, int n)
{
	++*COND_SEQ (c);
	emscripten_futex_wake (COND_SEQ (c), n < 0 ? INT_MAX : n);
	return 0;
}

int
pthread_cond_signal (pthread_cond_t *c)
{
	return __private_cond_signal (c, 1);
}

int
pthread_cond_broadcast (pthread_cond_t *c)
{
	return __private_cond_signal (c, -1);
}

/* ---- the pump's half (called from JavaScript with no wasm on the stack) ---- */

static void
waits_init (void)
{
	for (int i = 0; i < COOP_BUCKETS; i++)
		coop_bucket [i].next = coop_bucket [i].prev = &coop_bucket [i];
	coop_timers.tnext = coop_timers.tprev = &coop_timers;
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_init (double slice_ms)
{
	waits_init ();
	regs_save (&coop_ui);
	coop_ui_top = coop_ui.sp;
	if (slice_ms > 0)
		coop_slice_ms = coop_turn_ms = slice_ms;
}

static void
foreground_set (int id, int share)
{
	coop_is_front [coop_foreground] = FALSE;
	coop_foreground = id;
	coop_is_front [id] = id != 0;
	coop_turn_ms = id ? coop_slice_ms / 2 : coop_slice_ms;
	coop_busy_share = share;
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_foreground (int share)
{
	if (coop_cur)
		foreground_set (coop_cur, MAX (2, share));
}

EMSCRIPTEN_KEEPALIVE int
mono_wasm_coop_activity_new (int front)
{
	int id = coop_nfree ? coop_free_id [--coop_nfree] : coop_next_id++;
	g_assert (id < COOP_MAX);
	coop_load [id] = 0;
	coop_is_front [id] = front;
	return id;
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_ready (int id)
{
	make_ready (id, emscripten_get_now ());
}

/* The next activity to run, or 0. A return of -1 asks for a turn of the event loop first. */
EMSCRIPTEN_KEEPALIVE int
mono_wasm_coop_next (double now, int from_loop)
{
	if (from_loop)
		coop_loop_start = now;
	timers_run (now);
	if (nothing_ready ()) {
		coop_idle = TRUE;
		ui_state_in ();
		return 0;
	}
	coop_idle = FALSE;
	if (now - coop_loop_start >= coop_turn_ms) {
		ui_state_in ();
		return -1;
	}
	ui_state_out ();
	if (queue_empty (&coop_busy))
		coop_busy_turn = now;
	CoopQueue *q = &coop_front;
	coop_due = TRUE;
	if (busy_due (now)) {
		q = &coop_busy;
	} else if (!front_due (now)) {
		coop_due = FALSE;
		q = !queue_empty (&coop_quick) ? &coop_quick : !queue_empty (&coop_front) ? &coop_front : &coop_busy;
	}
	if (q == &coop_busy)
		coop_busy_turn = now;
	coop_cur = q->ring [q->head++ & (COOP_MAX - 1)];
	coop_slice_start = now;
	return coop_cur;
}

/* Milliseconds until the earliest timer, or -1. */
EMSCRIPTEN_KEEPALIVE double
mono_wasm_coop_next_timer (double now)
{
	if (coop_timers.tnext == &coop_timers)
		return -1;
	return MAX (0, coop_timers.tnext->deadline - now);
}

/* An activity's first instructions: `stack` is the high end. Called from JavaScript, so no C frame is live on either stack. */
EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_enter (pthread_t tid, uintptr_t stack, uintptr_t size, void *tls)
{
	CoopRegs r = { stack, stack, stack - size, tls, tid };
	if (tid == coop_ui.self && !stack) {
		r = coop_ui;               /* on its own stack */
		r.sp = coop_ui_top;
	}
	regs_load (&r);
	if (coop_hook_in && tls)
		coop_hook_in ();
	coop_running ();
}

/* An activity ended, by returning or by a throw that skipped its frames. */
EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_leave (int id, int own_stack)
{
	if (coop_hook_out)
		coop_hook_out ();          /* the globals are still the thread's: its next activity finds its state */
	if (own_stack)
		coop_ui.sp = coop_ui_top;
	coop_cur = 0;
	regs_load (&coop_ui);
	if (id == coop_foreground)
		foreground_set (0, 2);
	coop_free_id [coop_nfree++] = id;
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_thread_main (void *(*start_routine) (void *), void *arg)
{
	/* the first instruction of a new pthread: it has no TLS block before this */
	void *tls = _emscripten_tls_init ();
	coop_note_tls (pthread_self (), tls);
	if (coop_hook_in)
		coop_hook_in ();
	_emscripten_thread_exit (start_routine (arg));
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_check_mailbox (void)
{
	_emscripten_check_mailbox ();
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_thread_free (pthread_t tid)
{
	_emscripten_thread_free_data (tid);
}

EMSCRIPTEN_KEEPALIVE pthread_t
mono_wasm_coop_ui_thread (void)
{
	return emscripten_main_runtime_thread_id ();
}

EMSCRIPTEN_KEEPALIVE pthread_t
mono_wasm_coop_self (void)
{
	return pthread_self ();
}

EMSCRIPTEN_KEEPALIVE void *
mono_wasm_coop_ui_tls (void)
{
	return __builtin_wasm_tls_base ();
}

/* Runs a function of the page's as another thread with nothing suspended: the caller restores with mono_wasm_coop_leave_sync. */
static CoopRegs coop_sync_saved;

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_enter_sync (pthread_t tid, uintptr_t stack, uintptr_t size, void *tls)
{
	ui_state_out ();
	regs_save (&coop_sync_saved);
	mono_wasm_coop_enter (tid, stack, size, tls);
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_leave_sync (void)
{
	if (coop_hook_out)
		coop_hook_out ();
	regs_load (&coop_sync_saved);
	ui_state_in ();
}

EMSCRIPTEN_KEEPALIVE const MonoWasmCoopStats *
mono_wasm_coop_stats_addr (void)
{
	coop_stats.waiting = coop_nwait;
	coop_stats.ready = coop_quick.tail - coop_quick.head + coop_front.tail - coop_front.head + coop_busy.tail - coop_busy.head;
	return &coop_stats;
}

/* ---- fork ---- */

extern int coop_fork (int (*child) (void *), void *arg, void *end);   /* copies [0, end). The child's id, or 0: not now */
extern void coop_fork_refused (void);                          /* says what it was waiting for */
extern int coop_child_status (int pid, int *code);             /* 1 it exited, 0 it runs, or -ESRCH */
extern int coop_ipc_post (int pid, int channel, const void *data, int length);
extern int coop_ipc_take (int pid, int channel, void **data);  /* the length, or -EAGAIN or -EPIPE */

static MonoWasmForkHook coop_fork_hook;
int32_t mono_wasm_coop_burying;

/* The page wakes a receiver through one of these: a message for (pid, channel), or the end of pid, which is all of them. */
#define COOP_IPC_WORDS 64
static volatile int32_t coop_ipc_seq [COOP_IPC_WORDS];

EMSCRIPTEN_KEEPALIVE volatile int32_t *
mono_wasm_coop_ipc_word (int pid, int channel)
{
	return &coop_ipc_seq [((unsigned) pid * 7 + (unsigned) channel) % COOP_IPC_WORDS];
}

EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_ipc_wake (int pid, int channel)
{
	for (int i = 0; i < COOP_IPC_WORDS; i++) {
		volatile int32_t *word = &coop_ipc_seq [i];
		if (channel >= 0 && word != mono_wasm_coop_ipc_word (pid, channel))
			continue;
		++*word;
		emscripten_futex_wake (word, INT_MAX);
	}
}

void
mono_wasm_coop_set_fork_hook (MonoWasmForkHook hook)
{
	coop_fork_hook = hook;
}

EMSCRIPTEN_KEEPALIVE int
mono_wasm_fork (int (*child) (void *), void *arg, int timeout_ms)
{
	static volatile int32_t never;
	double until = emscripten_get_now () + timeout_ms;
	if (G_UNLIKELY (!coop_cur))
		coop_cannot_wait (&never);
	for (;;) {
		double now = emscripten_get_now ();
		timers_run (now);
		if (nothing_ready ()) {
			/* the copy finds this thread's own state where a switch would have left it */
			if (coop_hook_out)
				coop_hook_out ();
			int pid = coop_fork (child, arg, sbrk (0));
			if (pid)
				return pid;
		}
		if (now >= until) {
			coop_fork_refused ();
			return -EAGAIN;
		}
		emscripten_futex_wait (&never, 0, 1);
	}
}

/* The child's first instructions, in an instance that has only been made: its data is the copy, its registers are not set. */
EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_fork_init (void)
{
	extern char __start_mono_wasm_realm [], __stop_mono_wasm_realm [];
	coop_ui.sp = coop_ui_top;
	regs_load (&coop_ui);
	waits_init ();
	coop_quick.head = coop_quick.tail = coop_front.head = coop_front.tail = coop_busy.head = coop_busy.tail = 0;
	coop_busy_turn = 0;
	foreground_set (0, 2);
	coop_nfree = 0;
	coop_next_id = 1;
	coop_nwait = 0;
	coop_cur = 0;
	coop_idle = TRUE;
	coop_ui_in = FALSE;
	coop_loop_start = coop_slice_start = 0;
	mono_wasm_coop_no_switch = 0;
	mono_wasm_coop_poll.action = 0;
	mono_wasm_coop_poll.countdown = 0;
	memset (&coop_stats, 0, sizeof (coop_stats));
	memset (__start_mono_wasm_realm, 0, __stop_mono_wasm_realm - __start_mono_wasm_realm);
	/* the hooks' shared state was the realm's too: the first activity brings its thread's in */
}

/* As the thread that forked, inside Coop.sync. */
EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_fork_self (void)
{
	if (coop_fork_hook)
		coop_fork_hook (MONO_WASM_FORK_SELF);
}

/* A thread that was suspended when the program forked exits, below the frames it was suspended in: cleanup handlers and
 * whatever else they hold are still there. */
EMSCRIPTEN_KEEPALIVE void
mono_wasm_coop_fork_abandon (pthread_t tid, int id, uintptr_t stack, uintptr_t size, void *tls)
{
	static CoopRegs saved;
	CoopRegs r = { (coop_parked_sp [id] - 256) & ~(uintptr_t) 15, stack, stack - size, tls, tid };
	if (!tls)
		return;                    /* it had not run yet */
	regs_save (&saved);
	regs_load (&r);
	if (coop_hook_in)
		coop_hook_in ();
	mono_wasm_coop_burying = 1;
	_emscripten_thread_exit (NULL);
	mono_wasm_coop_burying = 0;
	regs_load (&saved);
}

EMSCRIPTEN_KEEPALIVE int
mono_wasm_coop_fork_main (int (*child) (void *), void *arg)
{
	if (coop_fork_hook)
		coop_fork_hook (MONO_WASM_FORK_RUNTIME);
	return child (arg);
}

static gboolean
ipc_wait (int pid, int channel, int32_t seq, double until)
{
	double ms = until - emscripten_get_now ();
	return ms > 0 && emscripten_futex_wait (mono_wasm_coop_ipc_word (pid, channel), (uint32_t) seq, ms) != -ETIMEDOUT;
}

EMSCRIPTEN_KEEPALIVE int
mono_wasm_fork_wait (int pid, int *code, int timeout_ms)
{
	double until = timeout_ms < 0 ? INFINITY : emscripten_get_now () + timeout_ms;
	for (;;) {
		int32_t seq = *mono_wasm_coop_ipc_word (pid, 0);
		int r = coop_child_status (pid, code);
		if (r)
			return r < 0 ? r : 0;
		if (!ipc_wait (pid, 0, seq, until))
			return -ETIMEDOUT;
	}
}

EMSCRIPTEN_KEEPALIVE int
mono_wasm_ipc_send (int pid, int channel, const void *data, int length)
{
	return coop_ipc_post (pid, channel, data, length);
}

EMSCRIPTEN_KEEPALIVE int
mono_wasm_ipc_receive (int pid, int channel, void **data, int timeout_ms)
{
	double until = timeout_ms < 0 ? INFINITY : emscripten_get_now () + timeout_ms;
	for (;;) {
		int32_t seq = *mono_wasm_coop_ipc_word (pid, channel);
		int n = coop_ipc_take (pid, channel, data);
		if (n != -EAGAIN)
			return n;
		if (!ipc_wait (pid, channel, seq, until))
			return -ETIMEDOUT;
	}
}

#else

MONO_EMPTY_SOURCE_FILE (mono_wasm_coop);

#endif
