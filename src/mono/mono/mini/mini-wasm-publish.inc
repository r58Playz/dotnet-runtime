/* Asynchronous code-generation publication. Included by mini-wasm.c so the registry and per-worker
 * admission state remain private to one translation unit while publication evolves independently. */

/* ================================================================================================== *
 * ASYNCHRONOUS REPUBLICATION
 *
 * The problem this exists for, stated once. A JITted method's bytes are published process-wide, but each
 * worker instantiates its own WebAssembly.Instance and writes its own function table -- ONE WORKER CANNOT
 * WRITE ANOTHER'S -- and generated code call_indirects an f-slot with NO liveness check, by design. So a
 * live f-slot is repointed by its owning worker. Publication appends an immutable generation record and
 * each worker adopts pending records at a JIT safepoint before returning to managed code. Workers need not
 * synchronize with one another: an old frame may finish against a coherent old generation while another
 * worker has already installed the replacement.
 *
 * WHAT IS REUSED RATHER THAN BUILT. Two things already exist and are proven:
 *   - the GENERATION mechanism: wj_desc_generation[desc] != re->generation already makes a worker drop its
 *     admission cache and re-instantiate (mono_wasm_jit_admit). Bumping re->generation is the whole
 *     publication step.
 *   - mono_wasm_jit_admit itself does the re-instantiation, in dependency order, with every refusal
 *     counted. The drain below calls it rather than reimplementing a second, less-tested installer.
 * The additional guarantee is the emitted epoch check: a worker cannot pass a JIT safepoint with a
 * publication it has not adopted.
 *
 * WHY AN EPOCH AND A LOG, not a single "current batch". A thread drains at a JIT safepoint or managed
 * re-entry. A thread in GC-SAFE can sit out SEVERAL publications
 * -- it is not executing JIT code meanwhile, so its stale entries are harmless until it returns -- and
 * then must catch up on ALL of them. A single slot would lose the earlier ones. The log is append-only and
 * never freed, per this file's ownership rule: it is read lock-free by every worker and nothing recalls it.
 * ================================================================================================== */

/* One rendezvous: the descriptors republished, and the epoch that publication established. */
typedef struct {
	gint32  epoch;
	gint32  n;
	gint32 *desc;     /* owned, never freed */
	gint32  prompt;   /* WJ_RV_PROMPT: every thread that had a member installed adopts it at once (wj_drain_defer) */
} WjRendezvous;
/* A publication whose displaced bodies are NOT still correct: a hook (detour or Undo) and anything compiled for one. Every
 * other publication replaces a body by one of the same behaviour (a B4 group or re-frame, an IKVM generation-2 relink,
 * a CHA re-emission: tiering.c "merely SLOWER", CHA_DEP's word checks), so a thread may keep the old one
 * (MONO_WASM_JIT_DRAIN_HOT). Unknown callers get PROMPT. */
#define WJ_RV_PROMPT 1

/* CHUNKED, AND BOUNDED ONLY IN PRINCIPLE (plan H3). One 4,096-entry array used to be the whole log, and its
 * exhaustion was a latch refusing every later publication: past it a body swap never reached another worker's
 * table. Chunks are allocated under the publication lock and published before the epoch that indexes them, so a
 * reader below the epoch always finds its chunk; never freed, like the records. */
#define WJ_RV_CHUNK_BITS 12
#define WJ_RV_CHUNK      (1 << WJ_RV_CHUNK_BITS)
#define WJ_RV_CHUNKS     4096
#define WJ_RV_LOG_MAX    (WJ_RV_CHUNK * WJ_RV_CHUNKS)   /* 16 M rendezvous per process; see wj_rv_log_full */
static WjRendezvous * volatile wj_rv_chunk [WJ_RV_CHUNKS];
static volatile gint32 wj_global_epoch;      /* published LAST, after the log entry's contents */
static gint32 wj_rv_log_full;                /* 1 once the log is exhausted: refuse further rendezvous */

static inline WjRendezvous *
wj_rv_at (gint32 i)
{
	return &wj_rv_chunk [i >> WJ_RV_CHUNK_BITS][i & (WJ_RV_CHUNK - 1)];
}

/* This thread's position in the log, and the re-entrancy guard. Both __thread: the drain runs on the
 * thread that owns the table it is fixing, and nothing else reads them. */
static MONO_WASM_REALM gint32 wj_local_epoch;
/* H6: the newest rendezvous epoch a hook published (set before its wait scans the threads). A drain that has adopted
 * less than this keeps going before it returns; see the loop at the end of mono_wasm_jit_rendezvous_drain. */
static volatile gint32 wj_hook_epoch;
static MONO_WASM_REALM int    wj_draining;
/* Has THIS thread ever drained? Turns the global drain count into a participation count, which is the
 * number the positive control actually needs -- "some thread drained 500 times" and "every thread drained"
 * are different claims and only the second one proves the rendezvous reached the whole fleet. */
static MONO_WASM_REALM int    wj_drained_ever;

/*
 * DESCRIPTORS THIS THREAD OWES A RE-ADMISSION, carried forward instead of pinning the epoch.
 *
 * The first version stopped the walk at the first refusal and refused to advance wj_local_epoch, so that
 * the generated safepoint check would take the slow path again. Against a refusal that CLEARS that is
 * right. Against one that does not it is catastrophic, and the emitted check makes it so: local != global
 * stays true forever, so every loop back-edge in every JITted method on this worker calls the drain,
 * which walks the log and re-runs a full dependency-closure DFS. That is R244's refusal storm -- 14-23
 * million refusals per run, 26% of the client thread -- relocated onto the hottest path in the program.
 *
 * A bounded per-thread carry list separates the two questions: the epoch always advances, and the owed
 * work is retried at the next safepoint until it succeeds. Refusals here are ordinary (a dependency this
 * worker has not registered yet) and clear on their own.
 *
 * ON OVERFLOW the old pinning behaviour is restored for that one drain, because the alternative is to
 * DROP a re-admission -- and a dropped one leaves this worker calling the superseded body at a live
 * f-slot with nothing that will ever revisit it. For an IKVM generation-2 swap that is merely slower; for
 * a detour it is the patch silently not applied. Counted, so "the list never overflows" is a reading.
 */
#define WJ_RV_RETRY_MAX 64
/*
 * AND AN ATTEMPT BOUND, because the list could not previously drop ANYTHING.
 *
 * An entry left this list on one condition only: mono_wasm_jit_admit succeeding. But admit has refusals
 * that are permanent by construction -- re->orphaned, state 3 past WJ_PERMFAIL_MAX, an ABI/identity
 * mismatch, install-budget exhaustion -- and none of them was filtered before the entry was parked here.
 * One such entry keeps wj_rv_retry_n > 0 forever, and the consequences compound:
 *
 *   - mono_wasm_jit_rendezvous_drain can never take its fast-path early return;
 *   - so the safepoint helper re-raises WJ_ACT_PUB on this worker at the bottom of every poll;
 *   - so `global.get 9; i32.load; if` is TRUE at EVERY LOOP BACK-EDGE in every JITted method here;
 *   - so each back-edge runs a full drain: up to 64 admits, each walking a DFS budgeted at
 *     wj_reg_n + 256 -- tens of thousands of nodes on this workload.
 *
 * The thread then burns a core while `registered` never moves: R269's "admit shows no delta for the whole
 * phase, faults=[]" and R275's two threads at 92% with nothing to show for it.
 *
 * This is CLAUDE.md's admission rule arriving from a fourth direction -- "a refusal that can never clear,
 * fed by a retry path that cannot drop" -- and the comment ten lines below states the assumption it
 * breaks: "the delay is bounded by the refusal clearing". The fix is not to enumerate the permanent
 * refusals (admit's refusal set is large, and a new one would silently reopen this): it is to make the
 * retry itself finite, so ANY non-clearing condition is survivable whether or not it was anticipated.
 *
 * 64 ATTEMPTS, and the bound is loose on purpose. Drains happen at safepoint rate -- microseconds apart
 * under load -- so this is not a deadline in wall time and must not be read as one; it is "this worker
 * tried hard and is now getting on with its life". Dropping costs THIS worker the newer body for THIS
 * descriptor: it keeps calling its own instantiation of the previous module, which is self-consistent and
 * correct, just missing the improvement. That is strictly better than the alternative, which is the whole
 * tier on this thread running at safepoint-drain speed forever.
 */
#define WJ_RV_RETRY_ATTEMPTS 64
static MONO_WASM_REALM gint32 wj_rv_retry [WJ_RV_RETRY_MAX];
static MONO_WASM_REALM gint32 wj_rv_retry_tries [WJ_RV_RETRY_MAX];
static MONO_WASM_REALM int    wj_rv_retry_n;
/* Consecutive safepoint polls that ended with WJ_ACT_PUB still owed. See WJC_ACT_PUB_RERAISE_MAX. */
static MONO_WASM_REALM gint32 wj_pub_reraise;

/*
 * THE PER-WORKER SAFEPOINT ACTION WORD, and why the emitted check reads one word rather than two.
 *
 * A JIT safepoint now has two reasons to be taken -- the GC wants to suspend, or this worker has a code
 * publication it has not adopted -- and the first version tested them separately in emitted code:
 *
 *     i32.const &mono_polling_required ; i32.load
 *     i32.const &wj_global_epoch ; i32.load ; global.get 9 ; i32.load ; i32.ne ; i32.or ; if
 *
 * i.e. two extra loads, an i32.ne and an i32.or on EVERY LOOP BACK-EDGE IN THE TIER, since that is where
 * mono puts OP_GC_SAFE_POINT. Paying that everywhere to support a feature whose rate is ~574 publications
 * a run is the wrong trade, and it is avoidable: the two reasons can share one word if the word is
 * per-worker, because then either writer can set it and the worker itself clears it.
 *
 *     global.get 9 ; i32.load ; if          <- exactly what HEAD emitted for the GC flag alone
 *
 * The word lives in a process-wide slab rather than in __thread storage for one reason: OTHER THREADS
 * WRITE IT. A publisher and the GC suspend initiator both have to reach every worker's word, and a
 * `__thread` address is only obtainable by the owning thread. Slots are claimed on first use and never
 * released -- a thread that exits parks its slot, which is the same bounded-retention trade the registry
 * makes, and WJC_WORKER_SLOTS says how close to the cap the process gets.
 *
 * CLEARING IS BY RECOMPUTATION FROM TRUTH, not by the writers. Each writer only ever SETS, so a lost
 * update costs a spurious helper call; only the owning worker clears, and it does so by re-deriving both
 * conditions after servicing them. The failure mode that matters is a MISSED SET, and both writers set
 * after making their condition true, so any safepoint reached afterwards observes it.
 */
#define WJ_ACT_GC   1
#define WJ_ACT_PUB  2
/* MONO_WASM_JIT_EDGE_SAMPLE (R295): take one call-edge sample at this worker's next ENTRY poll. Raised by a
 * main-thread timer, cleared by the owner like the other two; see mono_wasm_jit_safepoint_poll_entry. */
#define WJ_ACT_SAMPLE 4
/* R355 (MONO_WASM_JIT_T2_SAMPLE_LOOP=2): the tier-2 sample an entry poll took is followed by a second one at this
 * worker's next LOOP poll. Above the low byte on purpose: in that mode entry polls read the word with i32.load8_u,
 * so the owed sample never sends an entry poll to its helper; only back-edges see it. Raised by the owner. */
#define WJ_ACT_LOOP_SAMPLE 0x100
static MONO_WASM_REALM int wj_sample_defer;   /* loop polls a pending sample request has survived; see the poll */
static volatile double wj_edge_tick_ms;   /* emscripten_get_now () at the last sampling tick */

/*
 * IS THIS THREAD RUNNING JIT CODE? (MONO_WASM_JIT_DRAIN_HOT, mini-wasm.c.) The sampler raises WJ_ACT_SAMPLE on every
 * worker each tick; a thread that takes it at a poll within 2 ms of the tick was running JIT code then -- the sampler's
 * own "only a thread that was already running" rule. Ticks answered are counted in ~1 s windows (this one and the last),
 * so a thread woken once from a long wait is not hot, and one that runs JIT code a few percent of the time is.
 */
static MONO_WASM_REALM double wj_act_last;     /* the last tick answered (its emscripten_get_now) */
static MONO_WASM_REALM double wj_act_win;      /* the current window's start */
static MONO_WASM_REALM gint32 wj_act_n, wj_act_prev;   /* ticks answered in this window, in the last */

/*
 * GROUPS THIS THREAD KEPT THE OLD BODIES OF (wj_drain_defer), as each one's logged representative. Bounded: past it a
 * thread adopts at once, as before. Adopted in slices (wj_drain_slice) at ticks this thread answers, at most one slice
 * every MONO_WASM_JIT_DRAIN_PACE_MS. Per pthread, and a reused worker's next pthread starts empty with its table reset
 * (mono_jiterp_wasm_jit_worker_reuse).
 */
/* What the current drain did, for its slow-drain line: [0] descriptors adopted at once from a prompt publication, [1] from
 * a non-prompt one (not deferrable here: state, slots or a full list), [2] groups listed, [3] descriptors skipped (never
 * installed here), [4] slice groups adopted, [5] slice ms, [6] retry-list admissions, [7] the most modules one prefetch
 * admission instantiated, [8] the most one slice's group admission did. Reset as the drain starts. */
static MONO_WASM_REALM gint64 wj_dr [9];
#define WJ_DFR_MAX 1024
static MONO_WASM_REALM gint32 wj_dfr [WJ_DFR_MAX];
static MONO_WASM_REALM gint32 wj_dfr_n;
static MONO_WASM_REALM double wj_dfr_last;     /* the last slice */
static MONO_WASM_REALM gboolean wj_dfr_due;    /* a slice is owed at this thread's next drain */

static MONO_WASM_REALM double wj_act_tick_seen;   /* the tick last looked at, so each one counts once */

static gboolean
wj_thread_hot (double now)
{
	extern int mono_wasm_jit_drain_hot;
	if (mono_wasm_jit_drain_hot <= 0 || wj_edge_tick_ms <= 0)
		return TRUE;   /* deferral off, or no sampler: every thread adopts at once */
	return now - wj_act_last <= 1000.0 && wj_act_n + wj_act_prev >= mono_wasm_jit_drain_hot;
}

/* At a poll that saw WJ_ACT_SAMPLE: count the tick if this thread took it within 2 ms, and owe a slice if one is due. */
static void
wj_note_tick (void)
{
	extern int mono_wasm_jit_drain_pace_ms;
	double t = wj_edge_tick_ms, now;
	if (t == wj_act_tick_seen)
		return;
	wj_act_tick_seen = t;
	now = emscripten_get_now ();
	if (now - t > 2.0)
		return;
	if (now - wj_act_win >= 1000.0) {
		wj_act_prev = now - wj_act_win < 2000.0 ? wj_act_n : 0;
		wj_act_n = 0;
		wj_act_win = now;
	}
	wj_act_n++;
	wj_act_last = now;
	if (wj_dfr_n > 0 && now - wj_dfr_last >= (double) mono_wasm_jit_drain_pace_ms && wj_thread_hot (now))
		wj_dfr_due = TRUE;   /* taken by the drain this poll runs next */
}
#define WJ_WORKER_MAX 1024
/* ONE WORD PER CACHE LINE (plan2x F5). Other threads write these words -- the sampling timer raises a bit on every
 * worker, each owner clears its own -- and packed 16 to a line, every such write invalidated the line under the
 * server thread's poll: the g2 ledger read 0.12 M L1 misses per tick on safepoint polls, where HotSpot has none. */
/* `acked` (plan H6): the newest rendezvous epoch this worker has fully adopted -- written by its own drain, read by a
 * hook's acknowledgement wait. Same line as `w`: both are written by the owner, and only the wait reads `acked`. */
typedef struct { volatile gint32 w; volatile gint32 acked; gint32 pad [14]; } WjActionWord;
static WjActionWord wj_worker_action [WJ_WORKER_MAX];
static volatile gint32 wj_worker_n;
static volatile gint32 wj_worker_action_overflow;      /* the shared always-set fallback; see below */
#if MONO_WASM_REALM_SHARED
/* One realm, one word, beside the countdown the emitted poll reads (mono-wasm-coop.h). No thread claims a slot, so a hook's
 * wait (H6) finds nobody to wait for: the realm has adopted what the waiter itself has. */
static volatile gint32 *const wj_my_action = &mono_wasm_coop_poll.action;
static volatile gint32 *const wj_my_ack = &wj_worker_action [0].acked;
#else
static __thread volatile gint32 *wj_my_action;
static __thread volatile gint32 *wj_my_ack;   /* &wj_worker_action [mine].acked, NULL for the overflow word */
#endif

/*
 * This worker's action word, claimed on first use. Called from the instantiate sites' EM_ASM to supply the
 * `s.g` import, which happens once per module instantiation per worker -- hence the cached TLS pointer.
 */
WJ_KEEPALIVE gint32 *
mono_wasm_jit_worker_action_addr (void)
{
#if MONO_WASM_REALM_SHARED
	return (gint32 *) wj_my_action;
#else
	gint32 idx;
	if (G_LIKELY (wj_my_action))
		return (gint32 *) wj_my_action;
	idx = mono_atomic_inc_i32 (&wj_worker_n) - 1;
	if (idx >= WJ_WORKER_MAX) {
		/* OUT OF SLOTS: hand back a word that is permanently set. Correct -- this worker simply takes
		 * the out-of-line helper at every safepoint and re-derives both conditions there -- and slow,
		 * which is the right way round. Counted so it is never silently the reason for a slow worker. */
		mono_atomic_store_i32 (&wj_worker_action_overflow, WJ_ACT_GC | WJ_ACT_PUB);
		mono_wasm_jit_counters [WJC_WORKER_SLOTS_FULL]++;
		wj_my_action = &wj_worker_action_overflow;
		return (gint32 *) wj_my_action;
	}
	if (idx + 1 > (gint32) mono_wasm_jit_counters [WJC_WORKER_SLOTS])
		mono_wasm_jit_counters [WJC_WORKER_SLOTS] = idx + 1;
	wj_my_action = &wj_worker_action [idx].w;
	wj_my_ack = &wj_worker_action [idx].acked;
	{   /* H6: let a hook's wait find this thread's acknowledgement */
		MonoThreadInfo *info = mono_thread_info_current_unchecked ();
		if (info)
			info->wasm_jit_worker_slot1 = idx + 1;
	}
	/* Start set: this worker has not adopted anything yet, and deriving that here would race the
	 * publisher. One extra helper call on its first safepoint settles it. */
	mono_atomic_store_i32 (wj_my_action, WJ_ACT_GC | WJ_ACT_PUB);
	return (gint32 *) wj_my_action;
#endif
}

/* mono/utils/atomic.h has no fetch-or; CAS is the portable one every backend here implements. */
static void
wj_action_or (volatile gint32 *w, gint32 bit)
{
	gint32 old;
#if MONO_WASM_REALM_SHARED
	/* The next poll of any kind takes its helper. An owed loop sample (WJ_ACT_LOOP_SAMPLE) is not worth that at every
	 * entry poll until a loop comes by: a few polls are let through at a time. */
	if (w == wj_my_action && mono_wasm_coop_poll.countdown > (bit == WJ_ACT_LOOP_SAMPLE ? 16 : 0))
		mono_wasm_coop_poll.countdown = bit == WJ_ACT_LOOP_SAMPLE ? 16 : 0;
#endif
	do {
		old = mono_atomic_load_i32 (w);
		if ((old & bit) == bit)
			return;
	} while (mono_atomic_cas_i32 (w, old | bit, old) != old);
}

/* Raise a bit on every worker that has ever run JIT code. Both writers are rare: a GC suspend and a code
 * publication. Never clears -- see the note above. */
static void
wj_worker_action_raise_all (gint32 bit)
{
#if MONO_WASM_REALM_SHARED
	wj_action_or (wj_my_action, bit);
#else
	gint32 n = mono_atomic_load_i32 (&wj_worker_n), i;
	if (n > WJ_WORKER_MAX)
		n = WJ_WORKER_MAX;
	for (i = 0; i < n; ++i)
		wj_action_or (&wj_worker_action [i].w, bit);
	wj_action_or (&wj_worker_action_overflow, bit);
#endif
}

/*
 * Called by mono_threads_coop_begin_global_suspend AFTER it sets mono_polling_required, so a worker that
 * reaches a safepoint any time later observes the bit. A worker that read its word a moment earlier is
 * between safepoints and will read the new value at the next one -- which is the same guarantee the bare
 * `mono_polling_required` load gave, and rests on the same premise: a loop without an OP_GC_SAFE_POINT
 * never polls, with or without this.
 */
void mono_wasm_jit_poll_all_workers (void);
void
mono_wasm_jit_poll_all_workers (void)
{
	wj_worker_action_raise_all (WJ_ACT_GC);
}

/*
 * 1 once the log is exhausted. PERMANENT: wj_rv_log_full is a latch and the log is never reclaimed,
 * because every worker reads its records lock-free and nothing recalls them.
 *
 * Exported because the BROKER has to know. A refusal that can never clear, fed by a retry path that
 * cannot drop, is this tree's most-repeated bug (CLAUDE.md's admission rule, arrived at from a third
 * direction): the re-emission broker used to re-queue every mandatory descriptor on a failed publication,
 * so past the (then 4,096-record) log's end it recompiled the whole mandatory population forever, publishing
 * none of it.
 */
int mono_wasm_jit_rendezvous_exhausted (void);
int
mono_wasm_jit_rendezvous_exhausted (void)
{
	return wj_rv_log_full || wj_global_epoch >= WJ_RV_LOG_MAX;
}

/*
 * Catch this thread up to the global epoch. Called from the three coop re-entry points, i.e. from every
 * place a thread can resume executing managed code after having been stopped or blocked.
 *
 * FAST PATH IS ONE GLOBAL LOAD AND ONE COMPARE. wj_global_epoch is 0 until the first rendezvous, so a
 * process that never republishes pays exactly that, at sites that are already out-of-line calls doing CAS
 * work.
 *
 * RE-ENTRANCY IS REAL AND IS GUARDED. The drain calls mono_wasm_jit_admit, which instantiates, which now
 * enters a GC-SAFE region (the Phase 1 bracket) -- and leaving that region is ITSELF one of the three
 * call sites. Without wj_draining this recurses until the stack dies. The guard makes the nested call a
 * no-op; the outer drain is still walking the log and will finish the work.
 */
void mono_wasm_jit_rendezvous_drain (void);
static void wj_rendezvous_drain_body (void);

/* Carry DESC_ID on this thread's retry list (the walk's refusal path). FALSE = the list is full. */
static gboolean
wj_rv_retry_add (int desc_id)
{
	int k;
	for (k = 0; k < wj_rv_retry_n; ++k)
		if (wj_rv_retry [k] == desc_id)
			return TRUE;
	if (wj_rv_retry_n >= WJ_RV_RETRY_MAX)
		return FALSE;
	wj_rv_retry_tries [wj_rv_retry_n] = 0;
	wj_rv_retry [wj_rv_retry_n++] = desc_id;
	return TRUE;
}

/*
 * KEEP THIS THREAD'S BODIES FOR A NON-PROMPT PUBLICATION of DESC_ID's group (MONO_WASM_JIT_DRAIN_HOT, WJ_RV_PROMPT), and
 * list the group for a later slice. Each member this thread has admitted (state 2) with both slots installed has the new
 * generation recorded as seen, so admission's fast path keeps answering "callable" for the body in its slots, which is a
 * correct body of the same method (WJ_RV_PROMPT's argument; a caller compiled against the new one relies on nothing the
 * old lacks: no_gc never goes 0 -> 1 on a re-registration, and an f-slot's type follows the method's signature), and is
 * flagged (wj_desc_dfr) so an admission walk that reaches it as a dependency leaves it there (wj_walk_keep_deferred). A member
 * not installed here stays untried, and admitting it later instantiates the CURRENT group, as for any thread. FALSE = adopt
 * now, as before: the list is full, the entry is orphaned or hooked, it is not a plain admitted body here, or its
 * publication was mid-replacement.
 */
static gboolean
wj_drain_defer (int desc_id, WjRegEntry *re)
{
	extern gint64 mono_wasm_jit_drain_n [10];
	WjBatchDesc *batch = NULL;
	void *bytes;
	int len, k;
	WjDepSet *ds;
	guint32 payload;
	if (wj_dfr_n >= WJ_DFR_MAX) {
		mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [4]);
		return FALSE;
	}
	if (re->orphaned || re->hooked || desc_id >= wj_desc_state_cap || wj_desc_state [desc_id] == 1 ||
	    wj_desc_state [desc_id] == 3 || !wj_slot_is_installed (re->e) || !wj_slot_is_installed (re->f))
		return FALSE;
	if (wj_desc_state [desc_id] != 2) {
		/* Installed (an install walk's, or a downgraded admission) but not admitted here: its slots keep the body they
		 * hold, as for any listed member, and nothing is recorded as seen -- admission's fast path must not take it for
		 * admitted. Adopting it at once admitted its whole closure in one go (1,010-1,153 modules on the N6000, gP1). */
		for (k = 0; k < wj_dfr_n; ++k)
			if (wj_dfr [k] == desc_id)
				break;
		if (k == wj_dfr_n)
			wj_dfr [wj_dfr_n++] = desc_id;
		return TRUE;
	}
	wj_reg_read_enter ();   /* re->batch is retireable */
	if (!wj_pub_snapshot2 (re, &batch, &bytes, &len, &ds, &payload)) {
		wj_reg_read_leave ();
		return FALSE;
	}
	if (batch) {
		for (k = 0; k < batch->n; ++k) {
			int m = batch->desc [k];
			WjRegEntry *mre = (m > 0 && m <= wj_reg_n) ? wj_reg_at (m - 1) : NULL;
			if (mre && m < wj_desc_state_cap && wj_desc_state [m] == 2 &&
			    wj_slot_is_installed (mre->e) && wj_slot_is_installed (mre->f)) {
				wj_desc_generation [m] = mre->generation;
				wj_desc_dfr [m] = 1;
			}
		}
	} else {
		wj_desc_generation [desc_id] = re->generation;
		wj_desc_dfr [desc_id] = 1;
	}
	wj_reg_read_leave ();
	for (k = 0; k < wj_dfr_n; ++k)
		if (wj_dfr [k] == desc_id)
			break;
	if (k == wj_dfr_n)
		wj_dfr [wj_dfr_n++] = desc_id;
	return TRUE;
}

/* MONO_WASM_JIT_DRAIN_PREFETCH: the slice's admission of a listed group, split at whole admissions. Admitting a group needs
 * the union of its members' closures on this thread, and a consolidated group (up to 1,024 members, every thread's hot
 * methods) reaches far more than the thread has ever run: one such adoption instantiated 458-940 modules (9-30 of them
 * groups) in 155-534 ms on the desktop E-cores (2026-12-20, kN3), and 1-2.5 s on the N6000. So the dependencies this
 * thread has not admitted are admitted first, bottom-up (a depth-first walk that admits a node after its own unadmitted
 * dependencies), one COMPLETE mono_wasm_jit_admit at a time, and the slice stops between two of them once DEADLINE has
 * passed. Stopping there is safe where stopping inside admission's walk is not: each admit leaves its whole closure
 * installed and published (that walk installs a batch before its later siblings' dependencies, which is sound only
 * because the thread runs no JIT code until the walk ends). The walk reads depsets only to ORDER admissions; admit
 * re-resolves everything. A refused admit is left to the group's own admission, which then refuses as before. TRUE = the
 * group's dependencies are admitted (or the walk gave up on ordering: past WJ_PF_MAX_NODES), so the group may be admitted
 * now; FALSE = the deadline passed first, and the group stays listed. *ADMITS counts admissions made. */
#define WJ_PF_MAX_NODES 65536
typedef struct { gint32 d; guint32 gen; gint32 state; } WjPfMark;   /* state 1 expanded (on the path), 2 done */
static __thread gint32 *wj_pf_stack;
static __thread int wj_pf_cap;
static __thread WjPfMark *wj_pf_marks;
static __thread int wj_pf_marks_cap;   /* a power of two */
static __thread guint32 wj_pf_gen;

static gboolean
wj_pf_admitted_here (int d)
{
	WjRegEntry *re = (d > 0 && d <= wj_reg_n) ? wj_reg_at (d - 1) : NULL;
	if (!re)
		return TRUE;   /* nothing to order */
	return d < wj_desc_state_cap && wj_desc_state [d] == 2 && wj_desc_generation [d] == re->generation;
}

/* d's mark in this walk generation, inserted (state 0) if absent. Open addressing; an entry of an older generation reads
 * empty, and within a generation entries are only added, so a probe never passes an older entry before reaching its key.
 * NULL when the walk has marked WJ_PF_MAX_NODES nodes. */
static WjPfMark *
wj_pf_mark (int d, int *nmarked)
{
	int i, mask;
	if ((*nmarked + 1) * 2 > wj_pf_marks_cap) {
		int ocap = wj_pf_marks_cap, k;
		WjPfMark *old = wj_pf_marks;
		if (*nmarked >= WJ_PF_MAX_NODES)
			return NULL;
		wj_pf_marks_cap = ocap ? ocap * 2 : 1024;
		wj_pf_marks = g_new0 (WjPfMark, wj_pf_marks_cap);
		mask = wj_pf_marks_cap - 1;
		for (k = 0; k < ocap; ++k)
			if (old [k].d && old [k].gen == wj_pf_gen) {
				for (i = (int) (((guint32) old [k].d * 2654435761u) & (guint32) mask); wj_pf_marks [i].d; i = (i + 1) & mask)
					;
				wj_pf_marks [i] = old [k];
			}
		g_free (old);
	}
	mask = wj_pf_marks_cap - 1;
	for (i = (int) (((guint32) d * 2654435761u) & (guint32) mask); ; i = (i + 1) & mask) {
		WjPfMark *m = &wj_pf_marks [i];
		if (!m->d || m->gen != wj_pf_gen) {
			m->d = d;
			m->gen = wj_pf_gen;
			m->state = 0;
			(*nmarked)++;
			return m;
		}
		if (m->d == d)
			return m;
	}
}

static void
wj_pf_push (int d, int *sp)
{
	if (*sp >= wj_pf_cap) {
		wj_pf_cap = wj_pf_cap ? wj_pf_cap * 2 : 256;
		wj_pf_stack = (gint32 *) g_realloc (wj_pf_stack, sizeof (gint32) * (gsize) wj_pf_cap);
	}
	wj_pf_stack [(*sp)++] = d;
}

/* Push d's unadmitted dependencies (its batch siblings' too: admission needs the union) that are not done or on the path.
 * A dependency already on the stack below but not yet expanded is pushed AGAIN, so it is admitted before d; its lower
 * copy then reads done. Order only. FALSE = the walk outgrew WJ_PF_MAX_NODES. */
static gboolean
wj_pf_expand (int d, int *sp, int *nmarked)
{
	WjRegEntry *re = (d > 0 && d <= wj_reg_n) ? wj_reg_at (d - 1) : NULL;
	WjBatchDesc *b = NULL;
	void *bytes;
	int len, k, n;
	WjDepSet *ds = NULL;
	guint32 payload;
	gboolean ok = TRUE;
	if (!re)
		return TRUE;
	wj_reg_read_enter ();   /* re->batch is retireable */
	if (wj_pub_snapshot2 (re, &b, &bytes, &len, &ds, &payload)) {
		n = b ? b->n : 1;
		for (k = 0; k < n && ok; ++k) {
			int m = b ? b->desc [k] : d, i;
			WjRegEntry *mre = (m > 0 && m <= wj_reg_n) ? wj_reg_at (m - 1) : NULL;
			WjDepSet *mds = ds;
			if (b) {
				WjBatchDesc *mb = NULL;
				mds = NULL;
				if (!mre || !wj_pub_snapshot (mre, &mb, &bytes, &len, &mds) || mb != b)
					continue;
			}
			for (i = 0; mds && i < mds->n; ++i) {
				int x;
				WjPfMark *xm;
				if (wj_lazy_is_pool_slot (mds->slot [i]) && !wj_lazy_dep_needs_real (mds->slot [i]))
					continue;                   /* the stub, as admission treats it */
				x = wj_desc_for_fslot (mds->slot [i]);
				if (x <= 0 || x == d || wj_pf_admitted_here (x))
					continue;
				if (b) {   /* a sibling is admitted with the group itself */
					WjRegEntry *xre = wj_reg_at (x - 1);
					if (xre && xre->batch == b)
						continue;
				}
				if (!(xm = wj_pf_mark (x, nmarked))) {
					ok = FALSE;
					break;
				}
				if (xm->state == 0)
					wj_pf_push (x, sp);
			}
		}
	}
	wj_reg_read_leave ();
	return ok;
}

static gboolean
wj_drain_prefetch (int d, double deadline, int *admits)
{
	extern gint64 mono_wasm_jit_drain_n [10];
	int sp = 0, nmarked = 0;
	if (++wj_pf_gen == 0)
		wj_pf_gen = 1;
	wj_pf_push (d, &sp);
	while (sp > 0) {
		int x = wj_pf_stack [sp - 1];
		WjPfMark *xm = wj_pf_mark (x, &nmarked);
		if (!xm)
			return TRUE;                    /* too large to order: the group's own admission takes the rest */
		if (xm->state == 2) {
			--sp;                           /* a lower copy of something admitted meanwhile */
			continue;
		}
		if (xm->state == 0) {
			xm->state = 1;
			if (!wj_pf_expand (x, &sp, &nmarked))   /* may move wj_pf_stack and wj_pf_marks: xm is not used after */
				return TRUE;
			continue;
		}
		/* on top with state 1: everything pushed above it is done */
		--sp;
		xm->state = 2;
		if (x == d)
			break;                          /* the group itself: the caller admits it */
		if (wj_pf_admitted_here (x))
			continue;                       /* admitted with something else meanwhile */
		if (*admits > 0 && emscripten_get_now () >= deadline) {
			mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [9]);
			return FALSE;
		}
		(*admits)++;
		{
			gint64 n0 = wj_inst_acc [0];
			(void) mono_wasm_jit_admit (x);    /* complete, or refused: either way consistent */
			if (wj_inst_acc [0] - n0 > wj_dr [7])
				wj_dr [7] = wj_inst_acc [0] - n0;
		}
	}
	return TRUE;
}

/* One slice of the listed groups (wj_note_tick owes it): adopt them, newest listing first -- admission installs the
 * CURRENT group whatever the order, as for the retry list -- until MONO_WASM_JIT_DRAIN_BUDGET_MS (at least one). A
 * refusal goes to the retry list; with that full, the thread keeps its old bodies. */
static void
wj_drain_slice (void)
{
	extern int mono_wasm_jit_drain_budget_ms, mono_wasm_jit_drain_prefetch;
	extern gint64 mono_wasm_jit_drain_n [10];
	double t0 = emscripten_get_now ();
	wj_dfr_due = FALSE;
	wj_dfr_last = t0;
	mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [7]);
	int admits = 0;
	double deadline = t0 + (double) mono_wasm_jit_drain_budget_ms;
	while (wj_dfr_n > 0) {
		int d = wj_dfr [wj_dfr_n - 1];
		WjRegEntry *re = (d > 0 && d <= wj_reg_n) ? wj_reg_at (d - 1) : NULL;
		if (!re || re->orphaned) {
			--wj_dfr_n;
			continue;
		}
		if (mono_wasm_jit_drain_prefetch && mono_wasm_jit_drain_budget_ms > 0 && !wj_drain_prefetch (d, deadline, &admits))
			break;                            /* stays listed: the next slice continues its closure */
		if (admits > 0 && mono_wasm_jit_drain_budget_ms > 0 && emscripten_get_now () >= deadline)
			break;                            /* its dependencies took this slice; the group itself is the next one's */
		--wj_dfr_n;
		/* as the walk does before its admit: state 2 at a matching generation would short-circuit the install */
		if (d < wj_desc_state_cap && wj_desc_state [d] == 2)
			wj_desc_state [d] = 0;
		wj_dr [4]++;
		admits++;
		gint64 gn0 = wj_inst_acc [0];
		gboolean gok = mono_wasm_jit_admit (d);
		if (wj_inst_acc [0] - gn0 > wj_dr [8])
			wj_dr [8] = wj_inst_acc [0] - gn0;
		if (gok) {
			mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [2]);
		} else {
			mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [3]);
			(void) wj_rv_retry_add (d);
		}
		if (mono_wasm_jit_drain_budget_ms > 0 && emscripten_get_now () - t0 >= (double) mono_wasm_jit_drain_budget_ms)
			break;
	}
	wj_dr [5] += (gint64) (emscripten_get_now () - t0);
}
/* M73/M74 instrument: consolidated runs stall GC stop-the-world for 0.6-1.1 s right after a large group's re-frame; the
 * workers adopt it here, at a poll, and do not answer a suspend meanwhile. Ungated, rare: a drain of 150 ms or more. */
/* MONO_WASM_JIT_WORKER_GC (mini-wasm.c): the full GC, timed; -1 = no gc() on this page. */
EM_JS (int, wj_js_worker_gc, (void), {
	if (typeof globalThis.gc !== "function")
		return -1;
	var t0 = performance.now ();
	globalThis.gc ();
	return Math.round ((performance.now () - t0) * 1000);
});

static gint64 wj_wgc_n [3];   /* GCs run, their total us, threads with no gc() */
static MONO_WASM_REALM gint64 wj_wgc_last;

static void
wj_worker_gc (gint64 now)
{
	extern int mono_wasm_jit_worker_gc_s;
	if (!wj_wgc_last) {
		wj_wgc_last = now;
		return;
	}
	if (now - wj_wgc_last < (gint64) mono_wasm_jit_worker_gc_s * 1000)
		return;
	wj_wgc_last = now;
	int us;
	{
		WJ_JS_BLOCKING_BEGIN (cookie, sd, entered);
		us = wj_js_worker_gc ();
		WJ_JS_BLOCKING_END (cookie, sd, entered);
	}
	if (us < 0) {
		mono_atomic_inc_i64 (&wj_wgc_n [2]);
		return;
	}
	gint64 n = mono_atomic_inc_i64 (&wj_wgc_n [0]);
	mono_atomic_add_i64 (&wj_wgc_n [1], us);
	if (n <= 64 || n % 64 == 0)
		printf ("[wasm-jit workergc] gc #%lld on thread 0x%x: %d us; total %lld GCs, %lld ms\n", (long long) n,
			(unsigned) (gsize) mono_native_thread_id_get (), us, (long long) n, (long long) (wj_wgc_n [1] / 1000));
}

void
mono_wasm_jit_rendezvous_drain (void)
{
	extern gint64 mono_wasm_jit_drain_n [10];
	if (G_LIKELY (wj_local_epoch == wj_global_epoch && wj_rv_retry_n == 0 && !wj_dfr_due))
		return;
	if (wj_draining)
		return;   /* nested (an instantiate's GC-safe exit inside this thread's drain): the body would return too */
	gint64 t0 = mono_msec_ticks ();
	gint64 inst0 [4];
	memcpy (inst0, wj_inst_acc, sizeof (inst0));
	memset (wj_dr, 0, sizeof (wj_dr));
	wj_rendezvous_drain_body ();
	gint64 dt = mono_msec_ticks () - t0;
	mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [5]);
	if (dt > 0)
		mono_atomic_add_i64 (&mono_wasm_jit_drain_n [6], dt);
	{   /* MONO_WASM_JIT_DRAIN_HOT: ungated, at most every 30 s */
		static gint64 last_print;
		gint64 lp = last_print, now = t0 + dt;
		if (now - lp >= 30000 && mono_atomic_cas_i64 (&last_print, now, lp) == lp) {
			extern int mono_wasm_jit_drain_hot, mono_wasm_jit_drain_budget_ms;
			printf ("[wasm-jit drain] drains %lld taking %lld ms over every thread; groups kept on a cold thread %lld, "
				"listed on a hot thread %lld, adopted later %lld (refused %lld) in %lld slices, list full %lld; "
				"dependencies left on a kept body %lld; slices stopped inside a closure %lld (DRAIN_HOT=%d, BUDGET_MS=%d)\n",
				(long long) mono_wasm_jit_drain_n [5], (long long) mono_wasm_jit_drain_n [6],
				(long long) mono_wasm_jit_drain_n [0], (long long) mono_wasm_jit_drain_n [1],
				(long long) mono_wasm_jit_drain_n [2], (long long) mono_wasm_jit_drain_n [3],
				(long long) mono_wasm_jit_drain_n [7], (long long) mono_wasm_jit_drain_n [4],
				(long long) mono_wasm_jit_drain_n [8], (long long) mono_wasm_jit_drain_n [9],
				mono_wasm_jit_drain_hot, mono_wasm_jit_drain_budget_ms);
		}
	}
	{
		extern int mono_wasm_jit_worker_gc_s;
		if (G_UNLIKELY (mono_wasm_jit_worker_gc_s > 0))
			wj_worker_gc (t0 + dt);
	}
	if (dt >= 150) {
		static gint32 nslow;
		if (mono_atomic_inc_i32 (&nslow) <= 256)
			printf ("[wasm-jit slowinst] rendezvous drain: %lld ms on thread 0x%x (epoch %d): adopted at once %lld prompt + "
				"%lld not, listed %lld, skipped %lld, retried %lld; slices adopted %lld groups in %lld ms (largest admission: "
				"%lld modules for a dependency, %lld for a group); instantiated %lld modules (%lld groups, %lld members) in "
				"%lld ms\n", (long long) dt,
				(unsigned) (gsize) mono_native_thread_id_get (), (int) wj_local_epoch,
				(long long) wj_dr [0], (long long) wj_dr [1], (long long) wj_dr [2], (long long) wj_dr [3], (long long) wj_dr [6],
				(long long) wj_dr [4], (long long) wj_dr [5], (long long) wj_dr [7], (long long) wj_dr [8],
				(long long) (wj_inst_acc [0] - inst0 [0]),
				(long long) (wj_inst_acc [1] - inst0 [1]), (long long) (wj_inst_acc [3] - inst0 [3]),
				(long long) (wj_inst_acc [2] - inst0 [2]));
	}
}
/* MONO_WASM_JIT_MODFREE_GC (mini-wasm.c), AN INSTRUMENT: after a drain that adopted a publication (and at pthread
 * exit), force a full V8 collection on this worker -- `gc`, which exists only under --js-flags=--expose-gc -- at most
 * once a second. A forced collection runs the NativeModule release synchronously (global-handles.cc), so the renderer's
 * code mappings (j2d/run --codemaps) then show what superseded modules our references still hold, with V8's GC
 * scheduling on workers that allocate little JS taken out. */
static MONO_WASM_REALM gint64 wj_modfree_gc_last;
static void
wj_modfree_gc (void)
{
	extern int mono_wasm_jit_modfree_gc;
	gint64 now;
	if (G_LIKELY (!mono_wasm_jit_modfree_gc))
		return;
	now = mono_msec_ticks ();
	if (wj_modfree_gc_last && now - wj_modfree_gc_last < 1000)
		return;
	wj_modfree_gc_last = now;
	if (EM_ASM_INT ({ if (typeof globalThis.gc !== "function") return 0; globalThis.gc (); return 1; }))
		mono_wasm_jit_count (WJC_MOD_GC_FORCED);
}

static void
wj_rendezvous_drain_body (void)
{
	extern int mono_wasm_jit_drain_hot;
	extern gint64 mono_wasm_jit_drain_n [10];
	gint32 target, i, completed;
	gboolean pin = FALSE;
	int k, rounds = 0;
	/* MONO_WASM_JIT_DRAIN_HOT: decided at this drain's first non-prompt entry. -1 undecided, 0 adopt at once (DRAIN_HOT=0),
	 * 1 this thread is not running JIT code (keep, list), 2 it is (list now, adopt by slices from the end of this drain) */
	int dfr_mode = -1;

	target = wj_global_epoch;
	if (G_LIKELY (wj_local_epoch == target && wj_rv_retry_n == 0 && !wj_dfr_due))
		return;
	if (wj_draining)
		return;
	/* NOT INSIDE AN ADMISSION. An instantiate inside the install walk leaves its GC-safe region through here
	 * (WJ_JS_BLOCKING_END), and a nested admission would then reuse the outer one's walk generation
	 * (MONO_WASM_JIT_ADMIT_WALK bit 4), taking descriptors the outer walk has stamped but not yet installed for
	 * installed -- a caller could go live over a placeholder. The drain runs at this thread's next poll instead. */
	if (wj_walk_epoch_timing || wj_walk_sp > 0 || wj_walk_rdepth > 0) {
		mono_wasm_jit_counters [WJC_RV_DRAIN_IN_ADMIT]++;
		return;
	}
	wj_draining = 1;
again:
	completed = wj_local_epoch;

	/* Owed re-admissions first, swap-removing the ones that now succeed. ORDER DOES NOT MATTER HERE, and
	 * that is worth stating because it does matter twenty lines below: the LOG must be replayed oldest
	 * first, since a descriptor republished twice has to end on the later bytes. A carry entry is just
	 * "re-admit this descriptor", and admit resolves against the registry's CURRENT generation, so the
	 * later state is what it installs whichever order they are tried in. */
	for (k = 0; k < wj_rv_retry_n; ) {
		wj_dr [6]++;
		if (mono_wasm_jit_admit (wj_rv_retry [k])) {
			mono_wasm_jit_counters [WJC_RV_RETRY_OK]++;
			wj_rv_retry [k] = wj_rv_retry [--wj_rv_retry_n];
			wj_rv_retry_tries [k] = wj_rv_retry_tries [wj_rv_retry_n];
		} else if (++wj_rv_retry_tries [k] >= WJ_RV_RETRY_ATTEMPTS) {
			/* Give up on this one. NON-ZERO HERE IS THE HEALTHY READING: it counts the workers that
			 * did NOT get pinned into a permanent drain. Read it beside WJC_RV_RETRY_ATTEMPT_MAX --
			 * a zero with a LOW attempt_max means nothing ever needed to retry, while a zero with
			 * attempt_max at the bound would mean this arm is dead code. */
			mono_wasm_jit_counters [WJC_RV_RETRY_DROPPED]++;
			wj_rv_retry [k] = wj_rv_retry [--wj_rv_retry_n];
			wj_rv_retry_tries [k] = wj_rv_retry_tries [wj_rv_retry_n];
		} else {
			if (wj_rv_retry_tries [k] > mono_wasm_jit_counters [WJC_RV_RETRY_ATTEMPT_MAX])
				mono_wasm_jit_counters [WJC_RV_RETRY_ATTEMPT_MAX] = wj_rv_retry_tries [k];
			++k;
		}
	}

	/* Walk every rendezvous this thread has not yet seen, oldest first. Oldest first matters: a
	 * descriptor republished twice must end on the LATER bytes, and admit resolves against the registry's
	 * CURRENT generation, so replaying in order costs at most one redundant instantiation and replaying
	 * out of order could leave the earlier one installed. */
	for (i = wj_local_epoch; i < target && i < WJ_RV_LOG_MAX; ++i) {
		WjRendezvous *rv = wj_rv_at (i);
		gint32 k;
		if (!rv->desc)
			continue;
		for (k = 0; k < rv->n; ++k) {
			int desc_id = rv->desc [k];
			if (desc_id <= 0)        /* dropped at publish time (no entry, or co-located) */
				continue;
			/* CLEAR THE INSTALLED BITS AND NOTHING ELSE, then let admit do the work.
			 *
			 * Clearing the bits is what forces a real re-instantiation rather than a no-op:
			 * wj_mark_slot_live refuses an uninstalled slot, so admit's liveness publication depends on
			 * the instantiate actually running.
			 *
			 * DO NOT ALSO POKE wj_desc_state / wj_desc_generation HERE. The first version did, setting
			 * generation to (guint32)-1 to "force the mismatch arm", and that was a RETRY STORM: admit
			 * only writes wj_desc_generation on SUCCESS, so a descriptor whose re-admission failed kept
			 * -1 forever, and -1 never equals re->generation -- which made admit's "a NEW generation
			 * earns a fresh attempt" arm fire on EVERY dispatch, defeating the state-3 permanent refusal
			 * and its permfail bound outright. Measured: admitDepAdmit0 332,376,959 and admitState3
			 * 33,249,377 in one world.generate against 2 and 0 with the knob off, and the run wedged.
			 * This is CLAUDE.md's "routing a PERMANENT condition into the retry path spins forever",
			 * arrived at from the other direction.
			 *
			 * None of it was needed. Publication already bumped re->generation before exposing the epoch, so this
			 * thread's cached generation mismatches by construction; admit's own generation arm resets
			 * the state, keeps the permfail bound, and writes the generation back when it succeeds. */
			WjRegEntry *re = (desc_id > 0 && desc_id <= wj_reg_n) ? wj_reg_at (desc_id - 1) : NULL;
			if (!re)
				continue;
			/* ONLY THREADS THAT ACTUALLY HAD IT INSTALLED RE-ADMIT. A thread that never instantiated this
			 * module has nothing stale in its table -- there is no old body for it to keep calling -- so
			 * re-admitting would be pure work, and worse than pure work:
			 *
			 * admit walks the whole direct-call closure and can refuse for entirely ordinary reasons on a
			 * thread that has never needed this method (a dependency not registered here yet). A REFUSAL
			 * LEAVES THE CACHED GENERATION MISMATCHED, because admit writes wj_desc_generation only on
			 * success -- so every later dispatch takes the generation arm again and re-attempts, forever.
			 * That is R244's shape exactly: a condition that cannot clear, routed into the retry path.
			 * Measured at 42% of re-admissions refused (275 of 654 in one run) and admitState3 going from
			 * 0 with the knob off to 13.5M with it on, at matched world.generate duration.
			 *
			 * Threads that DO have it installed are the entire population that matters: they are the only
			 * ones holding a stale table entry, which is the whole thing a rendezvous exists to replace. */
			if (!wj_slot_is_installed (re->e) && !wj_slot_is_installed (re->f)) {
				/* Record the generation as seen so this descriptor stops taking the mismatch arm on
				 * every dispatch. State is left untouched: 0 means untried, and the ordinary lazy
				 * admission path will install it if this thread ever does need it. */
				wj_desc_state_ensure (desc_id);
				if (desc_id < wj_desc_state_cap) {
					/* STATE MUST NOT CLAIM CALLABLE WHILE THE BITMAP SAYS OTHERWISE. The line below
					 * records the new generation; combined with state 2 that is precisely what admit's
					 * fast path accepts -- and it trusts the STATE, not the bitmap -- so it would return
					 * 1 for a descriptor whose slots this worker never wrote, and the caller's
					 * call_indirect would hit the jiterpreter prefill. R165 recorded exactly that
					 * ("state 2 with neither slot installed, holding the prefill"); this is the same
					 * failure reachable through the drain. Downgrade 2 -> 0 = "untried at this
					 * generation", which is what the skip arm actually means. Leave 3 alone: clearing a
					 * permanent refusal would route it back into the retry path (R244). */
					if (wj_desc_state [desc_id] == 2) {
						wj_desc_state [desc_id] = 0;
						mono_wasm_jit_counters [WJC_RV_DRAIN_STALE2]++;
					}
					wj_desc_generation [desc_id] = re->generation;
				}
				mono_wasm_jit_counters [WJC_RV_DRAIN_SKIPPED]++;
				wj_dr [3]++;
				continue;
			}
			/* DO NOT CLEAR THE INSTALLED BITS.
			 *
			 * Clearing them and then re-admitting opens a window in which the slot is marked uninstalled
			 * while every caller that already admitted this descriptor is still published: if the
			 * re-admit below refuses for any ordinary transient reason, the slot STAYS uninstalled, and
			 * those callers' call_indirect hits mono_jiterp_placeholder_jit_call. Observed directly --
			 * `desc=1634 gen=427` published with `dep[3] -> desc 1748 inst=0`, a dependency that had been
			 * installed when 1634 was admitted and was un-installed afterwards. `installed` is otherwise
			 * monotonic, so this was the only thing that could have done it.
			 *
			 * And the clear is not needed: the rendezvous has already bumped re->generation, and
			 * wj_admit_install_only re-instantiates whenever the recorded generation differs, regardless
			 * of the installed bits. It bought nothing and cost the window. */
			/* MONO_WASM_JIT_DRAIN_HOT: a non-prompt publication need not be adopted now. Every group of it is listed
			 * (wj_drain_defer) BEFORE any is adopted, so an adoption's admission walk leaves the others on the bodies
			 * this thread has (wj_walk_keep_deferred) instead of installing them as dependencies. A thread not running
			 * JIT code stops there; one that is adopts the list in DRAIN_BUDGET_MS slices, the first at this drain's end. */
			if (!rv->prompt && mono_wasm_jit_drain_hot > 0 && wj_edge_tick_ms > 0) {   /* no sampler: adopt at once */
				if (dfr_mode < 0)
					dfr_mode = wj_thread_hot (emscripten_get_now ()) ? 2 : 1;
				if (wj_drain_defer (desc_id, re)) {
					wj_dr [2]++;
					mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [dfr_mode == 1 ? 0 : 1]);
					if (dfr_mode == 2)
						wj_dfr_due = TRUE;   /* the slice after the acknowledgement below */
					continue;
				}
			}
			/* THE STATE MUST NOT OUTLIVE THE BITS WE JUST CLEARED. admit's fast path returns 1 on
			 * `state == 2 && generation matches` WITHOUT consulting the liveness bitmap, so if this
			 * thread lazily admitted the descriptor after the rendezvous bumped re->generation but before
			 * reaching this drain, the call below short-circuits and the slots we just cleared are never
			 * reinstalled -- leaving the jiterpreter prefill under a live caller. See
			 * WJC_RV_DRAIN_REFRESH_FORCED. State 3 is left alone so the permfail bound survives. */
			if (desc_id < wj_desc_state_cap && wj_desc_state [desc_id] == 2) {
				wj_desc_state [desc_id] = 0;
				mono_wasm_jit_counters [WJC_RV_DRAIN_REFRESH_FORCED]++;
			}
			wj_dr [rv->prompt ? 0 : 1]++;
			if (mono_wasm_jit_admit (desc_id))
				mono_wasm_jit_counters [WJC_RV_DRAIN_SLOT]++;
			else {
				mono_wasm_jit_counters [WJC_RV_DRAIN_REFUSED]++;
				/* Carry it rather than stopping the walk. See WJ_RV_RETRY_MAX. */
				for (k = 0; k < wj_rv_retry_n; ++k)
					if (wj_rv_retry [k] == desc_id) break;
				if (k < wj_rv_retry_n) {
					/* already owed */
				} else if (wj_rv_retry_n < WJ_RV_RETRY_MAX) {
					wj_rv_retry_tries [wj_rv_retry_n] = 0;
					wj_rv_retry [wj_rv_retry_n++] = desc_id;
				} else {
					mono_wasm_jit_counters [WJC_RV_RETRY_FULL]++;
					pin = TRUE;
					break;
				}
			}
		}
		if (pin)
			break;
		completed = i + 1;
	}
	/* The epoch advances unless the carry list overflowed. An un-acknowledged generation is not
	 * stale-code execution -- the owed descriptors are re-admitted above at every later safepoint -- it is
	 * only a delay.
	 *
	 * This used to end "and the delay is bounded by the refusal clearing", which was an ASSUMPTION about
	 * mono_wasm_jit_admit that is false for its permanent refusals. It is now bounded by
	 * WJ_RV_RETRY_ATTEMPTS instead, i.e. by this code rather than by someone else's. See the note there. */
	wj_local_epoch = pin ? completed : target;
	/* H6: A HOOK PUBLISHED DURING THIS DRAIN IS ADOPTED BEFORE IT RETURNS. The admissions above instantiate inside
	 * GC-safe regions; a hook's wait counts a blocked thread as acknowledged (it drains on its way back), but that way
	 * back is the nested drain the wj_draining guard turns into a no-op -- so without this loop the thread returned to
	 * managed code still on the record before the hook. Hooks only: looping for every publication kept drains that run
	 * inside a compile (at the instantiate's GC-safe exit) holding the compile section, and the lost CASes cost
	 * Minecraft 23 abandoned generation-2 swaps in one run (R403). wj_hook_epoch is set before the wait scans, so a
	 * drain it proxied finds it here. Bounded; past the bound the thread is RUNNING and the wait does not proxy it. */
	if (!pin && mono_atomic_load_i32 (&wj_hook_epoch) > target && ++rounds < 64) {
		target = mono_atomic_load_i32 (&wj_global_epoch);
		goto again;
	}
	if (wj_rv_retry_n > (int) mono_wasm_jit_counters [WJC_RV_RETRY_MAXN])
		mono_wasm_jit_counters [WJC_RV_RETRY_MAXN] = wj_rv_retry_n;
	/* H6: acknowledged only with nothing owed -- a hook's restub that has to be retried has not happened here. */
	if (wj_my_ack && wj_rv_retry_n == 0)
		mono_atomic_store_i32 (wj_my_ack, wj_local_epoch);
	/* MONO_WASM_JIT_DRAIN_HOT: a slice of the kept groups, after the acknowledgement (they are no hook's business) */
	if (!pin && wj_dfr_due)
		wj_drain_slice ();
	wj_draining = 0;
	wj_mod_note_drain ();
	wj_modfree_gc ();

	mono_wasm_jit_counters [WJC_RV_DRAIN]++;
	if (!wj_drained_ever) {
		wj_drained_ever = 1;
		mono_wasm_jit_counters [WJC_RV_DRAIN_THREADS]++;
	}
}

/*
 * One emitted call handles both reasons a JIT safepoint can be taken. Publication does not request a GC
 * suspension, so generation adoption must not be hidden behind mono_threads_state_poll's slow path.
 *
 * The word is cleared here and only here, by re-deriving both conditions after servicing them. Deriving
 * rather than clearing is what makes a lost update from either writer harmless.
 */
void
mono_wasm_jit_safepoint_poll (void)
{
	extern volatile size_t mono_polling_required;
	extern void mono_threads_state_poll (void);
	/* CLEAR FIRST, THEN SERVICE, THEN RE-RAISE WHAT IS STILL TRUE.
	 *
	 * The obvious order -- service, then store the re-derived word -- LOSES A WAKEUP: a publisher that
	 * raises WJ_ACT_PUB between the last condition read and the store is clobbered, and that worker then
	 * misses the publication until its next coop re-entry. Clearing up front cannot lose one, because any
	 * raise concurrent with the servicing lands after the clear and survives it; the cost is at worst one
	 * redundant trip through here. A plain store racing wj_action_or is safe for the same reason the OR is
	 * a CAS loop: it simply retries and re-applies its bit to the cleared word. */
	gint32 was = 0;
	if (wj_my_action && wj_my_action != &wj_worker_action_overflow)
		was = mono_atomic_xchg_i32 (wj_my_action, 0);
	if (was & WJ_ACT_SAMPLE)
		wj_note_tick ();   /* MONO_WASM_JIT_DRAIN_HOT: is this thread running JIT code */

	/* The GC bit only (MONO_POLLING_GC): the word's other bit is the hook doorbell (H6), which is for code that does
	 * not read this per-worker word; here the drain below answers it, and re-raising WJ_ACT_GC for it would send every
	 * back-edge to this helper for as long as a hook waits. */
	if (mono_polling_required & 1)
		mono_threads_state_poll ();
	mono_wasm_jit_rendezvous_drain ();

	if (wj_my_action && wj_my_action != &wj_worker_action_overflow) {
		if (mono_polling_required & 1)
			wj_action_or (wj_my_action, WJ_ACT_GC);
		if (wj_local_epoch != wj_global_epoch || wj_rv_retry_n) {
			wj_action_or (wj_my_action, WJ_ACT_PUB);
			/* Leaving with PUB still owed. Consecutive, because ONE of these is normal (the work
			 * arrived while we were servicing) and a THOUSAND means a condition that cannot clear --
			 * which is the difference between a healthy worker and one paying a full drain at every
			 * loop back-edge for the rest of the run. */
			if (++wj_pub_reraise > mono_wasm_jit_counters [WJC_ACT_PUB_RERAISE_MAX])
				mono_wasm_jit_counters [WJC_ACT_PUB_RERAISE_MAX] = wj_pub_reraise;
		} else {
			wj_pub_reraise = 0;
		}
		/* A sample request reaching a LOOP poll is not taken here -- a back-edge is not a call edge -- but is
		 * kept for the next entry poll, for a bounded number of polls: a call-free loop would otherwise take
		 * this helper at every back-edge until it exits. */
		if (was & WJ_ACT_SAMPLE) {
			if (++wj_sample_defer < 64) {
				wj_action_or (wj_my_action, WJ_ACT_SAMPLE);
			} else {
				wj_sample_defer = 0;
				mono_wasm_jit_counters [WJC_EDGE_DROPPED]++;
			}
		}
	}
#if MONO_WASM_REALM_SHARED
	/* last, with this thread's business done: another thread may run here, and come back with business of its own */
	mono_wasm_coop_poll_slow ();
	{
		gint32 owed = mono_atomic_load_i32 (wj_my_action);
		if (owed)
			wj_action_or (wj_my_action, owed == WJ_ACT_LOOP_SAMPLE ? WJ_ACT_LOOP_SAMPLE : owed);
	}
#endif
}

#if MONO_WASM_REALM_SHARED
/* The samplers' timer. The event loop has no turn while JIT code runs, so a tick is noticed where its sample is taken: at the
 * end of a countdown, which like a timer's tick falls on whichever poll is executed next. */
static void
wj_coop_tick (void)
{
	extern int mono_wasm_jit_t2, mono_wasm_jit_t2_sample_ms, mono_wasm_jit_edge_sample;
	void mono_wasm_jit_edge_tick (void);
	int ms = mono_wasm_jit_edge_sample > 0 ? mono_wasm_jit_edge_sample : mono_wasm_jit_t2 ? mono_wasm_jit_t2_sample_ms : 0;
	if (ms > 0 && emscripten_get_now () - wj_edge_tick_ms >= ms)
		mono_wasm_jit_edge_tick ();
}
#endif

/*
 * EXECUTION-WEIGHTED CALL EDGES, ONLINE (MONO_WASM_JIT_EDGE_SAMPLE=<ms>, 0 = off; R295).
 *
 * The co-location planner partitions an unweighted graph; offline, an execution-weighted partition would
 * capture ~92% of the residual constant-index call pool at 16 members (R294). This supplies the weights.
 * A main-thread timer raises WJ_ACT_SAMPLE on every worker; the next ENTRY poll to take its helper -- the
 * emitter points bb_entry's OP_GC_SAFE_POINT here, loop polls stay on mono_wasm_jit_safepoint_poll -- reads
 * the JS stack, names the method whose entry this is and its caller, and counts the edge. Taking the NEXT
 * method entry after a timer is a call-count-proportional sample, the same distribution as the PEBS
 * prologue samples R294 used. Leaf methods without loops have no entry poll (insert_safepoints) and are
 * never a sampled callee.
 *
 * Identity is by NAME HASH, never by pointer: the name is the WjBody.name the name section carries,
 * hashed where the compiling thread attaches the body; the JS side hashes the name V8 prints. A collision
 * misattributes one sample. Tables are fixed, append-only and ints-only, so a racing reader cannot fault.
 */
#define WJ_EDGE_NAME_BITS 17
#define WJ_EDGE_BITS      16
/* Allocated by mono_wasm_jit_edge_start, before any compile or sample, only when the knob is on; every user
 * tests the pointer. Never freed. */
static volatile gint32 *wj_edge_name_hash;
static volatile gint32 *wj_edge_name_desc;
static char **wj_edge_name_str;                /* for the dump only; owned, never freed */
static volatile gint32 *wj_edge_caller;        /* desc, or -1 native (AOT/C), -2 entry thunk, -3 JS */
static volatile gint32 *wj_edge_callee;
static volatile gint32 *wj_edge_count;

static guint32
wj_edge_fnv (const char *s)
{
	guint32 h = 0x811c9dc5u;
	for (; *s; ++s)
		h = (h ^ (guint8) *s) * 0x01000193u;
	return h ? h : 1;
}

/* Called by the compiling thread as a descriptor gets its body (the emitter's registration arm). */
void
mono_wasm_jit_edge_note_name (int desc, const char *name)
{
	extern int mono_wasm_jit_edge_sample;
	guint32 h, i, k;
	if (!mono_wasm_jit_edge_sample || !wj_edge_name_hash || desc <= 0 || !name)
		return;
	h = wj_edge_fnv (name);
	for (k = 0; k < 16; ++k) {
		i = (h + k) & ((1u << WJ_EDGE_NAME_BITS) - 1);
		if (wj_edge_name_hash [i] == (gint32) h || mono_atomic_cas_i32 (&wj_edge_name_hash [i], (gint32) h, 0) == 0) {
			wj_edge_name_desc [i] = desc;   /* a re-registration of the same name takes the newest descriptor */
			if (!wj_edge_name_str [i])
				wj_edge_name_str [i] = g_strndup (name, 96);
			return;
		}
	}
	mono_wasm_jit_counters [WJC_EDGE_NAME_FULL]++;
}

static int
wj_edge_desc_of (guint32 h)
{
	guint32 i, k;
	for (k = 0; k < 16; ++k) {
		i = (h + k) & ((1u << WJ_EDGE_NAME_BITS) - 1);
		if (wj_edge_name_hash [i] == (gint32) h)
			return wj_edge_name_desc [i];
		if (!wj_edge_name_hash [i])
			return 0;
	}
	return 0;
}

static const char *
wj_edge_name_of_desc (int desc)
{
	int i;
	for (i = 0; i < (1 << WJ_EDGE_NAME_BITS); ++i)
		if (wj_edge_name_hash [i] && wj_edge_name_desc [i] == desc)
			return wj_edge_name_str [i] ? wj_edge_name_str [i] : "?";
	return "?";
}

/* JS -> C, from the sample below: the callee's name hash, the caller's KIND (0 JIT, 1 native, 2 entry thunk,
 * 3 JS) and, for a JIT caller, its name hash. Kind is separate because a hash is any 32-bit value. */
WJ_KEEPALIVE void
mono_wasm_jit_edge_record (gint32 callee_h, gint32 caller_kind, gint32 caller_h)
{
	int callee, caller;
	guint32 key, i, k;
	if (!wj_edge_callee)
		return;
	mono_wasm_jit_counters [WJC_EDGE_SAMPLES]++;
	callee = wj_edge_desc_of ((guint32) callee_h);
	if (callee <= 0)
		return;
	caller = caller_kind == 0 ? wj_edge_desc_of ((guint32) caller_h) : -caller_kind;
	if (caller == 0)
		return;
	mono_wasm_jit_counters [WJC_EDGE_MATCHED]++;
	key = ((guint32) caller * 0x9e3779b1u) ^ (guint32) callee;
	for (k = 0; k < 32; ++k) {
		i = (key + k) & ((1u << WJ_EDGE_BITS) - 1);
		if (wj_edge_callee [i] == callee && wj_edge_caller [i] == caller) {
			wj_edge_count [i]++;
			return;
		}
		if (!wj_edge_callee [i] && mono_atomic_cas_i32 (&wj_edge_callee [i], callee, 0) == 0) {
			wj_edge_caller [i] = caller;
			wj_edge_count [i]++;
			return;
		}
	}
	mono_wasm_jit_counters [WJC_EDGE_TABLE_FULL]++;
}

static void
wj_edge_sample (void)
{
	/* The top frames are this EM_ASM, wj_edge_sample and the entry-poll helper (all main module or JS), then
	 * the JIT method whose entry this is, then its caller. V8 prints a wasm frame as
	 * `at <module>.<function> (wasm://wasm/<module>-<hash>:wasm-function[N]:0xOFF)`; method names contain
	 * " (" themselves, hence lastIndexOf. The limit is narrowed only around the capture. */
	EM_ASM ({
		var o = Error.stackTraceLimit;
		Error.stackTraceLimit = 10;
		var st = (new Error ()).stack || "";
		Error.stackTraceLimit = o;
		var ls = st.split ("\n");
		var fr = [];
		var fnv = function (x) {
			var h = 0x811c9dc5 | 0;
			for (var k = 0; k < x.length; k++)
				h = Math.imul (h ^ (x.charCodeAt (k) & 0xff), 0x01000193);
			return h || 1;
		};
		for (var i = 0; i < ls.length && fr.length < 2; i++) {
			var l = ls [i];
			var u = l.lastIndexOf (" (wasm://wasm/");
			if (u < 0) {
				if (fr.length && l.indexOf ("    at ") === 0)
					fr.push ([3, 0]);
				continue;
			}
			var url = l.slice (u + 14);
			var c = url.indexOf (":wasm-function[");
			if (c < 0)
				continue;
			var mh = url.slice (0, c);
			var d = mh.lastIndexOf ("-");
			var mod = d > 0 ? mh.slice (0, d) : mh;
			if (mod === "dotnet.native.wasm") {
				if (fr.length)
					fr.push ([1, 0]);
				continue;
			}
			var t = l.slice (l.indexOf ("at ") + 3, u);
			var fn = t.indexOf (mod + ".") === 0 ? t.slice (mod.length + 1) : t;
			if (fr.length && (fn === "entry" || fn.slice (-8) === " [entry]")) {
				fr.push ([2, 0]);
				continue;
			}
			fr.push ([0, fnv (fn)]);
		}
		if (fr.length === 2 && fr [0][0] === 0)
			Module._mono_wasm_jit_edge_record (fr [0][1], fr [1][0], fr [1][1]);
	});
}

/* The ENTRY poll's helper (bb_entry's OP_GC_SAFE_POINT, under MONO_WASM_JIT_EDGE_SAMPLE only). */
void
mono_wasm_jit_safepoint_poll_entry (void)
{
#if MONO_WASM_REALM_SHARED
	wj_coop_tick ();
#endif
	if (wj_my_action && wj_my_action != &wj_worker_action_overflow &&
	    (mono_atomic_load_i32 (wj_my_action) & WJ_ACT_SAMPLE)) {
		gint32 old;
		wj_note_tick ();
		do {
			old = mono_atomic_load_i32 (wj_my_action);
		} while ((old & WJ_ACT_SAMPLE) && mono_atomic_cas_i32 (wj_my_action, old & ~WJ_ACT_SAMPLE, old) != old);
		wj_sample_defer = 0;
		/* ONLY A THREAD THAT WAS ALREADY RUNNING is a sample of execution. A worker that was blocked when the
		 * tick fired takes its sample at its next wake-up, whenever that is, so every idle worker contributed
		 * one "sample" per tick of its wake-up path and the table was dominated by wait loops and
		 * interp-thunk entries (R295, p15 s1). A late sample is counted and dropped. */
		if (emscripten_get_now () - wj_edge_tick_ms <= 2.0)
			wj_edge_sample ();
		else
			mono_wasm_jit_counters [WJC_EDGE_LATE]++;
	}
	mono_wasm_jit_safepoint_poll ();
}

/* R316 tier 2: every poll of a tier-1 body (emitter OP_GC_SAFE_POINT under MONO_WASM_JIT_T2). Consumes a pending
 * WJ_ACT_SAMPLE the same way the entry poll does, including the "only a thread that was already running" filter,
 * and credits the sample to the method whose body this is. Then the ordinary poll. */
void
mono_wasm_jit_safepoint_poll_t2 (gpointer imethod)
{
	extern int mono_wasm_jit_t2_sample_loop;
	extern void mono_wasm_jit_t2_sample (gpointer p);
	/* R355: bit 1 tags a LOOP poll (the emitter sets it only under T2_SAMPLE_LOOP=2; InterpMethod* is aligned) */
	gboolean loop_poll = ((gsize) imethod & 2) != 0;
	gboolean owe_loop = FALSE;
	imethod = (gpointer) ((gsize) imethod & ~(gsize) 2);
#if MONO_WASM_REALM_SHARED
	wj_coop_tick ();
#endif
	if (wj_my_action && wj_my_action != &wj_worker_action_overflow) {
		gint32 cur = mono_atomic_load_i32 (wj_my_action), old;
		if (cur & WJ_ACT_SAMPLE) {
			wj_note_tick ();
			do {
				old = mono_atomic_load_i32 (wj_my_action);
			} while ((old & WJ_ACT_SAMPLE) && mono_atomic_cas_i32 (wj_my_action, old & ~WJ_ACT_SAMPLE, old) != old);
			wj_sample_defer = 0;
			if (emscripten_get_now () - wj_edge_tick_ms <= 2.0) {
				mono_wasm_jit_t2_sample (imethod);
				owe_loop = mono_wasm_jit_t2_sample_loop == 2 && !loop_poll;
			} else {
				mono_wasm_jit_counters [WJC_EDGE_LATE]++;
			}
		} else if (loop_poll && (cur & WJ_ACT_LOOP_SAMPLE)) {
			do {
				old = mono_atomic_load_i32 (wj_my_action);
			} while ((old & WJ_ACT_LOOP_SAMPLE) && mono_atomic_cas_i32 (wj_my_action, old & ~WJ_ACT_LOOP_SAMPLE, old) != old);
			/* the same "only a thread that was running" rule, measured from the tick the owed sample came from */
			if (emscripten_get_now () - wj_edge_tick_ms <= 2.0) {
				mono_wasm_jit_counters [WJC_T2_LOOP_CREDIT]++;
				mono_wasm_jit_t2_sample (imethod);
			} else {
				mono_wasm_jit_counters [WJC_T2_LOOP_LATE]++;
			}
		}
	}
	mono_wasm_jit_safepoint_poll ();
	/* after the poll, which clears the whole word and re-derives only GC/PUB */
	if (owe_loop && wj_my_action && wj_my_action != &wj_worker_action_overflow) {
		mono_wasm_jit_counters [WJC_T2_LOOP_OWED]++;
		wj_action_or (wj_my_action, WJ_ACT_LOOP_SAMPLE);
	}
}

/* R316: the sampling timer for tier 2 when the edge sampler is not already running one. */
void
mono_wasm_jit_t2_start (void)
{
	extern int mono_wasm_jit_t2, mono_wasm_jit_t2_sample_ms, mono_wasm_jit_edge_sample;
	if (!mono_wasm_jit_t2 || mono_wasm_jit_edge_sample > 0 || MONO_WASM_REALM_SHARED)   /* shared: wj_coop_tick */
		return;
	MAIN_THREAD_ASYNC_EM_ASM ({ setInterval (function () { Module._mono_wasm_jit_edge_tick (); }, $0); },
		mono_wasm_jit_t2_sample_ms);
}

/* Main-thread timer body. */
WJ_KEEPALIVE void
mono_wasm_jit_edge_tick (void)
{
	mono_wasm_jit_counters [WJC_EDGE_TICKS]++;
	wj_edge_tick_ms = emscripten_get_now ();
	mono_memory_barrier ();
	wj_worker_action_raise_all (WJ_ACT_SAMPLE);
}

void
mono_wasm_jit_edge_start (void)
{
	extern int mono_wasm_jit_edge_sample;
	if (mono_wasm_jit_edge_sample <= 0 || wj_edge_callee)
		return;
	wj_edge_name_hash = (volatile gint32 *) g_new0 (gint32, 1 << WJ_EDGE_NAME_BITS);
	wj_edge_name_desc = (volatile gint32 *) g_new0 (gint32, 1 << WJ_EDGE_NAME_BITS);
	wj_edge_name_str = g_new0 (char *, 1 << WJ_EDGE_NAME_BITS);
	wj_edge_caller = (volatile gint32 *) g_new0 (gint32, 1 << WJ_EDGE_BITS);
	wj_edge_count = (volatile gint32 *) g_new0 (gint32, 1 << WJ_EDGE_BITS);
	mono_memory_barrier ();
	wj_edge_callee = (volatile gint32 *) g_new0 (gint32, 1 << WJ_EDGE_BITS);   /* last: it is the "ready" test */
	if (MONO_WASM_REALM_SHARED)
		return;   /* wj_coop_tick */
	MAIN_THREAD_ASYNC_EM_ASM ({ setInterval (function () { Module._mono_wasm_jit_edge_tick (); }, $0); },
		mono_wasm_jit_edge_sample);
}

/* The dump: totals and the heaviest edges with their names. Main thread; ints plus owned name copies only. */
void
mono_wasm_jit_edge_dump (void)
{
	extern int mono_wasm_jit_edge_sample;
	int i, shown, n = 0;
	if (!mono_wasm_jit_edge_sample || !wj_edge_callee)
		return;
	for (i = 0; i < (1 << WJ_EDGE_BITS); ++i)
		if (wj_edge_callee [i])
			n++;
	printf ("[wasm-jit edges] late=%lld ticks=%lld samples=%lld matched=%lld distinct=%d dropped=%lld name_full=%lld table_full=%lld "
		"(MONO_WASM_JIT_EDGE_SAMPLE=%d ms)\n", (long long) mono_wasm_jit_counters [WJC_EDGE_LATE],
		(long long) mono_wasm_jit_counters [WJC_EDGE_TICKS],
		(long long) mono_wasm_jit_counters [WJC_EDGE_SAMPLES], (long long) mono_wasm_jit_counters [WJC_EDGE_MATCHED], n,
		(long long) mono_wasm_jit_counters [WJC_EDGE_DROPPED], (long long) mono_wasm_jit_counters [WJC_EDGE_NAME_FULL],
		(long long) mono_wasm_jit_counters [WJC_EDGE_TABLE_FULL], mono_wasm_jit_edge_sample);
	for (shown = 0; shown < 40; ++shown) {
		int best = -1;
		for (i = 0; i < (1 << WJ_EDGE_BITS); ++i)
			if (wj_edge_callee [i] && wj_edge_count [i] > 0 && (best < 0 || wj_edge_count [i] > wj_edge_count [best]))
				best = i;
		if (best < 0 || wj_edge_count [best] <= 0)
			break;
		printf ("[wasm-jit edge] %6d  %s  <-  %s\n", wj_edge_count [best], wj_edge_name_of_desc (wj_edge_callee [best]),
			wj_edge_caller [best] == -1 ? "(native)" : wj_edge_caller [best] == -2 ? "(entry thunk)" :
			wj_edge_caller [best] == -3 ? "(JS)" : wj_edge_name_of_desc (wj_edge_caller [best]));
		wj_edge_count [best] = -wj_edge_count [best];   /* mark printed; restored below */
	}
	for (i = 0; i < (1 << WJ_EDGE_BITS); ++i)
		if (wj_edge_count [i] < 0)
			wj_edge_count [i] = -wj_edge_count [i];
}

/*
 * Republish `n` descriptors at their EXISTING e/f slots. Every worker adopts the record independently at
 * its next JIT safepoint or managed re-entry. Returns 1 on success, 0 if publication was refused.
 *
 * The caller is responsible for having already written the new bytes into re->bytes/re->len (or for
 * republishing the same bytes, which is what the positive control does). This function owns only the
 * ordering: contents, fence, then the epoch that makes them reachable -- the same discipline
 * mono_wasm_jit_register and mono_wasm_jit_batch_bind use, for the same reason.
 */
gint32 mono_wasm_jit_rendezvous_epoch (const int *descs, int n);
gint32 mono_wasm_jit_rendezvous_kind (const int *descs, int n, int prompt);
int mono_wasm_jit_rendezvous (const int *descs, int n);
int
mono_wasm_jit_rendezvous (const int *descs, int n)
{
	return mono_wasm_jit_rendezvous_kind (descs, n, WJ_RV_PROMPT) > 0;
}

/* The same, returning the epoch the publication established (0 = refused): what a hook's wait waits for. */
gint32
mono_wasm_jit_rendezvous_epoch (const int *descs, int n)
{
	return mono_wasm_jit_rendezvous_kind (descs, n, WJ_RV_PROMPT);
}

/* PROMPT 0: a behaviour-preserving publication, which a thread not running JIT code may adopt later (WJ_RV_PROMPT). */
gint32
mono_wasm_jit_rendezvous_kind (const int *descs, int n, int prompt)
{
	gint32 epoch;
	gint32 *copy;
	int i, nexp = 0, published = 0, nexp_cap = 0;

	if (n <= 0 || !descs)
		return 0;
	if (wj_rv_log_full) {
		mono_wasm_jit_counters [WJC_RV_LOG_FULL]++;
		return 0;
	}

	/* Cheap pre-check; the authoritative read is under the publication lock below. */
	if (wj_global_epoch >= WJ_RV_LOG_MAX) {
		wj_rv_log_full = 1;
		mono_wasm_jit_counters [WJC_RV_LOG_FULL]++;
		return 0;
	}

	/* Do not recursively publish while this worker is adopting a generation. */
	if (wj_draining)
		return 0;

	/* From here to the unlock every read of re->batch is of a retireable pointer. */
	wj_reg_read_enter ();

	/* Expand complete groups before taking the short publication lock:
	 *
	 * 1. A CO-LOCATED MEMBER CANNOT BE REPUBLISHED ALONE -- admission compares a batched member against
	 *    its BATCH's generation, not its entry's -- so the old code refused it. Since ~71% of registered
	 *    methods end up in a group, re-emission met that immediately: `RV count=0` with every attempt
	 *    refused (2026-09-17). The fix is the one R256 named: republish the whole GROUP. Every member is
	 *    re-instantiated together, which is what instantiate_batch_local does anyway -- one module backs
	 *    them all.
	 * 2. Expansion and the emptiness test do not mutate shared state and do not belong under the lock.
	 *
	 * Reading re->batch unsynchronised here is sound for what it decides: a descriptor that gets batched
	 * between this walk and the lock is simply published as a singleton, which the generation bump below
	 * then corrects on the next re-frame. Getting it wrong costs an extra republish, not correctness. */
	{
		int cap = 0;
		for (i = 0; i < n; ++i) {
			WjRegEntry *re = (descs [i] > 0 && descs [i] <= wj_reg_n) ? wj_reg_at (descs [i] - 1) : NULL;
			cap += (re && re->batch) ? re->batch->n : 1;
		}
		if (cap <= 0) {
			wj_reg_read_leave ();
			return 0;
		}
		nexp_cap = cap;
		copy = (gint32 *) g_malloc ((gsize) cap * sizeof (gint32));
		if (!copy) {
			wj_reg_read_leave ();
			return 0;
		}
		nexp = 0;
		for (i = 0; i < n; ++i) {
			WjRegEntry *re = (descs [i] > 0 && descs [i] <= wj_reg_n) ? wj_reg_at (descs [i] - 1) : NULL;
			int j, m;
			if (!re)
				continue;
			/* ONE REPRESENTATIVE PER GROUP IN THE LOG, not every member.
			 *
			 * The drain re-instantiates each logged descriptor on each worker that had it installed --
			 * and instantiate_batch_local installs ALL 2N slots of a group in ONE call. So admitting one
			 * member re-instantiates the whole module and installs every sibling's pair; the other N-1
			 * admits are redundant by construction, and each one is a closure walk, multiplied by every
			 * worker. MEASURED: expanding every member wedged boot at ~3 rendezvous while a single
			 * rendezvous of 3 members was fine, and raising the batch size (fewer, larger rendezvous)
			 * did NOT help -- which is what says the cost is per-MEMBER, not per-rendezvous.
			 *
			 * The GENERATION bump below still covers every member; it is only the log -- the thing the
			 * drain walks -- that collapses to one entry per group. A sibling whose own cached generation
			 * is now stale simply re-admits lazily on its next dispatch, by which time the batch
			 * instantiate has already installed its slots, so that admit takes the cheap path. */
			if (re->batch) {
				m = re->batch->desc [0];            /* representative; siblings ride its instantiate */
				if (m <= 0 || m > wj_reg_n)
					continue;
			} else {
				m = descs [i];
			}
			for (j = 0; j < nexp; ++j)              /* two inputs can share a group */
				if (copy [j] == m) break;
			if (j == nexp && nexp < cap)
				copy [nexp++] = m;
		}
		if (nexp <= 0) {
			g_free (copy);
			wj_reg_read_leave ();
			return 0;
		}
		n = nexp;
	}

	/* Serialize generation assignment and log publication. Readers remain lock-free: the epoch is stored
	 * only after the complete log record and descriptor generations are visible. Reading it before this
	 * short lock would let two concurrent publishers
	 * see the same value, write the SAME log slot -- the second overwriting the first -- and both set the
	 * epoch to it, which silently LOSES a republication. Losing one means a worker keeps calling a body it
	 * was told to stop calling, i.e. precisely the class this mechanism exists to prevent. */
	mono_loader_lock ();
	epoch = wj_global_epoch;
	if (epoch >= WJ_RV_LOG_MAX) {
		/* REFUSE rather than wrap, for the same reason: every worker reads records lock-free and nothing
		 * recalls them. At WJ_RV_LOG_MAX this is not reached by any workload here; WJC_RV_LOG_FULL must read 0. */
		wj_rv_log_full = 1;
		mono_wasm_jit_counters [WJC_RV_LOG_FULL]++;
		mono_loader_unlock ();
		wj_reg_read_leave ();
		g_free (copy);
		return 0;
	}

	/* Bump each descriptor's generation. This is the existing signal every worker's admission path already
	 * tests (mono_wasm_jit_admit's generation arm); the drain only makes the re-admission PROMPT and
	 * mandatory rather than lazy.
	 *
	 * Co-located members were expanded to one representative per complete group above. Their generation
	 * lives on the batch, so publication bumps both the shared batch generation and every member entry. */
	for (i = 0; i < n; ++i) {
		WjRegEntry *re = (copy [i] > 0 && copy [i] <= wj_reg_n) ? wj_reg_at (copy [i] - 1) : NULL;
		if (!re) {
			copy [i] = 0;
			continue;
		}
		/* A group's generation lives on the BATCH, and admission's sibling premark tests it there, so
		 * bump both: the batch (what siblings are compared against) and the entry (what this descriptor's
		 * own fast path compares against). Idempotent across members of the same group. */
		/* Bump the BATCH's generation (what admission's sibling premark compares against) and EVERY
		 * member's entry generation (what each descriptor's own fast path compares against). The log
		 * carries one representative, but the generations have to cover the whole group or a sibling
		 * would keep serving its cached verdict. */
		/* MINT FROM wj_batch_generation, THE ONE COUNTER THAT FEEDS THIS FIELD. `epoch + 1` was a second,
		 * independent sequence written into the same word that mono_wasm_jit_register (:1893, :1937) and
		 * mono_wasm_jit_batch_bind fill from wj_batch_generation -- so the two value spaces overlap, and a
		 * worker whose cached wj_desc_generation[desc] happens to equal a recycled value takes admit's
		 * "already current" fast path over slots it never reinstalled. Rare while publication was rare;
		 * this design republishes on every IKVM body swap. One counter, monotonic, shared. */
		guint32 gen = (guint32) mono_atomic_inc_i32 (&wj_batch_generation);
		if (re->batch) {
			int k;
			re->batch->generation = gen;
			for (k = 0; k < re->batch->n; ++k) {
				int m = re->batch->desc [k];
				WjRegEntry *mre = (m > 0 && m <= wj_reg_n) ? wj_reg_at (m - 1) : NULL;
				if (mre)
					mre->generation = gen;
			}
		} else {
			re->generation = gen;
		}
		++published;
	}
	if (!published) {
		/* Nothing to republish after the batched members were dropped. Leave the epoch
		 * alone -- bumping it would send every worker through a drain that has no work in it. */
		mono_loader_unlock ();
		wj_reg_read_leave ();
		g_free (copy);
		return 0;
	}

	/* Shrink before retaining. `copy` was sized for FULL group expansion (cap counts every member of
	 * every group) and then filled with ONE REPRESENTATIVE per group, so at the shipped
	 * REEMIT_BATCH=16 / COLOCATE_MAX=16 it is ~4 KB allocated against ~256 B used -- and the log never
	 * frees anything, by design. The slack, not the payload, is what made the log a memory question. */
	if (n < (int) (nexp_cap))
		copy = (gint32 *) g_realloc (copy, (gsize) n * sizeof (gint32));

	if (!wj_rv_chunk [epoch >> WJ_RV_CHUNK_BITS]) {
		WjRendezvous *chunk = g_new0 (WjRendezvous, WJ_RV_CHUNK);
		mono_memory_barrier ();
		wj_rv_chunk [epoch >> WJ_RV_CHUNK_BITS] = chunk;
	}
	wj_rv_at (epoch)->n = n;
	wj_rv_at (epoch)->epoch = epoch + 1;
	wj_rv_at (epoch)->prompt = prompt ? 1 : 0;
	mono_memory_barrier ();              /* contents before the pointer that makes them reachable */
	wj_rv_at (epoch)->desc = copy;
	mono_memory_barrier ();              /* ... and the pointer before the epoch that indexes it */
	wj_global_epoch = epoch + 1;
	mono_loader_unlock ();
	wj_reg_read_leave ();

	/* AFTER the epoch is visible, never before: a worker that takes the helper because of this bit must
	 * find work when it gets there, and one that reads the epoch directly is already correct. */
	wj_worker_action_raise_all (WJ_ACT_PUB);

	/* The initiator owns a table too, and it is not going through a resume hook. */
	mono_wasm_jit_rendezvous_drain ();

	mono_wasm_jit_counters [WJC_RV_COUNT]++;
	mono_wasm_jit_add (WJC_RV_MEMBERS, n);
	return epoch + 1;
}

/* MONO_WASM_JIT_CHA_FLIP_WAIT (an instrument, mini-wasm.c): a publication with no descriptor, only an epoch for every thread
 * to adopt at its next poll or re-entry, so a late CHA flip can wait for all of them (mono_wasm_jit_hook_wait_kind). The
 * record is empty (n 0; the drain walks nothing). Unlike mono_wasm_jit_rendezvous_epoch it does not drain this thread:
 * its caller holds the loader lock, and a drain admits, which can want the compile section, whose holder can be waiting
 * for the loader lock. This thread adopts the epoch at its next poll; the wait does not count it. 0 = refused (the log
 * is full, or this thread is draining). */
gint32 mono_wasm_jit_rendezvous_barrier (void);
gint32
mono_wasm_jit_rendezvous_barrier (void)
{
	gint32 epoch, *rec;
	if (wj_rv_log_full || wj_global_epoch >= WJ_RV_LOG_MAX || wj_draining)
		return 0;
	rec = g_new0 (gint32, 1);
	mono_loader_lock ();
	epoch = wj_global_epoch;
	if (epoch >= WJ_RV_LOG_MAX) {
		wj_rv_log_full = 1;
		mono_wasm_jit_counters [WJC_RV_LOG_FULL]++;
		mono_loader_unlock ();
		g_free (rec);
		return 0;
	}
	if (!wj_rv_chunk [epoch >> WJ_RV_CHUNK_BITS]) {
		WjRendezvous *chunk = g_new0 (WjRendezvous, WJ_RV_CHUNK);
		mono_memory_barrier ();
		wj_rv_chunk [epoch >> WJ_RV_CHUNK_BITS] = chunk;
	}
	wj_rv_at (epoch)->n = 0;
	wj_rv_at (epoch)->epoch = epoch + 1;
	wj_rv_at (epoch)->prompt = 1;
	mono_memory_barrier ();
	wj_rv_at (epoch)->desc = rec;
	mono_memory_barrier ();
	wj_global_epoch = epoch + 1;
	mono_loader_unlock ();
	wj_worker_action_raise_all (WJ_ACT_PUB);
	return epoch + 1;
}

/*
 * PLAN H6: wait until every thread has adopted rendezvous `epoch` (a hook's route), so that when Apply returns no new
 * call anywhere runs the displaced body. A thread is acknowledged when its drain reached the epoch, or by PROXY when it
 * is not running managed code: blocked (GC-safe) or suspended threads drain on every route back (the coop re-entry
 * points). Running threads are reached by the rendezvous's WJ_ACT_PUB (JIT code) and by the MONO_POLLING_HOOK doorbell
 * (interpreter and AOT safepoints), held up for as long as any hook waits. The wait itself is GC-safe.
 * MONO_WASM_JIT_HOOK_ACK_TIMEOUT_MS (default 0 = forever) bounds it; stragglers are named after 1 s either way.
 */
static volatile gint32 wj_hook_waiters;
int mono_wasm_jit_hook_wait_kind (gint32 epoch, int timeout_ms, int flip);
void mono_wasm_jit_hook_wait (gint32 epoch);
void
mono_wasm_jit_hook_wait (gint32 epoch)
{
	static int timeout_ms = -1;
	if (timeout_ms < 0) {
		const char *t = g_getenv ("MONO_WASM_JIT_HOOK_ACK_TIMEOUT_MS");
		timeout_ms = (t && *t) ? atoi (t) : 0;
	}
	mono_wasm_jit_hook_wait_kind (epoch, timeout_ms, 0);
}

/* The wait; `flip` = a MONO_WASM_JIT_CHA_FLIP_WAIT wait, which leaves the hook's counters alone and names its stragglers
 * as `[wasm-jit chaflip]`. Returns 1 if it gave up at timeout_ms (0 = never). */
int
mono_wasm_jit_hook_wait_kind (gint32 epoch, int timeout_ms, int flip)
{
	extern void mono_threads_polling_update (size_t set, size_t clear);
	MonoThreadInfo *self = mono_thread_info_current_unchecked ();
	gint64 t0 = mono_100ns_ticks (), el_ms, us;
	gboolean warned = FALSE;
	int timed_out = 0;
	if (!flip)
		mono_wasm_jit_counters [WJC_HOOK_WAITS]++;
	{   /* BEFORE the scan: a drain this wait proxies must find it (see the loop in mono_wasm_jit_rendezvous_drain) */
		gint32 old;
		do
			old = mono_atomic_load_i32 (&wj_hook_epoch);
		while (old < epoch && mono_atomic_cas_i32 (&wj_hook_epoch, epoch, old) != old);
	}
	if (mono_atomic_inc_i32 (&wj_hook_waiters) == 1)
		mono_threads_polling_update (2 /* MONO_POLLING_HOOK */, 0);
	MONO_ENTER_GC_SAFE;
	for (;;) {
		int pending = 0, proxied = 0;
		FOREACH_THREAD_SAFE_ALL (info) {
			int s = info->wasm_jit_worker_slot1 - 1, st;
			if (info == self || s < 0 || s >= WJ_WORKER_MAX)
				continue;
			if (mono_atomic_load_i32 (&wj_worker_action [s].acked) >= epoch)
				continue;
			st = mono_thread_info_current_state (info);
			if (st != STATE_RUNNING && st != STATE_ASYNC_SUSPEND_REQUESTED) {
				proxied++;
				continue;
			}
			pending++;
			if (warned == 1) {
				printf ("[wasm-jit %s] waiting on thread %p (worker slot %d, state %d, acked %d < epoch %d)\n",
					flip ? "chaflip" : "hook", (gpointer) (gsize) mono_thread_info_get_tid (info), s, st,
					mono_atomic_load_i32 (&wj_worker_action [s].acked), epoch);
			}
		} FOREACH_THREAD_SAFE_END
		if (warned == 1)
			warned = 2;   /* named once */
		if (!pending) {
			if (!flip)
				mono_wasm_jit_add (WJC_HOOK_ACK_PROXY, proxied);
			break;
		}
		el_ms = (mono_100ns_ticks () - t0) / 10000;
		if (!warned && el_ms > 1000)
			warned = 1;   /* the next pass names the stragglers */
		if (timeout_ms > 0 && el_ms > timeout_ms) {
			if (!flip)
				mono_wasm_jit_counters [WJC_HOOK_ACK_TIMEOUT]++;
			timed_out = 1;
			break;
		}
		g_usleep (50);
	}
	MONO_EXIT_GC_SAFE;
	if (mono_atomic_dec_i32 (&wj_hook_waiters) == 0)
		mono_threads_polling_update (0, 2 /* MONO_POLLING_HOOK */);
	us = (mono_100ns_ticks () - t0) / 10;
	if (!flip && us > mono_wasm_jit_counters [WJC_HOOK_WAIT_US_MAX])
		mono_wasm_jit_counters [WJC_HOOK_WAIT_US_MAX] = us;
	return timed_out;
}

/* M76 instrument: what this thread is doing, for `[wasm-jit latesuspend]` (mono-threads-coop.c): 1 = in an admission walk,
 * 2 = in a rendezvous drain, 4 = holds the compile section. */
int mono_wasm_jit_thread_activity (void);
int
mono_wasm_jit_thread_activity (void)
{
	extern int mono_wasm_jit_compiling_here_get (void);
	int a = 0;
	if (wj_walk_sp > 0 || wj_walk_rdepth > 0 || wj_walk_epoch_timing)
		a |= 1;
	if (wj_draining)
		a |= 2;
	if (mono_wasm_jit_compiling_here_get ())
		a |= 4;
	return a;
}
