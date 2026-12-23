/* Runtime wasm-JIT diagnostics and bounded observation buffers. Included by mini-wasm.c. */
/* Single bench getter (analog of the jiterpreter's mono_jiterp_get_counter): the consumer's
 * heat-snapshot harness reads each counter by its WJC_* index via Module._mono_wasm_jit_get_counter().
 * Returns a double so the harness gets exact values past 2^53 isn't a concern at bench scale (and JS
 * has no int64). Cumulative since boot — the harness snapshots the delta over its window. The
 * ELAPSED_* counters are microseconds; BYTES_GENERATED is bytes; the rest are plain counts. */
EMSCRIPTEN_KEEPALIVE double
mono_wasm_jit_get_counter (int idx)
{
	if (idx < 0 || idx >= WJC_MAX)
		return 0;
	return (double) mono_wasm_jit_counters [idx];
}

/* Stack-headroom probe state; defined here rather than beside wj_stack_probe because
 * mono_wasm_jit_dump_stats (just below) prints them and comes first in the file. */
static gint32 wj_stack_min_headroom = G_MAXINT32;  /* worst headroom seen, bytes */
static gint32 wj_stack_total_seen = 0;             /* base - end on the thread that hit the worst case */
static gint32 wj_stack_probe_hits = 0;

#define WJC_(i) ((long long) mono_wasm_jit_counters [i])

/* A counter that is paid for on the hot path and then never read is waste, so a new WJC_* entry needs a
 * reader. This assert is the tripwire: appending to the enum breaks the build until you have bumped it,
 * which is the prompt to add the counter to this function and to a mirror.
 *
 * THERE ARE TWO MIRRORS AND THEY ARE NOT EQUALLY CURRENT -- the older wording here claimed every counter
 * appears in both, and that has not been true for a long time. Measured 2026-09-12:
 *   scratchpad/wj/lib/mcdrive.mjs   -- the measurement driver's subset, kept in lockstep, and the one
 *                                      that matters for an A/B. Use scratchpad/wj/wjcsync.py after any
 *                                      MID-ENUM deletion; appending needs no run.
 *   ikvmcraft frontend/src/dotnet/jitbench.ts, `const WJ` -- the in-page bench UI. Names 146 of the 192
 *                                      entries, highest index 155, with a hole at 67..77, so everything
 *                                      added since R245 is absent from it. Its WJ_MAX is DERIVED from
 *                                      the table, so the dump simply stops at 156 rather than lying.
 * Adding to jitbench.ts is optional and app-side; adding to mcdrive.mjs is not optional if the counter
 * is meant to settle a measurement. */
/* Depth at which the admission DFS is counted as running deep. Defined here rather than next to the walk
 * because the stats dump below prints it. */
#define WJ_ADMIT_DEPTH_WARN 64

g_static_assert (WJC_MAX == 791);   /* + the fill-loop count, + the OSR promoted count, + the OSR hold-expired count, + the OSR low-tier count, + the forced-GC count, + the OSR thirteen, + the modfree quartet, + the T1_UNIT absorbed count, + the re-emission knob-off / deferred pair (e146), + the compare-sink pair (CMP_SINK), + the S4 cold-edge trio (e124), + the slot-share trio (g58), + the S2 CHA-context count (e91), + the way-0-first pair (e90), + the volatile plain-store pass (g39), + the cast-sink pair (e52), + the cast-elim multi / sink pair (e49), + the CHA miss-mid count (mcgen's CHA flips), + the branch-chain count (M82), + the walk GC-poll count (M78), + the S4 hoist count (G3), + the forwarder-depth skip (G6), + the select quartet (G1), + the promotion-queue pair (M45), + the S4 meet / constant-key pair (M44), + the arraycopy trio (M17), + the hash-inline count (M16), + the vector-cast count (M11), + the S3 profile-CHA count (M11), + the TLS static-data pair (M9), + the pin-cold trio (M2), + drain-in-admit, t2 deferred / too late, + the image run-time quintet (G), + the image re-frame pair (G), + the image-dispatch quintet (G), + the class-record pair (B2), + the inline-newarr site count (C3), + the trivial-inline depth admit (I1), + the cast-elimination pair (L0), + the tier-2 byte cap (A2), + the admission-walk octet (A0), + the B4 IC-edge quartet, + the PIC L0 pair, + the tier-1 module-global pair, + the division-check septet, + the IL-offset dedupe trio, + the pin-alias / F4 KLASS quintet, + the poll-local / tier-1 tee trio, + the tier-1 sample sites, + the receiver-class ten, + the slim EH-record pair, + the null-check census (8), + the sparse-dispatch quartet, + the EH coalesce count, + the compile-memory cap, + the big-coalesce quartet, + the tier-1 body cap, + the EH-inline hot-size / new-root quartet, + the EH-inlining census (15, MONO_WASM_JIT_EH_INLINE), + the exception-pin trio (MONO_WASM_JIT_EXC_PIN), + the EH-table sextet (MONO_WASM_JIT_EH_JTAB), + the cold-call trio (MONO_WASM_JIT_INLINE_COLD_CALL), + the R493 promote-once skip, + the R489 desc-grow/reach-oob pair, + the R476 B4 dead skip, + the S2 late-retry pair, + the R475 thread-overlap pair, + the R470 retire-guard pair and B4 section skip, + the R459 vslow repair, + the typed-spindle C1 vslow quintet, + the typed-spindle C1 route-mix quintet, + the B4 quintet (R443), + the R411 bimorphic-GI quartet + retry pair, + the R410 undefined-local count, + the R409 loop-count site, + the R407 ancestor trio, + the R405 cold-prediction trio, + the H4-H6 hook census (12, R403), + the W1 C0 tripwire, + the H3 epoch/no-GC/broker census (7, R401), + the R399 adoption pair, + the plan2x S2 GI quartet, + the plan2x S0b pair, + the plan2x S4 pair, + the plan2x S3 census (8), + the plan2x S2 census (13), + the plan2x S0 count quartet, + the plan2x S1 quartet, + the plan2x F9 pair, + the plan2x F4 quartet, + the R377 ldaddr-arg count, + the J1a icall site count, + the J1e value-type vcall pair, + the R376 aggressive-inline cap, + the R376 valuetype-target refusal, + the J1c 64-bit atomic count, + the R371 cold-block census (8), + the Phase 5 lazy-slot census (32), + the R360 atomic lowering count, + the R358 tier-2 unit census (14), + the R355 loop-credit trio, + the R353 EH-record census (6), + the R349 tier-2 body cap, + the R346 math-intrinsic count, + the R341 branch-hint pair, + the R338 co-location skip, + the R332 re-arm count, + the R329 static-prediction pair, + the R327 tier-2 retry pair, + the R322 hazard probe, + the R323 lowering pair, + the R322 validate-only re-emit count, + the R321 ldaddr-ref count, + the R320 torn-payload catch, + the R316k root/inlinee split, + the R316j split-profile probe, + the R319 BFI admit, + the R316i tier-2 GI split, + the R318 cold-throw admit, + the R316c tier-2 trio, + the R317 fast-TLS site count, + the R316b profile-origin pair, + the R316 tier-2 census (5), + the R315 inline-policy census (7), + the R314 retired-InterpMethod census (7), + the R311 method-identity census (9), + the R310 profile-delivery census (8 GI-gate + 7 IC-miss), + replacement give-ups, + the retire/reclaim census, + the install walk's GC-pending probe, + the per-retainer dead-MonoMethod catch, + the malformed-EH-clause decline, + the spin census, + the carry-list drop census, + the safepoint re-raise high-water, + the perm-unjittable pointer set, + the canon-substitution discriminator, + the two deterministic-compile-failure refusals, + the two LAZY_COLD reach counters, + the three VCALL_MEMO counters, + the leaf-inline admit, + the six freed-method-set counters, + the fixed-index JIT-slot census, + the island-entry stack/TLS probe, + the five worker-reuse counters, + the LAZY_COLD doomed-block reach, + the FRAME_ZERO skip census, + the slow-entry-while-live probe, + the two LAZY_COLD=2 reach splits, + the entry-adoption pair, + the six edge-sampler counters, + the placeholder-stray catch, + the late-sample drop */

/* Census counters — see the long note above mono_wasm_jit_liveness.
 *
 * THE GATE IS SPLIT, AND THE SPLIT IS THE POINT. The INSTANTIATION half below is unconditional; only
 * the ENTRY half (wj_census_entered_total, via mono_wasm_jit_census_note_entry) is still behind
 * MONO_WASM_JIT_ENTRYCENSUS, because that one costs a load+test at the interp->JIT boundary and so
 * cannot be on while timing. Instantiation is counted at the two instantiate_*_local choke points,
 * which run tens of thousands of times per run against a call that costs 29.4 us + 15.4 ns/byte
 * (R147) -- an atomic add there is unmeasurable, and it buys the one number this tree could not
 * previously read at all.
 *
 * Why that matters: WJC_ELAPSED_INSTANTIATION, which the `[wasm-jit time]` line prints as
 * `instantiate=`, is added at exactly ONE site (the compiling thread's validating instantiation, at
 * the bottom of mono_wasm_emit_method). Every per-worker instantiation done by admission -- i.e. the
 * entire cost this backend actually pays for being per-worker -- was charged here instead, behind a
 * knob that the measurement discipline says to leave off. So the per-worker instantiation bill had
 * never been measured on a shipped configuration. It is fields 8/10/13 of mono_wasm_jit_liveness,
 * which is documented as an always-on probe and now actually is one.
 *
 * FIRST READING, and it is why this was worth doing. 2026-09-12, wjbuild-p0-instcensus, full Minecraft
 * (worldwait, 1 run, --stats --dumps, boot + world.generate 95.3 s in its STALL mode + a 20 s in-game
 * window), read from the closing dumpWasmJit:
 *     registered      31,374 methods
 *     modules         17,249 distinct  (depcycles.py contracted nodes on the same run's WJ_GRAPH)
 *     instantiations  134,452          = 7.79 per MODULE, 4.29 per registered method
 *     inst_compile     4,908.4 ms      (the number this line used to print alone)
 *     inst_all        16,152.5 ms      = 3.29x that
 * So a module is instantiated on ~7.8 workers, and ~11.2 s per run of instantiation was invisible.
 * Single run, one workload, no spread -- it sizes the pool, it does not settle a comparison.
 *
 * PROCESS-WIDE ATOMICS, not just thread-locals, and that is forced rather than preferred: the worker
 * isolates whose numbers we want are pthreads parked in synchronous wasm, so CDP Runtime.evaluate never
 * returns for them (33 of 34 worker targets read "unreachable"). The same blocking is why a postMessage
 * relay (the unlanded SHARE_MODULES) cannot work: those workers never return to their event loop. Aggregating in C and reading the
 * total from the page target is the only reliable channel. These live in the wasm heap, which pthreads
 * share, so any thread's increment is visible.
 *
 * This used to be split by PATH -- an eager per-thread sweep (sync_thread), a direct-call backstop
 * (instantiate_fslot), and admit. BOTH OF THE FIRST TWO HAD NO CALLERS and have been deleted, so those
 * splits were structurally zero and the split itself was the finding: admit is the only path that ever
 * instantiates on another worker. A first attempt instrumented only sync_thread and read a flat zero at
 * 11,069 registered methods -- read at the time as "nothing is duplicated", when it actually meant the
 * instrumented path was dead. Hooking the two instantiate_*_local choke points is what made the total
 * unmissable, and it remains the right place. */
static gint32 wj_census_inst_total;   /* every successful instantiation, any path, any thread */
static gint32 wj_census_inst_admit;   /* via mono_wasm_jit_admit (per-worker, on demand at dispatch) */
static gint32 wj_census_entered_total;/* distinct (thread, e-slot) pairs actually entered */
/* gint32 MICROSECONDS, summed across every thread, and now accumulating unconditionally rather than only
 * under a knob -- so the overflow bound is worth stating once: 2^31 us is ~35.8 minutes of CUMULATIVE
 * cross-thread instantiation. A full measured run spends ~16 s (see the reading above), so the headroom is
 * ~130x and a session would have to be extraordinary to reach it. Widen this to gint64 before trusting it
 * on a soak; mono_wasm_jit_liveness returns int and would need a millisecond field either way. */
static gint32 wj_census_inst_us_total;/* microseconds spent instantiating, all threads */

/*
 * CAST-FAILURE DIAGNOSTIC (R302). `java.lang.ClassCastException: Arg_InvalidCastException` has been hitting ~3%
 * of recent runs, and is in the archive back to 2026-08-09, at a different site every time (R301). It has never
 * been diagnosed because the exception carries no type names: its message is a trimmed resource key. Every
 * NATIVE raise of InvalidCastException now calls this -- the wasm JIT's raise_corlib, the interpreter's
 * castclass/unbox failures, the castclass icalls, and llvmonly AOT's raise. Only the failure path pays.
 * FIRST CATCH (p25/c8, R302): site=interp-castclass in `RegularImmutableAsList.listIterator(int)` (shaded Guava in
 * an IKVM dynamic assembly) casting a correct `Iterators$10` to Mixin's `MixinCoprocessor$ProcessResult` -- the
 * TARGET class in the interpreter's data_items was wrong, not the object.
 *
 * Where the raiser has the operands, each NEW (site, object class, target class) prints once with a JS stack,
 * the object's real class, the target, the interp method, and whether `isinst` succeeds WHEN RE-ASKED: if it
 * does, the check that failed was wrong (a miscompile or a bad cache); if it does not, a wrong object reached
 * the cast. The JIT and AOT raises carry no operands, so the first 16 of those print by stack alone -- which
 * still names the JIT method from its name section. A healthy run raises some casts on purpose (Java code
 * that catches CCE), so a non-zero total is normal; read the classes.
 *
 * Pointers are range-checked before every dereference: the object may BE the bug (a stale reference), and a
 * trap here would turn a diagnostic into a worker death.
 */
#define WJ_CASTFAIL_SIGS 64
static gint32 wj_castfail_total, wj_castfail_sigs_used, wj_castfail_bare_printed;
static gpointer wj_castfail_sig [WJ_CASTFAIL_SIGS];

static gboolean
wj_castfail_in_heap (const void *p)
{
	uintptr_t u = (uintptr_t) p;
	return u >= 1024 && u < (uintptr_t) __builtin_wasm_memory_size (0) * 65536u;
}

static void
wj_castfail_class_name (MonoClass *k, char *buf, int n)
{
	const char *ns, *nm, *an = "?";
	MonoImage *img;
	if (!k) { g_snprintf (buf, n, "(none)"); return; }
	if (!wj_castfail_in_heap (k) || ((uintptr_t) k & 3)) { g_snprintf (buf, n, "(bad class %p)", k); return; }
	ns = m_class_get_name_space (k);
	nm = m_class_get_name (k);
	img = m_class_get_image (k);
	if (wj_castfail_in_heap (img) && wj_castfail_in_heap (img->assembly_name))
		an = img->assembly_name;
	g_snprintf (buf, n, "%s%s%s [%s] (%p)", wj_castfail_in_heap (ns) ? ns : "?",
		(wj_castfail_in_heap (ns) && *ns) ? "." : "", wj_castfail_in_heap (nm) ? nm : "?", an, k);
}

WJ_KEEPALIVE void
mono_wasm_jit_note_invalid_cast (const char *site, MonoObject *obj, MonoClass *klass, MonoMethod *method)
{
	MonoClass *from = NULL;
	MonoVTable *vt = NULL;
	gboolean print = FALSE;
	const char *recheck = "n/a";
	char fbuf [256], tbuf [256], line [1024];
	char *mname = NULL;
	int total = mono_atomic_inc_i32 (&wj_castfail_total);

	if (obj && wj_castfail_in_heap (obj) && !((uintptr_t) obj & 3)) {
		vt = obj->vtable;
		if (wj_castfail_in_heap (vt) && !((uintptr_t) vt & 3))
			from = vt->klass;
	}
	if (!obj && !klass) {
		print = mono_atomic_inc_i32 (&wj_castfail_bare_printed) <= 16;
	} else {
		gpointer sig = (gpointer) ((uintptr_t) site ^ (uintptr_t) from ^ ((uintptr_t) klass << 1));
		int i, n = MIN (mono_atomic_load_i32 (&wj_castfail_sigs_used), WJ_CASTFAIL_SIGS);
		for (i = 0; i < n; ++i)
			if (wj_castfail_sig [i] == sig)
				break;
		if (i == n) {
			int slot = mono_atomic_inc_i32 (&wj_castfail_sigs_used) - 1;
			if (slot < WJ_CASTFAIL_SIGS) {
				wj_castfail_sig [slot] = sig;
				print = TRUE;
			}
		}
	}
	if (!print)
		return;

	wj_castfail_class_name (from, fbuf, sizeof (fbuf));
	wj_castfail_class_name (klass, tbuf, sizeof (tbuf));
	if (method && wj_castfail_in_heap (method))
		mname = mono_method_get_full_name (method);
	g_snprintf (line, sizeof (line), "[wasm-jit castfail] #%d site=%s obj=%p vtable=%p from=%s to=%s method=%s",
		total, site, obj, vt, fbuf, tbuf, mname ? mname : "(see stack)");
	g_free (mname);
	EM_ASM ({ var l = Error.stackTraceLimit; Error.stackTraceLimit = 40; var s = (new Error ()).stack; Error.stackTraceLimit = l; console.log (UTF8ToString ($0) + " " + s); }, line);
	/* Where the object is and what its first words are: a reference that outlived a nursery collection points at
	 * whatever the nursery holds there now (a filler, another object, zeroes), and a value that was never a reference
	 * (a boolean returned by the wrong callee) is not in the heap at all. */
	if (obj) {
		int nshift = 0;
		size_t nsize = 0;
		uintptr_t nstart = (uintptr_t) mono_gc_get_nursery (&nshift, &nsize), o = (uintptr_t) obj;
		guint32 w [4] = { 0, 0, 0, 0 };
		gboolean readable = wj_castfail_in_heap (obj) && !(o & 3) && wj_castfail_in_heap ((guint8 *) obj + 16);
		if (readable)
			memcpy (w, obj, sizeof (w));
		printf ("[wasm-jit castfail] #%d object: %p %s, nursery %p +%u MiB (%s), words %x %x %x %x, collections minor %d major %d\n",
			total, obj, readable ? "readable" : "NOT a heap address", (void *) nstart, (guint32) (nsize >> 20),
			(o >= nstart && o < nstart + nsize) ? "INSIDE" : "outside", w [0], w [1], w [2], w [3],
			mono_gc_collection_count (0), mono_gc_collection_count (1));
	}
	/* MONO_WASM_JIT_CAST_DIAG: what an inline check of `to` reads, as it stands NOW. The emitted check compares
	 * from.supertypes [to.idepth - 1] with `to` (a sealed class: from itself), or tests bit to.iid of the vtable's
	 * interface bitmap under max_iid, with `to`, its idepth and its iid baked in when the method was compiled. A check
	 * that these values pass and that still raised was run on other values. Field reads only. */
	if (vt && from && klass && wj_castfail_in_heap (from) && wj_castfail_in_heap (klass)) {
		char sbuf [256];
		int td = m_class_get_idepth (klass), fd = m_class_get_idepth (from);
		MonoClass **fs = m_class_get_supertypes (from);
		MonoClass *at = (fs && wj_castfail_in_heap (fs) && td >= 1 && (td <= fd || td <= MONO_DEFAULT_SUPERTABLE_SIZE)) ? fs [td - 1] : NULL;
		guint32 iid = m_class_get_interface_id (klass);
		wj_castfail_class_name (at, sbuf, sizeof (sbuf));
		g_snprintf (line, sizeof (line), "[wasm-jit castfail] #%d state: site=%s from=%s to=%s | to idepth=%d iid=%u iface=%d sealed=%d rank=%d inited=%d | "
			"from idepth=%d supertypes[to.idepth-1]=%s vt.max_iid=%u bit=%d",
			total, site, fbuf, tbuf, td, iid, mono_class_is_interface (klass) ? 1 : 0, mono_class_is_sealed (klass) ? 1 : 0,
			(int) m_class_get_rank (klass), m_class_is_inited (klass) ? 1 : 0, fd, sbuf, (guint32) vt->max_interface_id,
			(mono_class_is_interface (klass) && wj_castfail_in_heap (vt->interface_bitmap)) ? (MONO_VTABLE_IMPLEMENTS_INTERFACE (vt, iid) ? 1 : 0) : -1);
		/* printf, not console.log: a harness that taps only the page's console (j2d/run) still gets the two classes */
		printf ("%s\n", line);
	}
	/* AFTER the line is out: isinst walks the object's class hierarchy, and if the object is stale that walk
	 * can trap -- which must not take the line above with it. */
	if (from && klass && wj_castfail_in_heap (from) && wj_castfail_in_heap (klass)) {
		ERROR_DECL (error);
		recheck = mono_object_isinst_checked (obj, klass, error) ? "isinst NOW SUCCEEDS -- the failed check was wrong" : "isinst fails -- the object is not a `to`: either a wrong object, or the cast names the wrong class (compare `to` with the method)";
		mono_error_cleanup (error);
		g_snprintf (line, sizeof (line), "[wasm-jit castfail] #%d recheck: %s", total, recheck);
		printf ("%s\n", line);
	}
}

/* MONO_WASM_JIT_CAST_UNFINISHED: a castclass or isinst is being compiled whose class is a TypeBuilder's that CreateType
 * has not completed (type-checking.c wj_cast_target_unfinished). Counted at either knob value, and the first 32 print:
 * with the knob off these are the sites whose inline check bakes a depth that the class's finish will change. Called
 * inside a compile section: field reads only, no name resolution. */
void mono_wasm_jit_note_cast_unfinished (MonoMethod *method, int tier, MonoClass *klass, gboolean isinst, gboolean checked_at_run_time);
void
mono_wasm_jit_note_cast_unfinished (MonoMethod *method, int tier, MonoClass *klass, gboolean isinst, gboolean checked_at_run_time)
{
	extern gint32 mono_wasm_jit_cast_unfinished_sites;
	char kbuf [256], pbuf [256], mbuf [256];
	MonoClass *k = klass;
	int n = mono_atomic_inc_i32 (&mono_wasm_jit_cast_unfinished_sites);

	if (n > 32)
		return;
	while (k && m_class_get_rank (k))
		k = m_class_get_element_class (k);
	wj_castfail_class_name (k, kbuf, sizeof (kbuf));
	wj_castfail_class_name (k ? m_class_get_parent (k) : NULL, pbuf, sizeof (pbuf));
	wj_castfail_class_name (method ? method->klass : NULL, mbuf, sizeof (mbuf));
	printf ("[wasm-jit cast-unfinished] #%d %s of %s (rank %d) in %s:%s tier %d -- the class is an unfinished TypeBuilder: "
		"parent now %s, depth now %d, sealed=%d iface=%d; %s\n", n, isinst ? "isinst" : "castclass", kbuf,
		klass ? (int) m_class_get_rank (klass) : 0, mbuf, (method && wj_castfail_in_heap (method->name)) ? method->name : "?", tier,
		pbuf, k ? (int) m_class_get_idepth (k) : -1, (k && mono_class_is_sealed (k)) ? 1 : 0, (k && mono_class_is_interface (k)) ? 1 : 0,
		checked_at_run_time ? "checked at run time" : "INLINE check (MONO_WASM_JIT_CAST_UNFINISHED=0)");
}

/* One successful module instantiation on this thread, `ms` being the WebAssembly.Module+Instance time
 * the EM_ASM measured. Unconditional -- see the gate-split note above. A batched module counts ONCE,
 * not once per member: the WebAssembly.Instance and its export JSFunctions are what a batch amortizes,
 * and counting n here would hide exactly the win batching is supposed to deliver. */
#define WJ_CENSUS_NOTE_INSTANTIATE(ms) do {                                             \
		mono_atomic_inc_i32 (&wj_census_inst_total);                            \
		mono_atomic_add_i32 (&wj_census_inst_us_total, (gint32) ((ms) * 1000.0)); \
	} while (0)

/* GC-SAFE AROUND THE JS CALL. `new WebAssembly.Module` + `new WebAssembly.Instance` is a long synchronous
 * call with no safepoint in it, and until now it ran GC-UNSAFE -- so a worker inside one could not answer a
 * suspend request, and a fleet of them doing it at once could not answer at all. That is not hypothetical:
 * it is `WAITING for 1 threads, got 0 suspended` / `suspend_thread suspend took 20001 ms` and 90 s of
 * silent boot (R162 addendum, recorded at wj_batch_rollback). Under FULL cooperative suspend -- which this
 * build uses, ENABLE_COOP_SUSPEND=1 in the generated config.h, asserted by mono_threads_suspend_init -- a
 * thread in STATE_BLOCKING is treated as ALREADY SUSPENDED at zero rendezvous cost and only blocks on its
 * way back out. Which is exactly the shape wanted for a 29.4 us + 15.4 ns/byte call.
 *
 * The region covers the WHOLE EM_ASM so both wasmTable.set calls land inside one blocking window; the
 * slot-installed marking and the census stay outside, after.
 *
 * SUSPENDABILITY THIS ADMITS, DELIBERATELY. The thread becomes suspendable while wj_desc_state[desc] == 1
 * (visiting) and possibly while holding the wj_compiling CAS. Both were already true -- a compile runs
 * cctors, which interpret, which poll -- and all admission state is __thread, so a suspension here is
 * observationally identical to one at a poll inside the same DFS. wj_compiling is a NON-BLOCKING CAS and
 * every other compiler try-locks, so nothing can wait on it. No caller holds the loader lock across the
 * call either: mono_wasm_emit_method instantiates BEFORE mono_wasm_jit_register takes it, and both
 * mono_wasm_jit_admit and mono_wasm_jit_rebatch are lock-free here. So this strictly removes a reason to
 * block STW and adds no lock-ordering edge.
 *
 * WHY THE STATE TEST RATHER THAN A BARE MONO_ENTER_GC_SAFE. DO_BLOCKING is legal only from STATE_RUNNING
 * and STATE_ASYNC_SUSPEND_REQUESTED (mono-threads-state-machine.c: "Blocking is not nestable"); every
 * other state is mono_fatal_with_history, a hard abort, and one MONO forced abort wedges a whole batch.
 * All four call sites are reached GC-unsafe today and no JS export reaches them, so the else arm should
 * never run -- WJC_JS_BLOCKING_SKIPPED exists to say so out loud rather than to be trusted silently. */
#if MONO_WASM_REALM_SHARED
/* Coop threads: nobody waits for this one (it is the only one running), and a GC-safe exit in the middle of an admission
 * could give the CPU to a thread that would see it half done. */
#define WJ_JS_BLOCKING_BEGIN(cookie, sd, entered) gboolean entered = FALSE; (void) entered
#define WJ_JS_BLOCKING_END(cookie, sd, entered) do { } while (0)
#else
#define WJ_JS_BLOCKING_BEGIN(cookie, sd, entered)                                       \
	MONO_STACKDATA (sd);                                                            \
	gpointer cookie = NULL;                                                         \
	gboolean entered = FALSE;                                                       \
	do {                                                                            \
		MonoThreadInfo *__wj_ti = mono_thread_info_current_unchecked ();        \
		int __wj_st = __wj_ti ? mono_thread_info_current_state (__wj_ti) : -1;  \
		if (G_LIKELY (__wj_st == STATE_RUNNING ||                               \
			      __wj_st == STATE_ASYNC_SUSPEND_REQUESTED)) {              \
			cookie = mono_threads_enter_gc_safe_region_internal (&sd);      \
			entered = TRUE;                                                 \
		} else {                                                                \
			mono_wasm_jit_counters [WJC_JS_BLOCKING_SKIPPED]++;             \
		}                                                                       \
	} while (0)

#define WJ_JS_BLOCKING_END(cookie, sd, entered)                                         \
	do {                                                                            \
		if (G_LIKELY (entered))                                                 \
			mono_threads_exit_gc_safe_region_internal (cookie, &sd);        \
	} while (0)
#endif

/* MONO_WASM_JIT_OUTLINE_CENSUS totals (plan velvety-cocke phase 0), filled by wj_oc_census in mini-wasm-emitter.inc and
 * printed by mono_wasm_jit_dump_stats. Plain adds from every compiling worker, like the counters. First index: 0 tier 1,
 * 1 tier 2. A region is "ok" when phase 1's rules would outline it; params and caps are not rules yet. */
enum { WJ_OC_OK, WJ_OC_R_CLAUSE, WJ_OC_R_END, WJ_OC_R_TERMINAL, WJ_OC_R_EDGE, WJ_OC_R_EXITS, WJ_OC_R_LABEL, WJ_OC_NREASON };
static const char *const wj_oc_reason_name [WJ_OC_NREASON] = { "ok", "clause", "end", "terminal", "edge", "exits", "label" };
#define WJ_OC_NSZ 13   /* region bytes: <8, 8-15, 16-31, ..., 8K-16K, >=16K */
#define WJ_OC_NPB 9    /* live-ins: 0, 1, 2, 3-4, 5-8, 9-16, 17-24, 25-32, >32 */
#define WJ_OC_NRB 7    /* live-outs: 0, 1, 2, 3-4, 5-8, 9-16, >16 */
#define WJ_OC_NT 5     /* projection thresholds: an ok region moves when bytes >= T and bytes > its stub */
static const int wj_oc_thresh [WJ_OC_NT] = { 0, 32, 64, 128, 256 };
static const char *const wj_oc_pb_name [WJ_OC_NPB] = { "0", "1", "2", "3-4", "5-8", "9-16", "17-24", "25-32", ">32" };
static const char *const wj_oc_rb_name [WJ_OC_NRB] = { "0", "1", "2", "3-4", "5-8", "9-16", ">16" };
static gint64 wj_oc_sz [2][2][WJ_OC_NSZ][3];          /* ok: [tier][has a call][size] {n, bytes, stub bytes} */
static gint64 wj_oc_pb [2][WJ_OC_NSZ][WJ_OC_NPB][2];  /* ok, liveness run: [tier][size][live-ins] {n, bytes} */
static gint64 wj_oc_rb [2][WJ_OC_NSZ][WJ_OC_NRB][2];  /* ok, liveness run: [tier][size][live-outs] {n, bytes} */
static gint64 wj_oc_why [2][WJ_OC_NREASON][2];        /* every region: [tier][reason] {n, bytes} */
static gint64 wj_oc_seed [2][8][2];                   /* ok: [tier][seed mask: 1 out_of_line, 2 doomed, 4 never ran] {n, bytes} */
static gint64 wj_oc_prof [2][7][2];                   /* tier-2 blocks: [statically cold][no IL, no flag found, never ran at its
                                                       * own start, never ran by containment, never ran by inference, ran at
                                                       * its own start, ran by containment] {n, bytes} -- see wj_oc_regions */
static gint64 wj_s2_bb_emitted;                       /* MONO_WASM_JIT_S2_BB flags emitted (wj_s2_bb_flag) */
static gint64 wj_prof_hint [4];                       /* S2_BB=2: profile hints, tier-2 bodies, never-ran blocks, blocks */
static gint64 wj_oc_proj [2][WJ_OC_NT][2];            /* [tier][T] {body bytes, projected main-function bytes} */
static gint64 wj_oc_capfit [WJ_OC_NT];                /* tier-2 bodies over T2_MAX_BODY whose largest function would fit */
enum { WJ_OC_M_METHODS, WJ_OC_M_WITH, WJ_OC_M_REGIONS, WJ_OC_M_COLD, WJ_OC_M_UNREACHED, WJ_OC_M_NOLIVE, WJ_OC_M_ENSURE,
       WJ_OC_M_THROWBR, WJ_OC_M_IN_ARG, WJ_OC_M_IN_FRAME, WJ_OC_M_IN_VALUE, WJ_OC_M_CAPPED, WJ_OC_NMISC };
static gint64 wj_oc_misc [2][WJ_OC_NMISC];

static int
wj_oc_szb (guint32 bytes)
{
	int b = 0;
	if (bytes < 8)
		return 0;
	while ((bytes >> (b + 4)) && b < WJ_OC_NSZ - 2)
		b++;
	return b + 1;   /* 8-15 -> 1, 16-31 -> 2, ..., >=16K -> 12 */
}

static void
wj_oc_dump (void)
{
	int t, c, z, k;
	extern int mono_wasm_jit_outline_census;
	if (!mono_wasm_jit_outline_census)
		return;
	for (t = 0; t < 2; ++t) {
		gint64 *m = wj_oc_misc [t];
		printf ("[wasm-jit outline-census] t%d methods=%lld with_regions=%lld regions=%lld cold_blocks=%lld unreached=%lld"
			" nolive=%lld | ok: ensure=%lld throwbr=%lld live-ins arg=%lld frame=%lld value=%lld\n", t + 1,
			(long long) m [WJ_OC_M_METHODS], (long long) m [WJ_OC_M_WITH], (long long) m [WJ_OC_M_REGIONS],
			(long long) m [WJ_OC_M_COLD], (long long) m [WJ_OC_M_UNREACHED], (long long) m [WJ_OC_M_NOLIVE],
			(long long) m [WJ_OC_M_ENSURE], (long long) m [WJ_OC_M_THROWBR], (long long) m [WJ_OC_M_IN_ARG],
			(long long) m [WJ_OC_M_IN_FRAME], (long long) m [WJ_OC_M_IN_VALUE]);
		printf ("[wasm-jit outline-census] t%d regions by verdict (n/bytes):", t + 1);
		for (k = 0; k < WJ_OC_NREASON; ++k)
			printf (" %s=%lld/%lld", wj_oc_reason_name [k], (long long) wj_oc_why [t][k][0], (long long) wj_oc_why [t][k][1]);
		printf (" | ok by seed (1 out_of_line, 2 doomed, 4 never ran at tier 1):");
		for (k = 1; k < 8; ++k)
			if (wj_oc_seed [t][k][0])
				printf (" %d=%lld/%lld", k, (long long) wj_oc_seed [t][k][0], (long long) wj_oc_seed [t][k][1]);
		printf ("\n");
		printf ("[wasm-jit outline-census] t%d projection (T: body bytes -> main-function bytes):", t + 1);
		for (k = 0; k < WJ_OC_NT; ++k)
			printf (" %d: %lld -> %lld", wj_oc_thresh [k], (long long) wj_oc_proj [t][k][0], (long long) wj_oc_proj [t][k][1]);
		printf ("\n");
		for (c = 0; c < 2; ++c)
			for (z = 0; z < WJ_OC_NSZ; ++z)
				if (wj_oc_sz [t][c][z][0])
					printf ("[wasm-jit outline-census] t%d size %s %d+ n=%lld bytes=%lld stub=%lld\n", t + 1, c ? "call" : "nocall",
						z ? 1 << (z + 2) : 0, (long long) wj_oc_sz [t][c][z][0], (long long) wj_oc_sz [t][c][z][1],
						(long long) wj_oc_sz [t][c][z][2]);
		for (z = 0; z < WJ_OC_NSZ; ++z)
			for (k = 0; k < WJ_OC_NPB; ++k)
				if (wj_oc_pb [t][z][k][0])
					printf ("[wasm-jit outline-census] t%d ins %d+ in=%s n=%lld bytes=%lld\n", t + 1, z ? 1 << (z + 2) : 0,
						wj_oc_pb_name [k], (long long) wj_oc_pb [t][z][k][0], (long long) wj_oc_pb [t][z][k][1]);
		for (z = 0; z < WJ_OC_NSZ; ++z)
			for (k = 0; k < WJ_OC_NRB; ++k)
				if (wj_oc_rb [t][z][k][0])
					printf ("[wasm-jit outline-census] t%d outs %d+ out=%s n=%lld bytes=%lld\n", t + 1, z ? 1 << (z + 2) : 0,
						wj_oc_rb_name [k], (long long) wj_oc_rb [t][z][k][0], (long long) wj_oc_rb [t][z][k][1]);
	}
	{ extern int mono_wasm_jit_s2_bb;
	  if (mono_wasm_jit_s2_bb)
		for (c = 0; c < 2; ++c)
			printf ("[wasm-jit outline-census] t2 blocks by tier-1 flag (n/bytes; %lld flags emitted), %s: no-il=%lld/%lld"
				" no-flag=%lld/%lld never-ran=%lld/%lld never-ran-contained=%lld/%lld never-ran-inferred=%lld/%lld"
				" ran=%lld/%lld ran-contained=%lld/%lld\n",
				(long long) wj_s2_bb_emitted, c ? "statically cold" : "not statically cold",
				(long long) wj_oc_prof [c][0][0], (long long) wj_oc_prof [c][0][1], (long long) wj_oc_prof [c][1][0],
				(long long) wj_oc_prof [c][1][1], (long long) wj_oc_prof [c][2][0], (long long) wj_oc_prof [c][2][1],
				(long long) wj_oc_prof [c][3][0], (long long) wj_oc_prof [c][3][1], (long long) wj_oc_prof [c][4][0],
				(long long) wj_oc_prof [c][4][1], (long long) wj_oc_prof [c][5][0], (long long) wj_oc_prof [c][5][1],
				(long long) wj_oc_prof [c][6][0], (long long) wj_oc_prof [c][6][1]); }
	printf ("[wasm-jit outline-census] t2 over the cap: %lld; would fit (largest function + the module's other bytes) at T=",
		(long long) wj_oc_misc [1][WJ_OC_M_CAPPED]);
	for (k = 0; k < WJ_OC_NT; ++k)
		printf ("%s%d: %lld", k ? " " : "", wj_oc_thresh [k], (long long) wj_oc_capfit [k]);
	printf ("\n");
}

/* tiering.c's body-swap census. Declared here rather than including interp/tiering.h, which is an
 * interpreter-private header. */
extern gint32 mono_interp_relink_replaced, mono_interp_relink_late;
extern gint32 mono_interp_relink_untouched, mono_interp_relink_rejected;
extern gint32 mono_interp_relink_bail_cleared, mono_interp_relink_refreshed;

static const char *wj_opname (int op);   /* mini-wasm-ir.inc; [wasm-jit chadep] names opcodes */

EMSCRIPTEN_KEEPALIVE void
mono_wasm_jit_dump_stats (void)
{
	/* BUILD MARKER. deploy.sh proves a fresh runtime is in front of the browser by grepping the SERVED
	 * bytes for a string constant, and a refactor that adds no string has nothing to prove itself with --
	 * a static function's name can be inlined away and then never appears in the name section. This line
	 * exists for that, and it is printed rather than merely declared so it cannot be dropped as unused.
	 * Bump the tag whenever a runtime change needs to be provably deployed. */
	printf ("[wasm-jit build] wjbuild-parity-u3\n");
	printf ("[wasm-jit stats] registered=%lld bailed=%lld invalid=%lld invoked=%lld residual=%lld fastvcall=%lld (counting %s)\n",
		WJC_(WJC_REGISTERED), WJC_(WJC_BAILED), WJC_(WJC_INVALID),
		WJC_(WJC_INVOKE), WJC_(WJC_RESIDUAL), WJC_(WJC_FASTVCALL),
		mono_wasm_jit_stats ? "on" : "OFF — set MONO_WASM_JIT_STATS=1");
	/* TWO INSTANTIATION NUMBERS, AND THEY ANSWER DIFFERENT QUESTIONS -- this line used to print only the
	 * first under the bare label `instantiate=`, which read as the tier's whole instantiation bill and is
	 * not remotely that.
	 *
	 *   inst_compile = WJC_ELAPSED_INSTANTIATION, added at ONE site (mono_wasm_emit_method's validating
	 *                  instantiation on whichever worker won the compile). One per METHOD.
	 *   inst_all     = every instantiation on every worker, including the per-worker ones admission does
	 *                  on demand -- i.e. the cost of the table being per-worker. One per (worker, MODULE).
	 *
	 * inst_all/modules near 1.0 means no per-worker duplication to remove; N means every module is being
	 * instantiated on ~N threads. Compare `modules` against `registered` on the stats line above, not
	 * against attempts: a batched module is one instantiation for n methods, deliberately.
	 *
	 * inst_all is stats-INDEPENDENT (mono_wasm_jit_liveness fields 8/13), so it is the only one of the
	 * two that is also readable in a clean timing run. */
	printf ("[wasm-jit time] gen=%.1fms inst_compile=%.1fms inst_all=%.1fms modules=%d attempts=%lld bytes=%lld\n",
		(double) WJC_(WJC_ELAPSED_GENERATION) / 1000.0, (double) WJC_(WJC_ELAPSED_INSTANTIATION) / 1000.0,
		(double) wj_census_inst_us_total / 1000.0, wj_census_inst_total,
		WJC_(WJC_COMPILE_ATTEMPTS), WJC_(WJC_BYTES_GENERATED));
	/* "island" is the name the threshold compile keeps from before R366: attempt/completed are threshold-reached roots
	 * compiled ALONE now, promoted_up the promote queue's (Lever A); nothing is pulled down into a caller any more. */
	printf ("[wasm-jit island] attempt=%lld completed=%lld promoted_up=%lld\n",
		WJC_(WJC_ISLAND_ATTEMPT), WJC_(WJC_ISLAND_COMPLETED), WJC_(WJC_PROMOTED_UP));
	/* A retriable compile result retries a full threshold later (WJC_PARKED kept its name; nothing parks on a callee
	 * since R367). Should be small: nothing blocks on a callee any more. */
	printf ("[wasm-jit retry] retriable=%lld\n", WJC_(WJC_PARKED));
	printf ("[wasm-jit vcall] ic_hit=%lld ic_miss=%lld vfast_had=%lld vfast_new=%lld vfb_thresh=%lld vfb_perm=%lld\n",
		WJC_(WJC_VIC_HIT), WJC_(WJC_VIC_MISS), WJC_(WJC_VFAST_HAD), WJC_(WJC_VFAST_NEW),
		WJC_(WJC_VFB_THRESH), WJC_(WJC_VFB_PERM));
	/* vfb_thresh split by the target's slot state. cold = still counting (interp is the right answer);
	 * retry = a retriable result or compile-lock contention; notlive = compiled, but admit_live said no on
	 * THIS worker. (A fourth arm, parked, went with the islands, R368.)
	 *
	 * THE FOURTH ARM IS LOAD-BEARING AND USED TO BE MISSING HERE. WJC_VFB_NOTLIVE was added after this
	 * line and only reached the R166 split further down, so this printf advertised a three-way identity
	 * that stopped holding the day the fourth arm appeared -- and notlive is the arm that carried R244's
	 * 14-23M/run regression. Keep all four here, or delete the "sum should equal" claim. */
	printf ("[wasm-jit vfb] cold=%lld retry=%lld notlive=%lld (sum should equal vfb_thresh=%lld)\n",
		WJC_(WJC_VFB_COLD), WJC_(WJC_VFB_RETRY), WJC_(WJC_VFB_NOTLIVE),
		WJC_(WJC_VFB_THRESH));
	printf ("[wasm-jit vperm] aot=%lld eh=%lld ldaddr=%lld lcompare=%lld sig=%lld byref=%lld gshared=%lld rgctx=%lld sync=%lld eh_other=%lld other_opcode=%lld other=%lld\n",
		WJC_(WJC_VPERM_AOT), WJC_(WJC_VPERM_EH), WJC_(WJC_VPERM_LDADDR), WJC_(WJC_VPERM_LCMP),
		WJC_(WJC_VPERM_SIG), WJC_(WJC_VPERM_BYREF), WJC_(WJC_VPERM_GSHARED), WJC_(WJC_VPERM_RGCTX), WJC_(WJC_VPERM_SYNC), WJC_(WJC_VPERM_EHOTHER),
		WJC_(WJC_VPERM_OTHEROP), WJC_(WJC_VPERM_OTHER));
	printf ("[wasm-jit aotroute] aot_routed=%lld interp_routed=%lld vcall_aot_fast=%lld\n",
		WJC_(WJC_AOT_ROUTED), WJC_(WJC_INTERP_ROUTED), WJC_(WJC_VCALL_AOT_FAST));
	/* eslot_residual is the subset of interp_routed that skipped interp_entry entirely: interp_routed counts
	 * the crossing, this counts the ones that took the short way in. */
	printf ("[wasm-jit eslot] eslot_residual=%lld (of interp_routed=%lld) entry_slot_stale=%lld\n",
		WJC_(WJC_ESLOT_RESIDUAL), WJC_(WJC_INTERP_ROUTED), WJC_(WJC_ENTRY_SLOT_STALE));
	/* The three causes wj_admit_dependencies used to collapse into one UNGATED printf whose name walk
	 * trapped (R231). Non-zero is normal -- the refusal is recoverable and the next dispatch retries;
	 * what matters is WHICH cause dominates, which is why they are split rather than summed. */
	printf ("[wasm-jit abimismatch] unregistered=%lld chunk_missing=%lld sig_hash=%lld identity=%lld\n",
		WJC_(WJC_ABI_MISMATCH_UNREG), WJC_(WJC_ABI_MISMATCH_CHUNK), WJC_(WJC_ABI_MISMATCH_SIG),
		WJC_(WJC_ABI_MISMATCH_IDENT));
	/* Separate line because it is NOT an ABI disagreement: every hash and identity check passed and the
	 * slot simply was not installed. Non-zero here is the `function signature mismatch` class. */
	printf ("[wasm-jit admitlive] dep_not_live=%lld (cycle=%lld pending=%lld)\n",
		WJC_(WJC_ADMIT_DEP_NOT_LIVE), WJC_(WJC_ADMIT_DEP_NOT_LIVE_CYCLE), WJC_(WJC_ADMIT_DEP_NOT_LIVE_PENDING));
	/* R245: the rest of the admission refusal routes, which had no counters. `cycle` above plus these
	 * must account for every `return 0` on the path; if dep_not_live no longer equals cycle+pending, or
	 * the admit0 propagation count is wildly larger than the sum of the root causes, a route has been
	 * added without a counter again -- which is exactly how R244's regression stayed invisible. */
	printf ("[wasm-jit admitroutes] dep_admit0=%lld bad_id=%lld no_entry=%lld permfail=%lld state3=%lld"
		" batch_raced=%lld\n",
		WJC_(WJC_ADMIT_DEP_ADMIT0), WJC_(WJC_ADMIT_BAD_ID), WJC_(WJC_ADMIT_NO_ENTRY),
		WJC_(WJC_ADMIT_PERMFAIL), WJC_(WJC_ADMIT_STATE3), WJC_(WJC_ADMIT_BATCH_RACED));
	/* The IKVM body-swap edge. relink counters live in tiering.c and had NO reporting surface at all
	 * until R249 -- they were incremented and never read, which is how "generation 1's permanent bail
	 * is inherited by generation 2" survived. bail_cleared counts methods that got a second verdict. */
	printf ("[wasm-jit relink] replaced=%d late=%d untouched=%d rejected=%d bail_cleared=%d refreshed=%d jitted_knob=%d\n",
		mono_interp_relink_replaced, mono_interp_relink_late, mono_interp_relink_untouched,
		mono_interp_relink_rejected, mono_interp_relink_bail_cleared, mono_interp_relink_refreshed,
		mono_wasm_jit_relink_jitted);
	/* Islands started by the promotion drain rather than a threshold crossing. The drain runs on EVERY
	 * safe point with a FRESH budget per queue entry (up to promotion_drain x island_budget force
	 * compiles from one safe point), and none of it reached WJC_ISLAND_ATTEMPT before this. */
	/* once_skip (ungated): promotions refused because the caller had been entered only once (R493). */
	printf ("[wasm-jit islanddrain] attempt=%lld completed=%lld  cycle_break_install=%lld cycle_break_fail=%lld once_skip=%lld\n",
		WJC_(WJC_ISLAND_DRAIN_ATTEMPT), WJC_(WJC_ISLAND_DRAIN_COMPLETED),
		WJC_(WJC_CYCLE_BREAK_INSTALL), WJC_(WJC_CYCLE_BREAK_FAIL), WJC_(WJC_PROMOTE_ONCE_SKIP));
	/* js_blocking_skipped MUST BE 0. Non-zero means some caller now reaches instantiation from managed
	 * code already in a coop BLOCKING state, so that instantiation blocked STW exactly as it did before
	 * this change -- correct, merely slow, and the fix is MONO_ENTER_GC_UNSAFE at that caller's P/Invoke
	 * boundary. Printed unconditionally, and counted ungated, because a clean timing run is where it
	 * matters and --stats is off there. */
	printf ("[wasm-jit gcstate] js_blocking_skipped=%lld (must be 0)  jitmm_uninit=%lld (must be 0 -- the interp_code_hash publish race)"
		"  publish_no_imethod=%lld  dangling: method=%lld jitmm=%lld\n",
		WJC_(WJC_JS_BLOCKING_SKIPPED), WJC_(WJC_JITMM_UNINIT), WJC_(WJC_PUBLISH_NO_IMETHOD),
		WJC_(WJC_DANGLING_METHOD), WJC_(WJC_DANGLING_JITMM));
	/* THE DEAD-METHOD CATCH, ATTRIBUTED. `seen` is the denominator and the liveness check on the guards
	 * themselves: seen=0 means they never ran and every zero below is meaningless. A NON-ZERO catch is
	 * the healthy reading -- each one is a `loader.c:1826` assert or a mono_signature_to_name OOB that
	 * did not happen -- and WHICH site is non-zero is the root cause, because the fix differs per
	 * retainer (R273, DANGLING-MONOMETHOD.md). */
	printf ("[wasm-jit badmeth] seen=%lld (0 => guards never ran)  caught: peek=%lld registry=%lld profile=%lld canon=%lld\n",
		WJC_(WJC_BADMETH_SEEN), WJC_(WJC_BADMETH_PEEK), WJC_(WJC_BADMETH_REGISTRY),
		WJC_(WJC_BADMETH_PROFILE), WJC_(WJC_BADMETH_CANON));
	/*
	 * WJ_PERMSET -- the retained-MonoMethod* exposure, after removing the dereference rather than
	 * guarding it.
	 *
	 * mono_wasm_jit_callee_perm_unjittable needed ONE BIT and reached it through four dereferences of a
	 * pointer the emitter does not own; that site aborted the process twice, from two different hazards,
	 * and `peek' fixed only the first. The bit is now RECORDED where it becomes true and answered by
	 * pointer comparison, which never dereferences.
	 *
	 * HOW TO READ IT, in this order -- the first row is the liveness check and the rest are meaningless
	 * without it:
	 *   adds=0    the set is never populated: the insert is not where the fact becomes true. Everything
	 *             else on this line is then uninterpretable, and this is the likely implementation error.
	 *   hits      predicate answers served WITHOUT a dereference. Not a fault count -- most are live
	 *             methods -- it is the size of the exposure that no longer exists.
	 *   full      MUST be 0. Non-zero means the set stopped answering and the predicate silently fell
	 *             back to "not permanently un-JITtable", i.e. a codegen difference presenting as a
	 *             mysterious regression.
	 *   stale     the append-only set handing out a false positive, from the one path that can clear a
	 *             permanent bail (tiering.c's RELINK_BAIL_CLEARED arm, which R252 measured at 0). Costs
	 *             one call edge an interp transition. Counted so the design rests on a reading rather
	 *             than on someone else's measurement.
	 *
	 * canon_subst is the DISCRIMINATOR from DANGLING-MONOMETHOD.md: emit-time callees substituted out of
	 * wj_sync_inner_canon, the process-lifetime table that never removes an entry. It says whether fixing
	 * the predicate left the real retainer in place, and therefore whether the expensive fix (purging on
	 * mono_mem_manager_free) is justified -- it is much cheaper than that fix and must be read first.
	 */
	printf ("[wasm-jit permset] adds=%lld (0 => never populated) hits=%lld full=%lld stale=%lld | canon_subst=%lld\n",
		WJC_(WJC_PERM_SET_ADDS), WJC_(WJC_PERM_SET_HITS), WJC_(WJC_PERM_SET_FULL),
		WJC_(WJC_PERM_SET_STALE), WJC_(WJC_CANON_SUBSTITUTED));
	/* Separate line, separate mechanism: badmeth is a DEAD POINTER, this is a LIVE method whose clause
	 * table is inconsistent with its own body. Non-zero means mark_bb_in_region declined a method that
	 * would previously have aborted the process -- run with MONO_WASM_JIT_VERBOSE=1 to get the name. */
	/* WJ_DEADCLAUSE_SKIP is the DEPLOY MARKER for the build that added compute_bb_regions' dead-clause
	 * guard. It has to be distinct from WASM_JIT_BAD_EH_CLAUSE: that string already shipped in the
	 * decline-only build whose zip was staged, so grepping for it would pass against either. */
	printf ("[wasm-jit badeh] WJ_DEADCLAUSE_SKIP bad_offsets=%lld (LIVE clause naming a missing bblock; counts OFFSETS not methods -- up to 3 per clause; verbose=1 names them)\n",
		WJC_(WJC_BAD_EH_CLAUSE));
	/* drain_threads is the load-bearing one: a rendezvous that reaches only the thread that called it is
	 * not a rendezvous. Expect drains ~= count x drain_threads. */
	/* THE IDENTITY, WITH `capped` AS A TERM -- it was missing and the line printed a sum that did not
	 * hold: drained 930 against parts 208, the 722 difference being exactly the cap refusals, which are
	 * counted after DRAINED is bumped. A dump whose own total contradicts its own body is this file's
	 * documented signature for a broken census, and it was printing one.
	 *
	 * COMPILED must also equal REPUBLISHED + NO_RENDEZVOUS. When it did not -- 2,976 republished against
	 * 200 compiled -- that was not a counting error but a BUFFER OVERRUN in the batch array.
	 *
	 * `rereg` is WJC_FSLOT_REREGISTER, and it is HERE because it is the only way to see that the slot pin
	 * held. A re-emit re-registers the SAME method on the SAME f-slot, so it takes the re-registration
	 * arm rather than FSLOT_COLLISION; if rereg does not track COMPILED, the pin did not stick and the
	 * re-emits landed on FRESH pairs -- which is R170's failure exactly (REEMIT_SLOT_MOVED x20), is
	 * invisible in every other counter, and silently leaks two table entries per method. The counter was
	 * bumped and printed NOWHERE before this, so that check could not be made at all. */
	/* Re-emitted bodies against the run-wide census on the line above: emitted/sites is the coverage
	 * comparison R179 made, and no_fslot is the one R259 says gates everything -- if re-emission works,
	 * that share should be much lower here than run-wide, because the callees have since compiled. */
	{
		long long rs = WJC_(WJC_REEMIT_SITE), re_ = WJC_(WJC_REEMIT_EMITTED);
		printf ("[wasm-jit reemit-devirt] sites=%lld emitted=%lld no_rec=%lld no_fslot=%lld -> coverage %.1f%% (run-wide is on the devirt line)\n",
			rs, re_, WJC_(WJC_REEMIT_NO_REC), WJC_(WJC_REEMIT_NO_FSLOT),
			rs ? 100.0 * (double) re_ / (double) rs : 0.0);
	}
	printf ("[wasm-jit reemit] queued=%lld dedup=%lld mdone=%lld qfull=%lld | drained=%lld = compiled %lld + busy %lld (giveup %lld) + failed %lld + refused %lld + gone %lld + capped %lld + knob_off %lld + deferred %lld | republished=%lld no_rv=%lld sites=%lld rereg=%lld slot_moved=%lld (knob=%d misses=%d batch=%d interval=%dms max=%d)\n",
		WJC_(WJC_REEMIT_QUEUED), WJC_(WJC_REEMIT_DEDUP), WJC_(WJC_REEMIT_METHOD_DONE),
		WJC_(WJC_REEMIT_QFULL), WJC_(WJC_REEMIT_DRAINED),
		WJC_(WJC_REEMIT_COMPILED), WJC_(WJC_REEMIT_BUSY), WJC_(WJC_REEMIT_BUSY_GIVEUP),
		WJC_(WJC_REEMIT_FAILED),
		WJC_(WJC_REEMIT_REFUSED), WJC_(WJC_REEMIT_GONE), WJC_(WJC_REEMIT_CAPPED),
		WJC_(WJC_REEMIT_KNOB_OFF), WJC_(WJC_REEMIT_DEFERRED), WJC_(WJC_REEMIT_REPUBLISHED),
		WJC_(WJC_REEMIT_NO_RENDEZVOUS), WJC_(WJC_REEMIT_SITE), WJC_(WJC_FSLOT_REREGISTER), WJC_(WJC_REEMIT_SLOT_MOVED),
		mono_wasm_jit_reemit, mono_wasm_jit_reemit_misses,
		mono_wasm_jit_reemit_batch, mono_wasm_jit_reemit_interval, mono_wasm_jit_reemit_max);
	/* The admission DFS's own depth. Printed next to re-emission because that is what moves it: see
	 * WJC_ADMIT_DEPTH_MAX. A run that wedges never reaches this print, so read it from the arms that
	 * PASS -- how close they ran to the cliff is the whole question. */
	printf ("[wasm-jit admit-depth] high_water=%lld over_%d=%lld gen_reset_visiting=%lld stale_visiting=%lld batch_swapped=%lld rv_stale2=%lld rv_forced=%lld | single_writer=%d sw_published=%lld sw_install_fail=%lld sw_verify_fail=%lld sw_closure_max=%lld sw_scope=recursive-group | sweep runs=%lld self_dead=%lld dep_bad=%lld | orphaned=%lld admit_orphaned=%lld reused=%lld gen_moved_midwalk=%lld\n",
		WJC_(WJC_ADMIT_DEPTH_MAX), WJ_ADMIT_DEPTH_WARN, WJC_(WJC_ADMIT_DEPTH_OVER),
		WJC_(WJC_ADMIT_GEN_RESET_VISITING), WJC_(WJC_ADMIT_STALE_VISITING),
		WJC_(WJC_ADMIT_BATCH_SWAPPED), WJC_(WJC_RV_DRAIN_STALE2),
		WJC_(WJC_RV_DRAIN_REFRESH_FORCED), mono_wasm_jit_single_writer,
		WJC_(WJC_SW_PUBLISHED), WJC_(WJC_SW_INSTALL_FAIL), WJC_(WJC_SW_VERIFY_FAIL),
		WJC_(WJC_SW_CLOSURE_MAX), WJC_(WJC_SWEEP_RUNS), WJC_(WJC_SWEEP_SELF_DEAD),
		WJC_(WJC_SWEEP_DEP_BAD), WJC_(WJC_FSLOT_ORPHANED), WJC_(WJC_ADMIT_ORPHANED),
		WJC_(WJC_FSLOT_REUSED), WJC_(WJC_ADMIT_GEN_MOVED_MIDWALK));
	/* THE THREE BOUNDS THAT MUST NOT BIND, printed together because each one fails SILENTLY.
	 *   install_budget_out   the closure walk gave up -> admissions refused -> a tier that admits nothing
	 *   retry_full           a drain overflowed its carry list -> it pinned the epoch -> a closure walk
	 *                        on every loop back-edge on that worker
	 *   worker_slots_full    a worker got the always-set action word -> it takes the out-of-line
	 *                        safepoint helper forever
	 * retire_depth is the other end of the same question: reclamation is blocked while any worker is
	 * inside the registry reader bracket, so a large depth with few reclaims means the grace period has
	 * degenerated back into the leak it replaced. */
	{
		extern int mono_wasm_jit_cast_elim;
		extern gint32 mono_wasm_jit_cast_elim_bad;
		extern int mono_wasm_jit_inline_trivial;
		extern int mono_wasm_jit_newarr_inline;
		printf ("[wasm-jit cast-elim] knob=%d static=%lld dominated=%lld multi=%lld sink=%lld sunk=%lld (checks %lld) verify_bad=%d (must be 0) | inline_trivial=%d depth_admits=%lld | newarr_inline=%d sites=%lld\n",
			mono_wasm_jit_cast_elim, WJC_(WJC_CAST_ELIM_STATIC), WJC_(WJC_CAST_ELIM_DOMINATED), WJC_(WJC_CAST_ELIM_MULTI),
			WJC_(WJC_CAST_ELIM_SINK), WJC_(WJC_CAST_SINK_MOVED), WJC_(WJC_CAST_SINK_CHECKS), (int) mono_wasm_jit_cast_elim_bad,
			mono_wasm_jit_inline_trivial, WJC_(WJC_INLINE_TRIVIAL_DEPTH), mono_wasm_jit_newarr_inline, WJC_(WJC_NEWARR_INLINE_SITES));
		{ extern gint32 mono_wasm_jit_cast_elem_noted, mono_wasm_jit_cast_as_noted, mono_wasm_jit_cast_elem_used, mono_wasm_jit_cast_as_used;
		  extern gint32 mono_wasm_jit_cast_reach_proved, mono_wasm_jit_cast_ic_sites, mono_wasm_jit_cast_movechk_proved;
		  extern gint32 mono_wasm_jit_cast_reach_budget_out;
		  extern int mono_wasm_jit_cast_ic;
		  printf ("[wasm-jit cast-elim] bit 64 elem_as: element loads noted %d used %d, Unsafe.As noted %d used %d | bit 128 reach: proved %d, dominated moves %d, reach budget out %d | cast_ic=%d interface sites=%d\n",
			(int) mono_wasm_jit_cast_elem_noted, (int) mono_wasm_jit_cast_elem_used, (int) mono_wasm_jit_cast_as_noted,
			(int) mono_wasm_jit_cast_as_used, (int) mono_wasm_jit_cast_reach_proved, (int) mono_wasm_jit_cast_movechk_proved,
			(int) mono_wasm_jit_cast_reach_budget_out,
			mono_wasm_jit_cast_ic, (int) mono_wasm_jit_cast_ic_sites); }
		{ extern gint32 mono_wasm_jit_cast_sink_refused [11]; int r;
		  printf ("[wasm-jit cast-sink] refused by reason (type-checking.c wj_md_sink, path walk):");
		  for (r = 0; r < 11; ++r) printf (" %d", (int) mono_wasm_jit_cast_sink_refused [r]);
		  printf ("\n"); }
	}
	{
		extern int mono_wasm_class_record_bits (void);
		extern int mono_wasm_class_record_offset (void);
		extern gint64 mono_wasm_class_record_bytes;
		extern gint32 mono_wasm_class_record_changed;
		extern int mono_wasm_jit_img_dispatch;
		extern gint32 mono_wasm_jit_classrec_bad, mono_wasm_class_record_replaced_n;
		printf ("[wasm-jit classrec] bits=%d offset=%d bytes=%lld refresh_changed=%d | display_sites=%lld sealed_sites=%lld array_sites=%lld provisional_classes=%d | verify_bad=%d (bit 16; must be 0; bit 32: identity guards read the record)\n",
			mono_wasm_class_record_bits (), mono_wasm_class_record_offset (), (long long) mono_wasm_class_record_bytes,
			(int) mono_wasm_class_record_changed, WJC_(WJC_CLASSREC_DISPLAY_SITES), WJC_(WJC_CLASSREC_SEALED_SITES), WJC_(WJC_CLASSREC_ARRAY_SITES),
			(int) mono_wasm_class_record_replaced_n, (int) mono_wasm_jit_classrec_bad);
		extern int mono_wasm_jit_reframe_ms, mono_wasm_jit_reframe_req_ms;
		extern gint64 mono_wasm_jit_reframe_req_n [3];
		printf ("[wasm-jit img] knob=%d sites=%lld members=%lld fills=%lld fill_refused=%lld invalidated=%lld reframes=%lld | groups deferred=%lld (reframe_ms=%d) | required held=%lld in %lld group generations, held re-frames failed=%lld (reframe_req_ms=%d)\n",
			mono_wasm_jit_img_dispatch, WJC_(WJC_IMG_SITES), WJC_(WJC_IMG_MEMBERS), WJC_(WJC_IMG_FILLS),
			WJC_(WJC_IMG_FILL_REFUSED), WJC_(WJC_IMG_INVALIDATED), WJC_(WJC_IMG_REFRAMES), WJC_(WJC_IMG_REFRAME_DEFERRED),
			mono_wasm_jit_reframe_ms, (long long) mono_wasm_jit_reframe_req_n [0], (long long) mono_wasm_jit_reframe_req_n [1],
			(long long) mono_wasm_jit_reframe_req_n [2], mono_wasm_jit_reframe_req_ms);
		printf ("[wasm-jit img-rt] entered=%lld hit=%lld no_array=%lld no_entry=%lld not_live=%lld (PROFILE_FAST runs only; cumulative)\n",
			WJC_(WJC_IMG_RT_ENTER), WJC_(WJC_IMG_RT_HIT), WJC_(WJC_IMG_RT_NOARRAY), WJC_(WJC_IMG_RT_NOENTRY), WJC_(WJC_IMG_RT_NOTLIVE));
		{ extern int mono_wasm_jit_b4_final;
		  printf ("[wasm-jit settle] b4_final=%d t2_deferred=%lld t2_too_late=%lld rv_drain_in_admit=%lld framed=%lld plans=%lld\n",
			mono_wasm_jit_b4_final, WJC_(WJC_T2_REFRAME_DEFERRED), WJC_(WJC_T2_TOO_LATE), WJC_(WJC_RV_DRAIN_IN_ADMIT),
			WJC_(WJC_B4_FRAMED), WJC_(WJC_B4_PLANS)); }
		/* plan v3 (PLAN-TEAVM-PARITY-v3.md). Ungated: gi_share pred / cold_marked / cast_discounted / profv2 every field.
		 * Stats-only: cold_hints. */
		{ extern int mono_wasm_jit_gi_share, mono_wasm_jit_gi_min_n, mono_wasm_jit_gi_cold, mono_wasm_jit_inline_cast_discount;
		  printf ("[wasm-jit v3] gi_share pred=%lld refused=%lld (gi_share=%d min_n=%d) | gi_cold marked=%lld hints=%lld (gi_cold=%d) | cast_discounted=%lld (inline_cast_discount=%d)\n",
			WJC_(WJC_GI_SHARE_PRED), WJC_(WJC_GI_SHARE_REFUSED), mono_wasm_jit_gi_share, mono_wasm_jit_gi_min_n,
			WJC_(WJC_GI_COLD_MARKED), WJC_(WJC_GI_COLD_HINTS), mono_wasm_jit_gi_cold,
			WJC_(WJC_INLINE_CAST_DISCOUNTED), mono_wasm_jit_inline_cast_discount); }
		{ extern int mono_wasm_jit_t1_unit, mono_wasm_jit_t1_unit_bytes, mono_wasm_jit_t1_unit_warm, mono_wasm_jit_t1_unit_nbr;
		  extern int mono_wasm_jit_t1_unit_local;
		  printf ("[wasm-jit t1unit] warm=%lld edges=%lld dropped=%lld | units=%lld members=%lld compile_fail=%lld frame_fail=%lld publish_fail=%lld | absorbed by B4=%lld (t1_unit=%d bytes=%d warm=%d%% nbr=%d local=%d)\n",
			WJC_(WJC_T1U_WARM), WJC_(WJC_T1U_EDGE), WJC_(WJC_T1U_DROP), WJC_(WJC_T1U_FORMED), WJC_(WJC_T1U_MEMBERS),
			WJC_(WJC_T1U_COMPILE_FAIL), WJC_(WJC_T1U_FRAME_FAIL), WJC_(WJC_T1U_PUBLISH_FAIL), WJC_(WJC_T1U_ABSORBED), mono_wasm_jit_t1_unit,
			mono_wasm_jit_t1_unit_bytes, mono_wasm_jit_t1_unit_warm, mono_wasm_jit_t1_unit_nbr, mono_wasm_jit_t1_unit_local); }
		{ extern int mono_wasm_jit_prof_v2, mono_wasm_jit_prof_fb_period, mono_wasm_jit_prof_repair, mono_wasm_jit_prof_repair_max;
		  printf ("[wasm-jit profv2] miss_split=%lld recycled=%lld | fb_sites=%lld fb_samples=%lld parked=%lld folded=%lld queued=%lld skipped=%lld compiled=%lld (prof_v2=%d fb_period=%d repair=%d repair_max=%d)\n",
			WJC_(WJC_PROF_MISS_SPLIT), WJC_(WJC_PROF_RECYCLED), WJC_(WJC_PROF_FB_SITES), WJC_(WJC_PROF_FB_SAMPLES), WJC_(WJC_PROF_FB_PARKED),
			WJC_(WJC_PROF_REPAIR_FOLDED), WJC_(WJC_PROF_REPAIR_QUEUED), WJC_(WJC_PROF_REPAIR_SKIPPED),
			WJC_(WJC_PROF_REPAIR_COMPILED), mono_wasm_jit_prof_v2, mono_wasm_jit_prof_fb_period, mono_wasm_jit_prof_repair,
			mono_wasm_jit_prof_repair_max); }
	}
	{
		extern int mono_wasm_jit_admit_walk;
		/* A0 (plan abstract-hatching-stearns): epoch_us_max is the longest slow-path top-level admission at ANY knob
		 * value, so the bits-clear arm prints the cost the knob removes. depth_max is C recursion with bit 1 clear. */
		extern int mono_wasm_jit_walk_poll_ms;
		printf ("[wasm-jit admit-walk] knob=%d passes=%lld epochs=%lld epoch_reuse=%lld nodes=%lld batch_expand=%lld batch_skip=%lld depth_max=%lld epoch_us_max=%lld gc_polls=%lld (walk_poll_ms=%d)\n",
			mono_wasm_jit_admit_walk, WJC_(WJC_WALK_PASSES), WJC_(WJC_WALK_EPOCHS), WJC_(WJC_WALK_EPOCH_REUSE),
			WJC_(WJC_WALK_NODES), WJC_(WJC_WALK_BATCH_EXPAND), WJC_(WJC_WALK_BATCH_SKIP), WJC_(WJC_WALK_DEPTH_MAX),
			WJC_(WJC_WALK_EPOCH_US_MAX), WJC_(WJC_WALK_GC_POLLS), mono_wasm_jit_walk_poll_ms);
	}
	{ extern int mono_wasm_jit_osr, mono_wasm_jit_osr_interp_count, mono_wasm_jit_osr_t1_count, mono_wasm_jit_osr_max, mono_wasm_jit_osr_max_il,
		mono_wasm_jit_osr_hold, mono_wasm_jit_osr_promote;
	  printf ("[wasm-jit osr] tier-1 points=%lld lowered=%lld | entries=%lld compiled=%lld refused=%lld retry=%lld busy=%lld capped=%lld "
		"not_live=%lld tier_low=%lld | tier-1 tries=%lld entered=%lld | interp tries=%lld entered=%lld, tier-up waits that ran out=%lld, "
		"methods promoted to a JIT compile at their next call=%lld (osr=%d interp_count=%d t1_count=%d max=%d max_il=%d hold=%d promote=%d)\n",
		WJC_(WJC_OSR_T1_POINTS), WJC_(WJC_OSR_T1_SITES), WJC_(WJC_OSR_ENTRIES), WJC_(WJC_OSR_COMPILED), WJC_(WJC_OSR_REFUSED),
		WJC_(WJC_OSR_RETRY), WJC_(WJC_OSR_BUSY), WJC_(WJC_OSR_CAPPED), WJC_(WJC_OSR_NOT_LIVE), WJC_(WJC_OSR_TIER_LOW), WJC_(WJC_OSR_T1_TRIES),
		WJC_(WJC_OSR_T1_ENTERED), WJC_(WJC_OSR_INTERP_TRIES), WJC_(WJC_OSR_INTERP_ENTERED), WJC_(WJC_OSR_HOLD_EXPIRED), WJC_(WJC_OSR_PROMOTED), mono_wasm_jit_osr,
		mono_wasm_jit_osr_interp_count, mono_wasm_jit_osr_t1_count, mono_wasm_jit_osr_max, mono_wasm_jit_osr_max_il, mono_wasm_jit_osr_hold,
		mono_wasm_jit_osr_promote); }
	{ extern int mono_wasm_jit_exit_release, mono_wasm_jit_modfree_gc;
	  printf ("[wasm-jit modfree] instance refs held=%lld dropped=%lld exit_dropped=%lld live=%lld (pthread x instance pairs a "
		"table still reaches, current modules included) | exit slots reset=%lld (exit_release=%d) | forced GCs=%lld (modfree_gc=%d)\n",
		WJC_(WJC_MOD_HELD), WJC_(WJC_MOD_DROPPED), WJC_(WJC_MOD_EXIT_DROPPED),
		WJC_(WJC_MOD_HELD) - WJC_(WJC_MOD_DROPPED) - WJC_(WJC_MOD_EXIT_DROPPED), WJC_(WJC_MOD_EXIT_SLOTS), mono_wasm_jit_exit_release,
		WJC_(WJC_MOD_GC_FORCED), mono_wasm_jit_modfree_gc);
	  wj_modfree_census_print (); }
	printf ("[wasm-jit bounds] closure_max=%lld install_budget_out=%lld walk_gc_pending=%lld"
		" | rv_retry ok=%lld maxn=%lld full=%lld dropped=%lld try_max=%lld"
		" | worker_slots=%lld full=%lld | retired=%lld freed=%lld reclaims=%lld depth_max=%lld | payload_torn=%lld"
		" | deps_from_relocs=%lld | locals_overflow=%lld invalid_perm=%lld | desc_grow=%lld reach_oob=%lld\n",
		WJC_(WJC_SW_CLOSURE_MAX), WJC_(WJC_INSTALL_BUDGET_OUT), WJC_(WJC_ADMIT_WALK_GC_PENDING),
		WJC_(WJC_RV_RETRY_OK), WJC_(WJC_RV_RETRY_MAXN), WJC_(WJC_RV_RETRY_FULL),
		WJC_(WJC_RV_RETRY_DROPPED), WJC_(WJC_RV_RETRY_ATTEMPT_MAX),
		WJC_(WJC_WORKER_SLOTS), WJC_(WJC_WORKER_SLOTS_FULL),
		WJC_(WJC_RETIRED), WJC_(WJC_RETIRE_FREED), WJC_(WJC_RETIRE_RECLAIMS), WJC_(WJC_RETIRE_DEPTH_MAX),
		/* R320: admissions that read an entry mid-replacement and refused (transient). A race catch: non-zero is the
		 * seqlock doing its job, and every one would otherwise have installed bytes over the wrong closure. */
		WJC_(WJC_ADMIT_PAYLOAD_TORN),
		/* Deps only the RELOCATIONS knew about. Zero => the hand-recording at the emit sites was already
		 * complete and the union is inert; non-zero is the size of the hole R285 caught one instance of. */
		WJC_(WJC_DEPS_FROM_RELOCS),
		/* Deterministic compile failures, both of which used to spin. locals_overflow: methods refused
		 * before emission for exceeding V8's params+locals cap -- expected small and non-zero (1.16.1's
		 * BlockStateFlattening:.cctor). invalid_perm: instantiation failures refused permanently because
		 * V8 returned a CompileError, i.e. bytes that re-emission would reproduce exactly. A NON-ZERO
		 * invalid_perm with locals_overflow zero means a DIFFERENT codegen bug is emitting invalid
		 * modules -- read the WASM_JIT_INVALID line for the method and V8's message.R289. */
		WJC_(WJC_LOCALS_OVERFLOW), WJC_(WJC_INVALID_PERM),
		/* R489: desc_grow = closure installs that reached a descriptor past this pthread's desc arrays and grew them
		 * first -- non-zero and small is normal (1-4 a run); before R489 each one stored a generation past the
		 * arrays' end. reach_oob = wj_asm_reaches walks that met a descriptor registered past their stamp array. */
		WJC_(WJC_DESC_GROW), WJC_(WJC_REACH_OOB));
	{
		/* MONO_WASM_JIT_PRED_VERIFY (interp.c wj_pred_verify): mismatch + foreign = predictions the receiver's class
		 * contradicted; each would have been a guarded call to the wrong method. */
		extern void mono_wasm_jit_pred_verify_stats (guint32 *out);
		extern int mono_wasm_jit_pred_verify;
		guint32 pv [6];
		mono_wasm_jit_pred_verify_stats (pv);
		printf ("[wasm-jit predverify] checked=%u ok=%u unknown=%u mismatch=%u foreign=%u refused=%u (pred_verify=%d)\n",
			pv [0], pv [1], pv [2], pv [3], pv [4], pv [5], mono_wasm_jit_pred_verify);
		{
			/* MONO_WASM_JIT_PROF_SERIAL: raced_* = appends whose second look, inside the section, found what another
			 * thread had just made -- each one a pair that would have been written by two threads at once. busy must
			 * read 0: an observation dropped because the section was never free. */
			extern void mono_wasm_jit_prof_append_stats (gint32 *out);
			extern int mono_wasm_jit_prof_serial;
			gint32 pa [7];
			mono_wasm_jit_prof_append_stats (pa);
			/* other_* = the second look found a DIFFERENT entry appended since the first: the appends the unserialized
			 * recorder could have torn into a mismatched pair. */
			printf ("[wasm-jit profappend] raced_site=%d raced_id=%d raced_first=%d busy=%d | other_site=%d other_id=%d other_first=%d (prof_serial=%d)\n",
				pa [0], pa [1], pa [2], pa [3], pa [4], pa [5], pa [6], mono_wasm_jit_prof_serial);
		}
	}
	/* R516: the V8-assisted stack walk (exceptions-wasm-stackwalk.inc). Ungated, like the bounds above. */
	mono_wasm_stackwalk_print_stats ();
	/*
	 * WJ_SPIN_CENSUS -- the line to read first on a run that hung with a core pinned and `registered`
	 * flat. Every quantity here was UNOBSERVABLE before: mono_thread_info_yield() is a no-op on wasm, so
	 * both CAS loops in this backend were unbounded busy spins that no counter could see, and R275's
	 * 22-byte two-thread spin had to be diagnosed with perf after the fact.
	 *
	 * HOW TO READ IT, decided before the measurement so the answer cannot be fitted afterwards:
	 *   pub_reraise_max large     a safepoint condition that never clears -- the drain runs at every loop
	 *                             back-edge. Then rv_retry dropped/try_max and worker_slots full say
	 *                             WHICH of the three documented causes it is.
	 *   retire/reemit spin_max    contention on a JIT lock is where the cores went.
	 *   ALL SMALL ON A HUNG RUN   neither mechanism is the hang. Say so and go back to the profile --
	 *                             do not defend the hypothesis.
	 */
	printf ("[wasm-jit spin] pub_reraise_max=%lld | retire spins=%lld max=%lld trylock_miss=%lld"
		" | reemitq spins=%lld max=%lld | promoteq contended=%lld inverted=%lld\n",
		WJC_(WJC_ACT_PUB_RERAISE_MAX),
		WJC_(WJC_RETIRE_SPINS), WJC_(WJC_RETIRE_SPIN_MAX), WJC_(WJC_RETIRE_TRYLOCK_MISS),
		WJC_(WJC_REEMIT_Q_SPINS), WJC_(WJC_REEMIT_Q_SPIN_MAX),
		WJC_(WJC_PROMOTE_CONTENDED), WJC_(WJC_PROMOTE_INVERTED));
	/* R484: the JIT tier's own memory levers. thread_free threads/bytes = pthread exits whose per-thread JIT state was
	 * released (0 with MONO_WASM_JIT_THREAD_FREE=1 and threads having exited means the destructor never ran); prof
	 * blocks/KiB = call-profile storage (MONO_WASM_JIT_PROF_SMALL sizes it to need). */
	{
		extern gint32 mono_wasm_jit_thread_free_count, mono_wasm_jit_thread_roots_leaked;
		extern gint64 mono_wasm_jit_thread_free_bytes;
		int mono_wasm_jit_prof_stat (int field);
		printf ("[wasm-jit memory] thread_free=%d threads=%d bytes=%lld roots_leaked=%d | prof small=%d blocks=%d KiB=%d methods=%d sites=%d\n",
			mono_wasm_jit_thread_free, mono_wasm_jit_thread_free_count, (long long) mono_wasm_jit_thread_free_bytes,
			mono_wasm_jit_thread_roots_leaked,
			mono_wasm_jit_prof_small, mono_wasm_jit_prof_stat (6), mono_wasm_jit_prof_stat (7),
			mono_wasm_jit_prof_stat (2), mono_wasm_jit_prof_stat (1));
	}
	/* The mandatory-replacement chain, end to end. Every step must be readable or "re-emission works" is
	 * an assertion: requested (IKVM body swaps + profile triggers) -> compiled -> republished -> adopted,
	 * with the three ways a mandatory one can be lost broken out. */
	printf ("[wasm-jit replace] reframe ok=%lld fail=%lld | merge_off=%lld merge_split=%lld"
		" | required_giveup=%lld required_dropped=%lld drain_skip=%lld\n",
		WJC_(WJC_REFRAME_OK), WJC_(WJC_REEMIT_REFRAME_FAIL),
		WJC_(WJC_COLOCATE_MERGE_OFF), WJC_(WJC_COLOCATE_MERGE_SPLIT),
		WJC_(WJC_REEMIT_REQUIRED_GIVEUP), WJC_(WJC_REEMIT_REQUIRED_DROPPED),
		WJC_(WJC_REEMIT_BATCH_WAIT));
	printf ("[wasm-jit rendezvous] count=%lld members=%lld drains=%lld drain_threads=%lld slots=%lld refused=%lld log_full=%lld\n",
		WJC_(WJC_RV_COUNT), WJC_(WJC_RV_MEMBERS), WJC_(WJC_RV_DRAIN), WJC_(WJC_RV_DRAIN_THREADS),
		WJC_(WJC_RV_DRAIN_SLOT), WJC_(WJC_RV_DRAIN_REFUSED), WJC_(WJC_RV_LOG_FULL));
	/* THE CO-LOCATOR'S FIELD OF VIEW, and the re-emission headroom, from one census. `visible` is the
	 * share of call sites whose callee the co-locator can even name; `reachable` is the share of the blind
	 * half that a re-emission could convert (the callee exists and was merely not compiled yet), as
	 * against `bailed` (terminal) and `noim` (never executed). Site-counted, not execution-weighted. */
	{
		long long hf = WJC_(WJC_CALLEE_HAS_FSLOT), un = WJC_(WJC_CALLEE_NO_FSLOT_UNTRIED),
			  ba = WJC_(WJC_CALLEE_NO_FSLOT_BAILED), ni = WJC_(WJC_CALLEE_NO_FSLOT_NOIM),
			  tot = hf + un + ba + ni;
		printf ("[wasm-jit callee] sites=%lld has_fslot=%lld untried=%lld bailed=%lld noim=%lld"
			" | colocator sees %.1f%%, re-emission could reach a further %.1f%%\n",
			tot, hf, un, ba, ni,
			tot ? 100.0 * (double) hf / (double) tot : 0.0,
			tot ? 100.0 * (double) un / (double) tot : 0.0);
	}
	printf ("[wasm-jit rendezvous] skipped=%lld (thread never had the module installed, so nothing to replace)\n",
		WJC_(WJC_RV_DRAIN_SKIPPED));
	/* Fast-path VOLUME. These dispatches are pure emitted wasm and call no counting helper, so without
	 * MONO_WASM_JIT_PROFILE_FAST=1 they are invisible and the counted totals above (invoked / fastvcall /
	 * residual) understate real dispatch volume — frame cost then can't be attributed. The counters are
	 * emitted INTO the JITted code, so they cost something: profile in a dedicated run, not a timing one. */
	printf ("[wasm-jit fast] inline_aot=%lld fslot_ic_hit=%lld aot_ic_hit=%lld%s\n",
		WJC_(WJC_FAST_INLINE_AOT), WJC_(WJC_FAST_VIC), WJC_(WJC_FAST_AOTIC),
		mono_wasm_jit_profile_fast ? "" : " (not profiled — set MONO_WASM_JIT_PROFILE_FAST=1)");
	printf ("[wasm-jit gcref] refbases_extra=%lld (0 across a soak with REFBASES=1 => REFBASES subsumed by structural seeds)\n",
		WJC_(WJC_REFBASES_EXTRA));
	printf ("[wasm-jit gcpin] ref_slots=%lld wt_vregs=%lld slots_elided=%lld slot_zero_stores=%lld frame_bytes=%lld\n",
		WJC_(WJC_REF_SLOTS), WJC_(WJC_REF_WT_VREGS), WJC_(WJC_SLOTS_ELIDED), WJC_(WJC_SLOT_ZERO_STORES), WJC_(WJC_FRAME_BYTES));
	{
		extern int mono_wasm_jit_lazy_cold;
		printf ("[wasm-jit lazycold] gate=v2 methods=%lld new=%lld doomed=%lld (doomed_seen=%lld hot0=%lld) "
			"(MONO_WASM_JIT_LAZY_COLD=%d) -- `new` is the reach: methods the LAZY_GCP gate alone left eager; `doomed` "
			"needed level 2's throw-path discount\n",
			WJC_(WJC_LAZY_COLD), WJC_(WJC_LAZY_COLD_NEW), WJC_(WJC_LAZY_COLD_DOOMED), WJC_(WJC_LAZY_DOOMED_SEEN),
			WJC_(WJC_LAZY_DOOMED_HOT0), mono_wasm_jit_lazy_cold);
	}
	{
		extern int mono_wasm_jit_guarded_inline, mono_wasm_jit_inline_leaf, mono_wasm_jit_lazy_cold,
			mono_wasm_jit_vcall_memo, mono_wasm_jit_frame_zero, mono_wasm_jit_ic_mid, mono_wasm_jit_pred_mid,
			mono_wasm_jit_prof_inlinee, mono_wasm_jit_prof_blocks, mono_wasm_jit_s4, mono_wasm_jit_t2_loop_count,
			mono_wasm_jit_rrem_inline, mono_wasm_jit_b4, mono_wasm_jit_b4_groups;
		printf ("[wasm-jit levers] guarded_inline=%d inline_leaf=%d lazy_cold=%d vcall_memo=%d frame_zero=%d "
			"ic_mid=%d pred_mid=%d prof_inlinee=%d prof_blocks=%d s4=%d t2_loop=%d rrem=%d b4=%d/%d "
			"-- the call-pool levers IN EFFECT (runtime defaults unless overridden)\n",
			mono_wasm_jit_guarded_inline, mono_wasm_jit_inline_leaf, mono_wasm_jit_lazy_cold,
			mono_wasm_jit_vcall_memo, mono_wasm_jit_frame_zero, mono_wasm_jit_ic_mid, mono_wasm_jit_pred_mid,
			mono_wasm_jit_prof_inlinee, mono_wasm_jit_prof_blocks, mono_wasm_jit_s4, mono_wasm_jit_t2_loop_count,
			mono_wasm_jit_rrem_inline, mono_wasm_jit_b4, mono_wasm_jit_b4_groups);
	}
	{
		extern int mono_wasm_jit_recv_class, mono_wasm_jit_icall_aot, mono_wasm_jit_delegate_dyn_pic, mono_wasm_jit_entry_poll,
			mono_wasm_jit_b4_seed, mono_wasm_jit_max_params;
		/* the 2026-11-16 levers as this run had them (five became defaults that day; findings note "levers3") */
		printf ("[wasm-jit levers3] recv_class=%d icall_aot=%d delegate_dyn_pic=%d entry_poll=%d b4_seed=%d | "
			"max_params=%d -- the 2026-11-16 levers IN EFFECT\n", mono_wasm_jit_recv_class, mono_wasm_jit_icall_aot,
			mono_wasm_jit_delegate_dyn_pic, mono_wasm_jit_entry_poll, mono_wasm_jit_b4_seed, mono_wasm_jit_max_params);
	}
	{ extern int mono_wasm_jit_idhash;
	  extern gint32 mono_wasm_jit_idhash_pred, mono_wasm_jit_idhash_emitted;
	  printf ("[wasm-jit idhash] knob=%d pred=%d emitted=%d -- Object.GetHashCode / Equals sites given System.Object's own "
		"body behind a slot guard (MONO_WASM_JIT_IDHASH), and the guarded inlines emitted for them\n",
		mono_wasm_jit_idhash, mono_atomic_load_i32 (&mono_wasm_jit_idhash_pred),
		mono_atomic_load_i32 (&mono_wasm_jit_idhash_emitted)); }
	{ extern void mono_wasm_jit_ci_dump (void); mono_wasm_jit_ci_dump (); }
	{ extern int mono_wasm_jit_aot_deny_n;
	  extern gint32 mono_wasm_jit_aot_denied_n;
	  printf ("[wasm-jit aotdeny] deny=%d denied=%d -- MONO_WASM_JIT_AOT_DENY entries and the jit_call_supported answers "
		"it turned to FALSE (J3)\n",
		mono_wasm_jit_aot_deny_n, mono_atomic_load_i32 (&mono_wasm_jit_aot_denied_n)); }
	{ extern int mono_wasm_jit_native_calli; extern gint32 mono_wasm_jit_native_calli_routed, mono_wasm_jit_native_calli_emitted;
	  printf ("[wasm-jit ncalli] knob=%d routed=%d emitted=%d -- native callis this tier lowered itself (MONO_WASM_JIT_NATIVE_CALLI) "
		"instead of calling the interpreted managed-to-native wrapper; routed by method-to-ir, emitted by the emitter\n",
		mono_wasm_jit_native_calli, mono_atomic_load_i32 (&mono_wasm_jit_native_calli_routed),
		mono_atomic_load_i32 (&mono_wasm_jit_native_calli_emitted)); }
	/* Ungated, and the knob as the EMITTER read it: an arm whose line reads mode=0 measured the default convention.
	 * The tag is also this change's deploy marker. */
	printf ("[wasm-jit pconst] rescued=%d unslotted=%d (lit_rescue=%d) -- managed-object constants that reached the emitter "
		"without a literal slot: given the slot the compile interned for the same pointer, or the compile failed\n",
		(int) mono_wasm_jit_lit_rescued, (int) mono_wasm_jit_lit_unslotted, mono_wasm_jit_lit_rescue);
	printf ("[wasm-jit sp-arg] mode=%d bodies=%d syncs=%d elided=%d restores=%d refused=%d entry_fwd=%d -- MONO_WASM_JIT_SP_ARG: "
		"f bodies emitted with the frame-base parameter, s.p writes they carry before a native call (mode 2), writes dropped behind a dominating one (SP_ELIDE), entry thunks "
		"that restore s.p (mode 2), compiles refused for the parameter limit, interp-entry signatures handed out with the frame base (the trampoline passes s.p)\n",
		mono_wasm_jit_sp_arg, mono_atomic_load_i32 (&mono_wasm_jit_sp_arg_bodies), mono_atomic_load_i32 (&mono_wasm_jit_sp_arg_syncs),
		mono_atomic_load_i32 (&mono_wasm_jit_sp_arg_elided), mono_atomic_load_i32 (&mono_wasm_jit_sp_arg_restores), mono_atomic_load_i32 (&mono_wasm_jit_sp_arg_refused),
		mono_atomic_load_i32 (&mono_wasm_jit_sp_arg_entry_sig));
	{ extern int mono_wasm_jit_b4; extern void mono_wasm_jit_b4_plan (void);   /* plan B4: the dry-run partition */
	  if (mono_wasm_jit_b4)
		mono_wasm_jit_b4_plan (); }
	{
		extern int mono_wasm_jit_inline_alloc;
		extern gint32 mono_wasm_jit_inline_alloc_sites;
		printf ("[wasm-jit inlinealloc] sites=%d (MONO_WASM_JIT_INLINE_ALLOC=%d) -- known-size `new` lowered to an "
			"inline TLAB bump, emit-time count (R305)\n", mono_atomic_load_i32 (&mono_wasm_jit_inline_alloc_sites),
			mono_wasm_jit_inline_alloc);
	}
	{ extern int mono_wasm_jit_cast_diag; extern gint32 mono_wasm_jit_cast_diag_sites;
	  extern int mono_wasm_jit_cast_unfinished; extern gint32 mono_wasm_jit_cast_unfinished_sites;
	printf ("[wasm-jit castfail] total=%d signatures=%d bare=%d diag_sites=%d (cast_diag=%d) unfinished_sites=%d (cast_unfinished=%d) -- "
		"native InvalidCastException raises (R302); each new (site, from, to) and the first 16 operand-less JIT/AOT raises "
		"print once with a JS stack; diag_sites = inline cast checks emitted with their operands (site=jit-cast); "
		"unfinished_sites = casts and isinsts compiled while their class was an unfinished TypeBuilder, checked at run time\n",
		mono_atomic_load_i32 (&wj_castfail_total), mono_atomic_load_i32 (&wj_castfail_sigs_used),
		mono_atomic_load_i32 (&wj_castfail_bare_printed), mono_atomic_load_i32 (&mono_wasm_jit_cast_diag_sites),
		mono_wasm_jit_cast_diag, mono_atomic_load_i32 (&mono_wasm_jit_cast_unfinished_sites), mono_wasm_jit_cast_unfinished); }
	{
		extern int mono_wasm_jit_frame_zero;
		printf ("[wasm-jit framezero] skipped_bytes=%lld (MONO_WASM_JIT_FRAME_ZERO=%d) -- write-through ref-region bytes "
			"no eager prologue zeroed, per method emitted\n", WJC_(WJC_FRAME_ZERO_SKIPPED), mono_wasm_jit_frame_zero);
	}
	{
		extern int mono_wasm_jit_vcall_memo;
		printf ("[wasm-jit vmemo] hit=%lld fill=%lld stale=%lld (MONO_WASM_JIT_VCALL_MEMO=%d) -- hits are vcall misses "
			"served without a resolve; read against vcall ic_miss\n",
			WJC_(WJC_VMEMO_HIT), WJC_(WJC_VMEMO_FILL), WJC_(WJC_VMEMO_STALE), mono_wasm_jit_vcall_memo);
	}
	{
		extern int mono_wasm_jit_inline_leaf;
		printf ("[wasm-jit inline-leaf] admitted=%lld (MONO_WASM_JIT_INLINE_LEAF=%d IL bytes) -- call-free callees past the "
			"20-byte limit; counted at the gate, inline_method may still refuse\n",
			WJC_(WJC_INLINE_LEAF_ADMIT), mono_wasm_jit_inline_leaf);
	}
	{
		extern int mono_wasm_jit_deadset, mono_wasm_jit_retire_free, mono_wasm_jit_aot_entry;
		printf ("[wasm-jit deadset] adds=%lld full=%lld revived=%lld | hits: island=%lld prof=%lld canon=%lld "
			"(DEADSET=%d RETIRE_FREE=%d AOT_ENTRY=%d) -- adds 0 => the free hook never fired\n",
			WJC_(WJC_DEADSET_ADDS), WJC_(WJC_DEADSET_FULL), WJC_(WJC_DEADSET_REVIVED),
			WJC_(WJC_DEAD_HIT_ISLAND), WJC_(WJC_DEAD_HIT_PROF), WJC_(WJC_DEAD_HIT_CANON),
			mono_wasm_jit_deadset, mono_wasm_jit_retire_free, mono_wasm_jit_aot_entry);
		printf ("[wasm-jit fixedjit] dep=%lld eslot=%lld -- fixed-index relocs that named a JIT slot (R285's trap population)\n",
			WJC_(WJC_FIXED_JIT_DEP), WJC_(WJC_FIXED_JIT_ESLOT));
		{
			extern gint32 mono_wasm_jit_min_stack_headroom (void);
			printf ("[wasm-jit stackhead] min=%d low32k=%lld island_tls_bad=%lld -- linear-memory stack headroom at "
				"JITted-EH-method entry, bytes, min over all threads (MONO_WASM_JIT_STATS runs only)\n", mono_wasm_jit_min_stack_headroom (),
				WJC_(WJC_STACK_LOW), WJC_(WJC_ISLAND_TLS_BAD));
		}
		{
			extern int mono_wasm_jit_reuse_reset;
			printf ("[wasm-jit reuse] events=%lld tramps=%lld adapters=%lld slots=%lld foreign_scratch=%lld "
				"slow_live=%lld (REUSE_RESET=%d, hook-silent) -- a worker taken up by a new pthread while holding code built "
				"under the previous one; foreign_scratch > 0 = such code ran; slow_live = entries a trampoline "
				"could have forwarded\n",
				WJC_(WJC_REUSE_EVENTS), WJC_(WJC_REUSE_TRAMP), WJC_(WJC_REUSE_ADAPTER), WJC_(WJC_REUSE_SLOT),
				WJC_(WJC_REUSE_FOREIGN_SCRATCH), WJC_(WJC_ENTRY_SLOW_LIVE), mono_wasm_jit_reuse_reset);
			printf ("[wasm-jit entry-adopt] adopted=%lld refused=%lld -- interp-entry trampolines a worker took over from "
				"the worker that created them (R293c)\n", WJC_(WJC_ENTRY_ADOPT), WJC_(WJC_ENTRY_ADOPT_FAIL));
			printf ("[wasm-jit placeholder] stray=%lld -- calls into the slot placeholder from anything but do_jit_call; "
				"each wrote 999 through an arbitrary pointer. Must read 0\n", WJC_(WJC_PLACEHOLDER_STRAY));
		}
		{
			extern void mono_wasm_jit_edge_dump (void);
			mono_wasm_jit_edge_dump ();
		}
	}
	printf ("[wasm-jit callform] local=%lld import=%lld indirect=%lld (per module assembled, not per execution)\n",
		WJC_(WJC_CALL_LOCAL), WJC_(WJC_CALL_IMPORT), WJC_(WJC_CALL_INDIRECT));
	/* Read colocated_members against registered for the co-located fraction of the tier, and the local
	 * count above against indirect for whether the grouping retargeted anything. Both are per module
	 * ASSEMBLED, so a re-framed member is counted again -- which is the point: it is how a re-frame is
	 * shown to have changed a call's form rather than just rebuilt the same module. */
#ifdef HOST_BROWSER
	{ extern int mono_wasm_jit_dump_dep_graph_knob; extern void mono_wasm_jit_dump_dep_graph (void);
	  if (mono_wasm_jit_dump_dep_graph_knob) mono_wasm_jit_dump_dep_graph (); }
#endif
	/* One framing path now. The auto planner (wj_auto_batch_*), per-island batching and whole-program
	 * rebatch are gone: all three were unreachable at BATCH_MODULE=0, all three used the OLD capture
	 * protocol (batch_begin -> N x force_compile -> batch_finish), and that protocol was the only user of
	 * WjBatch/WjBatchMember. Co-location goes through mono_wasm_jit_rebatch over retained relocatable
	 * bodies, which is what both live callers -- wasm_jit_compile_scc and colocate_deps_now -- already did. */
	printf ("[wasm-jit batching] one path: relocatable rebatch; no method imports, so admission never defers\n");
	/* tight_deps_dropped IS THE CAPTURED-EDGE COUNT: it sums (deps before framing - deps after) over every
	 * member, and a dep disappears exactly when co-location turned that call into a module-local one. Read
	 * it against the edges left in WJ_GRAPH for the capture RATE -- 12,966 captured against 26,732
	 * residual = 32.7% on 2026-09-16, which is R195's ~30% plateau arrived at independently. */
	printf ("[wasm-jit colocate] colocated_members=%lld of registered=%lld tight_deps_dropped=%lld rolled_back=%lld scc_refused=%lld\n",
		WJC_(WJC_COLOCATED_MEMBERS), WJC_(WJC_REGISTERED), WJC_(WJC_TIGHT_DEPS_DROPPED),
		WJC_(WJC_COLOCATE_ROLLBACK), WJC_(WJC_COLOCATE_SCC_REFUSED));
	/* WHY the groups that were not formed were not formed. The parts must sum, so print the identity
	 * and its residual rather than leaving the reader to add up eleven numbers: a non-zero `unaccounted`
	 * means a refusal path was added without a counter, which is the failure this split exists to stop.
	 * The dep_* arms are per-CALLEE volumes and deliberately outside the identity. */
	{
		long long try_n = WJC_(WJC_COLOCATE_TRY);
		long long accounted = WJC_(WJC_COLOCATE_SELF_BATCHED) + WJC_(WJC_COLOCATE_SELF_NO_DEPSET)
			+ WJC_(WJC_COLOCATE_SELF_REFUSED) + WJC_(WJC_COLOCATE_SINGLETON)
			+ WJC_(WJC_COLOCATE_SCC_REFUSED) + WJC_(WJC_COLOCATE_REBATCH_FAIL)
			+ WJC_(WJC_COLOCATE_FORMED);
		printf ("[wasm-jit colocate-why] try=%lld = formed %lld + self{batched %lld, no_depset %lld, refused %lld}"
			" + singleton %lld + scc %lld + rebatch_fail %lld  unaccounted=%lld\n",
			try_n, WJC_(WJC_COLOCATE_FORMED), WJC_(WJC_COLOCATE_SELF_BATCHED),
			WJC_(WJC_COLOCATE_SELF_NO_DEPSET), WJC_(WJC_COLOCATE_SELF_REFUSED),
			WJC_(WJC_COLOCATE_SINGLETON), WJC_(WJC_COLOCATE_SCC_REFUSED),
			WJC_(WJC_COLOCATE_REBATCH_FAIL), try_n - accounted);
		printf ("[wasm-jit colocate-dep] per-callee refusals (volumes): unreg=%lld nobody=%lld batched=%lld"
			" refused=%lld byte_cap=%lld member_cap=%lld (COLOCATE_MAX=%d COLOCATE_BYTES=%d)\n",
			WJC_(WJC_COLOCATE_DEP_UNREG), WJC_(WJC_COLOCATE_DEP_NOBODY), WJC_(WJC_COLOCATE_DEP_BATCHED),
			WJC_(WJC_COLOCATE_DEP_REFUSED), WJC_(WJC_COLOCATE_DEP_BYTE_CAP), WJC_(WJC_COLOCATE_MEMBER_CAP),
			mono_wasm_jit_colocate_max, mono_wasm_jit_colocate_bytes);
		printf ("[wasm-jit colocate-merge] groups absorbed=%lld  refused as split=%lld  (read against dep batched=%lld:"
			" the two split what used to be all batched)\n",
			WJC_(WJC_COLOCATE_MERGED), WJC_(WJC_COLOCATE_MERGE_SPLIT), WJC_(WJC_COLOCATE_DEP_BATCHED));
		printf ("[wasm-jit colocate-merge-undo] merges rolled back into their previous group=%lld"
			" (implemented and UNTESTED while this reads 0; a merge rollback restores saved.batch"
			" rather than clearing it, see WJC_COLOCATE_MERGE_ROLLBACK)\n",
			WJC_(WJC_COLOCATE_MERGE_ROLLBACK));
		printf ("[wasm-jit colocate-merge-why] closure refused: sibling preconditions=%lld  caps=%lld"
			"  (+ merged %lld == batched callees reached; precond is fixable in the RULES, caps by a KNOB)\n",
			WJC_(WJC_COLOCATE_MERGE_PRECOND), WJC_(WJC_COLOCATE_MERGE_CAP), WJC_(WJC_COLOCATE_MERGED));
	}
		/* Reach as EXECUTED, from the IC miss path. sibling/(sibling+foreign) is how much of our own
		 * dispatch the grouping half already covers; notours is the AOT wall and is OVER_AOT's problem,
		 * not the planner's. A lower bound -- see WJC_VIC_TGT_*. */
		{
			long long sib = WJC_(WJC_VIC_TGT_SIBLING), fgn = WJC_(WJC_VIC_TGT_FOREIGN),
				  nto = WJC_(WJC_VIC_TGT_NOTOURS), tot = sib + fgn + nto, ours = sib + fgn;
		printf ("[wasm-jit colocate-reach] IC-publish targets: sibling=%lld foreign=%lld notours=%lld"
				" | %.2f%% of ours co-resident, %.2f%% of all\n",
				sib, fgn, nto,
				ours ? 100.0 * (double) sib / (double) ours : 0.0,
				tot ? 100.0 * (double) sib / (double) tot : 0.0);
		}
	/* R166_ADMIT_RETRY_SPLIT. Admission failures by retriability, and the vcall fallback arm that had no
	 * counter until R166. vfb_notlive is the one to watch: it is a virtual call to a method that IS
	 * compiled and simply is not dispatchable on the calling worker, and 109.6M of them in a 120 s window
	 * was the whole of co-location's 1.62x regression. Its two siblings must sum with it to vfb_thresh. */
	printf ("[wasm-jit admit] R166_ADMIT_RETRY_SPLIT fail_perm=%lld fail_retry=%lld | vfb_thresh=%lld = cold %lld + retry %lld + notlive %lld\n",
		WJC_(WJC_ADMIT_FAIL_PERM), WJC_(WJC_ADMIT_FAIL_RETRY), WJC_(WJC_VFB_THRESH),
		WJC_(WJC_VFB_COLD), WJC_(WJC_VFB_RETRY), WJC_(WJC_VFB_NOTLIVE));
	/* R166_ADMIT_LIVE_SPLIT: which half of `admit() && desc_admitted()` refused, and why. */
	printf ("[wasm-jit admit] R166_PREMARK_UNDO admit_live_split admit0=%lld state=%lld gen=%lld e_notlive=%lld f_notlive=%lld\n",
		WJC_(WJC_AL_ADMIT0), WJC_(WJC_AL_STATE), WJC_(WJC_AL_GEN),
		WJC_(WJC_AL_ELIVE), WJC_(WJC_AL_FLIVE));
	/* R167_SHADOW. members = private leaf duplicates framed in; bytes = their wire cost, which is paid
	 * per CALLER module; refused = call relocations that did not qualify. The reach question is
	 * call_local vs call_indirect above, not this count. */
	printf ("[wasm-jit vtabi] vt_byaddr_methods=%lld vret_methods=%lld\n",
		WJC_(WJC_VT_BYADDR_METHODS), WJC_(WJC_VRET_METHODS));
	{
		extern int mono_wasm_jit_stackprobe;
		printf ("[wasm-jit stackprobe] worst C-stack headroom=%d bytes of %d total (%d probes, PROBE=%d)"
			" -- headroom near 0 proves the compile chain overflows; headroom in the hundreds of KB says"
			" the OOB faults are NOT a stack problem and two rounds of array-shaving chased the wrong thing\n",
			wj_stack_min_headroom == G_MAXINT32 ? -1 : wj_stack_min_headroom,
			wj_stack_total_seen, wj_stack_probe_hits, mono_wasm_jit_stackprobe);
	}
	/* Late-f-slot healing sites EMITTED. Each is a helper call, a branch and a dynamic call_indirect on
	 * every dispatch (~19.5M/run, R196), standing in for an f-slot the callee usually acquires shortly
	 * afterwards. MONO_WASM_JIT_HEAL_WAIT used to wake this method for re-emission when that happened,
	 * which deleted the block; that went with re-emission (mechanism fired, 90 of 107 sites woken,
	 * effect nil at a 0.057%% ceiling). The census stays: it sizes the pool a relocatable f-slot hole
	 * would address, which is what R195 argues for instead. */
	printf ("[wasm-jit heal] late-f-slot healing sites emitted=%lld\n", WJC_(WJC_HEAL_SITES));
	printf ("[wasm-jit asm-hygiene] asm_noname=%lld -- MUST be 0, or perf symbolisation silently degrades\n"
		"  to a bare 'wasmjit' for that method and every name-resolving instrument goes blind.\n",
		WJC_(WJC_ASM_NONAME));
	printf ("[wasm-jit transition] residual_healed=%lld fast_delegate=%lld delegate_ic_hit=%lld (fast counters require PROFILE_FAST=1)\n",
		WJC_(WJC_RESIDUAL_HEALED), WJC_(WJC_FAST_DELEGATE), WJC_(WJC_DELEGATE_IC_HIT));
	/* WHY a delegate dispatch missed the direct e-thunk. call_delegate is 97% of call_interp's traffic
	 * and the whole interp-boundary complex is ~5.7-6.1% of the client render thread, but its fast path
	 * is `eslot > 0 && scalar` and which conjunct fails has never been measured. Bumped where the
	 * fallback is TAKEN. norecipe = no usable recipe at all (enters `invoke`); noeslot = recipe in hand
	 * but the target's entry thunk is not admitted on this worker; nonscalar = admitted but the
	 * signature has a by-value vtype or byref, which the e-thunk ABI cannot express. Those three answer
	 * OPPOSITE questions -- noeslot is an admission/ordering problem, nonscalar is an ABI one. */
	printf ("[wasm-jit delegate-slow] norecipe=%lld noeslot=%lld nonscalar=%lld"
		" (vtret=%lld vtarg=%lld byref=%lld)\n"
		"  norecipe+noeslot+nonscalar == the call_interp exits out of call_delegate;"
		" vtret+vtarg+byref == nonscalar.\n"
		"  BYREF is the cheap one: byref params are ALREADY layout-compatible with the e-thunk (one\n"
		"  stack slot each, pointer on both sides). VTARG/VTRET need real ABI work.\n",
		WJC_(WJC_DELEGATE_SLOW_NORECIPE), WJC_(WJC_DELEGATE_SLOW_NOESLOT),
		WJC_(WJC_DELEGATE_SLOW_NONSCALAR), WJC_(WJC_DELEGATE_SLOW_VTRET),
		WJC_(WJC_DELEGATE_SLOW_VTARG), WJC_(WJC_DELEGATE_SLOW_BYREF));
	/* DEVIRT CENSUS. sites = ordinary virtual sites offered to the prediction gate; delegate_sites = the
	 * population it refuses outright. The four refusal reasons pull in OPPOSITE directions on the "raise
	 * the JIT threshold so the interpreter records more" question: no_rec + cold argue for more warmup,
	 * poly argues against it (a second receiver disqualifies a site permanently and irreversibly), so
	 * read them as a pair before changing the threshold. poly_90 is the subset of poly whose front-runner
	 * is already >= 90% of observations -- i.e. what relaxing `margin == total` to a frequency bar would
	 * recover, measured without shipping the relaxation. */
	printf ("[wasm-jit devirt] sites=%lld emitted=%lld | no_rec=%lld cold=%lld poly=%lld (of which >=90%%: %lld) sig=%lld no_fslot=%lld | delegate_sites=%lld fast_devirt=%lld\n",
		WJC_(WJC_DEVIRT_SITE), WJC_(WJC_DEVIRT_EMITTED), WJC_(WJC_DEVIRT_NO_REC), WJC_(WJC_DEVIRT_COLD),
		WJC_(WJC_DEVIRT_POLY), WJC_(WJC_DEVIRT_POLY_90), WJC_(WJC_DEVIRT_SIG), WJC_(WJC_DEVIRT_NO_FSLOT),
		WJC_(WJC_DELEGATE_SITE), WJC_(WJC_FAST_DEVIRT));
	printf ("[wasm-jit devirt-arm2] emitted=%lld | thin=%lld no_alt=%lld no_fslot=%lld sig=%lld self=%lld"
		"  (pct>=%d)  EXECUTED hits=%lld\n"
		"  thin is the break-even REFUSING a site, not a failure: an arm below ~15%% capture loses"
		" (vcall_ways 4->1 was +9.6%% fps at ~1%% capture). Read hits against ic-why alt-receiver.\n",
		WJC_(WJC_DEVIRT_ARM2_EMITTED), WJC_(WJC_DEVIRT_ARM2_THIN), WJC_(WJC_DEVIRT_ARM2_NO_ALT),
		WJC_(WJC_DEVIRT_ARM2_NO_FSLOT), WJC_(WJC_DEVIRT_ARM2_SIG), WJC_(WJC_DEVIRT_ARM2_SELF),
		mono_wasm_jit_devirt_arm2_pct, WJC_(WJC_FAST_DEVIRT2));
	printf ("[wasm-jit delegate-devirt3] armed=%lld thin=%lld refused=%lld (no_fslot=%lld sig=%lld)"
		" | EXECUTED hits=%lld"
		"  (MONO_WASM_JIT_DELEGATE_DEVIRT=%d%%)\n"
		"  Delegates are ~23.5%% of executed dispatch and had NO devirt: prof_predict needs a resolved\n"
		"  target and the delegate recorder passes NULL, and `margin` is 0 by design because the identity\n"
		"  is del->method, not a receiver vtable. Per-identity COUNTS are the only workable signal.\n"
		"  Read hits against fast_delegate -- that is the pool this carves out of.\n",
		WJC_(WJC_DELEGATE_DEVIRT_ARM), WJC_(WJC_DELEGATE_DEVIRT_THIN),
		WJC_(WJC_DELEGATE_DEVIRT_REFUSED), WJC_(WJC_DELEGATE_DEVIRT_NO_FSLOT),
		WJC_(WJC_DELEGATE_DEVIRT_SIG), WJC_(WJC_FAST_DELEGATE_DEVIRT),
		mono_wasm_jit_delegate_devirt);
	printf ("[wasm-jit delegate-devirt] no-record=%lld -- split out of `thin`, which was a CATCH-ALL and\n"
		"  read 7,582 while hiding a reader that could never succeed at a delegate site (it required\n"
		"  id_targets, always NULL there because the identity IS the target). Fourth such bucket found in\n"
		"  one session: a counter reachable two ways is not a diagnosis.\n", WJC_(WJC_DELEGATE_DEVIRT_NOREC));
	printf ("[wasm-jit arm-abi] arm-candidate refusals: unjittable=%lld no_fslot=%lld sig=%lld"
		" | abi invalid=%lld byaddr=%lld shape=%lld"
		" -- `shape` is the only one that would mean overrides of one method lower differently"
		" (generic sharing); the other two are signatures the shared call sequence cannot express.\n",
		WJC_(WJC_ARM_UNJITTABLE), WJC_(WJC_DEVIRT_ARM2_NO_FSLOT), WJC_(WJC_DEVIRT_ARM2_SIG),
		WJC_(WJC_ARM_ABI_INVALID), WJC_(WJC_ARM_ABI_BYADDR), WJC_(WJC_ARM_ABI_SHAPE));
	printf ("[wasm-jit devirt-arm2] poly sites given a FIRST arm=%lld -- these are counted in BOTH `poly`"
		" and `emitted` above, so the census reconciles as sites == emitted + no_rec + cold + poly + sig"
		" + no_fslot - poly_arm1\n", WJC_(WJC_DEVIRT_POLY_ARM1));
	{ extern int mono_wasm_jit_vsite_compact, mono_wasm_jit_vslow_f9fill, mono_wasm_jit_vsite_w0first;
	  extern gint32 mono_wasm_jit_vslow_f9fills;
	  printf ("[wasm-jit vslow] compact=%d stubs=%lld sites=%lld inst=%lld fail=%lld refused=%lld repair=%lld -- typed-spindle "
		"C1 compact virtual sites; fail MUST be 0, repair MUST be 0 (R459) | f9fill=%d f9 fills by identity %d | w0first=%d "
		"sites %lld, empty way-0 fills %lld\n", mono_wasm_jit_vsite_compact,
		WJC_(WJC_VSLOW_STUBS), WJC_(WJC_VSLOW_SITES), WJC_(WJC_VSLOW_INST), WJC_(WJC_VSLOW_FAIL), WJC_(WJC_VSLOW_REFUSED),
		WJC_(WJC_VSLOW_REPAIR), mono_wasm_jit_vslow_f9fill, (int) mono_wasm_jit_vslow_f9fills, mono_wasm_jit_vsite_w0first,
		WJC_(WJC_VSITE_W0FIRST_SITES), WJC_(WJC_PIC_W0_FILL)); }
#ifdef HOST_BROWSER
	{ extern void mono_wasm_jit_bytes_print (void); mono_wasm_jit_bytes_print (); }
#endif
	printf ("[wasm-jit b4] dead_skip=%lld -- R476/R479: planner heat reads skipped for a freed method or InterpMethod (non-zero is the guard working)\n",
		WJC_(WJC_B4_DEAD_SKIP));
	printf ("[wasm-jit thr] noted=%lld overlap=%lld -- R475: pthreads whose stack/TLS block overlaps one that never "
		"exited; overlap MUST be 0 (noted is the liveness check)\n", WJC_(WJC_THR_NOTED), WJC_(WJC_THR_OVERLAP));
	{ extern int mono_wasm_jit_retire_guard, mono_wasm_jit_b4_section;
	  printf ("[wasm-jit retire] guard=%d dup=%lld full=%lld | b4_section=%d busy=%lld | retired=%lld freed=%lld -- R470: dup and "
		"full MUST be 0 (dup = module bytes retired while not published, i.e. a second retire, refused)\n",
		mono_wasm_jit_retire_guard, WJC_(WJC_RETIRE_DUP), WJC_(WJC_RETIRE_GUARD_FULL), mono_wasm_jit_b4_section,
		WJC_(WJC_B4_SECTION_BUSY), WJC_(WJC_RETIRED), WJC_(WJC_RETIRE_FREED)); }
	{ extern void mono_wasm_jit_bodies_census (gint64 *n, gint64 *bytes);
	  extern gint32 mono_wasm_jit_bodies_dropped;
	  extern gint64 mono_wasm_jit_bodies_dropped_bytes;
	  gint64 nb = 0, bb = 0;
	  mono_wasm_jit_bodies_census (&nb, &bb);
	  printf ("[wasm-jit bodies] stored=%lld (%.1f MiB) | dropped=%d (%.1f MiB) -- R531: relocatable bodies kept for re-framing, "
		"and those retired with a descriptor orphaned or hooked (never framed again)\n", (long long) nb, bb / 1048576.0,
		mono_atomic_load_i32 (&mono_wasm_jit_bodies_dropped), mono_wasm_jit_bodies_dropped_bytes / 1048576.0); }
	printf ("[wasm-jit vroute] EXECUTED non-delegate virtual sites=%lld: devirt arm=%lld arm2=%lld slim=%lld | ic w0=%lld mid=%lld "
		"mcache+ways=%lld | aot_ic=%lld | cold miss=%lld (PROFILE_FAST only; typed-spindle C1 route mix)\n",
		WJC_(WJC_FAST_VSITE), WJC_(WJC_FAST_DEVIRT), WJC_(WJC_FAST_DEVIRT2), WJC_(WJC_FAST_VIC_SLIM), WJC_(WJC_FAST_VIC_W0),
		WJC_(WJC_FAST_VIC_MID), WJC_(WJC_FAST_VIC) - WJC_(WJC_FAST_VIC_W0) - WJC_(WJC_FAST_VIC_MID), WJC_(WJC_FAST_AOTIC),
		WJC_(WJC_FAST_VMISS));
	printf ("[wasm-jit ic-why] EXECUTED inline-IC hits split by the devirt outcome of their OWN site"
		" (PROFILE_FAST only; parts MUST sum to fast_vic above):\n"
		"  alt-receiver at a DEVIRTED site = %lld  <- coverage work can NEVER remove these\n"
		"  no_rec=%lld cold=%lld poly=%lld no_fslot=%lld other=%lld  <- sites coverage could reach\n",
		WJC_(WJC_FAST_VIC_PRED), WJC_(WJC_FAST_VIC_NO_REC), WJC_(WJC_FAST_VIC_COLD),
		WJC_(WJC_FAST_VIC_POLY), WJC_(WJC_FAST_VIC_NO_FSLOT), WJC_(WJC_FAST_VIC_OTHER));
	/* LCSE reach. hits/loads_seen is the elimination RATE; evict>0 says the load table is the binding
	 * constraint (raise WJ_LCSE_LOADS) rather than the kill policy. Requires MONO_WASM_JIT_LCSE=1. */
	printf ("[wasm-jit guarded-inline] sites=%lld candidates=%lld admitted=%lld emitted=%lld"
		"  | refused: prof=%lld clauses=%lld size=%lld other=%lld sig=%lld self=%lld late=%lld"
		"  (MONO_WASM_JIT_GUARDED_INLINE=%d SIZE=%d)\n"
		"  ASSERT admitted == emitted + late, AND sites == admitted+prof+self+sig+clauses+size+other.\n"
		"  `candidates` is measured with the knob OFF, so a plain\n"
		"  STATS run sizes the whole addressable population for free -- read it before spending a build.\n"
		"  There is NO inliner in this pipeline for virtual calls:\n"
		"  V8 cannot inline across modules (imports score 0) and mono's own gate refuses every callvirt,\n"
		"  so `sites` is the whole population that pass would reach. THE BLOCKER IS `prof`, NOT\n"
		"  `clauses` -- measured over 67,750 sites, 4 runs: prof 58.6%%, size 11.4%%, clauses 0.8%% (R269).\n"
		"  This comment used to say to read `clauses` first, on the reasoning that Java is EH-dense and\n"
		"  mono_method_check_inlining refuses any method with a clause; that reasoning is sound and the\n"
		"  measurement still went the other way. `prof` is no_rec arriving here: 99.3%% of profile\n"
		"  observations land AFTER the method is JITted, so a first compile usually has no record for the\n"
		"  site at all. R310 found part of it was the KEY, not timing (inlinee sites, the 12-site cap); see\n"
		"  [wasm-jit profdiag] for the split and [wasm-jit mid] for what R311 recovers.\n",
		WJC_(WJC_GI_SITE), WJC_(WJC_GI_CANDIDATE), WJC_(WJC_GI_ADMITTED), WJC_(WJC_GI_EMITTED),
		WJC_(WJC_GI_REFUSED_PROF), WJC_(WJC_GI_REFUSED_CLAUSES), WJC_(WJC_GI_REFUSED_SIZE),
		WJC_(WJC_GI_REFUSED_OTHER),
		WJC_(WJC_GI_REFUSED_SIG), WJC_(WJC_GI_REFUSED_SELF), WJC_(WJC_GI_REFUSED_LATE),
		mono_wasm_jit_guarded_inline, mono_wasm_jit_guarded_inline_size);
	{ extern int mono_wasm_jit_gi_late_retry;
	  printf ("[wasm-jit gi-retry] knob=%d ok=%lld fail=%lld -- S2: late cost refusals retried with nesting off; ok + fail "
		"= retries, and a retry that inlines is no longer counted refused_late\n", mono_wasm_jit_gi_late_retry,
		WJC_(WJC_GI_LATE_RETRY_OK), WJC_(WJC_GI_LATE_RETRY_FAIL)); }
	/* R310. Two readings of one question -- where does the profile fail to deliver -- one per SITE at the GI
	 * gate and one per EXECUTION at the IC miss. Both identities are printed so a broken split is visible. */
	printf ("[wasm-jit profdiag] gi prof=%lld: norec=%lld (caller full=%lld) cold=%lld poly=%lld (one target=%lld)"
		" | in inlinee=%lld (inlinee record predicts=%lld, inlinee never prepared=%lld)\n"
		"  ASSERT prof >= norec+cold+poly (the rest is torn reads).\n",
		WJC_(WJC_GI_REFUSED_PROF), WJC_(WJC_GI_PROF_NOREC), WJC_(WJC_GI_PROF_NOREC_FULL),
		WJC_(WJC_GI_PROF_COLD), WJC_(WJC_GI_PROF_POLY), WJC_(WJC_GI_PROF_POLY_SAMETGT),
		WJC_(WJC_GI_PROF_INL), WJC_(WJC_GI_PROF_INL_REC), WJC_(WJC_GI_PROF_INL_NOIM));
	printf ("[wasm-jit profdiag] ic miss: resolve=%lld published=%lld | nosite(cap)=%lld first=%lld"
		" same_receiver=%lld other_receiver_same_method=%lld different_method=%lld\n"
		"  ASSERT published == nosite+first+same_receiver+other_receiver_same_method+different_method.\n",
		WJC_(WJC_PD_RESOLVE), WJC_(WJC_PD_MISS), WJC_(WJC_PD_MISS_NOSITE), WJC_(WJC_PD_MISS_FIRST),
		WJC_(WJC_PD_MISS_SAME_ID), WJC_(WJC_PD_MISS_SAME_TGT), WJC_(WJC_PD_MISS_DIFF_TGT));
	/* R311. Emit-time site counts, except block_grow (run time). With ic_mid ON, other_receiver_same_method
	 * above should collapse -- that is the mechanism check, not these site counts. */
	printf ("[wasm-jit mid] ic_sites=%lld skip_iface=%lld skip_other=%lld | arm_guards=%lld gi_guards=%lld"
		" | new predictions: one-method gi=%lld arm=%lld, inlinee record gi=%lld | profile blocks chained=%lld\n",
		WJC_(WJC_MID_IC_SITES), WJC_(WJC_MID_IC_SKIP_IFACE), WJC_(WJC_MID_IC_SKIP_OTHER),
		WJC_(WJC_MID_ARM), WJC_(WJC_MID_GI), WJC_(WJC_MID_PRED_GI), WJC_(WJC_MID_PRED_ARM),
		WJC_(WJC_MID_PRED_INL), WJC_(WJC_PROF_BLOCK_GROW));
	/* R314 (L1): forwarded should track the four retired counters' sum (forwarding is unconditional since H1), and
	 * fwd_live the part that became a direct f-slot call; resid_live_callee is what is left of the boundary pool. */
	{
		extern gint32 mono_interp_patch_late_forward, mono_interp_tierup_epoch_refused, mono_interp_swap_origin_forwarded;
		printf ("[wasm-jit retired] ic_hit=%lld fastmiss=%lld late_fslot=%lld delegate=%lld | forwarded=%lld fwd_live=%lld"
			" | resid_live_callee=%lld | late_patch_fwd=%d tierup_epoch_refused=%d origin_fwd=%d\n",
			WJC_(WJC_RETIRED_IC_HIT), WJC_(WJC_RETIRED_FASTMISS), WJC_(WJC_RETIRED_LATE_FSLOT),
			WJC_(WJC_RETIRED_DELEGATE), WJC_(WJC_RETIRED_FORWARDED), WJC_(WJC_RETIRED_FWD_LIVE),
			WJC_(WJC_RESID_LIVE_CALLEE), mono_interp_patch_late_forward, mono_interp_tierup_epoch_refused, mono_interp_swap_origin_forwarded);
	}
	{
		extern int mono_wasm_jit_inline_calls, mono_wasm_jit_inline_calls_limit, mono_wasm_jit_inline_calls_cost,
			mono_wasm_jit_inline_calls_depth;
		extern int mono_wasm_jit_inline_cold_throw, mono_wasm_jit_inline_cold_call;
		printf ("[wasm-jit inline-policy] accepted=%lld calls_lifted=%lld refused: stack_walk=%lld"
			" clause_recheck=%lld | downgrade=%lld ok=%lld | cold_throw_admit=%lld bfi_uninit_admit=%lld"
			" | cold_call inl=%lld root=%lld gi=%lld (inline_calls=%d limit=%d cost=%d"
			" depth=%d cold_throw=%d cold_call=%d)\n",
			WJC_(WJC_INLINE_ACCEPTED), WJC_(WJC_INLINE_CALLS_LIFTED),
			WJC_(WJC_INLINE_STACKWALK_REFUSED), WJC_(WJC_INLINE_CLAUSE_RECHECK), WJC_(WJC_INLINE_DOWNGRADE),
			WJC_(WJC_INLINE_DOWNGRADE_OK), WJC_(WJC_INLINE_COLD_THROW_ADMIT), WJC_(WJC_INLINE_BFI_UNINIT),
			WJC_(WJC_INLINE_COLD_CALL), WJC_(WJC_INLINE_COLD_CALL_ROOT), WJC_(WJC_INLINE_COLD_GI), mono_wasm_jit_inline_calls,
			mono_wasm_jit_inline_calls_limit, mono_wasm_jit_inline_calls_cost, mono_wasm_jit_inline_calls_depth,
			mono_wasm_jit_inline_cold_throw, mono_wasm_jit_inline_cold_call);
	}
	{
		extern int mono_wasm_jit_t2, mono_wasm_jit_t2_threshold, mono_wasm_jit_t2_max;
		extern int mono_wasm_jit_prof_origin, mono_wasm_jit_fast_tls;
		printf ("[wasm-jit fasttls] sites=%lld (fast_tls=%d)\n", WJC_(WJC_FAST_TLS_SITE), mono_wasm_jit_fast_tls);
		{
			extern int mono_wasm_jit_ldaddr_ref, mono_wasm_jit_reemit_validate;
			printf ("[wasm-jit ldaddr-ref] locals=%lld (ldaddr_ref=%d)\n", WJC_(WJC_LDADDR_REF_LOCAL), mono_wasm_jit_ldaddr_ref);
			printf ("[wasm-jit reemit-validate] validate_only=%lld hazard=%lld (reemit_validate=%d)\n", WJC_(WJC_REEMIT_VALIDATE_ONLY),
				WJC_(WJC_REEMIT_HAZARD), mono_wasm_jit_reemit_validate);
			printf ("[wasm-jit r323-lower] ovf_conv=%lld atomic_store8=%lld atomic_wide=%lld\n", WJC_(WJC_OVF_CONV_LOWERED),
				WJC_(WJC_ATOMIC_STORE8_LOWERED), WJC_(WJC_ATOMIC_LOWERED));
			{
				/* Phase 5 (mini-wasm-lazy.inc). orphan, bank_fail, repair, notreal, drift and dead must read 0; bind is the
				 * liveness check. */
				printf ("[wasm-jit lazy] sites=%lld reserve=%lld reuse=%lld refuse wrapper=%lld shape=%lld unusable=%lld aot=%lld perm=%lld sig=%lld resv=%lld full=%lld"
					" | banks=%lld slots=%lld inst=%lld bank_fail=%lld dep_stub=%lld validate_only=%lld drift=%lld nogc_refused=%lld"
					" | bind=%lld real=%lld alias=%lld othersig=%lld notreal=%lld repair=%lld orphan=%lld dead=%lld | interp=%lld threw=%lld | arms=%lld residual=%lld\n",
					WJC_(WJC_LAZY_SITES), WJC_(WJC_LAZY_RESERVE), WJC_(WJC_LAZY_REUSE), WJC_(WJC_LAZY_REFUSE_WRAPPER), WJC_(WJC_LAZY_REFUSE_SHAPE), WJC_(WJC_LAZY_REFUSE_UNUSABLE),
					WJC_(WJC_LAZY_REFUSE_AOT), WJC_(WJC_LAZY_REFUSE_PERM), WJC_(WJC_LAZY_REFUSE_SIG), WJC_(WJC_LAZY_REFUSE_RESV),
					WJC_(WJC_LAZY_REFUSE_FULL), WJC_(WJC_LAZY_BANKS), WJC_(WJC_LAZY_POOL_SLOTS), WJC_(WJC_LAZY_BANK_INST),
					WJC_(WJC_LAZY_BANK_FAIL), WJC_(WJC_LAZY_DEP_STUB), WJC_(WJC_LAZY_VALIDATE_ONLY), WJC_(WJC_LAZY_SIG_DRIFT),
					WJC_(WJC_LAZY_NOGC_REFUSED), WJC_(WJC_LAZY_BIND), WJC_(WJC_LAZY_BIND_REAL), WJC_(WJC_LAZY_BIND_ALIAS),
					WJC_(WJC_LAZY_BIND_OTHER_SIG), WJC_(WJC_LAZY_BIND_NOTREAL), WJC_(WJC_LAZY_REPAIR), WJC_(WJC_LAZY_ORPHAN), WJC_(WJC_LAZY_DEAD),
					WJC_(WJC_LAZY_INTERP), WJC_(WJC_LAZY_INTERP_THREW), WJC_(WJC_LAZY_ARM), WJC_(WJC_LAZY_RESIDUAL));
			}
			{
				extern int mono_wasm_jit_math_intrins;
				printf ("[wasm-jit math-intrins] lowered=%lld (math_intrins=%d)\n", WJC_(WJC_MATH_INTRINS_LOWERED), mono_wasm_jit_math_intrins);
				{ extern int mono_wasm_jit_atomic_i8;
				  printf ("[wasm-jit atomic-i8] lowered=%lld (atomic_i8=%d)\n", WJC_(WJC_ATOMIC_I8_LOWERED), mono_wasm_jit_atomic_i8); }
				printf ("[wasm-jit devirt-vtype] refused=%lld\n", WJC_(WJC_DEVIRT_VALUETYPE));
				{ extern int mono_wasm_jit_aggr_inline_blocks;
				  printf ("[wasm-jit aggr-inline] refused=%lld (aggr_inline_blocks=%d)\n", WJC_(WJC_AGGR_INLINE_CAPPED), mono_wasm_jit_aggr_inline_blocks); }
				{ extern int mono_wasm_jit_vcall_vret;
				  printf ("[wasm-jit vcall-vret] byaddr=%lld scalar=%lld (vcall_vret=%d)\n", WJC_(WJC_VCALL2_BYADDR), WJC_(WJC_VCALL2_SCALAR), mono_wasm_jit_vcall_vret); }
				{ extern int mono_wasm_jit_icall_aot, mono_wasm_jit_direct_deps;
				  printf ("[wasm-jit icall-aot] sites=%lld (icall_aot=%d direct_deps=%d)\n", WJC_(WJC_ICALL_AOT_SITE), mono_wasm_jit_icall_aot, mono_wasm_jit_direct_deps); }
				{ extern int mono_wasm_jit_ldaddr_arg;
				  printf ("[wasm-jit ldaddr-arg] homed=%lld (ldaddr_arg=%d)\n", WJC_(WJC_LDADDR_ARG), mono_wasm_jit_ldaddr_arg); }
				{ extern int mono_wasm_jit_t2_max_body;
				  printf ("[wasm-jit t2-cap] capped=%lld (t2_max_body=%d)\n", WJC_(WJC_T2_BODY_CAPPED), mono_wasm_jit_t2_max_body); }
				{ extern int mono_wasm_jit_t1_max_body;
				  printf ("[wasm-jit t1-cap] capped=%lld (t1_max_body=%d)\n", WJC_(WJC_T1_BODY_CAPPED), mono_wasm_jit_t1_max_body); }
				{ extern int mono_wasm_jit_nce_flow; extern gint32 mono_wasm_jit_nce_violations;
				  printf ("[wasm-jit nce] checks=%lld elided_local=%lld elided_flow=%lld | tier 2: checks=%lld elided_local=%lld elided_flow=%lld | flow bodies=%lld skipped=%lld violations=%d (nce_flow=%d)\n",
					WJC_(WJC_NCE_CHECKS), WJC_(WJC_NCE_ELIDED_LOCAL), WJC_(WJC_NCE_ELIDED_FLOW), WJC_(WJC_NCE_T2_CHECKS), WJC_(WJC_NCE_T2_ELIDED_LOCAL),
					WJC_(WJC_NCE_T2_ELIDED_FLOW), WJC_(WJC_NCE_FLOW_BODIES), WJC_(WJC_NCE_FLOW_SKIPPED), (int) mono_wasm_jit_nce_violations, mono_wasm_jit_nce_flow); }
				{ extern int mono_wasm_jit_sparse_dispatch;
				  printf ("[wasm-jit sparse-dispatch] bodies=%lld labels=%lld targets=%lld miss=%lld (sparse_dispatch=%d)\n", WJC_(WJC_SPARSE_DISPATCH),
					WJC_(WJC_SPARSE_DISPATCH_LABELS), WJC_(WJC_SPARSE_DISPATCH_TARGETS), WJC_(WJC_SPARSE_DISPATCH_MISS), mono_wasm_jit_sparse_dispatch); }
				{ extern int mono_wasm_jit_max_compile_mb;
				  printf ("[wasm-jit mem-cap] capped=%lld (max_compile_mb=%d)\n", WJC_(WJC_COMPILE_MEM_CAPPED), mono_wasm_jit_max_compile_mb); }
				{ extern int mono_wasm_jit_coalesce_big;
				  printf ("[wasm-jit coalesce-big] methods=%lld pinned=%lld eh=%lld verified=%lld verify_fail=%lld (coalesce_big=%d)\n", WJC_(WJC_COALESCE_BIG),
					WJC_(WJC_COALESCE_BIG_PINNED), WJC_(WJC_COALESCE_BIG_EH), WJC_(WJC_COALESCE_BIG_VERIFIED), WJC_(WJC_COALESCE_BIG_VERIFY_FAIL), mono_wasm_jit_coalesce_big); }
				/* R371: how much of what the emitter writes sits in blocks that run only when something throws. Wire bytes
				 * of every compile that reached emission, bailed ones included. */
				printf ("[wasm-jit cold] bytes handler=%lld throw=%lld other=%lld | calls handler=%lld throw=%lld other=%lld | tier-2 cold=%lld of %lld\n",
					WJC_(WJC_COLD_BYTES_HANDLER), WJC_(WJC_COLD_BYTES_THROW), WJC_(WJC_COLD_BYTES_OTHER),
					WJC_(WJC_COLD_CALLS_HANDLER), WJC_(WJC_COLD_CALLS_THROW), WJC_(WJC_COLD_CALLS_OTHER),
					WJC_(WJC_COLD_T2_BYTES_COLD), WJC_(WJC_COLD_T2_BYTES_ALL));
				wj_oc_dump ();
				{ extern int mono_wasm_jit_s2_bb;
				  if (mono_wasm_jit_s2_bb)
					printf ("[wasm-jit prof-hints] hinted=%lld tier2_bodies=%lld never_ran_blocks=%lld of %lld flags=%lld (s2_bb=%d)\n",
						(long long) wj_prof_hint [0], (long long) wj_prof_hint [1], (long long) wj_prof_hint [2],
						(long long) wj_prof_hint [3], (long long) wj_s2_bb_emitted, mono_wasm_jit_s2_bb); }
				{ extern int mono_wasm_jit_t2_unit;
				  if (mono_wasm_jit_t2_unit)
					printf ("[wasm-jit t2u] roots=%lld sites=%lld callees=%lld | self=%lld wrapper=%lld notjit=%lld unstable=%lld eh=%lld big=%lld eligible=%lld (hot=%lld sites=%lld bytes=%lld) overflow=%lld (t2_unit=%d)\n",
						WJC_(WJC_T2U_ROOTS), WJC_(WJC_T2U_SITES), WJC_(WJC_T2U_CALLEES), WJC_(WJC_T2U_SELF), WJC_(WJC_T2U_WRAPPER),
						WJC_(WJC_T2U_NOTJIT), WJC_(WJC_T2U_UNSTABLE), WJC_(WJC_T2U_EH), WJC_(WJC_T2U_BIG), WJC_(WJC_T2U_ELIGIBLE),
						WJC_(WJC_T2U_ELIG_HOT), WJC_(WJC_T2U_ELIG_SITES), WJC_(WJC_T2U_ELIG_BYTES), WJC_(WJC_T2U_OVERFLOW), mono_wasm_jit_t2_unit); }
				{ extern int mono_wasm_jit_eh_rec;
				  printf ("[wasm-jit ehrec] emitted=%lld trim=%lld boundary_pop=%lld dispatch_norec=%lld unlink_inner=%lld unlink_outer=%lld (eh_rec=%d)\n",
					WJC_(WJC_EHREC_EMITTED), WJC_(WJC_EHREC_TRIM), WJC_(WJC_EHREC_BOUNDARY_POP), WJC_(WJC_EHREC_DISPATCH_NOREC),
					WJC_(WJC_EHREC_UNLINK_INNER), WJC_(WJC_EHREC_UNLINK_OUTER), mono_wasm_jit_eh_rec); }
				{ extern int mono_wasm_jit_eh_slim;
				  printf ("[wasm-jit ehslim] emitted=%lld finally_marked=%lld (eh_slim=%d) -- slim records share ehrec's trim, dispatch_norec and unlink counts\n",
					WJC_(WJC_EHSLIM_EMITTED), WJC_(WJC_EHSLIM_FIN_MARK), mono_wasm_jit_eh_slim); }
				{ extern int mono_wasm_jit_recv_class;
				  extern gint32 mono_wasm_jit_recv_wrong;
				  printf ("[wasm-jit recv] frames=%lld sites=%lld unresolved=%lld overridden=%lld gi_pred=%lld gi_emitted=%lld arm_pred=%lld arm_emitted=%lld widened=%lld filtered=%lld (recv_class=%d) verify wrong=%d (S3 & 16 sites too) -- wrong MUST be 0 unless recv_class has 16\n",
					WJC_(WJC_RECV_FRAMES), WJC_(WJC_RECV_SITE), WJC_(WJC_RECV_UNRESOLVED), WJC_(WJC_RECV_OVERRIDDEN), WJC_(WJC_RECV_GI_PRED),
					WJC_(WJC_RECV_GI_EMITTED), WJC_(WJC_RECV_ARM_PRED), WJC_(WJC_RECV_ARM_EMITTED), WJC_(WJC_RECV_WIDENED), WJC_(WJC_RECV_FILTERED),
					mono_wasm_jit_recv_class, (int) mono_wasm_jit_recv_wrong); }
				{ extern int mono_wasm_jit_prof_sample, mono_wasm_jit_prof_decay, mono_wasm_jit_pred_pct;
				  extern void mono_wasm_jit_prof_sample_stats (guint32 *sampled, guint32 *unresolved, guint32 *decays);
				  guint32 _ps = 0, _pu = 0, _pd = 0;
				  mono_wasm_jit_prof_sample_stats (&_ps, &_pu, &_pd);
				  printf ("[wasm-jit profsample] sites=%lld sampled=%u unresolved=%u decays=%u (prof_sample=%d prof_decay=%d pred_pct=%d)\n",
					WJC_(WJC_PROF_SAMPLE_SITES), _ps, _pu, _pd, mono_wasm_jit_prof_sample, mono_wasm_jit_prof_decay, mono_wasm_jit_pred_pct); }
				{ extern int mono_wasm_jit_pin_alias, mono_wasm_jit_f4;
				  printf ("[wasm-jit pinalias] carriers=%lld bad=%lld rt_bad=%lld f4_klass=%lld f4_vt_move=%lld (pin_alias=%d f4=%d) -- bad and rt_bad MUST be 0 unless pin_alias=3\n",
					WJC_(WJC_PIN_ALIAS_CARRIERS), WJC_(WJC_PIN_ALIAS_BAD), WJC_(WJC_PIN_ALIAS_RT_BAD), WJC_(WJC_F4_KLASS_NONREF), WJC_(WJC_F4_VT_MOVE_NONREF),
					mono_wasm_jit_pin_alias, mono_wasm_jit_f4); }
				{ extern int mono_wasm_jit_arraycopy_on, mono_wasm_jit_s2_hot_limit;
				  printf ("[wasm-jit arraycopy] sites=%lld fast=%lld declined=%lld (arraycopy=%d, s2 hot limit %d: Array.Copy tries a C copy first; cross-type too, each element checked as stored)\n",
					WJC_(WJC_ARRAYCOPY_SITES), WJC_(WJC_ARRAYCOPY_FAST), WJC_(WJC_ARRAYCOPY_DECLINED), mono_wasm_jit_arraycopy_on, mono_wasm_jit_s2_hot_limit); }
				{ extern int mono_wasm_jit_fill;
				  printf ("[wasm-jit fill] loops=%lld (fill=%d: store loops given a memory.fill guard, at least that many bytes)\n",
					WJC_(WJC_FILL_LOOPS), mono_wasm_jit_fill); }
				{ extern int mono_wasm_jit_hash_inline;
				  printf ("[wasm-jit hashinline] sites=%lld (hash_inline=%d: RuntimeHelpers.GetHashCode reads the lock word inline; default 1)\n",
					WJC_(WJC_HASH_INLINE_SITES), mono_wasm_jit_hash_inline); }
				{ extern int mono_wasm_jit_inline_fwd, mono_wasm_jit_pinvoke_aot;
				  printf ("[wasm-jit inlinefwd] skips=%lld (inline_fwd=%d: forwarders inlined without a depth level, at most that many a stack) | pinvoke_aot=%d\n",
					WJC_(WJC_INLINE_FWD_SKIP), mono_wasm_jit_inline_fwd, mono_wasm_jit_pinvoke_aot); }
				{ extern int mono_wasm_jit_select;
				  printf ("[wasm-jit select] diamonds=%lld triangles=%lld values=%lld refused=%lld chains=%lld (select=%d: 1 tier 2, 2 tier 1, 32 branch chains)\n",
					WJC_(WJC_SELECT_DIAMONDS), WJC_(WJC_SELECT_TRIANGLES), WJC_(WJC_SELECT_VALUES), WJC_(WJC_SELECT_REFUSED),
					WJC_(WJC_SELECT_CHAINS), mono_wasm_jit_select); }
				{ extern int mono_wasm_jit_pin_cold;
				  printf ("[wasm-jit pincold] methods=%lld cold_refs=%lld flush_stores=%lld (pin_cold=%d; 1 on, 2 = EH record methods, 4 = GI fallbacks cold, 8 = split cold tails; default 5)\n",
					WJC_(WJC_PIN_COLD_METHODS), WJC_(WJC_PIN_COLD_VREGS), WJC_(WJC_PIN_COLD_FLUSHES), mono_wasm_jit_pin_cold); }
				{ extern int mono_wasm_jit_slot_share;
				  printf ("[wasm-jit slotshare] methods=%lld slots_saved=%lld too_big=%lld (slot_share=%d; 2 = the positive control)\n",
					WJC_(WJC_SLOT_SHARE_METHODS), WJC_(WJC_SLOT_SHARE_SAVED), WJC_(WJC_SLOT_SHARE_BIG), mono_wasm_jit_slot_share);
				{ extern int mono_wasm_jit_cha_census; extern gint64 mono_wasm_jit_cha_census_n [2]; extern gint32 mono_wasm_jit_cha_census_sites [2];
				  if (mono_wasm_jit_cha_census)
					printf ("[wasm-jit chacensus] guard executions first=%lld dominated=%lld | sites first=%d dominated=%d (dominated: an earlier guard of the body on every path, no GC point since)\n",
						(long long) mono_wasm_jit_cha_census_n [0], (long long) mono_wasm_jit_cha_census_n [1],
						mono_wasm_jit_cha_census_sites [0], mono_wasm_jit_cha_census_sites [1]);
				  if (mono_wasm_jit_cha_census & 2) {
					extern gint64 mono_wasm_jit_cha_recv_n [4], mono_wasm_jit_cha_recv_entry [4]; extern gint32 mono_wasm_jit_cha_recv_sites [4];
					printf ("[wasm-jit chacensus] by receiver: argument=%lld field=%lld deeper=%lld other=%lld | sites %d / %d / %d / %d | entry checks: argument guards %lld entries %lld words, with field guards %lld entries %lld words\n",
						(long long) mono_wasm_jit_cha_recv_n [0], (long long) mono_wasm_jit_cha_recv_n [1],
						(long long) mono_wasm_jit_cha_recv_n [2], (long long) mono_wasm_jit_cha_recv_n [3],
						mono_wasm_jit_cha_recv_sites [0], mono_wasm_jit_cha_recv_sites [1], mono_wasm_jit_cha_recv_sites [2],
						mono_wasm_jit_cha_recv_sites [3],
						(long long) mono_wasm_jit_cha_recv_entry [0], (long long) mono_wasm_jit_cha_recv_entry [1],
						(long long) mono_wasm_jit_cha_recv_entry [2], (long long) mono_wasm_jit_cha_recv_entry [3]);
				  } } }
				{ extern int mono_wasm_jit_cha_depchk, mono_wasm_jit_cha_trust; extern gint32 mono_wasm_jit_cha_depchk_bodies, mono_wasm_jit_cha_depchk_sites,
				    mono_wasm_jit_cha_depchk_entries, mono_wasm_jit_cha_depchk_marks, mono_wasm_jit_cha_depchk_handler; extern gint64 mono_wasm_jit_cha_depchk_exec;
				  extern gint64 mono_wasm_jit_cha_depchk_stores; extern gint32 mono_wasm_jit_cha_depchk_nolive;
				  if (mono_wasm_jit_cha_depchk & 32)
					printf ("[wasm-jit chadep] exits storing their live locals: stores emitted=%lld, bodies without liveness (too large)=%d\n",
						(long long) mono_wasm_jit_cha_depchk_stores, mono_wasm_jit_cha_depchk_nolive);
				  if (mono_wasm_jit_cha_depchk)
					printf ("[wasm-jit chadep] bodies=%d after-call checks=%d entry checks=%d elided-site marks=%d handlers unchecked=%d executed=%lld (cha_depchk=%d: 1 a word per body, 2 one shared word, 4 planned, 8 counted, 16 dense words, 32 exits store live locals; cha_trust=%d: an instrument, bodies whose guards CHA_TRUST=1 or 3 dropped)\n",
						mono_wasm_jit_cha_depchk_bodies, mono_wasm_jit_cha_depchk_sites, mono_wasm_jit_cha_depchk_entries, mono_wasm_jit_cha_depchk_marks,
						mono_wasm_jit_cha_depchk_handler, (long long) mono_wasm_jit_cha_depchk_exec, mono_wasm_jit_cha_depchk, mono_wasm_jit_cha_trust); }
				{ extern int mono_wasm_jit_cha_flip_wait; extern gint32 mono_wasm_jit_cha_flipw_n [4]; extern gint64 mono_wasm_jit_cha_flipw_us [2];
				  if (mono_wasm_jit_cha_flip_wait)
					printf ("[wasm-jit chaflip] late flips waited for every thread=%d (total %lld us, max %lld us), skipped=%d, timed out at 10 s=%d (cha_flip_wait=1: an instrument; timed out must read 0)\n",
						mono_wasm_jit_cha_flipw_n [0], (long long) mono_wasm_jit_cha_flipw_us [0], (long long) mono_wasm_jit_cha_flipw_us [1],
						mono_wasm_jit_cha_flipw_n [1], mono_wasm_jit_cha_flipw_n [2]); }
				{ extern int mono_wasm_jit_cha_trust; extern gint32 mono_wasm_jit_cha_zero_n [2], mono_wasm_jit_cha_trap_n [2];
				  if (mono_wasm_jit_cha_trust == 4)
					printf ("[wasm-jit chazero] guard word loads emitted as 0=%d lost to a pass=%d (cha_trust=4: an instrument, 0's IR with every guard word read as 0)\n",
						mono_wasm_jit_cha_zero_n [0], mono_wasm_jit_cha_zero_n [1]);
				  if (mono_wasm_jit_cha_trust == 5)
					printf ("[wasm-jit chatrap] guard miss blocks emitted as a trap=%d guards without one=%d (cha_trust=5: an instrument, 0's IR with each guard's miss a trap, its word one never set)\n",
						mono_wasm_jit_cha_trap_n [0], mono_wasm_jit_cha_trap_n [1]); }
				{ extern int mono_wasm_jit_cha_deopt, mono_wasm_jit_cha_deopt_live; extern gint64 mono_wasm_jit_cha_deopt_n [9]; extern WjUgRec *volatile mono_wasm_jit_ug_recs;
				  WjUgRec *top [8] = { 0 }, *ur;
				  gint64 usum = 0; int unrec = 0, uhit = 0, uasked = 0, uk;
				  for (ur = mono_wasm_jit_ug_recs; ur; ur = ur->next) {
					WjUgRec *c = ur;
					unrec++;
					usum += ur->count;
					if (ur->count) uhit++;
					if (ur->flag) uasked++;
					for (uk = 0; uk < 8 && c; ++uk)   /* insertion into the top 8 by count */
						if (!top [uk] || c->count > top [uk]->count) { WjUgRec *t = top [uk]; top [uk] = c; c = t; }
				  }
				  mono_wasm_jit_cha_deopt_n [3] = usum;
				  if (mono_wasm_jit_cha_deopt) {
					printf ("[wasm-jit chadeopt] split bodies recorded=%d that deopted=%d that asked re-emission=%d\n", unrec, uhit, uasked);
					for (uk = 0; uk < 8 && top [uk] && top [uk]->count; ++uk)
						printf ("[wasm-jit chadeopt] top %d: deopts=%lld stubs=%d tier=%d asked=%d %s\n", uk, (long long) top [uk]->count,
							top [uk]->nstubs, top [uk]->tier, top [uk]->flag, top [uk]->name);
				  }
				  if (mono_wasm_jit_cha_deopt)
					printf ("[wasm-jit chadeopt] bodies split into U and G=%lld deopt stubs=%lld bodies refused=%lld deopts executed=%lld re-emissions queued=%lld without a descriptor=%lld locals zeroed at stubs=%lld left live=%lld liveness skipped=%lld (cha_deopt=%d: 1 on, 2 without re-emission, 3 U reads each such guard word as set, 4 and 5 G code only; cha_deopt_live=%d)\n",
						(long long) mono_wasm_jit_cha_deopt_n [0], (long long) mono_wasm_jit_cha_deopt_n [1],
						(long long) mono_wasm_jit_cha_deopt_n [2], (long long) mono_wasm_jit_cha_deopt_n [3],
						(long long) mono_wasm_jit_cha_deopt_n [4], (long long) mono_wasm_jit_cha_deopt_n [5],
						(long long) mono_wasm_jit_cha_deopt_n [6], (long long) mono_wasm_jit_cha_deopt_n [8],
						(long long) mono_wasm_jit_cha_deopt_n [7], mono_wasm_jit_cha_deopt,
						mono_wasm_jit_cha_deopt_live); }
				{ extern int mono_wasm_jit_cha_fb_slim; extern gint32 mono_wasm_jit_cha_fb_slim_sites, mono_wasm_jit_cha_fb_slim_seen;
				  extern int mono_wasm_jit_cha_fb_nogc; extern gint32 mono_wasm_jit_cha_fb_nogc_calls;
				  printf ("[wasm-jit chafb] sites=%d seen=%d (cha_fb_slim=%d: 1 way 0 + the stub, 2 the stub alone) nogc calls=%d (cha_fb_nogc=%d)\n",
					mono_wasm_jit_cha_fb_slim_sites, mono_wasm_jit_cha_fb_slim_seen, mono_wasm_jit_cha_fb_slim,
					mono_wasm_jit_cha_fb_nogc_calls, mono_wasm_jit_cha_fb_nogc); }
				{ extern int mono_wasm_jit_tls_sd;
				  printf ("[wasm-jit tlssd] sites=%lld (tls_sd=%d)\n", WJC_(WJC_TLS_SD_SITES), mono_wasm_jit_tls_sd); }
				{ extern int mono_wasm_jit_ilofs_dedupe;
				  printf ("[wasm-jit ilofsdedupe] blocks=%lld skipped=%lld rt_bad=%lld (ilofs_dedupe=%d) -- rt_bad MUST be 0 unless ilofs_dedupe=3\n",
					WJC_(WJC_ILOFS_DEDUPE_BLOCKS), WJC_(WJC_ILOFS_DEDUPE_SITES), WJC_(WJC_ILOFS_DEDUPE_RT_BAD), mono_wasm_jit_ilofs_dedupe); }
				{ extern int mono_wasm_jit_divrem;
				  printf ("[wasm-jit divrem] ovf_checks=%lld dropped=%lld | kept: no_pred=%lld edge=%lld no_cmp=%lld class=%lld temps=%lld (divrem=%d)\n",
					WJC_(WJC_DIVREM_OVF_CHECKS), WJC_(WJC_DIVREM_OVF_DROPPED), WJC_(WJC_DIVREM_NO_PRED), WJC_(WJC_DIVREM_EDGE),
					WJC_(WJC_DIVREM_NO_CMP), WJC_(WJC_DIVREM_CLASS), WJC_(WJC_DIVREM_TEMPS), mono_wasm_jit_divrem); }
				{ extern gint64 mono_meta_arena_bytes, mono_meta_arena_chunks, mono_meta_arena_allocs;
				  extern int mono_meta_arena_enabled (void);
				  printf ("[wasm-jit metaarena] allocs=%lld bytes=%lld chunks=%lld (MONO_WASM_META_ARENA=%d)\n",
					(long long) mono_meta_arena_allocs, (long long) mono_meta_arena_bytes, (long long) mono_meta_arena_chunks,
					mono_meta_arena_enabled ()); }
				{ extern int mono_wasm_jit_b4_ic;
				  printf ("[wasm-jit b4ic] sites=%lld edges=%lld noprof=%lld nofslot=%lld (b4_ic=%d%%)\n",
					WJC_(WJC_B4_IC_SITES), WJC_(WJC_B4_IC_EDGES), WJC_(WJC_B4_IC_NOPROF), WJC_(WJC_B4_IC_NOFSLOT), mono_wasm_jit_b4_ic); }
				{ extern int mono_wasm_jit_pic_l0;
				  printf ("[wasm-jit picl0] sites=%lld notlive=%lld (pic_l0=%d) -- notlive MUST be 0\n",
					WJC_(WJC_PIC_L0_SITES), WJC_(WJC_PIC_L0_NOTLIVE), mono_wasm_jit_pic_l0); }
				{ extern int mono_wasm_jit_t1_globals;
				  printf ("[wasm-jit t1globals] entry_sites=%lld loop_sites=%lld (t1_globals=%d)\n",
					WJC_(WJC_T1G_ENTRY_SITES), WJC_(WJC_T1G_LOOP_SITES), mono_wasm_jit_t1_globals); }
				{ extern int mono_wasm_jit_poll_local, mono_wasm_jit_t1_tee;
				  printf ("[wasm-jit polllocal] bodies=%lld sites=%lld t1_tee_sites=%lld (poll_local=%d t1_tee=%d)\n",
					WJC_(WJC_POLL_LOCAL_BODIES), WJC_(WJC_POLL_LOCAL_SITES), WJC_(WJC_T1_TEE_SITES), mono_wasm_jit_poll_local,
					mono_wasm_jit_t1_tee); }
				{ extern int mono_wasm_jit_eh_jtab;
				  printf ("[wasm-jit ehjt] frames=%lld built=%lld nodesc=%lld disagree=%lld disagree_unreach=%lld unnested=%lld (eh_jtab=%d) -- nodesc and disagree MUST be 0\n",
					WJC_(WJC_EHJT_FRAMES), WJC_(WJC_EHJT_BUILT), WJC_(WJC_EHJT_NODESC), WJC_(WJC_EHJT_DISAGREE),
					WJC_(WJC_EHJT_DISAGREE_UNREACH), WJC_(WJC_EHJT_UNNESTED), mono_wasm_jit_eh_jtab); }
				{ extern int mono_wasm_jit_eh_inline, mono_wasm_jit_eh_inline_maxcl, mono_wasm_jit_eh_inline_root_pct;
				  printf ("[wasm-jit ehinl] accepted=%lld clauses catch=%lld finally=%lld fault=%lld | refused kind=%lld class=%lld nest=%lld site=%lld cap=%lld other=%lld"
					" | rollback=%lld new_eh_root=%lld shadows=%lld | retry=%lld ok=%lld | hot_admit=%lld freq_raised=%lld root_hot=%lld root_cold=%lld (eh_inline=0x%x maxcl=%d root_pct=%d)\n",
					WJC_(WJC_EHINL_ACCEPTED), WJC_(WJC_EHINL_CATCH), WJC_(WJC_EHINL_FINALLY), WJC_(WJC_EHINL_FAULT),
					WJC_(WJC_EHINL_REFUSED_KIND), WJC_(WJC_EHINL_REFUSED_CLASS), WJC_(WJC_EHINL_REFUSED_NEST),
					WJC_(WJC_EHINL_REFUSED_SITE), WJC_(WJC_EHINL_REFUSED_CAP), WJC_(WJC_EHINL_REFUSED_OTHER),
					WJC_(WJC_EHINL_ROLLBACK), WJC_(WJC_EHINL_NEW_EH_ROOT), WJC_(WJC_EHINL_SHADOWS),
					WJC_(WJC_EHINL_RETRY), WJC_(WJC_EHINL_RETRY_OK), WJC_(WJC_EHINL_HOT_ADMIT), WJC_(WJC_EHINL_FREQ_RAISED), WJC_(WJC_EHINL_ROOT_HOT),
					WJC_(WJC_EHINL_ROOT_COLD), mono_wasm_jit_eh_inline, mono_wasm_jit_eh_inline_maxcl, mono_wasm_jit_eh_inline_root_pct); }
				{ extern int mono_wasm_jit_exc_pin;
				  printf ("[wasm-jit excpin] raised=%lld pinned=%lld gc_during=%lld (exc_pin=%d) -- gc_during counts raises a collection ran under\n",
					WJC_(WJC_EXC_RAISED), WJC_(WJC_EXC_PINNED), WJC_(WJC_EXC_GC_DURING), mono_wasm_jit_exc_pin); }
			}
			{
				extern int mono_wasm_jit_t2_static_pred;
				printf ("[wasm-jit t2-static] predicted=%lld emitted=%lld (t2_static_pred=%d)\n", WJC_(WJC_T2_GI_STATIC_PRED),
					WJC_(WJC_T2_GI_STATIC_EMITTED), mono_wasm_jit_t2_static_pred);
				{ extern int mono_wasm_jit_t2_cold_pred;
				  printf ("[wasm-jit t2-cold] gi=%lld gi_inl=%lld arm=%lld (t2_cold_pred=%d)\n", WJC_(WJC_T2_COLD_PRED_GI),
					WJC_(WJC_T2_COLD_PRED_GI_INL), WJC_(WJC_T2_COLD_PRED_ARM), mono_wasm_jit_t2_cold_pred); }
				{ extern int mono_wasm_jit_prof_ancestors;
				  printf ("[wasm-jit prof-anc] found=%lld gi=%lld arm=%lld (prof_ancestors=%d)\n", WJC_(WJC_PROF_ANC_FOUND),
					WJC_(WJC_PROF_ANC_GI), WJC_(WJC_PROF_ANC_ARM), mono_wasm_jit_prof_ancestors); }
				{ extern int mono_wasm_jit_t2_loop_count;
				  printf ("[wasm-jit undef-local] typed=%lld\n", WJC_(WJC_UNDEF_LOCAL));
				  { extern int mono_wasm_jit_t2_gi_bimorphic;
				    printf ("[wasm-jit t2-gi2] poly_arm1=%lld candidate=%lld emitted=%lld late=%lld retry=%lld retry_ok=%lld (t2_gi_bimorphic=%d)\n",
					WJC_(WJC_T2_GI2_POLY_ARM1), WJC_(WJC_T2_GI2_CANDIDATE), WJC_(WJC_T2_GI2_EMITTED), WJC_(WJC_T2_GI2_LATE),
					WJC_(WJC_T2_GI2_RETRY), WJC_(WJC_T2_GI2_RETRY_OK), mono_wasm_jit_t2_gi_bimorphic); }
				  printf ("[wasm-jit t2-loop] sites=%lld t2c_hits=%lld t2c_requested=%lld (t2_loop_count=%d)\n", WJC_(WJC_T2_LOOP_SITES),
					WJC_(WJC_T2C_HITS), WJC_(WJC_T2C_REQUESTED), mono_wasm_jit_t2_loop_count); }
			}
			{
				extern int mono_wasm_jit_t2_rearm;
				printf ("[wasm-jit t2-rearm] rearmed=%lld (t2_rearm=%d)\n", WJC_(WJC_T2_REARMED), mono_wasm_jit_t2_rearm);
			}
			{
				extern int mono_wasm_jit_t2_colocate;
				printf ("[wasm-jit t2-colocate] skipped=%lld (t2_colocate=%d)\n", WJC_(WJC_COLOCATE_T2_SKIP), mono_wasm_jit_t2_colocate);
				{
					extern int mono_wasm_jit_branch_hints;
					printf ("[wasm-jit hints] ool=%lld ic=%lld (branch_hints=%d)\n", WJC_(WJC_BRANCH_HINT_OOL), WJC_(WJC_BRANCH_HINT_IC), mono_wasm_jit_branch_hints);
				}
			}
			{
				/* R335: the sampler's own losses. Under T2_SAMPLE_LOOP an entry poll defers a sample to the next loop
				 * back-edge; `dropped` is a sample no back-edge took within 64 polls, `late` one taken > 2 ms after
				 * its tick. Ungated counters (the edge sampler's), printed here because its own dump needs EDGE_SAMPLE. */
				extern int mono_wasm_jit_t2_sample_loop;
				printf ("[wasm-jit t2-sampler] ticks=%lld late=%lld dropped=%lld loop_owed=%lld loop_credit=%lld loop_late=%lld (t2_sample_loop=%d)\n",
					(long long) mono_wasm_jit_counters [WJC_EDGE_TICKS], (long long) mono_wasm_jit_counters [WJC_EDGE_LATE],
					(long long) mono_wasm_jit_counters [WJC_EDGE_DROPPED], (long long) mono_wasm_jit_counters [WJC_T2_LOOP_OWED],
					(long long) mono_wasm_jit_counters [WJC_T2_LOOP_CREDIT], (long long) mono_wasm_jit_counters [WJC_T2_LOOP_LATE],
					mono_wasm_jit_t2_sample_loop);
			}
		}
		printf ("[wasm-jit t2] samples=%lld requested=%lld compiled=%lld failed=%lld refused=%lld"
			" giveup=%lld | gi emitted=%lld nopred=%lld (norec %lld [canon has it %lld] cold %lld poly %lld; root %lld, inlinee: no-im %lld norec %lld cold %lld poly %lld) | prof_origin used=%lld fallback=%lld (t2=%d threshold=%d max=%d origin=%d)\n",
			WJC_(WJC_T2_SAMPLES), WJC_(WJC_T2_REQUESTED), WJC_(WJC_T2_COMPILED), WJC_(WJC_T2_FAILED),
			WJC_(WJC_T2_REFUSED), WJC_(WJC_T2_GIVEUP), WJC_(WJC_T2_GI_EMITTED), WJC_(WJC_T2_GI_NOPRED),
			WJC_(WJC_T2_GI_NOREC), WJC_(WJC_T2_GI_NOREC_CANON), WJC_(WJC_T2_GI_COLD), WJC_(WJC_T2_GI_POLY),
			WJC_(WJC_T2_GI_SITE_ROOT), WJC_(WJC_T2_GI_INL_NOIM), WJC_(WJC_T2_GI_INL_NOREC), WJC_(WJC_T2_GI_INL_COLD),
			WJC_(WJC_T2_GI_INL_POLY),
			WJC_(WJC_PROF_ORIGIN_USED), WJC_(WJC_PROF_ORIGIN_FALLBACK),
			mono_wasm_jit_t2, mono_wasm_jit_t2_threshold, mono_wasm_jit_t2_max, mono_wasm_jit_prof_origin);
	}
#ifdef HOST_BROWSER
	/* ALL of them, not a top-N. The tail is 72%% of inlined sites, and a site count is not an execution
	 * count -- a one-site callee can be white hot -- so a truncated list cannot answer the weighting
	 * question it exists for. */
	{ extern void mono_wasm_jit_dump_guarded_inlines (int topn); mono_wasm_jit_dump_guarded_inlines (1024); }
	{ extern int mono_wasm_jit_t2; extern void mono_wasm_jit_dump_t2 (int topn); if (mono_wasm_jit_t2) mono_wasm_jit_dump_t2 (4096); }   /* R331: every row -- a low-sample hot method sat below the old top 120 */
	{ extern int mono_wasm_jit_t2; extern void mono_wasm_jit_dump_t2_refusals (int topn); if (mono_wasm_jit_t2) mono_wasm_jit_dump_t2_refusals (60); }
	{ extern void mono_wasm_jit_dump_sites (void); mono_wasm_jit_dump_sites (); }   /* MONO_WASM_JIT_SITE_COUNT */
	{ extern int mono_wasm_jit_cast_census; extern void mono_wasm_jit_cast_census_dump (void);
	  if (mono_wasm_jit_cast_census) mono_wasm_jit_cast_census_dump (); }   /* MONO_WASM_JIT_CAST_CENSUS */
	{ extern void mono_wasm_jit_roles_dump (void); mono_wasm_jit_roles_dump (); }   /* MONO_WASM_JIT_ROLES */
#endif
	{ extern int mono_wasm_jit_f4;
	  printf ("[wasm-jit f4] vt_nonref=%lld vt_reuse=%lld ic_memo=%lld arm_memo=%lld (f4=%d)\n",
		WJC_(WJC_F4_VT_NONREF), WJC_(WJC_F4_VT_REUSE), WJC_(WJC_F4_IC_MEMO), WJC_(WJC_F4_ARM_MEMO), mono_wasm_jit_f4); }
	printf ("[wasm-jit s2 gi] hot_sites=%lld cold=%lld raised=%lld unknown=%lld | cha context passed=%lld\n", WJC_(WJC_S2_GI_HOT_SITES),
		WJC_(WJC_S2_GI_COLD), WJC_(WJC_S2_GI_RAISED), WJC_(WJC_S2_GI_UNKNOWN), WJC_(WJC_S2_GI_CHA_CTX));
	{ extern int mono_wasm_jit_t2_strict;
	  printf ("[wasm-jit t2 strict] try=%lld ok=%lld (t2_strict=%d)\n", WJC_(WJC_T2_STRICT_TRY), WJC_(WJC_T2_STRICT_OK), mono_wasm_jit_t2_strict); }
	{ extern int mono_wasm_jit_s4;
	  printf ("[wasm-jit s4] seen=%lld rewritten=%lld meet=%lld ckey=%lld hoisted=%lld | cold-edge pending=%lld materialized=%lld hits=%lld (s4=%d; 16 kinds, 32 hoist, 128 cold-edge)\n",
	          WJC_(WJC_S4_SEEN), WJC_(WJC_S4_REWRITTEN), WJC_(WJC_S4_MEET), WJC_(WJC_S4_CKEY), WJC_(WJC_S4_HOISTED),
	          WJC_(WJC_S4_COMP_PENDING), WJC_(WJC_S4_COMP_MAT), WJC_(WJC_S4_COMP_HITS), mono_wasm_jit_s4); }
	{ extern int mono_wasm_jit_cmp_sink;
	  printf ("[wasm-jit cmpsink] br=%lld exc=%lld (cmp_sink=%d: 1 cold branches, 2 throw branches)\n",
	          WJC_(WJC_CMP_SINK_BR), WJC_(WJC_CMP_SINK_EXC), mono_wasm_jit_cmp_sink); }
	{ extern void mono_wasm_jit_cha_wrong_dump (void); mono_wasm_jit_cha_wrong_dump (); }
	{ extern void mono_wasm_jit_cha_rta_dump (void); mono_wasm_jit_cha_rta_dump (); }
	{ extern int mono_wasm_jit_s3, mono_wasm_jit_cha_novt, mono_wasm_jit_cha_miss_mid; extern gint32 mono_wasm_jit_cha_wrong, mono_wasm_jit_cha_rescued;
	  gint32 cr = 0, cm = 0, rot = 0;
	  mono_class_cha_stats (&cr, &cm);
	  printf ("[wasm-jit s3] records=%d marked=%d late=%d | gi pred=%lld static=%lld prof=%lld overridden=%lld emitted=%lld missmid=%lld rescued=%d | arm pred=%lld overridden=%lld emitted=%lld verify=%lld | wrong=%d (s3=%d t2only=%d novt=%d dense=%d shared=%d rot=%d miss_mid=%d of 1 slot | 2 own, miss block cold)\n",
		cr, cm, mono_class_cha_late_flips (), WJC_(WJC_S3_GI_PRED), WJC_(WJC_S3_GI_STATIC), WJC_(WJC_S3_GI_PROF), WJC_(WJC_S3_GI_OVERRIDDEN), WJC_(WJC_S3_GI_EMITTED),
		WJC_(WJC_S3_GI_MISSMID), mono_wasm_jit_cha_rescued, WJC_(WJC_S3_ARM_PRED),
		WJC_(WJC_S3_ARM_OVERRIDDEN), WJC_(WJC_S3_ARM_EMITTED), WJC_(WJC_S3_VERIFY_SITES), mono_wasm_jit_cha_wrong, mono_wasm_jit_s3, (mono_wasm_jit_s3 & 8) ? 1 : 0,
		mono_wasm_jit_cha_novt, mono_class_cha_dense (), mono_class_cha_shared (&rot), rot, mono_wasm_jit_cha_miss_mid); }
	{ extern gint32 mono_wasm_jit_eh_norec_n;
	  if (g_getenv ("MONO_WASM_JIT_EH_NOREC"))
		printf ("[wasm-jit ehnorec] bodies emitted without their record=%d (list %s)\n", mono_wasm_jit_eh_norec_n, g_getenv ("MONO_WASM_JIT_EH_NOREC")); }
	{ extern gint32 mono_wasm_jit_eh_drop_n [3];
	  if (g_getenv ("MONO_WASM_JIT_EH_DROP"))
		printf ("[wasm-jit ehdrop] compiled clause-free=%d refused: finally or fault=%d, a region=%d (list %s)\n",
			mono_wasm_jit_eh_drop_n [0], mono_wasm_jit_eh_drop_n [1], mono_wasm_jit_eh_drop_n [2], g_getenv ("MONO_WASM_JIT_EH_DROP")); }
	{ extern int mono_wasm_jit_cha_retired; extern gint64 mono_wasm_jit_cha_retired_n [5]; extern gint32 mono_wasm_jit_cha_retired_hits;
	  /* MONO_WASM_JIT_CHA_RETIRED and plan WP4c's count (mini-wasm.c, class-setup-vtable.c) */
	  printf ("[wasm-jit chaold] sites=%lld left (lazy frame)=%lld | re-emissions queued=%lld no descriptor=%lld | path taken=%d | late flips in a JIT compile=%d of %d (chaold=%d)\n",
		(long long) mono_wasm_jit_cha_retired_n [0], (long long) mono_wasm_jit_cha_retired_n [1], (long long) mono_wasm_jit_cha_retired_n [2],
		(long long) mono_wasm_jit_cha_retired_n [3], mono_wasm_jit_cha_retired_hits, mono_class_cha_late_flips_compiling (),
		mono_class_cha_late_flips (), mono_wasm_jit_cha_retired); }
	{ extern int mono_wasm_jit_cha_dep, mono_wasm_jit_cha_dep_eh, mono_wasm_jit_cha_dep_pure; extern gint32 mono_wasm_jit_cha_dep_ehtab; extern gint64 mono_wasm_jit_cha_dep_n [16]; extern gint32 mono_wasm_jit_cha_dep_exits;
	  extern gint32 mono_wasm_jit_cha_flipw_n [4];
	  /* MONO_WASM_JIT_CHA_DEP (mini-wasm.c, the counters' key there) */
	  if (mono_wasm_jit_cha_dep)
		printf ("[wasm-jit chadep] bodies split=%lld refused: EH=%lld lazy frame=%lld no liveness=%lld other=%lld | sites unreachable (guards kept)=%lld | "
			"checks at entry=%lld after a call=%lld after another GC point=%lld in a poll=%lld | blocks split=%lld locals stored=%lld "
			"spill slots=%lld G bytes=%lld | exits=%u (stats only, mod 2^32) re-emissions asked=%lld | words set=%d links=%d | flips waited=%d "
			"did not wait=%d timed out=%d no dependent body=%d (cha_dep=%d eh=%d pure=%d) G EH tables=%d\n",
			(long long) mono_wasm_jit_cha_dep_n [0], (long long) mono_wasm_jit_cha_dep_n [1], (long long) mono_wasm_jit_cha_dep_n [2],
			(long long) mono_wasm_jit_cha_dep_n [3], (long long) mono_wasm_jit_cha_dep_n [4], (long long) mono_wasm_jit_cha_dep_n [12],
			(long long) mono_wasm_jit_cha_dep_n [5], (long long) mono_wasm_jit_cha_dep_n [6], (long long) mono_wasm_jit_cha_dep_n [7],
			(long long) mono_wasm_jit_cha_dep_n [8], (long long) mono_wasm_jit_cha_dep_n [9], (long long) mono_wasm_jit_cha_dep_n [10],
			(long long) mono_wasm_jit_cha_dep_n [15], (long long) mono_wasm_jit_cha_dep_n [11], (unsigned) mono_wasm_jit_cha_dep_exits,
			(long long) mono_wasm_jit_cha_dep_n [14], mono_class_cha_dep_retired (), mono_class_cha_dep_links (), mono_wasm_jit_cha_flipw_n [0],
			mono_wasm_jit_cha_flipw_n [1], mono_wasm_jit_cha_flipw_n [2], mono_wasm_jit_cha_flipw_n [3], mono_wasm_jit_cha_dep, mono_wasm_jit_cha_dep_eh, mono_wasm_jit_cha_dep_pure,
			mono_wasm_jit_cha_dep_ehtab);
	  if (mono_wasm_jit_cha_dep && mono_wasm_jit_stats) {
		extern gint64 mono_wasm_jit_cha_dep_exec [4], mono_wasm_jit_cha_dep_exec_op [OP_LAST];
		int top [8], nt = 0, op, k;
		const gint64 *x = mono_wasm_jit_cha_dep_exec_op;
		for (op = 0; op < OP_LAST; ++op) {   /* the 8 opcodes ending the most executed kind-2 checks, descending */
			if (!x [op])
				continue;
			if (nt < 8)
				top [nt++] = op;
			else if (x [op] > x [top [7]])
				top [7] = op;
			else
				continue;
			for (k = nt - 1; k > 0 && x [top [k - 1]] < x [top [k]]; --k) {
				int t = top [k]; top [k] = top [k - 1]; top [k - 1] = t;
			}
		}
		printf ("[wasm-jit chadep] executed checks (stats only): entry=%lld after a call=%lld after another GC point=%lld in a poll=%lld | the last by opcode:",
			(long long) mono_wasm_jit_cha_dep_exec [0], (long long) mono_wasm_jit_cha_dep_exec [1],
			(long long) mono_wasm_jit_cha_dep_exec [2], (long long) mono_wasm_jit_cha_dep_exec [3]);
		for (k = 0; k < nt; ++k)
			printf (" %s=%lld", wj_opname (top [k]), (long long) mono_wasm_jit_cha_dep_exec_op [top [k]]);
		printf ("\n");
	  } }
	{ extern int mono_wasm_jit_s2;
	  printf ("[wasm-jit s2] sites=%lld entries=%lld full=%lld | unknown=%lld cold=%lld warm=%lld hot=%lld raised=%lld noprof=%lld budget_out=%lld inlined=%lld | ctx match=%lld miss=%lld (s2=%d)\n",
		WJC_(WJC_S2_SITES), WJC_(WJC_S2_ENTRIES), WJC_(WJC_S2_FULL), WJC_(WJC_S2_UNKNOWN), WJC_(WJC_S2_COLD),
		WJC_(WJC_S2_WARM), WJC_(WJC_S2_HOT), WJC_(WJC_S2_RAISED), WJC_(WJC_S2_NOPROF), WJC_(WJC_S2_BUDGET_OUT),
		WJC_(WJC_S2_INLINED), WJC_(WJC_S2_CTX_MATCH), WJC_(WJC_S2_CTX_MISS), mono_wasm_jit_s2); }
	{ extern int mono_wasm_jit_t2_count, mono_wasm_jit_t2_bytes_budget; extern gint64 mono_wasm_jit_t2_bytes;
	  printf ("[wasm-jit t2c] sites=%lld hits=%lld requested=%lld capped=%lld (t2_count=%d) | t2_bytes=%lld bytes_capped=%lld (budget=%d MB)\n",
		WJC_(WJC_T2C_SITES), WJC_(WJC_T2C_HITS), WJC_(WJC_T2C_REQUESTED), WJC_(WJC_T2C_CAPPED), mono_wasm_jit_t2_count,
		(long long) mono_wasm_jit_t2_bytes, WJC_(WJC_T2_BYTES_CAPPED), mono_wasm_jit_t2_bytes_budget); }
	{ extern int mono_wasm_jit_s1;
	  printf ("[wasm-jit s1] guarded=%lld superseded=%lld guard_taken=%lld reemit_try=%lld (s1=%d)\n",
		WJC_(WJC_S1_GUARDED), WJC_(WJC_S1_SUPERSEDED), WJC_(WJC_S1_GUARD_TAKEN), WJC_(WJC_S1_REEMIT_TRY), mono_wasm_jit_s1); }
	{ extern int mono_wasm_jit_hookable;
	  printf ("[wasm-jit hook] hookable=%d routed=%lld route_fail=%lld restub=%lld bind_interp=%lld guarded=%lld unguarded=%lld"
		" | waits=%lld skipped=%lld proxy=%lld wait_us_max=%lld ack_timeout=%lld | credit_refused=%lld\n", mono_wasm_jit_hookable,
		WJC_(WJC_HOOK_ROUTED), WJC_(WJC_HOOK_ROUTE_FAIL), WJC_(WJC_HOOK_RESTUB), WJC_(WJC_HOOK_BIND_INTERP),
		WJC_(WJC_HOOK_GROUP_GUARDED), WJC_(WJC_HOOK_GROUP_UNGUARDED), WJC_(WJC_HOOK_WAITS), WJC_(WJC_HOOK_WAIT_SKIPPED),
		WJC_(WJC_HOOK_ACK_PROXY), WJC_(WJC_HOOK_WAIT_US_MAX), WJC_(WJC_HOOK_ACK_TIMEOUT), WJC_(WJC_HOOK_CREDIT_REFUSED)); }
	printf ("[wasm-jit adopt] old_test_would_skip=%lld old_test_would_reinst=%lld stale_certified=%lld\n",
		WJC_(WJC_ADOPT_SKIP), WJC_(WJC_ADOPT_REINST), WJC_(WJC_STALE_CERTIFIED));
	printf ("[wasm-jit epoch] refused local=%lld register=%lld publish=%lld rv=%lld nogc_kept=%lld followed=%lld mandatory_busy=%lld\n",
		WJC_(WJC_EPOCH_REFUSED_LOCAL), WJC_(WJC_EPOCH_REFUSED_REGISTER), WJC_(WJC_EPOCH_REFUSED_PUBLISH), WJC_(WJC_EPOCH_REFUSED_RV),
		WJC_(WJC_PRESERVE_NOGC_REFUSED), WJC_(WJC_REEMIT_FOLLOWED), WJC_(WJC_REEMIT_MANDATORY_BUSY));
	{ extern int mono_wasm_jit_f9;
	  printf ("[wasm-jit f9] mcache_sites=%lld mcache_fills=%lld (f9=%d)\n",
		WJC_(WJC_F9_MCACHE_SITES), WJC_(WJC_F9_MCACHE_FILLS), mono_wasm_jit_f9); }
	printf ("[wasm-jit lcse] loads_seen=%lld adds=%lld hits=%lld evict=%lld\n",
		WJC_(WJC_LCSE_LOADS_SEEN), WJC_(WJC_LCSE_ADDS), WJC_(WJC_LCSE_HITS), WJC_(WJC_LCSE_EVICT));
	fflush (stdout);
	/* the bail histogram (this file) + the island blockers / hot entry-edges (interp.c) */
	{
		extern void mono_wasm_jit_dump_bail_hist (void);
		extern void mono_wasm_jit_dump_blockers (int topn);
		extern void mono_wasm_jit_dump_hot_edges (int topn);
		mono_wasm_jit_dump_bail_hist ();
		mono_wasm_jit_dump_blockers (40);
		mono_wasm_jit_dump_hot_edges (40);
	}
}

/* Dump the residual-callee ring buffer (last <=128 residual calls, oldest first). Call AFTER a crash
 * to name the residual whose interp_entry triggered it (the last entries). Needs MONO_WASM_JIT_STATS=1. */
EMSCRIPTEN_KEEPALIVE void
mono_wasm_jit_dump_residual_ring (void)
{
	int n = mono_wasm_jit_ring_count;
	int start = n > 128 ? n - 128 : 0;
	int i;
	printf ("[wasm-jit residual ring] last %d residual callees (oldest first):\n", n - start);
	for (i = start; i < n; ++i) {
		char *nm = mono_method_get_full_name (mono_wasm_jit_ring [i & 127]);
		printf ("  [%d] %s\n", i, nm ? nm : "?");
		g_free (nm);
	}
	fflush (stdout);
}

/* Aggregated bail-reason histogram (Part 4): one summary instead of thousands of WASM_JIT_BAIL lines.
 * For the unsupported-opcode bucket, lists the top per-opcode counts so the dominant blocker (e.g.
 * ldaddr) is named. Cumulative since boot.
 * NB: the callee-not-jitted bucket counts DISTINCT methods (noted once at compile_publish via
 * mono_wasm_jit_bail_hist_note_blocked), not per-island-re-attempt — so `total` here is smaller than
 * the per-attempt `bailed=` counter in [wasm-jit stats]. */
static const char *wj_opname (int op);

/* Count a method into the callee-not-jitted histogram bucket. Called from wasm_jit_compile_publish
 * (interp.c) on the FIRST blocked publish of each method only — the emitter itself skips this bucket
 * because the island driver re-emits blocked methods every iteration (per-attempt counting measured
 * island convergence, not outcomes). */
void
mono_wasm_jit_bail_hist_note_blocked (void)
{
	wj_bail_hist [WJB_CALLEE_NOT_JITTED]++;
}
EMSCRIPTEN_KEEPALIVE void
mono_wasm_jit_dump_bail_hist (void)
{
	static const char * const wj_bail_cat_name [WJB_N] = {
		"callee-not-jitted", "residual-shape", "eh-clause", "arg/ret-type", "synchronized/other", "unsupported-opcode"
	};
	gint64 total = 0;
	int i;
	for (i = 0; i < WJB_N; ++i) total += wj_bail_hist [i];
	printf ("[wasm-jit bails] total=%lld\n", (long long) total);
	for (i = 0; i < WJB_N; ++i) {
		if (!wj_bail_hist [i]) continue;
		printf ("  %-20s %8u (%.1f%%)\n", wj_bail_cat_name [i], wj_bail_hist [i],
			total ? 100.0 * (double) wj_bail_hist [i] / (double) total : 0.0);
		if (i == WJB_OPCODE) {
			/* name the top opcodes inside the bucket — non-destructive top-8 by repeated lexicographic
			 * max of (count, opcode) strictly below the previous pick (no mutation, dump is re-runnable). */
			guint32 lastv = 0xffffffffu; int lasti = WJ_BAIL_OPMAX; int passes;
			for (passes = 0; passes < 8; ++passes) {
				int best = -1, op; guint32 bestv = 0;
				for (op = 0; op < WJ_BAIL_OPMAX; ++op) {
					guint32 v = wj_bail_op_hist [op];
					if (!v || v > lastv || (v == lastv && op >= lasti)) continue;
					if (best < 0 || v > bestv || (v == bestv && op > best)) { best = op; bestv = v; }
				}
				if (best < 0) break;
				printf ("      %-24s op=%-4d %8u\n", wj_opname (best), best, bestv);
				lastv = bestv; lasti = best;
			}
		}
	}
	fflush (stdout);
}

