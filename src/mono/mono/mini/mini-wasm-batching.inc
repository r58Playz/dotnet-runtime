#ifdef HOST_BROWSER
/* --- island module batching -----------------------------------------------------------------------
 *
 * Several methods emitted into ONE WebAssembly.Module instead of one module each. This is the single
 * highest-value codegen change measured on this workload: V8 will not inline across a module boundary
 * under any circumstances, but within one module it inlines through `call` AND speculatively through
 * `call_indirect` — so co-location alone takes an accessor-sized call from ~1.5 ns to the ~0.25 ns
 * no-call floor, with no change to how any call site is emitted. (scratchpad/callbench.mjs; flat out to
 * 500 functions per module per scratchpad/scalerun.mjs.)
 *
 * The emitter stays almost entirely unaware. Two things have to be batch-relative while a body is being
 * generated, because both are ULEB-encoded inline in the instruction stream and so cannot be fixed up
 * afterwards:
 *   - type indices, handled by ti_base (see mono_wasm_emit_method);
 *   - the entry thunk's `call <method>`, which is a constant 0 standalone but must be the member index
 *     in a batch. Methods occupy funcidx 0..N-1 precisely so this is knowable from membership alone.
 *
 * When a batch is active mono_wasm_emit_method captures its output here instead of framing a module,
 * instantiating and registering; the driver frames all members at once afterwards.
 */
/* The most members (plus B4 leaf copies) one framed module may hold. 512 until plan abstract-hatching-stearns A1, which
 * frames the hot set as one image; MONO_WASM_JIT_B4_MAX is clamped to it (mini-wasm.c). Nothing on the C stack is sized
 * by it: the arrays below and in the framer are heap. */
#define WJ_BATCH_MAX 2048


/* And the dependency set the assembler derives for each member of the same framing. See WjAsmDeps: it is
 * what mono_wasm_jit_batch_bind republishes onto WjRegEntry.deps, because a rebatch has no capture phase
 * and so no WjBatchMember to take them from. Per thread and grown on demand (it was a WJ_BATCH_MAX array in TLS,
 * 10 KB on every pthread); every index is ensured before it is touched (R489). */
static __thread WjAsmDeps *wj_batch_deps;
static __thread int        wj_batch_deps_cap;

/* MONO_WASM_JIT_IMG_DISPATCH (plan abstract-hatching-stearns G): THE IMAGE, one B4 group framed with a table of its own
 * (table 1: entry 1 + i is member i's method function), through which a virtual site inside it calls a target inside it
 * with `call_indirect <type> 1` -- a same-instance call V8's CallIndirectIC can inline -- on an index the receiver's
 * class record supplies (wj_img_idx, filled at the IC miss path in interp.c). One image per process, chosen by
 * mono_wasm_jit_b4_step (the first group it frames with at least 32 members); never freed. A member whose descriptor
 * is later bound to other code (a re-frame, a re-registration, a hook, an orphaning) clears its live byte
 * (mono_wasm_jit_img_invalidate) and its sites fall back to today's path: the index arrays are never rewritten, so
 * the byte is what keeps a stale entry from being called. */
WjBatchDesc *volatile mono_wasm_jit_img_batch;
guint8 mono_wasm_jit_img_live [WJ_BATCH_MAX + 2];   /* [1 + member]: the member still runs the image's code */
static gint32 *volatile wj_img_member;               /* desc id -> 1 + member index, 0: not a member */
static volatile int wj_img_member_n;
static int wj_img_want;                              /* the drainer, b4_step -> wj_rebatch_core: frame this one as the image */

/* Is DESC_IDS, in order, the image's member list? A re-frame of it (mono_wasm_jit_refresh_batch passes the batch's own
 * order) keeps every member's index, so the class index arrays stay right and it stays the image. */
static gboolean
wj_img_same (const int *desc_ids, int n)
{
	WjBatchDesc *img = mono_wasm_jit_img_batch;
	return img && n == img->n && !memcmp (desc_ids, img->desc, sizeof (int) * (gsize) n);
}

/* MONO_WASM_JIT_REFRAME_MS: groups (>= WJ_REFRAME_MIN members) with a deferred member re-emission, oldest first. Only the
 * single re-emission drainer touches the list (refresh_batch's callers and mono_wasm_jit_b4_step). A desc here may have
 * been superseded since (its members bound into another group): checked before it is re-framed. */
#define WJ_REFRAME_MIN 32
#define WJ_REFRAME_PEND_MAX 512
static WjBatchDesc *wj_reframe_pend [WJ_REFRAME_PEND_MAX];
static int wj_reframe_npend;

/* M77: a queued group that is re-framed by another route (a mandatory swap, a re-emission past REFRAME_MS, a full queue) has
 * its descriptor RETIRED by mono_wasm_jit_batch_bind and freed once readers leave -- while the queue still held it, and b4_step
 * then wrote b->reframe_due = 0 into freed (possibly reused) memory: a heap-corruption writer, live only since B4 groups reach
 * WJ_REFRAME_MIN members (B4_MAX 64, 2026-11-26) and on every consolidated run. Called where the descriptor is retired, on the
 * drainer, before the retire. */
static void
wj_reframe_forget (WjBatchDesc *b)
{
	int q, k = 0;
	for (q = 0; q < wj_reframe_npend; ++q) {
		if (wj_reframe_pend [q] == b)
			continue;
		wj_reframe_pend [k++] = wj_reframe_pend [q];
	}
	if (k != wj_reframe_npend) {
		static gint32 ndrop;
		if (mono_atomic_inc_i32 (&ndrop) <= 16)
			printf ("[wasm-jit reframe] a queued group of %d members was re-framed by another route; dropped from the queue before its retire\n", b->n);
		wj_reframe_npend = k;
	}
}

/* A group's hold before its deferred re-frame: MONO_WASM_JIT_REFRAME_MS plus up to a quarter of it, by the group's
 * generation. One plan frames every group within seconds, and the same hold made them all fall due in the same few drainer
 * visits -- a 1,024-member re-frame is 180-355 ms on the draining thread and an adoption on every worker (review
 * 2026-12-06). */
static gint64
wj_reframe_hold (WjBatchDesc *b)
{
	extern int mono_wasm_jit_reframe_ms;
	gint64 h = mono_wasm_jit_reframe_ms;
	if (h >= 4)
		h += (gint64) ((b->generation * 2654435761u) % (guint32) (h / 4));
	return h;
}

/* The first deferred group whose hold has passed, or -1: REFRAME_MS since its framing, or REFRAME_REQ_MS since the first
 * behaviour-preserving required re-emission it deferred. */
static int
wj_reframe_due_index (void)
{
	extern int mono_wasm_jit_reframe_ms, mono_wasm_jit_reframe_req_ms;
	gint64 now;
	int q;
	if (wj_reframe_npend <= 0)
		return -1;
	now = mono_msec_ticks ();
	for (q = 0; q < wj_reframe_npend; ++q) {
		WjBatchDesc *b = wj_reframe_pend [q];
		if (mono_wasm_jit_reframe_ms > 0 && now - b->framed_ms >= wj_reframe_hold (b))
			return q;
		if (b->req_ms && now - b->req_ms >= mono_wasm_jit_reframe_req_ms)
			return q;
	}
	return -1;
}

static gboolean
wj_reframe_due (void)
{
	return wj_reframe_due_index () >= 0;
}

/* A visitor's clock reading (wj_due_by_clock) found the consolidation deadline passed or a deferred re-frame due. Any
 * thread sets it; b4_step clears it once it has found no re-frame due. */
static volatile gint32 wj_due_seen;
static __thread guint32 wj_due_visits;

int mono_wasm_jit_img_on (void);
int
mono_wasm_jit_img_on (void)
{
	return mono_wasm_jit_img_batch != NULL;
}

int mono_wasm_jit_img_member (int desc_id);
int
mono_wasm_jit_img_member (int desc_id)
{
	gint32 *m = wj_img_member;
	return (m && desc_id > 0 && desc_id < wj_img_member_n) ? m [desc_id] : 0;
}

/* Point VT's class index entry for vtable SLOT at the image member whose f-slot is FSLOT, when that member still runs
 * the image's code (so table 1's entry is the very function table 0 holds at FSLOT: same function, same type). The
 * array is the class record's (metadata/object.c), sized by the class's vtable when first needed -- a receiver's
 * vtable is final by the time one of its objects is dispatched -- published by CAS, never freed. 1 = filled. */
int mono_wasm_jit_img_fill (MonoVTable *vt, int slot, int fslot);
int
mono_wasm_jit_img_fill (MonoVTable *vt, int slot, int fslot)
{
	extern gpointer *mono_wasm_class_record_img_slot (MonoVTable *vt);
	WjBatchDesc *img = mono_wasm_jit_img_batch;
	gpointer *sp;
	guint16 *arr;
	int d, m, vsz;
	if (!img || !vt || !vt->klass || slot < 0 || fslot <= 0)
		return 0;
	d = wj_desc_for_fslot (fslot);
	m = mono_wasm_jit_img_member (d);
	if (m <= 0 || m > img->n || img->f [m - 1] != fslot || !mono_wasm_jit_img_live [m] ||
	    !(sp = mono_wasm_class_record_img_slot (vt))) {
		mono_wasm_jit_counters [WJC_IMG_FILL_REFUSED]++;
		return 0;
	}
	vsz = MAX ((int) m_class_get_vtable_size (vt->klass), slot + 1);
	arr = (guint16 *) mono_atomic_load_ptr (sp);
	if (!arr) {
		guint16 *na = g_new0 (guint16, vsz);
		if (mono_atomic_cas_ptr (sp, na, NULL) != NULL)
			g_free (na);   /* another thread published first; this one was never visible */
		arr = (guint16 *) mono_atomic_load_ptr (sp);
	}
	if (slot >= (int) m_class_get_vtable_size (vt->klass) && arr) {
		mono_wasm_jit_counters [WJC_IMG_FILL_REFUSED]++;   /* past the array that was sized for this class */
		return 0;
	}
	if (arr && arr [slot] != (guint16) m) {
		arr [slot] = (guint16) m;
		mono_wasm_jit_counters [WJC_IMG_FILLS]++;
	}
	return arr != NULL;
}

void mono_wasm_jit_img_invalidate (int desc_id);
void
mono_wasm_jit_img_invalidate (int desc_id)
{
	int m = mono_wasm_jit_img_member (desc_id);
	if (m > 0 && mono_wasm_jit_img_live [m]) {
		mono_wasm_jit_img_live [m] = 0;
		mono_wasm_jit_counters [WJC_IMG_INVALIDATED]++;
	}
}

static void
wj_batch_deps_ensure (int need)
{
	int ncap;
	if (need <= wj_batch_deps_cap)
		return;
	ncap = wj_batch_deps_cap ? wj_batch_deps_cap : 64;
	while (ncap < need)
		ncap *= 2;
	wj_batch_deps = (WjAsmDeps *) g_realloc (wj_batch_deps, sizeof (WjAsmDeps) * (gsize) ncap);
	memset (wj_batch_deps + wj_batch_deps_cap, 0, sizeof (WjAsmDeps) * (gsize) (ncap - wj_batch_deps_cap));
	wj_batch_deps_cap = ncap;
	wj_thread_state_note ();
}


/* Enumerate the JIT registry, so a caller can rebuild ALL registered methods as one module (the
 * whole-program co-location experiment). Returns the entry count; mono_wasm_jit_reg_entry fills in the
 * method and its slots for index i, or returns 0 if the entry is unusable (not registered or missing
 * its logical method). Existing batch members remain enumerable for generational merging. */
int mono_wasm_jit_reg_count (void);
int
mono_wasm_jit_reg_count (void)
{
	return wj_reg_n;
}

int mono_wasm_jit_reg_entry (int i, MonoMethod **out_method, int *out_e, int *out_f, int *out_desc);
int
mono_wasm_jit_reg_entry (int i, MonoMethod **out_method, int *out_e, int *out_f, int *out_desc)
{
	WjRegEntry *re;
	if (i < 0 || i >= wj_reg_n)
		return 0;
	re = wj_reg_at (i);
	if (!re || re->e <= 0 || re->f <= 0)
		return 0;
	/* Automatic rebatching may deliberately move a complete old batch into a larger generation.
	 * The planner treats old batches as indivisible, so none of their siblings can be orphaned. */
	/* logical_method is only filled in by mono_wasm_jit_bind_logical, which the SCC publish path calls;
	 * ordinary force_island registrations leave it NULL, so fall back to the method whose IR was emitted. */
	if (!re->logical_method && !re->body_method)
		return 0;
	*out_method = re->logical_method ? re->logical_method : re->body_method;
	*out_e = re->e;
	*out_f = re->f;
	*out_desc = i + 1;
	return 1;
}

/* Read-only graph view used by the automatic batch planner.  Unlike reg_entry this also exposes
 * dependency topology and reports already-batched entries rather than silently dropping them. */
int
mono_wasm_jit_reg_graph_entry (int i, MonoMethod **out_method, int *out_len, int *out_ndeps,
	gboolean *out_batched)
{
	WjRegEntry *re;
	int ok = 0;
	/* A diagnostic still dereferences re->depset and re->batch, and it runs on the MAIN thread while
	 * workers are compiling. Knob-gated is not the same as safe. */
	wj_reg_read_enter ();
	if (i >= 0 && i < wj_reg_n && (re = wj_reg_at (i)) && (re->logical_method || re->body_method)) {
		if (out_method) *out_method = re->logical_method ? re->logical_method : re->body_method;
		if (out_len) *out_len = re->body_len;
		if (out_ndeps) *out_ndeps = re->depset ? re->depset->n : 0;
		if (out_batched) *out_batched = re->batch != NULL;
		ok = 1;
	}
	wj_reg_read_leave ();
	return ok;
}

/* The method identity whose IR was actually emitted for a registry entry.  This can differ from the
 * logical InterpMethod owner (notably synchronized/intrinsic wrappers), and batch capture/predeclared
 * direct-call membership must use this identity or a correct re-emit looks like divergence. */
MonoMethod *
mono_wasm_jit_reg_body_method (int i)
{
	WjRegEntry *re;
	if (i < 0 || i >= wj_reg_n || !(re = wj_reg_at (i)))
		return NULL;
	return re->body_method;
}

/* Some runtime intrinsics have a useful standalone descriptor but force-compiling their logical
 * method does not reproduce a normal captured body.  They must remain external f-slot calls when
 * automatic batches are re-emitted.  If such a member is ever discovered while growing an existing
 * batch, quarantine that complete old generation: excluding only one sibling would let a replacement
 * module orphan the other members of the still-live old module. */
int
mono_wasm_jit_reg_mark_batch_incompatible (MonoMethod *method)
{
	WjBatchDesc *batch = NULL;
	int i, marked = 0;

	if (!method)
		return 0;
	mono_loader_lock ();
	for (i = 0; i < wj_reg_n; ++i) {
		WjRegEntry *re = wj_reg_at (i);
		if (re && (re->logical_method == method || re->body_method == method)) {
			batch = re->batch;
			break;
		}
	}
	for (i = 0; i < wj_reg_n; ++i) {
		WjRegEntry *re = wj_reg_at (i);
		if (!re || re->batch_incompatible)
			continue;
		if ((batch && re->batch == batch) ||
		    (!batch && (re->logical_method == method || re->body_method == method))) {
			re->batch_incompatible = 1;
			marked++;
		}
	}
	mono_loader_unlock ();
	return marked;
}

int
mono_wasm_jit_reg_batch_incompatible (int i)
{
	WjRegEntry *re;
	if (i < 0 || i >= wj_reg_n || !(re = wj_reg_at (i)))
		return 1;
	return re->batch_incompatible != 0;
}

guint32
mono_wasm_jit_reg_batch_generation (int i)
{
	WjRegEntry *re;
	if (i < 0 || i >= wj_reg_n || !(re = wj_reg_at (i)))
		return 0;
	return re->batch ? re->generation : 0;
}

MonoMethod *
mono_wasm_jit_reg_graph_dep (int i, int dep)
{
	WjRegEntry *re;
	MonoMethod *m = NULL;
	wj_reg_read_enter ();
	if (i >= 0 && i < wj_reg_n && (re = wj_reg_at (i)) &&
	    dep >= 0 && re->depset && dep < re->depset->n)
		m = re->depset->method [dep];
	wj_reg_read_leave ();
	return m;
}

/* Everything mono_wasm_jit_batch_bind overwrites on a registry entry, kept so the bind can be undone. */
typedef struct {
	void *bytes; int len;
	WjDepSet *depset;
	guint32 generation;
	/* THE PREVIOUS GROUP, and it is a correctness field, not a diagnostic.
	 *
	 * Before merging was allowed this was always NULL and the rollback could hardcode that. It cannot
	 * once a re-frame may ABSORB an existing group: a member rolled back out of a merged group must go
	 * back to the group it was in, because `saved.bytes` for such a member is that group's SHARED module
	 * -- which exports e<i>/f<i> per member, not e/f. Restoring the bytes while clearing `batch` leaves
	 * the entry claiming a standalone module whose exports do not exist, which mono_wasm_jit_admit turns
	 * into the "function signature mismatch" R165 spent a session on. */
	WjBatchDesc *batch;
	guint8 hooked;   /* H5: a member that leaves this bind by rollback goes back to its old group's copy of the body */
} WjRegSaved;

/*
 * UNDO a group bind whose admission failed, so co-location is a TIER-2 OPTIMISATION rather than a
 * commitment: the members go back to the standalone modules they were already running on.
 *
 * This is the single highest-leverage thing in the co-location path, and its absence is what made the
 * feature a 16x regression rather than a null. `re->batch` was assigned in exactly one place and cleared
 * NOWHERE, and `batch_bind` overwrote `re->bytes` with the group module -- so a group that could not be
 * admitted left every member with no module the registry knew about, and admission's `fail:` marked all N
 * `wj_desc_state = 3`, permanently. MEASURED (R160/R161): 2,465 groups and 2,078 distinct methods condemned
 * in one run, 250M interp->JIT entry-thunk crossings per 60 s window against the control's 2.0M (126x), and
 * 812 ms/frame against 50 ms.
 *
 * Nothing here has to be reconstructed: every overwritten field was snapshotted in batch_bind, and the
 * standalone module bytes are the same allocation the entry held before -- batch_bind never freed them
 * (deliberately: another worker may still be walking the previous generation), so restoring the pointer is
 * all that is required.
 *
 * A FRESH generation is published rather than the old one. The group WAS instantiated on this worker before
 * admission was attempted, so this worker's table currently holds the group's exports; they are the members'
 * own bodies and calling them is harmless, but every worker must be made to re-admit against the restored
 * standalone entry. A new generation is what forces that, and the old value would not (workers that already
 * cached it would see no change).
 */
static void
wj_batch_rollback (const int *desc_ids, int n, WjRegSaved *saved, WjBatchDesc *bd)
{
	int i;

	/* One line per rolled-back GROUP at verbose >= 2. Also the string deploy.sh proves this build by: a
	 * change worth deploying should add one, and the previous revision of this path added none, so its
	 * deploy could only be verified by file hash. */
	if (mono_wasm_jit_verbose >= 2)
		printf ("WASM_JIT_COLOCATE_ROLLBACK members=%d (group unwound; members keep standalone modules)\n", n);
	for (i = 0; i < n; i++) {
		WjRegEntry *re = wj_reg_at (desc_ids [i] - 1);
		WjDepSet *failed_depset;
		if (!re)
			continue;
		failed_depset = re->depset;
		/* Back to whatever group the member was in, which is NULL unless this bind was a MERGE. See
		 * WjRegSaved.batch: clearing unconditionally would strand an absorbed member on a shared module
		 * it no longer claims membership of. */
		if (saved [i].batch && G_UNLIKELY (mono_wasm_jit_stats))
			mono_wasm_jit_count (WJC_COLOCATE_MERGE_ROLLBACK);
		wj_pub_begin (re);   /* R320: restored as one unit; ended after the depset */
		re->batch = saved [i].batch;
		re->hooked = saved [i].hooked;   /* H5: the restored group still holds the pre-hook body */
		/* ONCE ONLY. Without this the method rejoins the candidate pool and the next publish regroups it,
		 * fails the same way and rolls back again -- churn that wedges boot. */
		re->colocate_refused = 1;
		re->bytes = saved [i].bytes;
		re->len = saved [i].len;
		/* Count down, pointers, count up -- same rule as the publish in batch_bind: another worker may be
		 * walking re->deps[0..ndeps) without a lock. */
		mono_memory_barrier ();
		re->depset = saved [i].depset;
		wj_pub_end (re);
		/* This set belonged only to the generation being rolled back.  Retire it after
		 * restoring the saved pointer; freeing the saved set before rollback made the
		 * restored registry entry point at released storage. */
		if (failed_depset != saved [i].depset)
			wj_retire_payload (failed_depset, WJ_RETIRED_DEPSET);
		/* RESTORE THE ORIGINAL GENERATION -- do not mint a new one.
		 *
		 * A new generation invalidates the entry for EVERY worker, and every one of them then re-admits and
		 * re-instantiates a method whose group only ever existed on this one. `new WebAssembly.Module` is a
		 * long synchronous call with no safepoint in it, so a fleet of workers all doing that at once is a
		 * fleet that cannot answer a GC suspend request -- which is exactly the failure this produced:
		 * `WAITING for 1 threads, got 0 suspended` and `suspend_thread suspend took 20001 ms`, with boot
		 * emitting no output at all. It scales with the number of rollbacks (bootcheck PASSES with rollback
		 * on when the byte cap stops groups forming, TIMES OUT at full volume).
		 *
		 * The group was instantiated HERE and nowhere else, so only this worker needs to redo anything.
		 * Clearing this thread's installed bits makes mono_wasm_jit_admit re-instantiate the restored
		 * standalone module locally; every other worker sees the entry exactly as it was and keeps whatever
		 * valid state it already had. A worker that DID manage to admit the group in the window before this
		 * runs is self-healing: its cached generation no longer matches, so it re-admits. */
		re->generation = saved [i].generation;
		wj_desc_state_ensure (desc_ids [i] + 1);
		wj_desc_w (desc_ids [i])->state = 0;
		wj_desc_w (desc_ids [i])->generation = saved [i].generation;
		/* DO NOT CLEAR THE INSTALLED BITS -- it is either a no-op or actively harmful, and it opens the
		 * one window in which a slot can go backwards.
		 *
		 * If the group WAS instantiated here, the slot holds that module's export for THIS SAME METHOD:
		 * a valid function with the identical signature, so un-installing it destroys good state for no
		 * gain. If the group was never instantiated -- the usual reason a rollback happens -- the bits
		 * were never set and clearing does nothing.
		 *
		 * What it costs is the same hazard the rendezvous drain had: between the clear and a successful
		 * re-admit the slot is marked uninstalled while every CALLER that already admitted this
		 * descriptor stays published at state 2, and a transient refusal in that window leaves it that
		 * way. Generated code carries no liveness check, so those callers land on
		 * mono_jiterp_placeholder_jit_call. `installed` is monotonic everywhere else in this file, and
		 * the sweep's surviving `inst=0` reports are descriptors that had been installed when their
		 * callers were admitted. State and generation above are still reverted, which is what actually
		 * forces a re-admit of the restored standalone module. */
	}
	(void) bd;
}

/*
 * MONO_WASM_JIT_DUMP_DEP_GRAPH=1: the whole registry dependency graph as plain integers, once, so cycle
 * structure can be computed offline. Sized the co-location cycle question in R253/R258.
 *
 *   G <desc> <batch_generation> <e> <f> <ndeps> [d<fslot>...]
 *
 * FIVE numeric fields, not six, and keep this line in step with scratchpad/wj/depcycles.py: that parser
 * matched on six groups (an `<nimports>` field and `i<fslot>` edges that method imports used to produce,
 * removed in R163) and so silently parsed ZERO dumps for ~90 rounds while reporting "no WJ_GRAPH block
 * found", which reads as "the knob did not fire" rather than "the parser is stale".
 *
 * `batch_generation` is 0 for a standalone entry and otherwise identifies the group; dependencies are
 * f-slots, and `f` on each line maps them back to a descriptor.
 *
 * MAIN-THREAD SAFE and it has to be: called from JS on the main thread, where taking the loader lock can
 * deadlock against a GC-suspended worker. Plain ints only -- no MonoMethod deref, no name resolution, no
 * Mono API. A concurrent registration can tear one line, which is why the count is printed not implied.
 */
WJ_KEEPALIVE void mono_wasm_jit_dump_dep_graph (void);
WJ_KEEPALIVE void
mono_wasm_jit_dump_dep_graph (void)
{
	int n = wj_reg_n, i, j;

	printf ("WJ_GRAPH_BEGIN n=%d\n", n);
	wj_reg_read_enter ();
	for (i = 0; i < n; ++i) {
		WjRegEntry *re = wj_reg_at (i);
		if (!re)
			continue;
		printf ("G %d %u %d %d %d", i + 1,
			re->batch ? (unsigned) re->batch->generation : 0u,
			re->e, re->f, re->depset ? re->depset->n : 0);
		{ WjDepSet *ds = re->depset;
		  for (j = 0; ds && j < ds->n; ++j)
			printf (" d%d", ds->slot [j]); }
		printf ("\n");
	}
	wj_reg_read_leave ();
	printf ("WJ_GRAPH_END\n");
}

/* Attach one shared WjBatchDesc to every member's registry entry, so whichever member a worker admits
 * first instantiates the whole module and the rest skip it. Takes ownership of `bytes`.
 *
 * `desc_ids` are the descriptor ids returned by mono_wasm_jit_register for the members, in the same
 * order as e_slots/f_slots. Returns 0 (and frees nothing) if any id is bad — the caller then still owns
 * `bytes`. */
/* MONO_WASM_JIT_T1_UNIT: set by mono_wasm_jit_rebatch_unit around its one framing; tags the new WjBatchDesc a unit */
static int wj_rebatch_unit_tag;
int mono_wasm_jit_batch_bind (const int *desc_ids, const int *e_slots, const int *f_slots, int n,
                              void *bytes, int len, gint32 *guard, guint32 payload);
int
mono_wasm_jit_batch_bind (const int *desc_ids, const int *e_slots, const int *f_slots, int n,
                          void *bytes, int len, gint32 *guard, guint32 payload)
{
	WjBatchDesc *bd;
	WjRegSaved *saved = NULL;
	int i;

	if (n <= 0)
		return 0;
	for (i = 0; i < n; i++) {
		if (desc_ids [i] <= 0 || !wj_reg_at (desc_ids [i] - 1))
			return 0;
	}
	/* CO-LOCATION IS AN OPTIMISATION, NOT A COMMITMENT. Snapshot every field this function is about to
	 * overwrite, so a group that cannot be admitted can be UNDONE and its members left on the standalone
	 * modules they were running on a moment ago. See wj_batch_rollback. */
	/* MONO_WASM_JIT_COLOCATE_ROLLBACK shipped 1: restore each absorbed member to its PREVIOUS group when
	 * a merge is undone, rather than clearing it. Not a performance choice -- clearing throws away
	 * grouping that was already validated. */
	if (1)
		saved = g_new0 (WjRegSaved, n);
	bd = g_new0 (WjBatchDesc, 1);
	bd->n = n;
	/* MONO_WASM_JIT_T1_UNIT: a unit framing, or a pure re-frame of one (a member's promotion re-frames its unit), is a unit;
	 * anything that absorbed a unit into a bigger request is an edge group. Read before the members' batch is replaced. */
	bd->unit = wj_rebatch_unit_tag;
	if (!bd->unit) {
		WjRegEntry *r0 = wj_reg_at (desc_ids [0] - 1);
		WjBatchDesc *ob = r0 ? r0->batch : NULL;
		if (ob && ob->unit && ob->n == n) {
			bd->unit = 1;
			for (i = 1; i < n && bd->unit; i++) {
				WjRegEntry *ri = wj_reg_at (desc_ids [i] - 1);
				if (!ri || ri->batch != ob)
					bd->unit = 0;
			}
		}
	}
	bd->e = (int *) g_malloc (sizeof (int) * n);
	bd->f = (int *) g_malloc (sizeof (int) * n);
	bd->desc = (int *) g_malloc (sizeof (int) * n);
	memcpy (bd->e, e_slots, sizeof (int) * n);
	memcpy (bd->f, f_slots, sizeof (int) * n);
	memcpy (bd->desc, desc_ids, sizeof (int) * n);
	wj_bytes_live_add (bytes);   /* R470: before any member's re->bytes can name it */
	bd->bytes = bytes;
	bd->len = len;
	bd->guard = guard;
	bd->payload = payload;
	bd->framed_ms = mono_msec_ticks ();
	bd->generation = (guint32) mono_atomic_inc_i32 (&wj_batch_generation);
	for (i = 0; i < n; i++) {
		WjRegEntry *re = wj_reg_at (desc_ids [i] - 1);
#ifdef HOST_BROWSER
		/* batch_finish has already overwritten these slots on the compiling worker. Any previously
		 * installed guard-free AOT adapter must stop entering them until admission below succeeds. */
		if (re->logical_imethod)
				mono_jiterp_wasm_jit_unpatch_interp_entry (re->logical_imethod, re->logical_method);
#endif
		if (saved) {
			saved [i].bytes = re->bytes; saved [i].len = re->len;
			saved [i].depset = re->depset;
			saved [i].generation = re->generation;
			saved [i].batch = re->batch;   /* NULL for a fresh group; the absorbed group on a merge */
			saved [i].hooked = re->hooked;
		}
		mono_wasm_jit_img_invalidate (desc_ids [i]);   /* G: its code is about to be this group's */
		wj_pub_begin (re);   /* R320: batch/bytes/depset change as one unit for admission; ended after the depset */
		re->batch = bd;
		/* Do NOT publish re->generation here. It is set below, AFTER mono_memory_barrier() and after
		 * re->imports has been republished, and that ordering is the point: a worker that sees the new
		 * generation with the OLD import list admits against imports this generation no longer binds.
		 * Setting it early was tried 2026-08-29 and took WASM_JIT_BATCH_ADMIT_FAIL from 0 to ~1200. */
		/* Point the per-entry bytes at the shared module too, so anything reading re->bytes sees the
		 * real module rather than the discarded standalone one.
		 *
		 * THE BARRIER IS LOAD-BEARING AND WAS MISSING (R269). Admission reads `re->batch` and, if NULL,
		 * instantiates `re->bytes` through the SINGLE-METHOD path, which looks up exports "e"/"f". A
		 * batched module names them "e<i>"/"f<i>", so a worker that observes the new `bytes` before the
		 * new `batch` calls `wasmTable.set(slot, inst.exports.e)` with `undefined` and V8 throws
		 * `Table.set(): Argument 1 is invalid for table: function-typed object must be null ... or a Wasm
		 * function object` (wasm-js.cc:2547 -- argument 1 is the VALUE, not the index).
		 *
		 * MEASURED before the fix: ~23 admissions per run lost this way, on EVERY configuration tested
		 * (pre-fix shipped, REEMIT=1, OBJGUARD, the exit gate), i.e. it long predates this round. The
		 * export names came from a diagnostic added to the failure path: `exports=[f0,f1,e0,e1]` x140,
		 * `[f0,f1,f2,e0,e1,e2]` x26, `[f0,f1,f2,f3,e0,e1,e2,e3]` x16 over 8 runs -- multi-member modules,
		 * every time.
		 *
		 * The STORE ORDER was already right (batch first, so the intermediate state is `batch` set with
		 * still-standalone bytes, which the reader handles); what was missing is the fence that stops the
		 * two stores being observed out of order. Same rule as everywhere else in this registry, just
		 * applied to the pair that needed it: publish the word that makes the group reachable, fence,
		 * THEN publish the contents that are only valid once it is. */
		mono_memory_barrier ();
		re->bytes = bytes;
		re->len = len;
		/* Code generation is not topology-invariant: as more callees become JITted, a later batch
		 * re-emission can replace a residual with a new direct f-slot call. Publish the dependency
		 * set captured from this exact body generation. Old arrays intentionally remain allocated:
		 * another worker may still be walking the prior generation lock-free.
		 *
		 * PREFER THE ASSEMBLER'S SET, AND DO IT OUTSIDE THE `bm` GUARD -- exactly like re->imports below,
		 * and for exactly the same reason. `bm` is `wj_batch ? ... : NULL`, and mono_wasm_jit_rebatch has
		 * no capture phase, so on every rebatch `bm` is NULL and this block used to be SKIPPED ENTIRELY.
		 * The entry then kept the standalone generation's dependency list, which still names every callee
		 * co-location had just turned into a module-local `call <funcidx>` -- calls that need no admission
		 * at all, because they are bytes in this very module. Admission therefore demanded a strictly
		 * larger closure than the code could possibly need, on every member of every group.
		 *
		 * MEASURED, one in-world run 2026-08-29 with colocate_deps=1: BATCH_ADMIT_FAIL 1966,
		 * ADMIT_DEFER_GIVEUP 1540, against 3 deferrals total in the control -- and a deferral give-up is
		 * permanent (wj_desc_state = 3), so ~1540 methods lost the JIT tier for the run and world load
		 * slowed until the harness declared it wedged.
		 *
		 * wj_batch_deps is filled by wj_asm_resolve_body for every CALL hole that did NOT resolve to
		 * WASM_FORM_LOCAL, so it is the dependency set of the module actually being installed rather than
		 * of the one each member was compiled as. */
		{
			WjAsmDeps *ad;
			WjDepSet *nds;
			wj_batch_deps_ensure (i + 1);
			ad = &wj_batch_deps [i];
			nds = wj_depset_new (ad->slot, ad->sig, ad->method, ad->n);
			if (G_UNLIKELY (mono_wasm_jit_stats)) {
				int was = re->depset ? re->depset->n : 0;
				mono_wasm_jit_add (WJC_TIGHT_DEPS_DROPPED, (was > ad->n) ? (was - ad->n) : 0);
			}
			/* ONE STORE. The old four-field publish could not be made safe by ordering: a reader's loop
			 * re-reads the count and the pointer every iteration, so it could start on the old array and
			 * finish on the new. Swapping a single pointer to an immutable set means a reader that
			 * snapshots it sees one generation, whole. The superseded set is deliberately not freed. */
			mono_memory_barrier ();
			re->depset = nds;
		}
		wj_pub_end (re);
		/* The new generation imports a different set, and this is true whether or not the members were
		 * re-emitted: co-locating a callee turns its import into a module-local call and removes it.
		 * OUTSIDE the `bm` guard for that reason -- mono_wasm_jit_rebatch frames stored bodies with no
		 * capture at all, and leaving the old import list on the entry would make admission demand
		 * instantiation of callees this generation no longer binds. Republished BEFORE the barrier below
		 * publishes the generation -- same visibility rule as mono_wasm_jit_register. */
		/* H5: this group frames the member's STORED body; if that was compiled from the IL in force, the hook's stub has
		 * nothing left to stand in for. Published with the generation below, like every other field. */
		if (re->hooked && re->body_current)
			re->hooked = 0;
		mono_memory_barrier ();
		re->generation = bd->generation;
		/* batch_finish physically installed this generation on the compiling worker, but installation
		 * is not admission. Invalidate the old standalone/batch admission cache before walking the
		 * complete new batch's external dependency union below. */
		wj_desc_state_ensure (desc_ids [i] + 1);
		wj_desc_w (desc_ids [i])->state = 0;
		wj_desc_w (desc_ids [i])->generation = bd->generation;
	}
	/* Admit from one member: mono_wasm_jit_admit premarks every sibling, admits the union of all their
	 * external closures, and only then republishes every e/f slot live. Keep the registry binding even
	 * if admission fails; callers will remain on guarded interpreter paths and the diagnostic identifies
	 * the invalid dependency rather than freeing bytes still owned by the registry. */
	if (!mono_wasm_jit_admit (desc_ids [0])) {
		if (saved) {
			wj_batch_rollback (desc_ids, n, saved, bd);
			/* plan2x S1: this generation may have been instantiated here and be reachable through the table until
			 * re-admission restores the members; anything still running in it must not trust its local calls. */
			if (bd->guard) {
				mono_atomic_store_i32 (bd->guard, 1);
				mono_wasm_jit_counters [WJC_S1_SUPERSEDED]++;
			}
			/* No registry entry can acquire this failed generation after rollback.  An
			 * admission that acquired it before rollback is covered by the registry-reader
			 * grace period, so the large module blob no longer has to leak forever. */
			wj_retire_bytes (bytes, "rebatch-rollback");
			g_free (saved);
			/* DO NOT FREE bd OR ITS ARRAYS -- USE AFTER FREE (2026-09-09). `re->batch = bd` was published
			 * to every worker above, so a worker already inside mono_wasm_jit_admit is holding
			 * `batch = re->batch` (:2816) and keeps reading batch->n, batch->desc[], batch->e/f and
			 * batch->bytes with no lock -- including at the `fail:` cleanup (:3088). wj_batch_rollback
			 * restores re->batch so no NEW reader can acquire bd, but it cannot recall the readers that
			 * already did. Freeing here produced `RuntimeError: memory access out of bounds` at :3088
			 * off a garbage batch->n, on a worker that entered admit from vcall_resolve_fslot -- 2 traps
			 * in a 5-run batch, 2026-09-09, symbolised against the split DWARF.
			 * The descriptor remains retained for that reason. Its much larger module bytes are retired
			 * through the admission-reader grace period above. Bounded: colocate_refused = 1 makes
			 * rollback once-only per method, and a descriptor is ~48 + 12*n bytes with n <= COLOCATE_MAX. */
			if (G_UNLIKELY (mono_wasm_jit_stats))
				mono_wasm_jit_add (WJC_COLOCATE_ROLLBACK, n);
			/* Also the string deploy.sh proves this build by -- see the rollback printf above. Retention
			 * is what this round changed, so it is the thing worth being able to count in a log. */
			if (mono_wasm_jit_verbose >= 2)
				printf ("WASM_JIT_BATCH_RETAIN members=%d (descriptor retained; module bytes retired after readers)\n", n);
			return 0;   /* failed generation was retired; no registry entry owns it */
		}
		printf ("WASM_JIT_BATCH_ADMIT_FAIL generation=%u members=%d\n", bd->generation, n);
	}
	/* Commit: the saved payloads are no longer reachable from the registry.  Retire
	 * each old module once (all members of an old batch share the same pointer) and
	 * the old immutable dependency sets after admission readers have quiesced. */
	if (saved) {
		/* Registry publication and the compatibility InterpMethod copy are one commit.
		 * Do this before retiring any previous shared blob so tier replacement can never
		 * copy a dangling wasm_jit_bytes pointer. */
		extern void mono_wasm_jit_repoint_imethod_bytes (gpointer, void *, int);
		for (i = 0; i < n; ++i) {
			WjRegEntry *re = wj_reg_at (desc_ids [i] - 1);
			if (re)
				mono_wasm_jit_repoint_imethod_bytes (re->logical_imethod, bytes, len);
		}
		for (i = 0; i < n; ++i) {
			WjRegEntry *re = wj_reg_at (desc_ids [i] - 1);
			int j;
			if (saved [i].depset && (!re || saved [i].depset != re->depset))
				wj_retire_payload (saved [i].depset, WJ_RETIRED_DEPSET);
			/* THE SUPERSEDED GROUP DESCRIPTOR, deduplicated the same way its bytes are: on a MERGE every
			 * absorbed member named the same old WjBatchDesc, so it must be retired once. This used to be
			 * retained on the success path as well as the failure path, and only the failure path has a
			 * reason to be (a concurrent admit may still be walking it; rollback is once-only per method,
			 * so that retention is bounded). On the success path it is unbounded: every re-frame of every
			 * group strands one, and re-framing is what re-emission does constantly. */
			if (saved [i].batch && (!re || saved [i].batch != re->batch)) {
				for (j = 0; j < i; ++j)
					if (saved [j].batch == saved [i].batch)
						break;
				if (j == i) {
					/* plan2x S1: the superseded generation's word, set AFTER the new one is published, so a
					 * stale instance that reads it goes through a table that can already hold the new code.
					 * The word is never freed (its address is baked); only the descriptor is retired. */
					if (saved [i].batch->guard) {
						mono_atomic_store_i32 (saved [i].batch->guard, 1);
						mono_wasm_jit_counters [WJC_S1_SUPERSEDED]++;
					}
					wj_reframe_forget (saved [i].batch);   /* M77: never leave a retired descriptor queued */
					wj_retire_payload (saved [i].batch, WJ_RETIRED_BATCH);
				}
			}
			if (!saved [i].bytes || saved [i].bytes == bytes)
				continue;
			for (j = 0; j < i; ++j)
				if (saved [j].bytes == saved [i].bytes)
					break;
			if (j == i)
				wj_retire_bytes (saved [i].bytes, "rebatch-commit");
		}
	}
	g_free (saved);
	return 1;
}

/*
 * CO-LOCATION FROM STORED BODIES -- re-frame n ALREADY-REGISTERED methods into one module.
 *
 * This is what the relocatable rewrite was for. Every batching driver in the tree works by re-running
 * mono_wasm_force_compile once per member (interp.c:2222, :2385, :2489, :2694) because a member's bytes
 * used to bake module-dependent indices. That per-member re-compile IS the +36% boot that sank every
 * batching arm ever measured here (-26.6% R61b, -35.7% R96, -13.0% R105, R123); module overhead never was
 * (29.4 us + 15.4 ns/byte, bytecost.mjs -- co-location REDUCES total instantiate cost).
 *
 * Here there is no compile at all: the members' relocatable bodies are on their registry entries, and
 * framing them together is wj_assemble, a memcpy pass over the instruction bytes with every hole re-encoded
 * against the new layout. Intra-set calls come out as `call <funcidx>`: one x86 instruction against
 * call_indirect's ~15, and the only form V8 will ever inline through (R128).
 *
 * Preconditions, all checked: every member is registered, holds a retained body, and owns a live slot pair.
 * The members keep their existing e/f slots -- mono_jiterp_allocate_table_entry is a bump allocator with no
 * free (R140-E17 records re-emit count as a leak axis), so a re-framing must allocate ZERO table entries.
 *
 * Returns 1 on success. On ANY failure nothing is rebound and the members keep the standalone modules they
 * already have, which are valid and installed -- a failed re-frame costs time, never correctness.
 */
int mono_wasm_jit_rebatch (const int *desc_ids, int n, void **out_bytes, int *out_len);
/* B4 leaf copies (R452): the module's export count, or -1 if its sections do not parse. The floor the deleted
 * wj_verify_module_exports was (R167: a module without the exports the instantiate path asks for retried instantiation
 * 959,405 times): a module carrying private copies is published only if it exports exactly e/f per member. */
static int
wj_module_export_count (const guint8 *p, guint32 len)
{
	guint32 off = 8;
	if (!p || len < 8)
		return -1;
	while (off < len) {
		guint8 id = p [off++], b;
		guint32 size = 0, sh = 0;
		do {
			if (off >= len || sh > 28) return -1;
			b = p [off++]; size |= (guint32) (b & 0x7f) << sh; sh += 7;
		} while (b & 0x80);
		if (size > len - off)
			return -1;
		if (id == 7) {
			guint32 o = off, v = 0;
			sh = 0;
			do {
				if (o >= off + size || sh > 28) return -1;
				b = p [o++]; v |= (guint32) (b & 0x7f) << sh; sh += 7;
			} while (b & 0x80);
			return (int) v;
		}
		off += size;
	}
	return 0;
}

static volatile gint64 wj_b4_copy_framed, wj_b4_copy_bytes, wj_b4_copy_inval, wj_b4_copy_stale, wj_b4_copy_refull,
	wj_b4_copy_exportfail, wj_b4_copy_dropped, wj_b4_copy_depchecked, wj_b4_copy_undeclared;
typedef struct { gint32 fslot; gint32 *guard; } WjB4CopyRef;
#define WJ_B4_COPYREF_MAX (1 << 16)
static WjB4CopyRef *volatile wj_b4_copyref;
static volatile gint32 wj_b4_ncopyref;

/* mono_wasm_jit_rebatch, plus `ncopy` PRIVATE COPIES (B4 leaf copies, R452): registered methods framed after the n
 * members, unexported, reached only by the members' guarded module-local calls. `guard_in`, when given, is the
 * generation word to guard on (the caller registered it against the copies' slots BEFORE framing); `copy_bodies`
 * receives the body each copy was framed from (NULL for a candidate dropped here). Copies are re-validated under the
 * registry bracket -- the caller chose them outside it -- and an invalid one is dropped, not fatal. */
/* MONO_WASM_JIT_T1_UNIT: set by mono_wasm_jit_rebatch_unit around its one framing (compiles are serialised) */
static int wj_rebatch_table_calls;

static int
wj_rebatch_core (const int *desc_ids, int n, const int *copy_ids, int ncopy, gint32 *guard_in, WjBody **copy_bodies,
                 void **out_bytes, int *out_len)
{
	WjAsmMember *members;
	WjAsmPolicy pol;
	WasmBuf out;
	gint32 *guard = NULL;
	guint32 payload = 0;
	int *e_slots, *f_slots;
	void *cached;
	char eb [512];
	double ms = 0;
	int i, ok = 0, nc = 0;
	WasmSites **sw_sites = NULL;   /* R516: each member's call sites, for the stack walk's module record */

	wj_stack_probe ();
	if (n <= 1 || n > WJ_BATCH_MAX || ncopy < 0 || n + ncopy > WJ_BATCH_MAX)
		return 0;
	wj_batch_deps_ensure (n + ncopy);
	for (i = 0; i < n; ++i) {
		WjRegEntry *re = desc_ids [i] > 0 ? wj_reg_at (desc_ids [i] - 1) : NULL;
		int j;
		if (!re || !re->body || re->e <= 0 || re->f <= 0)
			return 0;
		/*
		 * SPLITTING a batch generation is not supported -- its members share one WebAssembly.Instance and
		 * cannot be instantiated apart, so re-framing one member out of a group would strand the rest.
		 * MERGING splits nothing, and that distinction is what this guard used to conflate.
		 *
		 * The append-only partition it produced was measured (R192) as the ONLY thing refusing callees:
		 * 473 of 473 per-callee refusals were `dre->batch`, with the byte cap at 0 and the member cap
		 * firing once in 389 attempts. So a hot callee shared by five callers co-located with exactly one
		 * of them and the decision was never revised.
		 *
		 * Accept a batched member iff EVERY sibling of its group is also in this request. Then the group
		 * is absorbed whole and nothing is stranded: the union's members keep their own e/f slots, the
		 * new module exports all of them, and instantiate_batch_local installs the lot. It also makes the
		 * rollback sound -- wj_batch_rollback restores each member to saved[].batch, and every member of
		 * an absorbed group is present to be restored together.
		 */
		if (re->batch) {
			extern int mono_wasm_jit_colocate_merge, mono_wasm_jit_b4;
			int k, m, complete = 1;
			for (k = 0; k < re->batch->n && complete; ++k) {
				for (m = 0; m < n; ++m)
					if (desc_ids [m] == re->batch->desc [k])
						break;
				if (m == n)
					complete = 0;
			}
			/*
			 * A PURE RE-FRAME IS NOT A MERGE, and conflating the two is what made re-emission structurally
			 * impossible in the shipped configuration.
			 *
			 * The knob test used to come FIRST and refuse any batched member outright when
			 * MONO_WASM_JIT_COLOCATE_MERGE is 0 -- which is what ships. But mono_wasm_jit_refresh_batch
			 * calls this with EXACTLY the members of one existing group, to rebuild that group around a
			 * replaced body. Every descriptor in the request is therefore batched, so the first one hit
			 * the early return and the whole thing failed before the sibling check below could observe
			 * that nothing was being split at all.
			 *
			 * MEASURED, 2026-09-19, worldwait 3 runs --stats --dumps on the shipped config: re-emission
			 * `queued=5020 ... compiled 44 + failed 4730`, with `reframe_fail=4678` accounting for
			 * essentially all of the failures -- i.e. 93% of mandatory IKVM generation-2 replacements
			 * never landed, and the reason was this line rather than anything about the bodies. ~71% of
			 * registered methods are in a group, so nearly every replacement met it.
			 *
			 * The guard's real subject is STRANDING: a group's members share one WebAssembly.Instance and
			 * cannot be instantiated apart, so framing SOME of them leaves the rest pointing at a module
			 * that no longer exports them. Re-framing a complete group strands nothing. Absorbing one
			 * group into a larger request is the MERGE the knob governs, and that is still gated.
			 */
			if (complete && n == re->batch->n) {
				/* The request is exactly this group: rebuild in place. */
			} else if (!complete) {
				/* A sibling is missing: this would be a SPLIT. Refuse the whole request. */
				if (G_UNLIKELY (mono_wasm_jit_stats))
					mono_wasm_jit_count (WJC_COLOCATE_MERGE_SPLIT);
				return 0;
			} else if (!mono_wasm_jit_colocate_merge && mono_wasm_jit_b4 < 2) {
				/* Complete, but alongside other descriptors: absorbing this group into a bigger one (B4=2 merges). */
				if (G_UNLIKELY (mono_wasm_jit_stats))
					mono_wasm_jit_count (WJC_COLOCATE_MERGE_OFF);
				return 0;
			}
		}
		/* THIS DESCRIPTOR MUST STILL OWN ITS SLOTS. A method that was re-emitted registers a NEW descriptor
		 * into the SAME reserved e/f pair (mono_wasm_jit_self_reserved keeps the reservation on the imethod
		 * precisely so a re-emit reuses it), and the f-slot -> descriptor map then names the newer one. The
		 * older descriptor is still in the registry, still has a body, and still names those slots -- so
		 * framing it would install ITS exports over the slots the live descriptor owns.
		 *
		 * Do not weaken this to a warning. instantiate_batch_local writes the table unconditionally, and a
		 * slot that ends up holding a function of a different type is a wasm trap at the next call through
		 * it, reported at whatever unlucky frame gets there first. */
		if (wj_desc_for_fslot (re->f) != desc_ids [i]) {
			static int _stale = 0;
			if (_stale++ < 20)
				printf ("WASM_JIT_REBATCH_STALE desc=%d f=%d owned_by=%d (superseded descriptor; refusing to frame)\n",
					desc_ids [i], re->f, wj_desc_for_fslot (re->f));
			return 0;
		}
		/* And no two members may name the same slot, for the same reason: the second export written wins
		 * and the first member's callers keep calling what is now someone else's body. */
		for (j = 0; j < i; ++j) {
			WjRegEntry *pre = wj_reg_at (desc_ids [j] - 1);
			if (pre && (pre->e == re->e || pre->f == re->f || pre->e == re->f || pre->f == re->e))
				return 0;
		}
	}

	/* The module is built in one piece, a few MB for a group of hundreds, and a buffer that cannot grow ends the process.
	 * The members run as they are, so a memory without that piece keeps them so. */
	{
		gsize total = 0;
		void *probe;
		for (i = 0; i < n; ++i) {
			WjBody *b = wj_reg_at (desc_ids [i] - 1)->body;
			total += (gsize) b->f_body.len + b->e_body.len + b->g_body.len;
		}
		if (total > (1 << 20)) {
			if (!(probe = malloc (2 * total + total / 4)))   /* the patched copies of the bodies, and the module */
				return 0;
			free (probe);
		}
	}

	/* Every member's WjBody is borrowed by POINTER below -- name, param_types, extra_types, groups, and
	 * the two code buffers -- and held across wj_assemble and a JS WebAssembly.Module compile. A
	 * re-emission of any of those members retires that body. Held until `done:`. */
	wj_reg_read_enter ();
	members = g_new0 (WjAsmMember, n + ncopy);
	e_slots = g_new0 (int, n);
	f_slots = g_new0 (int, n);
	/* The per-member import lists the assembler fills. Normally owned by the batch_begin/batch_end pair;
	 * there is no capture phase here, so this path owns them and frees them at `done`. */
	for (i = 0; i < n + ncopy; ++i) {
		wj_asm_deps_free (&wj_batch_deps [i]);
	}
	for (i = 0; i < n; ++i) {
		WjRegEntry *re = wj_reg_at (desc_ids [i] - 1);
		WjBody *b = re->body;
		e_slots [i] = re->e;
		f_slots [i] = re->f;
		/* The shared filler, as the copies below use. The inline copy this replaces never set sw_inl / sw_ninl, so a
		 * re-framed member's stack-walk record had no inlinee table (plan velvety-cocke A0). */
		wj_member_from_body (&members [i], b, re->f);
	}
	for (i = 0; i < ncopy; ++i) {
		WjRegEntry *cre = copy_ids [i] > 0 && copy_ids [i] <= wj_reg_n ? wj_reg_at (copy_ids [i] - 1) : NULL;
		if (copy_bodies)
			copy_bodies [i] = NULL;
		if (!cre || !cre->body || cre->f <= 0 || cre->orphaned || cre->hooked || !cre->body_current ||
		    wj_desc_for_fslot (cre->f) != copy_ids [i] || wj_asm_member_of (members, n + nc, cre->body->method) >= 0) {
			wj_b4_copy_dropped++;
			continue;
		}
		wj_member_from_body (&members [n + nc], cre->body, cre->f);
		if (copy_bodies)
			copy_bodies [i] = cre->body;
		nc++;
	}

	{
	  /* local_calls is the POINT of co-locating -- and also the only thing MONO_WASM_JIT_COLOCATE_LOCAL_CALLS=0
	   * takes away, leaving the module, the slots, the rebind and the admission identical. */
	  /* MONO_WASM_JIT_COLOCATE_LOCAL_CALLS shipped 1. The entire point of framing members into one
	   * module is that calls between them become `call <funcidx>`; the losing arm framed them together
	   * and left the calls indirect, i.e. co-location's cost without its benefit. The policy FIELD
	   * stays -- the lone-method path passes FALSE deliberately, to keep self-recursion indirect. */
	  /* MONO_WASM_JIT_T1_UNIT: a unit frames with its members' calls to each other left on the table unless
	   * MONO_WASM_JIT_T1_UNIT_LOCAL (mono_wasm_jit_rebatch_unit) */
	  wj_asm_policy_init (&pol, !wj_rebatch_table_calls);
	  pol.image = (wj_img_want && !mono_wasm_jit_img_batch && n + 1 < (int) sizeof (mono_wasm_jit_img_live)) ||
	              wj_img_same (desc_ids, n);   /* G: the image, or the image re-framed */
	  { extern int mono_wasm_jit_s1, mono_wasm_jit_b4;   /* plan2x S1: one word per group generation, never freed */
	    if (guard_in || (((mono_wasm_jit_s1 & 1) || mono_wasm_jit_b4 >= 2) && (guard = wj_word_alloc ()) != NULL)) {
		if (guard_in)
			guard = guard_in;
		pol.guard_addr = (guint32) (gsize) guard;
		pol.guard_count_addr = (guint32) (gsize) &mono_wasm_jit_counters [WJC_S1_GUARD_TAKEN];   /* low word */
	    } }
	  /* Copies need the guard: it is what a behaviour-altering swap of a copy's source flips (WjB4CopyRef). */
	  if (nc > 0 && !pol.guard_addr)
		nc = 0;
	  if (nc > 0)
		pol.nexport = n;
	  /* CROSS-GROUP EDGES ARE `call_indirect`, and there is no longer a choice about it: method
	   * imports are gone entirely. An import bound at INSTANTIATION had to be ordered, and ordering
	   * is what could not be done -- R161 showed every deferral was an import-edge cycle, and R162
	   * measured what that cost. call_indirect reads the table when it runs, so any order works. */ }
	wasm_buf_init (&out);
	sw_sites = g_new0 (WasmSites *, 2 * (n + nc));   /* [n + nc + i]: member i's guarded twin's (wj_assemble) */
	if (!wj_assemble (members, n + nc, n, &pol, &out, NULL, wj_batch_deps, sw_sites) || out.len == 0) {
		wasm_buf_free (&out);
		goto done;
	}
	if (nc > 0) {
		/* A copy's own direct calls are this module's dependencies too: admission walks the union of the MEMBERS'
		 * depsets, so they are folded into member 0's. */
		int c, d;
		for (c = n; c < n + nc; ++c)
			for (d = 0; d < wj_batch_deps [c].n; ++d)
				wj_asm_deps_add (&wj_batch_deps [0], wj_batch_deps [c].slot [d], wj_batch_deps [c].sig [d],
				                 wj_batch_deps [c].method [d]);
		if (wj_module_export_count (out.data, out.len) != 2 * n) {
			wj_b4_copy_exportfail++;
			wasm_buf_free (&out);
			goto done;
		}
		/* R453: the publish-time form of the depcheck gate. Each copy's slot is what a set guard falls back to, so it
		 * must be in the depsets batch_bind is about to publish (members 0..n-1 -- admission walks only their union),
		 * or the fallback lands on whatever this worker's table holds there. True by construction (the resolver
		 * records it at every call into a copy); refused, not trusted, if it ever is not. */
		for (c = n; c < n + nc; ++c) {
			int m, found = 0;
			for (m = 0; m < n && !found; ++m)
				for (d = 0; d < wj_batch_deps [m].n && !found; ++d)
					found = wj_batch_deps [m].slot [d] == members [c].f_slot;
			wj_b4_copy_depchecked++;
			if (!found) {
				if (wj_b4_copy_undeclared++ < 10)
					printf ("WASM_JIT_B4_COPY_UNDECLARED copy=%s slot=%d (no member's depset names it; group refused)\n",
						members [c].name ? members [c].name : "?", members [c].f_slot);
				wasm_buf_free (&out);
				goto done;
			}
		}
	}
	{ extern int mono_wasm_jit_capture;
	  if (G_UNLIKELY (mono_wasm_jit_capture))
		mono_wasm_jit_capture_module ("b", "wasmjit-batch", out.data, out.len); }
	cached = wj_bytes_keep (out.data, out.len);

	eb [0] = 0;
	payload = wj_payload_new ();   /* W1 C0 */
	{
		/* R516: the stack walk's record of this module, in assembly order (its first n + nc defined functions). */
		MonoMethod **swm = g_new (MonoMethod *, n + nc);
		gpointer *swi = g_new (gpointer, n + nc);
		const void **swl = g_new (const void *, n + nc);
		int *swn = g_new (int, n + nc);
		guint8 *swg = g_new0 (guint8, n + nc);
		gboolean anyg = FALSE;
		for (i = 0; i < n + nc; ++i) {
			swm [i] = members [i].method;
			swi [i] = members [i].body_imethod;
			swl [i] = members [i].sw_inl;
			swn [i] = members [i].sw_ninl;
			swg [i] = members [i].g_body != NULL;
			anyg |= swg [i];
		}
		mono_wasm_stackwalk_module_note (payload, n + nc, swm, swi, (const WasmSites *const *) sw_sites, swl, swn,
		                                 anyg ? swg : NULL, out.data, (int) out.len);
		g_free (swm);
		g_free (swi);
		g_free (swl);
		g_free (swn);
		g_free (swg);
	}
	if (!mono_wasm_jit_instantiate_batch_local (e_slots, f_slots, n, cached, (int) out.len, eb, (int) sizeof (eb), &ms, payload)) {
		/* The old generation is still in this worker's slots -- instantiate_batch_local installs nothing
		 * on failure -- so declining here really does leave the members exactly as they were. */
		printf ("WASM_JIT_REBATCH_FAIL members=%d bytes=%u : %s\n", n, (unsigned) out.len, eb);
		{ extern void mono_wasm_jit_bytes_forget (const void *bytes); mono_wasm_jit_bytes_forget (cached); }   /* R462 */
		mono_wasm_jit_bytes_free (cached);
		wasm_buf_free (&out);
		goto done;
	}
	ok = mono_wasm_jit_batch_bind (desc_ids, e_slots, f_slots, n, cached, (int) out.len, guard, payload);
	if (!ok) {
		/* NOT `g_free (cached)` -- the same use-after-free as the batch descriptor. batch_bind
		 * published re->batch = bd with bd->bytes = cached BEFORE it attempted admission, and a
		 * concurrent mono_wasm_jit_admit reads batch->bytes to instantiate. Freeing the module bytes
		 * under it is worse than the descriptor case: it instantiates freed memory rather than just
		 * faulting. The `else` arm below already states this rule for the PREVIOUS generation's bytes;
		 * the failed generation's bytes need it for the same reason. (The g_free (cached) a few lines
		 * up is on the pre-bind path, where re->batch was never published, and stays.) */
	} else {
		/* Hand the shared blob back so the driver can repoint each member's imethod at it. Leaving the
		 * imethods pointing at their discarded standalone modules is not a dangling read -- batch_bind
		 * deliberately does not free the old bytes, because another worker may still be walking the
		 * previous generation. (This used to warn that the registry-overflow fallback in
		 * mono_wasm_jit_ensure_fslot could reinstall the STANDALONE generation over this one; that
		 * function had no callers and is deleted, so the hazard is gone with it.) */
		if (out_bytes) *out_bytes = cached;
		if (out_len) *out_len = (int) out.len;
		if (mono_wasm_jit_verbose >= 2)
			printf ("WASM_JIT_REBATCH members=%d bytes=%u instantiate=%.2fms\n", n, (unsigned) out.len, ms);
		if (pol.image) {
			/* G: the image is bound. Its member map and live bytes before the batch pointer that makes it visible. */
			WjRegEntry *re0 = wj_reg_at (desc_ids [0] - 1);
			if (re0 && re0->batch) {
				int mn = wj_reg_n + 1;
				gint32 *map = g_new0 (gint32, mn);
				for (i = 0; i < n; ++i)
					if (desc_ids [i] > 0 && desc_ids [i] < mn)
						map [desc_ids [i]] = i + 1;
				for (i = 0; i < n; ++i)
					mono_wasm_jit_img_live [i + 1] = 1;
				wj_img_member_n = 0;
				mono_memory_barrier ();
				wj_img_member = map;
				mono_memory_barrier ();
				wj_img_member_n = mn;
				mono_memory_barrier ();
				if (mono_wasm_jit_img_batch)
					mono_wasm_jit_counters [WJC_IMG_REFRAMES]++;
				mono_wasm_jit_img_batch = re0->batch;
				mono_wasm_jit_counters [WJC_IMG_MEMBERS] = n;
				{ /* the receivers already in the members' PICs never take the miss path that fills the rest */
				  extern void mono_wasm_jit_img_fill_profiles (gpointer caller_imethod);
				  for (i = 0; i < n; ++i) {
					WjRegEntry *mre = wj_reg_at (desc_ids [i] - 1);
					if (mre && mre->logical_imethod)
						mono_wasm_jit_img_fill_profiles (mre->logical_imethod);
				  } }
				printf ("[wasm-jit img] the image: %d members, %u bytes, payload %u, %lld class entries from profiles\n", n,
					(unsigned) out.len, (unsigned) payload, (long long) mono_wasm_jit_counters [WJC_IMG_FILLS]);
			}
		}
	}
	wasm_buf_free (&out);
done:
	/* batch_bind has COPIED whatever it needed into each entry's re->imports, so these are ours to drop
	 * on every path -- including the ones that never reached it. */
	for (i = 0; i < n + ncopy; ++i) {
		wj_asm_deps_free (&wj_batch_deps [i]);
	}
	if (ok && nc > 0) {
		wj_b4_copy_framed += nc;
		for (i = 0; i < nc; ++i)
			wj_b4_copy_bytes += members [n + i].f_body ? members [n + i].f_body->len : 0;
	}
	wj_sw_sites_free (sw_sites, 2 * (n + nc));
	for (i = 0; i < n + ncopy; ++i)
		wj_member_done (&members [i]);
	g_free (members); g_free (e_slots); g_free (f_slots);
	wj_reg_read_leave ();
	return ok;
}

int
mono_wasm_jit_rebatch (const int *desc_ids, int n, void **out_bytes, int *out_len)
{
	return wj_rebatch_core (desc_ids, n, NULL, 0, NULL, NULL, out_bytes, out_len);
}

/* MONO_WASM_JIT_T1_UNIT: frame a tier-1 unit. With `local_calls` its members call each other module-locally, guarded
 * (S1's word, which wj_rebatch_core allocates whenever B4 >= 2 or S1 & 1): a later re-frame sets the old generation's word,
 * so a frame still running the old copies calls through the table (R337). Without the guard (B4 < 2 and S1 & 1 clear) a
 * local call is plain. With `local_calls` 0 they call through the table. The new descriptor is tagged a unit, so a B4 /
 * CONSOL plan may absorb it (mono_wasm_jit_b4_step). Inside the compile section. */
int mono_wasm_jit_rebatch_unit (const int *desc_ids, int n, int local_calls);
int
mono_wasm_jit_rebatch_unit (const int *desc_ids, int n, int local_calls)
{
	int ok;
	wj_rebatch_table_calls = !local_calls;
	wj_rebatch_unit_tag = 1;
	ok = wj_rebatch_core (desc_ids, n, NULL, 0, NULL, NULL, NULL, NULL);
	wj_rebatch_unit_tag = 0;
	wj_rebatch_table_calls = 0;
	return ok;
}

/*
 * PUT THIS WORKER BACK ON THE GROUP'S MODULE.
 *
 * Emitting a replacement for a batched member ends with a validating
 * mono_wasm_jit_instantiate_local of the STANDALONE module, which writes this worker's table at the
 * member's e/f pair -- over the group's entries. That is fine when the group is then re-framed, because
 * the re-frame reinstalls all of them. When the re-frame FAILS it is not: this worker alone runs
 * generation 2 at that slot while every other worker, and this entry's own depset, still describe
 * generation 1. Generation 2's direct calls may name f-slots nobody admitted here.
 *
 * Re-instantiating the group's existing module restores the coherent state. No admission is needed: this
 * closure was admitted when the group was installed and nothing about it has changed.
 */
static void
wj_reinstall_batch_local (int desc_id)
{
	extern int mono_wasm_jit_instantiate_batch_local (const int *e_slots, const int *f_slots, int n,
	                                                  const void *bytes, int len, char *errbuf, int errcap,
	                                                  double *out_ms, guint32 payload);
	WjRegEntry *re;
	WjBatchDesc *bd;
	char eb [512];
	double ms = 0;

	wj_reg_read_enter ();
	re = (desc_id > 0 && desc_id <= wj_reg_n) ? wj_reg_at (desc_id - 1) : NULL;
	bd = re ? re->batch : NULL;
	if (bd && bd->bytes && bd->len > 0) {
		eb [0] = 0;
		if (!mono_wasm_jit_instantiate_batch_local (bd->e, bd->f, bd->n, bd->bytes, bd->len,
		                                            eb, (int) sizeof (eb), &ms, bd->payload))
			printf ("WASM_JIT_REFRAME_UNDO_FAIL desc=%d members=%d : %s\n", desc_id, bd->n, eb);
	}
	wj_reg_read_leave ();
}

/* Re-frame the complete batch currently containing desc_id after one member's retained body changed.
 * Returns 0 for a standalone descriptor, 1 on a successful batch refresh, -1 for a transient failure, and -2 when the
 * re-frame is deferred to the group's next one (mono_wasm_jit_b4_step): ALLOW_DEFER 1 (an optional re-emission) within
 * MONO_WASM_JIT_REFRAME_MS of the group's framing, 2 (a behaviour-preserving required one, WJ_REEMIT_REQ_PRESERVING) for
 * MONO_WASM_JIT_REFRAME_REQ_MS from the first such request; 0 never defers.
 * The descriptor list is copied under the registry lock; framing/instantiation stays outside it. */
int
mono_wasm_jit_refresh_batch (int desc_id, void **out_bytes, int *out_len, int allow_defer)
{
	WjRegEntry *re;
	int *descs = NULL, n = 0, ok;

	/* re->batch is a retireable pointer and the loader lock does not protect it from reclamation --
	 * different lock, different question. The copy is taken under the reader bracket for that reason;
	 * `descs` is then ours and rebatch re-reads everything it needs from the registry itself. */
	wj_reg_read_enter ();
	mono_loader_lock ();
	re = (desc_id > 0 && desc_id <= wj_reg_n) ? wj_reg_at (desc_id - 1) : NULL;
	if (re && re->batch) {
		/* MONO_WASM_JIT_REFRAME_MS: a large group is re-framed at most once an interval, taking every deferred member */
		extern int mono_wasm_jit_reframe_ms, mono_wasm_jit_reframe_req_ms;
		extern gint64 mono_wasm_jit_reframe_req_n [3];
		WjBatchDesc *b = re->batch;
		gint64 now = mono_msec_ticks ();
		gboolean opt = allow_defer == 1 && mono_wasm_jit_reframe_ms > 0 && now - b->framed_ms < wj_reframe_hold (b);
		gboolean req = allow_defer == 2 && mono_wasm_jit_reframe_req_ms > 0;
		if ((opt || req) && b->n >= WJ_REFRAME_MIN && (b->reframe_due || wj_reframe_npend < WJ_REFRAME_PEND_MAX)) {
			if (!b->reframe_due) {
				b->reframe_due = 1;
				wj_reframe_pend [wj_reframe_npend++] = b;
			}
			if (req) {
				if (!b->req_ms) {
					b->req_ms = MAX (now, 1);
					mono_wasm_jit_reframe_req_n [1]++;   /* under the loader lock, like the queue */
				}
				mono_wasm_jit_reframe_req_n [0]++;
			}
			mono_wasm_jit_counters [WJC_IMG_REFRAME_DEFERRED]++;
			mono_loader_unlock ();
			wj_reg_read_leave ();
			return -2;
		}
		n = re->batch->n;
		descs = g_new (int, n);
		memcpy (descs, re->batch->desc, sizeof (int) * (gsize) n);
	}
	mono_loader_unlock ();
	wj_reg_read_leave ();
	if (!descs)
		return 0;
	{ gint64 t0 = mono_msec_ticks ();
	  ok = mono_wasm_jit_rebatch (descs, n, out_bytes, out_len);
	  if (n >= 32) {   /* M73: a re-frame of a large group, timed (ungated, rare) */
		static gint32 nrf;
		if (mono_atomic_inc_i32 (&nrf) <= 64)
			printf ("[wasm-jit slowinst] re-frame (member re-emitted) of %d members: %lld ms on thread 0x%x (ok %d)\n", n,
				(long long) (mono_msec_ticks () - t0), (unsigned) (gsize) mono_native_thread_id_get (), ok);
	  } }
	g_free (descs);
	if (ok)
		mono_wasm_jit_counters [WJC_REFRAME_OK]++;
	else
		wj_reinstall_batch_local (desc_id);
	return ok ? 1 : -1;
}

/* Refusal accounting for co-location. Stats-gated like every other WJC_* bump, so a clean timing run
 * pays nothing -- which means these numbers exist only in a `--stats` arm, and "the counter read 0" is
 * a statement about that arm and not about the run. */
#define WJ_CO_COUNT(c) do { if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (c); } while (0)

/*
 * Group a freshly published method with the direct callees it can still be grouped with.
 *
 * This is the trigger that gives co-location reach. It runs once per method, at publish, from information
 * the entry already holds, and it never revises a decision: a callee that already shares a module is
 * skipped, so each method joins at most one group and the partition is append-only. No planner, no
 * quiescence test, no candidate array, no global walk -- the properties that made the previous planner fire
 * once, on a trigger this workload never satisfies, and reach 14% of the tier.
 *
 * Deliberately NOT recursive: only the publishing method's OWN direct callees are considered. Following the
 * callees' callees would grow a group along whatever edge happened to publish first, which is a partition
 * decision that wants a profile behind it.
 *
 * Returns the number of members grouped (0 if nothing was).
 */
/* GLOBAL REPARTITION IS DELETED -- wj_repart_seed_order, wj_repartition_step, wj_repartition_decide,
 * wj_repartition_tick_locked, mono_wasm_jit_repartition_tick, their state, five knobs (REPARTITION,
 * _AUTO, _AGAIN, _MIN_GAIN, _BUDGET) and seven counters.
 *
 * The IDEA was right and stays on the record: the online, incremental co-location below is a greedy
 * first-come partition, and measured on the tier's own reloc call graph a wholesale seed-and-grow
 * partition reaches 83.6% of EXECUTED call weight internal at 16 members and 88.8% at 32 -- weighting
 * edges by execution makes it BETTER, not worse (85.5% / 89.7%), because the hubs that dominate the
 * static picture are cold. Seeding by OUT-DEGREE descending is what makes that work; seeding by
 * ascending descriptor id gives 0% internal, since callees hold lower ids than their callers by
 * construction and every group comes out a singleton.
 *
 * What closed it (R214) is not the partition quality but the DELIVERY: repeatedly re-framing a LIVE
 * tier is unsafe under the current admission model. It produced an out-of-bounds trap and then
 * `function signature mismatch` x4. It also required COLOCATE_DEPS=0 -- rebatch refuses an
 * already-batched member, so incremental co-location running alongside recreates the committed-
 * neighbour problem this existed to avoid -- and that combination wedged 2 of 2 attempts.
 *
 * The lead this becomes is per-CLASS grouping, which gets the partition without the re-framing: 47.7%
 * of executed intra-tier call edges are intra-class (reproduced to 0.25% across two captures), a
 * member cap of 16 keeps 98.8% of that weight, only ~315 classes carry any of it, and class membership
 * is INTRINSIC -- every method belongs to exactly one class, known at emit time, so the partition
 * conflict R195 identified ("a hot callee shared by five callers can co-locate with only one") does not
 * arise. Cap 8 buys 96.8% of the weight for 1.24 MB of cold siblings, 2.2% of the tier. Do that by
 * changing the co-location KEY, not by re-framing what is already live. */

int mono_wasm_jit_colocate_deps_now (int desc_id);
int
mono_wasm_jit_colocate_deps_now (int desc_id)
{
	extern int mono_wasm_jit_colocate_max, mono_wasm_jit_colocate_bytes;
	WjDepSet *rds;
	/* HEAP, not stack, and this is a bug fix rather than tidiness. `descs` only ever holds `cap` entries
	 * (COLOCATE_MAX, 16 by default), but a WJ_BATCH_MAX-sized automatic is 2 KB of C stack in a function
	 * that sits at the bottom of
	 *   maybe_compile -> force_compile -> ... -> compile_publish -> colocate_deps_now -> rebatch -> wj_assemble
	 * Adding 2 KB beside it (a staging array for the merge closure) overflowed that chain and presented
	 * as 8x `RuntimeError: memory access out of bounds` (R194). Enabling HEAL_WAIT (now deleted) length-
	 * ened the SAME chain by the re-emit frames and reproduced it at 12 faults with the array already
	 * removed -- so the remaining 2 KB is itself the margin. Size the allocation by `cap` and the
	 * footprint drops from
	 * 2048 bytes to 64. */
	int *descs = NULL;
	WjRegEntry *re;
	int n = 0, bytes = 0, i, j, cap;

	wj_stack_probe ();
	/* CO-LOCATION IS UNCONDITIONAL. This used to say "MONO_WASM_JIT_COLOCATE_DEPS ships 1"; R245 checked
	 * and there is no such getenv and no such variable anywhere in the tree, so the knob it names cannot
	 * be set and its off-arm cannot be run. Several results in MINECRAFT-FINDINGS rest on A/Bs against
	 * that arm; they were taken when it existed and are not reproducible now.
	 *
	 * The objection to batching was never module overhead -- 29.4 us + 15.4 ns/byte, so co-location
	 * REDUCES total instantiate cost -- it was that producing a batched member cost a full
	 * mono_wasm_force_compile; with relocatable bodies it costs a memcpy. */
	if (desc_id <= 0)
		return 0;
	{
		/* R338: under tier 2, no automatic co-location -- a re-framed group's old instance outlives any frame
		 * that never returns, and its module-local calls keep reaching the old member copies (R336/R337). */
		extern int mono_wasm_jit_t2, mono_wasm_jit_t2_colocate, mono_wasm_jit_s1;
		if (mono_wasm_jit_t2 && !mono_wasm_jit_t2_colocate && !(mono_wasm_jit_s1 & 4)) {
			mono_wasm_jit_counters [WJC_COLOCATE_T2_SKIP]++;   /* ungated */
			return 0;
		}
	}
	/* THE BRACKET, and it is not decoration: `rds` below is re->depset, it is dereferenced for the whole
	 * body of this function -- across wj_asm_reaches walking OTHER descriptors' depsets, across a rebatch,
	 * across wj_assemble and a JS WebAssembly.Module compile -- and a concurrent re-registration retires
	 * exactly that pointer. Every `return` from here on must pass through the leave below. */
	wj_reg_read_enter ();
	re = wj_reg_at (desc_id - 1);
	rds = re ? re->depset : NULL;
	/* Structural ineligibility -- no entry, no retained body, no slot pair -- is not a co-location
	 * REFUSAL and is deliberately outside TRY: there is nothing here that a planner could ever group.
	 * TRY starts once we have a framable descriptor, so that the refusal arms below sum to it. */
	if (!re || !re->body || re->e <= 0 || re->f <= 0) {
		wj_reg_read_leave ();
		return 0;
	}
	WJ_CO_COUNT (WJC_COLOCATE_TRY);
	if (re->batch) {
		WJ_CO_COUNT (WJC_COLOCATE_SELF_BATCHED);
		wj_reg_read_leave ();
		return 0;
	}
	if (re->colocate_refused) {
		WJ_CO_COUNT (WJC_COLOCATE_SELF_REFUSED);
		wj_reg_read_leave ();
		return 0;
	}
	if (!rds || rds->n <= 0) {
		WJ_CO_COUNT (WJC_COLOCATE_SELF_NO_DEPSET);
		wj_reg_read_leave ();
		return 0;
	}
	cap = mono_wasm_jit_colocate_max;
	if (cap > WJ_BATCH_MAX)
		cap = WJ_BATCH_MAX;
	if (cap < 2)
		cap = 2;
	descs = g_new0 (int, cap);
	descs [n++] = desc_id;
	bytes += re->len > 0 ? re->len : 0;

	for (i = 0; i < rds->n && n < cap; ++i) {
		int d = wj_desc_for_fslot (rds->slot [i]);
		WjRegEntry *dre = d > 0 ? wj_reg_at (d - 1) : NULL;
		gboolean excluded = FALSE;
		if (!dre || dre->e <= 0 || dre->f <= 0) {
			excluded = TRUE;   /* callee not registered here (AOT / main-module / not yet published) */
			WJ_CO_COUNT (WJC_COLOCATE_DEP_UNREG);
		} else if (!dre->body) {
			excluded = TRUE;   /* registered but its relocatable body was not retained */
			WJ_CO_COUNT (WJC_COLOCATE_DEP_NOBODY);
						} else if (dre->batch) {
							/*
							 * MERGE instead of drop. This was the append-only partition, and R192 measured it as the
							 * ONLY thing refusing callees -- 473 of 473, with the byte cap at 0 and the member cap
							 * firing once in 389 attempts. A hot callee shared by five callers co-located with exactly
							 * one of them, permanently.
							 *
							 * Absorb the callee's ENTIRE group into the request. Whole-group or not at all:
							 * mono_wasm_jit_rebatch refuses a partial absorption because that would be a SPLIT, and
							 * wj_batch_rollback can only restore an absorbed member if every sibling is present to be
							 * restored with it.
							 */
							WjBatchDesc *ob = dre->batch;
							extern int mono_wasm_jit_colocate_merge;
							int k, n_before = n, bytes_before = bytes, ok_all = mono_wasm_jit_colocate_merge;
							/*
							 * APPEND STRAIGHT INTO `descs` AND ROLL BACK `n` ON FAILURE -- do NOT stage the
							 * siblings in a second array. The first version of this used
							 * `int addl [WJ_BATCH_MAX]`, which is 2 KB of C stack on top of the 2 KB `descs`
							 * already here, in the chain force_island -> compile_publish -> colocate_deps_now ->
							 * rebatch -> wj_assemble. That overflowed the wasm C stack and presented as
							 * `RuntimeError: memory access out of bounds` x8 with this function on the stack --
							 * a Minecraft-only failure, because jbox2d's smaller tier never built groups deep
							 * enough to reach it (and it passed there, 567 members, checksum clean).
							 *
							 * Rolling `n` back is exactly equivalent and costs nothing: nothing downstream reads
							 * descs[n..] and the entries above n are simply not part of the request.
							 */
							for (k = 0; ok_all && k < ob->n; ++k) {
								int sd = ob->desc [k];
								WjRegEntry *sre = sd > 0 ? wj_reg_at (sd - 1) : NULL;
								int j2;
								/* Pre-check the cheap preconditions rebatch will re-check anyway: forming a
								 * request rebatch is certain to refuse costs an assemble pass for nothing. */
								if (!sre || !sre->body || sre->e <= 0 || sre->f <= 0 || sre->colocate_refused) {
									ok_all = 0; WJ_CO_COUNT (WJC_COLOCATE_MERGE_PRECOND); break;
								}
								for (j2 = 0; j2 < n; ++j2)
									if (descs [j2] == sd) break;
								if (j2 < n)
									continue;          /* already in the request (incl. ones just appended) */
								if (n >= cap) { ok_all = 0; WJ_CO_COUNT (WJC_COLOCATE_MERGE_CAP); break; }
								descs [n++] = sd;
								bytes += sre->len > 0 ? sre->len : 0;
							}
							if (ok_all && bytes > mono_wasm_jit_colocate_bytes)
								WJ_CO_COUNT (WJC_COLOCATE_MERGE_CAP);
							if (ok_all && bytes <= mono_wasm_jit_colocate_bytes) {
								WJ_CO_COUNT (WJC_COLOCATE_MERGED);
								/* The callee is now in the request as a member of its absorbed group, so no
								 * edge is left behind and the SCC guard below has nothing to protect. */
								continue;
							}
							n = n_before;
							bytes = bytes_before;
							excluded = TRUE;
							WJ_CO_COUNT (WJC_COLOCATE_DEP_BATCHED);
						} else if (dre->colocate_refused) {
			excluded = TRUE;   /* a previous group containing it was rolled back; once-only brake */
			WJ_CO_COUNT (WJC_COLOCATE_DEP_REFUSED);
		} else {
			for (j = 0; j < n; ++j)
				if (descs [j] == d)
					break;
			if (j < n)
				continue;   /* self, or the same callee reached twice: no edge to leave behind */
			if (bytes + (dre->len > 0 ? dre->len : 0) > mono_wasm_jit_colocate_bytes) {
				excluded = TRUE;
				WJ_CO_COUNT (WJC_COLOCATE_DEP_BYTE_CAP);
			}
		}
		if (excluded) {
			/* LEAVING THIS CALLEE OUT MAY STRAND A CYCLE ACROSS TWO MODULES. A cycle kept INSIDE one
			 * module has no edge to order and is fine -- which is the whole reason SCC co-location exists
			 * as a correctness mechanism.
			 *
			 * THE ORIGINAL PREMISE IS STALE (R245). "A cross-module cycle is the one thing admission
			 * cannot order -- an import inside it defers to WJ_ADMIT_DEFER_MAX and then fails permanently
			 * (R161)" was written when a generated module IMPORTED its callees and imports had to be bound,
			 * in order, at instantiation. R163 removed method imports entirely; wj_admit_install_only now
			 * states the consequence outright -- instantiation is SAFE IN ANY ORDER, and only "let A be
			 * CALLED before B is installed" is wrong. So the ordering hazard this guard was built for is
			 * gone.
			 *
			 * The guard is kept anyway, and honestly: the admission DFS still handles a cross-module cycle
			 * badly, because its state-1 cycle break INSTALLS a dependency without publishing its liveness,
			 * so a caller admitted through it finds the slot not live and refuses -- forever (R244). That is
			 * a fixable property of the DFS, not of module boundaries. When it is fixed, re-measure whether
			 * this refusal is still buying anything: WJC_COLOCATE_SCC_REFUSED is the counter to read.
			 *
			 * So if the callee we are about to drop can reach back to us, do not form the group at all.
			 * Refusing is strictly better than forming one that cannot be admitted: the members keep the
			 * standalone modules they already have, at exactly the cost of not co-locating them.
			 *
			 * wj_asm_reaches walks the same WjRegEntry.deps graph admission walks, so the two agree by
			 * construction, and it is conservative (TRUE on any doubt, and on exceeding WJ_REACH_MAX). */
			/* MONO_WASM_JIT_COLOCATE_SCC is CORRECTNESS, not performance: dropping a callee that can
			 * reach back to us strands a cycle ACROSS two modules. Refusing to form the group is strictly
			 * better; the members keep the standalone modules they already have. See the block above for
			 * why the ORIGINAL justification (import binding order, WJ_ADMIT_DEFER_MAX, R161) no longer
			 * applies, and what replaced it. NB: there is no MONO_WASM_JIT_COLOCATE_SCC getenv anywhere --
			 * it is unconditional, so the in-binary A/B this comment implies cannot be run. */
			if (d > 0 && wj_asm_reaches (d, re->f)) {
				if (G_UNLIKELY (mono_wasm_jit_stats))
					mono_wasm_jit_count (WJC_COLOCATE_SCC_REFUSED);
				g_free (descs);
				wj_reg_read_leave ();
				return 0;
			}
			continue;
		}
		descs [n++] = d;
		bytes += dre->len > 0 ? dre->len : 0;
	}
	/* The loop stops at `cap`, so a callee list longer than the cap is a MEMBER_CAP refusal even though
	 * a group did form. Counted once per call, not per dropped callee: what it answers is "is
	 * MONO_WASM_JIT_COLOCATE_MAX binding", and the per-callee volume would confuse that with reach. */
	if (n >= cap && i < rds->n)
		WJ_CO_COUNT (WJC_COLOCATE_MEMBER_CAP);
	/* R211's MULTI-HOP FRONTIER EXPANSION stood here, behind MONO_WASM_JIT_COLOCATE_HOPS, and it is
	 * DELETED as INERT AT EVERY VALUE. It grew the group past the seed's immediate callees by walking
	 * `body->f_body.relocs` breadth-first -- deliberately the relocations and not the depset, because
	 * the tight-dep republish is UNCONDITIONAL and empties a member's depset once its group is framed,
	 * which is why the first version measured 12 members added across a whole run.
	 *
	 * The offline result that motivated it is real and worth keeping: on the tier's own reloc call graph
	 * a seed-and-grow partition with a frontier reaches 79%% of call edges internal at 16 members and
	 * 84%% at 32, and weighting by EXECUTION makes it BETTER, not worse (85.5%% / 89.7%%) -- the hubs
	 * that dominate the static picture are cold, so by execution the graph is densely clustered, which
	 * is the shape a partition wants.
	 *
	 * What the online walk could not do is change the fact that co-location is a PARTITION (R195): a hot
	 * callee shared by five callers joins one group whatever the hop count, so more hops just reach
	 * further into an already-claimed graph. That is why every value measured the same. Per-class
	 * grouping is the version that gets a partition without needing a walk at all. */
	if (n < 2) {
		WJ_CO_COUNT (WJC_COLOCATE_SINGLETON);
		g_free (descs);
		wj_reg_read_leave ();
		return 0;
	}
	if (!mono_wasm_jit_rebatch (descs, n, NULL, NULL)) {
		WJ_CO_COUNT (WJC_COLOCATE_REBATCH_FAIL);
		g_free (descs);
		wj_reg_read_leave ();
		return 0;
	}
	if (G_UNLIKELY (mono_wasm_jit_stats)) {
		mono_wasm_jit_add (WJC_COLOCATED_MEMBERS, n);
		mono_wasm_jit_count (WJC_COLOCATE_FORMED);
	}
	g_free (descs);
	wj_reg_read_leave ();
	return n;
}

/* --- plan B4: the hot-set partition (R442 dry run, R443 apply) -------------------------------------------------
 *
 * Every live registry entry whose body carries recorded edges (tier 2 under MONO_WASM_JIT_B4) contributes its direct
 * calls to registered callees, each weighted by the call site's tier-1 S2 count (or, for a site tier 1 never counted --
 * one inside a tier-2 inlinee -- the root's own tier-1 entry count). Agglomerative merging in descending weight
 * (union-find) under MONO_WASM_JIT_B4_MAX members and MONO_WASM_JIT_B4_BYTES bytes per group: R380's offline algorithm,
 * which kept 82.6% of the exact executed JIT->JIT weight internal at 16 members. B4=1 prints the partition at every
 * stats dump; B4=2 also frames it (mono_wasm_jit_b4_step), one group per re-emit drainer visit. */
typedef struct { gint32 a, b; guint32 w; guint8 est; } WjB4Edge;
typedef struct { gint32 *desc; gint32 n; } WjB4Group;
/* The duplication census (plan B4 step 5): edge weight from a grouped caller into a callee OUTSIDE its group, by the
 * callee's own f-body size -- <= 500 B (V8's wasm_inlining_max_size, flags/flag-definitions.h:2221, so a copy in the
 * caller's module is inlinable), <= 2 KB, larger -- and what one copy per (group, callee) pair would cost. Weight from
 * callers in no group is counted apart: a copy has no module to go into there. Dry run only. */
typedef struct {
	guint64 w [3], wsolo; gint32 pairs [3]; gint64 bytes [3];
	/* R451: edges out of downgrade-recompile bodies (MONO_WASM_JIT_B4_DOWN): kept inside the caller's planned group,
	 * into a callee already framed in another group (fresh-only framing cannot take it), or into a free one */
	gint32 down_bodies, down_grouped; guint64 down_w, down_in, down_framed;
} WjB4Dup;

static int
wj_b4_u64cmp (gconstpointer x, gconstpointer y)
{
	guint64 a = *(const guint64 *) x, b = *(const guint64 *) y;
	return a < b ? -1 : a > b ? 1 : 0;
}

static int
wj_b4_fbytes (gint32 desc)
{
	WjRegEntry *re = wj_reg_at (desc - 1);
	WjBody *rb = wj_entry_body (re);
	return rb ? (int) rb->f_body.len : 0;
}

static int
wj_b4_cmp (gconstpointer x, gconstpointer y)
{
	guint32 a = ((const WjB4Edge *) x)->w, b = ((const WjB4Edge *) y)->w;
	return a < b ? 1 : a > b ? -1 : 0;
}

static int
wj_b4_paircmp (gconstpointer x, gconstpointer y)
{
	const WjB4Edge *p = (const WjB4Edge *) x, *q = (const WjB4Edge *) y;
	return p->a != q->a ? (p->a < q->a ? -1 : 1) : p->b != q->b ? (p->b < q->b ? -1 : 1) : 0;
}

static gint32
wj_b4_find (gint32 *par, gint32 x)
{
	while (par [x] != x) {
		par [x] = par [par [x]];
		x = par [x];
	}
	return x;
}

extern volatile gint32 mono_wasm_jit_b4_bodies;   /* mini-wasm.c; bumped as each edge-carrying body is stored */
extern volatile gint32 mono_wasm_jit_b4_samples;  /* mini-wasm.c; tier-2-body safepoint samples, the planner's clock */
extern gint32 mono_wasm_jit_im_body_samples (gpointer im);   /* interp.c */
static gint32 wj_b4_planned_at, wj_b4_samples_at;
/* Each descriptor's tier-2-body sample count at the previous plan (R446): a plan ranks groups by what their members ran
 * SINCE then, so the budget goes to what is hot now -- at plateau, the tick -- not to what was hot at boot. */
#define WJ_B4_SNAP_MAX (1 << 17)
static gint32 *volatile wj_b4_snap;   /* WJ_B4_SNAP_MAX entries, allocated once and never freed or resized: the dump
                                       * thread's dry run reads it while the drainer writes it */
static WjB4Group *wj_b4_pend;   /* the current plan's groups, framed one per visit; drainer-owned */
static int wj_b4_npend, wj_b4_ipend;
/* MONO_WASM_JIT_B4_QUIET's window: the planner clock and the tier's size at its start, and the last verdict (TRUE
 * until the first window closes: nothing is known yet). */
static gint32 wj_b4_q_samples, wj_b4_q_bodies, wj_b4_q_windows, wj_b4_q_reg;
static gboolean wj_b4_noisy = TRUE;
#define WJ_B4_QUIET_FLOOR 8
/* MONO_WASM_JIT_CONSOL (plan v3): 0 = holding B4 until the tier settles, 1 = the consolidation plan is being framed (with
 * the CONSOL caps swapped into B4_MAX / B4_BYTES, restored in 2), 2 = consolidated. Drainer-only state, like the quiet
 * gate's. */
static int wj_consol_phase;
static gboolean wj_consol_ok, wj_consol_by_deadline;   /* settled / settled because CONSOL_DEADLINE_S passed */
static gint32 wj_consol_s0, wj_consol_b0, wj_consol_r0, wj_consol_nwin;
static int wj_consol_saved_max, wj_consol_saved_bytes;
static gint64 wj_consol_at_ms;
#define WJ_CONSOL_RING 128   /* > the knob's CONSOL_WINDOWS maximum (100) */
static gint32 wj_consol_ring_b [WJ_CONSOL_RING], wj_consol_ring_r [WJ_CONSOL_RING];   /* bodies / registry at each window's start */
/* The settle window: MONO_WASM_JIT_CONSOL_WIN samples, or 250 on a tier smaller than MONO_WASM_JIT_B4_QUIET_SMALL bodies, as the
 * quiet gate's small-tier rule (a kernel's whole run is a few windows of the large size; jbox2d frames its groups this way),
 * and only while the registry is below MONO_WASM_JIT_CONSOL_SMALL_REG: a big program's boot has a small tier too (M92). */
static gint32
wj_consol_win (void)
{
	extern int mono_wasm_jit_consol_win, mono_wasm_jit_b4_quiet_small, mono_wasm_jit_consol_small_reg;
	return mono_wasm_jit_b4_quiet_small > 0 && mono_wasm_jit_b4_bodies < mono_wasm_jit_b4_quiet_small &&
	       (mono_wasm_jit_consol_small_reg <= 0 || (gint32) wj_reg_n < mono_wasm_jit_consol_small_reg) ? 250 : mono_wasm_jit_consol_win;
}
/* Has the tier settled? Windows of MONO_WASM_JIT_CONSOL_WIN tier-2-body samples (executed work, not wall time). Settled when,
 * over the last CONSOL_WINDOWS windows TOGETHER, the edge-carrying tier grew by at most CONSOL_WINDOWS x CONSOL percent (or
 * x WJ_B4_QUIET_FLOOR bodies) and the registry by at most CONSOL_WINDOWS x 0.5% (or x 32: lazy pool slots and IKVM's dynamic
 * methods keep it creeping), after CONSOL_MIN_SAMPLES samples in all (a boot lull holds still for a while, M38). A small tier's
 * short windows skip that floor and settle on one window. Or at CONSOL_DEADLINE_S. */
static gboolean
wj_consol_settled (void)
{
	extern int mono_wasm_jit_consol, mono_wasm_jit_consol_windows, mono_wasm_jit_consol_win, mono_wasm_jit_consol_min_samples;
	extern int mono_wasm_jit_consol_deadline_s, mono_wasm_jit_stats;
	extern gint64 mono_wasm_jit_start_ms;
	gint32 s, bd, rg;
	gint64 el;
	if (wj_consol_ok)
		return TRUE;
	s = mono_wasm_jit_b4_samples; bd = mono_wasm_jit_b4_bodies; rg = (gint32) wj_reg_n;
	el = mono_msec_ticks () - mono_wasm_jit_start_ms;
	if (mono_wasm_jit_consol_deadline_s > 0 && el >= (gint64) mono_wasm_jit_consol_deadline_s * 1000) {
		wj_consol_ok = TRUE;
		wj_consol_by_deadline = TRUE;
	} else if (s - wj_consol_s0 >= wj_consol_win ()) {
		/* AGGREGATE over the last K = CONSOL_WINDOWS windows (M72): the tier's late growth is bursty -- quiet and growing windows
		 * alternate -- so K quiet windows IN A ROW settled mctick at +181 s, and K = 1 fired on one early dip (+82 s) that left
		 * the bodies compiled after it ungrouped. The growth since K windows ago against K times the per-window bar smooths a
		 * burst without firing on a single lull. */
		/* A small tier (short windows) settles on ONE window, as before the aggregate: its growth is not bursty, and its whole run
		 * is a few windows -- the 3-window aggregate moved jbox2d's plan from 1.1 s before its timing window to 0.9 s into it,
		 * +5% a step (goal batch 17, M73). */
		int k = wj_consol_win () == 250 ? 1 : MIN (mono_wasm_jit_consol_windows, WJ_CONSOL_RING), kb, nk;
		gboolean quiet;
		wj_consol_ring_b [wj_consol_nwin % WJ_CONSOL_RING] = wj_consol_b0;
		wj_consol_ring_r [wj_consol_nwin % WJ_CONSOL_RING] = wj_consol_r0;
		wj_consol_nwin++;
		nk = MIN (k, wj_consol_nwin);
		kb = (wj_consol_nwin - nk) % WJ_CONSOL_RING;
		quiet = nk == k &&
		        (bd - wj_consol_ring_b [kb] <= WJ_B4_QUIET_FLOOR * k ||
		         (gint64) (bd - wj_consol_ring_b [kb]) * 100 <= (gint64) mono_wasm_jit_consol * k * MAX (wj_consol_ring_b [kb], 1)) &&
		        rg - wj_consol_ring_r [kb] <= k * MAX (32, wj_consol_ring_r [kb] / 200);
		if (G_UNLIKELY (mono_wasm_jit_stats))
			printf ("[wasm-jit consol] +%.1fs window %d: bodies %d -> %d (%d windows ago %d), registry %d -> %d (%d) over %d samples: %s\n",
				(double) el / 1000.0, wj_consol_nwin - 1, wj_consol_b0, bd, nk, wj_consol_ring_b [kb], wj_consol_r0, rg,
				wj_consol_ring_r [kb], s - wj_consol_s0, quiet ? "settled" : "growing");
		wj_consol_s0 = s; wj_consol_b0 = bd; wj_consol_r0 = rg;
		if (quiet && (s >= mono_wasm_jit_consol_min_samples || wj_consol_win () == 250))
			wj_consol_ok = TRUE;
	}
	if (wj_consol_ok)
		wj_consol_at_ms = el;
	return wj_consol_ok;
}

/* MONO_WASM_JIT_B4_DELAY: nothing is planned or framed until that many seconds after the JIT came up.
 * MONO_WASM_JIT_B4_QUIET: nor while the tier is still growing. */
static gboolean
wj_b4_delayed (void)
{
	extern int mono_wasm_jit_b4_delay;
	extern gint64 mono_wasm_jit_start_ms;
	extern int mono_wasm_jit_b4_quiet, mono_wasm_jit_b4_quiet_win, mono_wasm_jit_b4_quiet_small;
	extern int mono_wasm_jit_stats;
	extern int mono_wasm_jit_consol;
	if (mono_wasm_jit_consol > 0 && wj_consol_phase < 2)
		/* MONO_WASM_JIT_CONSOL: hold every plan until the tier settles; then frame the consolidation plan whatever the
		 * quiet gate says (the settle test is the gate for it) */
		return wj_consol_phase == 0 ? !wj_consol_settled () : FALSE;
	if (mono_wasm_jit_b4_delay > 0 && mono_msec_ticks () - mono_wasm_jit_start_ms < (gint64) mono_wasm_jit_b4_delay * 1000)
		return TRUE;
	if (mono_wasm_jit_b4_quiet > 0) {
		/* MONO_WASM_JIT_B4_QUIET. Drainer-only state; the dump thread's read of wj_b4_noisy is a census's. One
		 * verdict a window: the tier's growth over the window against its size at the window's start. */
		gint32 s = mono_wasm_jit_b4_samples, bd = mono_wasm_jit_b4_bodies;
		/* The window is as long as everything before it, between 1000 samples and QUIET_WIN: early on the verdict
		 * is "the work done so far doubled and the tier barely grew", which a 20 s kernel reaches and a boot does not;
		 * later it is a rate. */
		gint32 win = MIN (mono_wasm_jit_b4_quiet_win, MAX (1000, wj_b4_q_samples));
		/* MONO_WASM_JIT_B4_QUIET_SMALL: a small tier gets short windows, so a short workload sees a second one */
		if (mono_wasm_jit_b4_quiet_small > 0 && bd < mono_wasm_jit_b4_quiet_small)
			win = 250;
		if (s - wj_b4_q_samples >= win) {
			/* A window that added at most WJ_B4_QUIET_FLOOR bodies is quiet whatever the percentage: on a small
			 * tier one late compile is several percent (jbox2d: 52 -> 55 bodies read GROWING, the run ended before
			 * the next window and nothing was framed; a 26.2 boot's early windows add 19 and more). */
			gboolean noisy = bd - wj_b4_q_bodies > WJ_B4_QUIET_FLOOR &&
				(gint64) (bd - wj_b4_q_bodies) * 100 > (gint64) mono_wasm_jit_b4_quiet * MAX (wj_b4_q_bodies, 1);
			/* A small tier's short window must also see the whole JIT quiet: a 26.2 boot has lulls in which its few
			 * tier-2 bodies hold still (49 -> 56 over 250 samples) while it registers thousands of methods, and planning
			 * there framed 19 groups of boot code (findings M38); a settled kernel registers nothing new. */
			gint32 reg0 = wj_b4_q_reg;
			if (win == 250 && wj_reg_n - reg0 > 2 * WJ_B4_QUIET_FLOOR)
				noisy = TRUE;
			wj_b4_q_reg = wj_reg_n;
			if (G_UNLIKELY (mono_wasm_jit_stats) && (noisy != wj_b4_noisy || wj_b4_q_windows < 4 || (wj_b4_q_windows & 7) == 0))
				printf ("[wasm-jit b4 quiet] +%.1fs window %d: bodies %d -> %d, registry %d -> %d over %d samples (window of %d%s): %s (framed %lld)\n",
					(double) (mono_msec_ticks () - mono_wasm_jit_start_ms) / 1000.0, wj_b4_q_windows, wj_b4_q_bodies, bd,
					reg0, (int) wj_reg_n, s - wj_b4_q_samples, win, win == 250 && mono_wasm_jit_b4_quiet_small > 0 ? ", small tier" : "",
					noisy ? "GROWING, B4 holds" : "quiet", (long long) mono_wasm_jit_counters [WJC_B4_FRAMED]);
			wj_b4_noisy = noisy; wj_b4_q_samples = s; wj_b4_q_bodies = bd; wj_b4_q_windows++;
		}
		return wj_b4_noisy;
	}
	return FALSE;
}
/* Read without synchronisation on every drainer early-out: is there planning or framing to do? */
gint32 mono_wasm_jit_b4_due (void);
static gboolean
wj_b4_grown (void)
{
	extern int mono_wasm_jit_b4_groups;
	gint32 grow = MAX (32, wj_b4_planned_at / 4);   /* re-plan once the edge-carrying tier grew by 32 or 25% */
	extern int mono_wasm_jit_b4_plan_samples;
	if (mono_wasm_jit_counters [WJC_B4_FRAMED] >= mono_wasm_jit_b4_groups)
		return FALSE;
	if (wj_b4_delayed ())
		return FALSE;
	return mono_wasm_jit_b4_bodies - wj_b4_planned_at >= grow ||
		(mono_wasm_jit_b4_plan_samples > 0 && mono_wasm_jit_b4_samples - wj_b4_samples_at >= mono_wasm_jit_b4_plan_samples);
}

/* The part of mono_wasm_jit_b4_due that only time can make true. ONE VISIT IN 64 PER THREAD READS THE CLOCK, as in interp.c's
 * wj_reemit_flush: every thread asks this at every interpreted call and IC miss, and the clock is performance.now () through
 * JS. A positive answer stays until b4_step has acted on it, so the drainer's own re-checks after a visitor's see it. */
static gboolean
wj_due_by_clock (void)
{
	extern int mono_wasm_jit_consol, mono_wasm_jit_consol_deadline_s;
	extern gint64 mono_wasm_jit_start_ms;
	gboolean deadline = mono_wasm_jit_consol > 0 && wj_consol_phase == 0 && !wj_consol_ok && mono_wasm_jit_consol_deadline_s > 0;
	if (wj_due_seen)
		return TRUE;
	if ((!deadline && wj_reframe_npend <= 0) || (++wj_due_visits & 63))
		return FALSE;
	if ((deadline && mono_msec_ticks () - mono_wasm_jit_start_ms >= (gint64) mono_wasm_jit_consol_deadline_s * 1000) || wj_reframe_due ()) {
		wj_due_seen = 1;
		return TRUE;
	}
	return FALSE;
}

gint32
mono_wasm_jit_b4_due (void)
{
	extern int mono_wasm_jit_b4_final;
	extern int mono_wasm_jit_consol;
	/* MONO_WASM_JIT_CONSOL, holding: every thread calls this before the drainer's CAS, so it must not advance the settle
	 * windows (wj_b4_grown -> wj_b4_delayed would). Read-only: due when a window has closed or the deadline passed; the
	 * drainer evaluates it in b4_step. */
	if (mono_wasm_jit_consol > 0 && wj_consol_phase == 0)
		return wj_consol_ok || mono_wasm_jit_b4_samples - wj_consol_s0 >= wj_consol_win () || wj_due_by_clock ();
	/* a consumed consolidation plan still owes b4_step its bookkeeping (restore the caps, end plans) */
	return wj_b4_ipend < wj_b4_npend || wj_consol_phase == 1 || (!mono_wasm_jit_b4_final && wj_b4_grown ()) || wj_due_by_clock ();
}

/* A member's own bytes. NOT re->len: batch_bind sets that to the whole GROUP module's length, so once a member is framed
 * it would read as the group's size and the byte bound would refuse every later merge (R443). */
static int
wj_b4_size (WjRegEntry *re)
{
	WjBody *rb = wj_entry_body (re);
	return rb ? (int) (rb->f_body.len + rb->e_body.len) : 0;
}

/* The partition over the live registry. Caller holds the registry read bracket. Returns the groups (>= 2 members,
 * heaviest internal weight first) and fills the census. */
/* A descriptor's tier-2-body samples since the previous plan; with `take`, also advance its snapshot. */
static gint32
wj_b4_hot (int desc, gboolean take)
{
	extern int mono_wasm_jit_method_known_dead (MonoMethod *method, int site);
	WjRegEntry *re = wj_reg_at (desc - 1);
	gint32 now = 0, d;
	/* R476: a registry entry outlives its method -- IKVM's DynamicMethods are collected, and their InterpMethods freed
	 * with them -- and this read DEREFERENCES logical_imethod (interp_imethod_current), which twice trapped the planner
	 * at boot (memory access out of bounds in mono_wasm_jit_im_body_samples). The freed-method set is a pointer lookup
	 * that never dereferences; a dead entry has no heat. */
	if (re && re->logical_imethod) {
		/* R479: and the InterpMethod by its own pointer -- a new method at a freed one's address revives the method
		 * key while logical_imethod still names the freed InterpMethod (w10/diag-a trapped here past the R476 test). */
		if (mono_wasm_jit_method_known_dead (re->logical_method, -1) ||
		    mono_wasm_jit_method_known_dead (re->body_method, -1) ||
		    mono_wasm_jit_method_known_dead ((MonoMethod *) re->logical_imethod, -1))
			mono_wasm_jit_counters [WJC_B4_DEAD_SKIP]++;
		else
			now = mono_wasm_jit_im_body_samples (re->logical_imethod);
	}
	gint32 *snap = wj_b4_snap;
	if (!snap) {
		if (!take)
			return now > 0 ? now : 0;   /* the dry run before any plan: everything since the start */
		snap = g_new0 (gint32, WJ_B4_SNAP_MAX);   /* only the single drainer takes, so only it allocates */
		mono_memory_barrier ();
		wj_b4_snap = snap;
	}
	if (desc >= WJ_B4_SNAP_MAX)
		return 0;
	d = now - snap [desc];
	if (take)
		snap [desc] = now;
	return d > 0 ? d : 0;
}

static WjB4Group *wj_b4_hot_partition (int *out_ngroups, int *out_ndesc, int *out_nedges, int *out_nest, guint64 *out_total,
                                       guint64 *out_inside, gboolean take, guint64 **out_hot, WjB4Dup *dup);

/* MONO_WASM_JIT_B4_PACK's candidates: a set's root and its heat, hottest first */
typedef struct { gint32 root; guint64 w; } WjB4PackCand;
static int
wj_b4_pack_cmp (gconstpointer x, gconstpointer y)
{
	guint64 a = ((const WjB4PackCand *) x)->w, b = ((const WjB4PackCand *) y)->w;
	return a < b ? 1 : a > b ? -1 : 0;
}

static WjB4Group *
wj_b4_partition (int *out_ngroups, int *out_ndesc, int *out_nedges, int *out_nest, guint64 *out_total, guint64 *out_inside,
                 gboolean take, guint64 **out_hot, WjB4Dup *dup)
{
	extern int mono_wasm_jit_b4_max, mono_wasm_jit_b4_bytes, mono_wasm_jit_b4_anchor, mono_wasm_jit_b4_hot;
	extern int mono_wasm_jit_b4_seed, mono_wasm_jit_b4_merge;
	GArray *edges;
	guint8 *fz;
	if (mono_wasm_jit_b4_hot > 0)
		return wj_b4_hot_partition (out_ngroups, out_ndesc, out_nedges, out_nest, out_total, out_inside, take, out_hot, dup);
	edges = g_array_new (FALSE, FALSE, sizeof (WjB4Edge));
	gint32 *par, *sz, *by, *slot, *mx;
	guint64 total = 0, inside = 0, *gw;
	int n, i, k, cap, ndesc = 0, nest = 0, ngroups = 0;
	WjB4Group *groups;

	cap = mono_wasm_jit_b4_max < 2 ? 2 : MIN (mono_wasm_jit_b4_max, WJ_BATCH_MAX);
	n = wj_reg_n;
	for (i = 0; i < n; ++i) {
		WjRegEntry *re = wj_reg_at (i);
		WjBody *rb = wj_entry_body (re);
		if (!rb || !rb->nedges || re->e <= 0 || re->f <= 0 || wj_desc_for_fslot (re->f) != i + 1)
			continue;
		ndesc++;
		for (k = 0; k < (int) rb->nedges; ++k) {
			WjEdge *ed = &rb->edges [k];
			int d = wj_desc_for_fslot (ed->fslot);
			WjRegEntry *dre = (d > 0 && d <= n) ? wj_reg_at (d - 1) : NULL;
			WjB4Edge e;
			guint32 w = wj_edge_weight (ed);
			if (!dre || !dre->body || d == i + 1 || w == 0 || dre->f != ed->fslot)
				continue;
			e.a = i + 1; e.b = d; e.w = w; e.est = ed->est ? 1 : 0;
			g_array_append_val (edges, e);
			total += e.w;
			nest += e.est;
		}
	}
	if (mono_wasm_jit_b4_exact && edges->len > 1) {
		/* one edge a pair: a caller's several sites on one callee merge at their summed count, so the pair is ranked
		 * by what it ran rather than by its heaviest site */
		guint j = 0, q;
		qsort (edges->data, edges->len, sizeof (WjB4Edge), wj_b4_paircmp);
		for (q = 1; q < edges->len; ++q) {
			WjB4Edge *pe = &g_array_index (edges, WjB4Edge, j), *ce = &g_array_index (edges, WjB4Edge, q);
			if (pe->a == ce->a && pe->b == ce->b) {
				guint64 sum = (guint64) pe->w + ce->w;
				pe->w = sum > 0xffffffffu ? 0xffffffffu : (guint32) sum;
			} else {
				g_array_index (edges, WjB4Edge, ++j) = *ce;
			}
		}
		g_array_set_size (edges, j + 1);
	}
	qsort (edges->data, edges->len, sizeof (WjB4Edge), wj_b4_cmp);
	par = g_new (gint32, n + 1); sz = g_new (gint32, n + 1); by = g_new (gint32, n + 1); gw = g_new0 (guint64, n + 1);
	mx = g_new (gint32, n + 1);
	for (i = 0; i <= n; ++i) {
		WjRegEntry *re = i > 0 ? wj_reg_at (i - 1) : NULL;
		par [i] = i; sz [i] = 1; by [i] = mx [i] = wj_b4_size (re);
	}
	/* MONO_WASM_JIT_B4_SEED bit 1: start from what is framed. Each framed group is one set, FROZEN, and nothing merges
	 * into a frozen set -- the framing step would drop its framed members anyway (fresh groups only, R445), so a plan
	 * that pairs a fresh callee with a framed caller spends that callee on a group that cannot form. With B4_MERGE a
	 * frozen set could be absorbed, so the seed is off there. */
	fz = g_new0 (guint8, n + 1);
	if ((mono_wasm_jit_b4_seed & 1) && !mono_wasm_jit_b4_merge) {
		for (i = 1; i <= n; ++i) {
			WjRegEntry *re = wj_reg_at (i - 1);
			WjBatchDesc *bt = re ? re->batch : NULL;
			gint32 r0, ri, d0;
			if (!bt || bt->n < 1 || bt->unit)
				continue;   /* a T1_UNIT unit is provisional: its members are free singletons to the plan */
			d0 = bt->desc [0];
			if (d0 < 1 || d0 > n)
				continue;
			r0 = wj_b4_find (par, d0); ri = wj_b4_find (par, i);
			if (r0 != ri) {
				par [ri] = r0; sz [r0] += sz [ri]; by [r0] += by [ri]; mx [r0] = MAX (mx [r0], mx [ri]);
			}
			fz [r0] = 1;
		}
		for (i = 1; i <= n; ++i)
			if (fz [i] && par [i] != i)
				fz [wj_b4_find (par, i)] = 1;
	}
	for (k = 0; k < (int) edges->len; ++k) {
		WjB4Edge *e = &g_array_index (edges, WjB4Edge, k);
		gint32 ra = wj_b4_find (par, e->a), rb = wj_b4_find (par, e->b), m;
		if (ra == rb || sz [ra] + sz [rb] > cap || fz [ra] || fz [rb])
			continue;
		/* R448: the byte bound excludes the group's largest member, its ANCHOR, which is bounded on its own: a tick giant
		 * (Entity.move and friends stay at tier 1) groups with its small hot callees */
		m = MAX (mx [ra], mx [rb]);
		if (m > mono_wasm_jit_b4_anchor || by [ra] + by [rb] - m > mono_wasm_jit_b4_bytes)
			continue;
		if (sz [ra] < sz [rb]) { gint32 t = ra; ra = rb; rb = t; }
		par [rb] = ra; sz [ra] += sz [rb]; by [ra] += by [rb]; mx [ra] = m;
	}
	/* MONO_WASM_JIT_B4_PACK (mini-wasm.c): the consolidation plan packs its hot sets into as few groups as the caps allow.
	 * A set's heat is read without taking (the group heat below takes); a set over the anchor bound or frozen is left. A
	 * packed group may hold no internal edge, so pk [] stands in for gw [] when groups are chosen. */
	guint8 *pk = NULL;
	{
		extern int mono_wasm_jit_b4_pack, mono_wasm_jit_consol;
		if (mono_wasm_jit_b4_pack && mono_wasm_jit_consol > 0 && wj_consol_phase == 0) {
			guint64 *rh = g_new0 (guint64, n + 1);
			WjB4PackCand *pc = g_new (WjB4PackCand, n + 1);
			gint32 *bins = g_new (gint32, n + 1);
			int npc = 0, nb = 0, nlone = 0, npacked = 0;
			pk = g_new0 (guint8, n + 1);
			for (i = 1; i <= n; ++i) {
				WjRegEntry *re = wj_reg_at (i - 1);
				gint32 h;
				if (!re || !re->body || re->e <= 0 || re->f <= 0 || wj_desc_for_fslot (re->f) != i)
					continue;
				h = wj_b4_hot (i, FALSE);
				if (h > 0)
					rh [wj_b4_find (par, i)] += (guint64) h;
			}
			for (i = 1; i <= n; ++i)
				if (par [i] == i && rh [i] && !fz [i] && mx [i] <= mono_wasm_jit_b4_anchor) {
					pc [npc].root = i; pc [npc].w = rh [i]; npc++;
				}
			qsort (pc, npc, sizeof (WjB4PackCand), wj_b4_pack_cmp);
			for (k = 0; k < npc; ++k) {
				gint32 r = pc [k].root, j;
				if (sz [r] == 1)
					nlone++;
				for (j = 0; j < nb; ++j) {
					gint32 b = bins [j], m = MAX (mx [b], mx [r]);
					if (sz [b] + sz [r] <= cap && by [b] + by [r] - m <= mono_wasm_jit_b4_bytes) {
						par [r] = b; sz [b] += sz [r]; by [b] += by [r]; mx [b] = m; pk [b] = 1; npacked++;
						break;
					}
				}
				if (j == nb)
					bins [nb++] = r;
			}
			printf ("[wasm-jit consol] B4_PACK packed %d hot sets (%d of them lone bodies) into %d groups (cap %d / %d)\n",
				npc, nlone, nb, cap, mono_wasm_jit_b4_bytes);
			g_free (rh); g_free (pc); g_free (bins);
		}
	}
	for (k = 0; k < (int) edges->len; ++k) {
		WjB4Edge *e = &g_array_index (edges, WjB4Edge, k);
		gint32 ra = wj_b4_find (par, e->a);
		if (ra == wj_b4_find (par, e->b)) { inside += e->w; gw [ra] += e->w; }
	}
	if (dup) {
		GArray *pairs = g_array_new (FALSE, FALSE, sizeof (guint64));
		memset (dup, 0, sizeof (*dup));
		for (k = 0; k < (int) edges->len; ++k) {
			WjB4Edge *e = &g_array_index (edges, WjB4Edge, k);
			gint32 ra = wj_b4_find (par, e->a), fb;
			guint64 key;
			WjBody *ab = wj_entry_body (wj_reg_at (e->a - 1));
			if (ab && ab->t1down) {
				WjRegEntry *bre = wj_reg_at (e->b - 1);
				dup->down_w += e->w;
				if (ra == wj_b4_find (par, e->b) && sz [ra] >= 2)
					dup->down_in += e->w;
				else if (bre && bre->batch)
					dup->down_framed += e->w;
			}
			if (ra == wj_b4_find (par, e->b))
				continue;
			if (sz [ra] < 2) { dup->wsolo += e->w; continue; }
			fb = wj_b4_fbytes (e->b);
			dup->w [fb <= 500 ? 0 : fb <= 2048 ? 1 : 2] += e->w;
			key = ((guint64) (guint32) ra << 32) | (guint32) e->b;
			g_array_append_val (pairs, key);
		}
		qsort (pairs->data, pairs->len, sizeof (guint64), wj_b4_u64cmp);
		for (k = 0; k < (int) pairs->len; ++k) {
			guint64 key = g_array_index (pairs, guint64, k);
			int fb, bk;
			if (k > 0 && g_array_index (pairs, guint64, k - 1) == key)
				continue;
			fb = wj_b4_fbytes ((gint32) (guint32) key);
			bk = fb <= 500 ? 0 : fb <= 2048 ? 1 : 2;
			dup->pairs [bk]++; dup->bytes [bk] += fb;
		}
		g_array_free (pairs, TRUE);
		for (i = 1; i <= n; ++i) {
			WjBody *rb = wj_entry_body (wj_reg_at (i - 1));
			if (rb && rb->t1down && rb->nedges) {
				dup->down_bodies++;
				if (sz [wj_b4_find (par, i)] >= 2)
					dup->down_grouped++;
			}
		}
	}
	/* Each group's HEAT: its members' tier-2-body samples since the previous plan (R446). Groups are ordered by heat (a
	 * group nobody ran since then has none and is not listed), the internal weight only breaking ties. */
	{
		guint64 *heat = g_new0 (guint64, n + 1);
		for (i = 1; i <= n; ++i) {
			gint32 r = wj_b4_find (par, i);
			if (sz [r] >= 2)
				heat [r] += (guint64) wj_b4_hot (i, take);
			else if (take)
				(void) wj_b4_hot (i, TRUE);
		}
		slot = g_new (gint32, n + 1);
		for (i = 0; i <= n; ++i) slot [i] = -1;
		for (i = 1; i <= n; ++i)
			if (par [i] == i && sz [i] >= 2 && (gw [i] || (pk && pk [i])) && heat [i] && !fz [i])
				ngroups++;
		groups = g_new0 (WjB4Group, ngroups ? ngroups : 1);
		*out_hot = g_new0 (guint64, ngroups ? ngroups : 1);
		for (k = 0; k < ngroups; ++k) {
			gint32 best = -1;
			for (i = 1; i <= n; ++i)
				if (par [i] == i && sz [i] >= 2 && (gw [i] || (pk && pk [i])) && heat [i] && !fz [i] && slot [i] < 0 &&
				    (best < 0 || heat [i] > heat [best] || (heat [i] == heat [best] && gw [i] > gw [best])))
					best = i;
			slot [best] = k;
			groups [k].desc = g_new (gint32, sz [best]);
			(*out_hot) [k] = heat [best];
		}
		g_free (heat);
	}
	for (i = 1; i <= n; ++i) {
		gint32 r = wj_b4_find (par, i);
		if (slot [r] >= 0)
			groups [slot [r]].desc [groups [slot [r]].n++] = i;
	}
	*out_ngroups = ngroups; *out_ndesc = ndesc; *out_nedges = (int) edges->len; *out_nest = nest;
	*out_total = total; *out_inside = inside;
	g_free (par); g_free (sz); g_free (by); g_free (gw); g_free (slot); g_free (mx); g_free (fz); g_free (pk);
	g_array_free (edges, TRUE);
	return groups;
}

static void
wj_b4_free (WjB4Group *g, int n)
{
	int i;
	for (i = 0; i < n; ++i)
		g_free (g [i].desc);
	g_free (g);
}

void mono_wasm_jit_b4_plan (void);
void
mono_wasm_jit_b4_plan (void)
{
	extern int mono_wasm_jit_b4_max, mono_wasm_jit_b4_bytes, mono_wasm_jit_b4_groups, mono_wasm_jit_b4_merge;
	extern int mono_wasm_jit_b4_t1, mono_wasm_jit_b4_anchor, mono_wasm_jit_b4_delay, mono_wasm_jit_b4_seed;
	WjB4Group *g;
	int ng, nd, ne, nest, k, m, nmem = 0;
	guint64 total, inside, *hot = NULL;
	WjB4Dup dup;
	wj_reg_read_enter ();
	g = wj_b4_partition (&ng, &nd, &ne, &nest, &total, &inside, FALSE, &hot, &dup);
	for (k = 0; k < ng; ++k)
		nmem += g [k].n;
	printf ("[wasm-jit b4] plan (dry run): bodies with edges=%d edges=%d (entry-estimated %d) weight=%llu | groups=%d "
		"members=%d internal=%.1f%% (cap %d members / %d body bytes) | framed=%lld/%d (group budget) refused=%lld published=%lld "
		"plans=%lld merge=%d (heat-ranked, tier-1 edges %d, anchor %d, exact %d, delay %d s, seed %d, inherited %lld)\n", nd, ne, nest,
		(unsigned long long) total, ng, nmem, total ? 100.0 * (double) inside / (double) total : 0.0, mono_wasm_jit_b4_max,
		mono_wasm_jit_b4_bytes, (long long) mono_wasm_jit_counters [WJC_B4_FRAMED], mono_wasm_jit_b4_groups,
		(long long) mono_wasm_jit_counters [WJC_B4_REFUSED], (long long) mono_wasm_jit_counters [WJC_B4_PUBLISHED],
		(long long) mono_wasm_jit_counters [WJC_B4_PLANS], mono_wasm_jit_b4_merge, mono_wasm_jit_b4_t1, mono_wasm_jit_b4_anchor,
		mono_wasm_jit_b4_exact, mono_wasm_jit_b4_delay, mono_wasm_jit_b4_seed, (long long) wj_b4_inherited_edges);
	{
		double t = total ? (double) total : 1.0;
		printf ("[wasm-jit b4] dup census: weight from a grouped caller into a callee outside its group: <=500 B %.1f%% "
			"(%d copies, %lld B) | <=2 KB %.1f%% (%d, %lld B) | larger %.1f%% (%d, %lld B) | from ungrouped callers %.1f%%\n",
			100.0 * (double) dup.w [0] / t, dup.pairs [0], (long long) dup.bytes [0], 100.0 * (double) dup.w [1] / t, dup.pairs [1],
			(long long) dup.bytes [1], 100.0 * (double) dup.w [2] / t, dup.pairs [2], (long long) dup.bytes [2],
			100.0 * (double) dup.wsolo / t);
		{ extern int mono_wasm_jit_b4_down;
		  double dw = dup.down_w ? (double) dup.down_w : 1.0;
		  printf ("[wasm-jit b4] giants (downgrade bodies with edges, B4_DOWN=%d): bodies=%d in a planned group %d | weight %.1f%% "
			"of all -> inside its group %.1f%% | callee framed in another group %.1f%% | callee free %.1f%%\n",
			mono_wasm_jit_b4_down, dup.down_bodies, dup.down_grouped, 100.0 * (double) dup.down_w / t,
			100.0 * (double) dup.down_in / dw, 100.0 * (double) dup.down_framed / dw,
			100.0 * (double) (dup.down_w - dup.down_in - dup.down_framed) / dw); }
		{ extern int mono_wasm_jit_b4_copy, mono_wasm_jit_b4_copy_bytes, mono_wasm_jit_b4_copy_max;
		  printf ("[wasm-jit b4] leaf copies (B4_COPY=%d B, %d B / %d per group): framed=%lld bytes=%lld refs=%d "
			"invalidated=%lld stale=%lld dropped=%lld refull=%lld exportfail=%lld depchecked=%lld undeclared=%lld\n", mono_wasm_jit_b4_copy,
			mono_wasm_jit_b4_copy_bytes, mono_wasm_jit_b4_copy_max, (long long) wj_b4_copy_framed,
			(long long) wj_b4_copy_bytes, (int) wj_b4_ncopyref, (long long) wj_b4_copy_inval,
			(long long) wj_b4_copy_stale, (long long) wj_b4_copy_dropped, (long long) wj_b4_copy_refull,
			(long long) wj_b4_copy_exportfail, (long long) wj_b4_copy_depchecked, (long long) wj_b4_copy_undeclared); }
		printf ("[wasm-jit b4] asm: co-member calls kept indirect on a functype mismatch=%lld | local through another slot=%lld (that slot admitted as a dependency)\n",
			(long long) wj_asm_member_type_mismatch, (long long) wj_asm_member_other_slot);
	}
	for (k = 0; k < ng && k < 6; ++k) {
		printf ("[wasm-jit b4]   group %d: %d members, heat %llu:", k, g [k].n, (unsigned long long) hot [k]);
		for (m = 0; m < g [k].n && m < 4; ++m) {
			WjBody *rb = wj_entry_body (wj_reg_at (g [k].desc [m] - 1));
			printf (" %s;", (rb && rb->name) ? rb->name : "?");
		}
		printf ("\n");
	}
	wj_b4_free (g, ng);
	g_free (hot);
	wj_reg_read_leave ();
}

/* B4 leaf copies (R452). Every (copied f-slot, group guard) pair, append-only, never freed. A copy is a private snapshot
 * of its source's body, reached by the members' GUARDED module-local calls; a behaviour-ALTERING change at the source's
 * slot -- a hook (wj_lazy_hook), a new owner (mono_wasm_jit_register's orphan path) -- must send those calls back
 * through the table, so it sets every guard holding a copy of that slot. A re-emission or an IKVM relink does not: an
 * old body stays a correct implementation of its slot (mono_wasm_jit_register, "callers need no invalidation"). */
/* (WjB4CopyRef and its table are declared with the copy counters, before rebatch.) */

static gboolean
wj_b4_copy_note (int fslot, gint32 *guard)   /* the single re-emit drainer only */
{
	gint32 k = wj_b4_ncopyref;
	if (!wj_b4_copyref) {
		WjB4CopyRef *a = g_new0 (WjB4CopyRef, WJ_B4_COPYREF_MAX);
		mono_memory_barrier ();
		wj_b4_copyref = a;
	}
	if (k >= WJ_B4_COPYREF_MAX) {
		wj_b4_copy_refull++;
		return FALSE;
	}
	wj_b4_copyref [k].fslot = fslot;
	wj_b4_copyref [k].guard = guard;
	mono_memory_barrier ();
	wj_b4_ncopyref = k + 1;
	return TRUE;
}

/* One group's copy candidates, ranked by summed live edge weight; drainer-owned scratch. */
typedef struct { gint32 desc, len; guint64 w; } WjB4Cand;
#define WJ_B4_CAND_MAX 1024
#define WJ_B4_COPY_CAP 128
static WjB4Cand wj_b4_cand [WJ_B4_CAND_MAX];
static int wj_b4_ncand;

static int
wj_b4_cand_cmp (gconstpointer x, gconstpointer y)
{
	guint64 a = ((const WjB4Cand *) x)->w, b = ((const WjB4Cand *) y)->w;
	return a < b ? 1 : a > b ? -1 : 0;
}

/* MONO_WASM_JIT_B4_HOT (plan typed-spindle P2): the hot-set partition. Every live body's heat (its samples since the
 * previous TAKEN plan -- every snapshot advances, so the delayed plan ranks by recent heat); the B4_HOT hottest under the
 * anchor bound; their mutual edges joined by weight under B4_MAX / B4_BYTES (the anchor rule, as the edge partition);
 * then the clusters, hottest first, first-fit packed into groups under the same bounds. One-shot: once a TAKEN plan past
 * the delay formed groups, later plans form none. A member already framed (compile-time co-location) is kept: B4_MERGE=1
 * makes the framer absorb its siblings. Caller holds the registry read bracket. */
static gboolean wj_b4_hot_done;

static WjB4Group *
wj_b4_hot_partition (int *out_ngroups, int *out_ndesc, int *out_nedges, int *out_nest, guint64 *out_total, guint64 *out_inside,
                     gboolean take, guint64 **out_hot, WjB4Dup *dup)
{
	extern int mono_wasm_jit_b4_hot, mono_wasm_jit_b4_hot_delay, mono_wasm_jit_b4_max, mono_wasm_jit_b4_bytes,
	           mono_wasm_jit_b4_anchor;
	extern gint64 mono_wasm_jit_start_ms;
	int n = wj_reg_n, i, k, nc = 0, nh, cap, ngroups = 0, nedges = 0, gi;
	guint64 total = 0, inside = 0, allheat = 0, setheat = 0;
	gint32 *heat = g_new0 (gint32, n + 1), *par = NULL, *sz = NULL, *by = NULL, *mx = NULL, *ingrp = NULL;
	WjB4Cand *c = g_new (WjB4Cand, n + 1), *cl = NULL;
	gint32 *gsz = NULL, *gby = NULL, *gmx = NULL;
	guint64 *gheat = NULL;
	WjB4Group *groups = NULL;
	gboolean due = !wj_b4_hot_done &&
		mono_msec_ticks () - mono_wasm_jit_start_ms >= (gint64) mono_wasm_jit_b4_hot_delay * 1000;

	if (dup)
		memset (dup, 0, sizeof (*dup));
	cap = mono_wasm_jit_b4_max < 2 ? 2 : MIN (mono_wasm_jit_b4_max, WJ_BATCH_MAX);
	for (i = 1; i <= n; ++i) {
		WjRegEntry *re = wj_reg_at (i - 1);
		gint32 h = wj_b4_hot (i, take);
		if (!re || !re->body || re->e <= 0 || re->f <= 0 || wj_desc_for_fslot (re->f) != i || h <= 0)
			continue;
		/* MONO_WASM_JIT_B4_HOT_T2: tier-2 bodies only. A framed member never moves, so a tier-1 body packed here never gets the
		 * tier-2 recompile that would inline its hot callees: B4_HOT's +11% on mctick was those callees as frames (M57). */
		{ extern int mono_wasm_jit_b4_hot_t2;
		  if (mono_wasm_jit_b4_hot_t2 && !((re->body_tier & 0x80) && (re->body_tier & 0x0f) >= 2 && !(re->body_tier & 0x10)))
			continue; }
		allheat += (guint64) h;
		if (wj_b4_size (re) > mono_wasm_jit_b4_anchor)
			continue;
		heat [i] = h;
		c [nc].desc = i; c [nc].len = wj_b4_size (re); c [nc].w = (guint64) h; nc++;
	}
	if (!due || nc < 2)
		goto empty;
	qsort (c, nc, sizeof (WjB4Cand), wj_b4_cand_cmp);
	nh = MIN (nc, mono_wasm_jit_b4_hot);
	/* the set: heat [] keeps only its members (non-members zeroed), so an edge joins two members iff both are non-zero */
	{
		gint32 *keep = g_new0 (gint32, n + 1);
		for (k = 0; k < nh; ++k) { keep [c [k].desc] = heat [c [k].desc]; setheat += c [k].w; }
		g_free (heat);
		heat = keep;
	}
	par = g_new (gint32, n + 1); sz = g_new (gint32, n + 1); by = g_new (gint32, n + 1); mx = g_new (gint32, n + 1);
	for (i = 0; i <= n; ++i) {
		WjRegEntry *re = i > 0 ? wj_reg_at (i - 1) : NULL;
		par [i] = i; sz [i] = 1; by [i] = mx [i] = wj_b4_size (re);
	}
	{
		GArray *edges = g_array_new (FALSE, FALSE, sizeof (WjB4Edge));
		for (k = 0; k < nh; ++k) {
			WjBody *rb = wj_entry_body (wj_reg_at (c [k].desc - 1));
			int e2;
			for (e2 = 0; rb && e2 < (int) rb->nedges; ++e2) {
				WjEdge *ed = &rb->edges [e2];
				int d = wj_desc_for_fslot (ed->fslot);
				guint32 w = wj_edge_weight (ed);
				WjB4Edge e;
				if (d <= 0 || d > n || d == c [k].desc || !heat [d] || w == 0)
					continue;
				e.a = c [k].desc; e.b = d; e.w = w; e.est = ed->est ? 1 : 0;
				g_array_append_val (edges, e);
				total += w;
			}
		}
		qsort (edges->data, edges->len, sizeof (WjB4Edge), wj_b4_cmp);
		for (k = 0; k < (int) edges->len; ++k) {
			WjB4Edge *e = &g_array_index (edges, WjB4Edge, k);
			gint32 ra = wj_b4_find (par, e->a), rb = wj_b4_find (par, e->b), m;
			if (ra == rb || sz [ra] + sz [rb] > cap)
				continue;
			m = MAX (mx [ra], mx [rb]);
			if (by [ra] + by [rb] - m > mono_wasm_jit_b4_bytes)
				continue;
			if (sz [ra] < sz [rb]) { gint32 t = ra; ra = rb; rb = t; }
			par [rb] = ra; sz [ra] += sz [rb]; by [ra] += by [rb]; mx [ra] = m;
		}
		nedges = (int) edges->len;
		g_array_free (edges, TRUE);
	}
	/* the clusters (union-find roots inside the set), hottest first, each first-fit into a group */
	cl = g_new0 (WjB4Cand, nh);
	{
		int ncl = 0;
		gint32 *slot = g_new (gint32, n + 1);
		for (i = 0; i <= n; ++i) slot [i] = -1;
		for (k = 0; k < nh; ++k) {
			gint32 r = wj_b4_find (par, c [k].desc);
			if (slot [r] < 0) { slot [r] = ncl; cl [ncl].desc = r; cl [ncl].len = 0; cl [ncl].w = 0; ncl++; }
			cl [slot [r]].w += c [k].w;
		}
		qsort (cl, ncl, sizeof (WjB4Cand), wj_b4_cand_cmp);
		ingrp = g_new (gint32, n + 1);   /* cluster root -> group index */
		for (i = 0; i <= n; ++i) ingrp [i] = -1;
		gsz = g_new0 (gint32, ncl); gby = g_new0 (gint32, ncl); gmx = g_new0 (gint32, ncl); gheat = g_new0 (guint64, ncl);
		for (k = 0; k < ncl; ++k) {
			gint32 r = cl [k].desc;
			for (gi = 0; gi < ngroups; ++gi) {
				int m = MAX (gmx [gi], mx [r]);
				if (gsz [gi] + sz [r] <= cap && gby [gi] + by [r] - m <= mono_wasm_jit_b4_bytes)
					break;
			}
			if (gi == ngroups)
				ngroups++;
			ingrp [r] = gi;
			gsz [gi] += sz [r]; gby [gi] += by [r]; gmx [gi] = MAX (gmx [gi], mx [r]); gheat [gi] += cl [k].w;
		}
		g_free (slot);
	}
	/* groups of one member are dropped (a module of one is what every body already is) */
	{
		gint32 *remap = g_new (gint32, ngroups ? ngroups : 1);
		int out = 0;
		for (gi = 0; gi < ngroups; ++gi)
			remap [gi] = gsz [gi] >= 2 ? out++ : -1;
		groups = g_new0 (WjB4Group, out ? out : 1);
		*out_hot = g_new0 (guint64, out ? out : 1);
		for (gi = 0; gi < ngroups; ++gi)
			if (remap [gi] >= 0) {
				groups [remap [gi]].desc = g_new (gint32, gsz [gi]);
				(*out_hot) [remap [gi]] = gheat [gi];
			}
		for (k = 0; k < nh; ++k) {
			gint32 g2 = remap [ingrp [wj_b4_find (par, c [k].desc)]];
			if (g2 >= 0)
				groups [g2].desc [groups [g2].n++] = c [k].desc;
		}
		/* internal weight: edges whose both ends landed in one emitted group */
		for (k = 0; k < nh; ++k) {
			WjBody *rb = wj_entry_body (wj_reg_at (c [k].desc - 1));
			gint32 ga = remap [ingrp [wj_b4_find (par, c [k].desc)]];
			int e2;
			for (e2 = 0; ga >= 0 && rb && e2 < (int) rb->nedges; ++e2) {
				WjEdge *ed = &rb->edges [e2];
				int d = wj_desc_for_fslot (ed->fslot);
				guint32 w = wj_edge_weight (ed);
				if (d > 0 && d <= n && d != c [k].desc && heat [d] && w &&
				    remap [ingrp [wj_b4_find (par, d)]] == ga)
					inside += w;
			}
		}
		g_free (remap);
		ngroups = out;
	}
	if (take && ngroups > 0) {
		int nm = 0;
		wj_b4_hot_done = TRUE;
		for (gi = 0; gi < ngroups; ++gi)
			nm += groups [gi].n;
		printf ("[wasm-jit b4] hot plan (B4_HOT=%d, at %llds): bodies with heat=%d, set=%d carrying %.1f%% of the heat, "
			"groups=%d members=%d, edges in the set=%d, internal %.1f%% of their weight (cap %d members / %d body bytes)\n",
			mono_wasm_jit_b4_hot, (long long) ((mono_msec_ticks () - mono_wasm_jit_start_ms) / 1000), nc, nh,
			allheat ? 100.0 * (double) setheat / (double) allheat : 0.0, ngroups, nm, nedges,
			total ? 100.0 * (double) inside / (double) total : 0.0, cap, mono_wasm_jit_b4_bytes);
	}
	*out_ngroups = ngroups; *out_ndesc = nh; *out_nedges = nedges; *out_nest = 0; *out_total = total; *out_inside = inside;
	g_free (heat); g_free (c); g_free (cl); g_free (par); g_free (sz); g_free (by); g_free (mx); g_free (ingrp);
	g_free (gsz); g_free (gby); g_free (gmx); g_free (gheat);
	return groups;
empty:
	*out_ngroups = 0; *out_ndesc = nc; *out_nedges = 0; *out_nest = 0; *out_total = 0; *out_inside = 0;
	*out_hot = g_new0 (guint64, 1);
	g_free (heat); g_free (c);
	return g_new0 (WjB4Group, 1);
}

void mono_wasm_jit_b4_copy_invalidate (int fslot);
void
mono_wasm_jit_b4_copy_invalidate (int fslot)
{
	gint32 k, nref = wj_b4_ncopyref;
	WjB4CopyRef *a;
	mono_memory_barrier ();
	a = wj_b4_copyref;
	if (!a || fslot <= 0)
		return;
	for (k = 0; k < nref; ++k)
		if (a [k].fslot == fslot && a [k].guard && !*a [k].guard) {
			mono_atomic_store_i32 (a [k].guard, 1);
			wj_b4_copy_inval++;
		}
}

/* B4=2: one unit of the drainer's B4 work. Re-plans when enough new edge-carrying bodies arrived, then frames ONE
 * pending group per call: its members plus every sibling of any group a member already belongs to (a merge absorbs
 * whole groups -- rebatch refuses a split), through mono_wasm_jit_rebatch (S1's guard is forced on with B4=2). Returns
 * a member's descriptor for the caller to publish through the next rendezvous (adopting any member installs the
 * group), or 0. Called only by the single re-emit drainer. */
int mono_wasm_jit_b4_step (void);
#ifdef HOST_BROWSER
extern size_t emscripten_dlmalloc_inuse (void) __attribute__ ((weak));   /* FNA-WASM-Build's emsdk.10.patch */
#endif
/* Framing methods into one module only makes them faster, but it needs several times the module's size for a moment, and
 * g_malloc ends the program when there is none. Not with less than this left: what waits stays queued. */
#define WJ_FRAME_ROOM ((size_t) 128 << 20)
static gboolean
wj_no_room_to_frame (void)
{
#ifdef HOST_BROWSER
	size_t max = emscripten_get_heap_max ();
	size_t used = emscripten_dlmalloc_inuse ? emscripten_dlmalloc_inuse () : (size_t) sbrk (0);
	return used >= max || max - used < WJ_FRAME_ROOM;
#else
	return FALSE;
#endif
}
int
mono_wasm_jit_b4_step (void)
{
	extern int mono_wasm_jit_b4_bytes, mono_wasm_jit_b4_max, mono_wasm_jit_b4_groups, mono_wasm_jit_b4_merge;
	gint32 *descs;
	/* a merge may absorb whole groups, so the framed set is bounded at twice the planner's: 2 x B4_MAX members (R195:
	 * 32 clean, 64 + 128 KB crashed) and 2 x B4_BYTES */
	int n = 0, i, k, bytes = 0, ok, cap = MIN (2 * mono_wasm_jit_b4_max, WJ_BATCH_MAX), same = 1, ncopy = 0, nunit = 0;
	int copies [WJ_B4_COPY_CAP];
	WjBody *copy_bodies [WJ_B4_COPY_CAP];
	gint32 *guard = NULL;
	WjBatchDesc *first = NULL;
	WjB4Group *g;

	if (wj_no_room_to_frame ())
		return 0;
	while (wj_reframe_due ()) {
		/* MONO_WASM_JIT_REFRAME_MS: one re-frame takes every member re-emitted since the group's framing (refresh_batch
		 * deferred them). The image stays the image (wj_rebatch_core's wj_img_same). */
		int qd = wj_reframe_due_index ();
		WjBatchDesc *b = wj_reframe_pend [qd];
		WjRegEntry *r0;
		int bn = b->n, ok, first, q;
		gint32 *bdescs;
		for (q = qd + 1; q < wj_reframe_npend; ++q)
			wj_reframe_pend [q - 1] = wj_reframe_pend [q];
		wj_reframe_npend--;
		b->reframe_due = 0;   /* a failed re-frame below lets the next deferral queue it again */
		wj_reg_read_enter ();
		r0 = b->desc [0] > 0 ? wj_reg_at (b->desc [0] - 1) : NULL;
		if (!r0 || r0->batch != b) {
			wj_reg_read_leave ();
			continue;   /* superseded since: its members' code is another group's now */
		}
		bdescs = g_new (gint32, bn);
		memcpy (bdescs, b->desc, sizeof (int) * (gsize) bn);
		first = bdescs [0];
		{ gint64 t0 = mono_msec_ticks (), held = b->req_ms ? t0 - b->req_ms : -1;
		  ok = mono_wasm_jit_rebatch ((const int *) bdescs, bn, NULL, NULL);
		  static gint32 nrf;   /* M73: a deferred re-frame, timed (ungated, rare) */
		  if (mono_atomic_inc_i32 (&nrf) <= 64)
			printf ("[wasm-jit slowinst] deferred re-frame of %d members: %lld ms on thread 0x%x (ok %d; required swaps held %lld ms)\n", bn,
				(long long) (mono_msec_ticks () - t0), (unsigned) (gsize) mono_native_thread_id_get (), ok, (long long) held);
		}
		wj_reg_read_leave ();
		g_free (bdescs);
		if (!ok) {
			extern gint64 mono_wasm_jit_reframe_req_n [3];
			mono_wasm_jit_counters [WJC_B4_REFUSED]++;
			/* the deferred bodies wait for the members' next re-emission; a behaviour-preserving swap among them keeps
			 * its correct old body until then (counted: should read 0) */
			if (b->req_ms) {
				b->req_ms = 0;
				mono_wasm_jit_reframe_req_n [2]++;
			}
			return 0;
		}
		return first;   /* published with the next rendezvous, as a B4 group is */
	}
	wj_due_seen = 0;   /* no re-frame is due; a passed deadline is taken by wj_consol_settled below */
	{ /* MONO_WASM_JIT_CONSOL: the consolidation plan, consumed, restores the B4 caps; with CONSOL_ONCE it is the last plan */
	  extern int mono_wasm_jit_consol, mono_wasm_jit_consol_once, mono_wasm_jit_b4_final;
	  extern gint64 mono_wasm_jit_start_ms;
	  if (mono_wasm_jit_consol > 0 && wj_consol_phase == 1 && wj_b4_ipend >= wj_b4_npend) {
		mono_wasm_jit_b4_max = wj_consol_saved_max;
		mono_wasm_jit_b4_bytes = wj_consol_saved_bytes;
		wj_consol_phase = 2;
		if (mono_wasm_jit_consol_once)
			mono_wasm_jit_b4_final = 1;
		printf ("[wasm-jit consol] plan consumed at +%.1fs: %lld B4 groups framed in all, %lld refused; %s\n",
			(double) (mono_msec_ticks () - mono_wasm_jit_start_ms) / 1000.0, (long long) mono_wasm_jit_counters [WJC_B4_FRAMED],
			(long long) mono_wasm_jit_counters [WJC_B4_REFUSED], mono_wasm_jit_consol_once ? "no further plan" : "incremental B4 resumes");
		return 0;
	  }
	  if (mono_wasm_jit_consol > 0 && wj_consol_phase == 2 && mono_wasm_jit_b4_final && wj_b4_ipend >= wj_b4_npend)
		return 0;
	}
	if (mono_wasm_jit_counters [WJC_B4_FRAMED] >= mono_wasm_jit_b4_groups) {
		wj_b4_ipend = wj_b4_npend;   /* the budget is spent: drop the rest of the plan */
		return 0;
	}
	if (wj_b4_delayed ())
		return 0;
	{ /* MONO_WASM_JIT_B4_ONCE: the first plan, consumed, is the last */
	  extern int mono_wasm_jit_b4_once, mono_wasm_jit_b4_final;
	  if (wj_b4_ipend >= wj_b4_npend && mono_wasm_jit_b4_once && mono_wasm_jit_counters [WJC_B4_PLANS] >= 1) {
		if (!mono_wasm_jit_b4_final) {
			mono_wasm_jit_b4_final = 1;
			printf ("[wasm-jit b4] B4_ONCE: the plan is consumed (%lld groups framed); no further plan\n",
				(long long) mono_wasm_jit_counters [WJC_B4_FRAMED]);
		}
		return 0;
	  } }
	if (wj_b4_ipend >= wj_b4_npend) {
		int nd, ne, nest;
		guint64 total, inside;
		if (!wj_b4_grown ())
			return 0;
		guint64 *hot = NULL;
		extern int mono_wasm_jit_b4_per_plan;
		extern int mono_wasm_jit_consol, mono_wasm_jit_consol_max, mono_wasm_jit_consol_bytes, mono_wasm_jit_admit_walk;
		/* MONO_WASM_JIT_CONSOL: the first plan after the tier settled is the consolidation plan -- the CONSOL caps for its
		 * partition and its framing (b4_step's member and byte bounds read B4_MAX / B4_BYTES), every group it forms */
		gboolean consol_plan = mono_wasm_jit_consol > 0 && wj_consol_phase == 0;
		if (consol_plan) {
			wj_consol_saved_max = mono_wasm_jit_b4_max;
			wj_consol_saved_bytes = mono_wasm_jit_b4_bytes;
			mono_wasm_jit_b4_max = MIN (mono_wasm_jit_consol_max, WJ_BATCH_MAX / 2);
			mono_wasm_jit_b4_bytes = mono_wasm_jit_consol_bytes;
		}
		wj_b4_planned_at = mono_wasm_jit_b4_bodies;
		wj_b4_samples_at = mono_wasm_jit_b4_samples;
		wj_b4_free (wj_b4_pend, wj_b4_npend);
		wj_reg_read_enter ();
		wj_b4_pend = wj_b4_partition (&wj_b4_npend, &nd, &ne, &nest, &total, &inside, TRUE, &hot, NULL);
		wj_reg_read_leave ();
		g_free (hot);
		if (consol_plan) {
			int q, nm = 0;
			extern gint64 mono_wasm_jit_start_ms;
			extern int mono_wasm_jit_consol_small_reg;
			for (q = 0; q < wj_b4_npend; ++q)
				nm += wj_b4_pend [q].n;
			wj_consol_phase = 1;
			extern int mono_wasm_jit_reframe_ms;
			printf ("[wasm-jit consol] settled at +%.1fs (%d windows%s): plan of %d groups, %d members, internal %.1f%% of the edge weight (cap %d / %d, re-frames held %d ms, admit walk %d; registry %d, small-tier bound %d)\n",
				(double) wj_consol_at_ms / 1000.0, wj_consol_nwin, wj_consol_by_deadline ? ", by the CONSOL_DEADLINE_S deadline" : "", wj_b4_npend, nm,
				total ? 100.0 * (double) inside / (double) total : 0.0, mono_wasm_jit_b4_max, mono_wasm_jit_b4_bytes,
				mono_wasm_jit_reframe_ms, mono_wasm_jit_admit_walk, (int) wj_reg_n, mono_wasm_jit_consol_small_reg);
		}
		/* the hottest per_plan groups only: the budget is spread over the run, not spent by the first plans */
		if (!consol_plan && wj_b4_npend > mono_wasm_jit_b4_per_plan) {
			int q;
			for (q = mono_wasm_jit_b4_per_plan; q < wj_b4_npend; ++q)
				g_free (wj_b4_pend [q].desc);
			wj_b4_npend = mono_wasm_jit_b4_per_plan;
		}
		wj_b4_ipend = 0;
		mono_wasm_jit_counters [WJC_B4_PLANS]++;
		if (!wj_b4_npend)
			return 0;
	}
	cap = MIN (2 * mono_wasm_jit_b4_max, WJ_BATCH_MAX);   /* a CONSOL plan swapped the caps since the entry */
	g = &wj_b4_pend [wj_b4_ipend++];
	descs = g_new (gint32, cap);
	wj_reg_read_enter ();
	for (i = 0; i < g->n; ++i) {
		WjRegEntry *re = wj_reg_at (g->desc [i] - 1);
		if (!re || !re->body || re->e <= 0 || re->f <= 0 || wj_desc_for_fslot (re->f) != g->desc [i])
			continue;   /* re-registered or retired since the plan: leave it out */
		if (re->batch && !mono_wasm_jit_b4_merge && !re->batch->unit)
			continue;   /* fresh groups only (R445): a member already framed stays where it is */
		if (re->batch) {
			/* B4_MERGE, or a T1_UNIT unit: the whole group comes along (rebatch refuses a split), so a unit member that
			 * turned hot joins its edge group and takes its unit's siblings with it. */
			if (!first) first = re->batch; else if (re->batch != first) same = 0;
			for (k = 0; k < re->batch->n; ++k) {
				int sd = re->batch->desc [k], j;
				WjRegEntry *sre = sd > 0 ? wj_reg_at (sd - 1) : NULL;
				for (j = 0; j < n && descs [j] != sd; ++j)
					;
				if (j < n || !sre) continue;
				if (n >= cap) goto refuse;
				descs [n++] = sd; bytes += wj_b4_size (sre);
			}
		} else {
			int j;
			same = 0;
			for (j = 0; j < n && descs [j] != g->desc [i]; ++j)
				;
			if (j < n) continue;
			if (n >= cap) goto refuse;
			descs [n++] = g->desc [i]; bytes += wj_b4_size (re);
		}
	}
	/* Nothing to frame: fewer than two members left, or every member already sits in ONE group with nobody new. */
	if (n < 2 || (same && first && n == first->n)) {
		wj_reg_read_leave ();
		g_free (descs);
		return 0;
	}
	{
		extern int mono_wasm_jit_b4_anchor;
		int q, mxb = 0;
		for (q = 0; q < n; ++q)
			mxb = MAX (mxb, wj_b4_size (wj_reg_at (descs [q] - 1)));
		if (mxb > mono_wasm_jit_b4_anchor || bytes - mxb > 2 * mono_wasm_jit_b4_bytes)
			goto refuse;
	}
	/* B4 leaf copies (R452): the members' small callees OUTSIDE this group -- framed in another one, or free -- copied
	 * in privately, heaviest live edge first. A partition can place a shared callee in one group only (R195); R451's
	 * dup census put 17.6% of the edge weight on such callees of <= 500 B, which V8 inlines once co-resident. */
	{
		extern int mono_wasm_jit_b4_copy, mono_wasm_jit_b4_copy_bytes, mono_wasm_jit_b4_copy_max;
		if (mono_wasm_jit_b4_copy > 0) {
			int ci, cj, maxc = MIN (MIN (mono_wasm_jit_b4_copy_max, WJ_BATCH_MAX - n), WJ_B4_COPY_CAP), cb = 0;
			for (i = 0; i < n; ++i) {
				WjRegEntry *re = wj_reg_at (descs [i] - 1);
				if (!re || !re->body)
					continue;
				for (k = 0; k < (int) re->body->nedges; ++k) {
					WjEdge *ed = &re->body->edges [k];
					int cd = wj_desc_for_fslot (ed->fslot), j;
					guint32 w = wj_edge_weight (ed);
					WjRegEntry *cre;
					if (cd <= 0 || w == 0)
						continue;
					for (j = 0; j < n && descs [j] != cd; ++j)
						;
					if (j < n)
						continue;   /* a member: already module-local */
					cre = wj_reg_at (cd - 1);
					if (!cre || !cre->body || cre->f != ed->fslot || cre->orphaned || cre->hooked || !cre->body_current ||
					    (int) cre->body->f_body.len > mono_wasm_jit_b4_copy)
						continue;
					for (j = 0; j < wj_b4_ncand && wj_b4_cand [j].desc != cd; ++j)
						;
					if (j < wj_b4_ncand) {
						wj_b4_cand [j].w += w;
					} else if (wj_b4_ncand < WJ_B4_CAND_MAX) {
						wj_b4_cand [wj_b4_ncand].desc = cd;
						wj_b4_cand [wj_b4_ncand].w = w;
						wj_b4_cand [wj_b4_ncand].len = (int) cre->body->f_body.len;
						wj_b4_ncand++;
					}
				}
			}
			qsort (wj_b4_cand, wj_b4_ncand, sizeof (WjB4Cand), wj_b4_cand_cmp);
			for (ci = 0; ci < wj_b4_ncand && ncopy < maxc; ++ci) {
				if (cb + wj_b4_cand [ci].len > mono_wasm_jit_b4_copy_bytes)
					continue;
				cb += wj_b4_cand [ci].len;
				copies [ncopy++] = wj_b4_cand [ci].desc;
			}
			wj_b4_ncand = 0;
			if (ncopy > 0) {
				/* The guard is registered against every copy's slot BEFORE framing, so a hook landing while the
				 * module is built still sets it; the post-check below covers one landing before this point. */
				guard = wj_word_alloc ();
				for (cj = 0; guard && cj < ncopy; ++cj)
					if (!wj_b4_copy_note (wj_reg_at (copies [cj] - 1)->f, guard))
						break;
				ncopy = guard ? cj : 0;
			}
		}
	}
	for (i = 0; i < n; ++i) {   /* MONO_WASM_JIT_T1_UNIT: members this framing takes out of a unit (counted if it lands) */
		WjRegEntry *re = wj_reg_at (descs [i] - 1);
		if (re && re->batch && re->batch->unit)
			nunit++;
	}
	{ extern int mono_wasm_jit_img_dispatch;   /* G: the first group of at least 32 members framed becomes the image */
	  wj_img_want = mono_wasm_jit_img_dispatch && !mono_wasm_jit_img_batch && n >= 32; }
	ok = ncopy > 0 ? wj_rebatch_core (descs, n, copies, ncopy, guard, copy_bodies, NULL, NULL)
	               : mono_wasm_jit_rebatch (descs, n, NULL, NULL);
	wj_img_want = 0;
	if (ok && ncopy > 0) {
		/* Re-check each copy's source now that the module is published: a hook or a new owner that landed between
		 * the choice and the note above found no ref, so it is caught here. */
		for (i = 0; i < ncopy; ++i) {
			WjRegEntry *cre = copy_bodies [i] ? wj_reg_at (copies [i] - 1) : NULL;
			if (cre && (cre->hooked || cre->orphaned || !cre->body_current || wj_desc_for_fslot (cre->f) != copies [i])) {
				mono_atomic_store_i32 (guard, 1);
				wj_b4_copy_stale++;
				break;
			}
		}
	}
	wj_reg_read_leave ();
	if (!ok) {
		mono_wasm_jit_counters [WJC_B4_REFUSED]++;
		g_free (descs);
		return 0;
	}
	mono_wasm_jit_counters [WJC_B4_FRAMED]++;
	mono_wasm_jit_add (WJC_B4_MEMBERS, n);
	if (nunit)
		mono_wasm_jit_add (WJC_T1U_ABSORBED, nunit);
	k = descs [0];
	g_free (descs);
	return k;
refuse:
	wj_reg_read_leave ();
	mono_wasm_jit_counters [WJC_B4_REFUSED]++;
	g_free (descs);
	return 0;
}

/* The MonoMethod captured as member i, so the driver can register the right slot pair against it. */

#endif /* HOST_BROWSER */
