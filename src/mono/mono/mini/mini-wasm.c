#include "mini.h"
#include "mini-runtime.h"
#include <math.h>
#include <mono/metadata/mono-debug.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/metadata.h>
#include <mono/metadata/loader-internals.h>
#include <mono/metadata/icall-internals.h>
#include <mono/metadata/seq-points-data.h>
#include <mono/mini/aot-runtime.h>
#include <mono/mini/seq-points.h>
#include <mono/utils/mono-threads.h>
#include <mono/metadata/components.h>
#include <mono/metadata/gc-internals.h>
#include <mono/metadata/mono-hash-internals.h>
#include <mono/utils/mono-time.h>
#include <mono/utils/mono-memory-model.h>   /* MONO_MEMORY_BARRIER_* for OP_MEMORY_BARRIER lowering */
#include <mono/metadata/body-override.h>    /* H3: the body epoch a compile is checked against */

#ifdef HOST_BROWSER
#ifndef DISABLE_THREADS
#include <mono/utils/mono-threads-wasm.h>
#endif
#endif

static int mono_wasm_debug_level = 0;
#ifndef DISABLE_JIT

/* R484 (MONO_WASM_JIT_THREAD_FREE): arm this pthread's exit-time free of its per-thread JIT state. Called at every
 * allocation of that state; defined after the .inc files, where every array it frees is declared. */
#ifdef HOST_BROWSER
static void wj_thread_state_note (void);
static void wj_modfree_census_print (void);   /* MODFREE: defined after the registry */
#else
static inline void wj_thread_state_note (void) {}
#endif

#include "ir-emit.h"
#include "cpu-wasm.h"
#include "wasm-encoder.h"
/* The line of the emitter that writes an immediate: what the code-image recorder says about one that has no name. */
static int wj_emit_line;
#define wasm_i32_const(b,v) (wj_emit_line = __LINE__, wasm_i32_const ((b), (v)))
#define wasm_i64_const(b,v) (wj_emit_line = __LINE__, wasm_i64_const ((b), (v)))
#define wasm_memarg(b,a,o) (wj_emit_line = __LINE__, wasm_memarg ((b), (a), (o)))
#include <stdlib.h>
int mono_wasm_jit_get_callee_fslot (MonoMethod *m); /* interp/transform.c */
#ifdef HOST_BROWSER
#include <emscripten.h>
#include <emscripten/threading.h>   /* emscripten_is_main_browser_thread: the modfree census */
int mono_jiterp_allocate_table_entry (int type); /* interp/jiterpreter.c */
gpointer mono_interp_get_imethod (MonoMethod *method); /* interp/interp.c; kept opaque in this emitter */
gboolean mono_wasm_jit_prof_predict (gpointer caller, MonoMethod *base, MonoVTable **out_vt,
	MonoMethod **out_target, guint32 *out_samples, int *out_why); /* interp.c; lock-free pre-JIT receiver profile */
void mono_jiterp_wasm_jit_patch_interp_entry (void *imethod); /* jiterpreter-interp-entry.ts */
void mono_jiterp_wasm_jit_unpatch_interp_entry (void *imethod, void *method); /* jiterpreter-interp-entry.ts; method: H3 */
gint32 *mono_wasm_jit_worker_action_addr (void);
void mono_wasm_jit_safepoint_poll (void);
#define WJ_KEEPALIVE EMSCRIPTEN_KEEPALIVE
#else
#define WJ_KEEPALIVE
#endif
/* ============================================================================================
 * HOW TO READ THE COMMENTS BELOW  (see CLAUDE.md at the repo root for the full rules)
 * ============================================================================================
 *
 * This emitter carries a lot of recorded measurement, because most of its shape was decided by A/B
 * rather than by argument. Three conventions make that usable instead of misleading:
 *
 *  1. A KNOB'S DEFAULT IS STATED ONCE, AT ITS INITIALISER, AND NOWHERE ELSE. If a comment somewhere
 *     else tells you what a default is, it is stale by construction -- do not add one. Six comments
 *     here once said "DEFAULT OFF" beside an initialiser holding 1, which is how the inline-AOT path
 *     (~90k calls per frame) came to read as inactive.
 *
 *  2. A NUMBER WITHOUT A WORKLOAD IS NOT A RESULT. Two different workloads were used: the jbox2d
 *     fixed-work kernel (early; homogeneous, one number, low variance) and full Minecraft (current;
 *     three phases, ~5% measurement floor, and a thermally throttled box). A percentage measured on
 *     jbox2d says nothing about Minecraft and vice versa, so every measurement below should name its
 *     workload. Where one does not, treat it as unverified history rather than as a current fact.
 *
 *  3. AN EXPERIMENT THAT FAILED IS WORTH MORE THAN ONE THAT SUCCEEDED, and is kept deliberately --
 *     see MONO_WASM_JIT_INLINE_ILOFS below for the model: hypothesis, measured result, and the
 *     general lesson. Deleting those invites the next reader to re-run them. What must NOT survive is
 *     an argument for a value the code no longer holds, or a number a later round retracted.
 *
 * Two facts about V8 are load-bearing for everything here and are cheap to re-check in
 * ~/Documents/ikvm-wasm/chromium/v8 rather than re-derive:
 *
 *  * `local.get` / `local.set` / `local.tee` emit NO instructions -- they are reads and writes of
 *    Turboshaft's SSA environment (src/wasm/turboshaft-graph-interface.cc, LocalGet/LocalSet/LocalTee).
 *    Local COUNT and local reuse are therefore a wire-size question only. What costs is how many
 *    values are live across a call.
 *  * V8 cannot inline anything this emitter produces. Inlining candidates come from the module's own
 *    call sites, and an imported function has wire_byte_size 0 and so scores 0
 *    (src/wasm/inlining-tree.h). One method per module means every call stays a real call, forever.
 *    That is why mono's own inliner, and the cost of the call sequence itself, are the levers here.
 * ============================================================================================ */

/* The runtime wasm-JIT emit result (slots / bytes / bail / retriable / blockers) is no longer relayed
 * through thread-locals: the emitter writes it onto the per-compile cfg->wasm_jit_result (see
 * MonoWasmJitResult in mini.h) and mono_wasm_force_compile copies it out after the compile returns.
 * Per-compile => re-entrancy-safe by construction (a nested cctor/AOT-init compile has its own cfg),
 * so the old "publish the success gate last behind a barrier" dance is gone. */
/* Automatic hotness trigger (Phase 5): when mono_wasm_jit_auto>0, the interp (MINT_CALL) counts
 * calls to each callee and force-compiles it to wasm once its hit count reaches mono_wasm_jit_thresh,
 * instead of requiring the method to be named in MONO_WASM_JIT_METHOD. -1 = uninitialized. */
/* -1 IS A SENTINEL, NOT A VALUE, AND IT MUST STAY ONE. mono_wasm_jit_auto_init's re-entry guard is
 * `if (mono_wasm_jit_thresh >= 0 && mono_wasm_jit_auto >= 0) return;`, so this variable is what marks
 * the whole knob block as "not yet read". Initialising it to 1 to express "default on" makes that guard
 * true on the FIRST call, so auto_init returns immediately and NO MONO_WASM_JIT_* ENV VAR IS EVER READ
 * -- every knob silently falls back to its static initialiser.
 *
 * That is not a hypothetical: it shipped for one build and voided a measurement. The symptom is nasty
 * because everything still WORKS (the static defaults are the shipped values now, so the tier behaves
 * correctly) -- what breaks is only the ability to OVERRIDE, so a knob A/B runs three identical arms
 * and reports whatever noise it saw. It also defeats the standard deployment check: the env-var STRING
 * is present in the binary, so deploy.sh's marker proof passes, and `[harness] env override: NAME=VAL`
 * still appears in the log because index.ts prints that for any name. The only sound check is a
 * BEHAVIOURAL one -- set MONO_WASM_JIT_STATS=1 and confirm a counter is non-zero.
 *
 * The default-on decision is expressed at the getenv site instead, which is where every other default
 * lives anyway. */
int mono_wasm_jit_auto = -1;
int mono_wasm_jit_badmeth = 1;   /* MONO_WASM_JIT_BADMETH: the dead-retained-MonoMethod guard; see mono_wasm_jit_method_usable */
/* Forward: defined far below, but the registry's two diagnostic name walks need it long before that. */
int mono_wasm_jit_method_usable (MonoMethod *m, int site);
int mono_wasm_jit_thresh = 500;   /* SHIPPED DEFAULT. Tuned on Minecraft 1.16.1 + Fabric + Sodium/Lithium under IKVM, 2026-08/09, plateau protocol. A number without a workload is not a result -- this one has one, and it is not necessarily right for anything else. */

/* MONO_WASM_JIT_VSITE_COMPACT (plan typed-spindle C1, mini-wasm-vslow.inc): a non-delegate virtual call site keeps its
 * devirt arms and way 0 of the worker PIC inline and hands every way-0 miss to a shared slow-path stub, instead of
 * emitting method identity, F9, ways 1..N, the inline AOT IC and the per-site cold miss itself (450-600 B a site, R455).
 * 1 (with T2_STRICT=1, T2_MAX_BODY=106496 and IKVM_LAZY_TYPEDEPS=1): Minecraft server tick, Q60, d k k d k d, n=3 a
 * side, -3.7% cycles, -4.2% instructions, peak VmData -402 MiB, every row non-overlapping (R466); 213 B a site. Its rare
 * stub LinkError (R459) is repaired and counted (`[wasm-jit vslow] repair=`). 0 = every route inline, as before. */
int mono_wasm_jit_vsite_compact = 1;
/* MONO_WASM_JIT_VSLOW_F9FILL: a compact site's way-0 miss that the stub answers by method identity
 * (mono_wasm_jit_vslow_resolve, interp.c) also fills the F9 cache (wj_mcache_put): (receiver vtable, base) -> way 0's f-slot,
 * so the site's inline F9 probe takes that receiver class next time without entering the stub. Only a resolver publish
 * filled F9 before, and identity answers 97.7% of the stub's entries: mctick, e81 (M4 P-cores, build56, one run): 1.50 M
 * entries in a 900-tick window, none of them in the real F9, 89% of them in ROLES' shadow 512-entry cache filled this way.
 * The entry is what the identity check proved: the receiver's class holds way 0's method in base's vtable slot, and way 0's
 * f-slot was admitted on this pthread, whose F9 it is. 0 = no fill. `[wasm-jit vslow] ... f9 fills by identity` counts.
 * Default since 2026-12-04: mctick's stub entries -89% (e82, ROLES, 900-tick window); mctick -4.1% ms/tick on the M4's P-cores
 * (e82, n=4, one run overlapping) and -2.5% cycles on the N100's core (g40, n=3, one run overlapping; L1D misses -5%, disjoint);
 * jbox2d level on both (e82 -0.8%, g40 n=2); mcgen level on the N100 (g40, n=2); game smoke 262n / 262u / mcsr ok (e82). */
int mono_wasm_jit_vslow_f9fill = 1;
gint32 mono_wasm_jit_vslow_f9fills;
/* MONO_WASM_JIT_VSITE_W0FIRST: a compact site whose way 0 is still EMPTY on this pthread sends its miss to the stub instead
 * of its inline F9 probe. F9 holds what any site's publish put there, so once one site has published (receiver class, base),
 * every other site calling that pair took F9 on its first miss and on every call after it: its way 0 never filled, and its
 * first miss never reached wj_vcall_pic_publish, the profile's only observation point after JIT -- so tier 2 found no record
 * and inlined nothing (e87, mctick: 26.5 M of the window's 180.7 M interface calls, ProfilerFiller.push / pop into the empty
 * InactiveProfiler bodies, all 'no record'; mcgen's Beardifier -> ListItr.next, findings g18). Through the stub the resolver
 * publishes: way 0 fills (every later call is a way-0 hit), and the record's one observation is what GI_COLD predicts from.
 * Costs a test of the way-0 word the inline check already loaded, on the way-0 miss path only. 0 = F9 first, as before.
 * Stays 0: with MONO_WASM_JIT_S2=7 it is M4 mctick -3.4% (e92, disjoint) but on the N100 proxy mctick +4.0% / +1.7% / +0.7%
 * cycles and mcgen -3.7% (g45 / g46, n=2 each), and on the N100 the bypass mostly did not occur (g46 census). */
int mono_wasm_jit_vsite_w0first = 0;
/* MONO_WASM_JIT_SWAP_FRESH (plan WP3; findings 2026-12-16 "measurements for a plan", section 7): the generation an IKVM body
 * swap makes, a bit mask.
 *   1  the new InterpMethod does not inherit the old one's tier-2 sample count (tiering.c): its tier-1 body runs
 *      MONO_WASM_JIT_T2_THRESHOLD samples of its own before tier 2 is requested, so its sites can gather receivers and S2
 *      heat. Inherited (R316), tier 2 is requested about one sample after the swap and compiles its new sites with no
 *      record (mcgen: ~240 k interface calls a chunk 'no record' against 62 k with lazy linking off).
 *   2  a tier-1 body of a swapped method (body_epoch > 0) sends a still-empty way 0's miss to the stub, as
 *      MONO_WASM_JIT_VSITE_W0FIRST does for every body: F9 answers the pairs other bodies published, so the new body's
 *      first miss would never reach the resolver, the profile's observation point after JIT.
 * The census lines to read: `WJC_T2_GI_NOREC`, `WJC_S2_UNKNOWN`, `WJC_VSITE_W0FIRST_SITES`. */
int mono_wasm_jit_swap_fresh = 0;
/* MONO_WASM_JIT_AOT_DENY (plan typed-spindle J3's within-binary arm): methods the runtime treats as having NO AOT body
 * although the image carries one -- mono_interp_jit_call_supported (transform.c) answers FALSE for them, and it is the
 * one predicate the interpreter's code_type, the emitter's inline-AOT and AOT-IC paths and the lazy pool all ask, so a
 * denied method is interpreted, then compiled by this tier, and JIT callers can inline it. AOT callers keep calling its
 * AOT body directly (same semantics, two bodies). Entries are separated by whitespace or commas and use
 * aotprofile/Program.cs's exclusion syntax without the '!': "T" = type T and every type nested in it (T's full name up to
 * the first '/' equals T), "T::m" = every overload of m declared by exactly T, "prefix*" = every type whose full name
 * starts with prefix ("java.util.*"). T is a Cecil full name ("java.lang.Comparable/__Helper"). A denied method runs at
 * the ordinary threshold. An AOT-profile change cannot be A/B'd in one binary; this can. Unset = empty = no effect. */
int mono_wasm_jit_aot_deny_n;
gint32 mono_wasm_jit_aot_denied_n;
/* MONO_WASM_JIT_NATIVE_CALLI: a `calli` to a NATIVE function pointer whose signature is primitive scalars only (no
 * references, structs, byrefs, char, varargs) is lowered by this tier -- leave GC-unsafe, `call_indirect` into the
 * shared function table, re-enter -- instead of calling mono's managed-to-native wrapper, which the emitter refuses
 * (its marshalling-wrapper bail), so every such call ran in the interpreter. That is all the wasm AOT wrapper is
 * either: llvm-only never pushes the wrapper's LMF (method-to-ir.c skips emit_push_lmf under llvm_only). The consumer
 * is IKVM's JNI stubs, LWJGL's GL natives above all (R488). routed = sites method-to-ir lowered this way; emitted =
 * sites the emitter wrote; a method that bails after routing makes the two differ. With it on, ikvmc_lwjgl3 is not
 * AOT'd: R490 measured the render thread at +5% (not resolved from 0, n=3) where lwjgl off AOT without it cost +23.8%. */
int mono_wasm_jit_native_calli = 1;
gint32 mono_wasm_jit_native_calli_routed, mono_wasm_jit_native_calli_emitted;
typedef struct { char **type, **meth; guint8 *prefix; } WjNameList;
static WjNameList wj_deny_list;

static int
wj_namelist_parse (WjNameList *l, const char *v)
{
	gchar **parts = g_strsplit_set (v, " ,\t\n", -1);
	int n = 0, i, k = 0;
	for (i = 0; parts [i]; ++i)
		if (*parts [i])
			n++;
	l->type = g_new0 (char *, n + 1);
	l->meth = g_new0 (char *, n + 1);
	l->prefix = g_new0 (guint8, n + 1);
	for (i = 0; parts [i]; ++i) {
		const char *e = parts [i];
		const char *sep;
		size_t len;
		if (!*e)
			continue;
		if (*e == '!')   /* tolerate the profile's own spelling */
			e++;
		sep = strstr (e, "::");
		len = strlen (e);
		if (!sep && len > 1 && e [len - 1] == '*') {
			l->type [k] = g_strndup (e, len - 1);
			l->prefix [k] = 1;
		} else {
			l->type [k] = sep ? g_strndup (e, sep - e) : g_strdup (e);
			l->meth [k] = sep ? g_strdup (sep + 2) : NULL;
		}
		k++;
	}
	g_strfreev (parts);
	return k;
}

/* METHOD's Cecil full name ("ns.Outer/Inner") into full; returns its length (0 = too deep / too long), and the top-level
 * type's length in *top_len. Field reads only (klass names and nesting): it runs inside mono_interp_jit_call_supported,
 * which must not load or resolve anything. */
static int
wj_full_type_name (MonoMethod *method, char *full, int cap, int *top_len)
{
	MonoClass *chain [8];
	int depth = 0, i, n;
	MonoClass *k;
	const char *ns;
	for (k = method->klass; k && depth < 8; k = m_class_get_nested_in (k))
		chain [depth++] = k;
	if (!depth || k)
		return 0;
	ns = m_class_get_name_space (chain [depth - 1]);
	n = g_snprintf (full, cap, "%s%s%s", ns ? ns : "", (ns && *ns) ? "." : "", m_class_get_name (chain [depth - 1]));
	if (n <= 0 || n >= cap)
		return 0;
	*top_len = n;
	for (i = depth - 2; i >= 0; --i) {
		int w = g_snprintf (full + n, cap - n, "/%s", m_class_get_name (chain [i]));
		if (w <= 0 || n + w >= cap)
			return 0;
		n += w;
	}
	return n;
}

static gboolean
wj_namelist_match (const WjNameList *l, int nl, MonoMethod *method)
{
	char full [512];
	int top_len = 0, j;
	if (!wj_full_type_name (method, full, (int) sizeof (full), &top_len))
		return FALSE;
	for (j = 0; j < nl; ++j) {
		const char *t = l->type [j];
		if (l->prefix [j]) {
			if (!strncmp (full, t, strlen (t)))
				return TRUE;
		} else if (l->meth [j]) {
			if (!strcmp (full, t) && !strcmp (method->name, l->meth [j]))
				return TRUE;
		} else if (!strcmp (full, t) || ((int) strlen (t) == top_len && !strncmp (full, t, top_len) && full [top_len] == '/')) {
			return TRUE;
		}
	}
	return FALSE;
}

/* TRUE when METHOD is denied its AOT body (MONO_WASM_JIT_AOT_DENY). */
gboolean
mono_wasm_jit_aot_denied (MonoMethod *method)
{
	return mono_wasm_jit_aot_deny_n && wj_namelist_match (&wj_deny_list, mono_wasm_jit_aot_deny_n, method);
}

/* auto-JIT hotness threshold. 2000 was the pre-Minecraft value; 500 is what the product runs. R204 cut `no_fslot` 69%% by moving it, and that is worth NOTHING on the plateau -- it is a boot/worldgen effect, because 99.3%% of profile observations arrive AFTER a method is JITted. Right for boot, not a frame-rate lever. */
/* MONO_WASM_JIT_OVER_AOT is deleted. It let the runtime wasm method-JIT compete with an
 * already-available AOT body (the interpreter kept code_type=COMPILED, so a failed emission,
 * publication or per-thread admission fell back to the AOT entry -- which is what made it safer than a
 * whitelist or an aotprofile trim, where an emitter-refused method drops to the INTERPRETER instead).
 *
 * Deleted because it STALLED AT BOOT, i.e. it has never been usable, and a knob that cannot be turned on
 * is not an experiment. The stall was a JIT-created delegate trapping in an AOT delegate-invoke wrapper
 * (perf-overaot/game.log, the same stack R376 hit), fixed in handle_delegate_ctor (R376) -- so the boot stall is
 * no longer a reason. Recording what it was aimed at, because that pool is real and this is now its
 * only trace: the "AOT image" bucket is not one thing, and 12.63%% of the in-game window is AOT-compiled
 * MANAGED code (IKVM_*, System_*, corlib_*) -- the same managed program, AOT'd because the emitter
 * bailed or AOT measured better, so addressable in principle. R173 also retracted "AOT is better
 * codegen": that comparison was confounded (--kind aot and --kind ours are different WORKLOADS), and on
 * the same instrument our tier is 13.78%% real compute against AOT's 12.52%%, worse only on register
 * pressure and better on guards.
 *
 * If that pool is picked up again, the mechanism is small -- gate the "AOT methods are permanently
 * ineligible at their hotness threshold" rule and keep the AOT body as fallback -- and the thing to fix
 * first is the boot stall, not the policy. */
int mono_wasm_jit_arity = 0;      /* MONO_WASM_JIT_ARITY=1: per-call-site receiver-arity histogram for the vcall miss population (N-way IC capture curve). Diagnostic — perturbs timing (like PROFILE_FAST); default off */
/* MONO_WASM_JIT_GUARDED_INLINE: at a virtual call site the profile can predict, emit an INLINED body
 * behind the same vtable guard the emitter's predicted arm already uses, instead of a call. See the
 * long argument at the site in method-to-ir.c.
 *
 * R118's "second bug" -- intermittent `memory access out of bounds` in a JITted __<>MHC stub as inlined
 * bodies grow, ~1 run in 2 -- has the SAME stack as the recurring OOB (R291), which was worker reuse
 * running code against a previous pthread's freed TLS (R293, R293j). Inlining only raised its rate. With
 * the reset in, it has not recurred: 20/20 + 6/6 runs of this knob with the other R292 levers (R299).
 * Worth -2.9% of the server tick alone (R290 add. 2) and part of R299's -8.3% together.
 *
 * Knob-off output must be BYTE-IDENTICAL, not merely close: tiershape.py at 0.00%. Do NOT compare
 * against an absolute noise floor here -- R241 measured the same-binary floor at 0.69% on the current
 * tier (158 of 22,816 methods), 4.6x the 0.15% this comment used to quote from a tier half the size.
 * Run a same-binary CONTROL pair alongside the A/B; an inherited constant is a coin flip, and this is
 * a gate-only change when off, so anything above 0.00% means the disjunct is firing when it should not. */
int mono_wasm_jit_guarded_inline = 1;
/* MONO_WASM_JIT_GUARDED_INLINE_SIZE: IL byte cap for a guarded inline candidate, SEPARATE from
 * INLINE_LENGTH_LIMIT (20) on purpose. R118 closed raising the GLOBAL limit on mechanism -- bodies
 * +3.5-4.4%, saturating by 60, and calls per method going UP 1.0%, because the caller absorbs the
 * callee's own call sites while the callee stays separately JITted -- but that measured the
 * NON-VIRTUAL remainder, which is the only population mono's inliner can reach. This cap governs
 * virtual sites, which that gate refuses outright, so R118's result does not bound it.
 *
 * SWEPT, AND 60 IS THE KNEE. Whole-run census at 20 / 60 / 100:
 *
 *     SIZE   admitted   emitted   size-refused   late-refused
 *      20      4,451     2,844        4,957         1,607
 *      60      6,661     3,464        2,633         3,197
 *     100      8,018     3,466        1,141         4,552
 *
 * EMITTED SATURATES AT ~3,465. Going 60 -> 100 admits 1,357 more candidates and inlines TWO more of
 * them; every other one becomes a late refusal, i.e. a vtable load, a compare and a branch emitted on a
 * hot dispatch path for nothing. So the cap is not what bounds this pass past 60 -- inline_method's own
 * willingness is -- and raising it further only buys waste.
 *
 * This also retires the size test that used to sit at the call site: mono_method_check_inlining applies
 * the global limit ITSELF, so a second cap after it could only ever make the limit smaller, and it
 * measured `size` refusals of exactly 0. The limit is now passed INTO the check.
 *
 * (V8's own wasm inlining cap is 500 WIRE bytes -- a different unit, a different pipeline stage, and
 * unreachable for us anyway while every call is an import.) */
int mono_wasm_jit_guarded_inline_size = 60;
/* MONO_WASM_JIT_ISLAND_NDATA's knob is deleted; the ABI parameter it gated is KEPT and now always
 * applies. It zeroes only the args+locals an EH method can actually address when pushing its il_state
 * island, instead of the full WJ_ISLAND_DATA (256) slots -- ~1040 bytes of memset per EH-method entry.
 * The emitter already computes the count for the `_nd > 256` eligibility bail, so passing it is free,
 * and the safety argument (readers index below ndata and NULL-check; island chunks are not GC roots)
 * is at the memset itself. It was measured at ~0.1 M instr/frame, roughly 0.05%% of the client render
 * thread -- REAL but indistinguishable from a global thermal shift on this box, which is why it kept
 * its knob and never got an answer. Bake the better value in and delete the branch: a lever the
 * instrument cannot resolve is not a lever, and keeping the worse arm alive costs a test in
 * mono_wasm_jit_enter_island forever. */
/* MONO_WASM_JIT_DEVIRT_ARM2=1: emit a SECOND guarded arm for the runner-up receiver.
 *
 * Sized from measurement, not taste (R205). Executed inline-IC hits split by their own site's devirt
 * outcome give, on the in-game window: alt-receiver at a site that DID devirt **32.5%**, no_rec 32.2%,
 * poly 30.7%, cold 4.6%, no_fslot 0.0%. So a third of hot IC traffic is the SECOND object form falling
 * through arm 1's guard, which no amount of devirt COVERAGE can reach -- only another arm can.
 *
 * BREAK-EVEN, from the emitted sequences (R206): an IC hit is ~21 x86 (2 loads, cmp, jne, unpack, then
 * call_indirect at ~15), a guard is ~3 (load, cmp, jne) and a co-located direct call is 1. An extra arm
 * pays its guard on ALL traffic reaching it and saves (ic - direct) on what it captures, so it wins at
 * capture > g/(ic-d) = 3/20 = ~15%. If the target does NOT co-locate the 'direct' call is itself a
 * call_indirect (~15) and the bar jumps to 3/6 = ~50%. **Co-location is therefore the precondition,
 * not a bonus.**
 *
 * The counter-evidence to respect: vcall_ways 4 -> 1 measured **+9.6% fps**, because those ways caught
 * ~1% of traffic -- far below this bar. Consistent with the model, and the reason ARM2_PCT exists
 * rather than emitting arm 2 unconditionally. */
/* MONO_WASM_JIT_PRED_PCT: predict the first arm on a FREQUENCY bar over per-identity counts instead of
 * the Boyer-Moore `margin == total` test. 0 = keep the margin bar.
 *
 * The margin bar demands a site be **100%% monomorphic** -- it rejects on `margin != total` -- while the
 * break-even measured off emitted code says an arm pays above **~15%% capture** when the target
 * co-locates (guard ~3 x86, direct call 1, IC hit ~21). The policy is therefore ~6.7x more conservative
 * than the economics, and it is IRREVERSIBLE: one differing observation disqualifies a site for the life
 * of the process, so a 99/1 site is treated exactly like a 50/50 one. That irreversibility is also why
 * re-emission trades `no_rec` for `poly` instead of for arms (R209).
 *
 * Margin's original justification was cost -- two words, no per-type table, cheap on the interp dispatch
 * path. That is now moot: wj_prof_note_identity already linear-scans ids[] on every observation, so the
 * per-identity counts R206 added cost one increment on a scan that was happening anyway.
 *
 * CLAUDE.md's "relaxing margin == total is DEAD" was measured at a >=90%% bar over SITE COUNTS (477
 * sites, 1.3%%). Both halves are wrong for this decision: R205 showed `poly` is 7.9%% of sites but 52.1%%
 * of cumulative IC EXECUTION (6.6x over-weighted), and >=90%% is six times above break-even.
 *
 * This also makes DELEGATE sites predictable, which margin structurally cannot: `margin` is left 0 for
 * them by design (their identity is del->method, not a receiver vtable), so frequency is the only
 * usable signal there -- and delegates are ~20%% of executed dispatch with no devirt applied at all. */
/* MONO_WASM_JIT_COLOCATE_HOPS is deleted: INERT AT EVERY VALUE (R211). It grew a co-location group
 * beyond the seed's IMMEDIATE callees by walking a frontier, on the theory that one-hop depsets were
 * what capped co-location at ~30%% arm-local. They are not -- R195 established the cap is that
 * co-location is a PARTITION, which no amount of multi-hop growth changes. The frontier walk stays
 * deleted; the partition problem is what per-class grouping addresses. */
/* MONO_WASM_JIT_DELEGATE_DEVIRT: minimum percent of a delegate site's observations the dominant target
 * must hold before it gets a guarded DIRECT arm. 0 = off.
 *
 * Delegates are ~23.5%% of executed dispatch and have never had devirt applied, for two reasons that are
 * both artefacts rather than obstacles: `prof_predict` requires a resolved `target` and the delegate
 * recorder passes NULL (the identity IS the target for a delegate site, per the WJ_SITE_DELEGATE comment),
 * and `margin` is left 0 by design because a majority vote over receiver vtables is meaningless when the
 * identity is del->method. Per-identity COUNTS (R206) are the signal that works here, and the break-even
 * is the same as any other arm: guard ~3 x86 against an IC hit at ~21, so it pays above ~15%% capture when
 * the target co-locates. */
int mono_wasm_jit_delegate_devirt = 15;   /* SHIPPED DEFAULT. Tuned on Minecraft 1.16.1 + Fabric + Sodium/Lithium under IKVM, 2026-08/09, plateau protocol. A number without a workload is not a result -- this one has one, and it is not necessarily right for anything else. */
/* minimum %% of a delegate site's observations its dominant target must hold before it gets a guarded direct arm. MEASURED: -6.6%% of client-thread instructions/frame at n=2 with a flat negative control (__<>MHC stubs -12.8%%, InstanceCheck -22.7%%). thin=35 of 7,556 sites, so delegate sites are overwhelmingly SINGLE-TARGET and the bar is not worth sweeping. */
int mono_wasm_jit_pred_pct = 0;
/* MONO_WASM_JIT_PRED_VERIFY: every (receiver vtable, target method) pair a call-profile predictor returns is checked
 * against the receiver class's own vtable before the emitter may bake a guarded call or a guarded inline from it
 * (interp.c wj_pred_verify, which says why the record cannot be trusted for the pairing). 1 = a pair the class
 * contradicts is refused -- no arm, the site keeps its IC -- and named (`[wasm-jit predverify] #n MISMATCH|FOREIGN`,
 * the first 64); 2 = named and KEPT (the reproduction arm: tests only); 0 = no check. Counts on the
 * `[wasm-jit predverify]` line, printed with the bounds. */
int mono_wasm_jit_pred_verify = 1;
/* MONO_WASM_JIT_PROF_SERIAL: the call profile's three creating writes -- a site slot, a site's first observation, a new
 * (identity, target) entry -- run one at a time (interp.c, THE APPEND SECTION), and a monomorphic prediction takes its
 * target from the identity set instead of the front-runner's second word. 0 = the unserialized recorder (tests only:
 * with MONO_WASM_JIT_PRED_VERIFY=2 it is the reproduction arm). Counts on the `[wasm-jit profappend]` line. */
int mono_wasm_jit_prof_serial = 1;
/* Minimum share of a site's observations the runner-up must hold, in percent. Default is the measured
 * co-located break-even; raise toward 50 if arm-2 targets are not co-locating. */
int mono_wasm_jit_devirt_arm2_pct = 15;
/* MONO_WASM_JIT_STABLE_IC_IDS is deleted. It reused the call profile's record id as the inline-cache
 * site id, and the two are DIFFERENT GRANULARITIES: a profile record is keyed by callee base method
 * (IL offsets are stale after generate_compacted_code), while an IC belongs to one CALL SITE. Two sites
 * in one method calling the same base would share a PIC slot -- at vcall_ways 1, a mutual eviction
 * whenever they see different receivers -- and 6,345 emissions per boot would take an existing id, so
 * it was neither a rounding error nor a refactor. It shipped 0 and is now gone. The trap is worth
 * remembering on its own: A STABLE INLINE-CACHE ID IS NOT THE SAME GRANULARITY AS A PROFILE RECORD. */
/* MONO_WASM_JIT_DIRECT_IMPORT: let a call to another wasm-JITted method be reached through a declared
 * function IMPORT rather than `i32.const <fslot>; call_indirect <ct> 0`.
 *
 * V8 does not fold a constant call_indirect index into a direct call: it emits a table bounds check, a
 * canonical-type check, index->code-pointer arithmetic, a validity check and `call *`, ~15 x86
 * instructions. An imported call lowers via BuildImportedFunctionTargetAndImplicitArg to three loads from
 * WasmDispatchTableForImports plus an indirect `call *`, ~5 (turboshaft-graph-interface.cc:2697-2710,
 * turboshaft-graph-interface-inl.h:62-100). It is NOT a direct `call rel32` and V8 will never inline
 * through it -- only a module-LOCAL callee gets that, which is what co-location is for. This removes two
 * checks and some index arithmetic, nothing more.
 *
 * MEASURED on the product build (mixed-AOT), 2026-08-27, name-paired within-binary tier A/B over 12,073
 * common modules (scratchpad/wj/devirtcheck.py): method-target constant-index call_indirect 52,732 ->
 * 31,794, method-target imports 0 -> 14,409. **39.7% conversion, 20,938 sites.** On the non-AOT build the
 * same knob converted 52.4% / 35,043; both figures fall on the product build because AOT'd corlib and IKVM
 * callees never reach the JIT, so their call sites have no f-slot to import.
 *
 * WHY IT NEEDS AN SCC-CLOSED MODULE, and why that is a correctness condition rather than tuning: an import
 * binds wasmTable.get(fslot) at INSTANTIATION. The ordering that makes that safe -- a callee is admitted in
 * every worker before its caller is -- holds only for a DAG. On a CYCLE the admission DFS has to break
 * somewhere, and whichever member loses instantiates while its partner's slot still holds the guarded
 * interp-entry trampoline: a real function of a different type, hence "imported function does not match the
 * expected type" rather than "is not a function". Round 139 measured that as 14 LinkErrors over 9 slots and
 * a crash before titleReady, 2/2 arms, with the failing imports being adjacent (e,f) pairs -- co-registered
 * members of one island. So the assembler only offers this form when it has been told its member set is
 * SCC-closed (WjAsmPolicy.method_imports); a lone method never claims that.
 *
 * A failed import fails INSTANTIATION, not the call: it shows up as fewer `registered` plus a WJC_INVALID
 * bump and a silent fall back to the interpreter, which looks exactly like a performance result. Assert
 * `registered` is unchanged before reading any timing from this knob. */
/* MONO_WASM_JIT_CI_IMPORTS is deleted. It extended DIRECT_IMPORT's import conversion to the
 * constant-index call_indirect sites (helper calls), and it never had a reason to ship: R158 measured
 * that `call <import>` is NOT a cheap direct call. V8 lowers an imported direct call through
 * BuildImportedFunctionTargetAndImplicitArg into the SAME BuildWasmCall(kWasmIndirectFunction) path
 * call_indirect takes, emitting the WasmCodePointerTable conversion and an indirect branch -- six
 * instructions ending in `call *`. What it saves over call_indirect is the table bounds check, the
 * canonical-type check and the runtime-index loads; THE INDIRECT BRANCH, WHICH IS THE EXPENSIVE PART,
 * SURVIVES. Only a module-local `call <funcidx>` becomes a real `call rel32`, and it is also the only
 * form V8 can inline through. That is why DIRECT_IMPORT converted 100%% of predicted arms (6,892/6,909)
 * and moved nothing measurable, and it is the argument for CO-LOCATION over import conversion. */
/* MONO_WASM_JIT_ESLOT_VERIFY is deleted. Before each interp->JIT entry it read the table slot back from
 * JS and checked it was thunk-shaped (arity 2, not the jiterpreter prefill's 4) -- an EM_ASM per invoke.
 * It was the bring-up instrument for the prefilled-placeholder trap, and that trap now has a real guard:
 * mono_wasm_jit_slot_live, the per-thread bitmap, checked at the entry gate and at every f-slot bake. */
/* SHADOW COPIES ARE DELETED -- five knobs (SHADOW, SHADOW_MAX, SHADOW_BYTES, SHADOW_MODBYTES,
 * SHADOW_NONLEAF), wj_shadow_candidate, wj_collect_shadows, wj_verify_module_exports, the ranking
 * pass, the per-module byte budget and eleven counters.
 *
 * The mechanism WORKED and is well understood. A shadow is a private, unexported DUPLICATE of a
 * callee's body placed in the caller's module: the callee keeps its own standalone module and slots,
 * every caller may hold its own copy, and wj_asm_member_of then resolves the call to `call <funcidx>`
 * -- one `call rel32` instead of a ~15-instruction call_indirect, and the only call form V8 will
 * inline through. It is also the ONLY mechanism that bypasses a partition, which is why it beat
 * co-location by 21 points where doubling COLOCATE_MAX was worth 1.5 (R195/R200: co-location is a
 * partition, so a hot callee shared by five callers co-locates with exactly one of them).
 *
 * It goes on COST against an unmeasurable benefit.
 *
 * THE PRICE, matched pair, one binary, one session (tier-p1ctl vs tier-p1sh):
 *
 *      shipped, no shadows   27,011 modules   56.69 MB   76,528 functions   2.83 funcs/module
 *      shadow=1 nonleaf=1    27,508 modules   73.96 MB  124,031 functions   4.51
 *                              +1.8%           +30.5%      +62.1%
 *
 * Module count FLAT while bytes and functions explode -- which is the check R214 demands, and it says
 * this is DUPLICATION rather than more methods compiled, so the bytes are pure cost. +17.3 MB of wasm
 * for V8 to compile and hold, on a tier already at 3.15x native L1i misses and 4.96x native iTLB
 * misses per million instructions.
 *
 * THE BENEFIT WAS NEVER TIMED, in ~35 rounds. R200 says so outright ("No timing. Every number here is
 * a static call-form census"); R202 repeats it. Every shadow result is vcallreach.py counting call
 * FORMS. The timing measurement has now been taken -- a matched perf arm on the plateau protocol --
 * and it cannot be separated from a monotonic global drift at n=1: every symbol including BOTH
 * negative controls and the client-thread total fell in run order, and the trailing control came back
 * ABOVE the leading one. A mechanism whose effect is below that floor is not worth +30.5% bytes.
 *
 * And the pool it targets is bounded four independent ways: branch mispredicts are 0.59x native's;
 * doubling module-local direct calls moved the prologue band 0.28 points; converting EVERY call to
 * direct is worth ~13% of frame (R171) and only 39.2% of dispatch can ever be direct (R203); and the
 * one shadow-family arm that WAS timed -- co-location's merge -- read parity over 12 runs in both
 * orders (R194).
 *
 * wasm_module_assemble's `nexport` parameter and enctest t4 are KEPT deliberately. `nexport` is two
 * lines in the encoder, t4 is the only gate that reaches `nexport < nmembers`, and per-class module
 * grouping (the strongest remaining architectural lead) wants exactly that shape for cold siblings.
 * Deleting a tested encoder capability to save a parameter, then re-deriving the layout and rewriting
 * the gate, is the churn "a gate that cannot reach the case a change introduces is not evidence"
 * exists to prevent. Nothing in the emitter produces that layout today. */
/* RE-EMISSION IS DELETED -- its four knobs (REEMIT, REEMIT_IC, REEMIT_AFTER, REEMIT_AGE), its
 * `in_reemit` census flag, its ring, drain and pin lived here and in interp.c. See the long note where
 * the ring used to be (interp.c) for the control-bracketed arm that closed it and for what it costs:
 * `no_rec` (13,389 sites, 32.2% of hot IC execution) now has no collector, and guarded CHA is the
 * candidate to become one. */

/* MONO_WASM_JIT_COLOCATE_MERGE: let a re-frame ABSORB an existing group instead of dropping the edge.
 * DEFAULT OFF.
 *
 * The `if (re->batch) return 0;` in mono_wasm_jit_rebatch is about SPLITTING -- a group's members share
 * one WebAssembly.Instance and cannot be instantiated apart, so re-framing one member out of a group
 * strands the rest. Merging splits nothing, and conflating the two is what made the partition
 * append-only: each method joined at most one group, once, and the decision was never revised.
 *
 * R192 measured that as the ONLY constraint that binds. Of 473 per-callee refusals on jbox2d, 473 were
 * `dre->batch`; the byte cap refused 0 and the member cap fired once in 389 attempts, and the AOT wall
 * (`unreg`) did not appear at all. Separately 41% of methods (160/389) publish with an empty depset and
 * never enter the loop -- that is the trigger-timing blocker, which merging does NOT address.
 *
 * The gate this exists to settle: every devirt predicted arm registers its target as a direct dep
 * (wj_result_add_direct_dep, see the arm), so a predicted target IS a co-location candidate today, yet
 * a fresh tier dump shows 8,807 of 10,314 arms still `call_indirect` against 1,507 already local. If
 * the partition is what holds them there, merging moves arms out of that 8,807 and `CallLocal` rises
 * with it. If it does not, the binding constraint is the publish-time trigger and merging is worthless
 * on its own -- two answers pointing at different work, which is why this is measurable alone.
 *
 * OFF by default until that is measured. R166 is the standing warning: a co-location bug left
 * admit_live at 0 for a worker's lifetime and read as a 1.63x regression with every error counter at
 * zero, so the vfb and admit_live identities must be checked before any timing is quoted. */
/* MONO_WASM_JIT_RELINK_JITTED: let an IKVM generation-2 body swap proceed even when generation 1 has
 * already been wasm-JITted. The refusal it lifts costs 736 methods per in-game window, i.e. methods that
 * keep the dynamic-dispatch body forever.
 *
 * IT NOW REPUBLISHES THE EXISTING PAIR, which is the opposite of what R252 shipped and is a deliberate
 * change of direction rather than a regression. R252 gave generation 2 a FRESH e/f pair and left
 * generation 1 live, precisely to avoid re-pointing a live f-slot; the cost is that every caller which
 * baked generation 1's f-slot, and every group that co-located its body, keeps reaching the slow body
 * forever. Same-slot replacement is what a detour (MonoMod/Everest-style) requires and what reaching
 * generation 2 from existing callers requires, so the machinery it needs -- asynchronous publication,
 * the per-worker action word, the adoption drain -- is now the thing being built rather than avoided.
 * mono_wasm_jit_request_reemit (interp.c) is the entry point; mini-wasm-publish.inc is the mechanism.
 *
 * SHIPS 1, on the measurement of the OLD shape. 2026-09-12, server tick, instruction-weighted, BOTH
 * ORDERS, n=2 per arm, on top of IKVM_LAZY_SIG=1: 178.1/179.0 -> 171.2/169.7 M instr/tick,
 * non-overlapping; matched pair (both arms completed all 2,406 nominal ticks) 430.7 -> 408.3 G
 * instructions, -5.2%. IKVM's refusal counter fell 619/619 -> 37/38, installs rose 3,250 -> 3,750.
 * WJC_RELINK_REFRESHED was 574 per run of which only 4 were in-game, the rest during world load -- so
 * that -5.2% says nothing about whether same-slot republication is worth its machinery IN THE PLATEAU,
 * and it must be re-measured on this shape before the two are compared. */
int mono_wasm_jit_relink_jitted = 1;
int mono_wasm_jit_colocate_merge = 0;
int mono_wasm_jit_colocate_max = 16;      /* MONO_WASM_JIT_COLOCATE_MAX: members per group, self included */
/* MONO_WASM_JIT_COLOCATE_BYTES: total member wire bytes. Not a V8 inlining limit -- kMaxInlinedCount (60)
 * bounds inlining INTO one function and must not be reused as a per-module cap -- just a bound on how much
 * one publish re-serialises. */
/* MONO_WASM_JIT_RENDEZVOUS_TEST=N: THE POSITIVE CONTROL for the republication rendezvous, and nothing
 * else. Every N-th successful compile-publish, republish that very descriptor through
 * mono_wasm_jit_rendezvous with its OWN, BYTE-IDENTICAL bytes.
 *
 * Byte-identical is the entire point. The rendezvous is then a provable NO-OP semantically -- every worker
 * re-instantiates the same module into the same slots and ends where it started -- so any fault, wedge or
 * frame-rate change under it is the MECHANISM misbehaving and cannot be a miscompiled replacement body.
 * That separation is what makes this worth a knob: it exercises publication, the epoch, the log, the
 * per-thread drain and the re-admission path at whatever rate is asked for, with the one variable that
 * could confuse the result held fixed.
 *
 * SHIPS 0. A run with it on is a mechanism test and its timings include the requested re-instantiations. */
/* MONO_WASM_JIT_REEMIT: 1 = on, 0 = off. Re-emit a JITted method once ANY ONE of its inline-cache sites
 * has missed MONO_WASM_JIT_REEMIT_MISSES times, republishing onto the SAME e/f pair through the rendezvous
 * so its callers execute the new body.
 *
 * A FLAG, NOT A COUNT. An earlier draft of this comment read "=N ... once N of its sites have missed",
 * which the code never implemented -- the trigger tests `> 0` and fires on the first site to cross the
 * threshold. The threshold itself is MONO_WASM_JIT_REEMIT_MISSES; that is the tuning knob.
 *
 * SHIPS 0 until it is measured. The old re-emission subsystem shipped 0 through seven implementation bugs
 * and was deleted; what is different now is the rendezvous (nothing else could republish a live slot) and
 * the trigger (the IC miss path, which R179 named as the right observation point after measuring that the
 * interp->JIT boundary was the wrong one at vicMiss 1.00x). Neither of those makes it correct by itself. */
int mono_wasm_jit_reemit = 0;
/* Set only while a re-emission's force-compile is running, so the devirt census can tell a re-emitted body
 * apart from a first emission. A plain global is sound because compiles are serialised by the wj_compiling
 * CAS -- exactly one is in flight process-wide. */
int mono_wasm_jit_reemit_inflight = 0;
/* THE DEVIRT CENSUS, SCOPED TO RE-EMITTED BODIES. This is the question re-emission exists to answer and
 * the run-wide census cannot: R179 measured 46.3% devirt coverage on re-emitted bodies against 29.8%
 * run-wide, which is the whole claim -- and then could not turn it into a run-wide gain because its
 * candidates were the wrong population. Without this split, a re-emission arm can only report that it
 * re-emitted N methods, not whether their code came out any better. Ungated like REEMIT_SITE: it must be
 * readable in the same run that produces the compiles. */
#define WJ_REEMIT_SCOPED(c) do { if (G_UNLIKELY (mono_wasm_jit_reemit_inflight)) mono_wasm_jit_counters [c]++; } while (0)
/* Misses at ONE site before it contributes a re-emission trigger. High enough that a site must be genuinely
 * hot rather than merely warm; the site then never triggers again (WjVcallSite.reemit_noted). */
int mono_wasm_jit_reemit_misses = 64;
/* MONO_WASM_JIT_REEMIT_BATCH: descriptors published per record, and MONO_WASM_JIT_REEMIT_INTERVAL_MS
 * the floor between batches of OPTIONAL re-emissions (tier 2, profile). Batching prevents a burst of matured
 * sites from producing one log record and one instantiation pass per method during class loading. A batch
 * holding a MANDATORY replacement (a body swap) waits MONO_WASM_JIT_MANDATORY_INTERVAL_MS instead: same queue,
 * same publication chokepoint, its own floor (plan H3; before it, mandatory entries sat out the optional one).
 * Clamped to [1, 64] -- 64 is
 * WJ_REEMIT_BATCH_MAX in interp.c and overrunning it would be a stack write past the array. */
int mono_wasm_jit_reemit_batch = 64;       /* 64 / 250 ms: the tier-2 broker's rate, shipped with tier 2 (R348) */
int mono_wasm_jit_reemit_interval = 250;
int mono_wasm_jit_mandatory_interval = 0;
/* MONO_WASM_JIT_REEMIT_MAX: re-emissions per process, a ceiling the rate limit cannot be talked out of. */
int mono_wasm_jit_reemit_max = 200;
int mono_wasm_jit_rendezvous_test = 0;
int mono_wasm_jit_colocate_bytes = 32768;
/* TIGHT DEPS ARE UNCONDITIONAL. mono_wasm_jit_batch_bind always republishes the dependency set the
 * ASSEMBLER derived for the module a re-framing actually installs, instead of leaving whatever set the
 * members were compiled as. Not doing it is a measured pathology rather than a conservative choice: a
 * rebatch has no capture phase, so the old code skipped the republish and every co-located member went on
 * demanding admission of callees it now reaches with `call <funcidx>` -- BATCH_ADMIT_FAIL 1966 and
 * ADMIT_DEFER_GIVEUP 1540 against 3 in the control, and a give-up is permanent, so ~1540 methods lost the
 * tier for the run.
 *
 * THE KNOB IS GONE BECAUSE IT NEVER EXISTED. `mono_wasm_jit_colocate_tight_deps` was declared, parsed from
 * MONO_WASM_JIT_COLOCATE_TIGHT_DEPS, printed in the colocate stats line -- and NEVER BRANCHED ON. The
 * republish ran unconditionally the whole time, so `=0` changed nothing while the printf reported
 * `TIGHT_DEPS=0`, which is worse than no knob at all: an arm run with it reads as a control and is not one.
 * This is R245's class exactly (MONO_WASM_JIT_COLOCATE_DEPS, MONO_WASM_JIT_SCC_COLOCATE), and it cost a
 * dep-graph dump on 2026-09-16 that was taken specifically to get the UNTRIMMED graph and did not.
 *
 * It matters for reading WJ_GRAPH: because the republish always runs, an intra-group edge is DELETED from
 * the depset when co-location converts it to a local call. So a `d` edge in the dump is one co-location
 * FAILED to capture, and the captured count is WJC_TIGHT_DEPS_DROPPED. Anyone measuring capture off the
 * dump alone gets the sign backwards -- see scratchpad/wj/partreach.py, which now reports both. */
/* MONO_WASM_JIT_DUMP_DEP_GRAPH: one-shot dump of the registry dependency graph for offline cycle analysis
 * (scratchpad/wj/depcycles.py). Defined HERE, with the other knobs, rather than beside the dumper it gates:
 * the dumper lives inside #ifdef HOST_BROWSER but mono_wasm_jit_dump_stats does not, so a definition down
 * there links in the browser build and leaves mono-aot-cross with an undefined symbol. csyn.sh compiles
 * both databases but does not LINK either, so it cannot catch that. */
int mono_wasm_jit_dump_dep_graph_knob = 0;
/* MONO_WASM_JIT_VERIFY_DEPS: probe every dep f-slot for the jiterpreter placeholder just before a
 * descriptor goes live. Diagnostic only; see the block in mono_wasm_jit_admit. */
int mono_wasm_jit_verify_deps = 0;
/* MONO_WASM_JIT_SINGLE_WRITER: route admission through wj_make_callable, the one function permitted to
 * install or publish. Ships 0 until validated; see the block above wj_make_callable. */
int mono_wasm_jit_single_writer = 0;
/* MONO_WASM_JIT_SWEEP: re-verify already-published descriptors every N admissions. 0 = off. */
int mono_wasm_jit_sweep = 0;
/* MONO_WASM_JIT_DEVIRT_IMPORT is GONE, and deliberately not replaced.
 *
 * It used to import the target of a predicted-devirt HIT specifically, as a separate lever from the
 * ordinary direct call, and measured 2.6% of the targeted sites -- 1,732 conversions, ~0.34% of all call
 * sites, an order of magnitude under the ~5% measurement floor. The separation only existed because the two
 * sites emitted different code. They no longer do: a guarded devirt hit leaves the same WASM_RELOC_CALL as
 * any other direct call, so DIRECT_IMPORT covers both and there is nothing left for a second knob to gate. */
/* MONO_WASM_JIT_BATCH_INLINE: select batch members for V8 INLINE ELIGIBILITY rather than for raw call-graph
 * connectivity. Default 1; inert unless MONO_WASM_JIT_BATCH_MODULE is on.
 *
 * Co-location has exactly one remaining justification. Everything else was measured away: the per-module
 * engine tax is ~0.4 ms (about 4-5% of boot+world CPU in total, and under 1% in-game, where registration has
 * finished before the window opens), per-method memory does not improve with batching, and the VMA-count
 * hazard does not exist on this hardware. What is left is letting V8 inline across what are otherwise module
 * boundaries -- one method per module means V8's inlining candidates are always empty.
 *
 * For a call A -> B to actually be inlined, five things must hold, and the planner only controls two:
 *   1. A and B in one module                      <- the planner
 *   2. the call emitted direct, not call_indirect <- follows from 1
 *   3. A itself reaches TurboFan                  <- per-FUNCTION tiering budget, ~37k returns for a ~300 B body
 *   4. B's body <= 500 wire bytes                 <- v8_flags.wasm_inlining_max_size
 *   5. it wins V8's ranking, count/wire_byte_size <- not queryable
 *
 * The old planner tested member count and total bytes, i.e. none of 3, 4 or 5. This encodes 4, via the
 * body_len size predictor (module <= 932 B predicts body <= 500 B at 97.7% accuracy, calibrated over a
 * 23,330-module tier dump where body ~= 0.987 * module - 419).
 *
 * MEASURED AS A REGRESSION, TWICE, AND THEREFORE DEFAULT OFF. Whole-tier dumps, batch_module=1, counting
 * intra-module `call` sites whose callee body is under the cap -- the only number that matters here:
 *
 *   planner                                    batched mods   methods batched   intra-mod calls   inlinable
 *   old (connectivity only)                            184     3,335 (14.0%)            15,150       6,126
 *   v1: either endpoint small, + a 60-member cap       196     ...                      10,950       3,919
 *   v2: directional, callee-only, no cap               201     1,361 ( 5.7%)             8,235       2,344
 *   old with caps raised to the maximum                184     3,183 (13.3%)            15,187       5,847
 *
 * Three things that reading tells you and measuring does not:
 *
 *   - The gate is at the WRONG LEVEL. It prunes EDGES in a spanning merge, and pruning an edge does not
 *     remove an oversized member -- it just stops a merge, so components stay small. Inlinable-call volume
 *     tracks component SIZE, so a better-targeted but smaller batch loses. Eligibility belongs in the
 *     MEMBERSHIP decision, not in the merge.
 *   - batch_max and batch_bytes are NOT BINDING. Raising them to the maximum the code allows moved nothing
 *     (184 -> 184 modules, 15,150 -> 15,187 calls). Component size is set by call-graph topology and by the
 *     once-at-a-plateau planning schedule, not by the caps.
 *   - So selection quality is not the limiter; REACH is. The planner only ever batches ~14% of the tier,
 *     because it plans once at an early plateau and most methods are registered after that. 6,126 inlinable
 *     calls against 332,027 call_indirect is ~1.8% of the call population, and that is the ceiling of the
 *     current architecture regardless of how members are chosen.
 *
 * Kept as a knob rather than deleted because `pair_ok` is the right primitive for a membership-level gate,
 * which is where this idea would have to move to be worth anything. Condition 3 is still not encoded at all:
 * it needs a POST-JIT per-method execution count, and wasm_jit_hits stops at the JIT threshold and is then
 * reset, so it cannot see the ~37k returns that decide tier-up. */

int mono_wasm_jit_lazy_gcp = 1;
/* MONO_WASM_JIT_LAZY_COLD: a method whose only GC points are RAISES and conditional SAFEPOINT POLLS gets a
 * lazy ref frame that is materialised only inside those rare taken arms -- no `s.p` read, no zeroing, no
 * ref-slot mirrors and no exit restore on the hot path. Such a frame can never be live at a ref def, a
 * kill point or an exit: a raise never returns, and a poll RELEASEs the frame before falling through.
 * The existing LAZY_GCP gate cannot reach these methods because every null/bounds check counts as a GC
 * point, and the one sweep that removed its limit (the LAZY_GCP note at the emitter's lazy-frame gate)
 * put an ENSURE in front of every HOT GC point. This counts only the GC points that are neither, and emits
 * no hot-path ENSURE.
 * Target: the getters/field binders that spend ~72% of their time in prologue/epilogue (R290).
 * Level 2 also discounts GC points in blocks that cannot reach the exit -- an IKVM throw path allocates and
 * constructs its exception before raising -- running the frame as an ordinary lazy one inside them
 * (lazy_doomed in the emitter, R294). Level 1 is what R292/R299 timed; level 2 reaches ~100 more methods
 * (R294d) and has never been timed on the tick. */
int mono_wasm_jit_lazy_cold = 1;
/* MONO_WASM_JIT_VCALL_MEMO: the per-thread miss memo in mono_wasm_jit_vcall_resolve_fslot (interp.c), which
 * carries the design and its invariants. resolve_fslot self -41% in R292; timed with the other levers (R299). */
int mono_wasm_jit_vcall_memo = 1;
/* MONO_WASM_JIT_IC_MID: on a way-zero miss in the emitted inline IC, test whether the receiver's class holds
 * the SAME method in the call's vtable slot as the entry's cached target, and reuse the entry's f-slot if so
 * instead of entering the resolver. Class-virtual, non-generic sites only. See R311. */
int mono_wasm_jit_ic_mid = 1;
/* MONO_WASM_JIT_PRED_MID: METHOD-identity guards on the devirt arm and on guarded inlining, and predicting a
 * site whose recorded receivers all resolve to one method. Class-virtual, non-generic sites only. See R311. */
int mono_wasm_jit_pred_mid = 1;
/* MONO_WASM_JIT_PROF_INLINEE: when the caller's profile cannot predict a GI site that came from an inlined
 * callee, ask the callee's own profile -- the interpreter recorded that call under the callee. See R311. */
int mono_wasm_jit_prof_inlinee = 1;
/* MONO_WASM_JIT_PROF_BLOCKS: how many WJ_PROF_MAX_SITES-site profile blocks one caller may chain; 1 is the
 * old fixed cap. See R311. */
int mono_wasm_jit_prof_blocks = 4;
/* MONO_WASM_JIT_PROF_SMALL: size profile blocks to need (a 2-site head block, then up to the same chain capacity)
 * instead of a fixed 12-site block per caller. The recorded profile is identical either way. See R484. */
int mono_wasm_jit_prof_small = 1;
/* MONO_WASM_JIT_THREAD_FREE: free a pthread's per-thread JIT state (slot bitmaps, descriptor arrays, PICs, memo)
 * when it exits. Without it every exited pthread's arrays stay allocated with nothing pointing at them. See R484. */
int mono_wasm_jit_thread_free = 1;
/* MONO_WASM_JIT_EXIT_RELEASE: at pthread exit (wj_thread_state_free), write the placeholder into every table slot this
 * worker's JIT installed (Module.__wjSlotFn) and clear that map, so the worker stops referencing those instances while it
 * waits in emscripten's pool. Counted WJC_MOD_EXIT_SLOTS. 0 = leave them until the next pthread's reuse reset. */
int mono_wasm_jit_exit_release = 1;
/* MONO_WASM_JIT_MODFREE_GC: AN INSTRUMENT (mini-wasm-publish.inc wj_modfree_gc) -- a forced V8 collection after a drain
 * that adopted a publication and at pthread exit, under --js-flags=--expose-gc. Counted WJC_MOD_GC_FORCED. 0 = off. */
int mono_wasm_jit_modfree_gc = 0;
/* MONO_WASM_JIT_LEAN_TRY_INVOKE: the interpreter's call hook (WASM_JIT_TRY_INVOKE) calls wasm_jit_maybe_compile only
 * when the callee is still compile-eligible or JIT work is pending, instead of on every interpreted call. */
int mono_wasm_jit_lean_try_invoke = 1;
/* MONO_WASM_JIT_IC_REMAT: IC sites read the PIC pointer/capacity imports at each use instead of four prologue locals
 * live across the body (EMIT_IC_VPIC_PTR in the emitter). */
int mono_wasm_jit_ic_remat = 1;
/* MONO_WASM_JIT_INLINE_CALLS (R315, plan Phase 3): inlinees may keep non-inlined calls and ctor calls, under the
 * per-compile policy below. A DIAGNOSTIC for the whole tier; it is meant to ship only as tier-2 policy (in tier 1
 * every call an inlinee keeps becomes a root direct callee that islands pull in at one hit). */
int mono_wasm_jit_inline_calls = 0;
int mono_wasm_jit_inline_calls_limit = 35;   /* MONO_WASM_JIT_INLINE_CALLS_LIMIT: IL bytes */
int mono_wasm_jit_inline_calls_cost = 120;   /* MONO_WASM_JIT_INLINE_CALLS_COST: replaces inline_method's 60 */
int mono_wasm_jit_inline_calls_depth = 6;    /* MONO_WASM_JIT_INLINE_CALLS_DEPTH: replaces the depth cap of 10 */
/* MONO_WASM_JIT_T2 (R316, plan Phase 4): sampled tier-2 recompiles of the hot set through the re-emission broker.
 * On by default together with the bundle it was measured in -- LEAN_TRY_INVOKE, IC_REMAT, REEMIT_BATCH/INTERVAL,
 * INLINE_COLD_THROW, PROF_ORIGIN, FAST_TLS, LDADDR_REF, T2_STATIC_PRED=2, all set at their initialisers: Minecraft
 * server tick, with branch hints level 2, -8.6% P-core cycles and -23.6% calls against tier 2 off (R348, p70,
 * b s o p p o s b). Needs MONO_WASM_JIT_T2_MAX_BODY (R349): without it tier 2 can hand TurboFan a ~320 KB body. */
int mono_wasm_jit_t2 = 1;
int mono_wasm_jit_t2_sample_ms = 2;      /* MONO_WASM_JIT_T2_SAMPLE_MS: sampling timer period */
int mono_wasm_jit_t2_threshold = 48;     /* MONO_WASM_JIT_T2_THRESHOLD: samples before a method is queued */
int mono_wasm_jit_t2_max = 20000;        /* MONO_WASM_JIT_T2_MAX: tier-2 requests per process; its value goes with T2_COUNT's, see there */
/* MONO_WASM_JIT_T2_BYTES_BUDGET (plan abstract-hatching-stearns A2): MB of tier-2 module bytes after which no further
 * method is promoted (counted, WJC_T2_BYTES_CAPPED). VmData is not visible from inside wasm; V8's code space and
 * compile zones scale with the wasm bytes handed to it, so this budgets what drives VmData when T2_COUNT / T2_MAX
 * are raised to promote the warm tail. 0 = no budget. mono_wasm_jit_t2_bytes is the running total, ungated. */
int mono_wasm_jit_t2_bytes_budget = 0;
gint64 mono_wasm_jit_t2_bytes;
/* MONO_WASM_JIT_T2_COUNT (plan2x S0): N > 0 = a tier-1 body with an entry safepoint counts its entries in a
 * process-wide word and requests tier 2 every 2^ceil(log2 N) entries (the request is idempotent; periodic so that one
 * released on a BUSY give-up fires again), beside the time sampler. 0 = off. The sampler
 * credits a sample to the next poll that runs, so a loop-free method whose time is spent in poll-free callees is
 * credited to its CALLERS and never promoted (b1 census: 90% of tier-1 call volume). Cost: a load, add, store, load,
 * compare and predicted branch per entry, in tier-1 code only (tier 2 replaces it). b4 census (2026-10-01, Minecraft
 * server tick, P-cores, b c d d c b): -5.0% cycles, -10% calls; tier-1 code 62% -> 9.4% of IR calls (R385, R387).
 *
 * 16384 with T2_MAX 20000, against 200000 with 5000 (findings 2026-12-23, runs/2026-12-22-review): 262n's server on the
 * N6000 12.4 ticks a second against 7.6, 4-6 minutes after joining (n=3 / n=4, disjoint), its frame rate the same; on the
 * P-cores (Q60, n=2 a side) server -9%, client -17% cycles; 262u with its class image -24% / -16% (n=3 a side). The two go
 * together: 16384 under the old cap gained nothing (n=2; boot-time methods may take it, as in R385). It costs ~250 MiB of VmData,
 * which 262u without a class image does not have (8.4 of 8 GiB, n=3): mono_wasm_jit_t2_set is for such a session.
 *
 * The emitted counter reports every WJ_T2C_PERIOD entries (or T2_COUNT, if that is fewer), and mono_wasm_jit_t2_count_hit
 * holds the request back until T2_COUNT of them: so neither this nor T2_MAX changes a body, saved code fits any of their
 * values (wj_ci_session), and they can be set while the session runs. */
int mono_wasm_jit_t2_count = 16384;
#define WJ_T2C_PERIOD 16384
/* How many entries there are from one report of a tier-1 body's counter to the next, a power of two. From the environment
 * or the default only: what mono_wasm_jit_t2_set changes must not change a body. */
guint32 mono_wasm_jit_t2_period (void);
guint32
mono_wasm_jit_t2_period (void)
{
	static guint32 v;
	if (!v) {
		guint32 per = 1;
		while (per < (guint32) CLAMP (mono_wasm_jit_t2_count, 1, WJ_T2C_PERIOD))
			per <<= 1;
		v = per;
	}
	return v;
}
/* MONO_WASM_JIT_T2_LIMIT / _COST: tier 2's inline IL-size limit and cost cap. 60 / 400 against the old 35 / 200 on
 * the Minecraft server tick (R359/R360, p82 b t t b, one binary, equal ticks): cycles -2.1% (ranges clear), instructions
 * -4.6%, calls -12%; peak VmData +113 MiB, inside the control's own spread. Needs R360's atomics lowering, without which
 * the deeper bodies downgraded 42 roots to tier 1. */
int mono_wasm_jit_t2_limit = 60;
int mono_wasm_jit_t2_cost = 400;
int mono_wasm_jit_t2_depth = 9;          /* MONO_WASM_JIT_T2_DEPTH: inline depth cap at tier 2 */
/* MONO_WASM_JIT_T2_GI_SIZE: guarded-inline IL-size cap at tier 2. 200 against 120 on jbox2d (R440 protocol, M4, one
 * binary, 2026-11-26, findings M60/M61): 0.3428 against 0.3576 ms/step (n=2 a side, d g g d; with T2_LIMIT=120 too,
 * -4.0% n=3 disjoint, while T2_LIMIT alone moves nothing). mctick flat (-0.4%, n=3, with T2_LIMIT=120). */
int mono_wasm_jit_t2_gi_size = 200;
/* MONO_WASM_JIT_PROF_ORIGIN (R316b, plan Phase 3.5): the emitter's devirt / delegate / IC-width reads at a call site
 * that came from an inlinee ask the INLINEE's record first, then the compiled method's. Affects only compiles under
 * the per-compile inline policy (tier 2, INLINE_CALLS); a tier-1 inlinee has no call sites to read for. */
int mono_wasm_jit_prof_origin = 1;
/* MONO_WASM_JIT_FAST_TLS (R317, plan M3): mono_tls_get_thread_extern emitted as two loads through `s.b`. */
int mono_wasm_jit_fast_tls = 1;
/* MONO_WASM_JIT_TLS_SD (M9): a ThreadStatic field's address takes the thread's static_data array from the per-thread
 * cache threads.c keeps (mono_wasm_tls_static_data, through `s.b`) instead of thread -> static_data: three dependent
 * loads to the field's chunk where FAST_TLS's form takes five; NULL in the cache takes that full chain. On the M4,
 * IKVM's Thread.currentThread (a ThreadStatic) was the hottest load-miss pair in ServerChunkCache.getChunk (findings M8).
 * M9 (2026-11-23, mctick, one binary, n=3 a side, both orders): 16.56 -> 16.40 M cycles a tick (-1.0%), 3.993 -> 3.945
 * ms/tick, ranges overlapping -- the size the mechanism predicts (1290 sites, two dependent loads fewer each); 262u and
 * mcsr clean with it. 0 = the chain. */
int mono_wasm_jit_tls_sd = 1;
/* MONO_WASM_JIT_INLINE_COLD_THROW (R318, plan Phase 3.4): throw-terminated IL segments are not counted toward the inline
 * size limit, under the per-compile policy only (tier 2, INLINE_CALLS). */
int mono_wasm_jit_inline_cold_throw = 1;
/* MONO_WASM_JIT_INLINE_TRIVIAL=<IL bytes> (plan abstract-hatching-stearns I1): a callee whose hot IL (R318's measure,
 * wj_il_hot_size: throw segments not counted) is at most this many bytes is not refused for inline DEPTH, up to depth 16
 * (HotSpot's MaxTrivialSize rule). The depth test ran before the header was read, so a getter whose only bulk is its
 * exception tail (Holder$Reference.value: 32.7 k calls a mctick tick) was refused at depth before R318 could discount
 * it. Counted WJC_INLINE_TRIVIAL_DEPTH. 16 with the M3 bundle (MONO_WASM_JIT_CAST_ELIM has the numbers). 0 = off. */
int mono_wasm_jit_inline_trivial = 16;
/* MONO_WASM_JIT_INLINE_FWD (G6, findings M48): an inlinee whose IL is only `ldarg*; call|callvirt; ret` (a wrapper, a bridge,
 * IKVM's default-method forwarder on an implementor) does not spend a level of the inline depth cap; the value is how many
 * such levels one inline stack may skip. 26.2's interface -> forwarder -> <default> chains ran into the cap: tier 2 refused
 * LevelReader.<default>getMinY at 51 sites and <default>getHeight at 47 for depth in one mctick run, and <default> helpers
 * held 4.1% of the tick self (2026-11-25). 0 = off. */
int mono_wasm_jit_inline_fwd = 0;
/* MONO_WASM_JIT_INLINE_AGGR_DEPTH=1: an [AggressiveInlining] callee is exempt from the inline depth cap too, to depth 16
 * (wj_aggr_inline's block cap still applies). The census of 2026-11-21 (all levers) refused IKVM's
 * Util.getClassFromObject -- AggressiveInlining since IKVM bb8874c0a, its fast path the point -- 4,521 times, all for
 * depth: Java's getClass reaches it through two forwarding levels. Counted with WJC_INLINE_TRIVIAL_DEPTH. 0 = off. */
int mono_wasm_jit_inline_aggr_depth = 0;
/* MONO_WASM_JIT_INLINE_COLD_CALL: a call site inside an IL block that ends in a throw is not inlined and is charged a flat
 * cost (method-to-ir.c wj_cold_call_site), under the per-compile policy only. R318 above discounts those blocks from the
 * SIZE gate; this keeps the COST gate and the inliner out of them. 2026-11-05: every traced cost refusal of the hot
 * block-access chain was exception-message code inlined into such a block (findings log). Census char 'T'.
 * Alone on 262n Q60 (2026-11-17, n=3): +1.6% cycles, overlapping. Default since 2026-11-22 with GI_SHARE, which it lets
 * inline the block-state chain, in the M1 set: 262n Q60 with GI_SHARE=70 + INLINE_COLD_CALL=1 + GI_COLD=1 + VOLATILE_LOAD=1 on the then
 * defaults (2026-11-22, n=3 a side, disjoint): server-tick cycles 79.19 -> 73.88 M (-6.7%), instructions -2.8%, calls -9%
 * (findings note "plan v3 M1 + call profile v2 implemented"; not split by knob on 262n). */
int mono_wasm_jit_inline_cold_call = 1;
/* MONO_WASM_JIT_INLINE_BFI (R319): inline a method of a BeforeFieldInit class whose cctor has not run, without running it.
 * BeforeFieldInit only requires the cctor before a static FIELD access, and such an access inside the inlinee is still
 * guarded (method-to-ir's ldsfld path: a runtime init check, or INLINE_FAILURE "class init"). Shipped with the wave-1
 * set: b2 census (2026-10-01, Minecraft server tick, P-cores, b t t b, 0 skipped ticks): F4=15 + F9=1 + INLINE_BFI=1 +
 * IKVM_LAZY_SIGDEPS + IKVM_LAZY_ARITY together, cycles 94.00 -> 89.04 M/tick (-5.3%, spreads 1.4% / 2.0%, R382).
 * Measured as one set; no per-lever split. */
int mono_wasm_jit_inline_bfi = 1;
/* MONO_WASM_JIT_PROF_SHARE (R316j): tier-up and IKVM's body swap SHARE the call profile with the new generation, allocating
 * it at that moment if the method has recorded nothing yet (interp/tiering.c). */
int mono_wasm_jit_prof_share = 0;
/* MONO_WASM_JIT_LDADDR_REF (R321): OP_LDADDR of a ref/byref scalar local, homed in its ref-shadow slot (addrslot -2). */
int mono_wasm_jit_ldaddr_ref = 1;
/* MONO_WASM_JIT_REEMIT_VALIDATE (R322): a re-emit into a slot the compiling thread installed is validated there, not
 * published there (0 = the old install-on-validate, the positive control for the trap it removes). */
int mono_wasm_jit_reemit_validate = 1;
/* MONO_WASM_JIT_T2_STATIC_PRED (R329): a tier-2 GI site with no profile record predicts the callvirt's own method behind
 * the method-identity guard; 2 (R333) also on a COLD verdict (a hot monomorphic IC site records one observation). */
int mono_wasm_jit_t2_static_pred = 2;
/* MONO_WASM_JIT_T2_COLD_PRED (R405): a tier-2 site whose record saw exactly ONE receiver predicts that receiver's
 * resolved target however few observations it has (a hot monomorphic IC site records one) -- 1 = the GI gate, 2 = the
 * emitter's devirt arm, 3 = both. Ahead of R329/R333's static prediction, which names the BASE. Minecraft server tick,
 * plan2x/pz b t t b on the R410 binary: instructions -3.6% (disjoint), cycles -1.8% (overlapping). */
int mono_wasm_jit_t2_cold_pred = 3;
/* MONO_WASM_JIT_PROF_ANCESTORS (R407): when the root's and the inlinee's records have no site for a tier-2 virtual call,
 * use the nearest enclosing inlinee's (method-to-ir mono_wasm_jit_prof_ancestor) -- 1 = the GI gate, 2 = the emitter's
 * devirt arm (needs MONO_WASM_JIT_PROF_ORIGIN), 3 = both. */
int mono_wasm_jit_prof_ancestors = 0;
/* MONO_WASM_JIT_T2_LOOP_COUNT (R409): tier-1 loop back-edges per tier-2 request (rounded up to a power of two); 0 = off.
 * Reaches what the entry count and the sampler miss: a once-per-step method whose time goes to its loops' callees
 * (jbox2d's updatePairs / collide / World.step). jbox2d -3.3% disjoint (R436); Minecraft tick instructions -3.9%,
 * cycles -0.8% inside the spread (R438, n=3). */
int mono_wasm_jit_t2_loop_count = 65536;
/* MONO_WASM_JIT_OSR (on-stack replacement), a bit mask:
 *   1  interpreter -> JIT: an unoptimized (tier 0) interpreter frame whose loop patchpoint has counted
 *      MONO_WASM_JIT_OSR_INTERP_COUNT (the interpreter's entry_count: entries + back-edges) moves into an OSR body
 *      (interp.c wj_osr_from_interp), before the interpreter's own tier-up at INTERP_TIER_ENTRY_LIMIT, which waits for
 *      an entry that answers "not now" (MONO_WASM_JIT_OSR_HOLD, below), and the method's next call compiles it
 *      (MONO_WASM_JIT_OSR_PROMOTE);
 *   2  tier 1 -> tier 2: a tier-1 body counts each eligible loop header down on one word per (method, header), shared by
 *      every activation; when it reaches 0 the activation spills its IL locals, calls the OSR body and returns its result
 *      (method-to-ir.c wj_osr_emit_point). The word is re-armed to MONO_WASM_JIT_OSR_T1_COUNT.
 * An OSR body is a compile of the method -- at the tier-1 policy for an interpreter frame, tier 2 for a tier-1 one -- whose
 * init block loads the IL locals from a transfer state (laid out by
 * mono_wasm_jit_osr_layout) and branches to the loop header. It is registered like any body, on a fresh e/f pair nothing
 * else calls, with no InterpMethod (no adapter patching) and no B4 edges, and is admitted per thread at transfer time
 * (interp.c mono_wasm_jit_osr_prepare). Eligible headers (mono_wasm_jit_osr_scan): the root method's IL, an empty IL
 * stack, outside every handler and filter; a tier-1 point also outside every protected range, an interpreter transfer
 * also inside one -- the frame being left must not run a handler for an exception the OSR body let escape, and the
 * interpreter's is made unprotected for the call (its ip past the code). Refused methods: localloc, jmp, varargs, wrappers, and a local's address taken while a byref, byref-like
 * or pointer local or argument exists (it could point into the frame being left). At most MONO_WASM_JIT_OSR_MAX bodies.
 * Counted WJC_OSR_*, printed as [wasm-jit osr]. 0 = off. */
int mono_wasm_jit_osr = 3;
int mono_wasm_jit_osr_interp_count = 1000;
int mono_wasm_jit_osr_t1_count = 50000;
int mono_wasm_jit_osr_max = 4096;
/* MONO_WASM_JIT_OSR_HOLD: how many entries (entries + back-edges) past MONO_WASM_JIT_OSR_INTERP_COUNT the interpreter's
 * own tier-up waits while a method's OSR entry answers "not now" -- the compile section held by another thread, a
 * retriable failure, the body not admitted on this thread yet -- asking again every 256th patchpoint (MINT_TIER_PATCHPOINT).
 * The tier-up moves the method to optimized interpreter code, which has no patchpoints: without the wait, a method whose
 * first ask found the section busy stayed interpreted for good (2026-12-07, findings note: vsb's second litmus thread).
 * Held, the loop runs unoptimized interpreter code meanwhile; a hold that runs out is counted (WJC_OSR_HOLD_EXPIRED)
 * and the tier-up goes ahead. 0 = no wait (the behaviour before). 1 << 20 entries is ~50-150 ms of a tight unoptimized
 * loop, longer than one compile. */
int mono_wasm_jit_osr_hold = 1 << 20;
/* MONO_WASM_JIT_OSR_PROMOTE: an interpreter transfer also sets the method's call count one short of
 * MONO_WASM_JIT_THRESH, so its next call compiles it (interp.c wj_osr_from_interp). Patchpoints exist only in unoptimized
 * interpreter code, and a method entered past INTERP_TIER_ENTRY_LIMIT is tiered up at entry, so without this a method
 * called fewer than THRESH times ran its later activations in the optimized interpreter (2026-12-07, findings note).
 * Counted WJC_OSR_PROMOTED. 0 = off. */
int mono_wasm_jit_osr_promote = 1;
/* MONO_WASM_JIT_OSR_MAX_IL: an interpreter frame transfers only out of a method of at most this many IL bytes. Its body
 * is compiled on that frame's thread, mid-loop, holding the compile section; a once-run method of tens of KB of IL (a
 * registry bootstrap at mctick's server start) took mono_optimize_branches minutes (2026-12-07, findings note). */
int mono_wasm_jit_osr_max_il = 8192;

static gboolean
wj_osr_byref_like (MonoType *t)
{
	if (!t)
		return FALSE;
	if (m_type_is_byref (t) || t->type == MONO_TYPE_PTR || t->type == MONO_TYPE_FNPTR || t->type == MONO_TYPE_TYPEDBYREF)
		return TRUE;
	if (MONO_TYPE_ISSTRUCT (t)) {
		MonoClass *k = mono_class_from_mono_type_internal (t);
		return k && m_class_is_byreflike (k);
	}
	return FALSE;
}

/* MONO_WASM_JIT_OSR: the transfer state's layout -- IL local i at offs [i], in its natural size and representation (what
 * a STORE_MEMBASE of its type writes), 8-aligned. Both writers (a tier-1 body's spill, the interpreter's stackval_to_data)
 * and the reader (the OSR body's init block) compute it from the method's header. Returns the size. */
int mono_wasm_jit_osr_layout (MonoMethodHeader *header, guint32 *offs);
int
mono_wasm_jit_osr_layout (MonoMethodHeader *header, guint32 *offs)
{
	int i, cur = 0;
	for (i = 0; i < header->num_locals; ++i) {
		MonoType *t = header->locals [i];
		int align = 0, sz;
		sz = m_type_is_byref (t) ? (int) sizeof (gpointer) : mono_type_size (t, &align);
		if (sz <= 0)
			sz = 8;
		offs [i] = (guint32) cur;
		cur += ALIGN_TO (sz, 8);
	}
	return cur;
}

/* MONO_WASM_JIT_OSR: may an activation of METHOD (its IL in HEADER) leave its frame at a loop header? Returns FALSE with
 * *WHY (a static literal) for a method no header of which may be entered; otherwise, when HEADERS is non-NULL
 * (header->code_size bytes, zeroed by the caller), marks each backward-branch target outside every handler and filter,
 * and, unless IN_TRY, outside every protected range too. A header inside a try is entered only from the interpreter,
 * whose frame is made unprotected for the transfer (interp.c wj_osr_from_interp); a tier-1 frame's EH table maps the
 * transfer block's IL offset to the clause it sits in, so its points stay outside them. */
gboolean mono_wasm_jit_osr_scan (MonoMethod *method, MonoMethodHeader *header, guint8 *headers, gboolean in_try, const char **why);
gboolean
mono_wasm_jit_osr_scan (MonoMethod *method, MonoMethodHeader *header, guint8 *headers, gboolean in_try, const char **why)
{
	const guchar *start = header->code, *ip = start, *end = start + header->code_size;
	MonoMethodSignature *sig = mono_method_signature_internal (method);
	gboolean addr_plain = FALSE, has_byref = FALSE;
	int i;
	*why = NULL;
	if (!sig || sig->call_convention == MONO_CALL_VARARG) { *why = "vararg"; return FALSE; }
	if (method->wrapper_type != MONO_WRAPPER_NONE) { *why = "wrapper"; return FALSE; }
	for (i = 0; i < header->num_locals; ++i)
		if (wj_osr_byref_like (header->locals [i]))
			has_byref = TRUE;
	for (i = 0; i < sig->param_count; ++i)
		if (wj_osr_byref_like (sig->params [i]))
			has_byref = TRUE;
	while (ip < end) {
		guint cli = (guint) (ip - start);
		int n = mono_opcode_value ((const guint8 **) &ip, end), target;
		const MonoOpcode *opcode;
		if (n < 0) { *why = "bad IL"; return FALSE; }
		if (n == MONO_CEE_LOCALLOC) { *why = "localloc"; return FALSE; }
		if (n == MONO_CEE_JMP) { *why = "jmp"; return FALSE; }
		if (n == MONO_CEE_LDLOCA || n == MONO_CEE_LDLOCA_S || n == MONO_CEE_LDARGA || n == MONO_CEE_LDARGA_S) {
			gboolean shortf = n == MONO_CEE_LDLOCA_S || n == MONO_CEE_LDARGA_S;
			int idx = shortf ? ip [1] : (ip [1] | (ip [2] << 8));
			MonoType *t = NULL;
			if (n == MONO_CEE_LDLOCA || n == MONO_CEE_LDLOCA_S)
				t = idx < header->num_locals ? header->locals [idx] : NULL;
			else if (idx - (sig->hasthis ? 1 : 0) >= 0 && idx - (sig->hasthis ? 1 : 0) < sig->param_count)
				t = sig->params [idx - (sig->hasthis ? 1 : 0)];
			if (!wj_osr_byref_like (t))
				addr_plain = TRUE;
		}
		opcode = &mono_opcodes [n];
		switch (opcode->argument) {
		case MonoInlineNone: ip++; break;
		case MonoInlineString: case MonoInlineType: case MonoInlineField: case MonoInlineMethod: case MonoInlineTok:
		case MonoInlineSig: case MonoShortInlineR: case MonoInlineI: ip += 5; break;
		case MonoInlineVar: ip += 3; break;
		case MonoShortInlineVar: case MonoShortInlineI: ip += 2; break;
		case MonoShortInlineBrTarget:
			target = (int) cli + 2 + (signed char) ip [1];
			if (headers && target >= 0 && target <= (int) cli)
				headers [target] = 1;
			ip += 2;
			break;
		case MonoInlineBrTarget:
			target = (int) cli + 5 + (gint32) (ip [1] | (ip [2] << 8) | (ip [3] << 16) | ((guint32) ip [4] << 24));
			if (headers && target >= 0 && target <= (int) cli)
				headers [target] = 1;
			ip += 5;
			break;
		case MonoInlineSwitch: {
			guint32 cnt = ip [1] | (ip [2] << 8) | (ip [3] << 16) | ((guint32) ip [4] << 24), j;
			int base = (int) cli + 5 + 4 * (int) cnt;
			ip += 5;
			for (j = 0; j < cnt && ip + 4 <= end; ++j, ip += 4) {
				target = base + (gint32) (ip [0] | (ip [1] << 8) | (ip [2] << 16) | ((guint32) ip [3] << 24));
				if (headers && target >= 0 && target <= (int) cli)
					headers [target] = 1;
			}
			break;
		}
		case MonoInlineR: case MonoInlineI8: ip += 9; break;
		default: *why = "bad IL operand"; return FALSE;
		}
	}
	if (has_byref && addr_plain) { *why = "a local's address taken beside a byref, byref-like or pointer local"; return FALSE; }
	if (headers) {
		for (i = 0; i < header->num_clauses; ++i) {
			MonoExceptionClause *c = &header->clauses [i];
			guint32 o;
			for (o = c->try_offset; !in_try && o < c->try_offset + c->try_len && o < header->code_size; ++o)
				headers [o] = 0;
			for (o = c->handler_offset; o < c->handler_offset + c->handler_len && o < header->code_size; ++o)
				headers [o] = 0;
			if (c->flags == MONO_EXCEPTION_CLAUSE_FILTER)
				for (o = c->data.filter_offset; o < c->handler_offset && o < header->code_size; ++o)
					headers [o] = 0;
		}
	}
	return TRUE;
}
/* MONO_WASM_JIT_T2_GI_BIMORPHIC (R411): a tier-2 site's SECOND guarded inline, when its second target holds at least this
 * % of the site's observations; 0 = off. */
int mono_wasm_jit_t2_gi_bimorphic = 0;
/* MONO_WASM_JIT_RECV_CLASS: predict a tier-2 virtual call from the class its receiver is KNOWN to be an instance of,
 * before any profile. Known means the receiver is an argument the frame never writes: the root's `this` (an instance of
 * the method's class), an inlinee's `this` (of the inlinee's class, which its guard or the call established), and any
 * argument an inliner passed such a value to (method-to-ir.c wj_recv_*). The target is what that class's vtable holds
 * for the call -- for an interface call, at the class's offset for the interface, which subclasses share -- and the guard
 * is the method-identity guard on that slot, so a receiver whose own class overrides it falls to the IC as before.
 * 1 = at the guarded-inline gate, 2 = at the emitter's devirt arm (sites the gate did not inline), 4 = refuse a profile
 * prediction whose target's class cannot be the receiver's, 8 = verify: every dispatch a static-class guard lets
 * through re-checks that the receiver's class is the known class or below it and holds the target in the slot;
 * mono_wasm_jit_recv_wrong counts the failures and must read 0 (`[wasm-jit recv] wrong=`), 16 = the verify's negative
 * control (tests only): it checks against System.Exception, so every verified dispatch must count. Why: an inlined site reads
 * the INLINEE's shared record, which names whatever receivers its first callers passed (findings notes 2026-11-12
 * midday, 2026-11-13). 0 = off.
 * 7 on Minecraft 26.2 (262n Q60, server thread, 2026-11-13, n=3 a side, d R R d R d): calls 0.576 -> 0.515 M a tick
 * (-10.6%) and indirect branches -13.1%, both disjoint; instructions 78.11 (76.70-79.83) -> 75.77 (75.26-76.35), -3.0%,
 * disjoint by 0.36 M; cycles 96.02 -> 91.67 with overlapping ranges. Site census: calls under a dead arm predicted from a
 * frozen record 58.0 k -> 9.3 k a tick. jbox2d has no site it acts on. Verify (15): wrong=0 over four world runs (262n
 * x2, 262u, mcsr) and nine boots; the control (31) counts 366,792 in one boot. One Arg_InvalidCastException in 29
 * boots with the knob on (the long-logged intermittent, in a tier-1 body), none in ~20 without; then none in 22 runs
 * with it on and 31 without (2026-11-16, levers3 / levers5).
 * 7 since 2026-11-16 (262n Q60 hwrun, server thread, build 29, 2026-11-16, alone n=2 against defaults n=3 (97.80-97.92 M cycles), runs/2026-11-16-levers5): cycles 96.10
 * (95.84-96.37) -1.8%, instructions -6.2%, near calls -17%; verify wrong=0 on the 262n and 262c censuses. */
int mono_wasm_jit_recv_class = 7;
gint32 mono_wasm_jit_recv_wrong;
/* MONO_WASM_JIT_CHA_NOVT (findings M84): a CHA-guarded inline (plan2x S3) null-checks its receiver with a compare instead
 * of loading the receiver's vtable for the null check: the CHA guard reads its own word, never the vtable, so the header
 * load was dead -- V8 keeps it (every load is NotLoadEliminable) and it touches the header's cache line. Off under
 * RECV_CLASS & 8, whose verify reads the vtable. 0 = the vtable load.
 * 1 since 2026-11-27 (findings M84-M87): mctick -1.9% (3.270 vs 3.333 ms/tick, n=16 / n=15, four interleaved batches),
 * jbox2d -0.5% (n=9 a side); faults 1 in 17 runs against 2 in 21 without in the same batches; game gate (262n x2, 262u,
 * mcsr, run with CHA_DENSE too) clean. */
int mono_wasm_jit_cha_novt = 1;
/* MONO_WASM_JIT_CHA_TRUST: AN INSTRUMENT, NEVER A CONFIGURATION -- 1: a CHA-guarded inline omits its guard word's load and
 * branch, as if no class could ever override the target; 2: the guard stays in the IR, but a miss runs the inlined body instead
 * of the fallback callvirt, which no longer exists. 2's miss block ends in OP_NOT_REACHED, which the emitter does NOT lower to a
 * trap: it emits nothing and the block falls through to its layout successor, the inline's head, so both edges of the guard reach
 * the same code and V8 drops the compare and the branch, keeping only the word load (it can trap). So 2 prices the CHA CHECK
 * (compare, branch, x64's doubled load), not the fallback and its join (findings 2026-12-05, retracting that reading of g59's
 * -2.05 M instructions a tick). Both are wrong the moment a class overrides; they exist to price the guards (findings M84,
 * option 2's ceiling). 3: 1 in a body without EH clauses, 0 in one with (the share a first, EH-free version of the design
 * CHA_DEPCHK prices would reach). 4: 0's IR -- guards, miss blocks, fallback calls and their joins, so mono's passes see what
 * they see guarded -- with the emitter writing each guard's word load as the constant 0, which V8 folds through the compare
 * and the branch: the code a guard-free body emitted from guarded IR would run (cfg->wasm_cha_zero; `[wasm-jit chazero]`).
 * 1 against 4 is what keeping the fallbacks in the IR costs the passes. 5: 0's IR with the check kept and each guard's
 * CHA_MISS_MID block emitted as `unreachable` (cfg->wasm_cha_trap): V8 sees the check and no miss path or join, the code of
 * a body whose miss leaves for a guarded twin. Such a guard reads mono_wasm_jit_cha_never_word, which nothing sets, so no flip
 * traps it and, like 1 and 4, it trusts a word that has flipped. 0 = guarded. */
int mono_wasm_jit_cha_trust = 0;
/* MONO_WASM_JIT_CHA_DEPCHK: AN INSTRUMENT, NEVER A CONFIGURATION; meaningful only with CHA_TRUST=1 or 3. It prices the per-call cost of a
 * sound guard-free CHA: a body whose guards CHA_TRUST=1 dropped (cfg->wasm_cha_elided) gets a per-body dependency word, and after
 * every call instruction a hinted-cold `i32.load <word>; if unreachable end`. In the design it prices, a flip of any word the body
 * relies on stops the world before the overriding class's vtable is published, sets the body's word, and a set word sends the
 * activation (at entry, after a call, after a poll's slow path) into a guarded copy of the same body; here nothing ever sets the
 * word, and the cold edge is `unreachable`, so the body keeps no fallback and no join. `[wasm-jit chadep]` counts the bodies and
 * the checks emitted. A bit mask: 1 gives each body its own word (g_new0: ~900 scattered lines on mctick); 2 gives every body
 * one word on a line of its own, as a design with one word per flip shard would (findings g63: u at 1 cost ~70 k L1D misses a
 * tick); 4 places checks where the design needs them (the emitter's wj_dep_plan: after a call only when an elided site, marked
 * in the IR, is reachable before the next call; at entry when one is reachable before any call); 8 counts executed checks (an
 * i64 add each: reach runs, not timing); 16 (without 2) gives each body the next word of one dense array in compile order, 16
 * a line, as a design with a word per body would lay them out; 32 makes each check's cold edge first store the locals live
 * there (after a call, its live-outs; at entry, the entry block's live-ins; CHA_DEOPT_LIVE's rules, no exception edges) to their own words of
 * mono_wasm_jit_ug_sink before `unreachable`, as an exit handing its state to a guarded copy would: 32 against the same
 * mask without it prices that hand-over, the way CHA_DEOPT=6 against 7 priced it at a guard (2026-12-17, findings). A body
 * whose liveness does not fit (more than 2^18 words) keeps bare checks, counted. 0 = off. */
int mono_wasm_jit_cha_depchk = 0;
gint32 mono_wasm_jit_cha_zero_n [2];   /* MONO_WASM_JIT_CHA_TRUST=4: guard word loads emitted as 0, and lost to a pass */
gint32 mono_wasm_jit_cha_trap_n [2];   /* MONO_WASM_JIT_CHA_TRUST=5: guard miss blocks emitted as a trap; guards with none of their own */
gint32 mono_wasm_jit_cha_never_word __attribute__ ((aligned (64)));   /* MONO_WASM_JIT_CHA_TRUST=5's guard word: never set */
gint32 mono_wasm_jit_cha_depchk_bodies, mono_wasm_jit_cha_depchk_sites, mono_wasm_jit_cha_depchk_entries, mono_wasm_jit_cha_depchk_marks,
	mono_wasm_jit_cha_depchk_handler;
gint64 mono_wasm_jit_cha_depchk_exec, mono_wasm_jit_cha_depchk_stores;
gint32 mono_wasm_jit_cha_depchk_nolive;
/* MONO_WASM_JIT_CHA_FLIP_WAIT: AN INSTRUMENT, the evidence plan WP4c's design note asks for before a guard-free CHA is built
 * (findings 2026-12-18). There, a flip sets its dependents' words, then waits until every thread has passed a check
 * (a poll, a call's return, a re-entry) before the overriding class's vtable is published. The flip happens in
 * cha_note_overrides, under the loader lock, where the existing wait (mono_wasm_jit_hook_wait, documented as called
 * outside every lock) has never run. 1: at each class setup that flips a guarded word (a late flip), publish an empty
 * epoch (mono_wasm_jit_rendezvous_barrier) and wait for every other thread to adopt it, GC-safe, as the design would;
 * today's guards stay, so nothing depends on the wait. It gives up at 10 s, counted, so a lock-order deadlock shows as a
 * timeout in `[wasm-jit chaflip]` (with the stragglers named after 1 s) instead of a hung run. 0 = off. */
int mono_wasm_jit_cha_flip_wait = 0;
gint32 mono_wasm_jit_cha_flipw_n [4];   /* waits, skipped (not RUNNING, log full, draining), timed out, not needed (CHA_DEP) */
gint64 mono_wasm_jit_cha_flipw_us [2];   /* total, max */
/* MONO_WASM_JIT_CHA_DEP (plan WP4c, design A; findings 2026-12-18 evening): a tier-2 body without EH clauses (but see
 * CHA_DEP_EH), on an eager
 * frame and not an OSR body, whose CHA guards read real words, is emitted as two functions of one module. U, the hot one,
 * reads each guard word as 0 (V8 folds the check and the miss path away) and instead checks its compile's dependency word
 * (mono_class_cha_dep_word_new) wherever an activation could have missed a flip with a dropped guard ahead of it: at entry,
 * and after each flip point (an effective GC point that is not a raise; a planned loop poll checks in its slow path, after
 * the helper) from which a dropped guard is reachable before the next one (wj_cd_plan_split, mini-wasm-emitter.inc). The
 * IR is split after each such point, so a set word resumes at a block start: U stores that block's live-in locals just
 * below its frame and `return_call`s G, the guarded body in the dispatch form, a second function of the module with U's
 * type and locals (V8 compiles it on first call), which reloads them and runs the activation to its end on U's frame. Each
 * dropped guard registers the word under its method's CHA record (method-to-ir.c, mono_class_cha_dep_register); a late
 * flip sets the words registered under the overridden method (class-setup-vtable.c) and, if it set any, then waits, under
 * the loader lock and before the overriding class's vtable is published, until every thread has drained an empty
 * publication (wj_cha_flip_wait), so no thread runs a dropped guard past a flip without passing a check first. A U whose
 * word was set exits at each check, and its first
 * exit asks for the body's required re-emission (mono_wasm_jit_cha_dep_reemit, interp.c, on CHA_RETIRED's one-shot word),
 * which bakes the fresh word. `[wasm-jit chadep]` counts. 1 = on; 2, the positive control: U's word is always set, so
 * every activation runs in G (and asks for no re-emission, which would bake the same word); 3, the negative control: 1 without the flip's wait (bench/chaflip must fail). CHA_TRUST,
 * CHA_DEPCHK and CHA_DEOPT instrument the same guards and turn it off. 0 = off.
 * 1 since 2026-12-19 (db2e5540bd0's build, runs/2026-12-19-b9, j2d/cells n=3 a side, M cycles against the defaults):
 * mctick P with huge pages off -2.0% (base spread 1.2%), mctick E +0.3% (instructions -2.3%), mcgen P -0.4%, mcgen E -1.8%
 * (spread 0.9%); the session before (b8, one process word) read -1.2 / -3.6 / +0.6 / +0.4%. jbox2d -0.6%. 262n Q60 n=3 a
 * side: -2.7% cycles, 0 skipped ticks, late flips reaching 0-2 bodies. */
int mono_wasm_jit_cha_dep = 1;
/* MONO_WASM_JIT_CHA_DEP_EH: CHA_DEP also splits a body whose clauses are all typed catches, with the standard R353 record
 * (not EH_SLIM or EH_NOREC). A guard whose word load, or any reader of it, lies in a block reachable from a handler entry
 * keeps its real word in U, so a handler and whatever follows it run guarded and need no check (a set of blocks closed
 * under successors, wj_cd_plan_split). Each exit also spills the handler entries' live-in locals: the liveness has no
 * exception edges, and G's handlers read them. G opens its own try_table after its reloads; the record U linked stays
 * linked and G's exits pop it. Counted under `[wasm-jit chadep]` refused EH when off or when a clause is not a catch.
 * 2 = 1, and each EH body split is printed (`[wasm-jit chadep] EH body split`); MONO_WASM_JIT_CHA_DEP_EH_ONLY narrows it.
 * 0 = off. */
int mono_wasm_jit_cha_dep_eh = 0;
/* MONO_WASM_JIT_CHA_DEP_PURE: CHA_DEP's flip points (wj_cd_is_flip) leave out the GC points that cannot reach a drain point:
 * i2l / u2l, barriers, switches, the inline TLAB bumps and the tier-2 entry poll that ENTRY_POLL=0 empties. Build 6's
 * census (mctick P, 2026-12-18, b6/mech-dep1) executed 5.05 G checks after non-call GC points against 3.86 G after
 * calls, 2.19 G of them after i2l, a barrier or an allocation; CHA_DEPCHK=38, the bound design A was held to, checked
 * after calls only. 0 = build 6's flip points. */
int mono_wasm_jit_cha_dep_pure = 1;
gint32 mono_wasm_jit_cha_dep_ehtab;   /* CHA_DEP_EH: G landing-pad tables made (U's sparse dispatch had rewritten its own) */
/* CHA_DEP: [0] bodies split; refused [1] EH clauses, [2] lazy frame, [3] no liveness, [4] other (the reason is printed for
 * the first few); [5] checks at entry, [6] after a call, [7] after another GC point, [8] in a poll; [9] blocks split,
 * [10] live-in locals stored (sum over the checks), [11] G's bytes, [12] bodies whose guards no path reaches (kept), [13]
 * unused, [14] re-emissions asked, [15] spill slots (sum over the bodies) */
gint64 mono_wasm_jit_cha_dep_n [16];
gint32 mono_wasm_jit_cha_dep_exits;   /* exits U took, counted by emitted code under MONO_WASM_JIT_STATS only (racy: a rate) */
/* MONO_WASM_JIT_CHA_DEP under MONO_WASM_JIT_STATS: U's checks as executed, by kind (0 entry, 1 after a call, 2 after
 * another GC point, 3 in a poll), and kind 2's by the opcode that ends its block (racy: rates) */
gint64 mono_wasm_jit_cha_dep_exec [4];
gint64 mono_wasm_jit_cha_dep_exec_op [OP_LAST];
gint32 mono_wasm_jit_cha_dep_set_word __attribute__ ((aligned (64))) = 1;   /* mode 2's word, always set */
const char mono_wasm_jit_cha_elide_tag [] = "wj-cha-elide";
/* MONO_WASM_JIT_CHA_CENSUS: AN INSTRUMENT, a bit mask; each bit emits an i64 increment before every CHA guard, and
 * `[wasm-jit chacensus]` prints at a stats dump. 0 = off.
 *   1  by whether an earlier CHA guard of the same body ran on every path to it with no effective GC point (call, poll,
 *      raise) since: the guards a region rule could drop under a flip protocol that stops the world before an overriding
 *      class's vtable is published (wj_cha_census_plan, emitter; findings 2026-12-05).
 *   2  by the receiver: a root argument the body never writes, a field read of one, a deeper field read, other
 *      (method-to-ir.c wj_vfact_*). A guard on a root argument could be checked once at entry: the receiver existed then,
 *      so its class was loaded, and a class that overrides the method sets the word before its vtable is published. Also
 *      counts the entries of bodies holding such guards and the distinct own words an entry check would read. */
int mono_wasm_jit_cha_census = 0;
gint64 mono_wasm_jit_cha_census_n [2];      /* & 1 executions: [0] first in their region, [1] dominated */
gint32 mono_wasm_jit_cha_census_sites [2];  /* emitted sites, the same split */
gint64 mono_wasm_jit_cha_recv_n [4];        /* & 2 executions: [0] root argument, [1] its field, [2] deeper, [3] other */
gint32 mono_wasm_jit_cha_recv_sites [4];    /* emitted sites, the same split */
gint64 mono_wasm_jit_cha_recv_entry [4];    /* & 2: entries of bodies with [0] argument guards, [1] their words; [2] / [3] with fields too */
/* MONO_WASM_JIT_CHA_MISS_MID, a bit mask: a CHA-guarded inline whose word reads set does not go straight to the callvirt.
 *   1  the miss path loads the receiver's vtable and runs the inlined body when klass->vtable [slot] is still the target
 *      (R311's method-identity check; class-virtual bases only);
 *   2  before that, the guarded method's OWN word (under CHA_SHARED the guard read its shard's): still 0, the set shard
 *      word was another method's flip and the body is right for every receiver, for one constant-address load.
 * A word only ever goes 0 -> 1 and nothing re-emits, so without either a late override -- or, under CHA_SHARED, a late
 * override of ANY method in the shard -- sends every receiver of every older guard on that word to the call for good. On
 * 26.2's world generation ImposterProtoChunk loads ~40 s in, after the hot methods' tier-2 compiles, and flips ten guarded
 * words (ProtoChunk.getBlockState, ChunkAccess.getSections, ...), which set 7-10 of the 16 shards (findings, "mcgen's CHA
 * flips"). With MONO_WASM_JIT_STATS the miss path counts the receivers its slot check rescues (`[wasm-jit s3] ...
 * missmid=<sites> rescued=<calls>`). 0 = the miss takes the callvirt.
 * Trap: the miss block takes the guard's branch, so it must be wasm_cold (method-to-ir.c), or every CHA guard loses its
 * unlikely-branch hint -- mctick +5.1% cycles on the N100's core without it (g22).
 * Default 3, mcgen against 0 (within-binary, one checksum): N100's core -2.8% cycles (396.8 vs 408.2 M a chunk, n=2, g23) and
 * -6.3% (391.3 vs 417.8, n=2, g22, before the cold mark); Mac P-cores -6.5% (52.77 vs 56.45 ms/chunk, n=2, e44). Level:
 * mctick on the N100 (46.00 vs 46.05 M cycles a tick, n=4, g23) and the Mac (e44), jbox2d on the Mac (e44). The census
 * rescued 747 M receivers in one mcgen run with mode 1, wrong=0 (e40). Per-method words (CHA_SHARED=0) and wider shard
 * arrays rescue more mcgen but cost mctick 6-12% of its L1D load misses on Gracemont (findings g23, g24). */
int mono_wasm_jit_cha_miss_mid = 3;
/* MONO_WASM_JIT_CHA_RETIRED (plan WP4a; M4's design "Re-emission after a late CHA flip"): under CHA_SHARED a body compiled
 * before another method's flip bakes the shard word that flip retired (cha_shared_rotate), and every activation then takes
 * CHA_MISS_MID's path (shard word set, own word 0, body) for good. On mcgen all ten late flips land at +53 s and +115 s,
 * before consolidation, and that path is most of what the guards cost the E cores (findings 2026-12-16 section 8:
 * per-method words -5.0%). 1 = the own word's 0 runs a one-shot per body (a word of the compile's, leaked) that asks for
 * the body's REQUIRED re-emission (mono_wasm_jit_cha_retired_reemit, interp.c), whose compile bakes the shard's fresh
 * word; `[wasm-jit chaold]` counts sites, requests and, with MONO_WASM_JIT_STATS, the path's executions. 0 = off.
 * 1 since 2026-12-17 (findings notes of that afternoon, runs/2026-12-17-b1 s2 / j2dret / q60; one binary, n=3 a side):
 * mcgen P -2.3% cycles a chunk (260.8-263.5 against 266.6-269.2 M), mcgen E -0.6%, mctick P (huge pages off) -1.1%, mctick
 * E +0.3%; jbox2d +0.5%, inside the control's range; 262n Q60 server thread -6.1% cycles a tick (52.61-55.74 against
 * 56.78-58.98 M) at -1.0% instructions and level loads and stores, an IPC gain whose size is not established. */
int mono_wasm_jit_cha_retired = 1;
const char mono_wasm_jit_cha_retired_tag [] = "wj-cha-retired";
/* CHA_RETIRED: sites lowered, sites left as they were (a lazy frame), re-emissions queued, requests with no descriptor,
 * (unused); the path's executions (STATS only) */
gint64 mono_wasm_jit_cha_retired_n [5];
gint32 mono_wasm_jit_cha_retired_hits;
/* MONO_WASM_JIT_CHA_DEOPT (findings "Design: sound guard-free CHA, C' first"): a tier-2 body without EH clauses, on an eager frame,
 * whose CHA guards have a CHA_MISS_MID block and a word still 0 at compile time is emitted twice in one wasm function: U, the
 * structured body, in which each such miss block is a stub (set $blk to it, leave U), so V8 sees each guard with no miss path
 * or join; and G after it, the same IR in dispatch form, guards and fallbacks as today, entered at the stub's block with U's
 * locals and frame. 1 = on, and a body's first deopt queues its method for re-emission (mono_wasm_jit_cha_deopt_reemit,
 * interp.c), whose compile sees the flipped word set and keeps that guard's miss path; 2 = on without the re-emission (an
 * instrument: G keeps running); 3 = the positive control, as 2 with U reading every such guard word as set, so every activation
 * that reaches one finishes in G. 4 and 5 are instruments, never configurations: every such guard (U's and G's) reads
 * mono_wasm_jit_cha_never_word, so nothing deopts and G is code only (4: what G's presence costs U); 5 also sets every declared
 * local to 0 at G's entry, so no value of U's is live into G (5 against 4: the live ranges G's dispatcher extends to the stubs).
 * 6 and 7 price plan WP4b's design (G a function of its own, a stub that hands U's live values over): no G is emitted, and each
 * stub traps after, under 6, storing its block's live-in locals (CHA_DEOPT_LIVE's liveness, which 6 needs) to
 * mono_wasm_jit_ug_sink, the values such a stub would pass; 7 only traps. 6 against 7 is what handing the values over costs U.
 * 4 to 7 trust a flipped word, as CHA_TRUST=5 does. 0 = off. */
int mono_wasm_jit_cha_deopt = 0;
gint64 mono_wasm_jit_ug_sink [512];   /* CHA_DEOPT=6's stores; never executed (the guards read the never-set word) */
/* MONO_WASM_JIT_CHA_DEOPT_LIVE: each deopt stub sets to 0 every local G may read before writing (the union of G's blocks' live-ins)
 * that is dead at the stub's own block, so V8 sees only that block's live-ins flow from the stub into G. Without it every value G
 * might read is live at every stub, i.e. at every split guard of U (CHA_DEOPT=5 prices that). A block-level backward liveness over
 * G's blocks, per wasm local (coalesced vregs share one), from the IR's sources, store bases and call arguments (wj_pc_uses) and its
 * defining dregs. A block's layout successor counts only if the block ends without a terminator the emitter honours (br, a
 * conditional branch, switch, throw, rethrow, call_handler, endfinally); counting it always made every later use live at every
 * stub (e148's uL, +2.7% on mctick against n5's -1.1%). Parameters and cfg->ret (the epilogue reads it outside the IR) are never
 * zeroed. 0 = off. */
int mono_wasm_jit_cha_deopt_live = 0;
/* bodies split into U and G, deopt stubs, bodies refused, (unused: deopts are counted per body, mono_wasm_jit_ug_recs), re-emissions
 * queued, deopts of a method with no descriptor; CHA_DEOPT_LIVE: locals zeroed at stubs, bodies whose liveness was skipped (size),
 * locals a stub left live that G may read */
gint64 mono_wasm_jit_cha_deopt_n [9];
WjUgRec *volatile mono_wasm_jit_ug_recs;   /* every split body's record, newest first ([wasm-jit chadeopt] top) */
gint32 mono_wasm_jit_cha_rescued;
/* MONO_WASM_JIT_MEM_MIN: the memory import's declared minimum (wasm-encoder.c emit_import_section). 0 declares 256 pages;
 * 1 declares the heap's size when the module is emitted. The heap never shrinks, so every later instantiation links.
 * Why it matters: V8 treats a load at a constant address below the declared minimum as in bounds
 * (`BoundsCheckMem`, wasm/turboshaft-graph-interface.cc). Every other load is a trap-handler load, and such a load is
 * required even when unused (`CanLeaveCurrentFunction`, compiler/turboshaft/operations.h). x64's
 * `VisitCompareWithMemoryOperand` (compiler/backend/x64/instruction-selector-x64.cc) folds a single-use load into `cmp
 * [mem], x` without marking it for removal, so the load is emitted a second time: `mov r, [W]; cmp [W], 0` at every CHA
 * guard, IC probe and constant-address check. In g42's getBlockState that is 132 sites and ~415 k loads a tick, 21% of its
 * loads (N100, build60), ~156 k of them at constant addresses. Loads of object fields stay duplicated; arm64 has no
 * memory-operand compare and emits one load (V8 14.1, 2026-12-05).
 * Measured and not shipped (findings g62, N100 mctick n=3 a side, 2026-12-05): the doubles go (loads -5.7% a tick, with
 * CMP_SINK -10.6%) and cycles do not move (-0.5% / -0.75%, ranges overlapping; jbox2d level): the second read hits the line
 * the first one brought in. Trap: with 1 the bytes depend on when the module was emitted. That is process-wide, so every
 * worker still instantiates the same bytes, but V8's in-process cache is keyed on wire bytes and two emissions of one body
 * no longer share an entry. */
int mono_wasm_jit_mem_min = 0;
/* MONO_WASM_JIT_CMP_SINK, a bit mask, for the doubled loads MEM_MIN cannot reach (the address is not a constant): a compare
 * whose operand the instruction just before it loaded (a non-atomic load with a non-constant base, into a plain local)
 * branches to its cold target through `if (cond) { local.get v; global.set <sink>; br target } end`. The load then has a
 * second use, so x64 does not fold it into the compare and emits `mov r, [m]; cmp r, x`: one load instead of two, at the
 * price of a module-global store on the cold edge (wj_cmp_sink_vreg, the emitter).
 *   1  conditional branches whose taken edge is hinted unlikely (COND_BRANCH);
 *   2  throw branches (OP_COND_EXC_*: bounds checks and the like).
 * `[wasm-jit cmpsink]` counts the sites. 0 = off. Not shipped with MEM_MIN (findings g62: no cycles on the N100). V8 14.1
 * still folds some sunk compares (the R311 identity guard's `vtable[slot]` read, findings 2026-12-05), not chased. */
int mono_wasm_jit_cmp_sink = 0;
/* MONO_WASM_JIT_CHA_FB_SLIM: the callvirt in a CHA-guarded inline's fallback block (bb->wasm_cha_fb, tier 2) runs only when the
 * guard's word is set and CHA_MISS_MID did not rescue the receiver, yet as an ordinary compact site it carries devirt arms, the
 * PIC_L0 globals, image dispatch, way 0 and the F9 probe: about a quarter of the hot B4 bodies' wasm on mctick (e114, 2026-12-05:
 * 5.39 MB against 4.02 MB with CHA_TRUST=2). 1 = way 0 inline, then the site's stub; 2 = the stub alone. Either keeps the
 * miss-mid checks, the join and the call. Compact sites only (MONO_WASM_JIT_VSITE_COMPACT); `[wasm-jit chafb] sites=`, and
 * `seen=` counts the virtual sites the emitter met in a fallback (equal on mctick, e117: S3's larger `emitted=` counts guarded
 * inlines that never reach the emitter). The flag is copied across mono_replace_ins's block splits (branch-opts.c).
 * 0 = the full site. */
int mono_wasm_jit_cha_fb_slim = 0;
gint32 mono_wasm_jit_cha_fb_slim_sites;   /* slimmed */
gint32 mono_wasm_jit_cha_fb_slim_seen;    /* virtual call sites in a CHA fallback the emitter met (slimmed or not compact) */
/* MONO_WASM_JIT_CHA_FB_NOGC: AN INSTRUMENT, NEVER A CONFIGURATION -- 1: a call in a CHA-guarded inline's fallback arm
 * (MonoCallInst.wasm_cha_fb_call, marked in method-to-ir.c where the diamond closes) is not an effective GC point
 * (wj_ins_is_effective_gcpoint): no frame, pin or no-GC publication is owed to it. Wrong whenever a collection happens inside
 * such a call while a reference it did not pin is live (mctick takes a fallback ~1.6 times a tick, e113). Built to split g59's
 * CHA_TRUST=2 reading between the fallback as a GC point and its call and join; that reading priced the check instead (see
 * CHA_TRUST), and this arm reads near level against 0 (g61, findings 2026-12-05). `[wasm-jit chafb] ... nogc calls=`. 0 = off. */
int mono_wasm_jit_cha_fb_nogc = 0;
gint32 mono_wasm_jit_cha_fb_nogc_calls;

/* MONO_WASM_JIT_IDHASH, a bit mask (2026-11-17): a virtual call to System.Object::GetHashCode (1) or ::Equals(object) (2)
 * that no profile or receiver class predicts gets System.Object's own method as its guarded-inline target, behind the
 * method-identity guard on its vtable slot (method-to-ir.c, R311 / R329's static form). A receiver whose class does not
 * override it -- an identity hash, ResourceKey under 26.2's TagKey.hashCode -- then runs the inlined
 * RuntimeHelpers.GetHashCode (a lock-word read; C only for an object with no hash yet) or a reference compare, instead
 * of the IC; an overriding receiver fails the slot compare and takes the IC as before. RECV_CLASS cannot reach these
 * sites: its CHA word asks whether ANY loaded class overrides the method, and every record does. Tier 2 only.
 * Why: Object.GetHashCode / Equals were 220 k + 216 k dynamic dispatches a second on the 262n server thread and 336 k +
 * 44 k on the render thread (findings 2026-11-16, levers5 map). mono_wasm_jit_idhash_pred counts the sites given the
 * prediction, mono_wasm_jit_idhash_emitted the guarded inlines emitted for them (`[wasm-jit idhash]`). 0 = off. */
int mono_wasm_jit_idhash = 0;
gint32 mono_wasm_jit_idhash_pred, mono_wasm_jit_idhash_emitted;

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_CLONE's copy (knob comment above): NULL = not handled (no object, not a vector, elements that are value
 * types with references, no memory), which the caller hands to MemberwiseClone. The allocation can collect: what is
 * being cloned stays on this frame of the C stack, which is scanned and pins it, and the copy that follows cannot. */
MonoObject *mono_wasm_jit_clone (MonoObject *obj);
MonoObject *
mono_wasm_jit_clone (MonoObject *obj)
{
	ERROR_DECL (error);
	MonoObject *volatile from = obj;
	MonoVTable *vt;
	MonoClass *ec;
	MonoArray *copy;
	uintptr_t len;
	if (!obj)
		return NULL;
	vt = obj->vtable;
	if (vt->rank != 1 || ((MonoArray *) obj)->bounds)
		return NULL;
	ec = m_class_get_element_class (vt->klass);
	if (m_class_is_valuetype (ec) && m_class_has_references (ec))
		return NULL;
	len = mono_array_length_internal ((MonoArray *) obj);
	copy = mono_array_new_specific_checked (vt, len, error);
	if (G_UNLIKELY (!copy)) {
		mono_error_cleanup (error);
		return NULL;
	}
	mono_array_full_copy_unchecked_size ((MonoArray *) from, copy, vt->klass, len * mono_array_element_size (vt->klass));
	return (MonoObject *) copy;
}

/* MONO_WASM_JIT_ARRAYCOPY's copy (knob comment above): 1 = copied, 0 = not handled (nulls, negative or out-of-range
 * bounds, a multi-dimensional or non-zero-based array, a value type with references, arrays of two different value
 * types, an element the destination does not take exactly), which the caller hands to Array.Copy itself: it copies only
 * where Array.Copy would have copied the same elements and thrown nothing. One vtable for both arrays
 * means one element type, so no element needs a store check; the copy is overlap-safe either way. Registered without a
 * wrapper: it neither allocates nor throws. Two different reference vector types (never the same array) are copied
 * element by element, each value checked AS LOADED and stored with its write barrier. */
int mono_wasm_jit_arraycopy (MonoObject *so, int sp, MonoObject *dobj, int dp, int len);
int
mono_wasm_jit_arraycopy (MonoObject *so, int sp, MonoObject *dobj, int dp, int len)
{
	MonoArray *src = (MonoArray *) so, *dst = (MonoArray *) dobj;
	MonoVTable *vt;
	MonoClass *ac, *ec;
	int esize;
	if (!src || !dst || len < 0 || sp < 0 || dp < 0)
		goto declined;
	vt = so->vtable;
	if (vt->rank != 1 || dobj->vtable->rank != 1 || src->bounds || dst->bounds)
		goto declined;
	if ((gint64) sp + len > (gint64) src->max_length || (gint64) dp + len > (gint64) dst->max_length)
		goto declined;
	if (vt != dobj->vtable) {
		/* Two reference vector types: storable without a check into Object[]; otherwise every element must be null or
		 * exactly the destination's element class (TimSort's Object[] tmp back into the Pair[] it sorts). CHECK WHAT IS
		 * STORED: each element is loaded once, checked, and that value stored -- a scan followed by a bulk copy read the
		 * source twice, so another thread's store in between put an unchecked object into a typed array (review
		 * 2026-12-06). On a mismatch the WHOLE copy goes to Array.Copy, which copies again from the start (the prefix
		 * already written is the same values, or values a racing writer stored) and casts each element; what a failed
		 * Array.Copy leaves in the destination is unspecified. Different vtables are different arrays: no overlap. */
		MonoClass *se = m_class_get_element_class (vt->klass), *de = m_class_get_element_class (dobj->vtable->klass);
		if (m_class_is_valuetype (se) || m_class_is_valuetype (de))
			goto declined;
		if (de != mono_defaults.object_class) {
			MonoObject **sv = (MonoObject **) mono_array_addr_with_size_fast (src, sizeof (gpointer), sp);
			MonoObject **dv = (MonoObject **) mono_array_addr_with_size_fast (dst, sizeof (gpointer), dp);
			for (int i = 0; i < len; i++) {
				MonoObject *v = *(MonoObject *volatile *) &sv [i];
				if (v && v->vtable->klass != de)
					goto declined;
				mono_gc_wbarrier_set_arrayref_internal (dst, &dv [i], v);
			}
			goto done;
		}
		mono_gc_wbarrier_arrayref_copy_internal (mono_array_addr_with_size_fast (dst, sizeof (gpointer), dp),
			mono_array_addr_with_size_fast (src, sizeof (gpointer), sp), len);
		goto done;
	}
	ac = vt->klass;
	ec = m_class_get_element_class (ac);
	esize = mono_array_element_size (ac);
	if (len) {
		if (!m_class_is_valuetype (ec))
			mono_gc_wbarrier_arrayref_copy_internal (mono_array_addr_with_size_fast (dst, esize, dp), mono_array_addr_with_size_fast (src, esize, sp), len);
		else if (!m_class_has_references (ec))
			memmove (mono_array_addr_with_size_fast (dst, esize, dp), mono_array_addr_with_size_fast (src, esize, sp), (gsize) len * esize);
		else
			goto declined;
	}
done:
	if (G_UNLIKELY (mono_wasm_jit_stats))
		mono_wasm_jit_counters [WJC_ARRAYCOPY_FAST]++;
	return 1;
declined:
	if (G_UNLIKELY (mono_wasm_jit_stats))
		mono_wasm_jit_counters [WJC_ARRAYCOPY_DECLINED]++;
	return 0;
}
#endif

/* MONO_WASM_JIT_RECV_CLASS & 8, the emitter arm's verify: is the receiver's class `k` or below it? (i32,i32)->i32.
 * A failure counts and the first eight print the two classes (field reads; both are live). */
int mono_wasm_jit_recv_verify (MonoVTable *vt, MonoClass *k);
int
mono_wasm_jit_recv_verify (MonoVTable *vt, MonoClass *k)
{
	MonoClass *c = vt ? vt->klass : NULL;
	if (c && k && m_class_get_supertypes (c) && m_class_get_idepth (c) >= m_class_get_idepth (k) &&
	    m_class_get_supertypes (c) [m_class_get_idepth (k) - 1] == k)
		return 1;
	if (mono_atomic_inc_i32 (&mono_wasm_jit_recv_wrong) <= 8)
		printf ("[wasm-jit recv] WRONG receiver %s.%s where %s.%s was known\n",
			c ? m_class_get_name_space (c) : "?", c ? m_class_get_name (c) : "?",
			k ? m_class_get_name_space (k) : "?", k ? m_class_get_name (k) : "?");
	return 0;
}

/* MONO_WASM_JIT_PROF_SAMPLE: a tier-1 body's virtual sites hand every Nth dispatch (N = the knob; the receiver's vtable)
 * to the call profile (interp.c mono_wasm_jit_prof_sample_site). Tier 1 is the instrumented tier, as RyuJIT's tier 0 is:
 * without this JIT code reports a receiver only when an inline cache MISSES, so an arm that hits, an arm that never
 * hits and a cache that settled all look alike to the record tier 2 reads. Costs a countdown word per site in tier-1
 * code only. 0 = off.
 * MONO_WASM_JIT_PROF_DECAY: with it > 0, an observation from JIT code is recorded past WJ_PROF_SATURATE, and a
 * record's counts are halved when its total reaches the knob -- the record follows the site instead of freezing on
 * its first 64 receivers. Both need a share bar to act on (MONO_WASM_JIT_PRED_PCT; `margin == total` rejects a site
 * for one foreign receiver). 0 = the freeze. Findings notes 2026-11-12 midday, 2026-11-13.
 * 64 / 128 with PRED_PCT=90 on top of RECV_CLASS=7 (262n Q60, 2026-11-13, n=3 a side, R S3 S3 R S3 R): instructions
 * 75.99 -> 75.91, cycles 93.85 (92.68-95.09) -> 95.34 (95.00-95.97), every range overlapping -- more guarded inlines
 * (virtual-site calls 431 k -> 366 k a tick in the census) and no gain on the tick. Instruments; the decayed record
 * still cannot recycle a megamorphic site's first 8 identities. */
int mono_wasm_jit_prof_sample = 0;
int mono_wasm_jit_prof_decay = 0;

/* For MONO_WASM_JIT_RECV_CLASS: can a receiver that is an instance of `k` dispatch a call to `target`? Only when the
 * target's class is k, above it or below it. TRUE (cannot tell) for an interface's method or a class without supertypes. */
gboolean mono_wasm_jit_recv_compatible (MonoClass *k, MonoMethod *target);
gboolean
mono_wasm_jit_recv_compatible (MonoClass *k, MonoMethod *target)
{
	MonoClass *tk = target ? target->klass : NULL;
	if (!k || !tk || mono_class_is_interface (tk) || mono_class_is_interface (k) ||
	    !m_class_get_supertypes (k) || !m_class_get_supertypes (tk) || m_class_get_idepth (k) <= 0 || m_class_get_idepth (tk) <= 0)
		return TRUE;
	return mono_class_has_parent_fast (k, tk) || mono_class_has_parent_fast (tk, k);
}
/* MONO_WASM_JIT_GI_LATE_RETRY (plan swirling-moore S2): a guarded inline refused AFTER its guard was emitted because the
 * inlinee plus ITS inlines went over the cost cap is retried once with nesting off -- the outer body inlines, its inner
 * calls stay calls -- instead of leaving the guard in front of the full fallback call. 1 = tier-2 compiles, 2 = every
 * tier, 0 = off. R467 found ~23 k such calls per server tick at the block-access methods (getBlockState and friends).
 * Measured as nothing on the tick (R479, j2d/w5): the inner calls it leaves outnumber the one it removes -- near calls
 * +7%, instructions +2.1%, cycles +0.2%. */
int mono_wasm_jit_gi_late_retry = 0;
/* MONO_WASM_JIT_T2_REARM (R332): how many times a tier-2 request released on BUSY give-up is re-armed (0 = retire it). */
int mono_wasm_jit_t2_rearm = 3;
/* MONO_WASM_JIT_T2_SAMPLE_LOOP: 0 = every poll credits its own method; 1 (R335) = loop polls only, an entry poll
 * defers a pending sample to the next back-edge (R348: +10% server cycles); 2 (R355) = both -- an entry poll credits
 * its method and the next back-edge takes a second sample for its own. Mode 2, p78 b t t b on the Minecraft server
 * tick: tier-2 requests +54%, cycles -3.2% (ranges just clear), instructions -2.2% (overlapping). */
int mono_wasm_jit_t2_sample_loop = 2;
/* MONO_WASM_JIT_T2_COLOCATE (R338): 1 keeps automatic co-location running while tier 2 is on (0 = off under tier 2). */
int mono_wasm_jit_t2_colocate = 0;
/* MONO_WASM_JIT_BRANCH_HINTS (R339): emit a metadata.code.branch_hint section for the branches whose direction the
 * emitter knows (poll arms, throws, threw-checks unlikely; the TLAB fast path likely). 2 (R341) adds every IR branch
 * into an out_of_line block and the vcall IC / devirt-guard miss exits. Layout only: V8 moves the unlikely successor
 * out of line, no instruction is added. Minecraft server tick: 1 vs 0 -2.9% cycles/instruction (R339), 2 vs 1 -7.4%
 * P-core cycles (R341, p69, b t t b); soaked in p70 (15 runs, no fault). 0 = no hint section. */
int mono_wasm_jit_branch_hints = 2;
/* MONO_WASM_JIT_MATH_INTRINS (R346): lower System.Math/MathF Sqrt, Floor, Ceiling to the wasm opcode in the JIT
 * (mono_arch_emit_inst_for_method). 0 leaves them as InternalCall calls, which JIT code reaches only through the
 * interpreter: p71 measured that route at 3.9-4.0% of the Minecraft server tick with the knob off and 1.9-2.2% with
 * it on (b t t b), the Math pinvoke path at 0. */
int mono_wasm_jit_math_intrins = 1;
/* MONO_WASM_JIT_ATOMIC_I8 (J1c, the no-AOT plan): intrinsics.c turns 64-bit Interlocked.Read/Increment/Decrement/Add/
 * Exchange/CompareExchange and Volatile.Read/Write into OP_ATOMIC_*_I8 for a wasm-JIT compile, and the emitter lowers
 * them to i64 wasm atomics. 0 leaves them as calls: the icall, which JIT code reaches through the interpreter unless an
 * AOT'd wrapper exists (R326/R328 priced the AOT'd CAS_long / VolatileRead_long at 0.87 + 0.69 M instr per server tick).
 * On with the M3 bundle (MONO_WASM_JIT_CAST_ELIM has the numbers); IKVM_ATOMIC_INLINE needs it. 0 = calls. */
int mono_wasm_jit_atomic_i8 = 1;
/* MONO_WASM_JIT_VCALL_VRET (J1e, the no-AOT plan): lower OP_VCALL2_MEMBASE -- a virtual call whose result is a value
 * type -- instead of bailing the whole caller with "unsupported opcode". A multi-field result goes through the trailing
 * hidden-vret pointer (the internal JIT ABI) on the IC and f-slot routes and through scratch+232 on the residual; a
 * single-field one comes back as its scalar and is stored through the result temp. The AOT routes are skipped for a
 * hidden-vret site (the native ABI puts the vret FIRST), and Delegate.Invoke sites still bail. With IKVM.ByteCode off
 * AOT it is what keeps its readers JIT'd: 0 left 106 methods interpreted and cost the Minecraft server tick +4.0%
 * instructions (R377 batch 19, n=2 per arm); 1 (with DIRECT_DEPS 512) reads inside M2's own range (batch 25,
 * A B C D D C B A, n=2). 0 = bail the caller, as before. */
int mono_wasm_jit_vcall_vret = 1;
/* MONO_WASM_JIT_DIRECT_DEPS (R377): the most distinct f-slots one body may call directly (devirt arms and direct calls,
 * each an admission dependency); one more fails the compile with "too many direct dependencies". At 128,
 * IKVM.ByteCode's Instruction.TryMeasureInstruction -- a switch over ~200 opcodes' TryMeasure -- never compiles once
 * IKVM.ByteCode is off AOT, and its ~200 callees are entered interp->JIT 3.3 M times a run (R377); 512 lets it compile.
 * At most MONO_WASM_JIT_MAX_DIRECT_DEPS (mini.h). */
int mono_wasm_jit_direct_deps = 512;
/* MONO_WASM_JIT_ICALL_AOT (J1a, the no-AOT plan): a direct call to an InternalCall takes the inline-AOT route to the
 * icall's AOT-compiled managed-to-native wrapper (interp.c wj_icall_aot_target) instead of the residual, which enters
 * the interpreter to run that wrapper's IL. 1 since 2026-11-16 (262n Q60 hwrun, server thread, build 29, 2026-11-16, alone n=2 against defaults n=3 (97.80-97.92 M cycles), runs/2026-11-16-levers5):
 * cycles 96.20 (95.99-96.41) -1.7%, instructions -2.2%; the render thread's interpreter door for icalls 178 -> 4,128 a
 * second through AOT instead (2026-11-16 role census). */
int mono_wasm_jit_icall_aot = 1;
/* MONO_WASM_JIT_PINVOKE_AOT (G5, findings M48): a direct call to a P/Invoke takes the inline-AOT route to the P/Invoke's
 * AOT-compiled managed-to-native wrapper, as MONO_WASM_JIT_ICALL_AOT does for an icall, instead of the residual. jbox2d's
 * System.nanoTime -> Stopwatch.GetTimestamp inlines down to Interop.Sys.GetTimestamp, which the residual ran 344 k times in
 * a stats run (`[wasm-jit iroute top] ... aot-backed pinvoke emit=aot-target-at-emit`): 14.3 us a step against TeaVM's
 * 3.6. A P/Invoke whose wrapper the AOT image left out keeps the residual. jbox2d (R440 protocol, one binary, knob only, n=3
 * a side, 2026-11-25, findings M52): 0.4086 -> 0.3995 ms/step (-2.2%, disjoint); residual calls 492 k -> 141 k in a stats run.
 * 0 = off. */
int mono_wasm_jit_pinvoke_aot = 1;
/* MONO_WASM_JIT_LDADDR_ARG (R377): an address-taken scalar ARGUMENT (ldarga, e.g. Unsafe.As<TEnum,int>(ref value) in
 * Enum.IsDefined<TEnum>) is homed in an addr-frame slot the prologue fills, a reference or byref one in its ref slot, instead of
 * failing the compile with "ldaddr of arg local". */
int mono_wasm_jit_ldaddr_arg = 1;
/* MONO_WASM_JIT_TRACE_COMPILE=1 (R376, diagnostic): print "[wasm-jit] compile-begin <ns>.<class>:<method>" as each
 * wasm-JIT compile starts (mono_wasm_force_compile). */
int mono_wasm_jit_trace_compile = 0;
/* MONO_WASM_JIT_AGGR_INLINE_BLOCKS (R376): a wasm-JIT compile honours [AggressiveInlining] only while it has at most this
 * many basic blocks (method-to-ir.c wj_aggr_inline). Without a bound the no-AOT build never finished compiling
 * IKVM.ByteCode Instruction.TryRead (121,577 blocks into mono_optimize_branches). The largest method that got
 * through that pass in the same trace had 5,834. 0 = no bound. */
int mono_wasm_jit_aggr_inline_blocks = 3000;
/* MONO_WASM_JIT_T2_MAX_BODY (R349): largest tier-2 module, in bytes, the emitter will hand to V8; a bigger one fails
 * permanently and the method keeps its tier-1 body (or takes the tier-1-policy downgrade). 0 = no cap. 104 KB takes
 * ServerWorld.tick's strict body (100.6 KB) once VSITE_COMPACT shrinks virtual sites: all five server giants then reach
 * tier 2 at no measured memory cost (R464). 160 KB costs +551 MiB of TurboFan zones (R450, R460); 256 KB with
 * MONO_WASM_JIT_COALESCE_BIG=5 still costs the FO pack +970 MiB (2026-11-12, one run): the bodies in a try. */
int mono_wasm_jit_t2_max_body = 106496;
/* MONO_WASM_JIT_T1_MAX_BODY: the same cap for a body compiled at the ordinary policy (tier 1 and the tier-2
 * downgrade); a bigger one fails permanently and the interpreter runs the method. 0 = no cap. Both V8 tiers keep
 * per-control-structure state sized by the function's locals (wasm/baseline/liftoff-compiler.cc `Control.label_state`,
 * wasm/turboshaft-graph-interface.cc block phis), and an EH method declares one local per vreg, so compile memory grows
 * faster than the body: on the FO pack (262u, 2026-11-12, one run) ExpressionParser.expression (179,630 B) took 445 MiB
 * of Liftoff zone and 995 MiB of TurboFan's, SnbtGrammar.createParser (200,040 B) 463 and 333, and PartitionAlloc
 * never returns that address space (findings note "why the FO pack holds ~10 GiB"). Unmeasured as a knob. */
int mono_wasm_jit_t1_max_body = 0;
/* MONO_WASM_JIT_NCE_FLOW, bits (null-check elimination past what MONO_WASM_JIT_NCE does inside one block). 1: a store
 * through a base no longer forgets that the base is non-null. 2: each block starts with the facts every predecessor
 * ends with (wj_nce_flow, a forward must-analysis; blocks entered by something the CFG does not show start empty, so
 * it holds in methods with clauses). 4: the gate for 2 -- a check dropped on an incoming fact is replaced by a test
 * that reports a null (`[wasm-jit nce] VIOLATION`, must never print). The deleted dominator mode carried only
 * never-written vregs in clause-free methods and was measured on jbox2d alone.
 * 26.2 (2026-11-13, build 12): at 3, 32% of tier 2's null-check sites are dropped on an incoming fact (16,434 of
 * 52,005; 17% more on a same-block one), bit 4 reports no null over jbox2d, 262n, 262u and mcsr -- and the server tick
 * does not move: Q60, n=3 an arm interleaved, cycles -0.3%, instructions -0.2%, overlapping. V8 already folds a branch
 * whose condition a dominating branch tested (compiler/turboshaft/wasm-optimize-phase.cc: BranchEliminationReducer
 * with ValueNumberingReducer), so a repeated `v == 0` on the same value costs wire bytes, not instructions. Stays 0:
 * an instrument (the census) and a byte saver, not a speed lever. */
int mono_wasm_jit_nce_flow = 0;
gint32 mono_wasm_jit_nce_violations;

/* MONO_WASM_JIT_CAST_DIAG: a castclass the JIT checks inline raises through mono_wasm_jit_raise_cast (object, class)
 * from its own taken arm instead of branching to the method's shared InvalidCastException block, so
 * `[wasm-jit castfail]` reads site=jit-cast with both classes, the state the check read and the isinst recheck. The
 * shared block's site=jit-raise has neither operand, and R302's diagnostic only ever named the interpreter's and the
 * icalls' casts. mono_decompose_typecheck marks each check of a castclass with a tagged OP_DUMMY_USE of the object
 * ahead of the check's compare (type-checking.c); nothing with a dreg sits between the two, so the object's local is
 * intact at the raise. Left alone: casts in shared-generic code (the class is not a constant), unbox, and the
 * castclass-with-cache wrapper. 0 = off: with it off the IR and the emitted bytes are what they were. */
int mono_wasm_jit_cast_diag = 0;
gint32 mono_wasm_jit_cast_diag_sites;
/* MONO_WASM_JIT_CAST_CENSUS (a diagnostic; type-checking.c wj_cast_census_classify): 1 = before decomposing a compile's
 * castclass / isinst, classify each by what could remove it -- the source's static class proves it (RyuJIT's import-time
 * fold), a dominating castclass of the same single-definition value proves it (RyuJIT's assertion propagation), a
 * same-block reload of the same field after such a cast, or none of them -- and by where the source came from (an IKVM
 * erased `modopt` field / parameter / return, a call, a load, a local), and count each site's executions with an
 * absolute-address counter emitted ahead of the check. Every dump prints the sites that ran since the previous one
 * (WASM_JIT_CAST lines). 0 = off: the IR and the emitted bytes are unchanged. */
int mono_wasm_jit_cast_census = 0;
/* MONO_WASM_JIT_CAST_ELIM (plan abstract-hatching-stearns L0), a bit mask over the census's classification (computed
 * whether or not the census itself is on): 1 = a castclass / isinst whose source's static class proves it (STATIC)
 * becomes a move; 2 = one proven by a dominating castclass of the same single-definition value (DOMINATED) likewise;
 * 4 = verify: those checks stay, preceded by an isinst of the same class whose failure on a non-null value adds to
 * WJC_CAST_ELIM_BAD's run-time word (must read 0); 8 = a source with several definitions every one of which proves the
 * class (MULTI: its static class as for STATIC, a null constant, or a multi-definition value that proves in turn; an
 * argument's incoming value counts, cycles through loops are the greatest fixpoint) likewise; 16 = AN INSTRUMENT, NEVER A
 * CONFIGURATION: a check whose only failing definitions sit in cold blocks (SINK: a guarded inline's fallback) is dropped
 * too -- unsound when the fallback returns another class, there to price moving the check into the fallback (with 4 it
 * is verified instead); 32 = a SINK castclass gets its check right after each failing definition in a cold block, where
 * nothing observable lies between that definition and the check (type-checking.c wj_md_sink walks the way), and becomes a
 * move; isinst is never moved; 64 = the classes above also come from an array element (its array's element class: array
 * stores are checked) and from an Unsafe.As<T> anywhere (the API's contract: the result is a T; IKVM_LAZY_VERIFY_STORES
 * reads an erased field so, every store into it checked against T), where the walk passed through to the source before
 * (in Java code IKVM compiled only, until 2026-12-08); 128 = a
 * multi-definition source whose definitions that do not prove the class (an argument's incoming value included) cannot
 * reach the cast (a forward walk that stops at every definition; methods with clauses refused) counts as MULTI: IKVM's
 * generation 2 casts an erased parameter at entry, stores it back, and casts it again at each use. RELOAD
 * and FINAL are census categories only: a racing writer can change a re-read field between two reads, so they are not
 * eliminated.
 * Default 235 (1 | 2 | 8 | 32 | 64 | 128) since 2026-12-04 (findings e68-e76, g34, g36): against 43, within one binary, as
 * the bundle with CAST_IC=3 below, jbox2d on the N100's core -1.9% cycles (R440, n=4 a side, disjoint: 2.614 -> 2.565 M a
 * step; 70 k -> 38 k type checks a step, the DynamicTree casts of array elements, VERIFY_STORES reads and an erased
 * parameter re-cast at each use), mcgen level (bits) and -1.8% with CAST_IC, mctick level (bits; its remaining checks are
 * generic-erasure casts Java requires) and -1.6% with CAST_IC; on the M4 jbox2d -1.7% (n=4, disjoint), mctick -2.0%
 * (n=2). Verify (bit 4) read 0 on all three benches; the game gate, 262u x6 and the fault gate 8 / 8 clean. Bit 128's
 * walks are bounded per compile: unbounded, a 5,049-block client method (LayerDefinitions.createRoots) classified for
 * over 20 s inside a GC-unsafe compile and timed out a stop-the-world at 262u boot (e72-e76).
 * 43 (1 | 2 | 8 | 32) from 2026-12-03 (findings e49-e61, g26-g28). Under lazy linking mcgen runs 2.5x eager's checks
 * (IKVM's casts of erased values); per chunk MULTI covers ~0.8 M and the sink ~1.1 M of ~10 M. Against 3, within one binary:
 * mcgen on the N100's core -3.1% and -1.2% cycles in two batches (n=2 each), on the M4 -3.5% (n=3, overlapping); mctick
 * -1.7% / +0.1% (N100, n=2 / n=3) and +1.0% (M4, overlapping); jbox2d level on both. MULTI alone is level. Verify modes
 * (bit 4) read 0 on mcgen, mctick and two 262n game sessions; the game gate and 20 game runs, the fault gate 8 / 8 (one
 * sgen fault in the 20, at the background rate). M4 (2026-11-22, findings M3): 3 was promoted in a bundle with
 * CLASS_RECORD=3, NEWARR_INLINE, INLINE_TRIVIAL=16, ATOMIC_I8, INLINE_CAST_DISCOUNT and IKVM's ATOMIC_INLINE /
 * GETCLASS_INLINE / CAST_MEMO: mctick 19.59 -> 18.64 M cycles a tick (-4.8%, n=3 a side, disjoint). 0 = off. */
int mono_wasm_jit_cast_elim = 235;
/* MONO_WASM_JIT_CAST_IC (type-checking.c wj_cast_ic_probe): a tier-2 check against an INTERFACE first compares the object's
 * vtable with a per-site word holding the last vtable that passed, and on a match skips mono's test (the vtable's
 * max_interface_id, its interface bitmap pointer, a byte of the bitmap: three dependent loads into per-class metadata);
 * a miss runs that test and stores the vtable after a pass. 1 = castclass, 2 = isinst. jbox2d's TimSort casts every
 * compared element to Comparable (System.IComparable), 12.8 k a step (findings e68). Default 3 since 2026-12-04: mctick on
 * the N100's core -1.6% cycles and -6% L1D misses (n=2 a side, both runs below both: the interface checks' metadata loads
 * missed there), jbox2d level, mcgen -1.8% with CAST_ELIM 235 (findings g34, g36); positive control runs/2026-12-03-cic
 * (a non-implementing class after the word holds an implementing one: ClassCastException / false, as HotSpot). 0 = off. */
int mono_wasm_jit_cast_ic = 3;
gint32 mono_wasm_jit_cast_elim_bad;   /* bumped by verify-mode code (bit 4), read by the stats dump */
const char mono_wasm_jit_cast_note_tag [] = "wj-cast-note";

/* MONO_WASM_JIT_CAST_UNFINISHED: a castclass or isinst whose class is a TypeBuilder's that CreateType has not completed
 * is checked at run time, through the castclass / isinst with-cache wrappers, instead of inline. The inline check of
 * a non-final class compares the object's supertypes [idepth - 1] with the class and bakes that index when the method
 * is compiled (type-checking.c mini_emit_castclass_inst, mini_emit_isninst_cast_inst). IKVM defines a dynamic type with
 * no parent and sets it only when the class is finished (RuntimeByteCodeJavaType: DefineType, then SetParent in
 * FinishImpl), so until then the class's shell sits directly under System.Object and its depth is 2 whatever it will
 * be. Resolving the type token normally finishes the class first; but when that finish fails -- IKVM refuses one made
 * from its relink drain (RelinkDrainRefusal) and one re-entered on the thread already finishing the class's parent
 * ("Recursive finish attempt") -- mono_reflection_resolve_object drops the error and hands back the shell (sre.c: "we
 * still have a valid shell klass that's usable for type identity"). A body compiled then fails the cast of every real
 * instance for as long as it lives, and answers isinst with false. The run-time check reads the class as it is when
 * the cast executes. Every such site is counted and the first 32 named at either knob value
 * (`[wasm-jit cast-unfinished]`, `unfinished_sites=` on the castfail stats line). 0 = the inline check for every class.
 * Evidence (findings notes of 2026-11-13 23:10 and 2026-11-14, runs/2026-11-13-castdiag): the `site=jit-raise`
 * InvalidCastException of 2026-11-12/13 in ChunkMap.getVisibleChunkIfPresent -- in both faulting capture runs the body
 * that raised reads supertypes [1] for ChunkHolder and 19 other bodies read supertypes [3]; no class is read at two
 * depths in four clean capture runs (depthscan.py). tests/unfinished-sig.jar (a cast compiled while only nulls flow,
 * then the first instance; HotSpot -5997673904696311073), 2026-11-14, build 20: with the state forced by a resolver
 * switch that is not in the tree (scratchpad/state/patches/cast-unfinished-control.patch) knob 0 fails 2 of 2
 * (1,200,000 failed casts each, `recheck: isinst NOW SUCCEEDS`) and knob 1 passes 2 of 2; with nothing forced and
 * MONO_WASM_JIT_T2=0, 25 interleaved rounds, the state arose in 5 knob-0 runs and all 5 failed, and in 4 knob-1 runs
 * and none did. With tier 2 on it arose in 3 of 20 knob-0 runs and none failed: a tier-2 body compiled after the
 * finish took the calls. Not measured: the tick. */
int mono_wasm_jit_cast_unfinished = 1;
gint32 mono_wasm_jit_cast_unfinished_sites;
void mono_wasm_jit_nce_violation (const char *where);
void
mono_wasm_jit_nce_violation (const char *where)
{
	if (mono_atomic_inc_i32 (&mono_wasm_jit_nce_violations) <= 16)
		printf ("[wasm-jit nce] VIOLATION: null where every predecessor proved non-null: %s\n", where ? where : "?");
}
/* MONO_WASM_JIT_SPARSE_DISPATCH: 1 = a body in the dispatcher form (every method with clauses, and whatever the
 * structured planner refuses) lists in its br_table only the blocks something dispatches to (the note at the table in
 * mono_wasm_emit_method). d8 on captured bodies with the table's other entries pointed away (2026-11-12,
 * runs/2026-11-12-fomem/d8, an upper bound: the rewrite also cut the handlers off): GlCommandEncoder.trySetup 21 of
 * 1,009 labels dispatched to, TurboFan x86 223,600 -> 160,284 B, stores to frame slots 3,569 -> 688, loads 5,511 ->
 * 2,589, compile 1,280 -> 462 ms, zone 200 -> 146 MB; Minecraft.runTick 4 of 469, 174,560 -> 143,272 B;
 * ExpressionParser.expression 5 of 2,145, 403,308 -> 278,884 B, zone 1,043 -> 512 MB.
 * In the game (2026-11-13, build 10, with MONO_WASM_JIT_COALESCE_BIG=5; findings note of 00:30 and the one after):
 * 26.2 server tick, Q60, n=3 an arm interleaved, against the defaults: -3.7% cycles (93.03-93.37 against 95.06-98.88 M
 * a tick), -6.7% instructions, -18.2% stores, all three ranges disjoint; COALESCE_BIG=5 alone -0.9% / 0.0% / -4.0%,
 * overlapping. 262n: 1,051 dispatcher bodies, 5,505 of 79,495 labels in their tables, miss 0. V8 on the FO pack:
 * TurboFan compiles of 64 MiB and more 19 -> 2, total TurboFan time 46 -> 30 s. Peak VmData with both: 262n 6,990 /
 * 7,132 MiB (defaults 7,910), 262u with MONO_WASM_JIT_T1_MAX_BODY=180000 7,982 / 7,923 (9,964). jbox2d checksum holds
 * (34 bodies, 143 of 1,552 labels). 1 since 2026-11-13, with MONO_WASM_JIT_COALESCE_BIG=5: 14 runs with both on
 * (262n, 262u, mcsr) without a fault, mcsr's peak 6,534 / 6,536 MiB against 7,490. */
int mono_wasm_jit_sparse_dispatch = 1;
/* MONO_WASM_JIT_MAX_COMPILE_MB: a body whose compile V8 is estimated to need more than this many MiB for
 * (wj_compile_mem_estimate, fitted to V8's own figures) fails permanently, at either tier: a tier-2 body keeps its
 * tier-1 one, a tier-1 body is left to the interpreter. 0 = no such cap. It is the cap MONO_WASM_JIT_T2_MAX_BODY and
 * MONO_WASM_JIT_T1_MAX_BODY approximate by bytes. FO pack (262u, 2026-11-12, one run an arm): 256 refused
 * ExpressionParser.expression and LayerDefinitions.createRoots, peak VmData 10,061 -> 9,422 MiB and the boot marks
 * did not move; with MONO_WASM_JIT_COALESCE_BIG=1 8,622. The estimate's limits are at wj_compile_mem_estimate: under
 * COALESCE_BIG bit 4 it refuses nothing at 256 and is not a reason to raise the tier-2 byte cap. With the defaults of
 * 2026-11-13 (COALESCE_BIG=5, SPARSE_DISPATCH) neither this nor MONO_WASM_JIT_T1_MAX_BODY buys the FO pack anything:
 * 7,998 / 7,925 MiB without a cap, 7,982 / 7,923 / 8,177 with T1_MAX_BODY=180000. */
int mono_wasm_jit_max_compile_mb = 0;
/* MONO_WASM_JIT_COALESCE_BIG, bits. 1: the local coalescer also runs on a method past its dataflow bound (nbb x nvreg /
 * 32 > 65,536 words), through wj_coalesce_ranges_big, and its slot allocator reuses slots past its 256-slot scan.
 * Without it a big method declares one wasm local per vreg -- SnbtGrammar.createParser 6,309 locals over 7,785 control
 * structures -- and V8's compile memory follows locals x structure (wj_compile_mem_estimate). 2: bit 1, and the
 * ranges are computed both ways on every method inside the bound, counting the methods where they differ
 * (`[wasm-jit coalesce-big] verify_fail`, which must read 0). 4: a method with clauses shares the locals of the vregs
 * that never leave one block (the `pin` note at wj_coalesce_ranges_big); without it such a method shares nothing.
 * FO pack (262u, 2026-11-12, one run an arm, all verdict ok): peak VmData 10,061 MiB at 0, 8,971 / 8,979 / 9,143 at
 * 7 / 5 / 5; Liftoff compiles of 64 MiB and more 31 -> 0 (largest 445 -> 62 MiB), TurboFan's 25 -> 19 (it does not
 * follow the locals in a body with clauses). Bit 2 over that run: 34,845 methods compared, 0 differing; 31 methods
 * took the big path, 1,433 the clause path. jbox2d checksum holds at 7. Alone it does not move the tick, and in a
 * dispatcher body shared locals make TurboFan's code BIGGER (every one differs at every label: trySetup 223,600 ->
 * 281,916 B), so bit 4 goes with MONO_WASM_JIT_SPARSE_DISPATCH, where the numbers for the pair are. 5 since
 * 2026-11-13. Bit 4 has no reference to be checked against the way bit 2 checks bit 1: what stands behind it is the
 * `pin` argument and the runs. */
int mono_wasm_jit_coalesce_big = 5;
/* MONO_WASM_JIT_EH_REC (R353): an EH method keeps its IL_STATE LMFExt in a record inside its OWN C-stack frame and
 * links/unlinks it inline, instead of calling mono_wasm_jit_enter_island / leave_island (interp.c, WjEhRec). p75, b t t b
 * on the Minecraft server tick: the island helpers 2.98 -> 0.08 M instr/tick, all instructions -3.6%, calls -9.6%;
 * cycles unresolved on that instrument (the helpers were ~1 M cycles/tick). 0 = the island calls. */
int mono_wasm_jit_eh_rec = 1;
/* MONO_WASM_JIT_EH_SLIM: the record's push and pop without the parts nothing reads (emitter EMIT_EHREC_PUSH / _POP,
 * interp.c WjEhRec). With 1:
 *  - the push leaves the ext's unused plain-LMF words (lmf_addr, method) unwritten, and writes the entry block's IL
 *    offset where it wrote -1, so the entry block's own store goes;
 *  - nothing publishes mono_wasm_jit_cur_island_il_state: the landing pad hands its record to
 *    mono_wasm_jit_eh_dispatch_rec, so the record's `prev` and the exit's restore go;
 *  - the finally-save depth is not sampled at entry: a finally / fault dispatch records it in the record and sets bit 0
 *    of the record's previous_lmf, which the exit already loads, and only a marked record's exit calls the trim;
 *  - the LMF head is read and written at s.b + WJ_SCRATCH_LMFHEAD_SLOT, one load, where the mirror took three.
 * Needs MONO_WASM_JIT_EH_REC. 0 = R353's push and pop. Sound on every gate and not shown to pay: 262n Q60 n=3 a side
 * overlaps on every counter, and the store drop the emitter implies was not seen in getBlockState (findings note
 * 2026-11-13 14:10, unexplained). */
int mono_wasm_jit_eh_slim = 0;
/* MONO_WASM_JIT_EH_JTAB (plan zany-beacon E0): where exception pass 1/2 read a JIT EH frame's clauses. 0 = the
 * interpreter's jinfo for the method, found through the record (today's path); bit 1 = the JIT's own clause table for the
 * compiled body (interp.c mono_wasm_jit_ehjt_frame), the foundation for inlining methods with clauses, whose clauses the
 * interpreter never had; bit 2 = compare the two answers, counting disagreements in [wasm-jit ehjt]; bit 4 = a wrong
 * table (every frame unprotected), the compare's negative control -- 6, never with bit 1. Needs MONO_WASM_JIT_EH_REC
 * (records carry the table). */
int mono_wasm_jit_eh_jtab = 0;
/* MONO_WASM_JIT_EXC_PIN: the JIT raise paths (interp.c raise_corlib / throw) pin the exception from before exception
 * pass 1 until the landing pad's pinned thrown_exc handle holds it -- otherwise only C locals hold it, which sgen does not
 * see on wasm, while pass 1 can reach a GC. A rooting fix, so on; 0 is the positive control. 2026-11-05, 1.16.1 boots
 * with a 2 MB nursery (shipped 64 MB): 0 -> mono-assert class-accessors.c:90 in 3 of 5, 1 -> 0 of 5 (two of them with a
 * collection inside the window); findings log, round B2. */
int mono_wasm_jit_exc_pin = 1;
/* MONO_WASM_JIT_EH_INLINE (plan zany-beacon E1): inline methods with exception clauses, importing their clauses into
 * the root (method-to-ir.c WjEhInst). A bitmask: 1 = finally/fault callees, 2 = catch callees, 4 = a root without
 * clauses of its own may gain them (it then pays the EH record and loses the clause-free emitter paths), 8 = tier 1
 * too, 32 = cold handlers (an inlinee's catch/fault handler IL is not charged to its inline size or cost, and calls in
 * it are not inlined), 64 = the negative control: inlinee clauses left out of the runtime table (tests only; it must
 * change an EH corpus's checksum), 128 = the size gates (the ordinary limit and S2's hot-site raise) weigh an EH
 * callee's HOT bytes (method-to-ir.c wj_il_eh_hot_size), and S2's hot-site limit may come from the EH frequency (S2's,
 * continued through guarded inlines) where S2 has none; with 32 the code only a handler reaches (IKVM's Java catch body,
 * after the clauses) is cold too, 256 = with 4, a root without clauses gains them only at a site of
 * >= EH_INLINE_ROOT_PCT calls per 100 root entries (the EH frequency). Needs EH_JTAB bit 1 and EH_REC (mini.c). */
int mono_wasm_jit_eh_inline = 0;
/* MONO_WASM_JIT_EH_INLINE_ROOT_PCT: EH_INLINE bit 256's threshold, calls of the EH callee per 100 root entries. Below
 * 100: a one-call site reads just under 1.00 (the root's entry is counted before the site; findings log 2026-11-06). */
int mono_wasm_jit_eh_inline_root_pct = 90;
/* MONO_WASM_JIT_EH_INLINE_MAXCL: the most clauses a root may hold with its inlinees' added */
int mono_wasm_jit_eh_inline_maxcl = 32;
/* MONO_WASM_JIT_AOT_BYREF (R356): the emitter's inline direct-AOT call also takes callees with byref PARAMETERS (the
 * ByteCodeHelper volatile/CAS helpers IKVM emits for every Java volatile/atomic access), instead of routing them
 * through the JIT->interp residual. p79 b t t b, server tick: the residual route 1.99 -> 0.58 M instr and 2.18 ->
 * 1.13 M cycles per tick, calls -3.8%, totals -0.7% (inside the spread). 0 = route them through the residual. */
int mono_wasm_jit_aot_byref = 1;
/* MONO_WASM_JIT_AOT_STATIC_UNBOX (R356): the same gate ignores need_unbox_trampoline for a callee without `this`. p80
 * b t t b, server tick: the residual route 0.92/0.69 -> 0.13/0.15 M instr and 1.44/1.20 -> 0.33/0.30 M cycles per tick. */
int mono_wasm_jit_aot_static_unbox = 1;
/* MONO_WASM_JIT_T2_UNIT (Track C, tier-2 units; scratchpad/wj/track-c-brief.md): 2 = supply census only -- classify
 * each tier-2 root's remaining direct callees ([wasm-jit t2u]); nothing about the emitted code changes. */
int mono_wasm_jit_t2_unit = 0;
/* MONO_WASM_JIT_LAZY_NOGC: credit a pool slot no-GC when a no-GC callee is registered at it, admitting that callee for
 * real instead of trusting its stub (0 = never credit a pool slot, the R361 m1 shape). */
int mono_wasm_jit_lazy_nogc = 1;
/* MONO_WASM_JIT_NOGC_KEEP (findings M91): a grouped member's batched re-registration keeps no_gc when the old AND the new
 * body are no-GC, instead of clearing it. Cleared, wj_lazy_dep_needs_real stops naming a credited pool slot, admission
 * leaves its stub to callers compiled crediting it, and the stub's bind (a GC-safe instantiation) collects under their
 * unpinned references. Never 0 -> 1 before a full registration (the group still holds the old body). 0 = the old clear.
 * A hole found by reading the code, not by a fault: its ungated `[wasm-jit nogc]` event fired 0 times in 24 mctick runs (M91
 * e12). M91's heap corruption was sgen's card clear (MONO_GC_CARD_XCHG, sgen-cardtable.c). */
int mono_wasm_jit_nogc_keep = 1;

/* The vtable slot a METHOD-identity guard may test for a call to `base`, -2 for an interface method (its slot
 * is receiver-dependent), -1 otherwise. Plain field reads only: this runs inside the compile section, where a
 * metadata operation must not be added (CLAUDE.md). base->slot is final once the declaring class's vtable
 * exists, and a generic or inflated method is refused because its slot is not the one klass->vtable holds. */
int
mono_wasm_jit_mid_slot (MonoMethod *base)
{
	if (!base || !(base->flags & METHOD_ATTRIBUTE_VIRTUAL) || base->is_inflated || base->is_generic)
		return -1;
	if (mono_class_is_interface (base->klass))
		return -2;
	if (!m_class_get_vtable (base->klass) || base->slot < 0)
		return -1;
	return base->slot;
}
/* MONO_WASM_JIT_INLINE_LEAF: IL-byte limit for inlining a CALL-FREE callee, above mono's 20; 0 = off. See
 * mono_method_check_inlining_limit in method-to-ir.c. 64 is the value R292/R299 timed; it was not swept. */
int mono_wasm_jit_inline_leaf = 64;
/* MONO_WASM_JIT_DEADSET: consult the freed-method set (mono_wasm_jit_note_method_freed) before any site
 * dereferences a RETAINED MonoMethod *. On: it is the fix for the island-DFS asserts (R290). 0 = the A/B. */
int mono_wasm_jit_deadset = 1;
/* MONO_WASM_JIT_RETIRE_FREE: 0 = never free a retired registry payload (leak it). A DIAGNOSTIC, the
 * use-after-free discriminator for the reclamation scheme above wj_reclaim_retired. */
int mono_wasm_jit_retire_free = 1;
/* MONO_WASM_JIT_RETIRE_GUARD (R470): module bytes are retired only while the registry publishes them (wj_bytes_live_*);
 * a retire of a buffer that is not published -- already retired, so a SECOND g_free of memory the allocator may have
 * handed to someone else -- is refused and counted as WJC_RETIRE_DUP, i.e. leaked. 0 = the unguarded A/B. */
int mono_wasm_jit_retire_guard = 1;
/* MONO_WASM_JIT_B4_SECTION (R470): the re-emit drainer frames B4 groups only while holding the compile section
 * (interp.c wj_compiling), the one writer lock every other registry writer holds; a busy section skips the visit.
 * 0 = the drainer frames unserialized, as R443-R469 shipped. It restores R320's single-writer assumption; it is NOT
 * the module-corruption fix -- 0 and 1 both corrupted, with no double retire caught either way (R470). */
int mono_wasm_jit_b4_section = 1;
/* MONO_WASM_JIT_AOT_ENTRY: 0 = the jiterpreter's interp-entry trampolines never forward AOT callers
 * straight into a JIT f-slot, so every AOT->JIT entry takes the C interp_entry boundary. A DIAGNOSTIC
 * (it was once this switch's A/B baseline, then made unconditional); see mono_jiterp_wasm_jit_entry_ok. */
int mono_wasm_jit_aot_entry = 1;
/* MONO_WASM_JIT_REUSE_RESET: when a JS worker is taken up by a new pthread, demote or revert every table entry
 * that assumed the previous pthread (mono_wasm_jit_worker_reuse). 1 is the fix (R293); 0 only counts -- a
 * DIAGNOSTIC control, not a supported configuration. */
int mono_wasm_jit_reuse_reset = 1;
/* MONO_WASM_JIT_EDGE_SAMPLE: call-edge sampling period in ms, 0 = off (mono_wasm_jit_safepoint_poll_entry). */
int mono_wasm_jit_edge_sample = 0;
/* MONO_WASM_JIT_ENTRY_ADOPT: a worker adopts interp-entry trampolines another worker created (R293c,
 * mono_jiterp_entry_adopt_info). UNSAFE as built: 4 of 5 runs with it on failed (signature-mismatch traps
 * inside a trampoline, foreign_scratch back), 0 of 3 with it off (R293e). Kept for the diagnosis. */
int mono_wasm_jit_entry_adopt = 0;
int mono_wasm_jit_vcall_ways = 1; /* MONO_WASM_JIT_VCALL_WAYS: N-way inline vcall f-slot IC. Clamped [1,8].
 * DEFAULT 1, and that is measured, not conservative: on the plateau instrument (Minecraft, 2026-08, no-walk,
 * 240s cooldown per arm) 4 -> 2 -> 1 improves MONOTONICALLY -- 4 vs 1 is fps 23.7 -> 26.0, msFrame 42.2 -> 38.5 ms,
 * p90 49.7 -> 45.5 ms. Each way adds a guard to EVERY dispatch (~350M per in-game window) to catch misses that
 * are ~1% of that traffic, and MethodHandle/delegate stubs carry the chain unrolled (an `object(object)` MHC
 * adapter measured 1648 B at 4 ways). ic_autosize can only shrink a site the interpreter observed, and
 * runtime-generated stubs never are, so they keep the full width. Costs world generation ~9%. */
int mono_wasm_jit_vcall_aot_ways = 1; /* MONO_WASM_JIT_VCALL_AOT_WAYS: N-way inline AOT-vcall IC. Clamped [1,8].
 * DEFAULT 1. ways>1 is what makes the emitter emit the outlined `vcall_aot_pic_lookup` helper call at every
 * AOT-IC site, and an outlined call on a dispatch path costs more here than the code it saves. Measured vs 4
 * (Minecraft plateau, 2026-08, 2 rounds): p90 -12.8%, mean frame -12.0%, fps +13.6%. Costs boot: classload
 * +5.0%, resources +7.1% -- fewer ways means more misses while receivers are still being discovered. */

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_CHA_FLIP_WAIT (the knob's comment): class setup's hook, under the loader lock, before the vtable is
 * published. Runs only on a thread in RUNNING state; anything else is counted as skipped. */
static void
wj_cha_flip_wait (MonoClass *klass, int ndeps)
{
	extern gint32 mono_wasm_jit_rendezvous_barrier (void);
	extern int mono_wasm_jit_hook_wait_kind (gint32 epoch, int timeout_ms, int flip);
	extern int mono_wasm_jit_compiling_here_get (void);
	MonoThreadInfo *self = mono_thread_info_current_unchecked ();
	gint64 t0, us, mx;
	gint32 ep, n;
	int to;
	if (mono_wasm_jit_cha_dep && !mono_wasm_jit_cha_flip_wait && ndeps == 0) {
		if (mono_atomic_inc_i32 (&mono_wasm_jit_cha_flipw_n [3]) <= 16)   /* no guard-free body depends on what flipped */
			printf ("[wasm-jit chaflip] %s%s%s: no dependent body, no wait\n", m_class_get_name_space (klass),
				*m_class_get_name_space (klass) ? "." : "", m_class_get_name (klass));
		return;
	}
	if (!self || mono_thread_info_current_state (self) != STATE_RUNNING) {
		if (mono_atomic_inc_i32 (&mono_wasm_jit_cha_flipw_n [1]) <= 16 && mono_wasm_jit_cha_dep)
			printf ("[wasm-jit chadep] UNSOUND: a late flip for %s did not wait (its thread is not RUNNING)\n", m_class_get_name (klass));
		return;
	}
	t0 = mono_100ns_ticks ();
	ep = mono_wasm_jit_rendezvous_barrier ();
	if (ep <= 0) {
		if (mono_atomic_inc_i32 (&mono_wasm_jit_cha_flipw_n [1]) <= 16 && mono_wasm_jit_cha_dep)
			printf ("[wasm-jit chadep] UNSOUND: a late flip for %s did not wait (no publication record: the log is full or "
				"this thread is draining)\n", m_class_get_name (klass));
		return;
	}
	to = mono_wasm_jit_hook_wait_kind (ep, 10000, 1);
	if (to)
		mono_atomic_inc_i32 (&mono_wasm_jit_cha_flipw_n [2]);
	us = (mono_100ns_ticks () - t0) / 10;
	n = mono_atomic_inc_i32 (&mono_wasm_jit_cha_flipw_n [0]);
	mono_atomic_add_i64 (&mono_wasm_jit_cha_flipw_us [0], us);
	do
		mx = mono_atomic_load_i64 (&mono_wasm_jit_cha_flipw_us [1]);
	while (us > mx && mono_atomic_cas_i64 (&mono_wasm_jit_cha_flipw_us [1], us, mx) != mx);
	if (n <= 64)
		printf ("[wasm-jit chaflip] #%d (%lld ms): %d dependent bodies; waited %lld us for every thread to adopt epoch %d, %s%s%s's vtable not yet published%s%s\n",
			n, (long long) mono_msec_ticks (), ndeps, (long long) us, ep, m_class_get_name_space (klass),
			*m_class_get_name_space (klass) ? "." : "", m_class_get_name (klass), to ? " | TIMED OUT at 10 s" : "",
			mono_wasm_jit_compiling_here_get () ? " | in a JIT compile" : "");
	if (to && mono_wasm_jit_cha_dep)
		printf ("[wasm-jit chadep] UNSOUND: a late flip for %s gave up waiting at 10 s\n", m_class_get_name (klass));
}

/* MONO_WASM_JIT_CHA_DEP (the knob's comment): the word a tier-2 compile's U will check, read at the cfg's setup (mini.c) */
gint32 *mono_wasm_jit_cha_dep_word_for_compile (MonoCompile *cfg);
gint32 *
mono_wasm_jit_cha_dep_word_for_compile (MonoCompile *cfg)
{
	if (!mono_wasm_jit_cha_dep || !mono_class_cha_enabled () || cfg->wasm_osr_entry)
		return NULL;
	if (mono_wasm_jit_cha_dep == 2)
		return &mono_wasm_jit_cha_dep_set_word;
	return mono_class_cha_dep_word_new ();
}
#endif

/* NB: compiled into BOTH the browser runtime and mono-aot-cross (no longer HOST_BROWSER-gated) so the
 * OFFLINE cross-compiler dump path (mini.c COMPILE_WASM fork) reads MONO_WASM_JIT_VERBOSE/DUMP_IR/STATS +
 * every lever from the env, exactly like the in-browser transform — that's what makes
 * `mono-aot-cross --aot <dll>` with MONO_WASM_JIT_METHOD set a faithful offline emit/bail dumper.
 * Idempotent (guarded on the auto<0 sentinel). The 4 trigger globals above are only USED by the browser
 * interp hotness/island code; defining them for the cross build is harmless (unreferenced there). */

void
mono_wasm_jit_auto_init (void)
{
	const char *e, *t;
	if (mono_wasm_jit_thresh >= 0 && mono_wasm_jit_auto >= 0)
		return;
	/* A DEFAULT IS STATED ONCE, AT ITS INITIALISER (comment rule #1), and this file used to break that
	 * rule structurally: every knob below had its default written TWICE -- once at `int mono_wasm_jit_x
	 * = N;` and again as the literal fallback here. Aligning the initialisers to the shipped values and
	 * dropping the app's overrides therefore changed NOTHING, because these fallbacks kept overwriting
	 * them: a capture taken right afterwards ran at threshold 2000 with an 11,044-method tier instead of
	 * threshold 500 with 29,224. Falling back to the variable's OWN value makes the initialiser the
	 * single source of truth and makes that drift impossible. */
	{ extern gint64 mono_wasm_jit_start_ms; mono_wasm_jit_start_ms = mono_msec_ticks (); }   /* B4_HOT's delay clock */
	t = g_getenv ("MONO_WASM_JIT_THRESHOLD");
	{ int tv = (t && *t) ? atoi (t) : mono_wasm_jit_thresh;
	  if (tv > 0) mono_wasm_jit_thresh = tv; }
	{ const char *vc = g_getenv ("MONO_WASM_JIT_VSITE_COMPACT"); if (vc && *vc) mono_wasm_jit_vsite_compact = atoi (vc); }
	{ const char *el = g_getenv ("MONO_WASM_JIT_AOT_DENY");
	  if (el && *el && !mono_wasm_jit_aot_deny_n) mono_wasm_jit_aot_deny_n = wj_namelist_parse (&wj_deny_list, el); }
#ifdef HOST_BROWSER
	{ extern int mono_wasm_jit_code_image; const char *ci = g_getenv ("MONO_WASM_JIT_CODE_IMAGE"); if (ci && *ci) mono_wasm_jit_code_image = atoi (ci); }
	{ extern int mono_wasm_jit_ci_early; const char *ce = g_getenv ("MONO_WASM_JIT_CODE_IMAGE_EARLY"); if (ce && *ce) mono_wasm_jit_ci_early = atoi (ce); }
#endif
	{ const char *nc = g_getenv ("MONO_WASM_JIT_NATIVE_CALLI"); if (nc && *nc) mono_wasm_jit_native_calli = atoi (nc) != 0; }
	{ extern int mono_wasm_jit_stats; const char *s = g_getenv ("MONO_WASM_JIT_STATS"); mono_wasm_jit_stats = (s && *s && *s != '0') ? 1 : 0; }
	/* MONO_WASM_JIT_VERBOSE controls the per-method emit LOG spam, DECOUPLED from stats (counting is cheap,
	 * logging floods): 0=silent (default), 1=+registered/invalid, 2=+bail, 3=+emit-enter AND per-call traces (vcall-aot
	 * dispatch etc. — kept >=3 so a stats/bail run at verbose<=2 is never flooded by per-invocation logs). The 23k-line log
	 * came from these firing whenever stats was on; the aggregated bail histogram replaces them at level 0. */
	{ extern int mono_wasm_jit_verbose; const char *vb = g_getenv ("MONO_WASM_JIT_VERBOSE"); mono_wasm_jit_verbose = (vb && *vb) ? atoi (vb) : 0; }
	/* The dead-retained-MonoMethod guard. DEFAULT ON: it converts a process abort into a counted refusal
	 * and every catch is attributed to its retainer. Gated only so a regression in the guard itself can be
	 * isolated in ONE binary -- the first version rejected live wrappers and dynamic methods and stalled
	 * boot 3/3, and finding that cost a full rebuild because there was no arm to turn it off. */
	{ const char *bm = g_getenv ("MONO_WASM_JIT_BADMETH"); mono_wasm_jit_badmeth = (bm && *bm) ? atoi (bm) : 1; }
	{ extern const char *mono_wasm_jit_watch; const char *w = g_getenv ("MONO_WASM_JIT_WATCH"); mono_wasm_jit_watch = (w && *w) ? g_strdup (w) : NULL; }
	{ extern int mono_wasm_jit_names; const char *nm = g_getenv ("MONO_WASM_JIT_NAMES"); mono_wasm_jit_names = (nm && *nm) ? ((*nm != '0') ? 1 : 0) : mono_wasm_jit_names; }
	{ extern int mono_wasm_jit_origin, mono_wasm_jit_capture;
	  const char *og = g_getenv ("MONO_WASM_JIT_ORIGIN"), *cp = g_getenv ("MONO_WASM_JIT_CAPTURE");
	  if (og && *og) mono_wasm_jit_origin = *og != '0';
	  if (cp && *cp) mono_wasm_jit_capture = *cp != '0';
	  { extern int mono_wasm_jit_site_count; const char *sc = g_getenv ("MONO_WASM_JIT_SITE_COUNT");
	    if (sc && *sc) mono_wasm_jit_site_count = atoi (sc);
	    if (mono_wasm_jit_site_count) {
		extern void mono_wasm_jit_site_init (void);
		extern const char *mono_wasm_jit_site_thread;
		const char *st = g_getenv ("MONO_WASM_JIT_SITE_THREAD");
		if (st && *st) mono_wasm_jit_site_thread = g_strdup (st);
		mono_wasm_jit_site_init ();
		wasm_count_sel_off = WJ_SCRATCH_SITESEL_SLOT;
		wasm_count_on = 1;
	    } }
	{ extern const char *mono_wasm_jit_roles; extern int mono_wasm_jit_site_count; const char *ro = g_getenv ("MONO_WASM_JIT_ROLES");
	  if (ro && *ro && strcmp (ro, "0") != 0) {
		/* "1" = the default spec below; anything else is the spec itself */
		if (strcmp (ro, "1") != 0) mono_wasm_jit_roles = g_strdup (ro);
		mono_wasm_jit_roles_on = 1;
		wasm_count_role_off = WJ_SCRATCH_ROLE_OFF;
		wasm_count_roles = mono_wasm_jit_site_count ? 1 : 0;
		printf ("[wasm-jit roles] on: %s (census role sets %s)\n", mono_wasm_jit_roles, wasm_count_roles ? "on" : "off");
	  } }
	{ extern int mono_wasm_jit_gcp_pure; const char *gp = g_getenv ("MONO_WASM_JIT_GCP_PURE"); if (gp && *gp) mono_wasm_jit_gcp_pure = atoi (gp); }
	{ extern int mono_wasm_jit_delegate_dyn_pic, mono_wasm_jit_entry_poll, mono_wasm_jit_max_params;
	  const char *v;
	  if ((v = g_getenv ("MONO_WASM_JIT_DELEGATE_DYN_PIC")) && *v) mono_wasm_jit_delegate_dyn_pic = atoi (v);
	  if ((v = g_getenv ("MONO_WASM_JIT_ENTRY_POLL")) && *v) mono_wasm_jit_entry_poll = atoi (v);
	  if ((v = g_getenv ("MONO_WASM_JIT_MAX_PARAMS")) && *v) {
		int n = atoi (v);
		if (n >= 16 && n <= WASM_FUNCTYPE_MAX_PARAMS) mono_wasm_jit_max_params = n;   /* out of range: the default stands */
	  } }
	{ extern int mono_wasm_jit_f4; const char *f4 = g_getenv ("MONO_WASM_JIT_F4"); if (f4 && *f4) mono_wasm_jit_f4 = atoi (f4); }
	{ extern int mono_wasm_jit_f9; const char *f9 = g_getenv ("MONO_WASM_JIT_F9"); if (f9 && *f9) mono_wasm_jit_f9 = atoi (f9); }
	{ extern int mono_wasm_jit_s1; const char *s1 = g_getenv ("MONO_WASM_JIT_S1"); if (s1 && *s1) mono_wasm_jit_s1 = atoi (s1); }
#ifdef HOST_BROWSER
	{ extern void magicdetour2 (void *, void *) __attribute__ ((weak));
	  extern int mono_wasm_jit_s1, mono_wasm_jit_hookable;
	  const char *hk = g_getenv ("MONO_WASM_JIT_HOOKABLE");
	  mono_wasm_jit_hookable = (hk && *hk) ? (strcmp (hk, "none") != 0 && strcmp (hk, "0") != 0) : (magicdetour2 != NULL);
	  if (mono_wasm_jit_hookable) {
		extern gboolean mono_interp_body_hooks_possible;
		mono_wasm_jit_s1 |= 1;
		mono_interp_body_hooks_possible = TRUE;
	  } }
#endif
	{ extern int mono_wasm_jit_s4c; const char *s4 = g_getenv ("MONO_WASM_JIT_S4C"); if (s4 && *s4) mono_wasm_jit_s4c = atoi (s4); }
	{ extern int mono_wasm_jit_cfgc; const char *cc = g_getenv ("MONO_WASM_JIT_CFGC"); if (cc && *cc) mono_wasm_jit_cfgc = atoi (cc); }
	{ extern int mono_wasm_jit_outline_census; const char *oc = g_getenv ("MONO_WASM_JIT_OUTLINE_CENSUS"); if (oc && *oc) mono_wasm_jit_outline_census = atoi (oc); }
	{ extern int mono_wasm_jit_cfg_nest; const char *cn = g_getenv ("MONO_WASM_JIT_CFG_NEST"); if (cn && *cn) mono_wasm_jit_cfg_nest = atoi (cn); }
	{ extern int mono_wasm_jit_stelem_obj; const char *so = g_getenv ("MONO_WASM_JIT_STELEM_OBJ"); if (so && *so) mono_wasm_jit_stelem_obj = atoi (so); }
	{ extern int mono_wasm_jit_s4_sel_lo, mono_wasm_jit_s4_sel_hi; const char *ss = g_getenv ("MONO_WASM_JIT_S4_SEL");
	  if (ss && *ss) { int lo = -1, hi = -1; if (sscanf (ss, "%d-%d", &lo, &hi) == 2 && lo >= 0 && hi >= lo) { mono_wasm_jit_s4_sel_lo = lo; mono_wasm_jit_s4_sel_hi = hi; } } }
	{ extern int mono_wasm_jit_lit_rescue; const char *lr = g_getenv ("MONO_WASM_JIT_LIT_RESCUE"); if (lr && *lr) mono_wasm_jit_lit_rescue = *lr != '0'; }
	{ extern int mono_wasm_jit_b4_exact, mono_wasm_jit_b4_delay; const char *bx = g_getenv ("MONO_WASM_JIT_B4_EXACT");
	  if (bx && *bx) mono_wasm_jit_b4_exact = *bx != '0';
	  bx = g_getenv ("MONO_WASM_JIT_B4_DELAY"); if (bx && *bx) { int v = atoi (bx); if (v >= 0) mono_wasm_jit_b4_delay = v; }
	  { extern int mono_wasm_jit_b4_quiet, mono_wasm_jit_b4_quiet_win, mono_wasm_jit_b4_quiet_small;
	    bx = g_getenv ("MONO_WASM_JIT_B4_QUIET"); if (bx && *bx) { int v = atoi (bx); if (v >= 0) mono_wasm_jit_b4_quiet = v; }
	    bx = g_getenv ("MONO_WASM_JIT_B4_QUIET_WIN"); if (bx && *bx) { int v = atoi (bx); if (v >= 100) mono_wasm_jit_b4_quiet_win = v; }
	    bx = g_getenv ("MONO_WASM_JIT_B4_QUIET_SMALL"); if (bx && *bx) { int v = atoi (bx); if (v >= 0) mono_wasm_jit_b4_quiet_small = v; } }
	  { extern int mono_wasm_jit_b4_seed;
	    bx = g_getenv ("MONO_WASM_JIT_B4_SEED"); if (bx && *bx) { int v = atoi (bx); if (v >= 0) mono_wasm_jit_b4_seed = v & 3; } } }
	{ extern int mono_wasm_jit_b4, mono_wasm_jit_b4_max, mono_wasm_jit_b4_bytes; const char *b4 = g_getenv ("MONO_WASM_JIT_B4");
	  if (b4 && *b4) mono_wasm_jit_b4 = atoi (b4);
	  b4 = g_getenv ("MONO_WASM_JIT_B4_MAX"); if (b4 && *b4) { int v = atoi (b4); if (v >= 2 && v <= 2048) mono_wasm_jit_b4_max = v; }   /* <= WJ_BATCH_MAX (mini-wasm-batching.inc) */
	  b4 = g_getenv ("MONO_WASM_JIT_B4_BYTES"); if (b4 && *b4) { int v = atoi (b4); if (v > 0) mono_wasm_jit_b4_bytes = v; }
	  { extern int mono_wasm_jit_b4_groups, mono_wasm_jit_b4_merge;
	    b4 = g_getenv ("MONO_WASM_JIT_B4_GROUPS"); if (b4 && *b4) { int v = atoi (b4); if (v >= 0) mono_wasm_jit_b4_groups = v; }
	    b4 = g_getenv ("MONO_WASM_JIT_B4_MERGE"); if (b4 && *b4) mono_wasm_jit_b4_merge = atoi (b4) != 0;
	    { extern int mono_wasm_jit_b4_per_plan, mono_wasm_jit_b4_plan_samples;
	      b4 = g_getenv ("MONO_WASM_JIT_B4_PER_PLAN"); if (b4 && *b4) { int v = atoi (b4); if (v >= 1) mono_wasm_jit_b4_per_plan = v; }
	      b4 = g_getenv ("MONO_WASM_JIT_B4_PLAN_SAMPLES"); if (b4 && *b4) { int v = atoi (b4); if (v >= 0) mono_wasm_jit_b4_plan_samples = v; }
	      { extern int mono_wasm_jit_b4_t1, mono_wasm_jit_b4_anchor;
	        b4 = g_getenv ("MONO_WASM_JIT_B4_T1"); if (b4 && *b4) mono_wasm_jit_b4_t1 = atoi (b4) != 0;
	        b4 = g_getenv ("MONO_WASM_JIT_B4_ANCHOR"); if (b4 && *b4) { int v = atoi (b4); if (v > 0) mono_wasm_jit_b4_anchor = v; }
	        { extern int mono_wasm_jit_b4_down;
	          b4 = g_getenv ("MONO_WASM_JIT_B4_DOWN"); if (b4 && *b4) mono_wasm_jit_b4_down = atoi (b4) != 0;
	          { extern int mono_wasm_jit_b4_copy, mono_wasm_jit_b4_copy_bytes, mono_wasm_jit_b4_copy_max;
	            b4 = g_getenv ("MONO_WASM_JIT_B4_COPY"); if (b4 && *b4) { int v = atoi (b4); if (v >= 0) mono_wasm_jit_b4_copy = v; }
	            b4 = g_getenv ("MONO_WASM_JIT_B4_COPY_BYTES"); if (b4 && *b4) { int v = atoi (b4); if (v > 0) mono_wasm_jit_b4_copy_bytes = v; }
	            b4 = g_getenv ("MONO_WASM_JIT_B4_COPY_MAX"); if (b4 && *b4) { int v = atoi (b4); if (v > 0) mono_wasm_jit_b4_copy_max = v; }
	            { extern int mono_wasm_jit_b4_hot, mono_wasm_jit_b4_hot_delay;
	              b4 = g_getenv ("MONO_WASM_JIT_B4_HOT"); if (b4 && *b4) { int v = atoi (b4); if (v >= 0) mono_wasm_jit_b4_hot = v; }
	              b4 = g_getenv ("MONO_WASM_JIT_B4_HOT_DELAY"); if (b4 && *b4) { int v = atoi (b4); if (v >= 0) mono_wasm_jit_b4_hot_delay = v; } b4 = g_getenv ("MONO_WASM_JIT_B4_HOT_T2"); if (b4 && *b4) { int v = atoi (b4); if (v >= 0) { extern int mono_wasm_jit_b4_hot_t2; mono_wasm_jit_b4_hot_t2 = v; } } } } } } } } }
	{ extern int mono_wasm_jit_bytes_check; const char *bc = g_getenv ("MONO_WASM_JIT_BYTES_CHECK");
	  if (bc && *bc) mono_wasm_jit_bytes_check = atoi (bc) != 0; }
	{ extern int mono_wasm_jit_rrem_inline; const char *rr = g_getenv ("MONO_WASM_JIT_RREM"); if (rr && *rr) mono_wasm_jit_rrem_inline = atoi (rr); }
	  if (mono_wasm_jit_origin) { extern void mono_wasm_jit_origin_print_tags (void); mono_wasm_jit_origin_print_tags (); } }
	{ extern int mono_wasm_jit_inline_zero; const char *iz = g_getenv ("MONO_WASM_JIT_INLINE_ZERO"); mono_wasm_jit_inline_zero = (iz && *iz) ? atoi (iz) : 64; }
	{ extern int mono_wasm_jit_frame_zero; const char *fz = g_getenv ("MONO_WASM_JIT_FRAME_ZERO"); if (fz && *fz) mono_wasm_jit_frame_zero = *fz != '0'; }
	{ extern int mono_wasm_jit_inline_alloc; const char *ia = g_getenv ("MONO_WASM_JIT_INLINE_ALLOC"); if (ia && *ia) mono_wasm_jit_inline_alloc = *ia != '0'; }
	{ extern int mono_wasm_jit_sp_arg, mono_wasm_jit_sp_elide; const char *sa = g_getenv ("MONO_WASM_JIT_SP_ARG");
	  if (sa && *sa) { int v = atoi (sa); mono_wasm_jit_sp_arg = v < 0 ? 0 : v > 2 ? 2 : v; }
	  wasm_sp_arg = mono_wasm_jit_sp_arg;   /* the stub framers' copy (wasm-encoder.c) */
	  sa = g_getenv ("MONO_WASM_JIT_SP_ELIDE"); if (sa && *sa) mono_wasm_jit_sp_elide = *sa != '0'; }
	{ const char *ec = g_getenv ("MONO_WASM_JIT_ENTRYCENSUS"); mono_wasm_jit_entry_census = (ec && *ec && *ec != '0') ? 1 : 0; } /* 1 = the ENTRY half of the per-worker census (mono_wasm_jit_liveness fields 6/9); adds a load+test to the interp->JIT boundary, so off while timing. The INSTANTIATION half (fields 5/7/8/10/13) is unconditional and needs no knob. */
	{ extern int mono_wasm_jit_elidediag; const char *ed = g_getenv ("MONO_WASM_JIT_ELIDEDIAG"); mono_wasm_jit_elidediag = (ed && *ed && *ed != '0') ? 1 : 0; }
	{ extern int mono_wasm_jit_lmf_publish_diag; const char *lp = g_getenv ("MONO_WASM_JIT_LMF_PUBLISH_DIAG"); mono_wasm_jit_lmf_publish_diag = (lp && *lp && *lp != '0') ? 1 : 0; } /* 1 = mono_set_lmf reports publishing an LMF head whose lmf_addr is 0 (an incomplete push); diagnostic only */ /* 1 = print per-method per-arm ref-slot elision attribution; diagnostic only */
	{ extern int mono_wasm_jit_guard_keep_slotlive; const char *gk = g_getenv ("MONO_WASM_JIT_GUARD_KEEP_SLOTLIVE"); mono_wasm_jit_guard_keep_slotlive = (gk && *gk && *gk != '0') ? 1 : 0; } /* 1 = keep elision on under STOREGUARD/OBJGUARD (partial guard coverage, real configuration) */
	{ extern int mono_wasm_jit_residual_mode; const char *r = g_getenv ("MONO_WASM_JIT_RESIDUAL"); mono_wasm_jit_residual_mode = (r && *r) ? atoi (r) : mono_wasm_jit_residual_mode; }
	{ extern int mono_wasm_jit_arity; const char *ar = g_getenv ("MONO_WASM_JIT_ARITY"); mono_wasm_jit_arity = (ar && *ar && *ar != '0') ? 1 : 0; } /* 1 = record per-call-site receiver-arity histogram (vcall miss population); diagnostic, perturbs timing */
	{ extern int mono_wasm_jit_guarded_inline; const char *gi = g_getenv ("MONO_WASM_JIT_GUARDED_INLINE"); if (gi && *gi) mono_wasm_jit_guarded_inline = *gi != '0'; }
	{ extern int mono_wasm_jit_guarded_inline_size; const char *gs = g_getenv ("MONO_WASM_JIT_GUARDED_INLINE_SIZE"); int v = (gs && *gs) ? atoi (gs) : 60; mono_wasm_jit_guarded_inline_size = (v >= 0 && v <= 4096) ? v : 60; }
	{ extern int mono_wasm_jit_delegate_devirt; const char *dd = g_getenv ("MONO_WASM_JIT_DELEGATE_DEVIRT"); int v = (dd && *dd) ? atoi (dd) : mono_wasm_jit_delegate_devirt; mono_wasm_jit_delegate_devirt = (v >= 0 && v <= 100) ? v : mono_wasm_jit_delegate_devirt; }
	{ extern int mono_wasm_jit_pred_pct; const char *pp = g_getenv ("MONO_WASM_JIT_PRED_PCT"); int v = (pp && *pp) ? atoi (pp) : 0; mono_wasm_jit_pred_pct = (v >= 0 && v <= 100) ? v : 0; }
	{ extern int mono_wasm_jit_devirt_arm2_pct; const char *ap = g_getenv ("MONO_WASM_JIT_DEVIRT_ARM2_PCT"); int v = (ap && *ap) ? atoi (ap) : 15; mono_wasm_jit_devirt_arm2_pct = (v >= 0 && v <= 100) ? v : 15; }
	{ extern int mono_wasm_jit_lazy_gcp; const char *lg = g_getenv ("MONO_WASM_JIT_LAZY_GCP"); mono_wasm_jit_lazy_gcp = (lg && *lg) ? atoi (lg) : 1; } /* GC points a method may have and still defer its ref frame; <=0 = unlimited */
	{ extern int mono_wasm_jit_lazy_cold; const char *lc = g_getenv ("MONO_WASM_JIT_LAZY_COLD"); if (lc && *lc) { int v = atoi (lc); mono_wasm_jit_lazy_cold = (v >= 0 && v <= 2) ? v : 0; } }
	{ extern int mono_wasm_jit_vcall_memo; const char *vm = g_getenv ("MONO_WASM_JIT_VCALL_MEMO"); if (vm && *vm) mono_wasm_jit_vcall_memo = *vm != '0'; }
	{ extern int mono_wasm_jit_ic_mid; const char *v = g_getenv ("MONO_WASM_JIT_IC_MID"); if (v && *v) mono_wasm_jit_ic_mid = *v != '0'; }
	{ extern int mono_wasm_jit_pred_mid; const char *v = g_getenv ("MONO_WASM_JIT_PRED_MID"); if (v && *v) mono_wasm_jit_pred_mid = *v != '0'; }
	{ extern int mono_wasm_jit_prof_inlinee; const char *v = g_getenv ("MONO_WASM_JIT_PROF_INLINEE"); if (v && *v) mono_wasm_jit_prof_inlinee = *v != '0'; }
	{ extern int mono_wasm_jit_prof_blocks; const char *v = g_getenv ("MONO_WASM_JIT_PROF_BLOCKS"); if (v && *v) { int n = atoi (v); mono_wasm_jit_prof_blocks = (n >= 1 && n <= 16) ? n : 1; } }
	{ const char *v = g_getenv ("MONO_WASM_JIT_PROF_SMALL"); if (v && *v) mono_wasm_jit_prof_small = atoi (v) ? 1 : 0; }
	{ const char *v = g_getenv ("MONO_WASM_JIT_THREAD_FREE"); if (v && *v) mono_wasm_jit_thread_free = atoi (v) ? 1 : 0; }
	{ const char *v = g_getenv ("MONO_WASM_JIT_EXIT_RELEASE"); if (v && *v) mono_wasm_jit_exit_release = atoi (v) ? 1 : 0; }
	{ const char *v = g_getenv ("MONO_WASM_JIT_MODFREE_GC"); if (v && *v) mono_wasm_jit_modfree_gc = atoi (v) ? 1 : 0; }
	{ extern int mono_wasm_jit_lean_try_invoke; const char *v = g_getenv ("MONO_WASM_JIT_LEAN_TRY_INVOKE"); if (v && *v) mono_wasm_jit_lean_try_invoke = *v != '0'; }
	{ extern int mono_wasm_jit_ic_remat; const char *v = g_getenv ("MONO_WASM_JIT_IC_REMAT"); if (v && *v) mono_wasm_jit_ic_remat = *v != '0'; }
	{ extern int mono_wasm_jit_inline_calls; const char *v = g_getenv ("MONO_WASM_JIT_INLINE_CALLS"); if (v && *v) mono_wasm_jit_inline_calls = *v != '0'; }
	{ extern int mono_wasm_jit_inline_calls_limit; const char *v = g_getenv ("MONO_WASM_JIT_INLINE_CALLS_LIMIT"); if (v && *v) { int n = atoi (v); if (n > 0 && n <= 1000) mono_wasm_jit_inline_calls_limit = n; } }
	{ extern int mono_wasm_jit_inline_calls_cost; const char *v = g_getenv ("MONO_WASM_JIT_INLINE_CALLS_COST"); if (v && *v) { int n = atoi (v); if (n > 0 && n <= 100000) mono_wasm_jit_inline_calls_cost = n; } }
	{ extern int mono_wasm_jit_inline_calls_depth; const char *v = g_getenv ("MONO_WASM_JIT_INLINE_CALLS_DEPTH"); if (v && *v) { int n = atoi (v); if (n > 0 && n <= 32) mono_wasm_jit_inline_calls_depth = n; } }
/* a value outside [lo, hi] keeps the default, and says so: the harness logs `env override` for whatever it set */
#define WJ_T2_KNOB(var, name, lo, hi) { extern int var; const char *v = g_getenv (name); if (v && *v) { int n = atoi (v); \
	if (n >= (lo) && n <= (hi)) var = n; else printf ("[wasm-jit knob] %s=%s outside [%d, %d], the default %d kept\n", name, v, (int) (lo), (int) (hi), var); } }
	WJ_T2_KNOB (mono_wasm_jit_t2, "MONO_WASM_JIT_T2", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t2_sample_ms, "MONO_WASM_JIT_T2_SAMPLE_MS", 1, 1000)
	WJ_T2_KNOB (mono_wasm_jit_t2_threshold, "MONO_WASM_JIT_T2_THRESHOLD", 1, 1000000)
	WJ_T2_KNOB (mono_wasm_jit_t2_max, "MONO_WASM_JIT_T2_MAX", 0, 100000)
	WJ_T2_KNOB (mono_wasm_jit_t2_bytes_budget, "MONO_WASM_JIT_T2_BYTES_BUDGET", 0, 4096)
	WJ_T2_KNOB (mono_wasm_jit_t2_count, "MONO_WASM_JIT_T2_COUNT", 0, 100000000)
	WJ_T2_KNOB (mono_wasm_jit_s2, "MONO_WASM_JIT_S2", 0, 15)
	WJ_T2_KNOB (mono_wasm_jit_s2_min, "MONO_WASM_JIT_S2_MIN", 1, 100000000)
	WJ_T2_KNOB (mono_wasm_jit_s2_hot_pct, "MONO_WASM_JIT_S2_HOT_PCT", 1, 100000)
	WJ_T2_KNOB (mono_wasm_jit_s2_hot_limit, "MONO_WASM_JIT_S2_HOT_LIMIT", 1, 2000)
	WJ_T2_KNOB (mono_wasm_jit_s2_hot_cost, "MONO_WASM_JIT_S2_HOT_COST", 1, 100000)
	WJ_T2_KNOB (mono_wasm_jit_s2_budget, "MONO_WASM_JIT_S2_BUDGET", 0, 1000000)
	WJ_T2_KNOB (mono_wasm_jit_s2_cold, "MONO_WASM_JIT_S2_COLD", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_s2_bb, "MONO_WASM_JIT_S2_BB", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_s3, "MONO_WASM_JIT_S3", 0, 31)
	WJ_T2_KNOB (mono_wasm_jit_s4, "MONO_WASM_JIT_S4", 0, 255)
	WJ_T2_KNOB (mono_wasm_jit_mem_min, "MONO_WASM_JIT_MEM_MIN", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_cmp_sink, "MONO_WASM_JIT_CMP_SINK", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_t2_strict, "MONO_WASM_JIT_T2_STRICT", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t2_strict_limit, "MONO_WASM_JIT_T2_STRICT_LIMIT", 1, 1000)
	{ extern void mono_wasm_jit_s2_init (void); mono_wasm_jit_s2_init (); }
	WJ_T2_KNOB (mono_wasm_jit_t2_limit, "MONO_WASM_JIT_T2_LIMIT", 1, 1000)
	WJ_T2_KNOB (mono_wasm_jit_t2_cost, "MONO_WASM_JIT_T2_COST", 1, 100000)
	WJ_T2_KNOB (mono_wasm_jit_t2_depth, "MONO_WASM_JIT_T2_DEPTH", 1, 32)
	WJ_T2_KNOB (mono_wasm_jit_t2_gi_size, "MONO_WASM_JIT_T2_GI_SIZE", 0, 4096)
	WJ_T2_KNOB (mono_wasm_jit_prof_origin, "MONO_WASM_JIT_PROF_ORIGIN", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_fast_tls, "MONO_WASM_JIT_FAST_TLS", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_tls_sd, "MONO_WASM_JIT_TLS_SD", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_inline_cold_throw, "MONO_WASM_JIT_INLINE_COLD_THROW", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_inline_trivial, "MONO_WASM_JIT_INLINE_TRIVIAL", 0, 64)
	WJ_T2_KNOB (mono_wasm_jit_inline_fwd, "MONO_WASM_JIT_INLINE_FWD", 0, 16)
	WJ_T2_KNOB (mono_wasm_jit_inline_aggr_depth, "MONO_WASM_JIT_INLINE_AGGR_DEPTH", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_newarr_inline, "MONO_WASM_JIT_NEWARR_INLINE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_img_dispatch, "MONO_WASM_JIT_IMG_DISPATCH", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_reframe_ms, "MONO_WASM_JIT_REFRAME_MS", 0, 3600000)
	WJ_T2_KNOB (mono_wasm_jit_reframe_req_ms, "MONO_WASM_JIT_REFRAME_REQ_MS", 0, 600000)
	WJ_T2_KNOB (mono_wasm_jit_drain_hot, "MONO_WASM_JIT_DRAIN_HOT", 0, 100000)
	WJ_T2_KNOB (mono_wasm_jit_drain_budget_ms, "MONO_WASM_JIT_DRAIN_BUDGET_MS", 0, 600000)
	WJ_T2_KNOB (mono_wasm_jit_drain_pace_ms, "MONO_WASM_JIT_DRAIN_PACE_MS", 0, 600000)
	WJ_T2_KNOB (mono_wasm_jit_drain_prefetch, "MONO_WASM_JIT_DRAIN_PREFETCH", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_worker_gc_s, "MONO_WASM_JIT_WORKER_GC", 0, 3600)
	WJ_T2_KNOB (mono_wasm_jit_vslow_f9fill, "MONO_WASM_JIT_VSLOW_F9FILL", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_vsite_w0first, "MONO_WASM_JIT_VSITE_W0FIRST", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_swap_fresh, "MONO_WASM_JIT_SWAP_FRESH", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_cha_retired, "MONO_WASM_JIT_CHA_RETIRED", 0, 1)
#ifdef HOST_BROWSER
	{ extern int mono_wasm_jit_compiling_here_get (void);   /* plan WP4c: guarded flips during a compile (class-setup-vtable.c) */
	  mono_class_cha_compiling_probe = mono_wasm_jit_compiling_here_get; }
#endif
	WJ_T2_KNOB (mono_wasm_jit_cha_flip_wait, "MONO_WASM_JIT_CHA_FLIP_WAIT", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_cha_dep, "MONO_WASM_JIT_CHA_DEP", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_cha_dep_eh, "MONO_WASM_JIT_CHA_DEP_EH", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_cha_dep_pure, "MONO_WASM_JIT_CHA_DEP_PURE", 0, 1)
#ifdef HOST_BROWSER
	if (mono_wasm_jit_cha_flip_wait)
		mono_class_cha_flip_hook = wj_cha_flip_wait;
#endif
	WJ_T2_KNOB (mono_wasm_jit_b4_once, "MONO_WASM_JIT_B4_ONCE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_consol, "MONO_WASM_JIT_CONSOL", 0, 100)
	WJ_T2_KNOB (mono_wasm_jit_consol_windows, "MONO_WASM_JIT_CONSOL_WINDOWS", 1, 100)
	WJ_T2_KNOB (mono_wasm_jit_consol_win, "MONO_WASM_JIT_CONSOL_WIN", 100, 1000000)
	WJ_T2_KNOB (mono_wasm_jit_consol_min_samples, "MONO_WASM_JIT_CONSOL_MIN_SAMPLES", 0, 100000000)
	WJ_T2_KNOB (mono_wasm_jit_consol_small_reg, "MONO_WASM_JIT_CONSOL_SMALL_REG", 0, 100000000)
	WJ_T2_KNOB (mono_wasm_jit_consol_deadline_s, "MONO_WASM_JIT_CONSOL_DEADLINE_S", 0, 86400)
	WJ_T2_KNOB (mono_wasm_jit_consol_max, "MONO_WASM_JIT_CONSOL_MAX", 2, 1024)
	WJ_T2_KNOB (mono_wasm_jit_consol_bytes, "MONO_WASM_JIT_CONSOL_BYTES", 4096, 16777216)
	WJ_T2_KNOB (mono_wasm_jit_consol_once, "MONO_WASM_JIT_CONSOL_ONCE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_b4_pack, "MONO_WASM_JIT_B4_PACK", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_walk_poll_ms, "MONO_WASM_JIT_WALK_POLL_MS", 0, 1000)
	WJ_T2_KNOB (mono_wasm_jit_t2_until_ms, "MONO_WASM_JIT_T2_UNTIL_MS", 0, 3600000)
	WJ_T2_KNOB (mono_wasm_jit_gi_share, "MONO_WASM_JIT_GI_SHARE", 0, 100)
	WJ_T2_KNOB (mono_wasm_jit_gi_min_n, "MONO_WASM_JIT_GI_MIN_N", 1, 65535)
	WJ_T2_KNOB (mono_wasm_jit_gi_cold, "MONO_WASM_JIT_GI_COLD", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_prof_v2, "MONO_WASM_JIT_PROF_V2", 0, 7)
	WJ_T2_KNOB (mono_wasm_jit_prof_fb_period, "MONO_WASM_JIT_PROF_FB_PERIOD", 1, 65536)
	WJ_T2_KNOB (mono_wasm_jit_prof_repair, "MONO_WASM_JIT_PROF_REPAIR", 1, 32767)
	WJ_T2_KNOB (mono_wasm_jit_prof_repair_max, "MONO_WASM_JIT_PROF_REPAIR_MAX", 0, 1000000)
	WJ_T2_KNOB (mono_wasm_jit_inline_cast_discount, "MONO_WASM_JIT_INLINE_CAST_DISCOUNT", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t1_unit, "MONO_WASM_JIT_T1_UNIT", 0, 64)
	WJ_T2_KNOB (mono_wasm_jit_t1_unit_bytes, "MONO_WASM_JIT_T1_UNIT_BYTES", 1024, 16777216)
	WJ_T2_KNOB (mono_wasm_jit_t1_unit_warm, "MONO_WASM_JIT_T1_UNIT_WARM", 1, 99)
	WJ_T2_KNOB (mono_wasm_jit_t1_unit_nbr, "MONO_WASM_JIT_T1_UNIT_NBR", 0, 8)
	WJ_T2_KNOB (mono_wasm_jit_t1_unit_local, "MONO_WASM_JIT_T1_UNIT_LOCAL", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_stackprobe, "MONO_WASM_JIT_STACKPROBE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_inline_cold_call, "MONO_WASM_JIT_INLINE_COLD_CALL", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_inline_bfi, "MONO_WASM_JIT_INLINE_BFI", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_prof_share, "MONO_WASM_JIT_PROF_SHARE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_ldaddr_ref, "MONO_WASM_JIT_LDADDR_REF", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_reemit_validate, "MONO_WASM_JIT_REEMIT_VALIDATE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t2_static_pred, "MONO_WASM_JIT_T2_STATIC_PRED", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_t2_cold_pred, "MONO_WASM_JIT_T2_COLD_PRED", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_prof_ancestors, "MONO_WASM_JIT_PROF_ANCESTORS", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_t2_loop_count, "MONO_WASM_JIT_T2_LOOP_COUNT", 0, 1000000000)
	WJ_T2_KNOB (mono_wasm_jit_osr, "MONO_WASM_JIT_OSR", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_osr_interp_count, "MONO_WASM_JIT_OSR_INTERP_COUNT", 1, 1000000000)
	WJ_T2_KNOB (mono_wasm_jit_osr_t1_count, "MONO_WASM_JIT_OSR_T1_COUNT", 1, 1000000000)
	WJ_T2_KNOB (mono_wasm_jit_osr_max, "MONO_WASM_JIT_OSR_MAX", 0, 1000000)
	WJ_T2_KNOB (mono_wasm_jit_osr_max_il, "MONO_WASM_JIT_OSR_MAX_IL", 0, 1 << 24)
	WJ_T2_KNOB (mono_wasm_jit_osr_hold, "MONO_WASM_JIT_OSR_HOLD", 0, 1000000000)
	WJ_T2_KNOB (mono_wasm_jit_osr_promote, "MONO_WASM_JIT_OSR_PROMOTE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t2_gi_bimorphic, "MONO_WASM_JIT_T2_GI_BIMORPHIC", 0, 100)
	WJ_T2_KNOB (mono_wasm_jit_gi_late_retry, "MONO_WASM_JIT_GI_LATE_RETRY", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_t2_rearm, "MONO_WASM_JIT_T2_REARM", 0, 8)
	WJ_T2_KNOB (mono_wasm_jit_t2_sample_loop, "MONO_WASM_JIT_T2_SAMPLE_LOOP", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_t2_colocate, "MONO_WASM_JIT_T2_COLOCATE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_branch_hints, "MONO_WASM_JIT_BRANCH_HINTS", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_math_intrins, "MONO_WASM_JIT_MATH_INTRINS", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_atomic_i8, "MONO_WASM_JIT_ATOMIC_I8", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_admit_walk, "MONO_WASM_JIT_ADMIT_WALK", 0, 7)
	WJ_T2_KNOB (mono_wasm_jit_vcall_vret, "MONO_WASM_JIT_VCALL_VRET", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_direct_deps, "MONO_WASM_JIT_DIRECT_DEPS", 1, MONO_WASM_JIT_MAX_DIRECT_DEPS)
	WJ_T2_KNOB (mono_wasm_jit_icall_aot, "MONO_WASM_JIT_ICALL_AOT", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_pinvoke_aot, "MONO_WASM_JIT_PINVOKE_AOT", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_ldaddr_arg, "MONO_WASM_JIT_LDADDR_ARG", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_trace_compile, "MONO_WASM_JIT_TRACE_COMPILE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_aggr_inline_blocks, "MONO_WASM_JIT_AGGR_INLINE_BLOCKS", 0, 10000000)
	WJ_T2_KNOB (mono_wasm_jit_t2_max_body, "MONO_WASM_JIT_T2_MAX_BODY", 0, 64 * 1024 * 1024)
	WJ_T2_KNOB (mono_wasm_jit_t1_max_body, "MONO_WASM_JIT_T1_MAX_BODY", 0, 64 * 1024 * 1024)
	WJ_T2_KNOB (mono_wasm_jit_coalesce_big, "MONO_WASM_JIT_COALESCE_BIG", 0, 7)
	WJ_T2_KNOB (mono_wasm_jit_max_compile_mb, "MONO_WASM_JIT_MAX_COMPILE_MB", 0, 65536)
	WJ_T2_KNOB (mono_wasm_jit_sparse_dispatch, "MONO_WASM_JIT_SPARSE_DISPATCH", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_nce_flow, "MONO_WASM_JIT_NCE_FLOW", 0, 7)
	WJ_T2_KNOB (mono_wasm_jit_cast_diag, "MONO_WASM_JIT_CAST_DIAG", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_cast_census, "MONO_WASM_JIT_CAST_CENSUS", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_cast_elim, "MONO_WASM_JIT_CAST_ELIM", 0, 255)
	WJ_T2_KNOB (mono_wasm_jit_cast_ic, "MONO_WASM_JIT_CAST_IC", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_pin_cold, "MONO_WASM_JIT_PIN_COLD", 0, 15)
	WJ_T2_KNOB (mono_wasm_jit_slot_share, "MONO_WASM_JIT_SLOT_SHARE", 0, 7)
	WJ_T2_KNOB (mono_wasm_jit_hash_inline, "MONO_WASM_JIT_HASH_INLINE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_select, "MONO_WASM_JIT_SELECT", 0, 127)
	WJ_T2_KNOB (mono_wasm_jit_fill, "MONO_WASM_JIT_FILL", 0, 1 << 30)
	WJ_T2_KNOB (mono_wasm_jit_arraycopy_on, "MONO_WASM_JIT_ARRAYCOPY", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_clone_on, "MONO_WASM_JIT_CLONE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_native_fast, "MONO_WASM_JIT_NATIVE_FAST", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_cast_unfinished, "MONO_WASM_JIT_CAST_UNFINISHED", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_eh_rec, "MONO_WASM_JIT_EH_REC", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_eh_slim, "MONO_WASM_JIT_EH_SLIM", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_recv_class, "MONO_WASM_JIT_RECV_CLASS", 0, 31)
	WJ_T2_KNOB (mono_wasm_jit_cha_novt, "MONO_WASM_JIT_CHA_NOVT", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_cha_trust, "MONO_WASM_JIT_CHA_TRUST", 0, 5)
	WJ_T2_KNOB (mono_wasm_jit_cha_depchk, "MONO_WASM_JIT_CHA_DEPCHK", 0, 63)
	WJ_T2_KNOB (mono_wasm_jit_cha_census, "MONO_WASM_JIT_CHA_CENSUS", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_cha_miss_mid, "MONO_WASM_JIT_CHA_MISS_MID", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_cha_deopt, "MONO_WASM_JIT_CHA_DEOPT", 0, 7)
	WJ_T2_KNOB (mono_wasm_jit_cha_deopt_live, "MONO_WASM_JIT_CHA_DEOPT_LIVE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_cha_fb_slim, "MONO_WASM_JIT_CHA_FB_SLIM", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_cha_fb_nogc, "MONO_WASM_JIT_CHA_FB_NOGC", 0, 1)
	if (mono_wasm_jit_cha_dep && (mono_wasm_jit_cha_trust || mono_wasm_jit_cha_depchk || mono_wasm_jit_cha_deopt)) {
		printf ("[wasm-jit chadep] MONO_WASM_JIT_CHA_DEP=%d off: CHA_TRUST=%d, CHA_DEPCHK=%d, CHA_DEOPT=%d instrument the same guards\n",
			mono_wasm_jit_cha_dep, mono_wasm_jit_cha_trust, mono_wasm_jit_cha_depchk, mono_wasm_jit_cha_deopt);
		mono_wasm_jit_cha_dep = 0;
	}
#ifdef HOST_BROWSER
	if (mono_wasm_jit_cha_dep == 1 || mono_wasm_jit_cha_dep == 2)
		mono_class_cha_flip_hook = wj_cha_flip_wait;   /* mode 3 does not wait: the negative control */
	if (mono_wasm_jit_cha_dep)
		printf ("[wasm-jit chadep] mode %d: tier-2 bodies drop their CHA guards and check a per-compile dependency word%s\n",
			mono_wasm_jit_cha_dep, mono_wasm_jit_cha_dep == 2 ? " (always set: the positive control)" :
			mono_wasm_jit_cha_dep == 3 ? " (no flip wait: the negative control)" : "");
#endif
	WJ_T2_KNOB (mono_wasm_jit_idhash, "MONO_WASM_JIT_IDHASH", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_pred_verify, "MONO_WASM_JIT_PRED_VERIFY", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_prof_serial, "MONO_WASM_JIT_PROF_SERIAL", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_prof_sample, "MONO_WASM_JIT_PROF_SAMPLE", 0, 65536)
	WJ_T2_KNOB (mono_wasm_jit_prof_decay, "MONO_WASM_JIT_PROF_DECAY", 0, 60000)
	WJ_T2_KNOB (mono_wasm_jit_eh_jtab, "MONO_WASM_JIT_EH_JTAB", 0, 7)
	WJ_T2_KNOB (mono_wasm_jit_exc_pin, "MONO_WASM_JIT_EXC_PIN", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_eh_inline, "MONO_WASM_JIT_EH_INLINE", 0, 0x1ff)
	WJ_T2_KNOB (mono_wasm_jit_eh_inline_root_pct, "MONO_WASM_JIT_EH_INLINE_ROOT_PCT", 0, 1000000)
	WJ_T2_KNOB (mono_wasm_jit_eh_inline_maxcl, "MONO_WASM_JIT_EH_INLINE_MAXCL", 0, 4096)
	WJ_T2_KNOB (mono_wasm_jit_aot_byref, "MONO_WASM_JIT_AOT_BYREF", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_aot_static_unbox, "MONO_WASM_JIT_AOT_STATIC_UNBOX", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t2_unit, "MONO_WASM_JIT_T2_UNIT", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_lazy_nogc, "MONO_WASM_JIT_LAZY_NOGC", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_nogc_keep, "MONO_WASM_JIT_NOGC_KEEP", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_poll_local, "MONO_WASM_JIT_POLL_LOCAL", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t1_tee, "MONO_WASM_JIT_T1_TEE", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_pin_alias, "MONO_WASM_JIT_PIN_ALIAS", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_ilofs_dedupe, "MONO_WASM_JIT_ILOFS_DEDUPE", 0, 3)
	WJ_T2_KNOB (mono_wasm_jit_divrem, "MONO_WASM_JIT_DIVREM", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_t1_globals, "MONO_WASM_JIT_T1_GLOBALS", 0, 1)
	WJ_T2_KNOB (mono_wasm_jit_pic_l0, "MONO_WASM_JIT_PIC_L0", 0, 2)
	WJ_T2_KNOB (mono_wasm_jit_b4_ic, "MONO_WASM_JIT_B4_IC", 0, 100)
#if defined(HOST_WASM) && defined(__wasm_atomics__)
	/* mono_wasm_hw_fence lives in utils/atomic.c and exists only in the threaded wasm runtime, not in mono-aot-cross. */
	WJ_T2_KNOB (mono_wasm_hw_fence, "MONO_WASM_HW_FENCE", 0, 1)
#endif
#undef WJ_T2_KNOB
	{ extern int mono_wasm_jit_inline_leaf; const char *il = g_getenv ("MONO_WASM_JIT_INLINE_LEAF"); if (il && *il) { int v = atoi (il); mono_wasm_jit_inline_leaf = (v >= 0 && v <= 256) ? v : 0; } }
	{ extern int mono_wasm_jit_deadset; const char *ds = g_getenv ("MONO_WASM_JIT_DEADSET"); if (ds && *ds) mono_wasm_jit_deadset = *ds != '0'; }
	{ extern int mono_wasm_jit_retire_free; const char *rf = g_getenv ("MONO_WASM_JIT_RETIRE_FREE"); if (rf && *rf) mono_wasm_jit_retire_free = *rf != '0'; }
	{ extern int mono_wasm_jit_retire_guard; const char *rg = g_getenv ("MONO_WASM_JIT_RETIRE_GUARD"); if (rg && *rg) mono_wasm_jit_retire_guard = *rg != '0'; }
	{ extern int mono_wasm_jit_b4_section; const char *bs = g_getenv ("MONO_WASM_JIT_B4_SECTION"); if (bs && *bs) mono_wasm_jit_b4_section = *bs != '0'; }
	{ extern int mono_wasm_jit_aot_entry; const char *ae = g_getenv ("MONO_WASM_JIT_AOT_ENTRY"); if (ae && *ae) mono_wasm_jit_aot_entry = *ae != '0'; }
	{ extern int mono_wasm_jit_reuse_reset; const char *rr = g_getenv ("MONO_WASM_JIT_REUSE_RESET"); if (rr && *rr) mono_wasm_jit_reuse_reset = *rr != '0'; }
	{ extern int mono_wasm_jit_vcall_ways; const char *w = g_getenv ("MONO_WASM_JIT_VCALL_WAYS"); int n = (w && *w) ? atoi (w) : 1; mono_wasm_jit_vcall_ways = n < 1 ? 1 : (n > 8 ? 8 : n); } /* N-way inline vcall IC; clamp [1,8]; 1 = legacy monomorphic */
	{ extern int mono_wasm_jit_vcall_aot_ways; const char *w = g_getenv ("MONO_WASM_JIT_VCALL_AOT_WAYS"); int n = (w && *w) ? atoi (w) : 1; mono_wasm_jit_vcall_aot_ways = n < 1 ? 1 : (n > 8 ? 8 : n); } /* N-way inline AOT-vcall IC; clamp [1,8]; 1 = legacy first-wins */
	/* Default 1, matching the initialiser. It read `: 0` here while the initialiser said 1 and the comment
	 * block above it said "DEFAULT ON, and 0 is MEASURED WORSE" -- and auto_init runs once and overwrites,
	 * so the EFFECTIVE default was 0: the arm R153 measured as reintroducing `function signature mismatch`.
	 * Every co-location measurement taken before this fix was on that arm. Expected to become non-binding
	 * once the tight-dep republish lands: a correct dep list is what made cross-group edges want to be
	 * imports. (It landed, and is unconditional -- see the note at wj_asm_policy_init.) */
	{ extern int mono_wasm_jit_relink_jitted; const char *rj = g_getenv ("MONO_WASM_JIT_RELINK_JITTED"); if (rj && *rj) mono_wasm_jit_relink_jitted = (*rj != '0') ? 1 : 0; }
	{ extern int mono_wasm_jit_colocate_max, mono_wasm_jit_colocate_bytes;
	  { extern int mono_wasm_jit_colocate_merge; const char *cg = g_getenv ("MONO_WASM_JIT_COLOCATE_MERGE"); mono_wasm_jit_colocate_merge = (cg && *cg && *cg != '0') ? 1 : 0; }
	  const char *cm = g_getenv ("MONO_WASM_JIT_COLOCATE_MAX"); if (cm && *cm) { int v = atoi (cm); if (v >= 2 && v <= 512) mono_wasm_jit_colocate_max = v; }
	  const char *cb = g_getenv ("MONO_WASM_JIT_COLOCATE_BYTES"); if (cb && *cb) { int v = atoi (cb); if (v > 0) mono_wasm_jit_colocate_bytes = v; } }
	{ extern int mono_wasm_jit_rendezvous_test; const char *rt = g_getenv ("MONO_WASM_JIT_RENDEZVOUS_TEST"); if (rt && *rt) { int v = atoi (rt); if (v >= 0) mono_wasm_jit_rendezvous_test = v; } }
	{ extern int mono_wasm_jit_reemit; const char *re = g_getenv ("MONO_WASM_JIT_REEMIT"); if (re && *re) { int v = atoi (re); if (v >= 0) mono_wasm_jit_reemit = v; } }
	{ extern int mono_wasm_jit_reemit_misses; const char *rm = g_getenv ("MONO_WASM_JIT_REEMIT_MISSES"); if (rm && *rm) { int v = atoi (rm); if (v > 0) mono_wasm_jit_reemit_misses = v; } }
	{ extern int mono_wasm_jit_reemit_batch; const char *rb = g_getenv ("MONO_WASM_JIT_REEMIT_BATCH"); if (rb && *rb) { int v = atoi (rb); if (v >= 1 && v <= 64) mono_wasm_jit_reemit_batch = v; } }
	{ extern int mono_wasm_jit_reemit_interval; const char *ri = g_getenv ("MONO_WASM_JIT_REEMIT_INTERVAL_MS"); if (ri && *ri) { int v = atoi (ri); if (v >= 0) mono_wasm_jit_reemit_interval = v; } }
	{ const char *mi = g_getenv ("MONO_WASM_JIT_MANDATORY_INTERVAL_MS"); if (mi && *mi) { int v = atoi (mi); if (v >= 0) mono_wasm_jit_mandatory_interval = v; } }
	{ extern int mono_wasm_jit_reemit_max; const char *rx = g_getenv ("MONO_WASM_JIT_REEMIT_MAX"); if (rx && *rx) { int v = atoi (rx); if (v >= 0) mono_wasm_jit_reemit_max = v; } }
	{ extern int mono_wasm_jit_dump_dep_graph_knob; const char *dg = g_getenv ("MONO_WASM_JIT_DUMP_DEP_GRAPH"); mono_wasm_jit_dump_dep_graph_knob = (dg && *dg) ? (*dg != '0') : 0; }
	{ extern int mono_wasm_jit_verify_deps; const char *vd = g_getenv ("MONO_WASM_JIT_VERIFY_DEPS"); mono_wasm_jit_verify_deps = (vd && *vd) ? (*vd != '0') : 0; }
	{ extern int mono_wasm_jit_single_writer; const char *sw = g_getenv ("MONO_WASM_JIT_SINGLE_WRITER"); mono_wasm_jit_single_writer = (sw && *sw) ? (*sw != '0') : 0; }	{ extern int mono_wasm_jit_sweep; const char *sp = g_getenv ("MONO_WASM_JIT_SWEEP"); mono_wasm_jit_sweep = (sp && *sp) ? atoi (sp) : 0; }
	{ extern int mono_wasm_jit_raise_nogc; const char *rn = g_getenv ("MONO_WASM_JIT_RAISE_NOGC"); int v = (rn && *rn) ? atoi (rn) : 0; mono_wasm_jit_raise_nogc = (v >= 0 && v <= 2) ? v : 0; } /* 0=off, 1=liveness-only exemption (shipped, UNVERIFIED), 2=POSITIVE CONTROL ONLY (level 1 minus the gen_skipped_raises guard = the codegen measured 4/4 dead). See wj_ins_is_gcpoint -- its verdicts must be read in order. */
	{ extern const char *mono_wasm_jit_dump_ir; mono_wasm_jit_dump_ir = g_getenv ("MONO_WASM_JIT_DUMP_IR"); } /* substring filter; methods whose full name contains it get their clauses+bb regions+opcodes dumped (ground truth for the nested-EH lowering). */
	/* Island heuristic levers (Part 5), all default off. */
	{ extern int mono_wasm_jit_entry_promote; const char *ep = g_getenv ("MONO_WASM_JIT_ENTRY_PROMOTE"); mono_wasm_jit_entry_promote = (ep && *ep) ? atoi (ep) : mono_wasm_jit_entry_promote; }      /* Lever A: 0=off */
	{ extern int mono_wasm_jit_profile_fast; const char *pf = g_getenv ("MONO_WASM_JIT_PROFILE_FAST"); mono_wasm_jit_profile_fast = (pf && *pf && *pf != '0') ? 1 : 0; } /* emit fast-path volume counters, 0=off */
	{ extern int mono_wasm_jit_promotion_drain; const char *pd = g_getenv ("MONO_WASM_JIT_PROMOTION_DRAIN"); mono_wasm_jit_promotion_drain = (pd && *pd && atoi (pd) > 0) ? atoi (pd) : mono_wasm_jit_promotion_drain; }
#ifdef HOST_BROWSER
	/* These three are DEBUG store/GC guards whose globals + runtime-check emission are HOST_BROWSER-only
	 * (they insert per-store checks that only do anything when the JITted code actually RUNS). The offline
	 * cross-compiler dump never executes JITted code, so skip their env here — otherwise auto_init would
	 * reference browser-only globals and fail to link into mono-aot-cross. */
	{ extern int mono_wasm_jit_storeguard; const char *sg = g_getenv ("MONO_WASM_JIT_STOREGUARD"); mono_wasm_jit_storeguard = (sg && *sg && *sg != '0') ? 1 : 0; } /* DEBUG: bounds-check every ref/addr-frame STORE to catch the wild store (traps at the culprit).
 * Emitted in mini-wasm-ir.inc, not in the emitter: check_store kind 0 in wasm_st (the ref
 * shadow-stack store, refbase + slot*4) and kind 1 in wasm_addr_st (addrbase + off). It also
 * disables the lazy GC frame and ref-slot elision, so every ref/addr vreg has a real slot to check.
 *
 * NOT the LOAD side: the ref shadow-stack load in wasm_ld and wasm_addr_ld are unguarded, and
 * OBJGUARD's kind 4 (wasm_guard_memaddr) covers membase loads but not frame-slot loads. R269
 * wasted time asserting this knob emitted nothing at all, from a grep of mini-wasm-emitter.inc
 * alone -- every low-level guard lives in mini-wasm-ir.inc. Grep BOTH before describing a knob.
 * default off */
	{ extern int mono_wasm_jit_objguard; const char *og = g_getenv ("MONO_WASM_JIT_OBJGUARD"); mono_wasm_jit_objguard = (og && *og && *og != '0') ? 1 : 0; } /* DEBUG: before every ref-field store, validate the object BASE is a live heap object (catches missed-ref/stale-base wild stores). default off */
#endif
	{ extern int mono_wasm_jit_missedref; const char *mr = g_getenv ("MONO_WASM_JIT_MISSEDREF"); mono_wasm_jit_missedref = (mr && *mr && *mr != '0') ? 1 : 0; } /* DIAG: names a missed ref. For every method, log any NONREF-classified i32 vreg used as a MEMBASE load/store base or virtual-call receiver (a stale one of these is the wild-deref corruptor), with its defining opcode -> pins which wj_opcode_is_nonref case is wrong. Bounded. default off */
	{ extern int mono_wasm_jit_refverify; const char *rv = g_getenv ("MONO_WASM_JIT_REFVERIFY"); mono_wasm_jit_refverify = (rv && *rv) ? atoi (rv) : 0; } /* 1=log, 2=assert classification-vs-structural-marking violations; default off */
	{ extern int mono_wasm_jit_entry_adopt; const char *ea = g_getenv ("MONO_WASM_JIT_ENTRY_ADOPT"); if (ea && *ea) mono_wasm_jit_entry_adopt = *ea != '0'; }
	{ extern int mono_wasm_jit_edge_sample; const char *es = g_getenv ("MONO_WASM_JIT_EDGE_SAMPLE"); if (es && *es) { int v = atoi (es); mono_wasm_jit_edge_sample = (v >= 0 && v <= 10000) ? v : 0; } }
#ifdef HOST_BROWSER
	{ extern void mono_wasm_jit_edge_start (void); mono_wasm_jit_edge_start (); }
	{ extern void mono_wasm_jit_t2_start (void); mono_wasm_jit_t2_start (); }
#endif
	e = g_getenv ("MONO_WASM_JIT_AUTO");
	mono_memory_barrier ();
	/* DEFAULT 1. This is the single switch that turns the whole JIT tier off, so it keeps its knob where
	 * the other settled booleans lost theirs -- it is the first bisect step for any "is this the wasm
	 * JIT?" question. It used to default OFF, which meant the tier existed only because the app turned
	 * it on. Set LAST, because writing a non-negative value here is what publishes "initialised" to the
	 * re-entry guard at the top; see the sentinel note at the initialiser. */
	mono_wasm_jit_auto = (e && *e) ? ((*e != '0') ? 1 : 0) : 1;
	if (!mono_wasm_jit_auto)
		mono_wasm_jit_osr = 0;   /* a loop is compiled without a call that counts */
}

/* The forced-compile routing is now JIT_FLAG_WASM_FORCE (per-compile), copied to cfg->wasm_jit_forced
 * in mini.c — the old __thread mono_wasm_jit_force flag is gone (it leaked across nested cctor-driven
 * compiles of unrelated methods; the per-compile flag is scoped correctly). */

#include <string.h>
#include <stdio.h>

/* Bench/measurement counters for the wasm method-JIT, mirroring the jiterpreter's stats infra so the
 * consumer's "Bench 60s" / heat-snapshot harness can A/B the JIT. All counting is gated behind
 * MONO_WASM_JIT_STATS so release builds pay nothing (the hot invoke/residual increments are skipped via
 * a predictable not-taken branch when off). The counters live in a single gint64 array (see the WJC_*
 * enum + mono_wasm_jit_count/_add/_max + the mono_wasm_jit_get_counter export in mini-wasm.h): one
 * source of truth, 64-bit so the per-frame transition counts can't overflow wasm32's 32-bit `long`. */
int mono_wasm_jit_stats = 0;            /* MONO_WASM_JIT_STATS=1 enables counting */
gint64 mono_wasm_jit_counters [WJC_MAX] = { 0 };

void
mono_wasm_jit_count (int idx)
{
	mono_atomic_inc_i64 (&mono_wasm_jit_counters [idx]);
}

void
mono_wasm_jit_add (int idx, gint64 v)
{
	mono_atomic_add_i64 (&mono_wasm_jit_counters [idx], v);
}

/* (mono_wasm_jit_max — a racy high-water setter — lived here. Its only counter was WJC_REF_HWM, the old
 * ref shadow stack's depth; both are gone. Reintroduce it if a future counter is a max rather than a sum.) */

/* Per-method emit LOG verbosity (MONO_WASM_JIT_VERBOSE), independent of the counters: 0 silent, 1
 * registered+invalid, 2 +bail, 3 +emit-enter. Default 0 so a stats run no longer floods stdout. */
int mono_wasm_jit_verbose = 0;
const char *mono_wasm_jit_watch = NULL;
int mono_wasm_jit_names = 1;
/* MONO_WASM_JIT_ORIGIN: the gap ledger's origin map -- each module carries a "wj.origin" custom section saying which
 * emitter construct / source method / IL offset every body byte serves (WasmOrigins, wasm-encoder.h). Adds bytes
 * and memory, changes no code. MONO_WASM_JIT_CAPTURE: print every emitted module once, base64, from the thread that
 * compiled it (WASM_JIT_CAPTURE lines), so the ledger can recompile the exact bytes the measured run executed. */
int mono_wasm_jit_origin = 0;
int mono_wasm_jit_capture = 0;
/* MONO_WASM_JIT_SITE_COUNT: the call-site census (plan2x wave 0). Every IR call instruction, at every tier, bumps its
 * own counter at a process-wide address (one add per call; the bytes stay identical on every worker), and
 * mono_wasm_jit_dump_stats prints each site's DELTA since the previous dump -- so with --dumps, which dumps at both
 * edges of the in-game window, the second dump is the window's exact call graph. Names the callee at emit time, so it
 * is a diagnostic: never on in a timing arm. */
int mono_wasm_jit_site_count = 0;
/* MONO_WASM_JIT_SITE_COUNT also counts each call it lowers by the FORM the assembler gave it (module-local, through the
 * f-slot, a computed index, a helper or AOT body: wasm-encoder.h WASM_SF_*), where the call is written, and prints the
 * live registry (group membership, tier, B4 edges) beside the sites. 2 = those counters only: nothing is added to the
 * stored body, so body sizes -- and B4's byte bound -- are an uncounted run's; the tier-2 cap leaves the counters out.
 * MONO_WASM_JIT_SITE_THREAD: comma-separated substrings of method full names. A thread that enters a matching method is
 * the SELECTED thread from then on, and every form counter has a twin that counts it alone. */
const char *mono_wasm_jit_site_thread = "MinecraftServer:tickServer,MinecraftServer:tickChildren";
/* MONO_WASM_JIT_ROLES: a counting instrument, never on in a timing arm. "1" (this spec) or a spec of the same shape
 * (mono_wasm_jit_role_match): a thread entering a JITted method the spec names stores its role -- 1 server, 2 render,
 * 3 worldgen worker -- in its scratch (WJ_SCRATCH_ROLE_OFF), and interp.c's per-role counters, the per-role call-site
 * census (with MONO_WASM_JIT_SITE_COUNT) and the shadow megamorphic caches count by it. Printed as `[wasm-jit role]`
 * lines at every stats dump, as deltas, so with --dumps the second dump is the in-game window. Adds a role store to
 * the named methods' prologues, a role load to every counted call (census only) and C work on the slow paths it
 * counts. */
const char *mono_wasm_jit_roles = "1=MinecraftServer:tickServer,MinecraftServer:tickChildren;"
	"2=net.minecraft.client.Minecraft:runTick,GameRenderer:render;"
	"3=NoiseBasedChunkGenerator:doFill,NoiseBasedChunkGenerator:buildSurface,NoiseBasedChunkGenerator:applyCarvers";
int mono_wasm_jit_roles_on = 0;
/* MONO_WASM_JIT_GCP_PURE=1: OP_ICONV_TO_I8 / _U8, OP_MEMORY_BARRIER and OP_SWITCH are not GC points
 * (wj_ins_is_gcpoint's inverted whitelist leaves them at its `default: TRUE`; each lowers to one wasm op or an if-chain
 * with no call). Sizing arm for the whitelist gap; default 0. Static only (262n census, one run a side, 2026-11-15,
 * runs/2026-11-15-levers2 c262n / cGCP): pin stores emitted -4.5%, slot-zeroing stores -16%; never timed. */
int mono_wasm_jit_gcp_pure = 0;
/* MONO_WASM_JIT_DELEGATE_DYN_PIC=1: a delegate whose target is a DynamicMethod (IKVM's method-handle delegates: IndyDirect,
 * DynamicBinder, LambdaForms) may enter the worker-local delegate PIC, its entry tagged with the dynamic-method epoch the
 * emitted hit re-checks (interp.c wj_delegate_pic_publish, R507). 0 keeps R507's refusal: every such call takes the C
 * resolver. 1 since 2026-11-16 (262n Q60 hwrun, server thread, build 29, 2026-11-16, alone n=2 against defaults n=3 (97.80-97.92 M cycles), runs/2026-11-16-levers5): cycles 93.56
 * (92.65-94.46) -4.4%, instructions -6.5%; the C resolver a second (262n role census) server 100.6 k -> 44, render
 * 171 k -> 2; worldgen workers (262c) 1.44 M -> 1.00 M -- the rest is site thrash: the emitted PIC and the C cache are
 * VCALL_WAYS (1) wide and shared LambdaForm invoker sites alternate sources (findings note "levers3"). */
int mono_wasm_jit_delegate_dyn_pic = 1;
/* MONO_WASM_JIT_ENTRY_POLL=0: the method-ENTRY safepoint emits only its tier-1 entry counter, not the action-word check.
 * Loop back-edge polls stay, and so do the interpreter's and AOT code's safepoints and the boundary drain, so a thread
 * still reaches a poll in bounded time (a loop-free call chain ends at the stack's depth). What it gives up: the
 * sampler's entry credit (R355 mode 2) and adoption at entry -- publications are adopted at the next loop poll or
 * interp->JIT re-entry instead. 1 = the entry poll as before. 0 since 2026-11-16 (262n Q60 hwrun, server thread, build 29, 2026-11-16, alone n=2 against defaults n=3 (97.80-97.92 M cycles), runs/2026-11-16-levers5):
 * cycles 95.38 (94.38-96.37) -2.5%, instructions -4.8%; the ledger's safepoint polls 4.66 -> 1.35 M instructions a tick
 * with the other levers on. */
int mono_wasm_jit_entry_poll = 0;
/* MONO_WASM_JIT_POLL_LOCAL=1: a body with a non-entry safepoint reads s.g (the ADDRESS of its worker's action word) once,
 * after the prologue, into a local, and every poll loads the action word through that local. V8 lowers each global.get
 * of an imported immutable global as instance -> globals buffer -> value (wasm-lowering-reducer.h LowerGlobalSetOrGet)
 * and removes a repeat only when an earlier one dominates it (late-load-elimination-reducer.h), so a loop poll whose
 * body has no dominating read re-derives the address every iteration: 7 x86 instructions in computeNext (findings note
 * 2026-11-18 evening, item 4). The cost is one value live across the body (R110: a method-long local is not free).
 * 0 = global.get at every poll.
 * THE 2026-11-20 SET -- POLL_LOCAL, T1_TEE, PIN_ALIAS=1, ILOFS_DEDUPE=1, DIVREM, T1_GLOBALS, PIC_L0=1 and F4 bit 16, shipped
 * together (plan snuggly-mapping-goblet phases 1-2): 262n Q60, server thread, n=3 a side, 0 skipped ticks (runs/2026-11-20-g1):
 * cycles 86.46 (86.04-86.85) -> 83.94 (82.42-85.51) M a tick, -2.9%, disjoint; instructions -4.9%, stores -12.0%, both
 * disjoint. mctick (quiet box, n=6): instructions -4.0% disjoint, cycles -1.9% overlapping. No per-knob split on the game;
 * on mctick ILOFS_DEDUPE and POLL_LOCAL carry most of the instructions, PIN_ALIAS and T1_GLOBALS read as base. */
int mono_wasm_jit_poll_local = 1;
/* MONO_WASM_JIT_T1_TEE=1: a tier-1 entry or loop counter tests the value it just stored, kept in a local, instead of
 * loading the word again. 0 = the reload. */
int mono_wasm_jit_t1_tee = 1;   /* (the 2026-11-20 set; measured at MONO_WASM_JIT_POLL_LOCAL) */
/* MONO_WASM_JIT_PIN_ALIAS: a call argument's carrier (the OP_MOVE the call lowering adds, E:wj_call_args) gets no
 * frame slot of its own when its SOURCE vreg is slotted anyway and nothing between the move and the call redefines
 * the source or reaches a GC point: the source's slot holds the same object for the call's whole duration, and its
 * SLOTZERO kill is moved past the call. 27.6% + 9.1% of the top 60 server functions' executed pin stores were such
 * copies (findings note 2026-11-18 evening, item 2). Not for forwarding calls (their carriers have no slot) nor for
 * address-taken or volatile sources. After SLOTZERO, every alias is re-checked (source still slotted, its kill after
 * the call); a failure restores the carrier's slot and counts WJC_PIN_ALIAS_BAD. 1 = on; 2 = on, plus an inline check
 * before each aliased call that the source's slot holds the carrier's value (a miss counts WJC_PIN_ALIAS_RT_BAD at run
 * time; both must read 0); 3 = the positive control: no kill extension, so BAD must fire (and is repaired: the carrier
 * keeps its own slot) and RT_BAD fires wherever the source's slot was zeroed before the call; 0 = off. */
int mono_wasm_jit_pin_alias = 1;   /* (the 2026-11-20 set; measured at MONO_WASM_JIT_POLL_LOCAL) */
/* MONO_WASM_JIT_PIN_COLD, a bit mask: a slotted write-through ref that only COLD GC points observe -- a call in an
 * out_of_line block or a conditional safepoint poll -- is not mirrored at its def; each
 * cold point stores the refs it observes (live across it, used by it, or a PIN_ALIAS carrier's source) right before
 * it, a poll inside its taken arm. Refs any hot GC point observes keep the def mirror, so (I2) holds at every GC
 * point. Eager-frame, clause-free methods without address slots or debug guards only; raises count as hot. Its
 * refs skip their SLOTZERO store and are LCSE-unpinned. Plan and soundness: wj_pin_cold_plan (emitter). Measured on the
 * M4 (2026-11-22, findings M2, within one binary, n=3 a side, both orders): jbox2d (best knob set) 1.83 -> 1.75 M cycles
 * a step (-4.4%, disjoint), 0.457 -> 0.436 ms; mctick (defaults) 20.06 -> 19.57 M cycles a tick (-2.5%, touching),
 * instructions -2.6% (disjoint). 262n, 262u and mcsr game runs clean (n=1 each, a smoke test). 2 = also EH methods in
 * R353's record mode, every ref live into a handler block kept hot (getBlockState's tier-2 module: 190 of its 335 stores
 * are slot stores): measured NULL on mctick (M5, 2026-11-23, n=3 a side, both orders: 17.70 vs 17.71 M cycles a tick;
 * verify modes 0), so not the default. 4 = a call in a guarded inline's fallback block (bb->wasm_cold, which is NOT
 * out_of_line: the M2 plan treated those calls as hot) is cold too: mctick (M4, goal protocol, one binary, n=3 a side,
 * both orders, 2026-11-23, findings M12b) 15.81 -> 15.28 M cycles a tick, 3.95 -> 3.81 ms (ranges touch), instructions
 * -2.3%; jbox2d level; cold refs 55 k -> 69 k; 262u / mcsr mcbench clean. 8 = a call in a block that mono_replace_ins
 * split off a fallback or an out_of_line block (bb->wasm_cold_tail, branch-opts.c) is cold too: decomposition splits a block
 * and the tail carries neither flag, so bit 4 and out_of_line miss every such call behind a decomposed instruction (how
 * many calls that is on mctick is not measured). 1 = clause-free methods only. 0 = off. */
int mono_wasm_jit_pin_cold = 5;
/* MONO_WASM_JIT_SLOT_SHARE: write-through pin slots are shared by refs never live at the same time (wj_slot_share,
 * emitter: block liveness over the slotted write-through refs, an interference graph, greedy colouring). Without it
 * every slotted ref vreg has a slot of its own, and the linear-memory frames under an entity tick are KB deep on a 32 KB
 * L1D (e108's census of mctick's B4 bodies: LivingEntity.baseTick 3,360 B, ServerPlayer.doTick 3,392, Entity.move 928,
 * findings 2026-12-05). Refs live into a handler or touched in one, PIN_COLD's cold refs, volatile / indirect variables
 * and address-taken or slot-homed refs keep private slots; a SLOTZERO kill, the prologue's argument copies, a dreg's own
 * sources and PIN_ALIAS's sources are the constraints beyond liveness (the function's comment). Eager-frame methods
 * without address slots or debug guards only; shared refs are LCSE-unpinned. A bit mask: 1 = on; 2 = the positive control
 * (every candidate in one slot, interference ignored: GC stress must fail); 4 (with 1) = PIN_COLD's cold refs share too: a
 * cold ref's slot is written only by the flush before each cold GC point that observes it and read only during that point,
 * so it interferes with what that point observes and with nothing at defs. Unmeasured. 0 = off. */
int mono_wasm_jit_slot_share = 0;
/* MONO_WASM_JIT_HASH_INLINE: RuntimeHelpers.GetHashCode (object) / TryGetHashCode (object) -- Java's identity hash under
 * IKVM, Object.GetHashCode -- read the lock word inline (null, no hash yet or inflated: InternalGetHashCode / 0), as the
 * interpreter's MINT_INTRINS_GET_HASHCODE does with a C call. The managed ObjectHeader.TryGetHashCode takes `ref o` and an
 * `out int`, so the JIT gave Object.hashCode a 64-byte frame and a store/reload per step: 44 us a mctick tick of self time
 * against TeaVM's 1.5 (M16, 2026-11-23). mctick (M4, goal protocol, one binary, n=4 / n=3, both orders, 2026-11-23):
 * 15.72 -> 15.22 M cycles a tick (-3.2%), 3.930 -> 3.800 ms, disjoint; 254 sites. 0 = off. */
int mono_wasm_jit_hash_inline = 1;
/* MONO_WASM_JIT_SELECT (G1, findings M48), a bit mask: 1 = if-convert short diamonds and one-armed ifs of pure, non-faulting
 * instructions into wasm `select`s in tier-2 compiles (wj_select_run, mini-wasm-ir.inc); 2 = in tier-1 compiles too; 4 =
 * diamonds only; 8 = float compares only; 16 = arms of moves only. V8 does not if-convert (on arm64 a wasm select is fcsel /
 * csel, the same if/else a branch), and jbox2d's mispredicts sit in such shapes (AABB.combine 19%, TimSort.binarySort 16% of
 * discarded samples, M48). Every shape at once (3) was 1.4% slower on jbox2d: most converted branches were predictable
 * (findings M50). 31 = tiers 1 and 2, float-compare diamonds whose arms are moves (an arm's re-read of a field the branch block
 * already loaded counts as a move, M55): jbox2d (R440 protocol, one binary, knob only, n=3 a side, 2026-11-25, findings M56)
 * 0.3930 -> 0.3693 ms/step (-6.0%, disjoint; AABB.combine's four min/max become fcsel); mctick (goal protocol, n=4 a side)
 * 3.676 -> 3.638 ms/tick (-1.0%, overlapping); 262n / 262u / mcsr mcbench verdict ok; 16-run mctick fault gate clean.
 * 32 = also fold branch chains (`if (c1) goto X; if (c2) goto X`, the second block speculable) into one branch on c1 | c2
 * (wj_bchain_run), float compares only unless 64 is set too: AABB.testOverlap's exits (findings M82). 0 = off. */
int mono_wasm_jit_select = 31;
/* MONO_WASM_JIT_FILL=<bytes>: a loop that stores one invariant value into consecutive array elements (`for (i = s; i < n;
 * i++) a[i] = v;`, java.util.Arrays.fill's body) gets a branch-free guard in its preheader that, when the range is in
 * bounds, at least this many bytes long and v is one byte repeated, does the stores as one wasm memory.fill and leaves the
 * loop nothing to do; otherwise the loop runs as before, the slow path, and throws where it did (wj_fill_run,
 * mini-wasm-ir.inc, has the shape). V8's memory.fill is a bounds check and std::memset (wasm-external-refs.cc
 * memory_fill_wrapper), which stores each aligned 2- or 4-byte element with one store on x64 and arm64, so a racing reader
 * sees no torn element: what Java and .NET promise for those widths. Why: EntityCulling's
 * OcclusionCullingInstance.resetCache, a 4 MB Arrays.fill (byte[], 0) per cull, was 18-39% of a core on the N6000
 * (findings 2026-12-07). `[wasm-jit fill] loops=` counts versioned loops. 0 = off. */
int mono_wasm_jit_fill = 64;
/* MONO_WASM_JIT_ARRAYCOPY: a call to System.Array.Copy (Array, int, Array, int, int) in JIT code calls
 * mono_wasm_jit_arraycopy first, which copies when the bounds hold and both arrays have the same vtable (a vector: same
 * type, so every element is storable: memmove, or the bulk ref copy + card marks) or are two reference vectors whose
 * elements it checks one by one as it stores them; it returns 0 otherwise, and the call to Array.Copy itself throws,
 * converts or casts. Array.Copy is AOT'd C# that checks its arguments in managed code before an icall copies. IKVM's
 * System.arraycopy reaches it through ByteCodeHelper.arraycopy's inlined same-type fast path (the IKVM fork, 2026-12-08).
 * Until 2026-12-08 this intercepted IKVM's ByteCodeHelper.arraycopy by name, and IKVM's own copy was AOT'd C#: per
 * element a loop check, two frame stores and a card mark (jbox2d's TimSort: 3.5% of the step, M14). That form was
 * default 1 from 2026-12-01, promoted with IKVM_STATIC_FINAL_CONST and S2_HOT_LIMIT=240 as one combination (findings
 * M95: on the N100 proxy jbox2d -1.4% cycles, mctick -1.9%, mcgen level, n=4 / 2 / 2 disjoint; M4 P-cores jbox2d level,
 * mctick -1.7%; measured together, not apart); the Array.Copy form's own reading is in the findings log (2026-12-08).
 * 0 = off. */
int mono_wasm_jit_arraycopy_on = 1;
/* MONO_WASM_JIT_CLONE: Object.MemberwiseClone () in JIT code -- what an inlined Array.Clone () is, and Java's array.clone ()
 * and Enum.values () with it -- calls mono_wasm_jit_clone first, which copies a vector and returns NULL for anything
 * else. The icall itself is reached through the interpreter, with two pinned GC handles a clone: ~0.6 M cycles a frame
 * of 26.2's render thread (ChunkSectionLayer.values () per section drawn, findings 2026-12-23). 0 = off. */
int mono_wasm_jit_clone_on = 1;
gint32 mono_wasm_jit_clone_sites;   /* calls emitted; `[wasm-jit clone]` */
/* MONO_WASM_JIT_NATIVE_FAST: mono_wasm_jit_native_enter / _exit do the state change themselves where no suspend is
 * wanted, which is all but a few of them. 0 = the general transition always. */
int mono_wasm_jit_native_fast = 1;
/* MONO_WASM_JIT_ILOFS_DEDUPE: an EH-record method's block skips its IL-offset store when every predecessor has the same
 * offset and region and reaches it by a plain edge, so the record already holds it (60% of getBlockState's executed
 * IL-offset stores repeat, findings note 2026-11-18 evening). Exclusions at the emitter (E: the il_offsets loop); R353
 * record mode only. 1 = on; 2 = on, each skipped store replaced by a check that counts WJC_ILOFS_DEDUPE_RT_BAD and stores
 * on a miss (must read 0); 3 = mode 2 plus handler entries, the positive control (RT_BAD must fire, and is repaired);
 * 0 = off. */
int mono_wasm_jit_ilofs_dedupe = 1;   /* (the 2026-11-20 set; measured at MONO_WASM_JIT_POLL_LOCAL) */
/* MONO_WASM_JIT_DIVREM=1: drop mono's INT_MIN / -1 OverflowException test before a signed 32-bit division whose block is
 * entered only through IKVM's own `divisor != -1` branch (E: wj_divrem_prune). Cursor3D.advance, four divisions a call,
 * executes 1.70 M instructions a tick against HotSpot's 0.26 M (findings note 2026-11-18 evening). 0 = keep the test. */
int mono_wasm_jit_divrem = 1;   /* (the 2026-11-20 set; measured at MONO_WASM_JIT_POLL_LOCAL) */
/* MONO_WASM_JIT_T1_GLOBALS=1: a tier-1 body's entry and loop counters live in module-defined globals (WASM_RELOC_GLOBAL),
 * which V8 keeps in the instance's globals buffer beside the s.* values those bodies already load, instead of in words
 * scattered over the heap. An S2 entry record (read by C: site frequencies) gets 64 added every 64 entries and keeps
 * the tier-2 test (E: the S0 counter). Counts become per instance. The gate is cache and TLB misses in the tier-1
 * rows, not instructions (plan snuggly-mapping-goblet 2.3). 0 = the heap words. */
int mono_wasm_jit_t1_globals = 1;   /* (the 2026-11-20 set; measured at MONO_WASM_JIT_POLL_LOCAL) */
/* MONO_WASM_JIT_PIC_L0: a compact virtual site (VSITE_COMPACT) checks two module globals -- the receiver vtable and the
 * f-slot of its last PIC hit on this instance -- before the worker PIC; a way-0 or F9 hit refills them, a miss takes
 * the stub as before (so the call profile is fed as before). The f-slot came out of this pthread's PIC, so it is
 * admitted here, and an instance lives within one pthread (R293). The globals sit in the instance's globals buffer
 * beside the s.* values, where the PIC is a per-thread array the site reaches through two loads and a bounds check
 * (plan snuggly-mapping-goblet 2.2: the gate is the IC rows' misses). 1 = on; 2 = on, and every L0 hit tests the
 * f-slot's liveness (WJC_PIC_L0_NOTLIVE must read 0); 0 = off. */
int mono_wasm_jit_pic_l0 = 1;
/* MONO_WASM_JIT_B4_IC=<percent>: a compact virtual site's profiled targets that hold at least this % of its observations
 * become B4 edges (weighted by that share of the site's own exact counter, bumped while the body is framed alone), so the
 * planner can co-locate an IC's hot targets with the caller: a call_indirect into the same instance is cheaper on the
 * instance data and is what V8's CallIndirectIC can inline (builtins/wasm.tq). With B4 framed, 85% of IC-published
 * targets sat in another module (mctick, 2026-11-20). Needs MONO_WASM_JIT_B4_EXACT. 0 = named calls only.
 * Null on 2026-11-20 with 16-member groups (a target its callers share can sit with one of them). Pays only inside the
 * consolidation's bigger groups (CONSOL_MAX / CONSOL_BYTES, below: findings M93): B4_IC=20 alone level, with 256 / 2 MB
 * groups mctick -1.8% on the M4's P-cores (n=4, overlapping, e29) and -1.2% on the N100's core (n=3, overlapping, l11);
 * 10 was 6.4% worse than 20 (e28). */
int mono_wasm_jit_b4_ic = 20;
/* MONO_WASM_JIT_MAX_PARAMS: the largest wasm functype a JIT body or call site may use (this, args and the frame-base
 * argument), from 16 (the old fixed limit) up to WASM_FUNCTYPE_MAX_PARAMS (24): args spill into the per-thread scratch at
 * 8 bytes a slot below the result slot at 192, and the residual path passes > 16 through many_args. A method that calls
 * or is anything wider bails `call nargs` / `callee nargs+sp` and stays in the interpreter for good -- on 26.2's world
 * generation CaveWorldCarver.createTunnel (19 params), CanyonWorldCarver.doCarve, the carvers that call them,
 * NoiseRouter.mapAll (a 15-argument constructor) and a jigsaw lambda factory: 14% of the bench thread through interpreted
 * frames, 5.7% at 24. Default 24 since 2026-12-01 (findings M94/M95): mcgen -3.4% cycles on the N100 proxy (nyatop,
 * n=2 vs 4, disjoint), -7.2% on the M4's P-cores (n=2 vs 4, disjoint); jbox2d and mctick level on both; game gate and an
 * 8-run mctick fault gate clean. */
int mono_wasm_jit_max_params = 24;
/* MONO_WASM_JIT_S2 (plan2x S2), a bit mask:
 *   1  tier-1 bodies count their entries and every managed call site, into process-wide records keyed by identities
 *      (mini-wasm-ir.inc, WjS2Rec). One load/add/store per site and per entry, in tier-1 code only;
 *   2  tier 2's ordinary inliner reads them: a site that never executed while its root ran is not inlined, and a hot
 *      one gets MONO_WASM_JIT_S2_HOT_LIMIT IL bytes instead of the static limit. Needs bit 1.
 *   4  the same for GUARDED-INLINE sites: tier 1 also counts a guarded inline's hot arm (its fallback call is counted
 *      by bit 1), and tier 2's GI size gate reads hot arm + fallback. Needs bits 1 and 2. The gate skips CHA-guarded
 *      inlines (R396), which therefore pass no frequency to the sites nested in them;
 *   8  a CHA-guarded inline passes its frequency (hot arm + fallback, when non-zero) as the S2 context of the sites nested
 *      in it, and nothing else: no cold refusal and no raise for the inline itself. Needs bits 1, 2 and 4. e91 (mctick, S2=7):
 *      ~34 k of ~70 k tier-2 S2 reads still "unknown"; e93 (M4 P-cores, with VSITE_W0FIRST): 15 against 7 cuts unknown 32.6 ->
 *      25.0 k and raises 1.2 -> 2.0 k, and moves nothing (mctick +0.5%, jbox2d -0.9%, window calls +2%). Off. */
int mono_wasm_jit_s2 = 3;   /* b4 census (2026-10-01, server tick, P-cores): -2.2% cycles, -7% calls on top of S0 (R387) */
int mono_wasm_jit_s2_min = 64;          /* MONO_WASM_JIT_S2_MIN: root entries before its counts are trusted */
int mono_wasm_jit_s2_hot_pct = 25;      /* MONO_WASM_JIT_S2_HOT_PCT: hot at >= this many calls per 100 root entries */
/* MONO_WASM_JIT_S2_HOT_LIMIT: IL-byte limit at a hot site. 280 since 2026-12-04; 240 from 2026-12-01 (jbox2d's
 * MathUtils.sinLUT is 206 IL bytes, findings M90; promoted with ARRAYCOPY and IKVM_STATIC_FINAL_CONST as one combination,
 * MONO_WASM_JIT_ARRAYCOPY has the numbers); 200 before. 280 against 240 on the N100 proxy (Gracemont, cycles under perf E):
 * jbox2d -2.7% (g47, n=6 a side; -3.9% / -1.1% within each tier-2 landing; AABB.combine inlines), mcgen -2.5% (g49, n=2,
 * disjoint), mctick -0.9% (g49, n=3, overlapping). The M4's P-cores read jbox2d -0.4% (e95). Gates (e101, M4): 262n x2,
 * 262u x2 and mcsr ok with 0 GC suspend timeouts; 8 / 8 mctick runs clean. */
int mono_wasm_jit_s2_hot_limit = 280;
int mono_wasm_jit_s2_hot_cost = 800;    /* MONO_WASM_JIT_S2_HOT_COST: inline_method's cost cap at a hot site */
int mono_wasm_jit_s2_budget = 3000;     /* MONO_WASM_JIT_S2_BUDGET: IL bytes per root admitted above the static limit */
int mono_wasm_jit_s2_cold = 1;          /* MONO_WASM_JIT_S2_COLD: 1 = never inline a site that never executed */
/* MONO_WASM_JIT_S2_BB (plan velvety-cocke A phase 2): every tier-1 block sets a flag the first time it runs, in an S2 record
 * keyed (NULL, the block's IL buffer, IL offset | WJ_S2_BB) -- one record per IL block, shared by every tier-1 body that
 * holds it (wj_s2_bb_flag). 1 = the flags only (the outlining census then also seeds tier-2 regions with blocks whose flag
 * is still 0); 2 = also, at tier 2, branch-hint a successor no tier-1 body ran (WJ_COND_HINT, `[wasm-jit prof-hints]`).
 * Costs tier 1 a load and a branch per block executed. */
int mono_wasm_jit_s2_bb = 0;
/* MONO_WASM_JIT_S3 (plan2x S3, class-hierarchy analysis), a bit mask -- see mono_class_cha_word (class-setup-vtable.c)
 * for the record, which is kept whenever this is non-zero:
 *   1  guarded inlining: a virtual site with no profile prediction whose base no loaded class overrides inlines the
 *      base behind a one-load guard on its word;
 *   2  the emitter's devirt arm: such a site calls the base's f-slot behind the same guard instead of the IC;
 *   4  verify: a CHA arm also checks the receiver's vtable slot, and counts a mismatch (must read 0);
 *   8  bits 1 and 2 at tier 2 only -- CHA's extra code at both tiers cost +319 MiB peak VmData (R397);
 *  16  with 1: a PROFILE prediction naming the base itself takes the CHA word instead of its receiver guard, which loads
 *      the receiver's header (a vtable guard) and, for a method-identity guard, vt->klass->vtable[slot] too (M11).
 * 11 = arms + GI at tier 2: b10 census (2026-10-02, server tick, P-cores, on the S0 + S2 base) -4.9% cycles, peak
 * VmData +32 MiB (R398); both tiers (3) -5.7% at +326 MiB. 27 = 11 + 16: mctick (M4 Mac, goal protocol, one binary,
 * n=3 a side, both orders, 2026-11-23) 16.28 -> 15.90 M cycles a tick, 3.98 -> 3.86 ms (ranges touch); jbox2d level;
 * 8,251 sites converted, `[wasm-jit s3] wrong=0`. */
int mono_wasm_jit_s3 = 27;
/* MONO_WASM_JIT_T2_STRICT (plan2x S0b): 1 = a tier-2 compile that fails on T2_MAX_BODY is retried ONCE at tier 2 with
 * strict inlining (mono_wasm_force_compile) before the tier-1-policy downgrade; 0 = straight to the downgrade. Neutral
 * before VSITE_COMPACT, because the giants still missed the cap (R390); with it, part of R466's bundle (see there). */
int mono_wasm_jit_t2_strict = 1;
int mono_wasm_jit_t2_strict_limit = 20;   /* MONO_WASM_JIT_T2_STRICT_LIMIT: IL bytes at an unknown or warm site, strict */
/* MONO_WASM_JIT_S4 (plan2x S4), a bit mask: 1 = rewrite the loads the S4 census proves redundant within an extended
 * basic block into moves, in tier-2 compiles; 2 = in tier-1 compiles too. See wj_s4_run (mini-wasm-ir.inc). It must run
 * before local coalescing (R433: after it, a rewritten load could read another vreg's local). jbox2d -1.3 to -1.7%,
 * overlapping (R433); on Minecraft ~6,450 loads rewritten in ~960 tier-2 compiles per run, three clean runs (R433, R439).
 * 4 = a join whose predecessors are all processed starts from the entries every predecessor holds (without it a join
 * starts empty, so each guard diamond resets the table); 8 = a constant base (a CHA word, a static) matches another
 * vreg holding the same constant. Bits 4 and 8 measured null on both benches (findings M46). 16 (G2, findings M48) = a store of
 * one value kind (f32 / f64 / i64 / 4-byte int-or-ref / sub-word) does not kill a cached load of another kind on an object base
 * (wj_s4_kind; not in CoreLib methods). 64 (findings M53) = a load's base is matched through single-def copies. 32 (G3, findings M49) = a load the S4 loop summary proves invariant (no call, no
 * aliasing store; the loop's own safepoint poll exempt) moves to the loop's preheader; its null check stays in the loop, since
 * a wasm load from a null base reads low memory instead of trapping. 128 = cold-edge compensation: a join whose other
 * predecessors are cold one-successor blocks (a guarded inline's fallback) keeps what its hot predecessors hold, and the first
 * hit on such an entry reloads it at the end of each cold predecessor (wj_s4_cold_pred, mini-wasm-ir.inc); it moves S4 to the
 * emitter's early call. Default 1. */
int mono_wasm_jit_s4 = 1;
/* MONO_WASM_JIT_S4_SEL="lo-hi" (diagnostic, R432): S4 applies only to methods whose full-name hash (g_str_hash % 4096)
 * lies in [lo, hi], and every compile it rewrote prints WASM_JIT_S4_APPLIED <tier> <loads> <hash> <method>. For
 * bisecting a miscompile by method; -1 = every method, no print. */
int mono_wasm_jit_s4_sel_lo = -1, mono_wasm_jit_s4_sel_hi = -1;
/* MONO_WASM_JIT_B4 (plan B4, R442-R445): 1 = tier-2 bodies record their direct-call edges weighted by tier-1 S2 site
 * counts, and every stats dump prints the hot-set partition mono_wasm_jit_b4_plan would form (a dry run); 2 = also frame
 * it (mono_wasm_jit_b4_step, B4_GROUPS budget). Minecraft tick -2.4% cycles / -1.4% instructions, jbox2d -1.5%, peak
 * VmData unchanged (R445, n=3); unbudgeted it cost +460 MiB (R444). */
int mono_wasm_jit_b4 = 2;
/* MONO_WASM_JIT_B4_MAX / _BYTES: plan B4's group bound, members (self included) and summed body bytes. 64 / 262144 since
 * 2026-11-26 (findings M64-M67): mctick (26.2 server tick, M4, one binary, three batches in both orders) 16 / 65536 n=12
 * 3.416-3.617 (3.531) ms/tick against 64 / 262144 n=11 3.405-3.517 (3.471), -1.7%, overlapping, the same sign in every batch;
 * jbox2d level (0.3484 vs 0.3478, n=4). Game smoke ok (262n 344 / 341 fps, 262u 59.7, mcsr 98.9); 16-run fault gate clean.
 * B4_MERGE=1 on top read +3.4% (M65). */
int mono_wasm_jit_b4_max = 64;
int mono_wasm_jit_b4_bytes = 262144;
/* MONO_WASM_JIT_B4_GROUPS: groups framed per process, then B4 stops (R445: unbudgeted framing cost +460 MiB peak
 * VmData, R444). MONO_WASM_JIT_B4_MERGE: 1 = a planned group absorbs the whole groups its members already sit in. */
int mono_wasm_jit_b4_groups = 256;
int mono_wasm_jit_b4_merge = 0;
/* MONO_WASM_JIT_B4_PER_PLAN: groups framed per plan, hottest first (R446); MONO_WASM_JIT_B4_PLAN_SAMPLES: tier-2-body
 * safepoint samples between plans, beside the growth trigger -- so plans keep coming once the tier stops growing. */
/* MONO_WASM_JIT_LIT_RESCUE: 1 = a managed-object constant that reaches the emitter without its literal-table slot
 * (inst_p1) takes the slot this compile interned for the same pointer value (WjLitNote, mini-wasm.h) instead of failing
 * the compile at "managed pconst not interned". 2026-11-11, 26.2: that bail keeps ServerChunkCache.getChunk (25.6 k
 * calls a tick from its tier-1 body), Level.getEntities, ServerLevel.tickNonPassenger and Minecraft.runTick at tier 1.
 * M4, 2026-11-23 (findings M10): every unslotted constant was a System.String (cast elimination's OP_MOVE and copy
 * propagation fold it without inst_p1); with the rescue, mctick's tier-2 downgrades 17 -> 1 and getChunk compiles at
 * tier 2 (149 inlines); one binary, n=3 a side, both orders: 4.043 (4.021-4.072) -> 3.904 (3.865-3.973) ms/tick,
 * disjoint; 262u and mcsr clean. 0 = fail the compile. */
int mono_wasm_jit_lit_rescue = 1;
gint32 mono_wasm_jit_lit_rescued, mono_wasm_jit_lit_unslotted;
/* MONO_WASM_JIT_B4_EXACT: 1 = a tier-2 body's named call sites count themselves while the body is framed alone (the
 * serializer writes the counter; a group module carries none), and the planner weighs an edge by that count, one edge
 * a caller-callee pair. MONO_WASM_JIT_B4_DELAY: seconds after the JIT came up before B4 plans or frames anything, so
 * the first groups are formed from counts taken in the world rather than at boot (a framed member never moves, R445).
 * 2026-11-11 census, 26.2 server thread: the old weights hold 26% of the named calls in one group where exact
 * counts allow 76% at the same caps (findings log). B4_EXACT is 1 since 2026-11-12 with MONO_WASM_JIT_B4_QUIET (the
 * set and its numbers are at MONO_WASM_JIT_SP_ARG); B4_DELAY stays 0, the quiet gate does its job without a clock.
 * jbox2d pays the counters and frames nothing: its ~7 s measured run is shorter than the gate (0.610 against 0.602-0.613
 * ms a step, two runs an arm). */
int mono_wasm_jit_b4_exact = 1;
int mono_wasm_jit_b4_delay = 0;
/* MONO_WASM_JIT_B4_QUIET=<pct> (0 = off): B4 plans and frames only while the edge-carrying tier is QUIET -- over the
 * last window of planner samples (tier-2-body safepoint samples: executed work, not wall time) it grew by at most
 * <pct> percent. A window is as long as all the samples before it, from 1000 up to MONO_WASM_JIT_B4_QUIET_WIN. The
 * delay's purpose without its clock: a workload that is still compiling its hot set has not shown its call counts
 * yet. On 26.2 the gate opens ~125 s after the world is joined (one census). 5 since 2026-11-12, measured as part of
 * the set at MONO_WASM_JIT_SP_ARG.
 * MONO_WASM_JIT_B4_PER_PLAN stays 16 under the gate: at 64 the ~155 groups are framed in three plans, the server tick
 * reads -10.6% (n=4) against -8.8% (overlapping), and partition_alloc steps +115 to +644 MiB in one sample in 7 of 7
 * runs -- 4 of them end over the 8 GiB a sandboxed renderer gets; at 16 the largest step was +9 / +50 / +158 and none
 * did (2026-11-12, findings notes "the fault and memory gate" and "F's memory step"). */
int mono_wasm_jit_b4_quiet = 5;
int mono_wasm_jit_b4_quiet_win = 15000;
/* MONO_WASM_JIT_B4_QUIET_SMALL=<bodies> (0 = off): while the edge-carrying tier holds fewer than this many bodies, a quiet
 * window is 250 samples, not 1000 and up, and is quiet only if the JIT registry also grew by at most 16 (mini-wasm-batching.inc
 * wj_b4_delayed). A short workload never got a second window: jbox2d's first closes ~5.5 s in at "bodies 0 -> 56, GROWING"
 * (growth from an empty tier always reads so) and the run ended before the next, so it framed no group although its dry-run
 * plan holds 97.9% of the edge weight in 7 groups. Without the registry test a 26.2 boot's lull opened the gate at +8.6 s and
 * framed 19 groups of boot code; with it the boot's windows read GROWING (registry +500 to +10,000 a window) and 262n frames
 * nothing early (findings M37, M38). Measured (M4, one binary, d s s d d s s d, 2026-11-25): jbox2d 0.4257 -> 0.3993 ms/step
 * (-6.2%, disjoint; 6 groups in one plan); mctick 3.699 -> 3.673 ms/tick (-0.7%, n=2). Default 128 since 2026-11-25. */
int mono_wasm_jit_b4_quiet_small = 128;
/* MONO_WASM_JIT_B4_SEED, a bit mask (2026-11-16, lever 7 of the levers3 round):
 *   1  the partition starts from the framed groups, each one set and frozen (wj_b4_partition), so a plan pairs fresh
 *      members with each other instead of spending a fresh callee on a framed caller the framing step will leave out;
 *      ignored under B4_MERGE;
 *   2  a body that replaces another on the same descriptor starts each edge from what the old body's edges to the same
 *      callee had counted (WjEdge.base), so a re-emission does not reset its weight to 0.
 * Offline, on the 2026-11-15 c262n census's own counts (server thread, named JIT calls inside one group): as framed
 * 54.5%; the planner's end-of-run edges partitioned around the framed groups 62.2%; with tier-1 callers' exact counts too
 * 68.6% (runs/2026-11-16-levers3/colo/why.py). Online (262n censuses, one run an arm, 2026-11-16): module-local named
 * calls server 58.8 -> 70.5%, render 64.2 -> 80.0%, groups framed 46 -> 218 of the 256 budget. Bit 2 alone is nearly
 * inert (5 edges inherited a run without B4_T1). 3 since 2026-11-16 (262n Q60 hwrun, server thread, build 29, 2026-11-16, alone n=2 against defaults n=3 (97.80-97.92 M cycles), runs/2026-11-16-levers5):
 * cycles 93.44 (91.47-95.40) -4.5% (the spread is plan timing); 262u peak VmData 7,990 MiB against 8,228 / 8,293. */
int mono_wasm_jit_b4_seed = 3;
int mono_wasm_jit_b4_per_plan = 16;
int mono_wasm_jit_b4_plan_samples = 5000;
/* MONO_WASM_JIT_B4_T1: tier-1 bodies record edges too (R447: 52% of the tick's entries into ungrouped callees come
 * from tier-1 callers -- its giants never reach tier 2). On, with 256 KB anchors, it cost +759 MiB peak VmData and put
 * both runs over 8 GiB (R448; R449's split of that cost was confounded by a missing CPU pin). MONO_WASM_JIT_B4_ANCHOR:
 * the bound on a group's largest member, which B4_BYTES excludes, so a giant can anchor a group of its callees. */
int mono_wasm_jit_b4_t1 = 0;
int mono_wasm_jit_b4_anchor = 262144;
/* MONO_WASM_JIT_B4_DOWN: the downgrade recompile -- a tier-2 body over T2_MAX_BODY, recompiled at the ordinary policy
 * (mono_wasm_force_compile) -- records edges, though it is a tier-1 compile. ~30 bodies per run, the tick's giants
 * among them: ~13% of the server thread's JIT entries are theirs (R450). */
int mono_wasm_jit_b4_down = 0;
/* MONO_WASM_JIT_B4_COPY: B4 leaf copies -- a framed group also carries PRIVATE copies of its members' callees whose f-body
 * is at most this many bytes and that sit outside the group (R452; mini-wasm-batching.inc WjB4CopyRef). 0 = none.
 * MONO_WASM_JIT_B4_COPY_BYTES / _MAX: the copies' byte and count budget per group. */
int mono_wasm_jit_b4_copy = 0;
int mono_wasm_jit_b4_copy_bytes = 16384;
int mono_wasm_jit_b4_copy_max = 32;
/* MONO_WASM_JIT_B4_HOT (plan typed-spindle P2, the hot-set ceiling experiment): N > 0 replaces the B4 edge partition
 * with the N hottest live bodies, tier 1 and tier 2 alike (mono_wasm_jit_im_body_samples since the previous plan), edge-
 * connected members kept together and packed into as few groups as B4_MAX / B4_BYTES allow -- ONCE, at the first plan at
 * least MONO_WASM_JIT_B4_HOT_DELAY seconds after the JIT came up (no B4 groups form before it). Memory is not budgeted.
 * Run it with B4_MERGE=1 (a member framed at compile time brings its siblings) and B4_PER_PLAN >= its group count. */
int mono_wasm_jit_bytes_check = 0;   /* MONO_WASM_JIT_BYTES_CHECK, R462: see wj_bytes_check */
int mono_wasm_jit_b4_hot = 0;
/* MONO_WASM_JIT_B4_HOT_T2: B4_HOT takes tier-2 bodies only (not downgrade recompiles); see wj_b4_hot_partition. 0 = tier 1 too. */
int mono_wasm_jit_b4_hot_t2 = 0;
int mono_wasm_jit_b4_hot_delay = 250;
gint64 mono_wasm_jit_start_ms;
/* Safepoint samples taken inside tier-2 bodies, process-wide (interp.c mono_wasm_jit_t2_sample): the planner's clock. */
volatile gint32 mono_wasm_jit_b4_samples;
/* Edge-carrying bodies stored so far (wj_body_take); the B4 drainer re-plans once this has grown by 32. */
volatile gint32 mono_wasm_jit_b4_bodies;
/* plan2x S3 verify mode's mismatch count, bumped by emitted code (its address is baked). */
gint32 mono_wasm_jit_cha_wrong;
/* MONO_WASM_JIT_F4 (plan2x F4, dispatch guards), a bit mask:
 *   1  a vreg every def of which is `load [object + 0]` -- a vtable, malloc'd and never moved -- is not a ref, so
 *      it is never pinned (the fixpoint and the deref-base rule both pinned it);
 *   2  the IC and the devirt arm reuse the vtable vreg mono's IR already loaded instead of loading [this] again
 *      (V8 eliminates no wasm memory load, R378);
 *   4  the IC's method-identity fallback (R311) remembers the last vtable it matched, in the PIC entry, so an
 *      alternating second class pays one load instead of vtable->klass->vtable[slot];
 *   8  the same memo for a devirt arm's MID guard, in a process-wide word per arm (its target is baked).
 *  16  (needs 1) bit 1 as a greatest fixpoint that also takes a move of a vtable vreg (S4 turns a
 *      repeated [obj+0] load into one) and `load [vtable + 0]` -- MonoVTable.klass, a MonoClass * in metadata, never
 *      moved -- and moves of that: 5.1% of the top server functions' executed pins (findings note 2026-11-18 evening).
 * See the g2 ledger: 3.41 M cycles/tick in 4+-load dispatch chains, PIN 1.12. Shipped with the wave-1 set: the
 * b2 census (2026-10-01, Minecraft server tick, P-cores, b t t b, 0 skipped ticks): F4=15 + F9=1 + INLINE_BFI=1 +
 * IKVM_LAZY_SIGDEPS + IKVM_LAZY_ARITY together, cycles 94.00 -> 89.04 M/tick (-5.3%, spreads 1.4% / 2.0%, R382).
 * Measured as one set; no per-lever split. The mapping diff puts PIN at -0.36 M; bit 2 was dead in that build (R382) and is
 * validated by b3's gates, not timed. Bit 16 joined with the 2026-11-20 set (measured at MONO_WASM_JIT_POLL_LOCAL). */
int mono_wasm_jit_f4 = 31;
/* MONO_WASM_JIT_F9 (plan2x F9): bit 1 = the megamorphic cache. A one-way PIC misses on every receiver change at a
 * site with many classes (g2: one GoalSelector wrapper, class_4135:method_6264, alone took 0.35 M cycles/tick of
 * resolve + admit_live + publish); the C resolver's own memo still costs the helper call. A per-thread table of
 * (vtable, base) -> admitted f-slot, 512 x 16 B in front of the thread's PIC array, filled by the PIC publish, lets
 * the emitted IC take a repeat receiver without leaving wasm. Shipped with the wave-1 set: the
 * b2 census (2026-10-01, Minecraft server tick, P-cores, b t t b, 0 skipped ticks): F4=15 + F9=1 + INLINE_BFI=1 +
 * IKVM_LAZY_SIGDEPS + IKVM_LAZY_ARITY together, cycles 94.00 -> 89.04 M/tick (-5.3%, spreads 1.4% / 2.0%, R382).
 * Measured as one set; no per-lever split. The mapping diff puts the IC-miss path (resolve + admit_live + publish) at -0.87 M. */
int mono_wasm_jit_f9 = 1;
/* MONO_WASM_JIT_S1 (plan2x S1), a bit mask:
 *   1  a group framed by rebatch calls its members through `if (*guard) call_indirect <f-slot> else call <funcidx>`,
 *      with one word per group generation set when the generation is superseded. A re-framed group's OLD instance
 *      keeps running in frames that never return (R337), and its module-local calls used to reach the old copies
 *      forever; with the word set they go through this worker's table, which holds whatever it has adopted.
 *   2  co-locate after a RE-EMIT publish too (interp.c's compile_publish): a tier-2 body groups with its callees.
 *   4  co-locate while tier 2 is on, the R338 skip lifted (MONO_WASM_JIT_T2_COLOCATE is the old spelling of this bit).
 * 4 without 1 is R337's configuration and is kept only as the negative control. */
int mono_wasm_jit_s1 = 0;
/* MONO_WASM_JIT_HOOKABLE (plan H4): may a method's body be replaced by a behaviour-ALTERING swap (a MonoMod hook)?
 * Then no caller may be credited no-GC for a JIT callee (a hook can allocate under frames that skipped their pins),
 * and co-located groups are guarded (S1 bit 1) so a hook can send their module-local calls back through the table.
 * 1 when the app links liba (MonoMod's WasmDetour shims: the weak magicdetour2 resolves), else 0; "all"/"none". */
int mono_wasm_jit_hookable = 0;
/* MONO_WASM_JIT_S4C (plan2x S4, wave 0): the redundant-load census, a dry run that changes no code. For every compile
 * it prints which loads an alias-aware load CSE / LICM could remove (WASM_JIT_HGVN lines, keyed like the gap ledger's
 * origin rows so plan2x/s4join.py can price them in cycles). V8 removes none (R378). Diagnostic only.
 * 2 = also the call-summary ORACLE (WASM_JIT_HGVN_NC2 lines): the same census with calls killing nothing, the upper
 * bound for call-effect summaries -- +0.35% removable loads, see R417. Diagnostic only. */
int mono_wasm_jit_s4c = 0;
/* MONO_WASM_JIT_CFGC (plan A5 census, R420): for each compile that takes the br_table dispatcher, print
 * WASM_JIT_CFGC <tier> <class E/S/I> <loops> <depth> <bbs> <method> -- whether its CFG is stackifiable in mono's own
 * block order (wj_cfg_stackify_class). Diagnostic only. */
int mono_wasm_jit_cfgc = 0;
/* MONO_WASM_JIT_OUTLINE_CENSUS (plan velvety-cocke, outlining phase 0): for every compile that finishes emission, the cold
 * regions outlining could move into an aux function -- out_of_line and doomed blocks, grouped single-entry -- with their
 * bytes, calls, GC points, exits, live-ins/outs and the stub each would need (wj_oc_census). 1 = the
 * [wasm-jit outline-census] totals plus a WASM_JIT_OUTLINE_CENSUS m line per body of 32 KB or more; 2 = also an r line
 * per region of 16 B or more in those bodies. Changes no bytes. */
int mono_wasm_jit_outline_census = 0;
/* MONO_WASM_JIT_CFG_NEST (plan A5): a method the br_table dispatcher would take is emitted with real nested wasm
 * loops/blocks -- 1: when its CFG is stackifiable in mono's block order (wj_nest_plan proves the schedule first;
 * R422); 2: also after wj_cfg_sort re-orders javac's rotated loops header-first (R424-R426: Minecraft tick -12.5%
 * instructions / -6.4% cycles, jbox2d -11.6%). Anything else keeps the dispatcher; EH methods always do. */
int mono_wasm_jit_cfg_nest = 2;
/* MONO_WASM_JIT_STELEM_OBJ (plan B8a, R423): the inline stelem.ref fast path also stores without a check when the
 * runtime array's element class is object (method-to-ir.c mini_emit_array_store). Removes the virt_stelemref_object
 * wrapper call from the tick (R423: below what a tick census resolves; the mechanism is the evidence). */
int mono_wasm_jit_stelem_obj = 1;
/* MONO_WASM_JIT_RREM (plan A4, R432): float32 % is lowered inline (an exact double-precision sequence, fmodf only off
 * its range; the OP_RREM case in mini-wasm-emitter.inc) instead of mono_local_emulate_ops' fmodf call. */
int mono_wasm_jit_rrem_inline = 1;
/* MONO_WASM_JIT_NAMES KEEPS ITS KNOB and gets default 1. It appends a wasm name section per JITted
 * module, which is what makes every profile symbolised and every trap self-symbolicating -- without it
 * perf reads the whole tier as a bare `wasmjit`. It stays switchable because the symbolisation loop is
 * the source of R199's intermittent `memory access out of bounds` (mono_method_get_full_name walking a
 * signature lazily, on a worker, inside the compile section), so `names=0` is the bisect arm for that
 * fault. The name is now cached at EMIT time, which is the fix; the knob is the fallback. */

/*
 * CHECK_LOCAL (method-to-ir.c) found a local whose MonoType is MONO_TYPE_END. Always printed, and by fields that need no lookup
 * (no full name: see below): what is wanted is whose memory it was. `same` says whether the method still has this header.
 */
gboolean
mono_wasm_jit_note_bad_local (MonoMethod *root, MonoMethod *method, MonoMethodHeader *header, int num)
{
	int bad = 0;
	ERROR_DECL (error);
	MonoMethodHeader *now = mono_method_get_header_checked (method, error);
	MonoClass *klass = method->klass;

	mono_error_cleanup (error);
	for (int i = 0; i < header->num_locals; ++i)
		bad += header->locals [i]->type == MONO_TYPE_END;
	printf ("[wasm-jit] WASM_JIT_BAD_LOCAL: local %d (%d of %d without a type) of %s.%s:%s, compiling %s:%s -- declining. header %p transient %d code %u same %d, type %p, dynamic image %d method %d wrapper %d\n",
		num, bad, header->num_locals, m_class_get_name_space (klass), m_class_get_name (klass), method->name, m_class_get_name (root->klass), root->name,
		(void *)header, header->is_transient, header->code_size, now == header, (void *)header->locals [num], image_is_dynamic (m_class_get_image (klass)), method->dynamic, method->wrapper_type);
	return TRUE;
}

/*
 * A header whose EH clause table does not name offsets in its own body. Called from
 * mark_bb_in_region (method-to-ir.c), which used to g_assert here and take the whole process down.
 *
 * The name is printed ONLY under MONO_WASM_JIT_VERBOSE, and that gate is not politeness: this runs on
 * a WORKER inside the compile section, and mono_method_get_full_name walking a signature lazily right
 * there is the source of R199's intermittent `memory access out of bounds` -- the same reason
 * MONO_WASM_JIT_NAMES still has a knob. The COUNTER is always bumped, so a silent run still reports
 * the catch; only the attribution costs the risky call, and only when it is asked for.
 */
void
mono_wasm_jit_note_bad_eh_clause (MonoMethod *method, guint32 off, guint32 code_size)
{
	mono_wasm_jit_count (WJC_BAD_EH_CLAUSE);

	if (mono_wasm_jit_verbose > 0) {
		char *name = method ? mono_method_get_full_name (method) : NULL;
		g_print ("[wasm-jit] WASM_JIT_BAD_EH_CLAUSE: clause offset %u outside/unclaimed in %u-byte body of %s -- declining\n",
			 off, code_size, name ? name : "<unknown>");
		g_free (name);
	}
}
/* The helper-import cap is now WJ_MAX_HELPER_IMPORTS-bounded and fixed at 192.
 *
 * MONO_WASM_JIT_MAX_HIMP is deleted as NON-BINDING, and the way that was established is the useful
 * part. A cross-binary reading once suggested 64 -> 192 was worth +3.9%% fps; the within-binary A/B the
 * knob existed to make possible put every metric inside noise, with the direction if anything favouring
 * the SMALLER cap -- n=3 vs 6 at a 5-9%% spread is exactly the regime that manufactures a 4%% result.
 * Counting imports in the hot set directly agrees: max 30 declared in any hot module, median 3, against
 * a cap of 192. If the emitter ever imports per-callee rather than per-helper the cap could start to
 * bind, and then this becomes a constant to raise rather than a knob to sweep. */
#define WJ_HELPER_IMPORT_CAP 192
/* MONO_WASM_JIT_INLINE_ILOFS IS DELETED, AND ITS LESSON IS THE POINT (comment rule #5).
 *
 * It stored the per-basic-block IL offset INLINE -- three wasm ops against a method-long local holding
 * this activation's MonoMethodILState -- instead of calling mono_wasm_jit_set_il_offset once per basic
 * block of every EH-bearing method. The helper's whole body is a TLS load, a null test and a store, and
 * its 0.39%% self time understates it: 82%% of spilled hot instructions are call-adjacent, and
 * caller-side spill cost is invisible in a callee's self time.
 *
 * RESULT: WORSE, decisively -- p50 41.2 -> 45.2 ms (+9.8%%, spread +-1.1%%), p90 +8.6%%, fps 25.5 -> 22.8
 * (-10.6%%). The reasoning was wrong in an instructive way. Removing the call required keeping the
 * il_state pointer in a METHOD-LONG local, which creates a live value spanning every call in the method
 * -- exactly the call-adjacent live range the spill census was counting. Previously the TLS load
 * happened INSIDE the helper, so nothing was live in the caller across it. On this register-starved
 * target a long-lived value costs more than the call it replaces.
 *
 * THE GENERAL LESSON, which contradicts the naive reading of "82%% of spills are call-adjacent":
 * inlining a helper pays only when it removes CODE (vcall_shared_miss=0, -13.2%%), not when it converts
 * a call into additional live state. Check what a change does to LIVE RANGES before assuming fewer
 * calls is better. MONO_WASM_JIT_ILOFS_GLOBAL is the version that works, and it works precisely because
 * it leaves nothing live: `global.get` the il_state pointer at each store site instead of caching it. */
/* MONO_WASM_JIT_INLINE_ZERO: zero a small GC-scanned frame with inline i64 stores instead of `memory.fill`.
 *
 * Every JITted method with a frame emits, at entry, `memory.fill (refbase, 0, framebytes)`. For the frames
 * that actually occur that is tiny — a hot int->int Minecraft method (class_3508:method_15211, 0.39% of the
 * whole in-game window on its own) fills SIXTEEN BYTES this way on every call. memory.fill is a bulk-memory
 * instruction that V8 lowers through a generic memset path with its own setup and length dispatch; two
 * i64.store instructions do the same work with no call and no branching.
 *
 * framebytes is `(refbytes_al + naddrbytes + 15) & ~15`, i.e. always a multiple of 16 and 16-aligned, so the
 * inline form is exactly framebytes/8 i64 stores with no remainder handling and 8-byte alignment guaranteed.
 * Capped so a large frame still uses the bulk op rather than bloating the body.
 *
 * Note this creates NO new live value — refbase is already live and already the fill's first operand — so the
 * Round 110 failure mode (trading a call for a long live range) does not apply. */
int mono_wasm_jit_inline_zero = 64;   /* max framebytes to zero inline; 0 disables (always memory.fill). */
/* MONO_WASM_JIT_INLINE_ALLOC: known-size `new` bump-allocates from the thread's TLAB in emitted code
 * (OP_WASM_JIT_ALLOC_FAST), calling ves_icall_object_new_specific only when the TLAB is exhausted or the thread
 * is detached. The allocator call it replaces went through the whole C path -- ves_icall_object_new_specific,
 * mono_object_new_specific_checked, sgen_alloc_obj, sgen_try_alloc_obj_nolock, object_new_common_tail -- ~3.2 M
 * instr/tick of self time on the server thread (p22 z1, 2026-09-24) before counting the call. 0 = the A/B arm.
 * The managed allocator wrapper that would have done this is unusable from here: a JIT call resolves it to the
 * interpreter, which cannot run its TLS opcodes (handle_alloc in method-to-ir.c). R305. */
int mono_wasm_jit_inline_alloc = 1;
/* MONO_WASM_JIT_NEWARR_INLINE (plan abstract-hatching-stearns C3): a CEE_NEWARR with no generic context bump-allocates
 * a small array from the TLAB (OP_WASM_JIT_NEWARR_FAST, mono_gc_wasm_inline_array_max), calling
 * ves_icall_array_new_specific only when the op yields 0 (too long, negative, TLAB exhausted, detached). mctick: 4.3 k
 * array allocations a tick took the icall. On by default with the M3 bundle (MONO_WASM_JIT_CAST_ELIM has the numbers).
 * 0 = every newarr calls it. */
int mono_wasm_jit_newarr_inline = 1;
/* MONO_WASM_JIT_IMG_DISPATCH (plan abstract-hatching-stearns G; mini-wasm-batching.inc mono_wasm_jit_img_batch): 1 = every
 * tier-2 compact class-virtual site carries the image prefix (under a gate that is 1 only in the image's module), and
 * the first B4 group of >= 32 members framed becomes the image. Needs MONO_WASM_JIT_CLASS_RECORD bit 1 or 8 (the
 * per-class index array hangs off the record). 0 = neither: the emitted bytes are today's. */
int mono_wasm_jit_img_dispatch = 0;
/* MONO_WASM_JIT_REFRAME_MS: a member's re-emission re-frames its whole group (mono_wasm_jit_refresh_batch), and a group
 * framed by a large B4 plan is up to 2048 members and megabytes: re-framed per member, the image was a GC stall of 1.1 s
 * and a re-compile on every worker each time, and a run whose groups re-framed that way executed 2.2x the instructions
 * (mctick, 2026-11-21, runs/2026-11-21-m census and lay-12). So in a group of at least 32 members, a member re-emitted
 * within this many ms of the group's framing is deferred -- its new body stays registered on its descriptor, its old code
 * keeps running in the group -- and the re-emission drainer re-frames the group once when the interval has passed
 * (mono_wasm_jit_b4_step), taking every deferred member. An IKVM body swap is never deferred (interp.c, the reemit_required
 * test before mono_wasm_jit_refresh_batch): only profile-driven re-emissions wait, and the code they replace is correct.
 * 0 = re-frame at once, as before. B4 groups reach this since B4_MAX became 64 (b4_step frames up to 2 x B4_MAX), and every
 * MONO_WASM_JIT_CONSOL group can.
 * An hour since 2026-12-04, with CONSOL_MAX / CONSOL_BYTES at 1024 / 4 MB (below): at 60 s the 1,024-member groups
 * re-framed every minute on the thread that adopts them, 347-355 ms each on the N100's core, and a freshly framed group
 * runs V8's baseline code until tier-up (g35: mctick +2.4% cycles against 256 / 2 MB). Held for the hour, nothing re-frames
 * in a bench run, and promotions after the settle keep their group's code. Each group's hold is this plus up to a quarter
 * more, by its generation (mini-wasm-batching.inc wj_reframe_hold), so the groups one plan framed do not fall due at once. */
int mono_wasm_jit_reframe_ms = 3600000;
/* MONO_WASM_JIT_REFRAME_REQ_MS=<ms>: a REQUIRED re-emission whose displaced body is still correct (WJ_REEMIT_REQ_PRESERVING,
 * interp-internals.h: an IKVM generation-2 relink, a CHA re-emission) of a member of a group of WJ_REFRAME_MIN or more is
 * deferred like an optional one, but for at most <ms> from the group's first such request; the drainer's one re-frame
 * then takes every member deferred meanwhile. A hook (WJ_REEMIT_REQ_HOOK) still re-frames at once. Relinks go on for the
 * whole session (the N6000 Chromebook, 26.4.1, 2026-12-20: IKVM's in-place count 11,000 at +441 s, 12,000 at +789 s), so a
 * consolidated group's member is swapped every few seconds in bursts, and each swap re-framed the 1,024-member group:
 * 1.2-1.75 s on the drainer and a 200-475 ms instantiation on every thread that had it installed, six times in 12 s
 * (runs/2026-12-20-n6000 g264-1). The saving is NOT measured: that night's four device runs re-framed no group for a member,
 * and a desktop control that settles in boot (CONSOL_DEADLINE_S=90, runs/2026-12-20-reframe c.sh, n=2 a side) re-framed
 * 0-2 times a run either way: it holds as designed, but its requests did not arrive close enough together to merge.
 * `[wasm-jit img]` prints requests deferred / groups held / held re-frames that failed (must read 0); `[wasm-jit slowinst]
 * deferred re-frame ... required swaps held` is ungated. 0 = re-frame at once, as before. */
int mono_wasm_jit_reframe_req_ms = 20000;
gint64 mono_wasm_jit_reframe_req_n [3];
/* MONO_WASM_JIT_DRAIN_HOT=<ticks>: which threads adopt a NON-PROMPT publication at once (mini-wasm-publish.inc,
 * wj_drain_defer). Every rendezvous but a hook's republishes bodies whose predecessors stay correct (a B4 group, a re-frame,
 * an IKVM generation-2 relink, a CHA re-emission), and every thread that had a member installed used to re-instantiate the
 * whole group at its next poll: on the N6000 (2026-12-20, 26.4.1, runs/2026-12-20-n6000 dA2) the consolidation settle cost
 * ~20 threads 2.0-5.4 s each of V8 validation and instantiation (a 1,024-member group is 7.6 MB, 155-1,138 ms a thread),
 * most of them threads that rarely run JIT code. Now every thread keeps the bodies it has for such a publication (their
 * generation is recorded as seen) and lists its groups before adopting any, so an adoption's admission walk leaves the
 * others where they are (wj_walk_keep_deferred) instead of installing every group its callees moved into. A
 * thread that answered at least <ticks> of the tier-2 sampler's ticks (MONO_WASM_JIT_T2_SAMPLE_MS) within the last ~1-2 s
 * is running JIT code and adopts the list in slices (DRAIN_BUDGET_MS, DRAIN_PACE_MS); any other thread starts slicing
 * only once it runs JIT code. A hook's publication (WJ_RV_PROMPT) is adopted at once by every thread. 0 = every thread
 * adopts every publication at once, as before (no budget either); so does every thread when the sampler is off.
 * Measured before the walk change (hot threads adopted until the budget, and the walk installed dependency groups;
 * 2026-12-20, desktop E-cores, 26.4.1 GL, 420 s, n=2 a side): drain time over every thread 9.9-10.8 s against 18.3-25.3 s
 * with 0, the worst drain 557-655 against 1,106-1,143 ms. The N6000 (n=1 an arm, PL1 drifting): 38.3 against 71.6 s, worst
 * 3.1 against 4.6 s (findings 2026-12-20 night). */
int mono_wasm_jit_drain_hot = 25;
/* MONO_WASM_JIT_DRAIN_BUDGET_MS=<ms>: one slice adopts listed groups until <ms> have passed (at least one group); the
 * first slice runs at the end of the drain that listed them, so a settle's ~130 groups do not stop the server or render
 * thread for seconds in one poll. One group is the unit: a 1,024-member group (7.4-8.1 MB) took 156-243 ms on the
 * desktop's E-cores and 165-1,066 ms on the N6000 (2026-12-20, fH1). 0 = no bound. */
int mono_wasm_jit_drain_budget_ms = 16;
/* MONO_WASM_JIT_DRAIN_PACE_MS=<ms>: a thread with listed groups adopts the next slice (DRAIN_BUDGET_MS, at least one group)
 * at a sampler tick it answers at least <ms> after the last slice, i.e. only while it runs JIT code. */
int mono_wasm_jit_drain_pace_ms = 100;
/* MONO_WASM_JIT_DRAIN_PREFETCH: a slice admits a listed group's unadmitted dependencies first, one whole admission at a
 * time, and stops between two once DRAIN_BUDGET_MS has passed (mini-wasm-publish.inc wj_drain_prefetch). 0 = a slice admits
 * the group and its whole closure in one admission. Measured with the listing of installed-but-unadmitted descriptors
 * (build 3lxztqwcid against the 2026-12-20 builds without both, 26.4.1 GL, 420 s, n=1 a build, not a within-binary A/B):
 * drains of 150 ms or more over every thread, N6000 4 totalling 3.6 s, worst 1.8 s (5.22 W median) against 10-15
 * totalling 15.9-31.8 s, worst 2.5-4.0 s (5.7-5.95 W); desktop E-cores 8 totalling 1.8 s, worst 474 ms, against 8-13
 * totalling 3.2-4.4 s, worst 557-893 ms. What remains is one group module (~150-175 ms E-cores, ~300 ms N6000) and a
 * dependency whose admission takes a cycle of groups whole (380-852 modules); findings 2026-12-20 night. */
int mono_wasm_jit_drain_prefetch = 1;
/* MONO_WASM_JIT_WORKER_GC=<s>: at the end of a drain, at most every <s> seconds a thread runs a full GC of its own worker
 * isolate (mini-wasm-publish.inc wj_worker_gc), if the page exposes one (`--js-flags=--expose-gc`). An INSTRUMENT: it asks
 * how much of the renderer's VmData is superseded modules and dead instances that a worker isolate, which never returns
 * to its event loop and holds less than V8's 32 MB initial old-generation limit (heap/heap.cc), never collects. 0 = off. */
int mono_wasm_jit_worker_gc_s = 0;
/* [0] groups listed on a cold thread, [1] listed on a hot thread, [2] adopted later by a slice, [3] adopted later but
 * refused (to the retry list), [4] adopted at once because the list was full, [5] drains that walked the log,
 * [6] their total ms over every thread, [7] slices run, [8] dependencies an install walk left on the body this thread
 * kept (wj_walk_keep_deferred), [9] slices that stopped inside a group's closure (wj_drain_prefetch). Read by
 * `[wasm-jit drain]`. */
gint64 mono_wasm_jit_drain_n [10];
/* MONO_WASM_JIT_CONSOL=<pct> (plan v3, findings M70/M71): one-shot hot-set consolidation. B4 frames nothing until the tier
 * SETTLES -- over the last MONO_WASM_JIT_CONSOL_WINDOWS windows of MONO_WASM_JIT_CONSOL_WIN tier-2-body samples together, the
 * edge-carrying tier grew by at most that many times <pct> percent and the registry by that many times 0.5% (an aggregate:
 * the late growth is bursty, M72), after at least MONO_WASM_JIT_CONSOL_MIN_SAMPLES samples, or MONO_WASM_JIT_CONSOL_DEADLINE_S
 * seconds after the JIT came up (its initialiser below) -- and then frames ONE B4 plan with every group it forms, capped at
 * MONO_WASM_JIT_CONSOL_MAX members /
 * MONO_WASM_JIT_CONSOL_BYTES bytes (mini-wasm-batching.inc, wj_consol_*). Tiering goes on afterwards: a member's
 * promotion re-frames its group (REFRAME_MS). MONO_WASM_JIT_CONSOL_ONCE=1: no B4 plan after that one (B4_ONCE's
 * semantics, edge counters stop); 0: normal incremental B4 resumes for code that gets hot later. Independent of
 * MONO_WASM_JIT_B4_QUIET (which j2d/run turns off for mctick). 0 = incremental B4 only.
 * Measured at 3 (findings M70-M79): mctick -4.7% with MONO_WASM_JIT_ADMIT_WALK=7 (3.301 against 3.462 ms/tick, n=6 a side,
 * ranges disjoint, 2026-11-27, runs/2026-11-27-aw), jbox2d level, the game gate clean. Its two blockers were fixed: the
 * entity-tick faults were M77's no-GC credit and re-frame-queue bugs (0 faults in 44 consolidated runs since, against ~5 in
 * ~62 before), and the 0.6-2.1 s GC stop-the-world stalls were the consolidated groups' admission walks, which ADMIT_WALK=7
 * keeps under ~100 ms (worst stw 44 ms in 6 runs, against 1.2-2.1 s in every run of CONSOL=3 alone). Do not run it with
 * ADMIT_WALK=0. */
int mono_wasm_jit_consol = 3;
/* MONO_WASM_JIT_WALK_POLL_MS=<ms> (M78): the admission walk passes through a GC-safe bracket every <ms> ms (checked every 256 nodes),
 * so a long walk answers a stop-the-world promptly; 0 = off. With CONSOL=3 it removed the walks' GC stalls (16 runs: 0 in-window stalls,
 * against 3 in 8 without). Default back to 0 on 2026-11-27 (M79): build20, with it on for every run, faulted in 3 of its first 8
 * mctick runs (two SGEN, one entity-tick ClassCastException), most of them with consolidation off -- a walk reached on a CALL path
 * (a lazy install at first call) is inside a call its caller may have compiled as a non-GC point (a no-GC-credited callee), so a GC
 * let in here can move references that caller holds unpinned. A walk inside a rendezvous drain is at a safepoint already. */
int mono_wasm_jit_walk_poll_ms = 0;
int mono_wasm_jit_consol_windows = 3;
int mono_wasm_jit_consol_win = 3000;
int mono_wasm_jit_consol_min_samples = 10000;
/* MONO_WASM_JIT_CONSOL_SMALL_REG=<n> (findings M92): the settle test's small-tier rule (one 250-sample window, no
 * CONSOL_MIN_SAMPLES, while the tier has fewer than MONO_WASM_JIT_B4_QUIET_SMALL bodies) applies only while the registry
 * also holds fewer than <n> methods. The rule is for a kernel whose whole program is small (jbox2d settles at a registry of
 * 830-946, M73); a Minecraft boot passes 1,880 by +3.5 s on the P-cores while its tier 2 is still under 128 bodies, and on
 * 4 Gracemont cores the boot's tier stayed that small long enough for one lull to settle it at +28-35 s with 14-19 groups
 * (mctick 1.61x TeaVM there; QUIET_SMALL=0 settled at +198 s with 78 groups). 0 = no registry bound (the rule as before). */
int mono_wasm_jit_consol_small_reg = 1500;
/* MONO_WASM_JIT_CONSOL_DEADLINE_S=<s>: settle anyway this long after the JIT came up; 0 = never. While CONSOL waits, wj_b4_delayed
 * holds EVERY B4 plan, and on slow cores the tier never stops growing by the settle test: on the M4's E-cores (the small-cache
 * proxy) mctick still read `growing` at +1642 s, so the whole run went uncolocated (findings M89). There 600 framed 62-64 groups
 * at +600 s and cut mctick's cycles 15.5% (30.51 vs 36.09 M a tick, n=2 a side, disjoint, 2026-11-28, runs/2026-11-28-epar
 * dc1-dc8; 300: -14.5%). Wherever the settle test fires first it is inert: on the P-cores (mctick +80-180 s, the game +94-142 s)
 * and in game on the E-cores too (262n +374 s, findings M90); only the bench, which has no render thread, needs it. The settle
 * line says when the deadline, not the test, fired. */
int mono_wasm_jit_consol_deadline_s = 600;
/* CONSOL_MAX / CONSOL_BYTES (findings M93, g35-g38, e78): with B4_IC=20 the plan reaches IC targets. On mctick 1,024 / 4 MB
 * plans 56-68 groups of 1,258-1,314 members with 100% of the edge weight inside a group, against 83-87 groups of 1,054-1,098
 * and 95-96% at 256 / 2 MB (89-93% at 128 / 512 KB). Fewer instances are fewer cold per-instance V8 lines at module entry
 * (instance memory start, code pointer table): mctick's L1D misses -5% on the N100's core. With re-frames held off
 * (REFRAME_MS, above), against 256 / 2 MB: mctick -4.7% cycles on the N100 (g37, n=3 a side, disjoint) and -4.4% (g38, n=3,
 * one pair overlapping), -4.5% ms/tick on the M4's P-cores (e78, n=2); jbox2d level on both; mcgen level on the N100 (g38,
 * -0.7% cycles, n=2, L1D misses -6%: 46 groups against 75-77); the game gate clean (e78).
 * Larger groups cost at re-frame, which runs on the thread that adopts the group: ~180 ms for a 1,024-member group on the M4's
 * P-cores (e29), 347-355 ms on the N100's core (g35), against 7-16 ms at 256. */
int mono_wasm_jit_consol_max = 1024;
int mono_wasm_jit_consol_bytes = 4194304;
int mono_wasm_jit_consol_once = 1;
/* MONO_WASM_JIT_B4_PACK=1: in the consolidation plan, after the edge union, the hot sets -- edge-joined components and lone
 * bodies with tier-2 heat (megamorphic IC targets, lambda wrappers: no edge reaches them) -- are packed first-fit, hottest
 * first, into as few groups as CONSOL_MAX / CONSOL_BYTES allow (mini-wasm-batching.inc wj_b4_partition). The same hot code
 * in fewer instances and code spaces: the per-module plumbing misses (instance memory start, instance fields, code pointer
 * table) that are about a fifth of mctick's L1D-miss excess over TeaVM on the N100's core (findings g42). Default 0. */
int mono_wasm_jit_b4_pack = 0;
/* MONO_WASM_JIT_B4_ONCE=1: after the first B4 plan's groups are framed, no further plan (deferred re-frames still run), and
 * modules assembled from then on carry no B4 edge counters (mono_wasm_jit_b4_final). A layout that keeps changing in a
 * timing window measures the changes: between the window's edges a layout-only mctick run re-planned twice and framed 7
 * more groups (2026-11-21 review of runs/2026-11-21-m lays-17). 0 = re-plan as before. */
int mono_wasm_jit_b4_once = 0;
int mono_wasm_jit_b4_final;   /* set when B4_ONCE's plan is consumed */
/* MONO_WASM_JIT_T2_UNTIL_MS: no tier-2 promotion is requested later than this many ms after the JIT started (counted
 * WJC_T2_TOO_LATE), so tier 2 is settled before a timing window; 0 = no cutoff. */
int mono_wasm_jit_t2_until_ms = 0;
/* MONO_WASM_JIT_GI_SHARE=<pct> (plan v3 L1, PLAN-TEAVM-PARITY-v3.md): tier 2's guarded inlining also predicts a site whose
 * record is not perfectly monomorphic, when its top receiver's share has a one-sided 95% Wilson lower bound of at least
 * this many percent over at least MONO_WASM_JIT_GI_MIN_N observations (interp.c mono_wasm_jit_prof_predict_share). Read
 * only by wj_gi_predict, after the margin and method-identity predictors refuse: the emitter's devirt arms keep
 * MONO_WASM_JIT_PRED_PCT (whose monomorphic path drops ARM2). Counted WJC_GI_SHARE_PRED / _REFUSED. 0 = off.
 * mctick (with INLINE_COLD_CALL=1): the block-state chain inlined in 9 of 9 runs (the bimodality), -1.0 M cycles a tick
 * (n=3, overlapping). Default 70 since 2026-11-22, in the M1 set: 262n Q60 with GI_SHARE=70 + INLINE_COLD_CALL=1 + GI_COLD=1 + VOLATILE_LOAD=1 on the then
 * defaults (2026-11-22, n=3 a side, disjoint): server-tick cycles 79.19 -> 73.88 M (-6.7%), instructions -2.8%, calls -9%
 * (findings note "plan v3 M1 + call profile v2 implemented"; not split by knob on 262n). */
int mono_wasm_jit_gi_share = 70;
int mono_wasm_jit_gi_min_n = 32;
/* MONO_WASM_JIT_GI_COLD=1 (plan v3 L8): hint the branch into a guarded inline's fallback (method-to-ir.c marks the block
 * wasm_cold once the inline landed) unlikely, so V8 lays the ~600-850 B callvirt fallback after the hot path instead of
 * in it (WJ_COND_HINT; counted WJC_GI_COLD_HINTS). A site whose guard mostly misses then jumps out of line. 0 = off.
 * mctick: -4.1 M cycles a tick (-10%, n=3, disjoint) at equal instructions and calls, 10.7 k fewer L2 misses. Default
 * since 2026-11-22, in the M1 set: 262n Q60 with GI_SHARE=70 + INLINE_COLD_CALL=1 + GI_COLD=1 + VOLATILE_LOAD=1 on the then
 * defaults (2026-11-22, n=3 a side, disjoint): server-tick cycles 79.19 -> 73.88 M (-6.7%), instructions -2.8%, calls -9%
 * (findings note "plan v3 M1 + call profile v2 implemented"; not split by knob on 262n). */
int mono_wasm_jit_gi_cold = 1;
/* MONO_WASM_JIT_PROF_V2 (bits; the call profile's second version, findings note 2026-11-22 "how accurate is the call
 * profile"):
 *   1  unbiased shares: an IC miss goes to the record's miss histogram (WjProfSite.miss_counts), never to id_counts /
 *      total / margin, which then hold only the interpreter's and tier-1 sampling's observations; PROF_DECAY's live
 *      window takes samples only. Needs MONO_WASM_JIT_PROF_SAMPLE > 0 (ignored without it: misses are then the only
 *      post-JIT evidence).
 *   2  identity recycling: a full identity set replaces an entry whose counts have decayed to 0, under a sequence
 *      number the pair readers check (WjProfSite.nids above WJ_PROF_WAYS). Needs MONO_WASM_JIT_PROF_SERIAL, and does
 *      nothing without MONO_WASM_JIT_PROF_DECAY (counts reach 0 only by halving).
 *   4  repair: tier-2 code counts each guarded site's fallback calls in the cold path and hands every
 *      MONO_WASM_JIT_PROF_FB_PERIOD-th receiver to mono_wasm_jit_prof_fallback_site (the first clears the record's miss
 *      histogram); once MONO_WASM_JIT_PROF_REPAIR samples show a receiver the record held under 10% taking at least
 *      half the fallbacks, the record is refolded from them and the method re-emitted once (InterpMethod.wasm_jit_repair;
 *      at most MONO_WASM_JIT_PROF_REPAIR_MAX methods; none past MONO_WASM_JIT_T2_UNTIL_MS). A decided site's probe is
 *      parked (its countdown set out of reach).
 * 0 = off. */
int mono_wasm_jit_prof_v2 = 0;
int mono_wasm_jit_prof_fb_period = 64;
int mono_wasm_jit_prof_repair = 32;   /* = GI_MIN_N: a refolded record must be warm enough for the share bar to read */
int mono_wasm_jit_prof_repair_max = 2048;
/* MONO_WASM_JIT_INLINE_CAST_DISCOUNT=1 (plan v3 L6(d)): mono_method_check_inlining_limit's size test does not count a
 * callee's castclass instructions, nor each whole IKVM_CAST_MEMO sequence around one (method-to-ir.c wj_il_cast_bytes),
 * so the casts lazy linking adds after erased reads (R527) do not refuse an inline eager linking would take. IL cannot
 * tell those from Java checkcasts, so both are discounted (one inside a throw segment R318 already left out, twice). The
 * size gate only, not inline_method's cost cap. Counted
 * WJC_INLINE_CAST_DISCOUNTED where it turned a refusal into an admission. On with the M3 bundle (MONO_WASM_JIT_CAST_ELIM
 * has the numbers; alone on jbox2d -3.7% cycles a step, n=1). 0 = off. */
int mono_wasm_jit_inline_cast_discount = 1;
/* MONO_WASM_JIT_T1_UNIT=<members> (plan v3 L9, 2026-11-22): tier 1 compiles a method together with a UNIT -- the warm
 * methods of its class and of the classes it calls or is called by most in the interpreter -- and publishes them as one
 * module. interp.c: wasm_jit_maybe_compile feeds a warm list per class (a method crossing MONO_WASM_JIT_T1_UNIT_WARM
 * percent of the tier-1 threshold) and a class-to-class call profile (every 8th counted interpreted call);
 * wasm_jit_compile_publish forms the unit at the threshold, compiles its members, frames them (mono_wasm_jit_rebatch)
 * and only then publishes every member, so no member ever has a module of its own: nothing live is re-framed (R214,
 * R338) and no solo instance is left alive. Bound (runs/2026-11-22-v3/BOUND): TeaVM in our call layout with its 6%-heat
 * tail grouped by class + class edges, -1.0 M cycles (-2.5%, n=3, disjoint) against the tail one module per function;
 * memory, d8 15.8 with our import shape, ~2.8 KB VmData a module per isolate. MEASURED, it loses: T1_UNIT=16 on mctick
 * with tier 2 settled (T2_UNTIL_MS=240000, 24,000-tick warm-up, n=3 a side, 2026-11-22) +6.3% ms/tick, +6.9% cycles,
 * +27% calls, disjoint; boot and 262u peak VmData unchanged (findings "T1_UNIT late-settle A/B", "T1_UNIT=16 gates").
 * MONO_WASM_JIT_T1_UNIT_BYTES caps a unit's solo module bytes; MONO_WASM_JIT_T1_UNIT_NBR is how many neighbour classes
 * are asked. Counted WJC_T1U_*. 0 = off. */
int mono_wasm_jit_t1_unit = 0;
int mono_wasm_jit_t1_unit_bytes = 65536;
int mono_wasm_jit_t1_unit_warm = 50;
int mono_wasm_jit_t1_unit_nbr = 3;
/* MONO_WASM_JIT_T1_UNIT_LOCAL=1: a unit's members call each other module-locally (`call <funcidx>`, V8-inlinable), guarded
 * by S1's generation word under B4 >= 2 (the default) or S1 & 1, so a re-frame sends a frame still running the old copies
 * through the table (R337); plain local calls otherwise. 0 = table calls. A unit is provisional since 2026-12-07: a B4 /
 * CONSOL plan that takes a member absorbs the whole unit into its edge group (WjBatchDesc.unit, WJC_T1U_ABSORBED); the
 * 2026-11-22 measurement above had table calls and units the planner could never take. */
int mono_wasm_jit_t1_unit_local = 1;
gint32 mono_wasm_jit_inline_alloc_sites;   /* emit-time count of allocations lowered inline */
/* MONO_WASM_JIT_FRAME_ZERO: 0 = leave a frame's write-through ref region unzeroed (the emitter's eager
 * prologue carries the argument). ~3.5 M instr/tick (R294f, R299); its cost is more conservative stack pins,
 * +20% stack-pinned bytes per minor GC with no measurable heap growth (R300). */
int mono_wasm_jit_frame_zero = 0;
/* MONO_WASM_JIT_DELEGATE_OBJ_PIC is deleted -- the losing arm of a settled two-path choice, with
 * DELEGATE_LOCAL_PIC keeping the field.
 *
 * It cached the (f-slot, shape) recipe on the (delegate class, target method) tramp info hanging off
 * del->invoke_info, so generated code could reach it in two loads from `this` with no site id, no
 * bounds check, no key compare and no ways loop. The KEYING WORKS: miss-path publications went
 * 88,209,759 -> 1,996, a 44,000x reduction. The emitted stub still got BIGGER in the only place it
 * matters: `__<>MHC` 1,311 B -> 1,289 B, i.e. -1.7%%, because the `wj_slot_live` probe costs back what
 * the site-id derivation, bounds check and key compare saved.
 *
 * WHY THE PROBE CANNOT BE REMOVED, which is the durable part: modules are compiled ONCE and broadcast,
 * then INSTANTIATED PER WORKER, so a cached f-slot NUMBER is process-wide while its INSTALLATION is per
 * worker. R63b's per-site PIC could skip the probe only because that array was itself per worker.
 * Object-keyed AND probe-free needs storage that is per-callee AND per-worker -- a different data
 * structure, not a re-argument.
 *
 * And it was sized before an arm was spent on it: ~4.8%% of delegate dispatches were missing the recipe
 * (fast_delegate 418,401,288 vs delegate_ic_hit 398,520,024), so the whole saving is ~0.26%% of window,
 * far below this box's floor. */

/* MONO_WASM_JIT_THREAD_SP IS DELETED, AND ITS REFUTATION IS THE DURABLE PART.
 *
 * It threaded the shadow-frame base as a TRAILING function parameter instead of reading the imported
 * mutable `__stack_pointer` global. The motivating measurement is real and still stands: `s.p` is
 * 4.4-5.3% of the in-game window (R190/R192), 95.3% of the `add %r14,reg` decompression pool is
 * entry-band and chained off a `(%r14)` load -- the signature of the imported-mutable path -- and an
 * imported MUTABLE global costs four extra loads per access against one for a module-defined one
 * (wasm-lowering-reducer.h:1079-1110 vs :1129-1145). `s.p` is the only mutable import, and every framed
 * method both reads and writes it.
 *
 * IT MEASURED +39.2% SLOWER (R218). jbox2d, 6 rounds in BOTH orders, every run checksum
 * -1419038276309998642, `registered=389` / `invalid=0` / residual identical on both arms so the tier
 * was fully alive: median 1.2485 -> 1.7375 ms/step, non-overlapping ranges 6 of 6.
 *
 * THE REASONING ERROR IS WORTH MORE THAN THE KNOB. The plan argued "params are `local.get`, which V8
 * lowers to zero instructions, so the cost is wire size only" -- and that conflates two things.
 * `local.get` of an EXISTING local is free; ADDING A PARAMETER is an argument materialisation at every
 * call site plus one more live incoming value in every callee, on a tier already at 32.21% register
 * pressure and 28.1 locals per function. PRICE A CALLING-CONVENTION CHANGE AT THE CALL SITES, NEVER AS
 * A LOCAL-OP COUNT.
 *
 * AND THREADING ALONE COULD ONLY EVER HAVE WON A THIRD OF THE POOL. A framed method does `global.get`
 * once in the prologue and `global.set` at every exit and every EH landing pad; only the GET is
 * replaced by a parameter. The two SETs are what make native callees allocate BELOW our frame, which
 * is both why the frame sits inside the conservatively scanned range and why nothing clobbers it --
 * the scan itself is NOT bounded by the global (sgen-stw.c:73-91 takes the address of a local in
 * sgen's own frame; mini-gc.c:1136-1139 then pins all of [stack_limit, stack_end)). They go only once
 * something else has put the global below our frames, i.e. a CHUNK reserved once per interp->JIT
 * transition, 409x rarer than a method entry (2.4M transitions vs 974M dispatches per window). So the
 * win was always THE CHUNK, with threading as what makes the chunk legal -- and the chunk has to beat
 * a cost of the order measured above before any of it pays.
 *
 * Two details to keep if it is ever revisited. The parameter must go TRAILING, after the hidden vret
 * pointer: the prologue's ref-arg pin stores read incoming arg `i` as `local.get i`, so a leading param
 * shifts every argument index (CoreCLR can use arg 0 -- morph.cpp:1802-1809 -- because its prologue
 * does not index positionally). And the jiterpreter's interp-entry trampoline forwards STRAIGHT to `f`
 * with its own generated call_indirect and has no way to read a wasm global, so it must either be given
 * an imported global or be refused the direct-forward path -- which is a confound to name, not a free
 * change. */
/* MONO_WASM_JIT_SP_ARG: how a JIT `f` learns where its C-stack frame goes. Every `f` functype depends on it, so it is
 * read once at startup and the whole process agrees. Default 2 since 2026-11-12, with SP_ELIDE, B4_EXACT and B4_QUIET
 * (one set, findings notes of that date): 26.2 server tick -8.8% cycles and -5.8% instructions against the old defaults
 * (Q60, n=3 against n=5, cycle ranges disjoint, 97.37-103.22 against 107.21-111.49 M a tick), peak VmData no higher
 * (7,792-7,989 against 7,767-8,185 MiB, n=3 / 4), 6 of 6 runs without a fault. The two SP knobs on top of exact-count
 * co-location at 64 groups a plan: -6.5% cycles (n=3 each, disjoint). jbox2d, the two SP knobs against the old
 * defaults: 0.599 / 0.599 against 0.602 / 0.613 ms a step (window means, two runs an arm), neutral.
 *   0  `f` reads the imported mutable `__stack_pointer` (s.p) and writes it when it creates its frame and at every exit.
 *   1  every `f` takes the caller's frame base as a TRAILING i32 parameter (after the hidden vret pointer, see the note
 *      above) and reads that wherever mode 0 reads s.p: the prologue, a lazy frame's creation, an EH method's capture.
 *      Every write of s.p stays. A method hands its JIT callees its own frame base once it has a frame, else the base
 *      it was handed.
 *   2  as 1, and JIT code writes s.p only (a) immediately before a call that leaves JIT-emitted code -- a C helper, an
 *      icall, an AOT body, the interpreter fallback, a native calli -- and (b) in an EH landing pad, as before. Not in
 *      a prologue, at a lazy frame's creation or release, or at an exit.
 *      THE INVARIANT MODE 2 RELIES ON: s.p is meaningful only while native code runs. JIT code re-establishes it, at or
 *      below every live JIT frame of the thread, before every native call (wj_emit_sp_sync, mini-wasm-ir.inc); a landing
 *      pad's helpers run on the value the unwind left, which is below the frames it tore through; and the entry thunk
 *      `e` restores the value it found, so the interpreter's C frames never see the drift. A native call emitted
 *      without the sync lets its callee allocate over live JIT frames.
 * In 1 and 2 everything that sits in an f-slot or calls through one handles the parameter: lazy pool and hook stubs and
 * the shared virtual slow-path stubs take it and pass it on (wasm-encoder.c reads wasm_sp_arg; in mode 2 they write s.p
 * from it ahead of their own native calls), `e` supplies it from s.p, and every call site whose functype is a JIT `f`
 * pushes it. AOT body types, icalls, the interpreter fallback and calli have no such argument. The jiterpreter's
 * interp-entry trampoline pushes it too: it asks mono_wasm_jit_sp_arg_mode once, reads s.p for the argument and, in
 * mode 2, puts s.p back after `f` returns (browser/runtime jiterpreter-interp-entry.ts), so the direct forward
 * stays. Defined out here like the knobs above: the emitter reads it in both builds. */
int mono_wasm_jit_sp_arg = 2;
/* `[wasm-jit sp-arg]`, ungated: bodies framed with the parameter; s.p writes those bodies carry before a native call
 * (mode 2); entry thunks framed with the save and restore (mode 2); compiles refused because the parameter did not fit
 * WASM_FUNCTYPE_MAX_PARAMS (the method's own type, or a callee's at a site); entry signatures answered for the
 * trampoline's direct forward (`entry_fwd`). */
gint32 mono_wasm_jit_sp_arg_bodies, mono_wasm_jit_sp_arg_syncs, mono_wasm_jit_sp_arg_restores,
	mono_wasm_jit_sp_arg_refused, mono_wasm_jit_sp_arg_entry_sig, mono_wasm_jit_sp_arg_elided;
/* MONO_WASM_JIT_SP_ELIDE (mode 2 only): a body with an eager frame or none drops a write of s.p before a native call
 * when an earlier write of its own dominates it (WasmBuf.sp_synced; wj_emit_sp_sync has the argument). 26.2, one
 * census (2026-11-12): 31,374 of 156,483 writes dropped (17%); measured only inside the set at MONO_WASM_JIT_SP_ARG. */
int mono_wasm_jit_sp_elide = 1;
/* MONO_WASM_JIT_ENTRYCENSUS=1; the census state and reader live in the HOST_BROWSER section below, but
 * this flag must be defined OUT here: mono_wasm_jit_auto_init reads it and mini-wasm.c is linked into
 * mono-aot-cross as well as the runtime, so a browser-only definition is an undefined symbol at the
 * cross-compiler link (same reason mono_wasm_jit_devirt_profile is defined here rather than interp.c). */
int mono_wasm_jit_entry_census = 0;
/* MONO_WASM_JIT_ELIDEDIAG=1: per-method, per-ARM ref-slot elision attribution (WASM_JIT_ELIDE lines).
 * Defined out here for the same mono-aot-cross link reason as the knobs above. */
int mono_wasm_jit_elidediag = 0;

/* MONO_WASM_JIT_LMF_PUBLISH_DIAG=1: make mono_set_lmf (mini-runtime.c) report any attempt to publish an LMF
 * chain head whose lmf_addr is still 0 -- i.e. a push that never wrote the LMF body. Defined here, OUTSIDE
 * HOST_BROWSER, for the same reason the other wasm-JIT flags are: mono-aot-cross links this file. */
int mono_wasm_jit_lmf_publish_diag = 0;
/* MONO_WASM_JIT_GUARD_KEEP_SLOTLIVE=1: do not silently disable SLOTLIVE when STOREGUARD/OBJGUARD is on,
 * so the guards can actually be pointed at an elision-dependent corruption. Costs guard COVERAGE only
 * (OBJGUARD kind 2's ref proxy goes partial); every address-range check stays sound. */
int mono_wasm_jit_guard_keep_slotlive = 0;

/* Aggregated bail-reason histogram (Part 4): the per-method WASM_JIT_BAIL lines (7028 of them in the
 * jit121 capture) buried the signal — 151 ldaddr, 47 EH. This rolls every bail into category buckets +
 * a per-opcode count so the dominant blocker is one summary line. Bumped at `done:` whenever a compile
 * bails (O(1), runs even at verbose 0); dumped by mono_wasm_jit_dump_bail_hist. */
enum { WJB_CALLEE_NOT_JITTED, WJB_RESIDUAL_SHAPE, WJB_EH_CLAUSE, WJB_ARGRET_TYPE, WJB_SYNC_OTHER, WJB_OPCODE, WJB_N };
static guint32 wj_bail_hist [WJB_N];
#define WJ_BAIL_OPMAX 1400
static guint32 wj_bail_op_hist [WJ_BAIL_OPMAX];   /* indexed by mini opcode; counts the >0 fail_op bails */
/* Ring buffer of the last 128 residual callees (MonoMethod*), for post-crash diagnosis: a residual's
 * interp_entry can be what trips a failure, and the last ring entries name it.
 * Populated (gated by MONO_WASM_JIT_STATS) in mono_wasm_jit_call_interp; dumped via the export below. */
MonoMethod *mono_wasm_jit_ring [128];
int mono_wasm_jit_ring_count = 0;
int mono_wasm_jit_ring_frozen = 0; /* set at a detected failure point so the ring stops recording
                                    * before the post-crash crash-report flood overwrites it */

/* Called from sre.c when RuntimeResolve returns null: freeze the residual ring so a post-crash
 * dumpResidualRing() shows the residuals up to the failure. */
void
mono_wasm_jit_freeze_ring (void)
{
	mono_wasm_jit_ring_frozen = 1;
}
/* MONO_WASM_JIT_RESIDUAL selects the un-JITted-target interp residual MODE (no-rebuild kill-switch +
 * a bisection knob to isolate which residual call SHAPE mis-marshals/corrupts, by restricting which
 * shapes take the residual vs bail the whole method to the interpreter):
 *   0 = off  (a JITted method bails to interp when it calls an un-JITted callee; pre-residual behaviour)
 *   1 = full (residual every supported direct call)
 *   2 = only calls with a VOID return   (skips return-value marshalling)
 *   3 = only calls with NO params       (skips param marshalling; `this` still allowed)
 *   4 = only STATIC calls (no `this`)   (skips this marshalling; params/return allowed)
 *   5 = everything EXCEPT calls with params AND a non-void return
 * Check the bench stats (residual count) to confirm a restricted mode still exercised the residual. */
int mono_wasm_jit_residual_mode = 0;   /* SHIPPED DEFAULT. Tuned on Minecraft 1.16.1 + Fabric + Sodium/Lithium under IKVM, 2026-08/09, plateau protocol. A number without a workload is not a result -- this one has one, and it is not necessarily right for anything else. */
/* 0 = do NOT residual-route an un-JITted callee: block on it and grow an island instead, so the
 * caller and callee end up compiled together. 1 (the old default) routed every such call through the
 * interp boundary at ~1,360 instructions of pure marshalling per crossing. RESIDUAL_PERM keeps the
 * one case that must still route: a PERMANENTLY un-JITtable callee, which can never clear. */
/* MONO_WASM_JIT_STACKPROBE: record the worst C-stack headroom seen at the compile chain's probe points.
 * DEFAULT OFF. Diagnostic only -- see wj_stack_probe. Exists because two rounds of shaving stack arrays
 * on a fault-count correlation established nothing, and one run of this settles it. */
int mono_wasm_jit_stackprobe = 0;
/* MONO_WASM_JIT_ADMIT_WALK (plan abstract-hatching-stearns A0), a bit mask over the admission's install walk
 * (wj_install_closure):
 *   1  walk with an explicit heap stack instead of C recursion. The recursive walk takes one C frame per descriptor
 *      along the DFS and per batch sibling (a 512-member group nests ~512 deep before its dependencies), and
 *      wj_admit_install_only's 512-byte error buffer can land in every one of those frames;
 *   2  (with 1) expand a batch's siblings once per walk generation, keyed by the WjBatchDesc snapshot, instead of
 *      re-looping all n siblings at every member reached (n^2 stamp checks a pass);
 *   4  one walk generation and one budget per TOP-LEVEL admission: a cycle break inside it (wj_admit_impl's
 *      state-1 arm) no longer starts a fresh pass over the whole closure. Every intra-group dependency edge is a
 *      cycle break, so a group admission repeated the closure walk once per such edge.
 * One admission of a 512-member group took 6-12 s with every bit clear (2026-11-20, p4; minor collections waited
 * on it, `stw 1.9-12.3 s`). Install order inside a walk is irrelevant (a module's own lazy banks are ensured by its
 * instantiation, mono_wasm_jit_instantiate_local / _batch_local), so 1 and 2 change cost and stack only.
 * 7 since 2026-11-27 (findings M79): with MONO_WASM_JIT_CONSOL=3, mctick's walks visit 313 k nodes against 42.2 M, and the
 * longest admission is 98 ms against 1.9 s (shorter than the unconsolidated defaults' 115 ms); adds no GC point. */
int mono_wasm_jit_admit_walk = 7;
/* Defined here (not in the HOST_BROWSER block) because mono_wasm_emit_method references it in BOTH the
 * runtime and the cross-compiler build; the env-init lives in mono_wasm_jit_auto_init (HOST_BROWSER). */
#ifndef HOST_BROWSER
/* Cross-compiler (host != wasm) stub. mono_wasm_emit_method bakes &mono_wasm_jit_check_store into the
 * OBJGUARD/STOREGUARD store paths (the STOREM/STOREMI macros), and that code is compiled in BOTH the
 * runtime and the AOT cross build — but the real body (below, in the HOST_BROWSER block) uses wasm-only
 * builtins (__builtin_wasm_memory_size), so it cannot compile for the x64 host. The cross-compiler never
 * calls mono_wasm_emit_method (that runs only when cfg->compile_wasm, the runtime browser JIT), so a
 * never-executed stub here just satisfies the link without perturbing the browser build. */
void mono_wasm_jit_check_store (guint8 *addr, int kind);
void mono_wasm_jit_check_store (guint8 *addr, int kind) { (void) addr; (void) kind; }
#endif
int mono_wasm_jit_missedref = 0;      /* MONO_WASM_JIT_MISSEDREF: diagnostic — log NONREF-classified vregs used as MEMBASE bases / call receivers + their defining opcode, to name an isref-inference gap. Default off. */
/* MONO_WASM_JIT_RAISE_NOGC: treat raising instructions as non-GC-points in clause-free methods, so
 * SLOTLIVE stops forcing every live ref into the GC frame just because a null check sits between its
 * def and its use. See the argument in wj_ins_is_gcpoint. A LEVEL, not a boolean:
 *   0 — off (default). A raise is an ordinary GC point everywhere.
 *   1 — liveness-only. The exemption applies to THIS method's own def/use generations (gc_gen ->
 *       needs_slot -> sl_elide) and NOT to method_nogc, effective_gcp_count, prior_gcps_are_polls or
 *       the terminal-vcall handoff, all of which publish "no collection can happen across here" to
 *       OTHER code — a claim a raise falsifies, since the raise allocates. Strictly more honest than
 *       level 2, and MEASURED STILL BROKEN (4/4 dead under a 4 MB nursery). That is how we know the
 *       frame-local half of the argument is the unsound one, not the published half.
 *   2 -- LEVEL 1 WITHOUT THE gen_skipped_raises GUARD, i.e. the exact codegen that measured 4/4 dead
 *        boots under a 4 MB nursery. THIS IS A POSITIVE CONTROL AND NOTHING ELSE. It is unsound by
 *        construction, it is never a shipping candidate, and it exists because a clean result from
 *        level 1 is worthless unless the same harness, the same build and the same session can still
 *        produce the failure on demand -- this bug is intermittent and timing-sensitive enough that
 *        "it stopped failing" is otherwise unfalsifiable.
 *
 *        (The OLD level 2 -- "exempt the PUBLISHED consumers too" -- is gone. It was also unsound, but
 *        it is the WRONG control now: the gen_skipped_raises fix may well have repaired it too, and a
 *        positive control that has itself been fixed proves nothing. This one is defined as the absence
 *        of the fix under test, so it cannot silently become clean.)
 *
 * Default OFF (silent-corruption risk class) -- AND THE PRODUCT SHIPS 1. See the ordering note in
 * wj_ins_is_gcpoint: the fix for the failure this knob is documented to have caused landed AFTER that
 * failure was measured, so `1` is unverified rather than known-good until the matrix in
 * scratchpad/mcsr/gcstress.sh is run. */
int mono_wasm_jit_raise_nogc = 0;
int mono_wasm_jit_refverify = 0;      /* MONO_WASM_JIT_REFVERIFY (0/1/2): after the isref fixpoint, cross-check classification against the structural vreg_is_ref/vreg_is_mp marking — 1 logs violations (a marked vreg classified nonref = lost seed = would-be silent corruption), 2 asserts. Debug only, default off. */
const char *mono_wasm_jit_dump_ir = NULL;  /* MONO_WASM_JIT_DUMP_IR=<substr>: dump clauses + bb regions + opcode stream for clause-bearing methods whose full name contains <substr> (EH-lowering ground truth, e.g. "indigo"). */
/* Island heuristic levers (Part 5), all default-OFF so the baseline is unchanged and each can be A/B'd. */
int mono_wasm_jit_entry_promote = 96;   /* SHIPPED DEFAULT. Tuned on Minecraft 1.16.1 + Fabric + Sodium/Lithium under IKVM, 2026-08/09, plateau protocol. A number without a workload is not a result -- this one has one, and it is not necessarily right for anything else. */
/* Lever A: interp->JIT crossings before the CALLER is queued for upward island growth. 0 disabled it entirely. */   /* Lever A: MONO_WASM_JIT_ENTRY_PROMOTE=N — after a hot interp caller invokes JITted callees N times, force-JIT the caller (grow the island UPWARD). 0 = off. */
int mono_wasm_jit_profile_fast = 0;    /* MONO_WASM_JIT_PROFILE_FAST=1 — emit inline volume counters into the fast dispatch paths (INLINE_AOT direct, inline f-slot IC hit, inline AOT-IC hit) which otherwise call no counting helper. Adds hot-path overhead, so OFF by default (only for a dedicated cost-attribution run). Feeds WJC_FAST_*. */
int mono_wasm_jit_promotion_drain = 8; /* MONO_WASM_JIT_PROMOTION_DRAIN — max queued promotions (Lever A callers, block-promote callees, and woken waiters) drained per safe point. */

static gboolean
wj_method_raise_exempt (MonoCompile *cfg)
{
	return mono_wasm_jit_raise_nogc && cfg->header->num_clauses == 0;
}

/* TRUE if `name` is in the comma-separated MONO_WASM_JIT_METHOD list (bring-up targeting). */
gboolean
mono_wasm_jit_name_targeted (const char *name)
{
	const char *t = g_getenv ("MONO_WASM_JIT_METHOD");
	const char *p;
	size_t nl;
	if (!t || !name)
		return FALSE;
	nl = strlen (name);
	for (p = t; *p; ) {
		const char *c = strchr (p, ',');
		size_t seg = c ? (size_t) (c - p) : strlen (p);
		if (seg == nl && !strncmp (p, name, nl))
			return TRUE;
		if (!c)
			break;
		p = c + 1;
	}
	return FALSE;
}

/* Bisection knob: TRUE if `name` (a residual callee's simple name) is in the comma-separated
 * MONO_WASM_JIT_RESIDUAL_SKIP list, so that residual is bailed to the interpreter. Lets us pin which
 * specific residual callee corrupts real code WITHOUT a rebuild — just set the env var and re-run,
 * narrowing the list by halves. Read at emit time (once per JITted method), so it's cheap. */
gboolean
mono_wasm_jit_residual_name_skipped (const char *name)
{
	const char *t = g_getenv ("MONO_WASM_JIT_RESIDUAL_SKIP");
	const char *p;
	size_t nl;
	if (!t || !name)
		return FALSE;
	nl = strlen (name);
	for (p = t; *p; ) {
		const char *c = strchr (p, ',');
		size_t seg = c ? (size_t) (c - p) : strlen (p);
		if (seg == nl && !strncmp (p, name, nl))
			return TRUE;
		if (!c)
			break;
		p = c + 1;
	}
	return FALSE;
}

/* Coverage-stable bisection denylist: TRUE if `name` (a method's simple name) is in the comma-separated
 * MONO_WASM_JIT_NO_METHOD list, so the auto-JIT trigger leaves it in the interpreter. Lets us pin which
 * JITted method computes a wrong value WITHOUT turning auto-JIT off (which perturbs startup) — deny
 * halves of the registered set and re-run.
 *
 * Simple names alone cannot finish a bisection when the suspect set shares one name: this codebase has 187
 * distinct `accept` methods (the visitor pattern, plus every IKVM-generated functional-interface bridge), so
 * "deny accept" is all-or-nothing and the search stops exactly where it needs to get finer. Accept
 * class-qualified segments too -- "Class:name" or "Ns.Class:name" -- which makes the set bisectable down to a
 * single method. Segments without a ':' keep the original simple-name meaning, so existing denylists behave
 * identically. */
/* R376: MONO_WASM_JIT_NO_IMAGE=<assembly>[:<namespace prefix>][,...] leaves every method of those assemblies (or of the
 * classes in them whose namespace starts with the prefix; "-" matches the empty namespace, "=Ns" exactly Ns) in the interpreter -- the
 * coarse cuts of a bisection when a whole build (the no-AOT W0) miscompiles and the suspect is "code it JITs for the
 * first time". The assembly name matches exactly. Field reads only; the class used is the outermost declaring class,
 * so nested types go with their parent's namespace. */
static gboolean
wj_image_denied (MonoMethod *m)
{
	const char *t = g_getenv ("MONO_WASM_JIT_NO_IMAGE");
	const char *an, *p, *ns;
	MonoClass *k;
	size_t n;
	if (!t || !*t || !m->klass)
		return FALSE;
	an = m_class_get_image (m->klass) ? m_class_get_image (m->klass)->assembly_name : NULL;
	if (!an)
		return FALSE;
	for (k = m->klass; m_class_get_nested_in (k); k = m_class_get_nested_in (k))
		;
	ns = m_class_get_name_space (k);
	if (!ns)
		ns = "";
	n = strlen (an);
	for (p = t; *p; ) {
		const char *c = strchr (p, ',');
		size_t len = c ? (size_t) (c - p) : strlen (p);
		const char *colon = memchr (p, ':', len);
		size_t alen = colon ? (size_t) (colon - p) : len;
		if (alen == n && !strncmp (p, an, n)) {
			if (!colon)
				return TRUE;
			{
				const char *pre = colon + 1;
				size_t plen = len - alen - 1;
				if (plen == 1 && *pre == '-') {
					if (!*ns)
						return TRUE;
				} else if (plen > 1 && *pre == '=') {   /* "=Ns": exactly that namespace */
					if (strlen (ns) == plen - 1 && !strncmp (ns, pre + 1, plen - 1))
						return TRUE;
				} else if (!strncmp (ns, pre, plen))
					return TRUE;
			}
		}
		if (!c)
			break;
		p = c + 1;
	}
	return FALSE;
}

/* R376: MONO_WASM_JIT_BISECT=<assembly>:<lo>-<hi> denies the methods of that assembly whose ORDINAL -- the order in
 * which they first reach this check, i.e. roughly compile order -- is in [lo, hi). Halving that range bisects a
 * miscompile the namespace cuts cannot isolate. The ordinal lives in an append-only pointer-keyed table (hashing a
 * pointer never dereferences it); a full table stops numbering, and unnumbered methods are not denied. */
#define WJ_BISECT_SLOTS 65536
static MonoMethod *wj_bisect_m [WJ_BISECT_SLOTS];
static gint32 wj_bisect_ord [WJ_BISECT_SLOTS];
static volatile gint32 wj_bisect_state [WJ_BISECT_SLOTS];
static volatile gint32 wj_bisect_next;

static gboolean
wj_bisect_denied (MonoMethod *m)
{
	static int parsed = 0, lo = 0, hi = 0;
	static char asmname [128];
	const char *an;
	gint32 ord = -1;
	gsize h;
	int i;
	if (!parsed) {
		const char *t = g_getenv ("MONO_WASM_JIT_BISECT");
		const char *colon = t ? strrchr (t, ':') : NULL;
		if (colon && (size_t) (colon - t) < sizeof (asmname) && sscanf (colon + 1, "%d-%d", &lo, &hi) == 2) {
			memcpy (asmname, t, colon - t);
			asmname [colon - t] = 0;
			parsed = 1;
		} else
			parsed = -1;
	}
	if (parsed < 0 || !m->klass || !m_class_get_image (m->klass))
		return FALSE;
	an = m_class_get_image (m->klass)->assembly_name;
	if (!an || strcmp (an, asmname))
		return FALSE;
	h = ((gsize) m >> 3) & (WJ_BISECT_SLOTS - 1);
	for (i = 0; i < 64; ++i) {
		int idx = (h + i) & (WJ_BISECT_SLOTS - 1);
		if (wj_bisect_state [idx] == 2 && wj_bisect_m [idx] == m) { ord = wj_bisect_ord [idx]; break; }
		if (wj_bisect_state [idx] == 0 && mono_atomic_cas_i32 (&wj_bisect_state [idx], 1, 0) == 0) {
			wj_bisect_m [idx] = m;
			wj_bisect_ord [idx] = ord = mono_atomic_fetch_add_i32 (&wj_bisect_next, 1);
			mono_memory_barrier ();
			wj_bisect_state [idx] = 2;
			if (hi - lo <= 16 && ord >= lo && ord < hi) {   /* the last steps: name what is denied */
				printf ("[wasm-jit] bisect-deny %d %s.%s:%s\n", ord, m_class_get_name_space (m->klass), m_class_get_name (m->klass), m->name);
				fflush (stdout);
			}
			break;
		}
	}
	return ord >= lo && ord < hi;
}

gboolean
mono_wasm_jit_method_denied (MonoMethod *m)
{
	const char *t = g_getenv ("MONO_WASM_JIT_NO_METHOD");
	const char *p;
	const char *name, *kn, *ns;
	if (m && wj_image_denied (m))
		return TRUE;
	if (m && wj_bisect_denied (m))
		return TRUE;
	if (!t || !m || !m->name)
		return FALSE;
	name = m->name;
	kn = m->klass ? m_class_get_name (m->klass) : NULL;
	ns = m->klass ? m_class_get_name_space (m->klass) : NULL;
	for (p = t; *p; ) {
		const char *c = strchr (p, ',');
		size_t seg = c ? (size_t) (c - p) : strlen (p);
		const char *colon = memchr (p, ':', seg);
		if (!colon) {
			/* simple name, original behaviour */
			if (seg == strlen (name) && !strncmp (p, name, seg))
				return TRUE;
		} else {
			size_t clen = (size_t) (colon - p);
			const char *mp = colon + 1;
			size_t mlen = seg - clen - 1;
			int want_argc = -1;
			/* Optional "/N" arity suffix: "Class:accept/3" denies only the 3-parameter overload. Needed
			 * because class+name cannot separate overloads, and ClassReader:accept is TWO methods -- a
			 * 931-byte forwarder and the 18 KB class parser -- which a class-qualified segment denies
			 * together. A '/' here is unambiguous: nested classes put their '/' in the CLASS part, before
			 * the colon. */
			{
				const char *slash = memchr (mp, '/', mlen);
				if (slash) {
					want_argc = atoi (slash + 1);
					mlen = (size_t) (slash - mp);
				}
			}
			if (want_argc >= 0) {
				MonoMethodSignature *sig = mono_method_signature_internal (m);
				if (!sig || sig->param_count != want_argc) { if (!c) break; p = c + 1; continue; }
			}
			if (mlen == strlen (name) && !strncmp (mp, name, mlen)) {
				gboolean hit = FALSE;
				/* match the class part against either "Class" or "Ns.Class" */
				if (kn && clen == strlen (kn) && !strncmp (p, kn, clen))
					hit = TRUE;
				if (!hit && kn && ns && *ns) {
					size_t want = strlen (ns) + 1 + strlen (kn);
					if (clen == want && !strncmp (p, ns, strlen (ns)) &&
					    p [strlen (ns)] == '.' && !strncmp (p + strlen (ns) + 1, kn, strlen (kn)))
						hit = TRUE;
				}
				if (hit) {
					/* Announce it. A qualified segment that matches NOTHING -- one typo in a class name --
					 * denies nothing and the run comes back "clean", which during a bisection reads as
					 * "the culprit is in the other half" and sends the search down the wrong branch. The
					 * tally lets the runner assert that the arm actually removed a method. Capped so a
					 * retrying trigger cannot flood the log. */
					static int shown;
					if (shown < 64) {
						shown++;
						printf ("WASM_JIT_DENY_QUALIFIED %s%s%s:%s\n",
							ns && *ns ? ns : "", ns && *ns ? "." : "", kn ? kn : "?", name);
					}
					return TRUE;
				}
			}
		}
		if (!c)
			break;
		p = c + 1;
	}
	return FALSE;
}

gboolean
mono_wasm_jit_name_denied (const char *name)
{
	const char *t = g_getenv ("MONO_WASM_JIT_NO_METHOD");
	const char *p;
	size_t nl;
	if (!t || !name)
		return FALSE;
	nl = strlen (name);
	for (p = t; *p; ) {
		const char *c = strchr (p, ',');
		size_t seg = c ? (size_t) (c - p) : strlen (p);
		if (seg == nl && !strncmp (p, name, nl))
			return TRUE;
		if (!c)
			break;
		p = c + 1;
	}
	return FALSE;
}

/* REF-SAFETY DIAGNOSTIC: TRUE if `name` is in the comma-separated MONO_WASM_JIT_REFDIAG list. For each
 * such method the emitter dumps every pointer vreg used as a load/store base that the isref pass left
 * UNclassified, with its defining opcode — pinning the ref-producing op the classifier misses (the
 * GC-unsafe local that gets collected/moved across a GC point -> stray store -> heap corruption). */
gboolean
mono_wasm_jit_refdiag_name (const char *name)
{
	const char *t = g_getenv ("MONO_WASM_JIT_REFDIAG");
	const char *p;
	size_t nl;
	if (!t || !name)
		return FALSE;
	nl = strlen (name);
	for (p = t; *p; ) {
		const char *c = strchr (p, ',');
		size_t seg = c ? (size_t) (c - p) : strlen (p);
		if (seg == nl && !strncmp (p, name, nl))
			return TRUE;
		if (!c)
			break;
		p = c + 1;
	}
	return FALSE;
}

/* TRUE if MONO_WASM_JIT_LLVMONLY is set: compile targeted methods with cfg->llvm_only so the
 * front-end emits the llvmonly indirect-dispatch IR (ftndesc-based virtual/interp calls) that the
 * wasm backend can lower, instead of the normal vtable-slot dispatch (which on wasm calls a
 * fixed-signature trampoline → call_indirect signature mismatch). Trade-off: direct calls also go
 * through ftndescs (interp-entry) rather than the Phase-2 direct f-slot — correct, slightly slower.
 * Gated so the direct-call f-slot path remains the default. */
gboolean
mono_wasm_jit_llvmonly_enabled (void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *e = g_getenv ("MONO_WASM_JIT_LLVMONLY");
		cached = (e && *e && *e != '0') ? 1 : 0;
	}
	return cached;
}

/* Phase 5 (mini-wasm-lazy.inc, included at the end of this file). The first two compile in both builds. */
static gboolean wj_lazy_is_pool_slot (int slot);
static gboolean wj_lazy_dep_needs_real (int slot);
#ifdef HOST_BROWSER
static gboolean wj_lazy_dep_ok (int slot);
static void wj_lazy_ensure_bank_of_slot (int slot);
static void wj_hook_restub_slots (const int *f_slots, int n);   /* H5: after a group install */
static gboolean wj_lazy_pool_ft (int slot, WasmFuncType *out);
static const char *wj_lazy_refusal (MonoMethod *m, MonoMethodSignature *csig, gboolean rgctx, const WasmFuncType *ct, int *counter);
static int wj_lazy_reserve (MonoMethod *m, MonoMethodSignature *csig, gboolean rgctx, const WasmFuncType *ct);
static int wj_lazy_arm_fslot (MonoMethod *target, MonoMethod *self, const WasmFuncType *ftd);
#endif

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_EH_DROP (plan WP6's instrument; UNSOUND): a comma-separated list of `Class:method`, the class by its
 * simple name. A listed method whose clauses are all catch or filter clauses is compiled as though it had none: each
 * filter and handler region becomes nops ending in `ldnull; throw`, never reached, and an exception its try regions raise
 * leaves the body as if uncaught. It prices what an EH root pays for its clauses (the R353 record, the dispatcher CFG,
 * lazy and cold frames, no-GC credit for its callers) on a method whose catch only builds a crash report, as
 * LevelChunk.getBlockState's does. The interpreter and OSR bodies keep the real header. Unset = off. */
static char *wj_eh_drop_list;
static volatile int wj_eh_drop_init;
gint32 mono_wasm_jit_eh_drop_n [3];   /* compiled clause-free; refused (a finally or fault clause); refused (a region) */

/* TRUE if `method` is named in `list`, a comma-separated list of `Class:method` (the class by its simple name). Field
 * reads only: no metadata is resolved. */
static gboolean
wj_method_listed (const char *list, MonoMethod *method)
{
	const char *l, *cn = m_class_get_name (method->klass), *mn = method->name;
	size_t cl = strlen (cn), ml = strlen (mn);
	for (l = list; l && *l; ) {
		const char *c = strchr (l, ',');
		size_t n = c ? (size_t) (c - l) : strlen (l);
		if (n == cl + 1 + ml && !strncmp (l, cn, cl) && l [cl] == ':' && !strncmp (l + cl + 1, mn, ml))
			return TRUE;
		l += n;
		if (*l == ',')
			++l;
	}
	return FALSE;
}

/* MONO_WASM_JIT_EH_NOREC (an instrument for plan WP6; UNSOUND): the same list form as EH_DROP. A listed EH method keeps
 * its clauses, its frame (record space included) and its landing pad, but never links its R353 record: no push in the
 * prologue, no pop at an exit, no IL-offset store a block. Mono's exception passes then do not stop at the frame, so an
 * exception through it is handled out of order. Against EH_DROP it splits what an EH root pays into the record (this)
 * and the rest (the dispatcher CFG, no lazy or cold frames, no no-GC credit). The entry `*inl` also lists every root
 * whose clauses all came from EH-inlined callees (MONO_WASM_JIT_EH_INLINE bit 4): with EH_INLINE_ONLY naming EH_DROP's
 * methods, that prices a record-free EH design WITH inlining against EH_DROP, its ceiling. Unset = off. */
static char *wj_eh_norec_list;
static volatile int wj_eh_norec_init;
static gboolean wj_eh_norec_inl;
gint32 mono_wasm_jit_eh_norec_n;   /* bodies emitted without their record */

static gboolean
wj_eh_norec_listed (MonoCompile *cfg)
{
	if (!wj_eh_norec_init) {
		const char *e = g_getenv ("MONO_WASM_JIT_EH_NOREC");
		wj_eh_norec_list = (e && *e) ? g_strdup (e) : NULL;
		wj_eh_norec_inl = wj_eh_norec_list && strstr (wj_eh_norec_list, "*inl") != NULL;
		mono_memory_barrier ();
		wj_eh_norec_init = 1;
	}
	if (!wj_eh_norec_list)
		return FALSE;
	if (wj_eh_norec_inl && cfg->wasm_eh_root_nclauses == 0 && cfg->wasm_eh_ninst > 1)
		return TRUE;
	return wj_method_listed (wj_eh_norec_list, cfg->method);
}

/* MONO_WASM_JIT_EH_INLINE_ONLY (an instrument for plan WP6): EH_DROP's list form. When set, MONO_WASM_JIT_EH_INLINE
 * imports the clauses of the listed callees only (method-to-ir.c wj_eh_inst_begin; WJC_EHINL_REFUSED_OTHER counts the
 * rest). Unset = every callee the bits admit. */
static char *wj_eh_inline_only;
static volatile int wj_eh_inline_only_init;

gboolean
mono_wasm_jit_eh_inline_listed (MonoMethod *method)
{
	if (!wj_eh_inline_only_init) {
		const char *e = g_getenv ("MONO_WASM_JIT_EH_INLINE_ONLY");
		wj_eh_inline_only = (e && *e) ? g_strdup (e) : NULL;
		mono_memory_barrier ();
		wj_eh_inline_only_init = 1;
	}
	return !wj_eh_inline_only || wj_method_listed (wj_eh_inline_only, method);
}

/* MONO_WASM_JIT_CHA_DEP_EH_ONLY (an instrument, for bisecting CHA_DEP_EH): EH_DROP's list form. When set, CHA_DEP_EH splits
 * only the listed EH bodies; a list that starts with '!' splits every one but those. Unset = every catch-only body. */
static char *wj_cd_eh_only;
static volatile int wj_cd_eh_only_init;

gboolean
mono_wasm_jit_cha_dep_eh_listed (MonoMethod *method)
{
	if (!wj_cd_eh_only_init) {
		const char *e = g_getenv ("MONO_WASM_JIT_CHA_DEP_EH_ONLY");
		wj_cd_eh_only = (e && *e) ? g_strdup (e) : NULL;
		mono_memory_barrier ();
		wj_cd_eh_only_init = 1;
	}
	if (!wj_cd_eh_only)
		return TRUE;
	if (*wj_cd_eh_only == '!')
		return !wj_method_listed (wj_cd_eh_only + 1, method);
	return wj_method_listed (wj_cd_eh_only, method);
}

MonoMethodHeader *
mono_wasm_jit_eh_drop_header (MonoCompile *cfg, MonoMethod *method, MonoMethodHeader *h)
{
	guint8 *code;
	MonoMethodHeader *nh;
	gsize sz;
	guint i;

	if (!wj_eh_drop_init) {
		const char *e = g_getenv ("MONO_WASM_JIT_EH_DROP");
		wj_eh_drop_list = (e && *e) ? g_strdup (e) : NULL;
		mono_memory_barrier ();
		wj_eh_drop_init = 1;
	}
	if (!wj_eh_drop_list || !h->num_clauses || !wj_method_listed (wj_eh_drop_list, method))
		return NULL;
	for (i = 0; i < h->num_clauses; ++i) {
		MonoExceptionClause *c = &h->clauses [i];
		if (c->flags != MONO_EXCEPTION_CLAUSE_NONE && c->flags != MONO_EXCEPTION_CLAUSE_FILTER) {
			mono_atomic_inc_i32 (&mono_wasm_jit_eh_drop_n [1]);
			return NULL;
		}
		if (c->handler_len < 2 || c->handler_offset + c->handler_len > h->code_size ||
		    (c->flags == MONO_EXCEPTION_CLAUSE_FILTER &&
		     (c->data.filter_offset + 2 > c->handler_offset || c->handler_offset > h->code_size))) {
			mono_atomic_inc_i32 (&mono_wasm_jit_eh_drop_n [2]);
			return NULL;
		}
	}
	code = (guint8 *) mono_mempool_alloc (cfg->mempool, h->code_size);
	memcpy (code, h->code, h->code_size);
	for (i = 0; i < h->num_clauses; ++i) {
		MonoExceptionClause *c = &h->clauses [i];
		guint32 s = c->flags == MONO_EXCEPTION_CLAUSE_FILTER ? c->data.filter_offset : c->handler_offset;
		guint32 e = c->handler_offset + c->handler_len;
		memset (code + s, CEE_NOP, e - s);
		if (c->flags == MONO_EXCEPTION_CLAUSE_FILTER) {   /* the filter region ends in its own throw */
			code [c->handler_offset - 2] = CEE_LDNULL;
			code [c->handler_offset - 1] = CEE_THROW;
		}
		code [e - 2] = CEE_LDNULL;
		code [e - 1] = CEE_THROW;
	}
	sz = MONO_SIZEOF_METHOD_HEADER + h->num_locals * sizeof (MonoType *);
	nh = (MonoMethodHeader *) mono_mempool_alloc0 (cfg->mempool, sz);
	memcpy (nh, h, sz);
	nh->is_transient = FALSE;
	nh->code = code;
	nh->num_clauses = 0;
	nh->clauses = NULL;
	mono_atomic_inc_i32 (&mono_wasm_jit_eh_drop_n [0]);
	return nh;
}

#include "mini-wasm-diagnostics.inc"
/* Per-thread record of which function-table slots THIS thread actually instantiated (instantiate_local
 * returned 1). The wasm function table is per-thread for dynamic entries, and the jiterpreter PREFILLS
 * every JitCall slot with a non-null placeholder (mono_jiterp_placeholder_jit_call, signature
 * (i32,i32,i32,i32)->void). So a slot can be non-null yet NOT hold this method's real export on this
 * thread — e.g. instantiate_local failed here (OOM/CompileError under memory pressure) while it succeeded
 * on the compiling thread. call_indirect-ing such a slot is a signature-mismatch wasm TRAP that kills the
 * worker. The interp invoke paths consult mono_wasm_jit_slot_live() and fall back to the interpreter when
 * the slot isn't live on this thread, instead of trapping. */
void mono_wasm_jit_free_note (const void *p, guint32 usable, const char *tag);   /* R471, below */
guint32 mono_wasm_jit_usable_size (const void *p);
/* g_realloc that records the old block in the R471 free ring when it moved (MONO_WASM_JIT_BYTES_CHECK only). */
static gpointer
wj_realloc_noted (gpointer old, gsize n, const char *tag)
{
	guint32 os = mono_wasm_jit_usable_size (old);
	gpointer p = g_realloc (old, n);
	if (os && p != old)
		mono_wasm_jit_free_note (old, os, tag);
	wj_thread_state_note ();   /* R484: every caller is a __thread array */
	return p;
}
static __thread guint8 *wj_slot_live = NULL;
static __thread int wj_slot_live_cap = 0;   /* capacity, in slots */
static __thread guint8 *wj_slot_installed = NULL;
static __thread int wj_slot_installed_cap = 0;
/* W1 C0: per slot, the PAYLOAD (wj_payload_new) of the module THIS pthread installed there; 0 = none. Written only
 * where the table is written (instantiate_local/_batch_local, the lazy alias); a new pthread starts with none, like
 * the bitmaps. Install tests compare it with the payload the registry publishes now (see WjRegEntry.payload). */
static __thread guint32 *wj_slot_payload = NULL;
static __thread int wj_slot_payload_cap = 0;   /* entries; entry i is slot wj_slot_payload_lo + i */
/* R502: the window's first slot. Indexed from 0 the array paid for every slot below the first JIT slot -- the main
 * module's ~255 k static table entries -- in every pthread that installed anything: 45 MiB at 41 threads of the 26.2
 * world creation, 1-2 MiB each. Only the two accessors below touch the array, so the window is free to move. */
static __thread int wj_slot_payload_lo = 0;
static volatile gint32 wj_payload_seq;

/* A fresh payload id for module bytes about to be published. Never 0, never reused. */
static guint32
wj_payload_new (void)
{
	guint32 p;
	do
		p = (guint32) mono_atomic_inc_i32 (&wj_payload_seq);
	while (p == 0);
	return p;
}

#define WJ_SLOT_PAYLOAD_GRAIN 1024

/* R507 bisection: MONO_WASM_JIT_PAYLOAD_WINDOW=0 pins the window at slot 0, i.e. the pre-R502 [0, cap) layout. */
static int
wj_payload_window (void)
{
	static int on = -1;
	if (G_UNLIKELY (on < 0)) {
		char *v = g_getenv ("MONO_WASM_JIT_PAYLOAD_WINDOW");
		on = (v && *v == '0') ? 0 : 1;
		g_free (v);
	}
	return on;
}

/* MODFREE: per pthread, how many table slots hold each module it installed (payload -> count). A module's last slot
 * overwritten here means this worker's table no longer reaches its instance, which V8 can then collect; process-wide,
 * WJC_MOD_HELD - WJC_MOD_DROPPED - WJC_MOD_EXIT_DROPPED is the number of (pthread, instance) pairs a table still holds,
 * current modules included ([wasm-jit modfree]). Superseded modules are freed only once every pair is dropped. */
static __thread GHashTable *wj_payload_refs;

/* MODFREE census, process-wide: which pthreads still reach each module (payload -> WjModHold), and when each such
 * pthread last drained a publication (WjModThread), for [wasm-jit modfree] superseded-but-held (mono_wasm_jit_modfree_census).
 * V8 shares a NativeModule across isolates, so ONE pthread that still reaches a superseded module keeps its code. */
#define WJ_MOD_HOLDERS 4
typedef struct { int n; gpointer tid [WJ_MOD_HOLDERS]; } WjModHold;
typedef struct { gpointer tid; gint64 first_ms, last_drain_ms, last_install_ms; gboolean is_main; int exited; } WjModThread;
static GHashTable *wj_mod_hold;      /* payload -> WjModHold */
static GHashTable *wj_mod_threads;   /* tid -> WjModThread */
static mono_mutex_t wj_mod_lock;
static gint32 wj_mod_lock_state;

static void
wj_mod_lock_take (void)
{
	if (G_UNLIKELY (mono_atomic_load_i32 (&wj_mod_lock_state) != 2)) {
		if (mono_atomic_cas_i32 (&wj_mod_lock_state, 1, 0) == 0) {
			mono_os_mutex_init (&wj_mod_lock);
			wj_mod_hold = g_hash_table_new (g_direct_hash, g_direct_equal);
			wj_mod_threads = g_hash_table_new (g_direct_hash, g_direct_equal);
			mono_atomic_store_i32 (&wj_mod_lock_state, 2);
		} else {
			while (mono_atomic_load_i32 (&wj_mod_lock_state) != 2)
				;
		}
	}
	mono_os_mutex_lock (&wj_mod_lock);
}

static WjModThread *
wj_mod_thread_locked (void)
{
	gpointer tid = (gpointer) (gsize) pthread_self ();
	WjModThread *t = (WjModThread *) g_hash_table_lookup (wj_mod_threads, tid);
	if (!t) {
		t = g_new0 (WjModThread, 1);
		t->tid = tid;
		t->first_ms = mono_msec_ticks ();
#ifdef HOST_BROWSER
		t->is_main = emscripten_is_main_browser_thread ();
#endif
		g_hash_table_insert (wj_mod_threads, tid, t);
	}
	return t;
}

/* this pthread's first (D > 0) or last (D < 0) table slot of PAYLOAD */
static void
wj_mod_hold_note (guint32 payload, int d)
{
	gpointer k = GUINT_TO_POINTER (payload), tid = (gpointer) (gsize) pthread_self ();
	WjModHold *h;
	int i;
	wj_mod_lock_take ();
	h = (WjModHold *) g_hash_table_lookup (wj_mod_hold, k);
	if (d > 0) {
		if (!h) {
			h = g_new0 (WjModHold, 1);
			g_hash_table_insert (wj_mod_hold, k, h);
		}
		if (h->n < WJ_MOD_HOLDERS)
			h->tid [h->n] = tid;
		h->n++;
		wj_mod_thread_locked ()->last_install_ms = mono_msec_ticks ();
	} else if (h) {
		for (i = 0; i < MIN (h->n, WJ_MOD_HOLDERS); ++i)
			if (h->tid [i] == tid) {
				h->tid [i] = h->tid [MIN (h->n, WJ_MOD_HOLDERS) - 1];
				break;
			}
		if (--h->n <= 0) {
			g_hash_table_remove (wj_mod_hold, k);
			g_free (h);
		}
	}
	mono_os_mutex_unlock (&wj_mod_lock);
}

/* mini-wasm-publish.inc: this pthread finished a rendezvous drain */
static void
wj_mod_note_drain (void)
{
	wj_mod_lock_take ();
	wj_mod_thread_locked ()->last_drain_ms = mono_msec_ticks ();
	mono_os_mutex_unlock (&wj_mod_lock);
}

static void
wj_payload_ref (guint32 payload, int d)
{
	gpointer k = GUINT_TO_POINTER (payload);
	int c;
	if (!payload)
		return;
	if (!wj_payload_refs) {
		if (d < 0)
			return;
		wj_payload_refs = g_hash_table_new (g_direct_hash, g_direct_equal);
	}
	c = GPOINTER_TO_INT (g_hash_table_lookup (wj_payload_refs, k)) + d;
	if (c <= 0) {
		if (g_hash_table_remove (wj_payload_refs, k)) {
			mono_wasm_jit_count (WJC_MOD_DROPPED);
			wj_mod_hold_note (payload, -1);
		}
	} else {
		if (c == 1 && d > 0) {
			mono_wasm_jit_count (WJC_MOD_HELD);
			wj_mod_hold_note (payload, 1);
		}
		g_hash_table_insert (wj_payload_refs, k, GINT_TO_POINTER (c));
	}
}

static void
wj_slot_payload_set (int slot, guint32 payload)
{
	int lo = wj_slot_payload_lo, cap = wj_slot_payload_cap;
	if (slot <= 0)
		return;
	if (slot >= lo && slot < lo + cap && wj_slot_payload [slot - lo] != payload) {
		wj_payload_ref (wj_slot_payload [slot - lo], -1);
		wj_payload_ref (payload, 1);
	} else if (!(slot >= lo && slot < lo + cap)) {
		wj_payload_ref (payload, 1);   /* outside the window the slot holds nothing yet */
	}
	if (G_UNLIKELY (slot < lo || slot >= lo + cap)) {
		int nlo, nhi, ncap, shift;
		if (!payload)
			return;   /* clearing a slot outside the window: it holds nothing */
		nlo = cap ? MIN (lo, slot & ~(WJ_SLOT_PAYLOAD_GRAIN - 1)) : slot & ~(WJ_SLOT_PAYLOAD_GRAIN - 1);
		if (!wj_payload_window ())
			nlo = 0;
		nhi = cap ? MAX (lo + cap, (slot | (WJ_SLOT_PAYLOAD_GRAIN - 1)) + 1) : (slot | (WJ_SLOT_PAYLOAD_GRAIN - 1)) + 1;
		/* Slots are handed out upward, so leave the top 1.25x the span to amortize, in whole grains. */
		ncap = nhi - nlo;
		if (cap && slot >= lo + cap)
			ncap = MAX (ncap, cap + cap / 4);
		ncap = (ncap + WJ_SLOT_PAYLOAD_GRAIN - 1) & ~(WJ_SLOT_PAYLOAD_GRAIN - 1);
		shift = cap ? lo - nlo : 0;
		wj_slot_payload = (guint32 *) wj_realloc_noted (wj_slot_payload, (gsize) ncap * sizeof (guint32), "slot_payload");
		if (shift)
			memmove (wj_slot_payload + shift, wj_slot_payload, (gsize) cap * sizeof (guint32));
		memset (wj_slot_payload, 0, (gsize) shift * sizeof (guint32));
		memset (wj_slot_payload + shift + cap, 0, (gsize) (ncap - shift - cap) * sizeof (guint32));
		wj_slot_payload_lo = lo = nlo;
		wj_slot_payload_cap = ncap;
	}
	wj_slot_payload [slot - lo] = payload;
}

static inline guint32
wj_slot_payload_at (int slot)
{
	int i = slot - wj_slot_payload_lo;
	return (slot > 0 && i >= 0 && i < wj_slot_payload_cap) ? wj_slot_payload [i] : 0;
}

static int wj_slot_is_installed (int slot);   /* defined below; used by the guard in wj_mark_slot_live */

static void
wj_mark_slot_live (int slot)
{
	/* NEVER PUBLISH A SLOT THIS THREAD DID NOT WRITE. Two different questions shared this bitmap:
	 * `wj_slot_installed` is "did THIS thread write this table slot" (set only inside
	 * instantiate_local / instantiate_batch_local, i.e. only after a real write), while liveness is
	 * "is it safe to dispatch". mono_wasm_jit_admit publishes the latter SEPARATELY from any write, so
	 * any admit path that skips instantiation publishes a slot still holding the jiterpreter prefill --
	 * observed as `live=1 probe=2 arity=4` (R150). Gating the sibling loop reduced that but did not
	 * close it, because the invariant was maintained at each publisher rather than at the bitmap.
	 *
	 * Enforce it HERE, not in mono_wasm_jit_slot_live: emitted code reads this bitmap directly through
	 * mono_wasm_jit_slot_live_ptr_addr, so a check inside the C accessor would miss the JITted fast path
	 * entirely. Refusing at the publisher keeps the one bitmap honest for every consumer, C or emitted.
	 * Legitimate callers are unaffected: admit marks re->e/re->f only after instantiate_*_local, which
	 * marks installed for every member it writes. */
	if (!wj_slot_is_installed (slot))
		return;
	if (slot <= 0)
		return;
	if (G_UNLIKELY (slot >= wj_slot_live_cap)) {
		int oldbytes = (wj_slot_live_cap + 7) / 8;
		int ncap = wj_slot_live_cap ? wj_slot_live_cap : 1024;
		int nbytes;
		while (slot >= ncap)
			ncap *= 2;
		nbytes = (ncap + 7) / 8;
		wj_slot_live = (guint8 *) wj_realloc_noted (wj_slot_live, nbytes, "slot_live");
		memset (wj_slot_live + oldbytes, 0, nbytes - oldbytes);
		wj_slot_live_cap = ncap;
	}
	wj_slot_live [slot >> 3] |= (guint8) (1u << (slot & 7));
}

/* Clear THIS thread's record that it wrote a table slot, so mono_wasm_jit_admit re-instantiates it here.
 * The counterpart of wj_mark_slot_installed, and the mechanism that lets a rolled-back group be undone on
 * the worker that formed it WITHOUT publishing a new generation and dragging every other worker into a
 * re-admission it has no reason to do. Liveness goes with it: wj_mark_slot_live refuses to publish a slot
 * that is not installed, so clearing installed cannot leave a stale live bit behind. */
static void
wj_clear_slot_installed (int slot)
{
	if (slot <= 0 || slot >= wj_slot_installed_cap)
		return;
	wj_slot_installed [slot >> 3] &= (guint8) ~(1u << (slot & 7));
	wj_slot_payload_set (slot, 0);
	if (slot < wj_slot_live_cap)
		wj_slot_live [slot >> 3] &= (guint8) ~(1u << (slot & 7));
}

static void
wj_mark_slot_installed (int slot)
{
	if (slot <= 0)
		return;
	if (G_UNLIKELY (slot >= wj_slot_installed_cap)) {
		int oldbytes = (wj_slot_installed_cap + 7) / 8;
		int ncap = wj_slot_installed_cap ? wj_slot_installed_cap : 1024;
		int nbytes;
		while (slot >= ncap) ncap *= 2;
		nbytes = (ncap + 7) / 8;
		wj_slot_installed = (guint8 *) wj_realloc_noted (wj_slot_installed, nbytes, "slot_installed");
		memset (wj_slot_installed + oldbytes, 0, nbytes - oldbytes);
		wj_slot_installed_cap = ncap;
	}
	wj_slot_installed [slot >> 3] |= (guint8)(1u << (slot & 7));
}

static int
wj_slot_is_installed (int slot)
{
	return slot > 0 && slot < wj_slot_installed_cap &&
		((wj_slot_installed [slot >> 3] >> (slot & 7)) & 1);
}

/* TRUE iff THIS thread successfully instantiated the module owning `slot` (so call_indirect-ing it is
 * safe). Read by the interp invoke paths + the vcall f-slot resolver in interp.c, and imported by the
 * jiterpreter's interp-entry trampoline (hence exported to JS) to guard its direct-forward fast path. */
WJ_KEEPALIVE int
mono_wasm_jit_slot_live (int slot)
{
	if (slot <= 0 || slot >= wj_slot_live_cap)
		return 0;
	return (wj_slot_live [slot >> 3] >> (slot & 7)) & 1;
}

/* MONO_WASM_JIT_PIC_L0=2: called by an L0 hit with its f-slot, which must be live on this pthread. Counted unconditionally
 * (a verify run reads it with stats on). */
void mono_wasm_jit_pic_l0_verify (int fslot);
void
mono_wasm_jit_pic_l0_verify (int fslot)
{
	if (!mono_wasm_jit_slot_live (fslot))
		mono_atomic_inc_i64 (&mono_wasm_jit_counters [WJC_PIC_L0_NOTLIVE]);
}

/* Addresses of the per-thread liveness bitmap pointer + capacity, for the emitter's INLINE liveness check on
 * the vcall f-slot IC hot path (replaces the per-hit mono_wasm_jit_slot_live call_indirect — the profiled
 * ~1.3M/frame boundary). The addresses of these __thread vars are STABLE per thread (fixed TLS offset), so a
 * JITted method fetches them ONCE in its prologue and caches them in locals; each dispatch then re-loads the
 * CURRENT bitmap pointer + cap THROUGH the cached address, so a realloc-on-grow (wj_mark_slot_live) is picked
 * up transparently — the var's value moves, its address doesn't. Per-thread, so no cross-thread race, and no
 * stale-pointer window (we never cache the bitmap pointer itself, only the address of the slot holding it). */
WJ_KEEPALIVE guint8 **
mono_wasm_jit_slot_live_ptr_addr (void)
{
	return &wj_slot_live;
}
WJ_KEEPALIVE int *
mono_wasm_jit_slot_live_cap_addr (void)
{
	return &wj_slot_live_cap;
}

/*
 * A JS WORKER OUTLIVES THE PTHREADS IT HOSTS, and everything this file calls "per-thread" about the function
 * table is really per-WORKER. When a pthread exits, emscripten returns its worker to the pool
 * (returnWorkerToPool) and frees the pthread's block -- struct, TLS and stack -- in
 * __emscripten_thread_free_data; the next pthread_create can hand that same worker, with its wasm instance,
 * its table and its JS realm intact, to a new pthread with a NEW TLS block. A run takes up ~60-80 pthreads
 * on a 16-worker pool (`worker_slots`), so this is routine, not a corner case.
 *
 * Every JIT instance imports the INSTANTIATING pthread's __thread addresses (s.l/c/v/n/d/m/b/i -- the
 * slot-live bitmap, both PICs, the scratch buffer, the current island), and the jiterpreter's guarded
 * interp-entry trampoline bakes &wj_slot_live / &wj_slot_live_cap as constants. After a take-up the new
 * pthread's own state starts empty -- wj_slot_live is __thread -- so anything it ADMITS is re-instantiated
 * correctly. What it can still reach without admitting anything is the old pthread's trampolines and
 * guard-free adapters, installed at interp-entry indices that AOT code calls directly: they run the old
 * instances against FREED TLS, i.e. read and write whatever now occupies it. That is R292's OOB (the first
 * `*s.i` store in a method entered AOT -> trampoline -> JIT, on a ForkJoin worker) and, before the freed
 * block is reused, a silent write into dead memory.
 *
 * Called from JS (jiterpreter-interp-entry.ts) as each pthread is set up on a worker, only when the worker
 * holds such state. Counts it, and returns whether to revert it. The guarded trampoline reads the current
 * pthread's bitmap through a per-worker cell the JS side re-points first, so it stays; guard-free adapters
 * are demoted to it (their premise was the OLD pthread's liveness); e/f slots go back to the placeholder,
 * exactly what the new pthread's empty bitmaps already say they hold. Reverting the trampolines to the
 * generic C entry instead (R293's first version) stranded taken-up threads on the C boundary (R293b).
 */
WJ_KEEPALIVE int
mono_wasm_jit_worker_reuse (int tramps, int adapters, int slots)
{
	/* NO printf HERE: this runs inside emscripten's threadInitTLS, before the new pthread has started, and stdout
	 * may be proxied to the main thread. The counters carry everything the first eight prints did (R293h). */
	mono_wasm_jit_counters [WJC_REUSE_EVENTS]++;
	mono_wasm_jit_counters [WJC_REUSE_TRAMP] += tramps;
	mono_wasm_jit_counters [WJC_REUSE_ADAPTER] += adapters;
	mono_wasm_jit_counters [WJC_REUSE_SLOT] += slots;
	return mono_wasm_jit_reuse_reset;
}

static void wj_vslow_ensure_all (void);   /* mini-wasm-vslow.inc (typed-spindle C1) */
static void wj_vslow_explain (const char *err);   /* mini-wasm-vslow.inc, R459 diagnostic */
static gboolean wj_vslow_repair (const char *err);   /* mini-wasm-vslow.inc, R459 */
static int wj_instantiate_local_once (int e_slot, int f_slot, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload);
static int wj_instantiate_batch_local_once (const int *e_slots, const int *f_slots, int n, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload);

void mono_wasm_jit_rendezvous_drain (void);   /* mini-wasm-publish.inc */

/* MONO_WASM_JIT_NATIVE_CALLI: the GC transition around a native call_indirect this tier emitted itself, as the AOT
 * wrapper's enter/exit icalls do. The stack pointer recorded is THIS helper's frame, which lies below the calling JIT
 * frame's shadow area on the one linear-memory stack, so a collection that scans the thread while it is in native code
 * covers that frame and every caller -- what the wrapper's `&dummy` does from the wrapper's frame. The native code then
 * reuses this frame's memory; scanning it is conservative, so stale words there can only over-retain. The exit derives
 * the thread from TLS: the enter's cookie IS mono_thread_info_current_unchecked () (NULL only when blocking transitions
 * are off, and the exit returns before reading it then), so no value has to be carried across the native call.
 *
 * MONO_WASM_JIT_NATIVE_FAST does here what mono_threads_enter_gc_safe_region_unbalanced_with_info and its exit do when
 * nobody wants the thread suspended: fill the state a collection reads (mono_thread_state_init), then RUNNING ->
 * BLOCKING in one exchange, which fails for every other state, count and flag; those go the general way. The general
 * enter also copies the C stack from its own frame up to this one, for references that only a register holds: a JIT
 * frame pins its own in linear memory, and nothing between it and here holds any. So the copy left from the last
 * general enter is marked empty. */
void
mono_wasm_jit_native_enter (void)
{
	MONO_STACKDATA (stackdata);
	if (G_LIKELY (mono_wasm_jit_native_fast && mono_threads_is_blocking_transition_enabled ())) {
		MonoThreadInfo *info = mono_thread_info_current_unchecked ();
		if (G_LIKELY (info && info->thread_state.raw == STATE_RUNNING)) {
			MonoThreadUnwindState *state = &info->thread_saved_state [SELF_SUSPEND_STATE_INDEX];
			MONO_CONTEXT_SET_IP (&state->ctx, mono_wasm_jit_native_enter);
			MONO_CONTEXT_SET_BP (&state->ctx, &stackdata);
			MONO_CONTEXT_SET_SP (&state->ctx, &stackdata);
			state->unwind_data [MONO_UNWIND_DATA_DOMAIN] = mono_domain_get ();
			state->unwind_data [MONO_UNWIND_DATA_LMF] = mono_get_lmf ();
			state->unwind_data [MONO_UNWIND_DATA_JIT_TLS] = info->jit_data;
			state->gc_stackdata_size = 0;
			state->valid = TRUE;
			if (G_LIKELY (mono_atomic_cas_i32 (&info->thread_state.raw, STATE_BLOCKING, STATE_RUNNING) == STATE_RUNNING))
				return;
		}
	}
	mono_threads_enter_gc_safe_region_unbalanced_internal (&stackdata);
}

void
mono_wasm_jit_native_exit (void)
{
	MonoThreadInfo *info = mono_thread_info_current_unchecked ();
	MONO_STACKDATA (stackdata);
	if (G_LIKELY (mono_wasm_jit_native_fast && info && !info->async_target &&
	    mono_threads_is_blocking_transition_enabled () &&
	    mono_atomic_cas_i32 (&info->thread_state.raw, STATE_RUNNING, STATE_BLOCKING) == STATE_BLOCKING)) {
		info->thread_saved_state [SELF_SUSPEND_STATE_INDEX].valid = FALSE;
		mono_wasm_jit_rendezvous_drain ();
		return;
	}
	mono_threads_exit_gc_safe_region_unbalanced_internal (info, &stackdata);
}

/* R471 (MONO_WASM_JIT_BYTES_CHECK only): who owned the memory a changed block now occupies. R470's s17 c0-1 changed a live
 * lazy bank by zeroing two aligned words 592 bytes apart and nothing else -- a stale writer into memory that used to be
 * someone else's, not a chunk shared by two live owners. Recorded here: every JIT-using pthread's stack and TLS ranges
 * (at its first instantiation; marked dead by a key destructor at its exit -- emscripten frees a pthread's struct, TLS
 * and stack when it exits, and later allocations land there), and a ring of the JIT's own frees (the reclaim, the
 * per-thread array reallocs). WASM_JIT_BYTES_CHANGED is followed by WASM_JIT_BYTES_OWNER for every one that overlaps. */
#include <emscripten/stack.h>
#include <malloc.h>
#define WJ_THR_MAX 1024
typedef struct { guint32 stk_lo, stk_hi, tls_lo, tls_hi, tid, dead_seq; volatile gint32 dead; } WjThrRec;
static WjThrRec wj_thr_tab [WJ_THR_MAX];
static volatile gint32 wj_thr_n;
static pthread_key_t wj_thr_key;
static pthread_once_t wj_thr_once = PTHREAD_ONCE_INIT;
static __thread int wj_thr_idx;   /* 1-based; -1 = the table was full */
#define WJ_FREE_RING 8192
typedef struct { guint32 lo, hi, seq; const char *tag; } WjFreeRec;
static WjFreeRec wj_free_ring [WJ_FREE_RING];
static volatile gint32 wj_free_seq;

static void
wj_thr_dtor (void *v)
{
	int i = (int) (intptr_t) v - 1;
	if (i < 0 || i >= WJ_THR_MAX)
		return;
	wj_thr_tab [i].dead_seq = (guint32) wj_free_seq;
	mono_memory_barrier ();
	wj_thr_tab [i].dead = 1;
}

static void
wj_thr_key_init (void)
{
	pthread_key_create (&wj_thr_key, wj_thr_dtor);
}

static void
wj_thr_note (void)
{
	int i;
	if (G_LIKELY (wj_thr_idx))
		return;
	pthread_once (&wj_thr_once, wj_thr_key_init);
	i = mono_atomic_inc_i32 (&wj_thr_n) - 1;
	if (i >= WJ_THR_MAX) {
		wj_thr_idx = -1;
		return;
	}
	wj_thr_tab [i].stk_lo = (guint32) emscripten_stack_get_end ();
	wj_thr_tab [i].stk_hi = (guint32) emscripten_stack_get_base ();
	wj_thr_tab [i].tls_lo = (guint32) (gsize) __builtin_wasm_tls_base ();
	wj_thr_tab [i].tls_hi = wj_thr_tab [i].tls_lo + (guint32) __builtin_wasm_tls_size ();
	wj_thr_tab [i].tid = (guint32) (gsize) pthread_self ();
	wj_thr_idx = i + 1;
	pthread_setspecific (wj_thr_key, (void *) (intptr_t) (i + 1));
	mono_wasm_jit_counters [WJC_THR_NOTED]++;
	/* R475: a pthread whose stack or TLS overlaps one that never ran its exit destructor. emscripten allocates a
	 * pthread's struct, TLS and stack as ONE block and frees it at exit, so a later pthread landing on a DEAD one's
	 * range is ordinary; landing on a LIVE one's means two running threads share TLS and stack -- which R459's stub
	 * LinkError (done == n while this worker never instantiated stub n-1) and R470's call-frame-shaped corruption
	 * both look like. Records are claimed before they are filled, so a half-written one reads as [0,0) and matches
	 * nothing. */
	{
		WjThrRec *me = &wj_thr_tab [i];
		int j, n = MIN ((int) wj_thr_n, WJ_THR_MAX);
		for (j = 0; j < n; ++j) {
			WjThrRec *o = &wj_thr_tab [j];
			gboolean tls, stk;
			if (j == i || o->dead)
				continue;
			tls = o->tls_lo < me->tls_hi && me->tls_lo < o->tls_hi;
			stk = (o->stk_lo < me->stk_hi && me->stk_lo < o->stk_hi) || (o->tls_lo < me->stk_hi && me->stk_lo < o->tls_hi) ||
			      (o->stk_lo < me->tls_hi && me->tls_lo < o->stk_hi);
			if (!tls && !stk)
				continue;
			if ((mono_wasm_jit_counters [WJC_THR_OVERLAP]++) < 20)
				printf ("WASM_JIT_THREAD_OVERLAP new pthread#%d self=%u tls=[%u,%u) stk=[%u,%u) overlaps LIVE pthread#%d "
					"self=%u tls=[%u,%u) stk=[%u,%u)%s%s\n", i, me->tid, me->tls_lo, me->tls_hi, me->stk_lo,
					me->stk_hi, j, o->tid, o->tls_lo, o->tls_hi, o->stk_lo, o->stk_hi, tls ? " [tls]" : "", stk ? " [stack]" : "");
		}
	}
}

/* R475: this pthread's record index and whether a LIVE other record shares its TLS, for the stub explainer. */
static int
wj_thr_live_overlap (guint32 *tls_out)
{
	int j, n = MIN ((int) wj_thr_n, WJ_THR_MAX), i = wj_thr_idx - 1, hits = 0;
	guint32 tls = (guint32) (gsize) __builtin_wasm_tls_base ();
	if (tls_out)
		*tls_out = tls;
	for (j = 0; j < n; ++j)
		if (j != i && !wj_thr_tab [j].dead && wj_thr_tab [j].tls_lo <= tls && tls < wj_thr_tab [j].tls_hi)
			hits++;
	return hits;
}

/* P (USABLE bytes) is about to be freed, or was the old block of a realloc that moved. */
void mono_wasm_jit_free_note (const void *p, guint32 usable, const char *tag);
void
mono_wasm_jit_free_note (const void *p, guint32 usable, const char *tag)
{
	extern int mono_wasm_jit_bytes_check;
	guint32 s;
	WjFreeRec *r;
	if (!mono_wasm_jit_bytes_check || !p)
		return;
	if (!usable)
		usable = (guint32) malloc_usable_size ((void *) p);
	s = (guint32) mono_atomic_inc_i32 (&wj_free_seq);
	r = &wj_free_ring [s % WJ_FREE_RING];
	r->lo = (guint32) (gsize) p;
	r->hi = r->lo + usable;
	r->seq = s;
	r->tag = tag;
}

guint32 mono_wasm_jit_usable_size (const void *p);
guint32
mono_wasm_jit_usable_size (const void *p)
{
	extern int mono_wasm_jit_bytes_check;
	return (mono_wasm_jit_bytes_check && p) ? (guint32) malloc_usable_size ((void *) p) : 0;
}

/* Every recorded previous owner of [lo, hi): pthread stacks/TLS (live or dead) and freed JIT blocks, newest first. */
static void
wj_owner_report (guint32 lo, guint32 hi)
{
	int n = MIN ((int) wj_thr_n, WJ_THR_MAX), i, shown = 0;
	guint32 s = (guint32) wj_free_seq, k;
	for (i = 0; i < n; ++i) {
		WjThrRec *t = &wj_thr_tab [i];
		if (lo < t->stk_hi && hi > t->stk_lo)
			printf ("WASM_JIT_BYTES_OWNER stack of pthread#%d (tid %u, %s at free-seq %u, now %u): [%u, %u) offset %u below its base\n",
				i, t->tid, t->dead ? "DEAD" : "live", t->dead_seq, s, t->stk_lo, t->stk_hi, t->stk_hi - lo);
		else if (hi <= t->stk_lo && t->stk_lo - hi < (1u << 20))   /* an overflow writes below the end: no guard page */
			printf ("WASM_JIT_BYTES_OWNER %u bytes BELOW the stack end of pthread#%d (tid %u, %s): [%u, %u)\n",
				t->stk_lo - hi, i, t->tid, t->dead ? "DEAD" : "live", t->stk_lo, t->stk_hi);
		if (lo < t->tls_hi && hi > t->tls_lo)
			printf ("WASM_JIT_BYTES_OWNER TLS of pthread#%d (tid %u, %s at free-seq %u, now %u): [%u, %u) offset %u\n",
				i, t->tid, t->dead ? "DEAD" : "live", t->dead_seq, s, t->tls_lo, t->tls_hi, lo - t->tls_lo);
	}
	for (k = 0; k < WJ_FREE_RING && k < s && shown < 8; ++k) {
		WjFreeRec *r = &wj_free_ring [(s - k) % WJ_FREE_RING];
		if (r->tag && lo < r->hi && hi > r->lo) {
			printf ("WASM_JIT_BYTES_OWNER freed %s [%u, %u) at free-seq %u (now %u), block at offset %u\n",
				r->tag, r->lo, r->hi, r->seq, s, lo - r->lo);
			shown++;
		}
	}
}

/* MONO_WASM_JIT_BYTES_CHECK (R462 diagnostic): published module bytes -- registry modules, group modules, lazy banks, C1
 * stubs -- are never rewritten in place; banks and stubs are never freed, and a registry module only once it is retired
 * and every reader has left (wj_reclaim_retired, which forgets it here first, R470). Yet two runs on 2026-10-05 failed V8
 * validation on a worker
 * other than the one that had validated the same buffer (a group module: "memory index exceeds"; a lazy bank: "invalid
 * value type" in its type section), the module-bytes face of R454x's heap corruption. With the knob on, the FIRST
 * instantiation of a buffer records a hash per 64-byte block, and every later one re-hashes and prints each block that
 * changed, its current bytes and the 16 bytes before the buffer (the allocator's chunk header), as WASM_JIT_BYTES_CHANGED.
 * Lock-free: a slot is claimed by CAS on its key and published by its ready word. Never freed (buffers never are).
 * (The knob's int is defined beside B4_HOT's, outside HOST_BROWSER: auto_init parses it in both builds.) */
#define WJ_BYTES_TAB (1 << 17)
typedef struct { const guint8 *volatile key; gint32 len; volatile gint32 ready; guint32 *sums; char kind; } WjBytesEnt;
static WjBytesEnt *wj_bytes_tab;
static volatile gint32 wj_bytes_changed, wj_bytes_full, wj_bytes_forgot, wj_bytes_rekeyed;

static guint32 wj_bytes_block_hash (const guint8 *p, int n);

/* (Re)record e's hashes for the buffer now at its address. ready drops first, so a concurrent verifier skips it. */
static void
wj_bytes_record (WjBytesEnt *e, const guint8 *p, int len, const char *kind)
{
	guint32 nb = (guint32) (len + 63) / 64, i;
	guint32 *sums = g_new (guint32, nb);   /* the old array is leaked: a concurrent verifier may still be reading it */
	e->ready = 0;
	mono_memory_barrier ();
	for (i = 0; i < nb; ++i) {
		int off = (int) i * 64;
		sums [i] = wj_bytes_block_hash (p + off, MIN (64, len - off));
	}
	e->sums = sums;
	e->len = len;
	e->kind = kind [0];
	mono_memory_barrier ();
	e->ready = 1;
}

static guint32
wj_bytes_block_hash (const guint8 *p, int n)
{
	guint32 h = 2166136261u;
	int i;
	for (i = 0; i < n; ++i)
		h = (h ^ p [i]) * 16777619u;
	return h;
}

static void
wj_bytes_check (const void *bytes, int len, const char *kind)
{
	const guint8 *p = (const guint8 *) bytes;
	guint32 h, k, nb, i;
	WjBytesEnt *tab = wj_bytes_tab;
	if (!p || len <= 0)
		return;
	wj_thr_note ();   /* R471 */
	if (!tab) {
		WjBytesEnt *t = g_new0 (WjBytesEnt, WJ_BYTES_TAB);
		if (mono_atomic_cas_ptr ((gpointer *) &wj_bytes_tab, t, NULL) != NULL)
			g_free (t);
		tab = wj_bytes_tab;
	}
	nb = (guint32) (len + 63) / 64;
	h = (guint32) (((gsize) p >> 3) * 2654435761u);
	for (k = 0; k < WJ_BYTES_TAB; ++k) {
		WjBytesEnt *e = &tab [(h + k) & (WJ_BYTES_TAB - 1)];
		const guint8 *key = e->key;
		if (key == p) {
			if (!e->ready)
				return;   /* still being recorded */
			if (e->len != len || e->kind != kind [0]) {
				/* a different buffer at a recycled address (another length or another producer): the old one was
				 * freed, so this is a new first instantiation, not a change (R464's bank report was this shape) */
				mono_atomic_inc_i32 (&wj_bytes_rekeyed);
				wj_bytes_record (e, p, len, kind);
				return;
			}
			mono_memory_barrier ();
			for (i = 0; i < nb; ++i) {
				int off = (int) i * 64, n = MIN (64, len - off), j;
				if (wj_bytes_block_hash (p + off, n) == e->sums [i])
					continue;
				if (mono_atomic_inc_i32 (&wj_bytes_changed) <= 40) {
					GString *hx = g_string_new (NULL);
					for (j = 0; j < n; ++j)
						g_string_append_printf (hx, "%02x", p [off + j]);
					g_string_append (hx, " | before buffer:");
					for (j = -16; j < 0; ++j)
						g_string_append_printf (hx, " %02x", p [j]);
					printf ("WASM_JIT_BYTES_CHANGED kind=%s buf=%p len=%d block=%u off=%d : %s\n", kind, (void *) p, len, i,
						off, hx->str);
					g_string_free (hx, TRUE);
					wj_owner_report ((guint32) (gsize) (p + off), (guint32) (gsize) (p + off + n));   /* R471 */
				}
			}
			return;
		}
		if (key == NULL) {
			if (mono_atomic_cas_ptr ((gpointer *) &e->key, (gpointer) p, NULL) != NULL) {
				--k;   /* lost the slot: look at it again */
				continue;
			}
			wj_bytes_record (e, p, len, kind);
			return;
		}
	}
	mono_atomic_inc_i32 (&wj_bytes_full);
}

void
mono_wasm_jit_bytes_print (void)
{
	extern int mono_wasm_jit_bytes_check;
	printf ("[wasm-jit bytes] check=%d changed=%d forgot=%d rekeyed=%d full=%d -- R462: changed MUST be 0 (a published module, "
		"bank or stub buffer rewritten after its first instantiation); forgot = never-published buffers freed; rekeyed = "
		"recycled addresses re-recorded\n",
		mono_wasm_jit_bytes_check, (int) wj_bytes_changed, (int) wj_bytes_forgot, (int) wj_bytes_rekeyed, (int) wj_bytes_full);
}

/* R462: a buffer that was instantiated and is about to be freed -- a refused registration, a failed group -- was never
 * published, so the detector must stop comparing its address (a later buffer there is another module, not a change). */
void
mono_wasm_jit_bytes_forget (const void *bytes)
{
	WjBytesEnt *tab = wj_bytes_tab;
	guint32 h, k;
	if (!tab || !bytes)
		return;
	h = (guint32) (((gsize) bytes >> 3) * 2654435761u);
	for (k = 0; k < WJ_BYTES_TAB; ++k) {
		WjBytesEnt *e = &tab [(h + k) & (WJ_BYTES_TAB - 1)];
		if (e->key == bytes) {
			e->len = -1;
			mono_memory_barrier ();   /* the next buffer at this address is re-recorded (the rekey path), never compared */
			mono_atomic_inc_i32 (&wj_bytes_forgot);
			return;
		}
		if (e->key == NULL)
			return;
	}
}

/* This pthread's instantiations (single and group modules), read as deltas by the slow-drain line (mini-wasm-publish.inc
 * mono_wasm_jit_rendezvous_drain): [0] count, [1] of them group modules, [2] ms, [3] group members. */
static __thread gint64 wj_inst_acc [4];

static void
wj_slots_installed_note (int e_slot, int f_slot, guint32 payload)
{
	/* Physical installation is not dispatch admission. A freshly compiled module can have unchecked
	 * direct dependencies that are still placeholders on this thread; only mono_wasm_jit_admit marks
	 * e/f live after recursively admitting the complete closure. */
	wj_mark_slot_installed (e_slot);
	wj_mark_slot_installed (f_slot);
	wj_slot_payload_set (e_slot, payload);
	wj_slot_payload_set (f_slot, payload);
}

/* THE CODE UNIT (mini-wasm-codeimage.inc, wjharness/codeunit): a module the page compiled and gave every worker, with thousands
 * of saved bodies in it. A pthread makes one instance of it, since the imports are the pthread's own addresses, and installs a
 * member by asking that instance to put its two functions in the table. What the registry holds as such a member's module bytes
 * is a WjCuToken. */
typedef struct {
	char    magic [4];
	guint32 member;
} WjCuToken;

static guint32 wj_cu_payload;           /* names the unit's instances for the stack walk; its members' own payloads say what a slot holds */
static __thread gint8 wj_cu_here;       /* 1: this pthread has its instance, -1: it cannot have one */
static gint32 wj_cu_instances, wj_cu_failed;

static gboolean
wj_cu_instance (char *errbuf, int errcap)
{
	extern gpointer *mono_wasm_jit_vcall_pic_ptr_addr (void);
	extern gint32 *mono_wasm_jit_vcall_pic_cap_addr (void);
	extern gpointer *mono_wasm_jit_delegate_pic_ptr_addr (void);
	extern gint32 *mono_wasm_jit_delegate_pic_cap_addr (void);
	extern gpointer mono_wasm_jit_scratch (void);
	extern gpointer mono_wasm_jit_cur_island_il_state_addr (void);
	int ok;
	if (G_LIKELY (wj_cu_here > 0))
		return TRUE;
	if (wj_cu_here < 0) {
		if (errbuf)
			g_snprintf (errbuf, errcap, "no code unit on this thread");
		return FALSE;
	}
	WJ_JS_BLOCKING_BEGIN (__wj_cookie, __wj_sd, __wj_entered);
	ok = EM_ASM_INT ({
		try {
			var m = globalThis.__monoCodeUnit;
			if (!m) throw new Error ("this worker was not given the code unit");
			if (!Module.__wjHelperImports) {   /* as wj_instantiate_local_once makes it */
				Module.__wjSlotFn = new Map ();
				Module.__wjSlotChanged = 0;
				Module.__wjHelperImports = new Proxy ({}, { get: function (t, k) {
					if (typeof k !== "string" || !/^[0-9]+$/.test (k)) return undefined;
					return wasmTable.get (Number (k));
				} });
			}
			var inst = new WebAssembly.Instance (m, { m: { h: wasmMemory }, f: { f: wasmTable }, x: { e: wasmExports["__cpp_exception"] },
				s: { p: wasmExports["__stack_pointer"], l: $3, c: $4, v: $5, n: $6, d: $7, m: $8, b: $9, i: $10,
					g: Module._mono_wasm_jit_worker_action_addr () }, h: Module.__wjHelperImports });
			if (!Module.__wjsw)
				Module.__wjsw = ({ inst: new WeakMap (), main: null, cls: new Map () });
			Module.__wjsw.inst.set (inst, $2 | 0);
			Module.__wjUnit = inst.exports.i;
			return 1;
		} catch (e) {
			var eb = $0 < 0 ? $0 + 4294967296 : $0;
			if (eb) stringToUTF8 ("" + e, eb, $1);
			return 0;
		}
	}, (int) (intptr_t) errbuf, errcap, (int) wj_cu_payload,
	   (int) (intptr_t) &wj_slot_live, (int) (intptr_t) &wj_slot_live_cap,
	   (int) (intptr_t) mono_wasm_jit_vcall_pic_ptr_addr (), (int) (intptr_t) mono_wasm_jit_vcall_pic_cap_addr (),
	   (int) (intptr_t) mono_wasm_jit_delegate_pic_ptr_addr (), (int) (intptr_t) mono_wasm_jit_delegate_pic_cap_addr (),
	   (int) (intptr_t) mono_wasm_jit_scratch (), (int) (intptr_t) mono_wasm_jit_cur_island_il_state_addr ());
	WJ_JS_BLOCKING_END (__wj_cookie, __wj_sd, __wj_entered);
	wj_cu_here = ok ? 1 : -1;
	mono_atomic_inc_i32 (ok ? &wj_cu_instances : &wj_cu_failed);
	if (!ok)
		printf ("[wasm-jit code-image] thread 0x%x has no code unit: %s\n", (unsigned) (gsize) mono_native_thread_id_get (), errbuf ? errbuf : "?");
	return ok;
}

/* wj_instantiate_local_once for a member of the unit. */
static int
wj_cu_install_local (int e_slot, int f_slot, const WjCuToken *t, char *errbuf, int errcap, double *out_ms, guint32 payload)
{
	if (out_ms)
		*out_ms = 0;
	wj_thr_note ();
	wj_vslow_ensure_all ();
	if (f_slot > 0)
		wj_lazy_ensure_bank_of_slot (f_slot);
	if (!wj_cu_instance (errbuf, errcap))
		return 0;
	if (e_slot <= 0 || f_slot <= 0)
		return 1;
	EM_ASM ({
		var oldf = Module.__wjAliasRepoint ? wasmTable.get ($2) : null;
		Module.__wjUnit ($0, $1, $2);
		var f = wasmTable.get ($2);
		Module.__wjSlotFn.set ($1, wasmTable.get ($1));
		Module.__wjSlotFn.set ($2, f);
		if (oldf) Module.__wjAliasRepoint ($2, oldf, f);
	}, (int) t->member, e_slot, f_slot);
	wj_slots_installed_note (e_slot, f_slot, payload);
	return 1;
}

/* R459: one retry after re-installing a stub a LinkError named (wj_vslow_repair); a failed instantiation installed nothing. */
int
mono_wasm_jit_instantiate_local (int e_slot, int f_slot, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload)
{
	double t0;
	int ok;
	if (len == (int) sizeof (WjCuToken) && !memcmp (bytes, "WJCT", 4))
		return wj_cu_install_local (e_slot, f_slot, (const WjCuToken *) bytes, errbuf, errcap, out_ms, payload);
	t0 = emscripten_get_now ();
	ok = wj_instantiate_local_once (e_slot, f_slot, bytes, len, errbuf, errcap, out_ms, payload);
	if (!ok && errbuf && wj_vslow_repair (errbuf))
		ok = wj_instantiate_local_once (e_slot, f_slot, bytes, len, errbuf, errcap, out_ms, payload);
	wj_inst_acc [0]++;
	wj_inst_acc [2] += (gint64) (emscripten_get_now () - t0);
	return ok;
}

int
mono_wasm_jit_instantiate_batch_local (const int *e_slots, const int *f_slots, int n, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload)
{
	gint64 t0 = mono_msec_ticks ();
	int ok = wj_instantiate_batch_local_once (e_slots, f_slots, n, bytes, len, errbuf, errcap, out_ms, payload);
	if (!ok && errbuf && wj_vslow_repair (errbuf))
		ok = wj_instantiate_batch_local_once (e_slots, f_slots, n, bytes, len, errbuf, errcap, out_ms, payload);
	wj_inst_acc [0]++;
	wj_inst_acc [1]++;
	wj_inst_acc [2] += mono_msec_ticks () - t0;
	wj_inst_acc [3] += n;
	{
		/* M73: consolidated runs show 0.6-1.1 s GC stop-the-world stalls, a worker answering the suspend "at blocking" after
		 * ~750 ms; a group module compiled + instantiated synchronously is a candidate. Ungated, rare: slow ones only. */
		gint64 dt = mono_msec_ticks () - t0;
		if (dt >= 150) {
			static gint32 nslow;
			if (mono_atomic_inc_i32 (&nslow) <= 64)
				printf ("[wasm-jit slowinst] group module of %d members, %d bytes: %lld ms on thread 0x%x (ok %d)\n",
					n, len, (long long) dt, (unsigned) (gsize) mono_native_thread_id_get (), ok);
		}
	}
	return ok;
}

/* Instantiate a cached JITted module into the CURRENT thread's wasm function table. The table is
 * per-thread for dynamically-added entries, so each thread must do this once (lazily, on its first
 * invoke of the method — interp.c MINT_CALL) before call_indirect-ing the slot. Returns 1 on success,
 * 0 on failure (caller then disables the JIT for the method → interpreter fallback). */
static int
wj_instantiate_local_once (int e_slot, int f_slot, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload)
{
	if (G_UNLIKELY (mono_wasm_jit_bytes_check))
		wj_bytes_check (bytes, len, "m");
	wj_thr_note ();   /* R475: once per pthread; records its stack/TLS and checks it against the live ones */
	wj_vslow_ensure_all ();   /* typed-spindle C1 invariant 1: every slow-path stub before any module that may name one */
	int _ok;
	extern gpointer *mono_wasm_jit_vcall_pic_ptr_addr (void);
	extern gint32 *mono_wasm_jit_vcall_pic_cap_addr (void);
	extern gpointer *mono_wasm_jit_delegate_pic_ptr_addr (void);
	extern gint32 *mono_wasm_jit_delegate_pic_cap_addr (void);
	extern gpointer mono_wasm_jit_scratch (void);
	extern gpointer mono_wasm_jit_cur_island_il_state_addr (void);
	if (f_slot > 0)
		wj_lazy_ensure_bank_of_slot (f_slot);   /* Phase 5: a pool slot's bank goes in before its real f, never after */
	/* $2/$4/$6 below are pointers passed as 32-bit ints; a g_malloc buffer above 2GB (MC's heap grows past
	 * it) arrives NEGATIVE in JS, and HEAPU8.slice(negative,..) reads the wrong region -> garbage module
	 * bytes -> a magic-word CompileError. Re-add 2^32 to recover the real unsigned address. (Use a C-valid
	 * ternary, NOT JS >>>, since clang parses the EM_ASM body tokens and >>> is not a C operator.)
	 * out_ms ($6, an 8-byte-aligned double*) receives the WebAssembly.Module+Instance compile time in ms
	 * (Part 2 instantiation timing) — measured on both the success and CompileError paths; 0/NULL skips it. */
	WJ_JS_BLOCKING_BEGIN (__wj_cookie, __wj_sd, __wj_entered);
	_ok = EM_ASM_INT ({
		var p = $2 < 0 ? $2 + 4294967296 : $2;
		var eb = $4 < 0 ? $4 + 4294967296 : $4;
		var op = $6 < 0 ? $6 + 4294967296 : $6;
		var t0 = performance.now ();
		try {
			var b = HEAPU8.slice (p, p + $3);
			/* Resolver for the direct-call helper imports the emitter declares as ("h", "<table index>").
			 * A C function pointer under wasm IS a table index, so wasmTable.get turns the index the emitter
			 * baked into the callable the import needs — no linker --export and no fixed helper registry.
			 * A Proxy rather than enumerating WebAssembly.Module.imports(): instantiation Gets exactly the
			 * names it needs, and the per-worker cache means each helper is wrapped once, not once per module
			 * (there are ~25k JIT'd modules in a session). Non-numeric keys return undefined so that any
			 * incidental property probe cannot hand back a function. */
			if (!Module.__wjHelperImports) {
				/* NO MEMO. It used to cache wasmTable.get per index, per worker, forever, and that is
				 * what broke direct imports.
				 *
				 * The memo was safe while only HELPERS and AOT bodies were imported: those live at table
				 * indices fixed for the life of the process. A METHOD f-slot is not fixed -- it holds the
				 * jiterpreter's placeholder until the callee's module is instantiated ON THIS WORKER --
				 * so a module that imported the slot earlier cached the placeholder, and the entry never
				 * updated. Every later importer of that slot on that worker then failed instantiation
				 * with "imported function does not match the expected type".
				 *
				 * Invalidating at each write was tried first and is NOT enough: this table has other
				 * writers, in TypeScript, that this file cannot see -- addWasmFunctionPointer and the
				 * interp-entry patch/unpatch pair in jiterpreter-interp-entry.ts. MEASURED: with
				 * invalidation at both instantiate sites, direct_import still crashed 4/4, and turning
				 * the memo off (the since-removed MONO_WASM_JIT_IMPORT_CACHE=0) fixed it. A cache whose
				 * correctness depends on every writer in another module remembering to invalidate it is
				 * not a cache worth having.
				 *
				 * And it buys nothing measurable. The lookup happens once per import, per module, per
				 * worker -- at INSTANTIATION, never on a call path. Whole-session order of magnitude:
				 * ~24k modules x ~3 imports (median; max 30) x ~16 workers, about a million
				 * wasmTable.get calls spread over minutes.
				 *
				 * Two rounds of diagnosis blamed dependency cycles for what this was. See R142. */
				Module.__wjSlotFn = new Map ();
				Module.__wjSlotChanged = 0;
				Module.__wjHelperImports = new Proxy ({}, { get: function (t, k) {
					if (typeof k !== "string") return undefined;
					if (!/^[0-9]+$/.test (k)) return undefined;
					var i = Number (k);
					var f = wasmTable.get (i);
					/* DETECTOR, not a guard. Every slot this worker installed is remembered; if the table
					 * no longer holds what we put there, some OTHER writer has been at it, and an import
					 * bound here would silently be the wrong function. That is the one remaining shape of
					 * the direct-import failure that cannot be seen from C, because the other writers of
					 * this table are in TypeScript. Deterministic per run, unlike the 50%-of-boots crash
					 * it is chasing. */
					if (Module.__wjSlotFn && Module.__wjSlotFn.has (i) && Module.__wjSlotFn.get (i) !== f) {
						Module.__wjSlotChanged = (Module.__wjSlotChanged | 0) + 1;
						if (Module.__wjSlotChanged <= 20)
							console.log ("WASM_JIT_IMPORT_SLOT_CHANGED slot=" + i + " n=" + Module.__wjSlotChanged);
					}
					return f;
				} });
			}
			var inst = new WebAssembly.Instance (new WebAssembly.Module (b), { m: { h: wasmMemory }, f: { f: wasmTable }, x: { e: wasmExports && wasmExports["__cpp_exception"] }, s: { p: wasmExports && wasmExports["__stack_pointer"], l: $7, c: $8, v: $9, n: $10, d: $11, m: $12, b: $13, i: $14, g: Module._mono_wasm_jit_worker_action_addr () }, h: Module.__wjHelperImports });
			if (op) HEAPF64[op / 8] = performance.now () - t0;
			/* R516: name this instance's frames for the stack walk (exceptions-wasm-stackwalk.inc): every instantiation of
			 * these bytes, on any worker, carries the same payload id, and that names the module's record. */
			if ($15) {
				if (!Module.__wjsw)
					Module.__wjsw = ({ inst: new WeakMap (), main: null, cls: new Map () });
				Module.__wjsw.inst.set (inst, $15 | 0);
			}
			/* AN F-SLOT ONLY EVER HOLDS A JIT `f` FROM A MODULE THIS EMITTER PRODUCED, and that is a
			 * load-bearing invariant, not an observation: it is what lets a caller bake a functype for
			 * an f-slot call without a runtime kind test (AOT bodies are reached through their own
			 * table indices and their own `at`/`at_ne` types, never through an f-slot), and it is what
			 * makes MONO_WASM_JIT_THREAD_SP's extra parameter safe to add to every f-slot functype at
			 * once. There used to be a second occupant in principle -- wasm_module_interp_thunk framed
			 * a module exporting `t`, a scalar-ABI stand-in that drove an un-JITted callee through the
			 * interpreter, installed by an `e_slot < 0` arm here. It was never wired up: nothing in the
			 * tree ever called the framer, so the arm could not fire and the invariant held by
			 * accident. Both are deleted rather than left as a trap for the next reader to reason
			 * about -- an f-slot whose arity does not match the caller's baked type is the
			 * `function signature mismatch` failure this file has paid for repeatedly. */
			/* R322: slots <= 0 = VALIDATE ONLY -- the module compiled and every import bound, nothing published. */
			if ($0 > 0 && $1 > 0) {
				var oldf = wasmTable.get ($1);
				wasmTable.set ($0, inst.exports.e); /* entry thunk: interp entry */
				wasmTable.set ($1, inst.exports.f); /* scalar method: call_indirect target */
				if (Module.__wjSlotFn) { Module.__wjSlotFn.set ($0, inst.exports.e); Module.__wjSlotFn.set ($1, inst.exports.f); }
				if (Module.__wjAliasRepoint) Module.__wjAliasRepoint ($1, oldf, inst.exports.f);
			}
			return 1;
		} catch (e) {
			if (op) HEAPF64[op / 8] = performance.now () - t0;
			/* NAME THE EXPORTS THE MODULE ACTUALLY HAS. R269 measured ~20 admissions per run failing here
			 * with `Table.set(): Argument 1 is invalid for table: function-typed object must be null ...`,
			 * which is V8 (wasm-js.cc:2547) saying the VALUE was not a function -- i.e. `inst.exports.e`
			 * was `undefined`, not that the index was out of range. The single-method path looks up "e"/"f";
			 * wasm_module_assemble names them "e<i>"/"f<i>" whenever nexport > 1. So the interesting datum
			 * is which names the module really carries, and guessing at it from the C side is exactly the
			 * classifier mistake this tree keeps paying for. Cheap: only on the failure path. */
			var _ex = "";
			try { _ex = " exports=[" + Object.keys (inst && inst.exports || {}).join (",") + "]"; } catch (e2) {}
			/* R459 diagnostic: a LinkError on a helper import -- what THIS worker's table holds at that index */
			try {
				var _hm = /"h" "([0-9]+)"/.exec ("" + e);
				if (_hm) {
					var _hi = Number (_hm[1]);
					var _hf = wasmTable.get (_hi);
					var _vs = Module.__wjVslowFn;
					_ex += " [h " + _hi + ": table " + (_hf ? ("fn name=" + _hf.name + " len=" + _hf.length) : "null") +
						" vslow_here=" + !!(_vs && _vs.has (_hi)) + " same_fn=" + !!(_vs && _vs.get (_hi) === _hf) +
						" slotfn=" + !!(Module.__wjSlotFn && Module.__wjSlotFn.has (_hi)) +
						" aliased=" + !!(Module.__wjAliasOf && Module.__wjAliasOf.has (_hi)) + "]";
				}
			} catch (e3) {}
			if (eb) stringToUTF8 ("" + e + _ex, eb, $5); /* surface the WebAssembly error to the caller */
			return 0;
		}
	}, e_slot, f_slot, (int) (intptr_t) bytes, len, (int) (intptr_t) errbuf, errcap, (int) (intptr_t) out_ms,
	   (int) (intptr_t) &wj_slot_live, (int) (intptr_t) &wj_slot_live_cap,
	   (int) (intptr_t) mono_wasm_jit_vcall_pic_ptr_addr (), (int) (intptr_t) mono_wasm_jit_vcall_pic_cap_addr (),
	   (int) (intptr_t) mono_wasm_jit_delegate_pic_ptr_addr (), (int) (intptr_t) mono_wasm_jit_delegate_pic_cap_addr (),
	   (int) (intptr_t) mono_wasm_jit_scratch (),
	   (int) (intptr_t) mono_wasm_jit_cur_island_il_state_addr (),
	   (int) payload);
	WJ_JS_BLOCKING_END (__wj_cookie, __wj_sd, __wj_entered);
	if (_ok && e_slot > 0 && f_slot > 0) {   /* R322: a validate-only call installed nothing */
		wj_slots_installed_note (e_slot, f_slot, payload);
		WJ_CENSUS_NOTE_INSTANTIATE (*out_ms);
	}
	return _ok;
}

/* Instantiate a BATCHED module and install all 2N of its slots at once.
 *
 * The single-method form above looks up exports "e"/"f"; a batched module exports "e<i>"/"f<i>" for each
 * member, so the slot arrays are walked here. One WebAssembly.Instance backs every member — that is the
 * entire point (V8 only inlines within a module), and it also means a member cannot be instantiated on
 * its own: the registry has to route all members of a batch through this one call.
 *
 * e_slots/f_slots are parallel arrays of length n. Returns 1 on success; on failure nothing is installed
 * and errbuf carries the WebAssembly error. */
int mono_wasm_jit_instantiate_batch_local (const int *e_slots, const int *f_slots, int n, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload);
static int
wj_instantiate_batch_local_once (const int *e_slots, const int *f_slots, int n, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload)
{
	if (G_UNLIKELY (mono_wasm_jit_bytes_check))
		wj_bytes_check (bytes, len, "b");
	wj_thr_note ();   /* R475 */
	wj_vslow_ensure_all ();   /* typed-spindle C1 invariant 1 */
	int _ok, i;
	extern gpointer *mono_wasm_jit_vcall_pic_ptr_addr (void);
	extern gint32 *mono_wasm_jit_vcall_pic_cap_addr (void);
	extern gpointer *mono_wasm_jit_delegate_pic_ptr_addr (void);
	extern gint32 *mono_wasm_jit_delegate_pic_cap_addr (void);
	extern gpointer mono_wasm_jit_scratch (void);
	extern gpointer mono_wasm_jit_cur_island_il_state_addr (void);
	/* Same >2GB pointer caveat as mono_wasm_jit_instantiate_local: a g_malloc buffer above 2GB arrives
	 * negative in JS, so re-add 2^32 before slicing.
	 *
	 * clang tokenises this body as C, so it must stay parseable as such: `var x = ...;` at statement
	 * level is tolerated, but a declaration in a for-initialiser (`for (var k = 0; ...)`) is not, and
	 * neither is `>>>`. Hence the hoisted `var` + while loop below. */
	for (i = 0; i < n; ++i)
		if (f_slots [i] > 0)
			wj_lazy_ensure_bank_of_slot (f_slots [i]);   /* Phase 5: as in instantiate_local */
	WJ_JS_BLOCKING_BEGIN (__wj_cookie, __wj_sd, __wj_entered);
	EM_ASM ({ Module.__wjswPending = $0; }, (int) payload);   /* R516: the payload, past the EM_ASM below's argument limit */
	_ok = EM_ASM_INT ({
		var es = $0 < 0 ? $0 + 4294967296 : $0;
		var fs = $1 < 0 ? $1 + 4294967296 : $1;
		var p  = $3 < 0 ? $3 + 4294967296 : $3;
		var eb = $5 < 0 ? $5 + 4294967296 : $5;
		var op = $7 < 0 ? $7 + 4294967296 : $7;
		var t0 = performance.now ();
		try {
			var b = HEAPU8.slice (p, p + $4);
			/* A BATCHED module declares helper imports too -- every module goes through the same framer.
			 * The resolver therefore has to exist HERE as well.
			 *
			 * It used to say `Module.__wjHelperImports || {}` under a comment claiming batched members are
			 * emitted with helper imports off, which stopped being true when the batch framer gained them.
			 * The Proxy is created lazily in mono_wasm_jit_instantiate_local, so on any worker that
			 * instantiated a BATCHED module before it ever instantiated a standalone one, `{}` was supplied
			 * and every `h.<index>` import was missing — a LinkError, i.e. the member silently falls back to
			 * the interpreter and shows up only as a lower `registered` count. That is the exact failure
			 * shape that is indistinguishable from a performance result.
			 *
			 * Same lazy creation, same per-worker cache, so ordering no longer matters. */
			if (!Module.__wjHelperImports) {
				/* NO MEMO. It used to cache wasmTable.get per index, per worker, forever, and that is
				 * what broke direct imports.
				 *
				 * The memo was safe while only HELPERS and AOT bodies were imported: those live at table
				 * indices fixed for the life of the process. A METHOD f-slot is not fixed -- it holds the
				 * jiterpreter's placeholder until the callee's module is instantiated ON THIS WORKER --
				 * so a module that imported the slot earlier cached the placeholder, and the entry never
				 * updated. Every later importer of that slot on that worker then failed instantiation
				 * with "imported function does not match the expected type".
				 *
				 * Invalidating at each write was tried first and is NOT enough: this table has other
				 * writers, in TypeScript, that this file cannot see -- addWasmFunctionPointer and the
				 * interp-entry patch/unpatch pair in jiterpreter-interp-entry.ts. MEASURED: with
				 * invalidation at both instantiate sites, direct_import still crashed 4/4, and turning
				 * the memo off (the since-removed MONO_WASM_JIT_IMPORT_CACHE=0) fixed it. A cache whose
				 * correctness depends on every writer in another module remembering to invalidate it is
				 * not a cache worth having.
				 *
				 * And it buys nothing measurable. The lookup happens once per import, per module, per
				 * worker -- at INSTANTIATION, never on a call path. Whole-session order of magnitude:
				 * ~24k modules x ~3 imports (median; max 30) x ~16 workers, about a million
				 * wasmTable.get calls spread over minutes.
				 *
				 * Two rounds of diagnosis blamed dependency cycles for what this was. See R142. */
				Module.__wjSlotFn = new Map ();
				Module.__wjSlotChanged = 0;
				Module.__wjHelperImports = new Proxy ({}, { get: function (t, k) {
					if (typeof k !== "string") return undefined;
					if (!/^[0-9]+$/.test (k)) return undefined;
					var i = Number (k);
					var f = wasmTable.get (i);
					/* DETECTOR, not a guard. Every slot this worker installed is remembered; if the table
					 * no longer holds what we put there, some OTHER writer has been at it, and an import
					 * bound here would silently be the wrong function. That is the one remaining shape of
					 * the direct-import failure that cannot be seen from C, because the other writers of
					 * this table are in TypeScript. Deterministic per run, unlike the 50%-of-boots crash
					 * it is chasing. */
					if (Module.__wjSlotFn && Module.__wjSlotFn.has (i) && Module.__wjSlotFn.get (i) !== f) {
						Module.__wjSlotChanged = (Module.__wjSlotChanged | 0) + 1;
						if (Module.__wjSlotChanged <= 20)
							console.log ("WASM_JIT_IMPORT_SLOT_CHANGED slot=" + i + " n=" + Module.__wjSlotChanged);
					}
					return f;
				} });
			}
			var inst = new WebAssembly.Instance (new WebAssembly.Module (b), { m: { h: wasmMemory }, f: { f: wasmTable }, x: { e: wasmExports && wasmExports["__cpp_exception"] }, s: { p: wasmExports && wasmExports["__stack_pointer"], l: $8, c: $9, v: $10, n: $11, d: $12, m: $13, b: $14, i: $15, g: Module._mono_wasm_jit_worker_action_addr () }, h: Module.__wjHelperImports });
			if (op) HEAPF64[op / 8] = performance.now () - t0;
			/* R516: name this instance's frames for the stack walk (exceptions-wasm-stackwalk.inc): every instantiation of
			 * these bytes, on any worker, carries the same payload id, and that names the module's record. */
			if (Module.__wjswPending) {   /* set just before this call: this EM_ASM is at emscripten's 16-argument limit */
				if (!Module.__wjsw)
					Module.__wjsw = ({ inst: new WeakMap (), main: null, cls: new Map () });
				Module.__wjsw.inst.set (inst, Module.__wjswPending | 0);
				Module.__wjswPending = 0;
			}
			/* TWO PASSES, and `es / 4` rather than `es >> 2`. Both are the same bug seen twice.
			 *
			 * `>>` is ToInt32 in JS, so a pointer at or above 2^31 -- which g_malloc hands out routinely
			 * once the heap passes 2 GB, and this workload sits at ~2.9 GB in-game -- becomes NEGATIVE,
			 * HEAP32[negative] reads `undefined`, and wasmTable.set(undefined) throws
			 * "Argument 0 must be convertible to a valid number". That is exactly the 341 REBATCH_FAIL +
			 * 38 ADMIT_FAIL measured in one in-world run (coloc-r1.log): they start ~2 minutes in, when
			 * the heap crosses 2 GB, and never stop, while the admission failures start at boot. The
			 * `$0 < 0 ? $0 + 4294967296` normalisation above already exists precisely because pointers
			 * here exceed 2 GB -- and then the shift threw the correction away. Division is exact for a
			 * 4-aligned pointer and, unlike `>>>`, still tokenises as C (see the note above: clang parses
			 * this body as C, so `>>>` and a for-initialiser declaration are both out).
			 *
			 * The single-method path never had this bug because it passes its two slots as SCALARS
			 * ($0/$1) and never indexes HEAP32.
			 *
			 * And the loop is split because the old one installed member-by-member: a throw at member k
			 * left 0..k-1 installed and k..n-1 not, while mono_wasm_jit_rebatch's caller asserts in a
			 * comment that "instantiate_batch_local installs nothing on failure". Resolve every export
			 * and every slot index -- including addressability, since wasmTable.set throws RangeError out
			 * of range -- BEFORE touching the table, so pass 2 cannot fail and the comment is true. */
			var k = 0;
			var ef = null;
			var ff = null;
			var eslot = new Array ($2);
			var fslot = new Array ($2);
			var efn = new Array ($2);
			var ffn = new Array ($2);
			while (k < $2) {
				ef = inst.exports["e" + k];
				ff = inst.exports["f" + k];
				if (!ef || !ff) throw new Error ("batched module missing export e" + k);
				eslot[k] = HEAP32[es / 4 + k];
				fslot[k] = HEAP32[fs / 4 + k];
				if (!(eslot[k] > 0) || !(fslot[k] > 0))
					throw new Error ("batched module bad slot for member " + k + ": e=" + eslot[k] + " f=" + fslot[k]);
				/* Addressability probe. wasmTable.get raises the same RangeError wasmTable.set would, so an
				 * out-of-range index fails HERE, in the pass that installs nothing. Asked of the table
				 * rather than compared against a cached .length because this table is SHARED and another
				 * worker can grow it under us. */
				wasmTable.get (eslot[k]);
				wasmTable.get (fslot[k]);
				efn[k] = ef;
				ffn[k] = ff;
				k = k + 1;
			}
			k = 0;
			var oldf = null;
			while (k < $2) {
				oldf = wasmTable.get (fslot[k]);
				wasmTable.set (eslot[k], efn[k]);
				wasmTable.set (fslot[k], ffn[k]);
				if (Module.__wjSlotFn) { Module.__wjSlotFn.set (eslot[k], efn[k]); Module.__wjSlotFn.set (fslot[k], ffn[k]); }
				if (Module.__wjAliasRepoint) Module.__wjAliasRepoint (fslot[k], oldf, ffn[k]);
				k = k + 1;
			}
			return 1;
		} catch (e) {
			if (op) HEAPF64[op / 8] = performance.now () - t0;
			var _ex = "";
			/* R459 diagnostic: as instantiate_local's */
			try {
				var _hm = /"h" "([0-9]+)"/.exec ("" + e);
				if (_hm) {
					var _hi = Number (_hm[1]);
					var _hf = wasmTable.get (_hi);
					var _vs = Module.__wjVslowFn;
					_ex = " [h " + _hi + ": table " + (_hf ? ("fn name=" + _hf.name + " len=" + _hf.length) : "null") +
						" vslow_here=" + !!(_vs && _vs.has (_hi)) + " same_fn=" + !!(_vs && _vs.get (_hi) === _hf) +
						" slotfn=" + !!(Module.__wjSlotFn && Module.__wjSlotFn.has (_hi)) +
						" aliased=" + !!(Module.__wjAliasOf && Module.__wjAliasOf.has (_hi)) + "]";
				}
			} catch (e3) {}
			if (eb) stringToUTF8 ("" + e + _ex, eb, $6);
			return 0;
		}
	}, (int) (intptr_t) e_slots, (int) (intptr_t) f_slots, n, (int) (intptr_t) bytes, len, (int) (intptr_t) errbuf, errcap, (int) (intptr_t) out_ms,
	   (int) (intptr_t) &wj_slot_live, (int) (intptr_t) &wj_slot_live_cap,
	   (int) (intptr_t) mono_wasm_jit_vcall_pic_ptr_addr (), (int) (intptr_t) mono_wasm_jit_vcall_pic_cap_addr (),
	   (int) (intptr_t) mono_wasm_jit_delegate_pic_ptr_addr (), (int) (intptr_t) mono_wasm_jit_delegate_pic_cap_addr (),
	   (int) (intptr_t) mono_wasm_jit_scratch (),
	   (int) (intptr_t) mono_wasm_jit_cur_island_il_state_addr ());
	WJ_JS_BLOCKING_END (__wj_cookie, __wj_sd, __wj_entered);
	if (_ok) {
		for (i = 0; i < n; i++) {
			wj_mark_slot_installed (e_slots [i]);
			wj_mark_slot_installed (f_slots [i]);
			wj_slot_payload_set (e_slots [i], payload);
			wj_slot_payload_set (f_slots [i], payload);
		}
		/* H5: a hooked member's slots now hold the group's copy of its OLD body. Restub them, after the records above
		 * so the restub's own (stub at f, e not installed) are the ones that stand. */
		wj_hook_restub_slots (f_slots, n);
		/* One MODULE, n methods — count it as one instantiation, because the WebAssembly.Instance and
		 * its export JSFunctions (the JSDispatchTable entries the renderer dies allocating) are what a
		 * batch amortizes. Counting n here would hide exactly the win batching is supposed to deliver. */
		WJ_CENSUS_NOTE_INSTANTIATE (*out_ms);
	}
	return _ok;
}

/* Global registry of every JITted method's {slots, cached bytes}. Because the wasm function table is
 * per-thread for dynamic entries, AND JITted methods call each other directly via f-slot call_indirect,
 * every thread that runs any JITted code must have ALL JITted methods instantiated in its own table — not
 * just the ones it can reach. That used to be done by an eager per-thread sweep, mono_wasm_jit_sync_thread;
 * THAT FUNCTION HAD NO CALLERS and is deleted. The job is entirely mono_wasm_jit_admit's: before a worker
 * may enter a method, admission walks its direct-call closure and instantiates each member here. Callees
 * are always registered before callers (the direct-call lowering bails if the callee isn't JITted yet),
 * so walking the closure at admission guarantees a method's f-slot callees are
 * present.
 *
 * CHUNKED + pointer-stable so it never overflows (a big app JITs well past any fixed cap): a FIXED top-level
 * array of chunk pointers (the array itself never moves, so a lock-free reader can't observe a torn base),
 * with chunks g_malloc0'd on demand and never moved/freed. A reader indexing wj_reg_at(i) for i < wj_reg_n
 * always sees a published chunk + a fully written entry: the writer publishes the chunk pointer (barrier)
 * and the entry (barrier) BEFORE bumping wj_reg_n; readers acquire wj_reg_n before dereferencing anything
 * it indexes. (The two readers this used to name, sync_thread and instantiate_fslot, were both dead and
 * are gone; admission is the surviving one.) Appends serialized under the loader lock. */
/* Shared by every member of one batched module (island batching). A batched module exports e<i>/f<i>
 * rather than e/f, and instantiating it installs ALL its members' slots at once — so a member cannot be
 * brought up on its own. Every member's registry entry points here, and whichever member a worker
 * admits first instantiates the whole batch; the others then find their slots already installed (the
 * wj_slot_is_installed guard in mono_wasm_jit_admit) and skip it. Without this a shared blob would
 * build N instances of the same module per worker. */
typedef struct {
	int n;
	int *e;          /* n entry-thunk slots, member order */
	int *f;          /* n method slots */
	int *desc;       /* registry descriptor ids; lets admission mark every sibling generation live */
	void *bytes;     /* the one module; owned here, shared by all members */
	int len;
	guint32 generation;
	gint32 *guard;   /* plan2x S1: set to 1 when this generation is superseded or rolled back; NULL = unguarded */
	guint32 payload; /* W1 C0: the id of `bytes`, immutable; what a member's install test compares against */
	gint64 framed_ms;   /* when this generation was bound (MONO_WASM_JIT_REFRAME_MS) */
	gint64 req_ms;      /* when a behaviour-preserving required re-emission first deferred this generation's re-frame
	                     * (MONO_WASM_JIT_REFRAME_REQ_MS); 0 = none */
	int reframe_due;    /* a member's re-emission was deferred to this group's next re-frame (the re-emission drainer's) */
	guint8 unit;        /* MONO_WASM_JIT_T1_UNIT: a tier-1 unit (or a pure re-frame of one), PROVISIONAL: a B4 / CONSOL
	                     * plan that takes one member absorbs the whole unit into its edge group (mini-wasm-batching.inc) */
} WjBatchDesc;

/* An immutable dependency set: the f-slots a body reaches by call_indirect, with the functype hash
 * admission checks against and the callee for diagnostics. Allocated once, never mutated, published by a
 * single pointer store. */
typedef struct {
	int n;
	int *slot;
	guint32 *sig;
	MonoMethod **method;
} WjDepSet;

/* Build one from caller-owned arrays. NULL when there are no deps, so a NULL depset means "no
 * dependencies" and every reader can treat the two identically. */
static WjDepSet *
wj_depset_new (const int *slots, const guint32 *sigs, MonoMethod *const *methods, int n)
{
	WjDepSet *d;
	if (n <= 0)
		return NULL;
	d = g_new0 (WjDepSet, 1);
	d->n = n;
	d->slot = g_new (int, n);
	d->sig = g_new (guint32, n);
	d->method = g_new0 (MonoMethod *, n);
	memcpy (d->slot, slots, sizeof (int) * (gsize) n);
	if (sigs) memcpy (d->sig, sigs, sizeof (guint32) * (gsize) n);
	if (methods) memcpy (d->method, methods, sizeof (MonoMethod *) * (gsize) n);
	return d;
}

/*
 * RECLAIMING SUPERSEDED REGISTRY PAYLOADS.
 *
 * This file's standing rule is "publish before you free, and prefer leaking to freeing": bytes, depsets
 * and batch descriptors are read LOCK-FREE by other workers and nothing recalls a published pointer. That
 * rule is right and is kept -- what is added here is the one thing that makes freeing possible at all,
 * which is knowing when every reader that could be holding the OLD pointer has finished.
 *
 * WHY IT BECAME NECESSARY. Leaking is bounded only while re-publication is rare. Once an IKVM body swap
 * republishes a live descriptor -- ~574 per run, plus re-emission -- each superseded generation strands a
 * module blob, a depset and (on a re-frame) a batch descriptor, and the wasm heap is 4 GiB with the
 * browser already sitting near 2.9 GB.
 *
 * THE SCHEME, and it is the whole of it: a reader brackets the window in which it may hold a registry
 * pointer; a publisher swaps the pointer, then retires the old one; a retired payload is freed once the
 * reader count is observed at zero. That observation is sufficient, and the argument is short -- a reader
 * that entered BEFORE the retire is counted, so zero means all of them have left; a reader that entered
 * AFTER it cannot have acquired the old pointer, because the swap already happened.
 *
 * THREE THINGS THE FIRST VERSION GOT WRONG, all of the same shape -- the bracket did not cover the readers.
 *
 *   1. It wrapped mono_wasm_jit_admit and nothing else, while re->depset is acquired and held across a
 *      full wj_assemble and a JS module compile by mono_wasm_jit_colocate_deps_now, walked for ARBITRARY
 *      other descriptors by wj_asm_reaches, read by mono_wasm_jit_rendezvous's group expansion, and read
 *      by the dep-graph dumps on the main thread. None of those was bracketed, and no retire site is
 *      itself a reader -- so the usual case was "retire, observe zero, free immediately", i.e. no grace
 *      period at all. Every such site is bracketed below; adding a new reader means adding a bracket.
 *   2. It counted PER RECURSION. The admission DFS re-enters through mono_wasm_jit_admit at every
 *      dependency edge, so a contended atomic and two full fences were paid per node of every closure
 *      walk, on twelve workers sharing one line, on the dispatch path. The depth counter is __thread and
 *      only the outermost entry touches the shared word.
 *   3. It reclaimed from the reader's EXIT, unconditionally -- a global spinlock on the dispatch path.
 *      The exit now reads one plain word and does nothing at all in the steady state, because retires
 *      happen during compilation and dispatch is not compiling.
 *
 * WHAT IS STILL TRUE: one worker parked inside the bracket (a JS module compile, a GC-safe region) holds the
 * count non-zero and defers reclamation of everything. That is a burst, not a leak,
 * but it is unbounded in principle -- so the depth and its high-water mark are COUNTED. A guard whose
 * bound is asserted rather than read is not a bound.
 */
typedef enum {
	WJ_RETIRED_BYTES,
	WJ_RETIRED_DEPSET,
	WJ_RETIRED_BODY,
	WJ_RETIRED_BATCH
} WjRetiredKind;

typedef struct _WjRetiredPayload WjRetiredPayload;
struct _WjRetiredPayload {
	gpointer ptr;
	WjRetiredKind kind;
	WjRetiredPayload *next;
};

static volatile gint32 wj_reg_readers;        /* threads that may be holding a retireable pointer */
static volatile gint32 wj_retired_lock;
static volatile gint32 wj_retired_pending;    /* plain read on the reader-exit fast path */
static WjRetiredPayload *wj_retired_payloads;
static gint32 wj_retired_depth;               /* under wj_retired_lock */
static __thread int wj_reg_read_depth;

/*
 * THE YIELD IN THIS LOOP DID NOTHING. mono_thread_info_yield() -> mono_threads_platform_yield(), which on
 * wasm is `{ return TRUE; }` (mono-threads-wasm.c:169-172). So what read as "spin politely" was a bare,
 * unbounded, uncounted CAS hammer on one shared word, from every worker that reaches the reader bracket.
 *
 * THREE CHANGES, and only the first is a performance fix:
 *
 * 1. TEST-AND-TEST-AND-SET. The old loop issued a WRITE (cmpxchg) on every attempt, so N spinners
 *    ping-ponged the cache line N ways and each acquisition was slower the more threads wanted it.
 *    Spinning on a plain LOAD keeps the line shared until it actually looks free. This is the standard
 *    fix and it needs no new primitive, which matters here: the obvious ones are all unsafe. Anything
 *    that blocks properly -- mono_thread_info_sleep(ms>0) -- does MONO_ENTER_GC_SAFE, and *leaving* a
 *    GC-safe region is itself one of the rendezvous-drain call sites (mono-threads-coop.c:435), so
 *    sleeping here would re-enter the drain from inside a lock the drain can want.
 *
 * 2. IT IS COUNTED. See WJC_RETIRE_SPIN_MAX. The count is the entire reason to touch this at all: a
 *    hung run can now say whether this lock is where its cores went, and R275's hang could not.
 *
 * 3. IT IS BOUNDED -- as a DIAGNOSTIC, not as an escape. Past the bound it keeps spinning, because there
 *    is nothing safe to do instead and the critical sections here hold no lock, allocate nothing and
 *    reach no safepoint, so a holder always makes progress. Exceeding the bound therefore means an
 *    invariant is broken rather than that the lock is busy, and the counter is how that becomes visible
 *    instead of presenting as a frozen tier.
 */
#define WJ_RETIRED_SPIN_NOISY 10000

static void
wj_retired_enter (void)
{
	gint64 n = 0;
	for (;;) {
		/* Read first; only attempt the write when it looks free. */
		if (mono_atomic_load_i32 (&wj_retired_lock) == 0 &&
		    mono_atomic_cas_i32 (&wj_retired_lock, 1, 0) == 0)
			break;
		++n;
	}
	if (n) {
		mono_wasm_jit_counters [WJC_RETIRE_SPINS] += n;
		if (n > mono_wasm_jit_counters [WJC_RETIRE_SPIN_MAX])
			mono_wasm_jit_counters [WJC_RETIRE_SPIN_MAX] = n;
	}
}

/*
 * Opportunistic acquisition, for a caller that has something better to do than wait. RECLAMATION IS
 * ALWAYS OPTIONAL: if another thread holds this lock it is either retiring (and will reclaim on its way
 * out) or already reclaiming, so failing here loses nothing but a few bytes held a little longer -- and
 * this tree's rule is to prefer leaking to freeing. Keeping the reader-exit path off the spin entirely is
 * worth far more than the reclaim, because that path runs at dispatch rate on every worker.
 */
static gboolean
wj_retired_tryenter (void)
{
	if (mono_atomic_load_i32 (&wj_retired_lock) == 0 &&
	    mono_atomic_cas_i32 (&wj_retired_lock, 1, 0) == 0)
		return TRUE;
	mono_wasm_jit_counters [WJC_RETIRE_TRYLOCK_MISS]++;
	return FALSE;
}

static void
wj_retired_leave (void)
{
	mono_atomic_store_i32 (&wj_retired_lock, 0);
}

static void
wj_depset_free (WjDepSet *d)
{
	if (!d)
		return;
	g_free (d->slot);
	g_free (d->sig);
	g_free (d->method);
	g_free (d);
}

struct _WjBody;   /* file scope, so the prototype below is not a fresh tag with prototype scope */
static void wj_body_free (struct _WjBody *b);   /* mini-wasm-ir.inc; the typedef is not visible yet */

static void
wj_batchdesc_free (WjBatchDesc *bd)
{
	if (!bd)
		return;
	g_free (bd->e);
	g_free (bd->f);
	g_free (bd->desc);
	/* NOT bd->bytes: the module blob is retired separately and deduplicated across the members that
	 * shared it, so freeing it here would be a double free for a group of n > 1. */
	g_free (bd);
}

static void
wj_reclaim_retired (void)
{
	WjRetiredPayload *p, *next;
	int freed = 0;

	if (!wj_retired_pending)
		return;
	{
		extern int mono_wasm_jit_retire_free;
		if (!mono_wasm_jit_retire_free)
			return;   /* MONO_WASM_JIT_RETIRE_FREE=0: keep every retired payload alive (the UAF discriminator) */
	}
	if (mono_atomic_load_i32 (&wj_reg_readers) != 0)
		return;
	/* TRY, do not spin. This is reached from wj_reg_read_leave, i.e. from the exit of every
	 * mono_wasm_jit_admit, on every worker, at dispatch rate -- the last place that should contain an
	 * unbounded busy wait. A miss just defers the free to the next retire or the next reader exit. */
	if (!wj_retired_tryenter ())
		return;
	if (mono_atomic_load_i32 (&wj_reg_readers) != 0) {
		wj_retired_leave ();
		return;
	}
	p = wj_retired_payloads;
	wj_retired_payloads = NULL;
	wj_retired_depth = 0;
	mono_atomic_store_i32 (&wj_retired_pending, 0);
	wj_retired_leave ();
	while (p) {
		next = p->next;
		mono_wasm_jit_free_note (p->ptr, 0, p->kind == WJ_RETIRED_BYTES ? "retired-bytes" : p->kind == WJ_RETIRED_DEPSET ? "retired-depset"
			: p->kind == WJ_RETIRED_BODY ? "retired-body" : "retired-batch");   /* R471 */
		switch (p->kind) {
		case WJ_RETIRED_DEPSET: wj_depset_free ((WjDepSet *) p->ptr); break;
		case WJ_RETIRED_BODY:   wj_body_free ((struct _WjBody *) p->ptr); break;
		case WJ_RETIRED_BATCH:  wj_batchdesc_free ((WjBatchDesc *) p->ptr); break;
		case WJ_RETIRED_BYTES:  mono_wasm_jit_bytes_forget (p->ptr); g_free (p->ptr); break;   /* R470: its address recycles */
		default:                g_free (p->ptr); break;
		}
		g_free (p);
		p = next;
		++freed;
	}
	mono_wasm_jit_counters [WJC_RETIRE_FREED] += freed;
	mono_wasm_jit_counters [WJC_RETIRE_RECLAIMS]++;
}

static void
wj_retire_payload (gpointer ptr, WjRetiredKind kind)
{
	WjRetiredPayload *p;
	if (!ptr)
		return;
	p = g_new (WjRetiredPayload, 1);
	p->ptr = ptr;
	p->kind = kind;
	wj_retired_enter ();
	p->next = wj_retired_payloads;
	wj_retired_payloads = p;
	++wj_retired_depth;
	if (wj_retired_depth > (gint32) mono_wasm_jit_counters [WJC_RETIRE_DEPTH_MAX])
		mono_wasm_jit_counters [WJC_RETIRE_DEPTH_MAX] = wj_retired_depth;
	mono_atomic_store_i32 (&wj_retired_pending, 1);
	wj_retired_leave ();
	mono_wasm_jit_counters [WJC_RETIRED]++;
	/* A retire site is never itself inside the bracket when it can help it, so this usually reclaims on
	 * the spot; when it cannot, the next reader-exit or the next retire will. */
	wj_reclaim_retired ();
}

/* R470: the module-bytes buffers the registry publishes (re->bytes, a group's bd->bytes), so a retire can be checked
 * against publication -- see MONO_WASM_JIT_RETIRE_GUARD. Two writers that each snapshot an entry's bytes and each
 * retire what they displaced (the B4 drainer's batch_bind outside the compile section, a compile's re-registration or
 * rebatch inside it) can retire ONE buffer twice, and the reclaim would free it twice (never caught: R470 read dup=0
 * in every run). Open addressing over pointer keys,
 * tombstones reused by inserts, under wj_retired_lock (a leaf: nothing is taken or allocated inside it). A buffer is
 * added BEFORE the store that makes it reachable, so no writer can retire it first. The ring names a duplicate's first
 * retire. */
#define WJ_LIVE_TAB (1 << 18)
#define WJ_LIVE_DEAD ((gpointer) (gsize) 1)
#define WJ_RETIRE_RING 1024
static gpointer *volatile wj_live_tab;
static struct { gpointer ptr; const char *site; } wj_retire_ring [WJ_RETIRE_RING];
static guint32 wj_retire_ring_n;   /* under wj_retired_lock */

static gpointer *
wj_live_tab_get (void)
{
	gpointer *t = wj_live_tab;
	if (G_LIKELY (t))
		return t;
	t = g_new0 (gpointer, WJ_LIVE_TAB);
	if (mono_atomic_cas_ptr ((gpointer *) &wj_live_tab, t, NULL) != NULL)
		g_free (t);
	return wj_live_tab;
}

/* P is about to be published. Idempotent: a group's bytes are published once per member. */
static void
wj_bytes_live_add (gpointer p)
{
	gpointer *tab, *dead = NULL;
	guint32 h, k;
	if (!mono_wasm_jit_retire_guard || !p)
		return;
	tab = wj_live_tab_get ();
	h = (guint32) (((gsize) p >> 3) * 2654435761u);
	wj_retired_enter ();
	for (k = 0; k < WJ_LIVE_TAB; ++k) {
		gpointer *s = &tab [(h + k) & (WJ_LIVE_TAB - 1)];
		if (*s == p)
			goto out;
		if (*s == WJ_LIVE_DEAD) {
			if (!dead)
				dead = s;
			continue;
		}
		if (!*s) {
			*(dead ? dead : s) = p;
			goto out;
		}
	}
	if (dead)
		*dead = p;
	else
		mono_wasm_jit_counters [WJC_RETIRE_GUARD_FULL]++;
out:
	wj_retired_leave ();
}

/* Retire module bytes the registry no longer publishes. Refused -- leaked and counted -- unless they are published now
 * (MONO_WASM_JIT_RETIRE_GUARD); SITE names the caller for WASM_JIT_RETIRE_DUP. */
static void
wj_retire_bytes (gpointer p, const char *site)
{
	if (!p)
		return;
	if (mono_wasm_jit_retire_guard) {
		gpointer *tab = wj_live_tab_get ();
		const char *first = NULL;
		gboolean live = FALSE;
		guint32 h = (guint32) (((gsize) p >> 3) * 2654435761u), k, i;
		wj_retired_enter ();
		for (k = 0; k < WJ_LIVE_TAB; ++k) {
			gpointer *s = &tab [(h + k) & (WJ_LIVE_TAB - 1)];
			if (*s == p) {
				*s = WJ_LIVE_DEAD;
				live = TRUE;
				break;
			}
			if (!*s)
				break;
		}
		if (live) {
			wj_retire_ring [wj_retire_ring_n % WJ_RETIRE_RING].ptr = p;
			wj_retire_ring [wj_retire_ring_n % WJ_RETIRE_RING].site = site;
			wj_retire_ring_n++;
		} else {
			for (i = 0; i < MIN (wj_retire_ring_n, WJ_RETIRE_RING); ++i)
				if (wj_retire_ring [i].ptr == p)
					first = wj_retire_ring [i].site;
		}
		wj_retired_leave ();
		if (!live) {
			if (++mono_wasm_jit_counters [WJC_RETIRE_DUP] <= 20)
				printf ("WASM_JIT_RETIRE_DUP ptr=%p site=%s first=%s -- refused (not published: retired already, or never)\n",
					p, site, first ? first : "(not among the last 1024 retires)");
			return;
		}
	}
	wj_retire_payload (p, WJ_RETIRED_BYTES);
}

/*
 * THE READER BRACKET. Hold it for as long as a registry pointer -- re->bytes, re->depset, re->body,
 * re->batch, or anything reached through them -- may still be dereferenced. Re-entrant: only the outermost
 * entry touches the shared counter, which matters because the admission DFS nests once per dependency.
 */
static void
wj_reg_read_enter (void)
{
	if (wj_reg_read_depth++ == 0) {
		mono_atomic_inc_i32 (&wj_reg_readers);
		mono_memory_barrier ();   /* announce the reader before acquiring any retireable pointer */
	}
}

static void
wj_reg_read_leave (void)
{
	if (--wj_reg_read_depth == 0) {
		mono_memory_barrier ();
		if (mono_atomic_dec_i32 (&wj_reg_readers) == 0 && wj_retired_pending)
			wj_reclaim_retired ();
	}
}

typedef struct {
	int e, f, len;
	int body_len;       /* original single-method module size; retained across generational rebatches */
	void *bytes;
	MonoMethod *body_method;    /* method whose IR was emitted */
	MonoMethod *logical_method; /* wrapper/method whose InterpMethod publishes this descriptor */
	/* Its InterpMethod, resolved ONCE here rather than looked up during admission.
	 *
	 * mono_wasm_jit_admit used to call mono_interp_get_imethod (logical_method) on whatever worker
	 * happened to admit the descriptor, purely to patch the interp entry. That lookup dereferences the
	 * MonoMethod (jit_mm_for_method, mono_method_signature_internal) and touches the memory manager's
	 * interp_code_hash, and it produced BOTH residual boot faults measured in R151: a worker OOB inside
	 * mono_interp_get_imethod (1 boot in 4), and, once a range guard stopped the wildest pointers,
	 * `mono-internal-hash.c:47 table->table != NULL` (2 boots in 6) -- an interp_code_hash that is not
	 * initialised on that worker.
	 *
	 * Registration already runs on a thread where the method is unambiguously live and its memory manager
	 * is set up, so resolve it there and store the result. Admission then just uses the pointer. */
	gpointer logical_imethod;
	guint32 f_sig_id;
	guint8 no_gc;               /* transitive effect: body reaches no returning GC/safepoint */
	/* Some caller was compiled crediting no_gc (wj_fslot_is_nogc said yes), so it holds references unpinned across
	 * the call. A later generation that is not no-GC must then never be published here: those frames cannot be
	 * fixed afterwards (H3; a hook never gets the credit at all, H4). Set-only, conservatively (a caller whose
	 * compile then failed still sets it). */
	guint8 nogc_credited;
	guint8 batch_incompatible;  /* force-compile cannot reproduce this descriptor's captured body */
	/* This method was in a group that had to be ROLLED BACK, so never co-locate it again.
	 *
	 * Deliberately NOT reusing batch_incompatible, which answers a different question (whether a
	 * force-compile can reproduce a captured body) and is read by the auto-planner.
	 *
	 * This flag is what re-supplies the brake that rollback removes. `re->batch` being permanent was the
	 * only thing making the partition append-only: clearing it hands the method back to the pool, and
	 * since a group is formed at every publish, a method whose group failed is immediately eligible to be
	 * pulled into the next one -- which fails the same way, rolls back, and repeats. Each turn costs a
	 * wj_assemble, a real WebAssembly.Module compile for the group, and a standalone re-instantiation.
	 * MEASURED: unbounded enough to wedge boot outright (bootcheck TIMEOUT with rollback on and the SCC
	 * guard off; PASS with rollback off and the guard on). */
	guint8 colocate_refused;
	/* ONE POINTER, SWAPPED ATOMICALLY -- not four independent fields.
	 *
	 * These were `int *deps; guint32 *dep_sig; MonoMethod **dep_method; int ndeps;`, republished
	 * separately by mono_wasm_jit_batch_bind while other workers walk them without a lock. No ordering of
	 * four independent stores fixes that: a reader's `for (i = 0; i < re->ndeps; ++i)` re-reads BOTH the
	 * count and the array pointer on every iteration, so it can begin on the old array and end on the new
	 * one. Publishing count-down / pointers / count-up (the previous attempt) narrows the window and does
	 * not close it.
	 *
	 * A single pointer to an immutable set closes it: a reader snapshots `re->depset` once and everything
	 * it then reads belongs to one generation. Superseded sets are deliberately NOT freed -- another
	 * worker may still be walking one -- which is the same policy the individual arrays already had. */
	WjDepSet *depset;
	/* R320: seqlock over {batch, bytes, len, depset}. ODD while a writer is replacing them (wj_pub_begin/_end);
	 * admission snapshots all of them inside one even, unchanged window (wj_pub_snapshot) so it can never install
	 * one generation's bytes over another's dependency closure. Each field alone was already published safely; the
	 * PAIR was not. */
	volatile gint32 pub_seq;
	/* The f-slots this module BINDS AT INSTANTIATION -- its method imports. NULL/0 when none, which is
	 * the default and the whole tier until MONO_WASM_JIT_DIRECT_IMPORT is on.
	 *
	 * The distinction from `deps` is "should already be admitted" versus "MUST already be admitted". A
	 * call_indirect resolves through the table whenever it runs, so admitting its target late is merely
	 * slow; an import is resolved once, while this module instantiates, and a late target is a LinkError
	 * or -- worse, because nothing reports it -- a binding to whatever else is in the slot.
	 *
	 * Stored as its own list rather than as flags over `deps`, deliberately. Flags require the two lists
	 * to agree, and "every imported slot is also a recorded dependency" is an invariant this code should
	 * ENFORCE rather than assume: wj_result_add_direct_dep dedupes and caps, the import decision is taken
	 * much later in the assembler, and a slot that fell out of one list but not the other would silently
	 * skip the admission requirement below. That is exactly the class of bug this whole path has already
	 * produced twice. */
	guint32 *dep_sig;
	MonoMethod **dep_method; /* callee behind each dep f-slot (diagnostics only) */
	WjBatchDesc *batch;      /* non-NULL iff this method shares a module with others */
	guint32 generation;      /* zero for standalone; bumped whenever the slots are rebound */
	/* The RELOCATABLE body this module was framed from -- instruction bytes plus relocations, before any
	 * module-dependent index was resolved. Keeping it is what makes co-location cheap: re-framing this
	 * method together with others is then wj_assemble over the stored bodies, a memcpy pass, instead of
	 * mono_wasm_force_compile per member. `bytes` above is the FRAMED result and is what workers
	 * instantiate; this is what it was framed from.
	 *
	 * Costs roughly the module minus its framing (median module 780 wire bytes) plus the relocation array,
	 * retained for the life of the process, against a re-compile that costs the whole mono front end. */
	struct _WjBody *body;
	/* THIS DESCRIPTOR NO LONGER OWNS ITS f-SLOT. Set when a re-registration of the same method takes the
	 * slot over (see the FSLOT_REREGISTER arm). The entry stays in the registry -- nothing is ever freed
	 * here, lock-free readers hold pointers into it -- but it must never be admitted again: instantiating
	 * its module would write the OLD body into slots that now belong to the new descriptor.
	 *
	 * Without this, workers that had already admitted the old descriptor keep wj_desc_state == 2 with a
	 * matching generation forever, because the new generation lives on a DIFFERENT registry entry. They
	 * then dispatch into a slot whose current owner they never installed -- the jiterpreter prefill --
	 * and the emitted call_indirect traps. That is R267 addendum 10's root cause. */
	guint8 orphaned;
	/* W1 C0: the id of `bytes` while the entry is standalone (a batched entry's is batch->payload). Changes only
	 * with `bytes`, inside the same pub_seq window, so a snapshot reads a matching pair. */
	guint32 payload;
	/* PLAN H5. A behaviour-altering swap (a hook) of this method is in force and its new body is not compiled yet: on
	 * every worker the f-slot holds the hook bank's stub, whose bind runs the method in the interpreter, and the e-slot
	 * is not live. Admission installs the stub instead of `bytes` (wj_hook_admit); registering the new body clears it
	 * (a batched member's, when the re-frame that contains it binds). Set under the loader lock, before the generation
	 * that makes workers look. */
	guint8 hooked;
	guint8 body_current;     /* the stored body was compiled from the IL in force: a re-frame may clear `hooked` */
	gint32 hook_bank;        /* lazy bank index + 1, framed over `f` alone; made at the first hook, reused by every one */
	guint32 hook_payload;    /* W1 C0 id of the stub at `f` for the hook in force */
	gint16 body_nparams_p1;  /* R531: the stored body's nparams + 1 (0: never had one); admission reads it after the body is retired */
	guint8 body_tier;        /* the census's registry dump: 0x80 | the stored body's tier | 0x10 for a downgrade recompile */
	guint8 osr;              /* MONO_WASM_JIT_OSR: an OSR body -- its own e/f pair nothing calls by dispatch, no InterpMethod */
} WjRegEntry;

/* MONO_WASM_JIT_OSR: set by the emitter around the registration of an OSR body (mono_wasm_jit_register's new entry) */
static __thread gboolean wj_reg_osr;

/* R531: bodies retired because nothing can frame them again (an orphaned descriptor, a hooked one's stale IL) */
gint32 mono_wasm_jit_bodies_dropped;
gint64 mono_wasm_jit_bodies_dropped_bytes;
static int wj_body_nparams (struct _WjBody *b);
static int wj_body_bytes (struct _WjBody *b);

/* An entry's stored body, read ONCE. Readers outside the compile section (admission, the stats dump's B4 dry run) must
 * not read re->body twice: a re-emission swaps it and a retirement (wj_entry_drop_body) nulls it under them. */
static inline struct _WjBody *
wj_entry_body (WjRegEntry *re)
{
	return re ? (struct _WjBody *) mono_atomic_load_ptr ((volatile gpointer *) &re->body) : NULL;
}

/* A dependency's parameter count, which admission compares with the installed occupant of its slot: from the stored
 * body, or from the entry once the body has been retired. -1: unknown. */
static int
wj_entry_nparams (WjRegEntry *re)
{
	struct _WjBody *b = wj_entry_body (re);
	if (b)
		return wj_body_nparams (b);
	return re ? (int) re->body_nparams_p1 - 1 : -1;
}

/* Retire an entry's relocatable body when nothing can frame it again: an orphaned descriptor (its f-slot has a new
 * owner, so no group, merge or co-location takes it) or a hooked one whose body was compiled from IL no longer in force
 * (every framing path requires body_current, and the mandatory re-emission brings a new body). Retired, not freed: B4
 * and admission read bodies without the compile lock. The parameter count stays on the entry (wj_entry_nparams). */
static void
wj_entry_drop_body (WjRegEntry *re)
{
	struct _WjBody *old = re->body;
	if (!old)
		return;
	re->body = NULL;
	mono_memory_barrier ();
	mono_atomic_inc_i32 (&mono_wasm_jit_bodies_dropped);
	mono_atomic_fetch_add_i64 (&mono_wasm_jit_bodies_dropped_bytes, wj_body_bytes (old));
	wj_retire_payload (old, WJ_RETIRED_BODY);
}

#ifdef HOST_BROWSER
static gboolean wj_hook_restub_local (WjRegEntry *re);   /* mini-wasm-lazy.inc */
#endif

/* R320: writers of an entry's {batch, bytes, len, depset} bracket the stores with these (see WjRegEntry.pub_seq). */
static inline void
wj_pub_begin (WjRegEntry *re)
{
	mono_atomic_inc_i32 (&re->pub_seq);
	mono_memory_barrier ();
}

static inline void
wj_pub_end (WjRegEntry *re)
{
	mono_memory_barrier ();
	mono_atomic_inc_i32 (&re->pub_seq);
}

/* R320: one consistent reading of {batch, bytes, len, depset}, or FALSE if a writer was mid-replacement -- a
 * TRANSIENT condition (it clears when the writer's wj_pub_end lands), so the caller refuses with state 0, never 3. */
static gboolean
wj_pub_snapshot2 (WjRegEntry *re, WjBatchDesc **batch, void **bytes, int *len, WjDepSet **ds, guint32 *payload)
{
	gint32 s1 = mono_atomic_load_i32 (&re->pub_seq);
	if (s1 & 1)
		return FALSE;
	mono_memory_barrier ();
	*batch = re->batch;
	*bytes = re->bytes;
	*len = re->len;
	*ds = re->depset;
	*payload = *batch ? (*batch)->payload : re->payload;   /* W1 C0: the module these bytes are */
	mono_memory_barrier ();
	return mono_atomic_load_i32 (&re->pub_seq) == s1;
}

static gboolean
wj_pub_snapshot (WjRegEntry *re, WjBatchDesc **batch, void **bytes, int *len, WjDepSet **ds)
{
	guint32 payload;
	return wj_pub_snapshot2 (re, batch, bytes, len, ds, &payload);
}
#define WJ_REG_CHUNK   8192
#define WJ_REG_NCHUNKS 1024      /* up to 8M JITted methods; the 4KB top-level pointer array never moves */
static WjRegEntry *wj_reg_chunks [WJ_REG_NCHUNKS];
static volatile int wj_reg_n = 0;
static volatile gint32 wj_batch_generation;
#define WJ_SLOT_CHUNK 8192
#define WJ_SLOT_NCHUNKS 1024
static gint32 *wj_fslot_desc_chunks [WJ_SLOT_NCHUNKS]; /* f-slot -> descriptor id (registry index + 1) */
/* serialize registry appends + per-thread sync; the loader lock is global + always inited at startup */
extern void mono_loader_lock (void);
extern void mono_loader_unlock (void);

/* Entry i of the chunked registry (NULL only if its chunk isn't allocated — never for i < wj_reg_n, since
 * the writer allocates+publishes the chunk before bumping the count). */
static inline WjRegEntry *
wj_reg_at (int i)
{
	WjRegEntry *chunk = wj_reg_chunks [i / WJ_REG_CHUNK];
	return chunk ? &chunk [i % WJ_REG_CHUNK] : NULL;
}

/* MODFREE census (the dump's [wasm-jit modfree] superseded line): modules some pthread's table still reaches though no
 * registry entry or batch names their payload any more, by holding pthread -- how long since it last drained a
 * publication (or never), the main browser thread flagged. Read on the dumping thread. */
static int
wj_u32_cmp (const void *a, const void *b)
{
	guint32 x = *(const guint32 *) a, y = *(const guint32 *) b;
	return x < y ? -1 : x > y;
}
static void
wj_modfree_census_print (void)
{
	guint32 *cur;
	int ncur = 0, cap, i, n = wj_reg_n, sup = 0, pairs = 0;
	GHashTable *per = NULL;
	GHashTableIter it;
	gpointer k, v;
	gint64 now = mono_msec_ticks ();
	if (mono_atomic_load_i32 (&wj_mod_lock_state) != 2)
		return;
	cap = 2 * n + 1;
	cur = g_new (guint32, cap);
	wj_reg_read_enter ();
	for (i = 0; i < n; ++i) {
		WjRegEntry *re = wj_reg_at (i);
		if (!re)
			continue;
		if (re->payload && ncur < cap)
			cur [ncur++] = re->payload;
		if (re->batch && re->batch->payload && ncur < cap)
			cur [ncur++] = re->batch->payload;
	}
	wj_reg_read_leave ();
	qsort (cur, ncur, sizeof (guint32), wj_u32_cmp);
	per = g_hash_table_new (g_direct_hash, g_direct_equal);
	wj_mod_lock_take ();
	g_hash_table_iter_init (&it, wj_mod_hold);
	while (g_hash_table_iter_next (&it, &k, &v)) {
		guint32 p = GPOINTER_TO_UINT (k);
		WjModHold *h = (WjModHold *) v;
		if (bsearch (&p, cur, ncur, sizeof (guint32), wj_u32_cmp))
			continue;
		sup++;
		pairs += h->n;
		for (i = 0; i < MIN (h->n, WJ_MOD_HOLDERS); ++i)
			g_hash_table_insert (per, h->tid [i], GINT_TO_POINTER (GPOINTER_TO_INT (g_hash_table_lookup (per, h->tid [i])) + 1));
	}
	{
		/* copied out under the lock, printed after it: a worker's stdout may be proxied to the page */
		int nthreads = (int) g_hash_table_size (wj_mod_threads), nper = (int) g_hash_table_size (per), nrow = 0;
		WjModThread rows [12];
		int held [12];
		g_hash_table_iter_init (&it, per);
		while (g_hash_table_iter_next (&it, &k, &v) && nrow < 12) {
			WjModThread *t = (WjModThread *) g_hash_table_lookup (wj_mod_threads, k);
			if (t)
				rows [nrow] = *t;
			else
				memset (&rows [nrow], 0, sizeof (WjModThread));
			rows [nrow].tid = k;
			held [nrow++] = GPOINTER_TO_INT (v);
		}
		mono_os_mutex_unlock (&wj_mod_lock);
		g_hash_table_destroy (per);
		g_free (cur);
		printf ("[wasm-jit modfree] superseded but held: %d modules, %d (pthread, instance) pairs, by %d pthreads of %d that installed any\n",
			sup, pairs, nper, nthreads);
		for (i = 0; i < nrow; ++i) {
			WjModThread *t = &rows [i];
			printf ("[wasm-jit modfree]   pthread %p holds %d superseded%s%s: up %.1f s, last drain %s%.1f s ago, last install %.1f s ago\n",
				t->tid, held [i], t->is_main ? " (main browser thread)" : "", t->exited ? " (exited)" : "",
				t->first_ms ? (double) (now - t->first_ms) / 1000.0 : -1.0, !t->last_drain_ms ? "never, " : "",
				t->last_drain_ms ? (double) (now - t->last_drain_ms) / 1000.0 : 0.0,
				t->last_install_ms ? (double) (now - t->last_install_ms) / 1000.0 : -1.0);
		}
	}
}

/* The stored bodies now, for the stats dump's [wasm-jit bodies] line. */
void mono_wasm_jit_bodies_census (gint64 *n, gint64 *bytes);
void
mono_wasm_jit_bodies_census (gint64 *n, gint64 *bytes)
{
	gint64 nb = 0, bb = 0;
	int i, nreg = wj_reg_n;
	wj_reg_read_enter ();
	for (i = 0; i < nreg; ++i) {
		struct _WjBody *rb = wj_entry_body (wj_reg_at (i));
		if (rb) {
			nb++;
			bb += wj_body_bytes (rb);
		}
	}
	wj_reg_read_leave ();
	*n = nb;
	*bytes = bb;
}

/* R358 (MONO_WASM_JIT_T2_UNIT census): the registered wire length of descriptor `desc` (1-based), 0 if none. */
int mono_wasm_jit_desc_body_len (int desc);
int
mono_wasm_jit_desc_body_len (int desc)
{
	int len = 0;
	WjRegEntry *re;
	wj_reg_read_enter ();
	if (desc > 0 && desc <= wj_reg_n && (re = wj_reg_at (desc - 1)))
		len = (int) re->body_len;
	wj_reg_read_leave ();
	return len;
}

/* THE COMPILE'S BODY EPOCH (H3). Taken by wasm_jit_compile_publish BEFORE the compile reads the method's IL; a body
 * swap bumps the epoch in the same jit_mm critical section that installs the new header, so a compile that finds the
 * epoch moved may have read the displaced IL. It is then refused wherever it could reach a caller -- this worker's
 * table, the registry, the InterpMethod, the republication -- and retried; the swap queued its own re-emission. One
 * compile at a time process-wide (wj_compiling), so a thread-local pair is enough; a compile that did not set it
 * (the name-targeted bring-up) is not checked. */
static __thread MonoMethod *wj_snap_method;
static __thread guint32 wj_snap_epoch;

void mono_wasm_jit_snap_begin (MonoMethod *method);
void
mono_wasm_jit_snap_begin (MonoMethod *method)
{
	wj_snap_epoch = mono_body_override_info (method, NULL, NULL);
	wj_snap_method = method;
}

void mono_wasm_jit_snap_end (void);
void
mono_wasm_jit_snap_end (void)
{
	wj_snap_method = NULL;
}

/* The epoch the current compile started at (0 when none is in flight). */
guint32 mono_wasm_jit_snap_epoch (void);
guint32
mono_wasm_jit_snap_epoch (void)
{
	return wj_snap_epoch;
}

/* TRUE when `method` is the method this thread is compiling and its body has been swapped since the compile began. */
static gboolean
wj_snap_stale (MonoMethod *method)
{
	return method && method == wj_snap_method && mono_body_override_info (method, NULL, NULL) != wj_snap_epoch;
}

/* Returns the descriptor id; 0 = refused for good (a slot collision, or a no-GC generation over credited callers);
 * -2 = refused for now (a stale compile, H3): the caller marks the compile retriable. */
int
mono_wasm_jit_register (MonoMethod *method, int e_slot, int f_slot, void *bytes, int len, guint32 f_sig_id, gboolean no_gc, const int *deps, const guint32 *dep_sig, MonoMethod *const *dep_methods, int ndeps, guint32 payload)
{
	int desc_id = 0;
	mono_loader_lock ();
	if (G_UNLIKELY (wj_snap_stale (method))) {
		mono_wasm_jit_counters [WJC_EPOCH_REFUSED_REGISTER]++;
		mono_loader_unlock ();
		return -2;
	}
	{
		int n = wj_reg_n;
		int ci = n / WJ_REG_CHUNK;
		int fci = f_slot > 0 ? f_slot / WJ_SLOT_CHUNK : -1;
		if (fci >= 0 && fci < WJ_SLOT_NCHUNKS && wj_fslot_desc_chunks [fci] &&
			wj_fslot_desc_chunks [fci][f_slot % WJ_SLOT_CHUNK] != 0) {
			/* THE SLOT IS TAKEN. Refusing is right when it is taken by a DIFFERENT method -- that is the
			 * bug this guard was added for, two descriptors owning one table slot, where the second
			 * export written silently steals the first method's callers.
			 *
			 * It is wrong when the owner is the SAME method, which is exactly and only what a RE-EMIT
			 * produces: the same body recompiled with a matured call profile, deliberately pinned to its
			 * own e/f pair. Reusing the pair is the point -- callers have baked that f-slot, and the new
			 * module exports the same method with the same signature, so replacing what the slot holds is
			 * benign (a call in flight lands on either body and both are correct).
			 *
			 * MEASURED (R174): this guard fired 1,327 times in one run and 4,398 in another, on the
			 * re-emit path alone, and was the last link in the chain that made every re-emit publish
			 * nothing -- registration returned 0, so e_slot stayed 0, so the drain reported NO_PUBLISH.
			 *
			 * Same-method registration therefore updates the existing descriptor below. A distinct method is
			 * still a collision and is refused above; it may not steal this logical method's stable pair. */
			int old_desc = wj_fslot_desc_chunks [fci][f_slot % WJ_SLOT_CHUNK];
			WjRegEntry *old_re = (old_desc > 0 && old_desc <= wj_reg_n) ? wj_reg_at (old_desc - 1) : NULL;
			gboolean same_method = old_re && (old_re->body_method == method || old_re->logical_method == method);
			if (!same_method) {
				printf ("WASM_JIT_FSLOT_COLLISION f=%d old_desc=%d new_method=%s — refusing slot reuse\n",
					f_slot, old_desc, method->name ? method->name : "?");
				mono_loader_unlock ();
				return 0;
			}
			/* A new generation registering onto the f-slot this logical method already owns. */
			if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_FSLOT_REREGISTER);

			/* KEEP THE OLD GENERATION when it was no-GC, a caller was compiled crediting that, and this one is not:
			 * publishing it would let a GC move objects those callers' frames hold unpinned (H3). Only a
			 * behaviour-preserving swap can reach here with credited callers -- a hookable method is never credited
			 * (H4) -- so the old body is still a correct one. Permanent for this body, so the caller drops the
			 * request rather than retrying. Both arms below: the batched one would otherwise publish it at re-frame. */
			if (same_method && old_re && old_re->nogc_credited && !no_gc) {
				/* NOT `old_re->no_gc &&` (M77): the batched re-registration arm below forces no_gc to 0 and nothing sets
				 * it back for a grouped member, so once a member had re-registered in its group the old test let every
				 * later GC-capable body through under callers still crediting it -- consolidation's entity-tick faults
				 * (stale unpinned references after a collection inside a "no-GC" callee). nogc_credited is set only while
				 * no_gc held (wj_fslot_is_nogc), so it alone says a caller relies on it. */
				if (!old_re->no_gc) {
					static gint32 nhole;
					if (mono_atomic_inc_i32 (&nhole) <= 16)
						printf ("[wasm-jit nogc] refused a GC-capable body for credited %s (its no_gc already cleared by a grouped re-registration)\n",
							method->name ? method->name : "?");
				}
				mono_wasm_jit_counters [WJC_PRESERVE_NOGC_REFUSED]++;
				mono_loader_unlock ();
				return 0;
			}

			/* REUSE THE DESCRIPTOR. DO NOT MINT A NEW ONE.
			 *
			 * The comment above says replacing what the slot holds is benign, and it is -- but allocating
			 * a FRESH registry entry to do it is not, and that was R267 addendum 10's root cause. The
			 * per-worker admission cache is keyed by DESCRIPTOR ID: `wj_desc_state [d] == 2` with
			 * `wj_desc_generation [d] == re->generation`. Minting a new descriptor leaves every worker
			 * holding a valid-looking admission of the OLD id, whose `re->generation` never moves again
			 * because the new generation lives on a different entry. Those workers dispatch into a slot
			 * whose current owner they never installed -- the jiterpreter prefill -- and trap.
			 *
			 * Updating this entry in place removes the whole problem rather than compensating for it:
			 *   - wj_desc_for_fslot keeps naming this descriptor, so nothing is orphaned;
			 *   - bumping THIS entry's generation is exactly what invalidates every worker's cached
			 *     admission, and the rendezvous already does that proactively;
			 *   - CALLERS NEED NO INVALIDATION AT ALL. They baked the SLOT, and the slot holds a valid
			 *     function of the same signature throughout -- old body or new, both correct. That is why
			 *     a reverse fan-in index is not required here.
			 *
			 * Ownership discipline as everywhere else in this registry: publish the contents, fence, then
			 * publish the word that makes them reachable (the generation). Old bytes/depsets are never
			 * freed -- a worker mid-walk may hold either, and both are self-consistent. */
			if (same_method && old_re && !old_re->batch) {
				void *old_bytes = old_re->bytes;
				WjDepSet *old_depset = old_re->depset;
				WjDepSet *new_depset = wj_depset_new (deps, dep_sig, dep_methods, ndeps);
				wj_bytes_live_add (bytes);   /* R470: published before it is reachable */
				wj_pub_begin (old_re);   /* R320: bytes and depset change as ONE unit for admission */
				old_re->bytes = bytes;
				old_re->payload = payload;
				old_re->len = len;
				old_re->body_len = len;
				old_re->f_sig_id = f_sig_id;
				old_re->no_gc = no_gc ? 1 : 0;
				old_re->depset = new_depset;
				/* H5: the body compiled from the IL in force (H3 refused a stale one above) -- the hook's stub retires
				 * with the generation bump below, and every worker installs these bytes over it. */
				old_re->body_current = 1;
				old_re->hooked = 0;
				wj_pub_end (old_re);
				mono_memory_barrier ();
				old_re->generation = (guint32) mono_atomic_inc_i32 (&wj_batch_generation);
				mono_wasm_jit_counters [WJC_FSLOT_REUSED]++;
				mono_loader_unlock ();
				{
					extern void mono_wasm_jit_repoint_imethod_bytes (gpointer, void *, int);
					mono_wasm_jit_repoint_imethod_bytes (old_re->logical_imethod, bytes, len);
				}
				if (old_bytes != bytes)
					wj_retire_bytes (old_bytes, "reregister");
				if (old_depset != old_re->depset)
					wj_retire_payload (old_depset, WJ_RETIRED_DEPSET);
				return old_desc;
			}
			if (same_method && old_re && old_re->batch) {
				/* A BATCHED MEMBER KEEPS ITS DESCRIPTOR, AND PUBLISHES ALMOST NOTHING HERE.
				 *
				 * The module this entry belongs to is still the GROUP's, and the group still contains the
				 * OLD body: re-framing it is a separate step (mono_wasm_jit_refresh_batch) that runs after
				 * this returns and can fail. So this is the middle of a replacement, and whatever it
				 * writes describes a generation that is not installed anywhere yet.
				 *
				 * THE DEPSET IS THE ONE THAT MATTERS AND IT IS NOT WRITTEN. Admission validates a caller's
				 * closure against it, so publishing generation 2's dependencies over a module that still
				 * contains generation 1 makes admission install the wrong closure while the old body runs
				 * -- a baked call_indirect into an f-slot nothing admitted, i.e. the `function signature
				 * mismatch` class. It would also be pointless on success: mono_wasm_jit_batch_bind
				 * recomputes every member's depset from the ASSEMBLER's own resolution of the module it
				 * installs, which is the only set that describes the code actually running.
				 *
				 * no_gc never goes 0 -> 1 here: it is a transitive property of the new body's direct calls, the
				 * group still holds the old body, and a caller that believes a stale TRUE elides its GC frame.
				 * But FALSE is NOT the safe direction for a callee already credited: a pool slot is admitted
				 * for real only while wj_lazy_dep_needs_real reads no_gc, so clearing it hands the stub (whose
				 * bind collects) to callers compiled crediting it (M91). MONO_WASM_JIT_NOGC_KEEP keeps it when
				 * both bodies are no-GC; a GC-capable new body under a credited one was refused above (M77).
				 *
				 * body_len and f_sig_id are safe to write: the first is diagnostic, and the second is
				 * derived from the MonoMethod's signature, which no body replacement can change. */
				old_re->body_len = len;
				old_re->f_sig_id = f_sig_id;
				{ extern int mono_wasm_jit_nogc_keep;
				  if (old_re->no_gc && no_gc && old_re->nogc_credited) {
					/* the case the old clear got wrong: ungated, so a fault run shows whether it happened at all */
					static gint32 nkeep;
					gint32 k = mono_atomic_inc_i32 (&nkeep);
					if (k <= 16 || (k & (k - 1)) == 0)
						printf ("[wasm-jit nogc] grouped re-registration of credited no-GC %s, pool slot %d: %s (#%d)\n",
							method->name ? method->name : "?", wj_lazy_is_pool_slot (f_slot) ? 1 : 0,
							mono_wasm_jit_nogc_keep ? "kept" : "CLEARED (NOGC_KEEP=0)", (int) k);
				  }
				  old_re->no_gc = (mono_wasm_jit_nogc_keep && old_re->no_gc && no_gc) ? 1 : 0; }
				old_re->body_current = 1;   /* H5: mono_wasm_jit_batch_bind clears `hooked` once a group holds this body */
				mono_memory_barrier ();
				mono_wasm_jit_counters [WJC_FSLOT_REUSED]++;
				mono_loader_unlock ();
				return old_desc;
			}
			/* ORPHAN THE OLD DESCRIPTOR. It keeps its registry entry and its bytes, but it has just lost
			 * the slot, and every worker that admitted it still believes otherwise: wj_desc_state == 2
			 * with a matching wj_desc_generation, because re->generation lives on THIS entry and the new
			 * one is a different entry entirely. Those workers dispatch into a slot whose current owner
			 * they never installed and hit the prefill.
			 *
			 * Bumping the generation is what invalidates the per-worker cache, because the generation
			 * compare is the only signal admit's fast path consults -- and the flag is what stops the
			 * ensuing re-admission from instantiating the old module back over the new owner's slots.
			 * Contents before the pointer/word that publishes them, as everywhere else here. */
			if (old_re && old_desc != (int) (n + 1)) {
				old_re->orphaned = 1;
				{ extern void mono_wasm_jit_img_invalidate (int desc_id);   /* G */
				  mono_wasm_jit_img_invalidate (old_desc); }
				mono_memory_barrier ();
				wj_entry_drop_body (old_re);   /* R531: an orphan is never framed again */
				old_re->generation = (guint32) mono_atomic_inc_i32 (&wj_batch_generation);
				mono_wasm_jit_counters [WJC_FSLOT_ORPHANED]++;
				{ /* B4 leaf copies (R452): a private copy of the old owner must stop standing in for this slot */
				  extern void mono_wasm_jit_b4_copy_invalidate (int fslot);
				  mono_wasm_jit_b4_copy_invalidate (old_re->f); }
			}
		}
		if (ci < WJ_REG_NCHUNKS) {
			WjRegEntry *chunk = wj_reg_chunks [ci];
			if (!chunk) {
				chunk = (WjRegEntry *) g_malloc0 (WJ_REG_CHUNK * sizeof (WjRegEntry));
				mono_memory_barrier ();        /* publish the zeroed chunk before its pointer */
				wj_reg_chunks [ci] = chunk;
			}
			chunk [n % WJ_REG_CHUNK].e = e_slot;
			chunk [n % WJ_REG_CHUNK].f = f_slot;
			wj_bytes_live_add (bytes);   /* R470 */
			chunk [n % WJ_REG_CHUNK].bytes = bytes;
			chunk [n % WJ_REG_CHUNK].payload = payload;
			chunk [n % WJ_REG_CHUNK].body_current = 1;
			chunk [n % WJ_REG_CHUNK].len = len;
			chunk [n % WJ_REG_CHUNK].body_len = len;
			chunk [n % WJ_REG_CHUNK].body_method = method;
			chunk [n % WJ_REG_CHUNK].logical_method = method;
			/* MONO_WASM_JIT_OSR: an OSR body publishes nothing on the InterpMethod, so admission patches no adapter for it */
			chunk [n % WJ_REG_CHUNK].logical_imethod = (method && !wj_reg_osr) ? mono_interp_get_imethod (method) : NULL;
			chunk [n % WJ_REG_CHUNK].osr = wj_reg_osr ? 1 : 0;
			chunk [n % WJ_REG_CHUNK].f_sig_id = f_sig_id;
			chunk [n % WJ_REG_CHUNK].no_gc = no_gc ? 1 : 0;
			/* Phase 5: a re-framed batch is installed on the rebatching thread before its admission, which a pool
			 * slot's callers cannot wait for (invariant 1). */
			chunk [n % WJ_REG_CHUNK].colocate_refused = wj_lazy_is_pool_slot (f_slot) ? 1 : 0;
			chunk [n % WJ_REG_CHUNK].depset = wj_depset_new (deps, dep_sig, dep_methods, ndeps);
			/* The imported slots. Written HERE, inside the critical section, and not by a follow-up call
			 * after registration returns -- the barrier and the wj_reg_n bump below are what make this
			 * entry visible to other workers, and an entry seen with no import list is an entry whose
			 * imports admission does not require. It would then allow the cycle-break, instantiate early,
			 * and bind against whatever the table holds: a LinkError if the type differs, and SILENTLY
			 * THE WRONG FUNCTION if it does not. Intermittent by construction, which is the worst kind. */
			if (f_slot > 0 && f_slot / WJ_SLOT_CHUNK < WJ_SLOT_NCHUNKS) {
				int ci2 = f_slot / WJ_SLOT_CHUNK;
				if (!wj_fslot_desc_chunks [ci2])
					wj_fslot_desc_chunks [ci2] = g_new0 (gint32, WJ_SLOT_CHUNK);
				wj_fslot_desc_chunks [ci2][f_slot % WJ_SLOT_CHUNK] = n + 1;
			}
			mono_memory_barrier ();            /* publish the entry before the count */
			wj_reg_n = n + 1;
			desc_id = n + 1;
		} else {
			/* >8M JITted methods (absurd) — the chunk-pointer array is full. The method is JITted
			 * (im->wasm_jit_* set) but NOT in wj_reg, so admission cannot find its bytes and cannot
			 * install it on another worker. The imethod fallback that used to cover this lived in
			 * mono_wasm_jit_ensure_fslot, WHICH HAD NO CALLERS AND IS DELETED -- so past this point a
			 * direct call to such a method traps on a worker that never installed it. Unreachable in
			 * practice at 8M methods; stated rather than implied. Warn once. */
			static int _warned = 0;
			if (!_warned) { _warned = 1; printf ("WASM_JIT_REG_OVERFLOW: >%d JITted methods; not in wj_reg, so admission cannot install it on another worker\n", WJ_REG_NCHUNKS * WJ_REG_CHUNK); }
		}
	}
	mono_loader_unlock ();
	return desc_id;
}

/* Function-table exhaustion, counted separately from the WJC_* stats because those are gated on
 * MONO_WASM_JIT_STATS and this has to be visible in an ordinary run.
 *
 * mono_jiterp_allocate_table_entry (jiterpreter.c) is a bump allocator over a fixed range with NO free:
 * once it is past last_index it returns 0 forever, and mono_wasm_emit_method's `e_slot > 0 && f_slot > 0`
 * guard then just declines to JIT. So the JIT stops silently rather than failing, which presents as "it
 * got slower" and is the worst way for a performance feature to break. Surface it: mono_wasm_jit_liveness(3).
 *
 * Raise the ceiling with --jiterpreter-table-size=N (mono option jiterpreter_table_size, default 6144 in
 * options-def.h; the JIT_CALL table gets that many entries and every JITted method uses two of them).
 * Note jiterpreter_allocate_tables sizes BOTH the trace and JIT_CALL tables from that one option. */
static gint32 wj_table_exhausted;

void mono_wasm_jit_note_table_exhausted (void);
void
mono_wasm_jit_note_table_exhausted (void)
{
	if (mono_atomic_inc_i32 (&wj_table_exhausted) == 1)
		g_printf ("MONO_WASM: wasm JIT function table exhausted - no further methods will be JITted. "
		          "Raise --jiterpreter-table-size.\n");
}

/* Counter-only variant. mono_jiterp_allocate_table_entry knows WHICH table ran dry and which option
 * sizes it, so it prints its own (more specific) line; this exists so that event still shows up in
 * mono_wasm_jit_liveness(3). Previously only the wasm_jit's own slot allocation fed that counter, so
 * an interp-entry table filling up left the probe reading zero while tiering had already stopped. */
void mono_wasm_jit_note_table_exhausted_quiet (void);
void
mono_wasm_jit_note_table_exhausted_quiet (void)
{
	mono_atomic_inc_i32 (&wj_table_exhausted);
}

/* Per-worker instantiation census — MONO_WASM_JIT_ENTRYCENSUS=1, off by default.
 *
 * This census was built when an eager sweep (mono_wasm_jit_sync_thread) was believed to instantiate EVERY
 * registered module on EVERY thread. It had no callers, so it never did, and the census is what would have
 * shown that had its path split been read. What remains is demand-driven admission, and the question the
 * census answers is now how much per-worker DUPLICATION that demand produces. It is not a cosmetic
 * question. Each instantiation is a WebAssembly.Instance whose two
 * exported functions (e and f) are JSFunctions, and V8 charges a JSDispatchTable entry per JSFunction that
 * is reclaimed only on a major GC — so the cost scales as registered_methods x threads. V8 already shares
 * the compiled NativeModule across isolates via its wire-byte cache, which shares the machine code and
 * none of this.
 *
 * "Entered" is counted at the interp->JIT boundary only (mono_wasm_jit_invoke_caught), keyed on e-slot.
 * That deliberately UNDERCOUNTS the demand set: a JITted method reached by a direct call_indirect from
 * another JITted method never crosses that boundary. So entered <= demanded <= instantiated, and the
 * census is sized to answer "is there an order-of-magnitude gap" rather than "which modules exactly".
 * A lazy scheme would still have to serve the JIT->JIT callees, but those already have a demand path
 * (mono_wasm_jit_instantiate_fslot), so they are instantiations that would have happened anyway.
 *
 * Gated because it puts a load+test on the interp->JIT boundary, and anything that costs time inside a
 * measured region is off by default here.
 *
 * The mono_wasm_jit_entry_census flag itself is defined near the other knobs, outside HOST_BROWSER.
 */
#define WJ_CENSUS_SLOTS (1 << 18)   /* e-slots below this are deduplicated; above it each entry counts once */

static __thread int      wj_census_instantiated;   /* modules THIS thread instantiated (any path) */
static __thread int      wj_census_entered;        /* distinct e-slots THIS thread actually entered */
static __thread gint64   wj_census_inst_us;        /* wall-clock THIS thread spent instantiating */
static __thread guint32 *wj_census_seen;           /* dedup bitmap over e-slot numbers */

void
mono_wasm_jit_census_note_entry (int eslot)
{
	guint32 word, bit;
	if (eslot <= 0 || eslot >= WJ_CENSUS_SLOTS) {
		wj_census_entered++;   /* out of bitmap range: count it rather than silently dropping it */
		return;
	}
	if (!wj_census_seen) {
		wj_census_seen = (guint32 *) g_malloc0 ((WJ_CENSUS_SLOTS / 32) * sizeof (guint32));
		if (!wj_census_seen)
			return;
		wj_thread_state_note ();
	}
	word = (guint32) eslot >> 5;
	bit = 1u << ((guint32) eslot & 31);
	if (wj_census_seen [word] & bit)
		return;
	wj_census_seen [word] |= bit;
	wj_census_entered++;
	mono_atomic_inc_i32 (&wj_census_entered_total);
}

/* Tier 2 after COUNT entries, for MAX methods at most, from here on: for the app, which knows what it is about to run
 * and whether that leaves the memory (see T2_COUNT). What is set in the environment stays. Plain words, read racily. */
void mono_wasm_jit_t2_set (int count, int max);
void
mono_wasm_jit_t2_set (int count, int max)
{
	const char *c = g_getenv ("MONO_WASM_JIT_T2_COUNT"), *m = g_getenv ("MONO_WASM_JIT_T2_MAX");
	(void) mono_wasm_jit_t2_period ();   /* of what it was started with */
	if (!(c && *c) && count > 0)
		mono_wasm_jit_t2_count = count;
	if (!(m && *m) && max >= 0)
		mono_wasm_jit_t2_max = max;
	printf ("[wasm-jit t2] set by the app: after %d entries, %d methods at most\n", mono_wasm_jit_t2_count, mono_wasm_jit_t2_max);
}

/* Always-on liveness probe: is the wasm method-JIT actually running, and how much has it compiled?
 *
 * Every WJC_* counter (including WJC_REGISTERED) is gated behind MONO_WASM_JIT_STATS so release
 * builds pay nothing on the hot dispatch paths — which means a CLEAN timing run, the only kind worth
 * timing, reports zero for all of them and cannot distinguish "the JIT is off" from "the JIT is
 * slow". MONO_WASM_JIT_AUTO=0 silently disables the whole tier (it gates wasm_jit_maybe_compile and
 * wasm_jit_drain_promotions) with no symptom other than a bad number, and that cost a real
 * measurement already.
 *
 * So this reads process state that exists regardless of stats: the auto/threshold config and the
 * registry high-water mark. It is O(1), allocation-free and safe to call from JS before every timed
 * run. Field: 0 = auto, 1 = threshold, 2 = registered methods (wj_reg_n), 3 = function-table
 * exhaustion events (see wj_table_exhausted), 4 = JIT_CALL table entries remaining (browser only),
 * 14-17 = the hang probe (see the note at those cases).
 */
EMSCRIPTEN_KEEPALIVE int
mono_wasm_jit_liveness (int field)
{
	switch (field) {
	case 0: return mono_wasm_jit_auto;
	case 1: return mono_wasm_jit_thresh;
	case 2: return wj_reg_n;
	case 3: return wj_table_exhausted;
#ifdef HOST_BROWSER
	/* Entries left in the JIT_CALL table. With field 2 this makes slot leakage directly measurable:
	 * consumed = capacity - remaining, and a healthy run has consumed ~= 2 * registered (every method
	 * takes an e and an f). A large excess means pairs were allocated and never published — which is
	 * what the reservation parking in wasm_jit_compile_scc / mono_wasm_jit_reserve_self exists to stop.
	 * There is no way to infer this from the outside: the allocator has no free and exposes no cursor. */
	case 4: { extern int mono_jiterp_table_remaining (int type); return mono_jiterp_table_remaining (1); }
#endif
	/* Census. THE GATE IS SPLIT: the INSTANTIATION fields (5, 7, 8, 10, 13) are unconditional, and only
	 * the ENTRY fields (6, 9) still need MONO_WASM_JIT_ENTRYCENSUS=1 -- that half costs a load+test at
	 * the interp->JIT boundary, the instantiation half is two atomics at a choke point that already
	 * costs 29.4 us + 15.4 ns/byte. Before the split, field 8/13 read zero on every timed arm, which is
	 * why the per-worker instantiation bill had never been measured. An ENTRY field reading 0 still means
	 * "the knob was off", not "nothing was entered".
	 *
	 * Fields 5-7 are THREAD-LOCAL and only meaningful on a thread you can actually evaluate in; 8-13 are
	 * process-wide atomics and are the ones to trust, because the pthread workers are parked in blocking
	 * wasm and CDP cannot evaluate in them at all.
	 *
	 * The headline is field 8 against field 2: total instantiations vs distinct methods registered. A
	 * ratio near 1.0 means each module is instantiated about once and there is no per-worker duplication
	 * to remove; N means every module is being instantiated on ~N threads, and each of those instances
	 * costs two export JSFunctions and therefore two JSDispatchTable entries. Field 9 (distinct
	 * (thread, method) pairs actually entered) is the lower bound on how many were genuinely needed --
	 * a lower bound, because direct JIT->JIT calls never cross the interp boundary where entry is
	 * counted. Field 10 is the only surviving path split: admit, which is demand-driven already.
	 * FIELDS 11 AND 12 ARE RETIRED, NOT RENUMBERED -- they counted instantiate_fslot and sync_thread,
	 * both of which turned out to have no callers and are gone. The gap is deliberate so a number read
	 * off an archived capture still means what it meant when it was taken. */
	case 5: return wj_census_instantiated;
	case 6: return wj_census_entered;                       /* ENTRYCENSUS-gated */
	case 7: return (int) (wj_census_inst_us / 1000);        /* ms this thread spent instantiating */
	case 8: return wj_census_inst_total;                    /* ALL instantiations, all threads, all paths */
	case 9: return wj_census_entered_total;                 /* ENTRYCENSUS-gated: distinct (thread, e-slot) pairs entered */
	case 10: return wj_census_inst_admit;                   /* of which: via mono_wasm_jit_admit */
	/* 11, 12: retired (instantiate_fslot / sync_thread — both were dead code). */
	case 13: return wj_census_inst_us_total / 1000;         /* ms spent instantiating, all threads */

	/*
	 * THE HANG PROBE, 14-17. Readable with MONO_WASM_JIT_STATS=0 and without --dumps, which is the whole
	 * point: a wedged run's main thread never returns from Runtime.evaluate, so globalThis.dumpWasmJit()
	 * times out and the counters that would explain the hang are exactly the ones that cannot be read.
	 * R269 lost its one opportunity to read a hanging run that way and the round lost its answer.
	 *
	 * These four are plain loads of counters that are bumped UNGATED (the publish/retire family uses
	 * `mono_wasm_jit_counters[X]++` directly, not the stats-gated helper), so a clean timing run carries
	 * them too and they cost nothing to consult.
	 *
	 *   14 pub_reraise_max   a safepoint condition that never clears: the drain then runs at every loop
	 *                        back-edge on that worker, which is what a frozen tier with a busy core is.
	 *   15 rv_retry_dropped  carry-list entries given up on. NON-ZERO IS HEALTHY -- it counts the workers
	 *                        that did not get pinned.
	 *   16 worker_slots_full workers that got the permanently-set action word (past WJ_WORKER_MAX).
	 *   17 retire_spin_max   worst single acquisition of the retired-payload lock.
	 */
	case 14: return (int) mono_wasm_jit_counters [WJC_ACT_PUB_RERAISE_MAX];
	case 15: return (int) mono_wasm_jit_counters [WJC_RV_RETRY_DROPPED];
	case 16: return (int) mono_wasm_jit_counters [WJC_WORKER_SLOTS_FULL];
	case 17: return (int) mono_wasm_jit_counters [WJC_RETIRE_SPIN_MAX];
	default: return -1;
	}
}

void
mono_wasm_jit_bind_logical (int desc_id, MonoMethod *logical_method)
{
	WjRegEntry *re;
	if (desc_id <= 0 || !logical_method)
		return;
	mono_loader_lock ();
	re = desc_id <= wj_reg_n ? wj_reg_at (desc_id - 1) : NULL;
	if (re) {
		/* Rebinding is valid only for the synchronized-inner body substitution or the same method. */
		if (re->logical_method != re->body_method && re->logical_method != logical_method) {
			/* re->logical_method is retained for the process lifetime while IKVM frees dynamic types, and
			 * mono_method_get_full_name WALKS THE SIGNATURE -- which is how a dead pointer here presents
			 * as an OOB inside dlrealloc rather than as anything that names this site (R273). */
			char *oldn = mono_wasm_jit_method_usable (re->logical_method, WJ_BADMETH_SITE_REGISTRY)
				? mono_method_get_full_name (re->logical_method) : g_strdup ("<dead-method>");
			char *newn = mono_method_get_full_name (logical_method);
			printf ("WASM_JIT_LOGICAL_REBIND desc=%d old=%s new=%s\n", desc_id, oldn, newn);
			g_free (oldn); g_free (newn);
		} else {
			re->logical_method = logical_method;
			re->logical_imethod = logical_method ? mono_interp_get_imethod (logical_method) : NULL;
		}
	}
	mono_loader_unlock ();
}

static int
wj_desc_for_fslot (int fslot)
{
	int ci = fslot / WJ_SLOT_CHUNK;
	if (fslot <= 0 || ci < 0 || ci >= WJ_SLOT_NCHUNKS || !wj_fslot_desc_chunks [ci])
		return 0;
	mono_memory_barrier ();
	return wj_fslot_desc_chunks [ci][fslot % WJ_SLOT_CHUNK];
}

/* Per-worker admission state. Generated direct calls contain no liveness checks: a root may enter only
 * after this DFS has installed its complete immutable direct-call closure in the worker's table. */
static __thread guint8 *wj_desc_state;
/* WHICH GENERATION of each descriptor THIS worker admitted, compared against re->generation to detect a
 * re-framed module. NOT a counter -- the block that used to sit here described a deferral count for a
 * mechanism (imported dependencies mid-DFS, WJ_ADMIT_DEFER_MAX) that R163 deleted along with method
 * imports, and it had drifted onto the wrong variable entirely. */
static __thread guint32 *wj_desc_generation;
/* MONO_WASM_JIT_DRAIN_HOT: 1 = this pthread kept the body in this descriptor's slots for a non-prompt publication
 * (mini-wasm-publish.inc wj_drain_defer); cleared when it installs the descriptor's module. The admission walk lets such
 * a DEPENDENCY stay on that body (wj_walk_keep_deferred) instead of installing the group it now belongs to. */
static __thread guint8 *wj_desc_dfr;
/* How many times THIS worker has seen a descriptor fail permanently (bad bytes at instantiate). A
 * generation bump resets wj_desc_state to 0 so a RE-FRAMED module gets a fresh chance, which is right --
 * but if the re-framing keeps producing the same broken module, "permanent" degrades into an unbounded
 * retry loop. R167 measured that directly: one descriptor produced 959,405 WASM_JIT_ADMIT_FAIL
 * (Table.set of a non-function) with admitFailPerm at 338,164, and the game ran at 0.02 fps -- a hung
 * frame loop rather than one lost method. Past WJ_PERMFAIL_MAX attempts the verdict stops being
 * revisited on this worker. */
static __thread guint8 *wj_desc_permfail;
#define WJ_PERMFAIL_MAX 3
static __thread int wj_desc_state_cap;

static void
wj_desc_state_ensure (int id)
{
	if (id < wj_desc_state_cap)
		return;
	{
		int old = wj_desc_state_cap, cap = old ? old : 1024;
		while (id >= cap) cap *= 2;
		wj_desc_state = (guint8 *) wj_realloc_noted (wj_desc_state, cap, "desc_state");
		wj_desc_generation = (guint32 *) wj_realloc_noted (wj_desc_generation, sizeof (guint32) * cap, "desc_generation");
		wj_desc_permfail = (guint8 *) wj_realloc_noted (wj_desc_permfail, cap, "desc_permfail");
		wj_desc_dfr = (guint8 *) wj_realloc_noted (wj_desc_dfr, cap, "desc_dfr");
		memset (wj_desc_dfr + old, 0, cap - old);
		memset (wj_desc_state + old, 0, cap - old);
		memset (wj_desc_generation + old, 0, sizeof (guint32) * (cap - old));
		memset (wj_desc_permfail + old, 0, cap - old);
		wj_desc_state_cap = cap;
	}
}

/* R151's boot-crash guard (`wj_method_ptr_ok` + `wj_note_bad_method`, WASM_JIT_BAD_LOGICAL_METHOD)
 * lived here and WAS NEVER SPLICED INTO A CALL PATH -- no caller anywhere in src/, so it printed nothing
 * and refused nothing for its entire life. It was written for the "one boot in four dies in
 * mono_interp_get_imethod on a worker" fault: the registry keeps a raw MonoMethod* per descriptor for
 * the process lifetime while IKVM generates dynamic types continuously, so that pointer is not always
 * dereferenceable by the time admission runs. Deleted rather than wired up, because a range check cannot
 * see a freed pointer that still lands in range and the fault has not recurred; recording it here so the
 * next reader knows that crash mode is UNPROTECTED, not guarded. */

/* Did the batch snapshot go stale between reading `re->batch` and reading `re->bytes`? See the call
 * site: the pair must be consumed consistently, and the reader's natural order is the unsafe one. */
static inline gboolean
wj_batch_raced (WjRegEntry *re, WjBatchDesc *snapshot)
{
	mono_memory_barrier ();
	return snapshot == NULL && re->batch != NULL;
}

int mono_wasm_jit_admit (int desc_id);

/* The slot-live bitmap answers only whether some generation has occupied this table slot. Automatic
 * rebatching deliberately reuses the same e/f slots, so root-entry fast paths must additionally verify
 * that THIS worker admitted the registry entry's current generation. */
/* DIAGNOSTIC 2026-08-29. What does the table ACTUALLY hold at this slot, on this thread?
 *
 * The per-thread bitmaps say the slot is live (WASM_JIT_ETHUNK_NOT_LIVE fired 0 times) yet
 * wasm_jit_ethunk_cb still traps with `function signature mismatch`, so the bitmap and the table
 * disagree. `Module.__wjSlotFn` could not have caught this: it is only consulted inside the IMPORT
 * resolver, so it has never watched an e-slot.
 *
 * Arity is the discriminator. An entry thunk is (i32,i32)->void, length 2. The jiterpreter prefill
 * mono_jiterp_placeholder_jit_call is (i32,i32,i32,i32)->void, length 4.
 *   1 = thunk-shaped   2 = wrong arity (n returned in *out_len)   3 = not what we installed   0 = empty
 */
WJ_KEEPALIVE int
mono_wasm_jit_eslot_probe (int slot, int *out_len)
{
#ifdef HOST_BROWSER
	int len = -1, r;
	r = EM_ASM_INT ({
		/* Same >2GB caveat as the instantiate paths: `>>` is ToInt32, so an out-param above 2 GB would
		 * index HEAP32 negatively and the store would be a silent no-op, reporting arity -1 forever.
		 * Normalise, then divide. */
		var lp = $1 < 0 ? $1 + 4294967296 : $1;
		var f = wasmTable.get ($0);
		if (!f) return 0;
		HEAP32[lp / 4] = (f.length | 0);
		if ((f.length | 0) !== 2) return 2;
		if (Module.__wjSlotFn && Module.__wjSlotFn.has ($0) && Module.__wjSlotFn.get ($0) !== f) return 3;
		return 1;
	}, slot, &len);
	if (out_len) *out_len = len;
	return r;
#else
	(void) slot; if (out_len) *out_len = -1; return 1;
#endif
}

/* The InterpMethod a descriptor was registered against, resolved AT REGISTRATION on a thread where the
 * method was live (see the WjRegEntry note on logical_imethod and R151's two worker boot faults). Handed
 * out so re-emission can carry a plain int through its queue instead of becoming a second holder of a raw
 * InterpMethod* -- the registry already owns that retention risk, and one owner is enough. */
gpointer mono_wasm_jit_desc_logical_imethod (int desc_id);
gpointer
mono_wasm_jit_desc_logical_imethod (int desc_id)
{
	WjRegEntry *re = (desc_id > 0 && desc_id <= wj_reg_n) ? wj_reg_at (desc_id - 1) : NULL;
	return re ? re->logical_imethod : NULL;
}

WJ_KEEPALIVE /* How many methods the JIT tier has registered. Descriptor ids are handed out in
 * registration order, so `registry_count - desc` is also a self-scaling proxy for how much the tier has
 * learned since a given method was compiled. */
int
mono_wasm_jit_registry_count (void)
{
	return wj_reg_n;
}

/* Are these two descriptors members of the SAME framed group, i.e. does a call from one to the other
 * land inside one WebAssembly.Instance?
 *
 * This is the question WJC_CALL_LOCAL cannot answer and the reason it read co-location as inert on
 * Minecraft for four rounds. CALL_LOCAL counts relocations the assembler turned into `call <funcidx>`,
 * which is the call-FORM half; R183's differential measured the other half -- same module, same
 * instance, calls still `call_indirect` -- at -7.0% of -12.8%, i.e. 55% of the win. A dispatch site
 * only gets that half if its RUNTIME target happens to be a sibling, which no emit-time counter can
 * see, because V8's CallIndirectIC gates inlining on `implicitArg == current instance`
 * (builtins/wasm.tq:821-835) and nothing else.
 *
 * Pointer identity on the WjBatchDesc, not adjacency of descriptor ids: consecutive ids look like
 * siblings and are not (see WASM_JIT_DEP_BAD, which makes the same distinction for a different bug). */
/*
 * Result: 1 = sibling (same instance), 0 = ours but a DIFFERENT group, -1 = no descriptor here at all
 * (AOT body, main-module helper, or a callee this worker has never registered).
 *
 * Three-way deliberately. Collapsing 0 and -1 is the mistake WJC_SHADOW_REFUSED made before R167 split
 * it: "ours but in another group" is a reach problem the planner can fix, while "not ours" needs
 * MONO_WASM_JIT_OVER_AOT and no grouping rule can reach it. They lead to opposite decisions.
 *
 * Takes the callee as an F-SLOT rather than a descriptor so the registry lookup stays inside this file;
 * the dispatch paths that need this hold an f-slot and a caller descriptor, never two descriptors.
 */
int mono_wasm_jit_call_is_colocated (int caller_desc, int callee_fslot);
int
mono_wasm_jit_call_is_colocated (int caller_desc, int callee_fslot)
{
	WjRegEntry *ra, *rb;
	int callee_desc;

	if (caller_desc <= 0 || caller_desc > wj_reg_n || callee_fslot <= 0)
		return -1;
	callee_desc = wj_desc_for_fslot (callee_fslot);
	if (callee_desc <= 0 || callee_desc > wj_reg_n)
		return -1;
	if (callee_desc == caller_desc)
		return 1;   /* a self-call is trivially same-instance */
	ra = wj_reg_at (caller_desc - 1);
	rb = wj_reg_at (callee_desc - 1);
	if (!ra || !rb)
		return -1;
	/* Pointer identity on the WjBatchDesc, not adjacency of descriptor ids: consecutive ids look like
	 * siblings and are not (WASM_JIT_DEP_BAD makes the same distinction for a different bug). */
	return (ra->batch && ra->batch == rb->batch) ? 1 : 0;
}

int
mono_wasm_jit_desc_admitted (int desc_id)
{
	WjRegEntry *re;
	if (desc_id <= 0 || desc_id > wj_reg_n || desc_id >= wj_desc_state_cap)
		return 0;
	mono_memory_barrier ();
	re = wj_reg_at (desc_id - 1);
	if (!re)
		return 0;
	return wj_desc_state [desc_id] == 2 &&
		wj_desc_generation [desc_id] == re->generation &&
		mono_wasm_jit_slot_live (re->e) &&
		mono_wasm_jit_slot_live (re->f);
}

/*
 * Admit `desc_id` AND PROVE IT LANDED. Use this, not mono_wasm_jit_admit, before entering an e-slot.
 *
 * mono_wasm_jit_admit returns 1 in two quite different situations: the descriptor is admitted (state 2,
 * exports installed in THIS thread's table), or the DFS found it already `visiting` and broke a cycle --
 * which returns 1 WITHOUT INSTANTIATING ANYTHING. That second case is correct for a call_indirect edge,
 * because the table is consulted when the call runs, and wj_admit_dependencies already knows it: it takes
 * the trouble to re-test `wj_desc_state [imp_id] == 2` after calling admit, for exactly this reason.
 *
 * The interp -> JIT entry paths did not. They call the e-slot directly, and an e-slot that this worker
 * never installed still holds the jiterpreter prefill, mono_jiterp_placeholder_jit_call -- a real function
 * of type (i32,i32,i32,i32)->void. Calling that as the thunk's (i32,i32)->void is a wasm
 * "function signature mismatch" trap that kills the worker, and it is reached whenever anything runs
 * interpreted while an admission DFS is open on this thread (a compile inside admit runs cctors, which
 * interpret, which can dispatch a delegate...).
 *
 * The window was narrow while a descriptor was admitted alone. Co-location widens it by the batch size:
 * mono_wasm_jit_admit premarks EVERY sibling `visiting` before admitting the union of their closures, so a
 * batch of N puts N descriptors in the state that makes admit() lie, for the whole of that DFS.
 *
 * The comment at the MINT_CALLVIRT_FAST site said "then confirm the slot actually instantiated here"; this
 * is the function that finally does it.
 */
int mono_wasm_jit_admit_live (int desc_id);
int
mono_wasm_jit_admit_live (int desc_id)
{
	/* ALREADY-LIVE FAST PATH. Same argument, and the same soundness proof, as the already-admitted fast
	 * path hoisted into mono_wasm_jit_admit: on the plateau this is the answer essentially every time,
	 * and the general path below reaches it via TWO cross-function calls that re-derive the same facts.
	 *
	 * What the general path costs that this does not: mono_wasm_jit_admit's own prologue and bounds
	 * tests, then mono_wasm_jit_desc_admitted repeating the state and generation compares AND issuing a
	 * full mono_memory_barrier -- the very fence mono_wasm_jit_admit's fast path was written to get off
	 * the dispatch path, reintroduced one call later on the same descriptor.
	 *
	 * Sound for the same reason: wj_desc_state / wj_desc_generation / wj_desc_state_cap and the slot
	 * liveness bitmap are all __thread, so every fact below is one THIS thread wrote and no acquire
	 * fence is needed to observe it. re->generation is shared and read unfenced, which is the documented
	 * contract (stale by at most one rebind => a delayed re-admit on a later call, never a wrong answer:
	 * a mismatch falls through to the general path). The conditions mirror mono_wasm_jit_desc_admitted
	 * in its own order -- keep them in step with it and with the WJC_AL_* attribution below. */
	if (G_LIKELY (desc_id > 0 && desc_id <= wj_reg_n && desc_id < wj_desc_state_cap &&
	              wj_desc_state [desc_id] == 2)) {
		WjRegEntry *fre = wj_reg_at (desc_id - 1);
		if (fre && wj_desc_generation [desc_id] == fre->generation &&
		    mono_wasm_jit_slot_live (fre->e) && mono_wasm_jit_slot_live (fre->f))
			return 1;
	}
	if (!mono_wasm_jit_admit (desc_id)) {
		if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_AL_ADMIT0);
		return 0;
	}
	if (G_LIKELY (mono_wasm_jit_desc_admitted (desc_id)))
		return 1;
	/* admit() said yes and desc_admitted() said no. Attribute it -- this conjunction is where R166's
	 * 106.7M interpreter fallbacks live, and the two theories tried before this counter existed (a
	 * generation split between trigger and siblings; a stale state 1) were both wrong on inspection.
	 * Mirrors mono_wasm_jit_desc_admitted's conditions in its own order; keep them in step. */
	if (G_UNLIKELY (mono_wasm_jit_stats)) {
		WjRegEntry *re = (desc_id > 0 && desc_id <= wj_reg_n) ? wj_reg_at (desc_id - 1) : NULL;
		if (!re || desc_id >= wj_desc_state_cap || wj_desc_state [desc_id] != 2)
			mono_wasm_jit_count (WJC_AL_STATE);
		else if (wj_desc_generation [desc_id] != re->generation)
			mono_wasm_jit_count (WJC_AL_GEN);
		else if (!mono_wasm_jit_slot_live (re->e))
			mono_wasm_jit_count (WJC_AL_ELIVE);
		else
			mono_wasm_jit_count (WJC_AL_FLIVE);
	}
	return 0;
}

/* Validate and admit one descriptor's external direct-call closure. Batch-internal edges encounter
 * siblings pre-marked state=1 by mono_wasm_jit_admit and therefore terminate as ordinary DFS cycles. */
/*
 * Returns 1 admitted, 0 permanently unusable, -1 DEFER: an imported dependency is still mid-DFS.
 *
 * The -1 case is the whole reason this returns an int. mono_wasm_jit_admit returns 1 when it finds a
 * descriptor already `visiting`, which is how it breaks a dependency CYCLE -- correct for a call_indirect
 * edge, because the table is patched after publication and the call resolves whenever it eventually runs.
 * It is NOT correct for an IMPORT edge: the import is bound while this module instantiates, so a target
 * that has not instantiated yet means a LinkError, and the method is lost.
 *
 * The instantiation-ordering problem cannot be settled when the module is EMITTED, which is what the
 * first attempt at this got wrong: the decision is baked at emit time but has to hold at admission time,
 * which happens later and separately on every worker, and by then the dependency graph has grown (a
 * re-emit registers a new descriptor into the same f-slot with a new dependency list, so the callee behind
 * an imported slot can gain an edge back to its importer after the import was baked in).
 *
 * So it is settled HERE instead, where the true state is known: if an imported dependency is not admitted,
 * do not instantiate. Defer, run this method interpreted for now, and let a later dispatch retry -- which
 * usually succeeds, because the retry may enter the DFS from the other end of the cycle and admit the
 * callee first.
 *
 * THE RETRY IS NOT BOUNDED. This used to claim "bounded by WJ_ADMIT_DEFER_MAX"; that macro does not exist
 * anywhere in the tree and the deferral mechanism it named went with method imports in R163. Refusals here
 * are re-walked on EVERY dispatch, forever, which is how R244's 13.6-22.8 MILLION per run happened with
 * `registered` perfectly flat. Every refusal below is counted so that rate is visible.
 */
/* Recursion depth of the admission DFS, per thread because the walk is per thread. See
 * WJC_ADMIT_DEPTH_MAX for why this exists: the mutual recursion below has no depth bound and overflows
 * the wasm stack once re-emission lengthens dependency chains. Instrumented before being fixed, so the
 * explicit-stack rewrite can be sized against a measured distribution rather than a guess. */
static __thread int wj_admit_depth;

static int
wj_admit_dependencies (WjRegEntry *re, WjDepSet *ds, int desc_id, gboolean watch)
{
	int i;
	/* `ds` is the caller's snapshot, taken together with the bytes it will instantiate (R320, wj_pub_snapshot):
	 * ONE snapshot for the whole walk -- see WjRegEntry.depset. */
	for (i = 0; ds && i < ds->n; ++i) {
		/* Phase 5, invariant 1 (mini-wasm-lazy.inc): a pool dep is callable here once its stub bank is, and is never
		 * descended into -- its stub binds the real callee, through that callee's own admission, when first called. */
		if (wj_lazy_is_pool_slot (ds->slot [i])) {
			if (!wj_lazy_dep_ok (ds->slot [i]))
				return 0;
			if (!wj_lazy_dep_needs_real (ds->slot [i]))
				continue;
			/* a registered no-GC callee: a caller may have been credited for it, so it is admitted for real below */
		}
		int dep_id = wj_desc_for_fslot (ds->slot [i]);
		WjRegEntry *dep = dep_id ? wj_reg_at (dep_id - 1) : NULL;
		if (watch)
			printf ("WASM_JIT_ADMIT_DEP parent=%d i=%d f=%d dep=%d state=%d e_live=%d f_live=%d\n",
				desc_id, i, ds->slot [i], dep_id,
				dep_id > 0 && dep_id < wj_desc_state_cap ? wj_desc_state [dep_id] : -1,
				dep ? mono_wasm_jit_slot_live (dep->e) : 0, dep ? mono_wasm_jit_slot_live (dep->f) : 0);
		/* IDENTITY, NOT JUST THE HASH.
		 *
		 * `f_sig_id` is FNV-1a over (nparams, params, ret) -- a 32-BIT value used as an equality test.
		 * With ~30,000 registered methods the birthday probability of at least one collision in a run is
		 * 1 - exp(-30000^2 / 2*2^32) ~= 10%, which is the same order as the observed
		 * `function signature mismatch` trap rate. A collision means the caller's baked expectation and
		 * whatever actually occupies the f-slot hash EQUAL while their functypes DIFFER, so admission
		 * passes and the emitted `call_indirect` traps -- with no counter anywhere, because every guard
		 * agreed.
		 *
		 * The depset already carries the method the caller resolved (`wj_depset_new(slots, sigs,
		 * methods, n)`), and the registry knows what actually registered, so the exact test is available
		 * for one pointer compare. Accept EITHER of logical/body method: they differ legitimately for
		 * wrapper shapes (synchronized inner, etc.) and which one a call site resolved to is not
		 * something to assume here. NULL expectation means the caller did not record one -- older
		 * depsets -- so fall back to the hash alone rather than refusing everything. */
		gboolean ident_bad = ds->method [i] && dep &&
			dep->logical_method != ds->method [i] && dep->body_method != ds->method [i];
		if (ident_bad)
			mono_wasm_jit_counters [WJC_ABI_MISMATCH_IDENT]++;
		if (!dep_id || !dep || dep->f_sig_id != ds->sig [i] || ident_bad) {
			/* Disambiguate what the old print collapsed into "actual=0x0":
			 *  cause=fslot-unregistered  — the baked dep f-slot has NO registry entry at all (a slot that
			 *    was readable at emit time but whose registration never happened / was refused);
			 *  cause=sig-hash-mismatch   — the dep IS registered but its emitted ABI hash differs from what
			 *    the caller derived from the call-site signature (a real WasmCallInfo/self-sig divergence).
			 * dep_now_fslot = the callee's CURRENT published/reserved f-slot (from its imethod): if it is
			 * >0 and != dep_fslot the callee re-registered under a fresh slot after the caller baked the
			 * old one; 0/-1 means it never (re)registered. */
			extern int mono_wasm_jit_get_callee_fslot (MonoMethod *m);
			extern int mono_wasm_jit_verbose;
			MonoMethod *dm = ds->method [i];
			/* COUNT ALWAYS, NAME ONLY WHEN ASKED -- and this used to be the other way round, which is
			 * what killed roughly 1 A/B run in 6 (R231).
			 *
			 * This refusal is RECOVERABLE and expected: `return 0` just declines to admit and the next
			 * dispatch retries. So the path is taken deliberately and often. The old code answered it
			 * with an UNGATED mono_method_get_full_name on BOTH the caller and the dep, plus a
			 * mono_wasm_jit_get_callee_fslot -- all metadata operations. The name walk goes
			 * mono_method_get_full_name -> mono_signature_get_desc -> mono_type_get_desc and can trigger
			 * LAZY type resolution; admission runs LOCK-FREE, on a WORKER, at every dispatch. That is
			 * exactly R199's fault in a second location, and the captured stack is those frames under
			 * wj_admit_dependencies rather than under wj_assemble, which is why R199's fix (caching
			 * WjBody.name at emit time) did not cover it.
			 *
			 * Splitting the three causes into counters also un-merges what one printf collapsed, so the
			 * question "which cause dominates" is now answerable without turning the fault back on. */
			mono_wasm_jit_counters [!dep_id ? WJC_ABI_MISMATCH_UNREG
					        : (!dep ? WJC_ABI_MISMATCH_CHUNK : WJC_ABI_MISMATCH_SIG)]++;
			if (mono_wasm_jit_verbose) {
				/* Under the loader lock, which is what serialises the lazy resolution these walks can
				 * trigger -- the same discipline the WASM_JIT_LOGICAL_REBIND site above already follows,
				 * and the reason that site has never been seen to fault. */
				char *cn, *dn;
				int now_fslot;
				mono_loader_lock ();
				cn = (re->logical_method && mono_wasm_jit_method_usable (re->logical_method, WJ_BADMETH_SITE_REGISTRY))
					? mono_method_get_full_name (re->logical_method) : NULL;
				dn = dm ? mono_method_get_full_name (dm) : NULL;
				now_fslot = dm ? mono_wasm_jit_get_callee_fslot (dm) : -1;
				printf ("WASM_JIT_ABI_MISMATCH desc=%d dep_fslot=%d expected=0x%x actual=0x%x cause=%s dep_desc=%d dep_now_fslot=%d caller=%s dep=%s\n",
					desc_id, ds->slot [i], ds->sig [i], dep ? dep->f_sig_id : 0,
					!dep_id ? "fslot-unregistered" : (!dep ? "desc-chunk-missing" : "sig-hash-mismatch"),
					dep_id, now_fslot,
					cn ? cn : "?", dn ? dn : "?");
				g_free (cn); g_free (dn);
				mono_loader_unlock ();
			}
			return 0;
		}
		int __wj_dep_r;
		/* THE recursion site. Depth is tracked here rather than inside mono_wasm_jit_admit because that
		 * function has many returns and a hot already-admitted fast path that must not grow; this is the
		 * single edge the DFS descends through. */
		++wj_admit_depth;
		if (wj_admit_depth > (int) mono_wasm_jit_counters [WJC_ADMIT_DEPTH_MAX])
			mono_wasm_jit_counters [WJC_ADMIT_DEPTH_MAX] = wj_admit_depth;
		if (wj_admit_depth == WJ_ADMIT_DEPTH_WARN)
			mono_wasm_jit_counters [WJC_ADMIT_DEPTH_OVER]++;
		__wj_dep_r = mono_wasm_jit_admit (dep_id);
		--wj_admit_depth;
		if (!__wj_dep_r) {
			/* Propagation, not a root cause: the dep counted its OWN refusal reason at its own exit.
			 * Counted anyway because without it this route was invisible, and on HEAD it is ~45% of
			 * alAdmit0 -- the share that made ADMIT_DEP_NOT_LIVE look like the whole story when it was
			 * barely half of it. */
			if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_DEP_ADMIT0);
			return 0;
		}
		/* ADMISSION'S CONTRACT, ACTUALLY TESTED (R239). Everything above proves the dep is the right
		 * METHOD with the right ABI; nothing proved the f-slot the caller baked is INSTALLED ON THIS
		 * WORKER, which is the whole point of admission -- `generated indirect calls carry no liveness
		 * check` (see the cycle-break in mono_wasm_jit_admit). If it is not installed, the slot holds
		 * mono_jiterp_placeholder_jit_call and the emitted call_indirect traps with `function signature
		 * mismatch` -- which is exactly the surviving trap class, and which every ABI_MISMATCH_* counter
		 * reads 0 for. Test ds->slot [i], not dep->f: the baked slot is what the generated code calls,
		 * so if the callee re-registered under a fresh f-slot this catches the stale one too.
		 * Refusing is the recoverable path the sig-hash arm above already takes -- state 0, and the next
		 * dispatch retries -- so a transient window costs a deferral rather than a dead world. */
		/* INSTALLED, NOT LIVE -- and the difference is the whole bug (R245 Stage 2b, second attempt).
		 *
		 * R239 added this test as `mono_wasm_jit_slot_live`, and that is the wrong predicate. The two
		 * bitmaps answer different questions:
		 *   installed = THIS worker wrote a real function into that table slot, so a call_indirect
		 *               through it lands on real code rather than mono_jiterp_placeholder_jit_call;
		 *   live      = that method's own closure is admitted, so a worker may ENTER it.
		 * What generated code does with `ds->slot [i]` is call_indirect it, unconditionally. So the
		 * property required here is INSTALLATION. Demanding liveness demanded something strictly
		 * stronger and unrelated, and the cycle break -- which installs a closure without publishing any
		 * of it, because publishing is its ancestor's job -- could never satisfy it. Result: 72.5 M
		 * refusals per run that no retry could ever clear (R245).
		 *
		 * live is a SUBSET of installed by construction (wj_mark_slot_live refuses an uninstalled slot),
		 * so this is a strict weakening of a test that was too strong, not a hole.
		 *
		 * MY FIRST ATTEMPT AT THIS WAS UNSOUND AND IS REVERTED. It kept the liveness test and made the
		 * install walk publish liveness for everything it installed. But wj_install_closure SKIPS a dep
		 * whose f-slot is unregistered (wj_desc_for_fslot returns 0) and still returns TRUE, whereas the
		 * walk below REFUSES it (ABI_MISMATCH_UNREG). Granting liveness on the install walk's verdict
		 * therefore published methods that admission would have refused, and they call_indirect'd the
		 * placeholder: `function signature mismatch` in 1 of 2 runs, the exact class this check exists to
		 * prevent. Do not re-derive liveness from a weaker walk. */
		if (!wj_slot_is_installed (ds->slot [i])) {
			/* SPLIT BY CAUSE, because the two cases need opposite fixes and summing them hid that for
			 * a whole build. state 1 means mono_wasm_jit_admit returned 1 through its CYCLE BREAK, which
			 * calls wj_install_closure_root (installs) but never wj_mark_slot_live (publishes) -- so this
			 * liveness test can NEVER pass for that dep, and the refusal recurs on every dispatch for the
			 * life of the process. That is not a transient window and retrying it is not recovery.
			 * Anything else is the ordinary pending case the retry genuinely clears.
			 *
			 * Gated on mono_wasm_jit_stats like every sibling. It used to be a raw counters[]++ while the
			 * WJC_AL_* arms were gated, so with stats off the two sets diverged and no ratio between them
			 * was valid -- which is the form the R244 diagnosis had to work around. */
			if (G_UNLIKELY (mono_wasm_jit_stats)) {
				gboolean cycle = dep_id > 0 && dep_id < wj_desc_state_cap && wj_desc_state [dep_id] == 1;
				mono_wasm_jit_count (WJC_ADMIT_DEP_NOT_LIVE);
				mono_wasm_jit_count (cycle ? WJC_ADMIT_DEP_NOT_LIVE_CYCLE : WJC_ADMIT_DEP_NOT_LIVE_PENDING);
			}
			return 0;
		}
	}
	return 1;
}
/*
 * Install this descriptor's module on THIS worker if it is not already there -- and nothing else. No
 * dependency walk, no liveness, no state change beyond the generation stamp.
 *
 * SAFE IN ANY ORDER, and that is new. Since method imports were removed (R163) a generated module binds
 * nothing but the main module's memory, table, helper/AOT functions and the `s.*` globals -- all of which
 * exist from boot. There is no such thing as an instantiation-time dependency on another JITted method any
 * more, so "instantiate B before A" is never wrong; only "let A be CALLED before B is installed" is.
 *
 * That distinction is what makes the cycle break sound. Admission's DFS returns 1 on a back edge without
 * recursing, which used to mean the descriptor was left UNINSTALLED while its caller went live -- and a
 * generated `call_indirect` carries no liveness check, so the caller reached
 * mono_jiterp_placeholder_jit_call and trapped with `function signature mismatch` (20 per boot, R163).
 * Method imports had been hiding this by turning it into a LinkError at instantiation instead.
 * Installing here restores the invariant the import list used to enforce as a side effect: every f-slot a
 * live method can call_indirect is installed by the time it goes live.
 */
static gboolean
wj_admit_install_only (int desc_id, WjRegEntry *re, WjBatchDesc *snap_batch, void *snap_bytes, int snap_len, guint32 snap_payload)
{
	char eb [512];
	double ms = 0;
	guint32 gen;

	/* The closure walk reaches dependencies and batch members, not just the root its caller ensured, and a
	 * republished descriptor keeps its old id while its callees register after it -- so desc_id can be past this
	 * pthread's arrays, and every wj_desc_generation store below would land beyond them (R489). */
	if (G_UNLIKELY (desc_id >= wj_desc_state_cap)) {
		mono_wasm_jit_counters [WJC_DESC_GROW]++;
		if (G_UNLIKELY (mono_wasm_jit_verbose))
			printf ("[wasm-jit desc-grow] desc=%d cap=%d reg_n=%d gen=%u\n", desc_id, wj_desc_state_cap, (int) wj_reg_n, re->generation);
		wj_desc_state_ensure (desc_id + 1);
	}
	/* Never re-instantiate a descriptor that has lost its slot: its module's exports would land on top of
	 * whoever owns those slots now. */
	if (G_UNLIKELY (re->orphaned)) {
		mono_wasm_jit_counters [WJC_ADMIT_ORPHANED]++;
		return FALSE;
	}
	/* H5: a hooked descriptor's `bytes` are the body the hook displaced (or an earlier hook's): the cycle break and the
	 * closure walk would install them over the stub. */
	if (G_UNLIKELY (re->hooked)) {
		if (!wj_hook_restub_local (re)) {
			mono_wasm_jit_counters [WJC_HOOK_ROUTE_FAIL]++;
			return FALSE;
		}
		wj_desc_generation [desc_id] = re->generation;
		return TRUE;
	}
	/* ONE READ OF THE GENERATION, used for both the decision and the record.
	 *
	 * `re->generation` and `re->depset` are replaced together when a method is re-emitted. Re-reading the
	 * generation AFTER doing the work certifies this worker against a generation whose DEPSET it never
	 * walked: the walk installs depset A, re-emission swaps in depset B and bumps the generation, and the
	 * publish then writes the NEW generation over an admission performed against the OLD one. The
	 * descriptor is thereafter considered current with a dependency that was never installed here -- which
	 * is what the sweep caught (`dep[3] ... inst=0`, caller at state 2 with a current generation).
	 *
	 * Publishing the SNAPSHOT is both correct and self-healing: if the generation moved meanwhile, this
	 * worker's cache is merely stale and the next dispatch re-admits against the new depset. */
	gen = re->generation;
	/* W1 C0: the module in this pthread's slots, not the generation it last admitted, decides the install. */
	if (snap_payload && wj_slot_payload_at (re->e) == snap_payload && wj_slot_payload_at (re->f) == snap_payload) {
		wj_desc_generation [desc_id] = gen;
		wj_desc_dfr [desc_id] = 0;
		return TRUE;
	}
	eb [0] = 0;
	{
	/* ONE SNAPSHOT. mono_wasm_jit_rebatch publishes a FRESH WjBatchDesc, so re-reading `re->batch`
	 * across these arguments can hand the instantiate one module's bytes with another's slot list --
	 * see WJC_ADMIT_BATCH_SWAPPED. */
	/* R320: the caller's snapshot -- the same reading of the entry whose depset its walk installed. */
	WjBatchDesc *ibatch = snap_batch;
	if (ibatch) {
		extern int mono_wasm_jit_instantiate_batch_local (const int *e_slots, const int *f_slots, int n, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload);
		if (!mono_wasm_jit_instantiate_batch_local (ibatch->e, ibatch->f, ibatch->n,
		                                            ibatch->bytes, ibatch->len, eb, (int) sizeof (eb), &ms, snap_payload)) {
			static int _n = 0;
			if (_n++ < 20)
				printf ("WASM_JIT_CYCLE_INSTALL_FAIL desc=%d (batch n=%d) : %s\n", desc_id, ibatch->n, eb);
			return FALSE;
		}
	} else if (!mono_wasm_jit_instantiate_local (re->e, re->f, snap_bytes, snap_len, eb, (int) sizeof (eb), &ms, snap_payload)) {
		static int _n = 0;
		if (_n++ < 20)
			printf ("WASM_JIT_CYCLE_INSTALL_FAIL desc=%d e=%d f=%d : %s\n", desc_id, re->e, re->f, eb);
		return FALSE;
	}
	}
	/* H5: a hook routed this descriptor during the GC-safe instantiate above (see wj_admit_impl). */
	if (G_UNLIKELY (re->hooked) && !wj_hook_restub_local (re)) {
		mono_wasm_jit_counters [WJC_HOOK_ROUTE_FAIL]++;
		return FALSE;
	}
	/* The snapshot, not a fresh read -- see the note at the top of this function. */
	wj_desc_generation [desc_id] = gen;
	/* every member's slots now hold this module: none of them is on a kept body any more */
	if (snap_batch) {
		int k;
		for (k = 0; k < snap_batch->n; ++k) {
			int m = snap_batch->desc [k];
			if (m > 0 && m < wj_desc_state_cap)
				wj_desc_dfr [m] = 0;
		}
	}
	wj_desc_dfr [desc_id] = 0;
	return TRUE;
}

/* Per-thread bookkeeping for the install-closure walk below. Same stamp trick as wj_asm_reaches: a
 * generation counter instead of clearing a 24k array on every call. */
/* Sized for the UNION of a co-located group's closures, not for one method's. wj_install_closure_group
 * seeds the walk from every member of a batch, and the planner has produced 211-member groups, so 512 was
 * exhausted immediately -- the walk then refused admission transiently FOREVER, which presents as a boot
 * that never finishes with `faults=[]` and no trap: the tier simply never admits anything and everything
 * falls back to the interpreter. */
/*
 * A RUNAWAY GUARD, NOT A SIZE LIMIT, and the difference is load-bearing.
 *
 * The stamp already visits each descriptor at most once per pass, so the natural bound on a walk is the
 * size of the registry. A fixed constant here is therefore not a policy about how large a closure may be;
 * it is only a floor under a corrupted graph. Sized from wj_reg_n at each root for that reason.
 *
 * WHY IT MATTERS: R267 addendum 12 measured sw_closure_max sitting AT the previous constant (4096) with
 * re-emission off -- i.e. on the SHIPPED path -- so the walk was truncating real closures and refusing
 * their admissions, which presents as a boot that never finishes with faults=[] and no trap at all.
 * Raising a constant is the wrong answer to that twice over: it had already been raised once from 512 for
 * the same reason, and a cap that is ever REACHED silently changes what the tier admits.
 */
#define WJ_INSTALL_SLACK 256
/* The closure the current install pass touched, in stamp order. See wj_make_callable: enumerating it is
 * what lets publication happen strictly AFTER every install in the closure has completed. Never
 * truncated WITHIN a pass -- dropping an entry does not shrink the walk, it hides an installed
 * descriptor from the publish pass, which is the one thing this list exists to prevent -- and reset at
 * every pass entry (wj_install_closure_root / _group).
 *
 * THE RESET USED TO LIVE ONLY IN wj_make_callable, WHICH SHIPS 0 (R269). That was harmless while
 * wj_clo_list was a fixed WJ_INSTALL_MAX array whose append was guarded by `wj_clo_n < WJ_INSTALL_MAX`;
 * R268 replaced it with an unbounded wj_clo_ensure and removed the guard, which turned a dead reset into
 * an unbounded per-thread leak on the SHIPPED path -- appending one int per distinct descriptor per
 * admission, on every worker, for the life of the process, and never read.
 *
 * It also means WJC_SW_CLOSURE_MAX was a CUMULATIVE APPEND COUNT on the shipped path, not a closure
 * size: that is why it read 65,576 against wj_reg_n = 32,175, and why R267 addendum 12 saw it "sitting
 * AT the cap" of 4,096 almost immediately. Any conclusion drawn from its magnitude before this fix is
 * about how many admissions ran, not how big a closure is. The per-pass bound that actually truncates a
 * walk is wj_inst_budget, and WJC_INSTALL_BUDGET_OUT is the counter that reports it. */
static __thread int     *wj_clo_list;
static __thread int      wj_clo_cap;
static __thread int      wj_clo_n;

static void
wj_clo_ensure (int need)
{
	if (need <= wj_clo_cap)
		return;
	wj_clo_cap = wj_clo_cap ? wj_clo_cap * 2 : 1024;
	if (wj_clo_cap < need)
		wj_clo_cap = need;
	wj_clo_list = (int *) g_realloc (wj_clo_list, sizeof (int) * (gsize) wj_clo_cap);
	wj_thread_state_note ();
}
static __thread guint32 *wj_inst_stamp;
static __thread int      wj_inst_cap;
static __thread guint32  wj_inst_gen;
static __thread int      wj_inst_budget;

static void
wj_inst_stamp_ensure (int id)
{
	if (id < wj_inst_cap)
		return;
	{
		int ncap = wj_inst_cap ? wj_inst_cap : 1024;
		while (id >= ncap) ncap *= 2;
		wj_inst_stamp = (guint32 *) g_realloc (wj_inst_stamp, sizeof (guint32) * (gsize) ncap);
		memset (wj_inst_stamp + wj_inst_cap, 0, sizeof (guint32) * (gsize) (ncap - wj_inst_cap));
		wj_inst_cap = ncap;
		wj_thread_state_note ();
	}
}

/*
 * Install a descriptor AND EVERYTHING IT CAN REACH, on this worker, without admitting anything.
 *
 * wj_admit_install_only alone was not enough, and the way it failed is worth keeping: installing a module
 * whose own dependencies are still absent does not remove the trap, it moves it one level down. MEASURED --
 * `function signature mismatch` went 20 per boot to 2, and the survivors were a `call_indirect` INSIDE a
 * freshly installed `wasmjit-batch[16]` rather than its entry thunk.
 *
 * The closure is what the invariant actually needs: every f-slot reachable from a method that is about to
 * go live must hold a real function. Order within the closure is irrelevant -- since method imports were
 * removed nothing binds at instantiation -- so this is a plain DFS with a stamp to break cycles, and a
 * cycle member simply gets installed by its own frame.
 *
 * Best effort by construction: a failure to install one member is reported by the caller, and the budget
 * bound means a pathologically large closure stops rather than recursing forever. Both leave the caller to
 * fail admission, which is the safe direction.
 */
static gboolean wj_install_closure (int desc_id);
static inline void wj_stack_probe (void);

static gboolean
wj_install_closure_rec (int desc_id)
{
	WjRegEntry *re;
	gboolean ok = TRUE;
	int i;

	if (desc_id <= 0)
		return FALSE;
	wj_inst_stamp_ensure (desc_id + 1);
	if (wj_inst_stamp [desc_id] == wj_inst_gen)
		return TRUE;                     /* already handled in this pass (or on the stack: a cycle) */
	/* CHARGE THE BUDGET FOR DISTINCT NODES ONLY. The decrement used to sit above the stamp test, so every
	 * REVISIT burned budget too -- and a diamond-shaped dependency graph revisits constantly, so the walk
	 * gave up far below its nominal closure size. The cap means "how big a closure may be", not "how many
	 * edges may be traversed". */
	if (wj_inst_budget-- <= 0) {
		mono_wasm_jit_counters [WJC_INSTALL_BUDGET_OUT]++;
		return FALSE;
	}
	wj_inst_stamp [desc_id] = wj_inst_gen;
	mono_wasm_jit_counters [WJC_WALK_NODES]++;
	/* Collect the closure as it is stamped, so the publish pass can enumerate exactly what was
	 * installed. Bounded by the same budget that bounds the walk. */
	wj_clo_ensure (wj_clo_n + 1);
	wj_clo_list [wj_clo_n++] = desc_id;
	if (wj_clo_n > (int) mono_wasm_jit_counters [WJC_SW_CLOSURE_MAX])
		mono_wasm_jit_counters [WJC_SW_CLOSURE_MAX] = wj_clo_n;
	re = wj_reg_at (desc_id - 1);
	if (!re)
		return FALSE;
	/* R320: ONE reading of {batch, bytes, len, depset} for this node -- the closure walked below is the closure of
	 * the bytes installed at the end, or the pass refuses (transient: the next pass retries a settled entry). */
	WjBatchDesc *snap_b = NULL;
	void *snap_bytes = NULL;
	int snap_len = 0;
	WjDepSet *snap_ds = NULL;
	guint32 snap_payload = 0;
	if (!wj_pub_snapshot2 (re, &snap_b, &snap_bytes, &snap_len, &snap_ds, &snap_payload)) {
		mono_wasm_jit_counters [WJC_ADMIT_PAYLOAD_TORN]++;
		return FALSE;
	}
	{
		WjDepSet *ds = snap_ds;
		for (i = 0; ds && i < ds->n; ++i) {
			int d;
			if (wj_lazy_is_pool_slot (ds->slot [i]) && !wj_lazy_dep_needs_real (ds->slot [i])) {   /* Phase 5: the stub (invariant 1) */
				if (!wj_lazy_dep_ok (ds->slot [i]))
					ok = FALSE;
				continue;
			}
			d = wj_desc_for_fslot (ds->slot [i]);
			if (d > 0 && !wj_install_closure (d))
				ok = FALSE;
		}
	}
	/* THE BATCH IS THE UNIT, AT EVERY LEVEL -- not just at the root.
	 *
	 * Installing this descriptor instantiates its whole module, which makes ALL n members callable; there
	 * is no way to bring up one member alone. So every member's dependency closure must be installed too,
	 * and that obligation is RECURSIVE: it applies wherever a batch is encountered in the walk, not only
	 * where the walk started. Seeding only from the root's batch left exactly this hole -- a dep in
	 * ANOTHER group was installed, its whole module went callable, and the siblings that were not
	 * themselves dependencies had their own deps skipped.
	 *
	 * Observed as: batch[8] entry -> (f-slot) batch[2].JsonObject:.ctor -> (module-local)
	 * batch[2].LinkedTreeMap:.ctor -> trap. LinkedTreeMap became callable on JsonObject's closure alone.
	 *
	 * Terminates because every member is stamped on entry, so each descriptor is walked once per pass. */
	{
		WjBatchDesc *mb = snap_b;             /* one snapshot (R320) -- see WJC_ADMIT_BATCH_SWAPPED */
		if (mb) {
			int bi;
			mono_wasm_jit_counters [WJC_WALK_BATCH_EXPAND]++;
			for (bi = 0; bi < mb->n; ++bi) {
				int m = mb->desc [bi];
				if (m > 0 && m != desc_id && !wj_install_closure (m))
					ok = FALSE;
			}
		}
	}
	if (!wj_admit_install_only (desc_id, re, snap_b, snap_bytes, snap_len, snap_payload))
		ok = FALSE;
	return ok;
}

/* ---- MONO_WASM_JIT_ADMIT_WALK (plan abstract-hatching-stearns A0) ----
 *
 * Bit 1: the same walk as wj_install_closure_rec -- the same stamp, budget, closure list, snapshot, dependency and
 * sibling order, install after a node's dependencies and siblings -- on an explicit per-thread heap stack. The C
 * stack stays flat whatever the closure's depth. */
typedef struct {
	int          desc_id;
	int          phase;        /* 0 dependencies, 1 batch siblings, 2 install */
	int          i;            /* the next dependency / sibling index */
	gboolean     ok;
	WjRegEntry  *re;
	WjBatchDesc *snap_b;       /* R320: one reading of {batch, bytes, len, depset, payload} per node */
	void        *snap_bytes;
	int          snap_len;
	WjDepSet    *snap_ds;
	guint32      snap_payload;
} WjWalkFrame;
static __thread WjWalkFrame *wj_walk_stack;
static __thread int          wj_walk_cap;
static __thread int          wj_walk_sp;
static __thread int          wj_walk_rdepth;   /* bit 1 clear: the recursion's current depth */

/* Bit 2: which batches this generation has expanded. Open addressing keyed by the WjBatchDesc pointer (never
 * dereferenced; a WjBatchDesc is never freed, so a pointer names one framing for the life of the process). An entry
 * from an older generation reads as empty, so nothing is cleared between walks. */
typedef struct { WjBatchDesc *b; guint32 gen; } WjWalkMark;
static __thread WjWalkMark *wj_walk_marks;
static __thread int         wj_walk_marks_cap;   /* a power of two */
static __thread int         wj_walk_marks_n;     /* entries of wj_walk_marks_gen */
static __thread guint32     wj_walk_marks_gen;

/* Bit 4: a top-level admission owns one walk generation and one budget; every rooted walk inside it continues them.
 * The timing fields run at every knob value. */
static __thread int    wj_walk_epoch_open;
static __thread int    wj_walk_epoch_timing;
static __thread double wj_walk_epoch_t0;

static void
wj_inst_gen_next (void)
{
	if (++wj_inst_gen == 0) {
		memset (wj_inst_stamp, 0, sizeof (guint32) * (gsize) wj_inst_cap);
		if (wj_walk_marks)
			memset (wj_walk_marks, 0, sizeof (WjWalkMark) * (gsize) wj_walk_marks_cap);
		wj_walk_marks_n = 0;
		wj_inst_gen = 1;
	}
}

static void
wj_walk_ensure (int need)
{
	int ncap;
	if (need <= wj_walk_cap)
		return;
	ncap = wj_walk_cap ? wj_walk_cap * 2 : 256;
	while (ncap < need)
		ncap *= 2;
	wj_walk_stack = (WjWalkFrame *) g_realloc (wj_walk_stack, sizeof (WjWalkFrame) * (gsize) ncap);
	wj_walk_cap = ncap;
	wj_thread_state_note ();
}

/* Insert `b` (known absent, room known) into the current generation. */
static void
wj_walk_mark_put (WjBatchDesc *b)
{
	int mask = wj_walk_marks_cap - 1;
	int i = (int) (((guint32) ((gsize) b >> 3) * 2654435761u) & (guint32) mask);
	while (wj_walk_marks [i].b && wj_walk_marks [i].gen == wj_inst_gen)
		i = (i + 1) & mask;
	wj_walk_marks [i].b = b;
	wj_walk_marks [i].gen = wj_inst_gen;
	wj_walk_marks_n++;
}

/* TRUE (and marks it) when this generation has not expanded `b` yet. Within one generation entries are only ever
 * added, so a key's probe sequence never crosses an older entry before reaching it. */
static gboolean
wj_walk_mark_batch (WjBatchDesc *b)
{
	int i, mask;
	if (wj_walk_marks_gen != wj_inst_gen) {
		wj_walk_marks_gen = wj_inst_gen;
		wj_walk_marks_n = 0;
	}
	if ((wj_walk_marks_n + 1) * 2 > wj_walk_marks_cap) {
		int ocap = wj_walk_marks_cap;
		WjWalkMark *old = wj_walk_marks;
		wj_walk_marks_cap = ocap ? ocap * 2 : 256;
		wj_walk_marks = g_new0 (WjWalkMark, wj_walk_marks_cap);
		wj_walk_marks_n = 0;
		for (i = 0; i < ocap; ++i)
			if (old [i].b && old [i].gen == wj_inst_gen)
				wj_walk_mark_put (old [i].b);
		g_free (old);
		wj_thread_state_note ();
	}
	mask = wj_walk_marks_cap - 1;
	for (i = (int) (((guint32) ((gsize) b >> 3) * 2654435761u) & (guint32) mask); ; i = (i + 1) & mask) {
		WjWalkMark *m = &wj_walk_marks [i];
		if (!m->b || m->gen != wj_inst_gen) {
			m->b = b;
			m->gen = wj_inst_gen;
			wj_walk_marks_n++;
			return TRUE;
		}
		if (m->b == b)
			return FALSE;
	}
}

/* Enter one node: wj_install_closure_rec up to its first child. 1 = pushed (the loop walks it); 0 = finished here,
 * with its result in *res. */
static int
wj_walk_enter (int desc_id, gboolean *res)
{
	WjRegEntry *re;
	WjWalkFrame *f;

	if (desc_id <= 0) {
		*res = FALSE;
		return 0;
	}
	wj_inst_stamp_ensure (desc_id + 1);
	if (wj_inst_stamp [desc_id] == wj_inst_gen) {
		*res = TRUE;                     /* already handled in this generation (or on the stack: a cycle) */
		return 0;
	}
	if (wj_inst_budget-- <= 0) {         /* distinct nodes only, as in the recursive walk */
		mono_wasm_jit_counters [WJC_INSTALL_BUDGET_OUT]++;
		*res = FALSE;
		return 0;
	}
	wj_inst_stamp [desc_id] = wj_inst_gen;
	mono_wasm_jit_counters [WJC_WALK_NODES]++;
	wj_clo_ensure (wj_clo_n + 1);
	wj_clo_list [wj_clo_n++] = desc_id;
	if (wj_clo_n > (int) mono_wasm_jit_counters [WJC_SW_CLOSURE_MAX])
		mono_wasm_jit_counters [WJC_SW_CLOSURE_MAX] = wj_clo_n;
	re = wj_reg_at (desc_id - 1);
	if (!re) {
		*res = FALSE;
		return 0;
	}
	wj_walk_ensure (wj_walk_sp + 1);
	f = &wj_walk_stack [wj_walk_sp];
	f->snap_b = NULL;
	f->snap_bytes = NULL;
	f->snap_len = 0;
	f->snap_ds = NULL;
	f->snap_payload = 0;
	if (!wj_pub_snapshot2 (re, &f->snap_b, &f->snap_bytes, &f->snap_len, &f->snap_ds, &f->snap_payload)) {
		mono_wasm_jit_counters [WJC_ADMIT_PAYLOAD_TORN]++;
		*res = FALSE;
		return 0;
	}
	f->desc_id = desc_id;
	f->phase = 0;
	f->i = 0;
	f->ok = TRUE;
	f->re = re;
	++wj_walk_sp;
	if (wj_walk_sp > (int) mono_wasm_jit_counters [WJC_WALK_DEPTH_MAX])
		mono_wasm_jit_counters [WJC_WALK_DEPTH_MAX] = wj_walk_sp;
	return 1;
}

/* MONO_WASM_JIT_WALK_POLL_MS (M78): a walk over a large group's closure ran 0.4-2 s without answering a GC suspend (it answered only
 * at the next instantiate's GC-safe entry), stalling every thread's stop-the-world. Every 256 nodes, once that many ms have passed,
 * pass through the same GC-safe bracket the instantiates use: the walk is already suspendable there, and the drain run on leaving it
 * refuses to nest inside a walk (RV_DRAIN_IN_ADMIT). Called per node by both walks, the iterative one (MONO_WASM_JIT_ADMIT_WALK bit
 * 1) and the recursive one (bit 1 clear; the default when this was written, and a first build that polled only the iterative
 * walk read gc_polls=0). */
static inline void
wj_walk_gc_poll (void)
{
	extern int mono_wasm_jit_walk_poll_ms;
	static __thread int wj_walk_poll_n;
	static __thread gint64 wj_walk_poll_at;
	if (mono_wasm_jit_walk_poll_ms > 0 && G_UNLIKELY ((++wj_walk_poll_n & 255) == 0)) {
		gint64 now = mono_msec_ticks ();
		if (now - wj_walk_poll_at >= mono_wasm_jit_walk_poll_ms) {
			wj_walk_poll_at = now;
			WJ_JS_BLOCKING_BEGIN (__wj_wcookie, __wj_wsd, __wj_wentered);
			WJ_JS_BLOCKING_END (__wj_wcookie, __wj_wsd, __wj_wentered);
			mono_wasm_jit_counters [WJC_WALK_GC_POLLS]++;
		}
	}
}

/* MONO_WASM_JIT_DRAIN_HOT: may the walk leave DEPENDENCY `d` on the body in its slots instead of entering it? Yes when this
 * pthread kept that body for a non-prompt publication (wj_desc_dfr, set by wj_drain_defer), its slots still hold it, and
 * the walk has not entered `d` in this generation, as admission's own recursion does through admit's fast path (a kept
 * body's generation is recorded as seen). This walk is admission's cycle break (and SINGLE_WRITER's): without the test it
 * installed the new group of every kept dependency it reached (63,052 edges left in one desktop run, kN1, 2026-12-20).
 * Sound because the kept body is a correct body of the same method (WJ_RV_PROMPT's argument) whose own closure was installed
 * when it was admitted, and because it is asked only for dependency edges: a batch's sibling expansion never asks, and the
 * node is not stamped, so if the walk does install `d`'s group (it reached a member that has no body here), that group's
 * expansion still enters `d` and walks the new body's dependencies before the walk ends. Only the iterative walk
 * (MONO_WASM_JIT_ADMIT_WALK bit 1) asks. */
static gboolean
wj_walk_keep_deferred (int d)
{
	extern gint64 mono_wasm_jit_drain_n [10];
	WjRegEntry *re;
	if (d <= 0 || d >= wj_desc_state_cap || !wj_desc_dfr [d])
		return FALSE;
	wj_inst_stamp_ensure (d + 1);
	if (wj_inst_stamp [d] == wj_inst_gen)
		return FALSE;                    /* entered already: wj_walk_enter answers from the stamp */
	re = wj_reg_at (d - 1);
	if (!re || re->orphaned || re->hooked || !wj_slot_is_installed (re->e) || !wj_slot_is_installed (re->f))
		return FALSE;
	mono_atomic_inc_i64 (&mono_wasm_jit_drain_n [8]);
	return TRUE;
}

static gboolean
wj_install_closure_iter (int root)
{
	const int base = wj_walk_sp;   /* a nested walk (none is known) keeps the frames below it */
	gboolean res = FALSE;

	wj_stack_probe ();
	if (!wj_walk_enter (root, &res))
		return res;
	while (wj_walk_sp > base) {
		WjWalkFrame *f;
		int child = 0;
		wj_walk_gc_poll ();
		f = &wj_walk_stack [wj_walk_sp - 1];

		if (f->phase == 0) {
			WjDepSet *ds = f->snap_ds;
			while (ds && f->i < ds->n) {
				int slot = ds->slot [f->i++];
				if (wj_lazy_is_pool_slot (slot) && !wj_lazy_dep_needs_real (slot)) {   /* Phase 5: the stub (invariant 1) */
					if (!wj_lazy_dep_ok (slot))
						f->ok = FALSE;
					continue;
				}
				child = wj_desc_for_fslot (slot);
				if (child > 0 && wj_walk_keep_deferred (child))
					child = 0;               /* satisfied by the body this thread kept */
				if (child > 0)
					break;
				child = 0;
			}
			if (!child) {
				f->phase = 1;
				f->i = 0;
				if (f->snap_b) {
					if ((mono_wasm_jit_admit_walk & 2) && !wj_walk_mark_batch (f->snap_b)) {
						f->i = f->snap_b->n;    /* every sibling is stamped or on the walk already */
						mono_wasm_jit_counters [WJC_WALK_BATCH_SKIP]++;
					} else {
						mono_wasm_jit_counters [WJC_WALK_BATCH_EXPAND]++;
					}
				}
			}
		}
		if (!child && f->phase == 1) {
			WjBatchDesc *mb = f->snap_b;
			while (mb && f->i < mb->n) {
				int m = mb->desc [f->i++];
				if (m > 0 && m != f->desc_id) {
					child = m;
					break;
				}
			}
			if (!child)
				f->phase = 2;
		}
		if (child) {
			gboolean cres = TRUE;
			/* may grow (move) the stack: f is not used after this */
			if (!wj_walk_enter (child, &cres) && !cres)
				wj_walk_stack [wj_walk_sp - 1].ok = FALSE;
			continue;
		}
		/* phase 2: install this node, pop, report to the parent */
		{
			gboolean ok = f->ok;
			if (!wj_admit_install_only (f->desc_id, f->re, f->snap_b, f->snap_bytes, f->snap_len, f->snap_payload))
				ok = FALSE;
			--wj_walk_sp;
			if (wj_walk_sp > base) {
				if (!ok)
					wj_walk_stack [wj_walk_sp - 1].ok = FALSE;
			} else {
				res = ok;
			}
		}
	}
	return res;
}

static gboolean
wj_install_closure (int desc_id)
{
	gboolean r;
	if (mono_wasm_jit_admit_walk & 1)
		return wj_install_closure_iter (desc_id);
	wj_walk_gc_poll ();   /* the recursive walk's per-node entry */
	if (++wj_walk_rdepth > (int) mono_wasm_jit_counters [WJC_WALK_DEPTH_MAX])
		mono_wasm_jit_counters [WJC_WALK_DEPTH_MAX] = wj_walk_rdepth;
	wj_stack_probe ();
	r = wj_install_closure_rec (desc_id);
	--wj_walk_rdepth;
	return r;
}

/* Called by wj_admit_impl at depth 0 on its slow path, and ended by mono_wasm_jit_admit when that returns. */
static void
wj_walk_epoch_begin (void)
{
	wj_walk_epoch_timing = 1;
	wj_walk_epoch_t0 = emscripten_get_now ();
	if (mono_wasm_jit_admit_walk & 4) {
		wj_inst_gen_next ();
		wj_inst_budget = wj_reg_n + WJ_INSTALL_SLACK;
		wj_clo_n = 0;
		wj_walk_epoch_open = 1;
		mono_wasm_jit_counters [WJC_WALK_EPOCHS]++;
	}
}

static void
wj_walk_epoch_end (void)
{
	gint64 us = (gint64) ((emscripten_get_now () - wj_walk_epoch_t0) * 1000.0);
	if (us > mono_wasm_jit_counters [WJC_WALK_EPOCH_US_MAX])
		mono_wasm_jit_counters [WJC_WALK_EPOCH_US_MAX] = us;
	wj_walk_epoch_timing = 0;
	wj_walk_epoch_open = 0;
}

/* Did this install pass hold a coop-suspend off? The walk has no safepoint poll and is entered FROM
 * mono_wasm_jit_safepoint_poll (via the rendezvous drain), so the thread has already satisfied its GC
 * check for the pass before the walk starts; a suspend requested during the walk is therefore not
 * serviced until the next back-edge. Counting the condition is far more sensitive than counting the
 * stall it can cause -- the same argument WJC_JITMM_UNINIT is written on. */
static void
wj_walk_note_gc_pending (void)
{
	extern volatile size_t mono_polling_required;
	if (mono_polling_required & 1)   /* MONO_POLLING_GC; the other bit is the hook doorbell (H6) */
		mono_wasm_jit_counters [WJC_ADMIT_WALK_GC_PENDING]++;
}

/* The cycle break's walk. Inside a bit-4 epoch it continues the admission's generation: a descriptor an earlier
 * walk of the same admission entered is not walked again (that walk completed, and its failure would have failed the
 * admission). Otherwise a fresh generation and budget, as before. */
static gboolean
wj_install_closure_root (int desc_id, WjRegEntry *re)
{
	(void) re;
	mono_wasm_jit_counters [WJC_WALK_PASSES]++;
	wj_inst_stamp_ensure (desc_id + 1);
	if (wj_walk_epoch_open) {
		mono_wasm_jit_counters [WJC_WALK_EPOCH_REUSE]++;
	} else {
		wj_inst_gen_next ();
		wj_inst_budget = wj_reg_n + WJ_INSTALL_SLACK;
		wj_clo_n = 0;
	}
	{
		gboolean r = wj_install_closure (desc_id);
		wj_walk_note_gc_pending ();
		return r;
	}
}

/* Seed the walk from EVERY member of a batch, under ONE stamp generation and ONE budget.
 *
 * Instantiating a batch module makes all n members callable at once -- there is no way to bring up one
 * member alone -- so publishing any of them requires the UNION of all n dependency closures to be
 * installed, not just the triggering member's. The recursive path said so explicitly ("admit the union of
 * all sibling dependency closures before publishing any sibling live") and walked every sibling's deps.
 *
 * Omitting that is what regressed the single writer on a configuration with zero traps: a sibling was
 * published on the strength of the ROOT's closure while its own dependency was never installed, and its
 * call_indirect hit the jiterpreter prefill. The trap stack showed caller and callee in the same batch
 * module (`wasmjit-batch[2]`, unparseSig -> forBasicType), which is that fault exactly. */
static gboolean
wj_install_closure_group (int desc_id, WjRegEntry *re)
{
	WjBatchDesc *ibatch = re->batch;      /* one snapshot -- see WJC_ADMIT_BATCH_SWAPPED */
	gboolean ok = TRUE;
	int i;

	if (!ibatch)
		return wj_install_closure_root (desc_id, re);

	mono_wasm_jit_counters [WJC_WALK_PASSES]++;
	wj_inst_stamp_ensure (desc_id + 1);
	wj_inst_gen_next ();
	wj_inst_budget = wj_reg_n + WJ_INSTALL_SLACK;
	wj_clo_n = 0;
	for (i = 0; i < ibatch->n; ++i) {
		int m = ibatch->desc [i];
		if (m > 0 && !wj_install_closure (m))
			ok = FALSE;
	}
	wj_walk_note_gc_pending ();
	return ok;
}
/* The f-slot signature is (body->param_types) -> body->ret_type, so the expected table arity IS
 * body->nparams. Accessor because WjBody is defined further down, with the assembler that owns it. */
static int wj_body_nparams (struct _WjBody *b);




/* ==================================================================================================
 * THE SINGLE WRITER  (MONO_WASM_JIT_SINGLE_WRITER, ships 0 until validated)
 *
 * R267: installation is not funnelled through the code that enforces the dependency invariant. FOUR
 * paths write this worker's table and only mono_wasm_jit_admit admits the closure first; the cycle break
 * installs WITHOUT the closure and returns 1 meaning "admitted", so "admitted" has two meanings. The
 * invariant "a live f-slot implies this worker installed it AND its whole transitive closure" is upheld
 * by convention across four installers, two liveness markers, a four-state machine, a per-descriptor
 * generation and a per-thread bitmap -- and this file records six leaks of that agreement (R151, R165,
 * R166 x3, and R262/R265/R266 today).
 *
 * THE OBSERVATION THAT MAKES THIS SMALL: INSTALL ORDER IS IRRELEVANT. Installing is writing table slots,
 * and slot writes are independent, so a dependency CYCLE does not obstruct installing both members. Only
 * PUBLICATION needs ordering, and "install the entire closure, then publish it" satisfies the invariant
 * with no topological sort, no SCC condensation and no install-only escape hatch. The cycle break exists
 * only because publication currently happens mid-DFS; remove that and it has no reason to exist.
 *
 * Consequences, each of which deletes a bug class rather than a bug:
 *   - no recursion through mono_wasm_jit_admit, so no VISITING state, so nothing for a generation bump to
 *     clear (R262) and no marker to leak (R265);
 *   - liveness is marked for the WHOLE closure before anything is published, so "live" can never precede
 *     "closure installed" -- R165's `state 2 with neither slot installed` is unrepresentable;
 *   - one batch snapshot per install (wj_admit_install_only already takes exactly one), so R266's tear
 *     has nowhere to happen.
 * ================================================================================================== */

/* Every check wj_admit_dependencies makes EXCEPT the recursive admit: the closure install has already
 * run, so this only confirms that what is installed is the RIGHT thing. Same counters, so the census
 * stays comparable across the knob. */
static gboolean
wj_verify_deps_installed (WjRegEntry *re)
{
	WjDepSet *ds = re->depset;
	int i;
	for (i = 0; ds && i < ds->n; ++i) {
		int dep_id = wj_desc_for_fslot (ds->slot [i]);
		WjRegEntry *dep = dep_id ? wj_reg_at (dep_id - 1) : NULL;
		gboolean ident_bad = ds->method [i] && dep &&
			dep->logical_method != ds->method [i] && dep->body_method != ds->method [i];
		if (ident_bad)
			mono_wasm_jit_counters [WJC_ABI_MISMATCH_IDENT]++;
		if (!dep_id || !dep || dep->f_sig_id != ds->sig [i] || ident_bad) {
			mono_wasm_jit_counters [!dep_id ? WJC_ABI_MISMATCH_UNREG
			                        : (!dep ? WJC_ABI_MISMATCH_CHUNK : WJC_ABI_MISMATCH_SIG)]++;
			return FALSE;
		}
		/* ADMISSION'S ACTUAL CONTRACT (R239): test the slot the CALLER BAKED, not dep->f, because a
		 * callee that re-registered leaves the baked slot stale and generated code calls the baked one. */
		if (!mono_wasm_jit_slot_live (ds->slot [i])) {
			if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_DEP_NOT_LIVE);
			return FALSE;
		}
	}
	return TRUE;
}

/* TIME-OF-USE VERIFICATION. See WJC_SWEEP_*: publish-time checking is provably insufficient here, so
 * re-check what was already published and find the descriptor that went bad after the fact. */
static __thread int wj_sweep_tick;

/* Does any dependency's SLOT hold a function whose arity differs from that dependency's own parameter
 * count? This is the only check here that looks at the table rather than at the registry's claims about
 * it, and it is the one a baked `call_indirect` actually depends on. */
static gboolean
wj_deps_arity_bad (WjRegEntry *re)
{
	WjDepSet *ds = re->depset;
	int i;
	for (i = 0; ds && i < ds->n; ++i) {
		int dep_id = wj_desc_for_fslot (ds->slot [i]);
		WjRegEntry *dep = dep_id ? wj_reg_at (dep_id - 1) : NULL;
		int len = -1, ok, want;
		want = wj_entry_nparams (dep);   /* -1 (no entry, or never a body) skips without probing, as a NULL body did before R531 */
		if (want < 0)
			continue;
		ok = mono_wasm_jit_eslot_probe (ds->slot [i], &len);
		if (ok && len != want)
			return TRUE;
	}
	return FALSE;
}

static void
wj_sweep_published (void)
{
	int d, cap;
	if (G_LIKELY (!mono_wasm_jit_sweep))
		return;
	if (++wj_sweep_tick < mono_wasm_jit_sweep)
		return;
	wj_sweep_tick = 0;
	/* BOUND THE DIAGNOSTIC. Each sweep is O(registered) and it ran 33,785 times in one run -- about a
	 * billion dependency checks -- which made the instrument a leading cause of the stalls it was hired to
	 * explain. A few hundred sweeps sample the same states; the reports repeat identically anyway. */
	if (mono_wasm_jit_counters [WJC_SWEEP_RUNS] > 300)
		return;
	mono_wasm_jit_counters [WJC_SWEEP_RUNS]++;
	/* COUNTERS THAT SURVIVE A STALL.
	 *
	 * mono_wasm_jit_dump_stats only runs at the end of a healthy run, so every configuration that WEDGES
	 * during boot -- which is every interesting one here -- has yielded no counters at all, four rounds
	 * running. Whether a fix even fired then cannot be read, and a fix whose catch counter is unread is
	 * indistinguishable from a guess that compiled. Printing the few that adjudicate re-emission from
	 * inside the sweep costs one line per sweep and is readable from a stalled run's log. */
	{
		static int _every = 0;
		if ((_every++ % 8) == 0)
			printf ("WASM_JIT_LIVE_COUNTERS4 reused=%lld orphaned=%lld admit_orphaned=%lld gen_moved=%lld sw_pub=%lld sw_vfail=%lld rv_forced=%lld sweep_runs=%lld\n",
				(long long) mono_wasm_jit_counters [WJC_FSLOT_REUSED],
				(long long) mono_wasm_jit_counters [WJC_FSLOT_ORPHANED],
				(long long) mono_wasm_jit_counters [WJC_ADMIT_ORPHANED],
				(long long) mono_wasm_jit_counters [WJC_ADMIT_GEN_MOVED_MIDWALK],
				(long long) mono_wasm_jit_counters [WJC_SW_PUBLISHED],
				(long long) mono_wasm_jit_counters [WJC_SW_VERIFY_FAIL],
				(long long) mono_wasm_jit_counters [WJC_RV_DRAIN_REFRESH_FORCED],
				(long long) mono_wasm_jit_counters [WJC_SWEEP_RUNS]);
	}
	cap = wj_desc_state_cap < wj_reg_n + 1 ? wj_desc_state_cap : wj_reg_n + 1;
	for (d = 1; d < cap; ++d) {
		WjRegEntry *re;
		if (wj_desc_state [d] != 2)
			continue;
		re = wj_reg_at (d - 1);
		if (!re)
			continue;
		/* A stale generation is not a fault: the cache is simply out of date and the next dispatch
		 * re-admits. Only descriptors this thread believes are CURRENT and CALLABLE are interesting. */
		if (wj_desc_generation [d] != re->generation)
			continue;
		if (!mono_wasm_jit_slot_live (re->e) || !mono_wasm_jit_slot_live (re->f)) {
			static int _n1 = 0;
			mono_wasm_jit_counters [WJC_SWEEP_SELF_DEAD]++;
			if (_n1++ < 20)
				printf ("WASM_JIT_SWEEP_SELF_DEAD desc=%d e=%d f=%d e_live=%d f_live=%d e_inst=%d f_inst=%d gen=%u\n",
					d, re->e, re->f, mono_wasm_jit_slot_live (re->e), mono_wasm_jit_slot_live (re->f),
					wj_slot_is_installed (re->e), wj_slot_is_installed (re->f), re->generation);
			continue;
		}
		if (!wj_verify_deps_installed (re)) {
			static int _n2 = 0;
			WjDepSet *ds = re->depset;
			int i;
			mono_wasm_jit_counters [WJC_SWEEP_DEP_BAD]++;
			if (_n2++ < 20) {
				printf ("WASM_JIT_SWEEP_DEP_BAD desc=%d gen=%u batch=%d ndeps=%d\n",
					d, re->generation, re->batch ? re->batch->n : 0, ds ? ds->n : 0);
				for (i = 0; ds && i < ds->n; ++i) {
					int dep_id = wj_desc_for_fslot (ds->slot [i]);
					WjRegEntry *dep = dep_id ? wj_reg_at (dep_id - 1) : NULL;
					if (!dep_id || !dep || dep->f_sig_id != ds->sig [i] ||
					    !mono_wasm_jit_slot_live (ds->slot [i]))
						/* `inst` vs `live` is THE distinction. They are two different bitmaps and live is a
						 * subset of installed: a slot can hold the right function (call works) while simply
						 * not being MARKED live, which is bookkeeping and cannot trap. Only inst=0 means
						 * the table really holds mono_jiterp_placeholder_jit_call. Printing live alone
						 * cannot tell a stale marking from a missing function. */
						{
						/* PROBE THE TABLE ITSELF. Everything else on this line is BOOKKEEPING -- what the
						 * registry says is installed and what signature it records. Nothing has yet
						 * compared the FUNCTION ACTUALLY IN THE SLOT against that claim, and a
						 * `function signature mismatch` on a baked call_indirect means exactly that the
						 * occupant's type differs from the caller's baked expectation. `arity` is the
						 * installed function's real parameter count, `want_ar` the dep's own nparams;
						 * arity 4 with want_ar != 4 is the jiterpreter prefill
						 * (mono_jiterp_placeholder_jit_call). */
						int probe_len = -1;
						int probe_ok = mono_wasm_jit_eslot_probe (ds->slot [i], &probe_len);
						int want_ar = dep ? wj_entry_nparams (dep) : -1;
						printf ("   dep[%d] slot=%d desc=%d live=%d inst=%d probe=%d arity=%d want_ar=%d want_sig=%u have_sig=%u dep_gen=%u dep_state=%d%s\n",
							i, ds->slot [i], dep_id, mono_wasm_jit_slot_live (ds->slot [i]),
							wj_slot_is_installed (ds->slot [i]), probe_ok, probe_len, want_ar,
							ds->sig [i], dep ? dep->f_sig_id : 0, dep ? dep->generation : 0,
							(dep_id > 0 && dep_id < wj_desc_state_cap) ? wj_desc_state [dep_id] : -1,
							(probe_len == 4 && want_ar != 4) ? "  <-- JITERPRETER PLACEHOLDER"
							: (probe_ok && want_ar >= 0 && probe_len != want_ar) ? "  <-- WRONG ARITY IN SLOT" : "");
						}
				}
			}
		}
	}
}

static int
wj_make_callable (int desc_id)
{
	WjRegEntry *re;
	int k;

	if (desc_id <= 0 || desc_id > wj_reg_n) {
		if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_BAD_ID);
		return 0;
	}
	wj_desc_state_ensure (desc_id + 1);
	mono_memory_barrier ();
	re = wj_reg_at (desc_id - 1);
	if (!re) {
		if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_NO_ENTRY);
		return 0;
	}
	/* AN ORPHANED DESCRIPTOR IS NEVER ADMISSIBLE AGAIN -- it no longer owns its f-slot, so instantiating
	 * its module would write the old body over the slot's current owner. This must come BEFORE the
	 * generation arm below: orphaning bumps the generation to invalidate every worker's cache, and that
	 * arm would otherwise reset state 3 -> 0 and walk straight into the re-admission this prevents. No
	 * per-thread state is needed because being slot-less is a process-wide, permanent fact. */
	if (G_UNLIKELY (re->orphaned)) {
		mono_wasm_jit_counters [WJC_ADMIT_ORPHANED]++;
		return 0;
	}
	/* The permfail bound is the one piece of the old state machine that must survive verbatim: without it
	 * a descriptor whose bytes will never instantiate is retried on every dispatch forever (R167:
	 * 959,405 refusals at 0.02 fps). */
	if (desc_id < wj_desc_state_cap && wj_desc_state [desc_id] == 3 &&
	    wj_desc_permfail [desc_id] >= WJ_PERMFAIL_MAX) {
		if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_PERMFAIL);
		return 0;
	}
#ifdef HOST_BROWSER
	/* Restore the guarded trampoline before the table underneath it changes; repatched per member below. */
	if (desc_id < wj_desc_state_cap && wj_desc_generation [desc_id] != re->generation && re->logical_imethod)
		mono_jiterp_wasm_jit_unpatch_interp_entry (re->logical_imethod, re->logical_method);
#endif

	/* wj_clo_n is reset by wj_install_closure_group / _root, next to the stamp and budget they also
	 * reset -- the pass is the unit, and the reset belongs with the rest of the per-pass state. */
	if (!wj_install_closure_group (desc_id, re)) {
		/* TRANSIENT BY CONSTRUCTION: either the 512 budget ran out or an instantiate failed. State 0, so
		 * the next dispatch retries -- and per R166 the retry is cheap because the instantiate itself is
		 * guarded by wj_slot_is_installed. */
		/* PERMANENT FAILURES MUST TERMINATE. The recursive path split its refusals: bad bytes set
		 * fail_perm, bumped wj_desc_permfail and landed at state 3, everything else at state 0. Losing
		 * that split routes a condition that can never clear into the retry path, which is R167
		 * (959,405 refusals at 0.02 fps) and R244 (14-23M/run). wj_install_closure does not report WHY it
		 * failed, so count consecutive failures per descriptor and promote at the same bound -- same
		 * terminal state, same cap, without plumbing the cause through the walk. */
		if (desc_id < wj_desc_state_cap) {
			if (wj_desc_permfail [desc_id] < 255)
				wj_desc_permfail [desc_id]++;
			wj_desc_state [desc_id] = (wj_desc_permfail [desc_id] >= WJ_PERMFAIL_MAX) ? 3 : 0;
		}
		mono_wasm_jit_counters [WJC_SW_INSTALL_FAIL]++;
		return 0;
	}

	/* PASS 1 -- LIVENESS FOR THE WHOLE CLOSURE, and only now that every install in it has completed.
	 * This ordering is the entire point: a dep's liveness is what pass 2 verifies, so marking must be
	 * global before any verification runs, and publication must follow both. */
	for (k = 0; k < wj_clo_n; ++k) {
		int d = wj_clo_list [k];
		WjRegEntry *dre = (d > 0 && d <= wj_reg_n) ? wj_reg_at (d - 1) : NULL;
		if (!dre)
			continue;
		wj_mark_slot_live (dre->e);
		wj_mark_slot_live (dre->f);
	}
	/* ...and the root's batch siblings, which the batch instantiate above wrote 2N slots for but which
	 * need not appear in the closure (a sibling is only in it if it is also a DEPENDENCY). Without this
	 * they fail pass 2's liveness test and never publish -- R166 measured that omission at 106,724,167
	 * vfbNotLive, because an unpublished sibling falls back to the interpreter on every virtual call. */
	if (re->batch) {
		WjBatchDesc *lbatch = re->batch;          /* one snapshot -- see WJC_ADMIT_BATCH_SWAPPED */
		int bi;
		for (bi = 0; bi < lbatch->n; ++bi) {
			wj_mark_slot_live (lbatch->e [bi]);
			wj_mark_slot_live (lbatch->f [bi]);
		}
	}

	/* PASS 1b -- VERIFY THE WHOLE CLOSURE, because the old path did.
	 *
	 * This is the step whose absence regressed a clean config twice. The recursive admit verified
	 * TRANSITIVELY: admit(R) -> admit(D) -> admit(E), and a sig or identity mismatch anywhere propagated
	 * a refusal all the way to the root, so R never became callable over a broken E. Verifying only the
	 * ROOT's own deps is one level deep, and one level is not enough -- R's dep D looks perfect (installed,
	 * live, right ABI) while D's own dep E is mismatched, so R publishes, R calls D, D call_indirects E
	 * and traps. Measured: re-emission OFF went sig 0 -> 4 with a stall, on a path that had been clean.
	 *
	 * VERIFY ALL, PUBLISH ONE. Those are different questions about different descriptors: installing the
	 * closure is a statement about the table, verifying it is a statement about ABI agreement across the
	 * whole reachable graph, and publishing is a statement about one descriptor's admissibility. The
	 * first cut conflated verify with publish in one direction (verified all, published all) and the
	 * second in the other (verified one, published one). */
	for (k = 0; k < wj_clo_n; ++k) {
		int d = wj_clo_list [k];
		WjRegEntry *dre = (d > 0 && d <= wj_reg_n) ? wj_reg_at (d - 1) : NULL;
		if (!dre)
			continue;
		if (!mono_wasm_jit_slot_live (dre->e) || !mono_wasm_jit_slot_live (dre->f) ||
		    !wj_verify_deps_installed (dre)) {
			/* Transient, and scoped to the ROOT exactly as the recursive refusal was: the next dispatch
			 * re-walks the closure, which R166 notes is cheap because the instantiate is guarded. */
			if (desc_id < wj_desc_state_cap)
				wj_desc_state [desc_id] = 0;
			mono_wasm_jit_counters [WJC_SW_VERIFY_FAIL]++;
			return 0;
		}
	}

	/* PASS 2 -- PUBLISH THE ROOT AND ITS BATCH SIBLINGS ONLY, never the whole closure.
	 *
	 * The first version of this published every closure member, and that REGRESSED a configuration that
	 * had zero traps: old path with re-emission off, sig 0 -> 4 plus a stall. Publishing a dependency is
	 * NOT the same as admitting it. wj_verify_deps_installed below tests liveness that pass 1 has just
	 * granted, so for an in-closure dep it is close to tautological and does not reproduce what the
	 * recursive admit actually checked before declaring a descriptor callable. Installing the closure is
	 * a statement about the TABLE; publishing is a statement about a descriptor's own admissibility, and
	 * only the root (plus the batch siblings that share its module, as the old path did) has had that
	 * established here.
	 *
	 * The ORDERING is what this refactor is for and it is unaffected: every install in the closure
	 * completes before anything is published, so no publication happens mid-walk and the install-only
	 * cycle break has nothing left to do. */
	{
	WjBatchDesc *pbatch = re->batch;              /* one snapshot */
	int pn = pbatch ? pbatch->n : 1, pi;
	for (pi = 0; pi < pn; ++pi) {
		/* Iterate the BATCH's own member list rather than filtering the closure, so a sibling that is
		 * not a dependency of the root is still published -- that is the old path's set exactly. */
		int d = pbatch ? pbatch->desc [pi] : desc_id;
		WjRegEntry *dre = (d > 0 && d <= wj_reg_n) ? wj_reg_at (d - 1) : NULL;
		if (!dre)
			continue;
		wj_desc_state_ensure (d + 1);
		if (d >= wj_desc_state_cap)
			continue;
		/* wj_mark_slot_live refuses an uninstalled slot SILENTLY (R151), so believe the bitmap, never the
		 * fact that we asked. */
		if (!mono_wasm_jit_slot_live (dre->e) || !mono_wasm_jit_slot_live (dre->f)) {
			wj_desc_state [d] = 0;
			continue;
		}
		if (!wj_verify_deps_installed (dre) || wj_deps_arity_bad (dre)) {
			wj_desc_state [d] = 0;
			continue;
		}
		wj_desc_state [d] = 2;
		/* DO NOT RE-READ THE GENERATION HERE. wj_admit_install_only already recorded the generation it
		 * actually installed, and re-reading would certify this worker against a generation whose depset
		 * it never walked -- a method re-emitted mid-walk replaces `depset` and `generation` together.
		 * Leaving the recorded value in place is self-healing: if it is behind, the next dispatch
		 * re-admits against the new depset. */
		if (wj_desc_generation [d] != dre->generation)
			mono_wasm_jit_counters [WJC_ADMIT_GEN_MOVED_MIDWALK]++;
		/* wj_admit_install_only already recorded the generation it installed; leave it. Skipping the write
		 * is correct HERE (unlike the old path above) precisely because the installer sets it. */
		mono_wasm_jit_counters [WJC_SW_PUBLISHED]++;
#ifdef HOST_BROWSER
		if (dre->logical_imethod)
			mono_jiterp_wasm_jit_patch_interp_entry (dre->logical_imethod);
#endif
	}
	}
	return (desc_id < wj_desc_state_cap && wj_desc_state [desc_id] == 2) ? 1 : 0;
}

/* H5: admission of a hooked descriptor -- the stub, never `bytes`. See WjRegEntry.hooked. */
static int
wj_hook_admit (int desc_id, WjRegEntry *re)
{
	guint32 gen = re->generation;
	wj_desc_state_ensure (desc_id + 1);
	if (!wj_hook_restub_local (re)) {
		mono_wasm_jit_counters [WJC_HOOK_ROUTE_FAIL]++;
		return 0;
	}
	wj_desc_state [desc_id] = 2;
	wj_desc_generation [desc_id] = gen;
	return 1;
}

/* H5: a hooked descriptor's own e/f pair (the re-emission broker pins the new body into it). 0 = not hooked. */
int mono_wasm_jit_desc_hooked_slots (int desc_id, int *e, int *f);
int
mono_wasm_jit_desc_hooked_slots (int desc_id, int *e, int *f)
{
	WjRegEntry *re = (desc_id > 0 && desc_id <= wj_reg_n) ? wj_reg_at (desc_id - 1) : NULL;
	if (!re || !re->hooked || re->e <= 0 || re->f <= 0)
		return 0;
	*e = re->e;
	*f = re->f;
	return 1;
}

/* H5: a group install wrote these f-slots; any whose descriptor is hooked must hold its stub instead. */
static void
wj_hook_restub_slots (const int *f_slots, int n)
{
	int i;
	for (i = 0; i < n; ++i) {
		int d = wj_desc_for_fslot (f_slots [i]);
		WjRegEntry *re = d > 0 ? wj_reg_at (d - 1) : NULL;
		if (re && re->f == f_slots [i] && G_UNLIKELY (re->hooked) && !wj_hook_restub_local (re))
			mono_wasm_jit_counters [WJC_HOOK_ROUTE_FAIL]++;
	}
}

static int
wj_admit_impl (int desc_id)
{
	WjRegEntry *re;
	WjBatchDesc *batch;
	int i;
	gboolean watch;
	gboolean instantiated_here = FALSE;   /* did THIS call write the table? see the sibling loop below */
	/* Is a failure below PERMANENT (state 3, this worker never retries) or TRANSIENT (state 0, the next
	 * dispatch retries)? Default transient. See the `fail:` label for why the old unconditional 3 was the
	 * single largest cost of co-location. */
	gboolean fail_perm = FALSE;
	guint32 gen_snapshot = 0;   /* re->generation as of BEFORE the dependency walk; see the publish below */
	char eb [512]; double ms = 0;
	if (desc_id <= 0 || desc_id > wj_reg_n) {
		if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_BAD_ID);
		return 0;
	}

	/* ALREADY-ADMITTED FAST PATH, hoisted above the ensure/fence/lookup below.
	 *
	 * This is called at every dispatch and the cached case is overwhelmingly the common one, yet reaching
	 * the cache check further down first paid a call (wj_desc_state_ensure), a full memory_barrier and a
	 * registry indirection. mono_wasm_jit_admit is 1125 instructions and 0.92% of the in-game profile;
	 * the fence in particular has no business on a hot dispatch path.
	 *
	 * Sound because wj_desc_state / wj_desc_generation / wj_desc_state_cap are all `__thread`: this reads
	 * only state THIS thread wrote when it admitted the descriptor, so no acquire fence is needed to
	 * observe it. The bounds test against the thread's own cap replaces what ensure() guaranteed, so the
	 * indexing stays in range when this thread has not grown the arrays yet.
	 *
	 * re->generation is shared and read without the fence, so it may be stale by one rebind. That is
	 * already the documented contract below: a generation mismatch invalidates only the local admission
	 * cache, and the previous instance stays valid for invocations already in flight. Being late to notice
	 * a rebind therefore costs nothing but a delayed re-admit on a later call. */
	if (desc_id < wj_desc_state_cap && wj_desc_state [desc_id] == 2) {
		WjRegEntry *fre = wj_reg_at (desc_id - 1);
		if (fre && wj_desc_generation [desc_id] == fre->generation)
			return 1;
	}

	/* THE FORK. Above is the shared fast path (a pure per-thread cache check, unchanged). Below is the
	 * ORIGINAL multi-installer path, kept so the refactor is an in-binary A/B rather than a one-way
	 * rewrite -- CLAUDE.md prefers a within-binary knob comparison to a cross-binary one, and this path
	 * carries every admission on the shipped config. Delete it once the single writer is proven. */
	if (G_UNLIKELY (mono_wasm_jit_sweep))
		wj_sweep_published ();
	if (G_UNLIKELY (mono_wasm_jit_single_writer))
		return wj_make_callable (desc_id);

	/* A0: the top-level slow path opens the admission's walk generation (MONO_WASM_JIT_ADMIT_WALK bit 4) and its
	 * timing at every knob value; mono_wasm_jit_admit closes both. */
	if (wj_admit_depth == 0 && !wj_walk_epoch_timing)
		wj_walk_epoch_begin ();
	wj_stack_probe ();
	wj_desc_state_ensure (desc_id + 1);
	mono_memory_barrier ();
	re = wj_reg_at (desc_id - 1);
	if (!re) {
		if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_NO_ENTRY);
		return 0;
	}
	/* AN ORPHANED DESCRIPTOR IS NEVER ADMISSIBLE AGAIN -- it no longer owns its f-slot, so instantiating
	 * its module would write the old body over the slot's current owner. This must come BEFORE the
	 * generation arm below: orphaning bumps the generation to invalidate every worker's cache, and that
	 * arm would otherwise reset state 3 -> 0 and walk straight into the re-admission this prevents. No
	 * per-thread state is needed because being slot-less is a process-wide, permanent fact. */
	if (G_UNLIKELY (re->orphaned)) {
		mono_wasm_jit_counters [WJC_ADMIT_ORPHANED]++;
		return 0;
	}
	/* H5: a hook is in force and its body is not compiled yet. The f-slot gets the stub (callers that call it run the
	 * hook in the interpreter); the e-slot stays not live, so admit_live answers 0 and dynamic dispatch takes the
	 * interpreter route too. No dependency walk: the stub calls nothing it has not resolved itself. */
	if (G_UNLIKELY (re->hooked))
		return wj_hook_admit (desc_id, re);
	gen_snapshot = re->generation;
	watch = mono_wasm_jit_watch && re->logical_method && re->logical_method->name &&
		strstr (re->logical_method->name, mono_wasm_jit_watch);
	if (watch)
		printf ("WASM_JIT_ADMIT_BEGIN desc=%d method=%s state=%d e=%d/live%d f=%d/live%d deps=%d\n",
			desc_id, re->logical_method->name, wj_desc_state [desc_id], re->e,
			mono_wasm_jit_slot_live (re->e), re->f, mono_wasm_jit_slot_live (re->f), re->depset ? re->depset->n : 0);
	/* A standalone descriptor may be rebound into an automatic batch after this worker admitted it.
	 * Generation mismatch invalidates only the local admission cache; the old instance remains valid
	 * for any invocation already in flight while this boundary overwrites the same e/f table slots. */
	if (wj_desc_state [desc_id] == 2 && wj_desc_generation [desc_id] == re->generation) {
		if (watch) printf ("WASM_JIT_ADMIT_CACHED desc=%d\n", desc_id);
		return 1;
	}
	if (wj_desc_generation [desc_id] != re->generation) {
#ifdef HOST_BROWSER
		/* A generated AOT adapter is guard-free after admission. Restore its guarded wrapper before
		 * replacing this worker's table slots with a newer batch generation, then repatch it below
		 * only after the new dependency union has been admitted. */
		if (re->logical_imethod)
				mono_jiterp_wasm_jit_unpatch_interp_entry (re->logical_imethod, re->logical_method);
#endif
		/* A NEW generation earns a fresh attempt -- unless this worker has already burned
		 * WJ_PERMFAIL_MAX of them on bytes that would not instantiate. See wj_desc_permfail.
		 *
		 * BUT NEVER CLEAR STATE 1. State 1 is not a cached verdict, it is "THIS thread is inside a DFS
		 * on this descriptor right now", and the cycle break below is the only thing standing between a
		 * cyclic depset and unbounded recursion. A generation change invalidates the admission CACHE
		 * (states 2 and 3); it says nothing about a walk in flight, and clearing the marker under one
		 * defeats the break: on the non-batch path wj_desc_generation is not written until the walk
		 * completes, so the mismatch persists, and every re-entry through a cycle edge cleared the
		 * marker, re-marked visiting, and descended again. That is R262's boot wedge -- a V8 `Maximum
		 * call stack size exceeded` whose stack is this function and wj_admit_dependencies alternating,
		 * on a workload whose measured admission depth with re-emission OFF is 22. Re-emission is the
		 * only thing that bumps a LIVE descriptor's generation while walks are in flight, which is why
		 * nothing else ever reached it. */
		if (wj_desc_state [desc_id] == 1 && wj_admit_depth > 0)
			mono_wasm_jit_counters [WJC_ADMIT_GEN_RESET_VISITING]++;
		else if (wj_desc_state [desc_id] != 3 || wj_desc_permfail [desc_id] < WJ_PERMFAIL_MAX)
			wj_desc_state [desc_id] = 0;
	}
	/* STATE 1 AT DEPTH 0 IS A LEAK, NOT A CYCLE. (This was built believing it was R264 wall 3's cause;
	 * WJC_ADMIT_STALE_VISITING then measured 0 while the trap still fired, so it is NOT that cause. It
	 * is kept as correct hygiene -- a leaked marker would be silent and permanent -- not as a fix.)
	 * The cycle break below is INSTALL-ONLY: it returns 1 without admitting the closure, which is correct
	 * for a real cycle (the in-flight walk above it will finish the job) and catastrophic for a stale
	 * marker (nothing will). A dependency then stays at mono_jiterp_placeholder_jit_call while its caller
	 * is live, and the emitted call_indirect traps with `function signature mismatch`. This thread is not
	 * in a DFS at depth 0, so no cycle through this descriptor is possible; the marker was leaked. */
	if (wj_desc_state [desc_id] == 1 && wj_admit_depth == 0) {
		mono_wasm_jit_counters [WJC_ADMIT_STALE_VISITING]++;
		wj_desc_state [desc_id] = 0;
	}
	if (wj_desc_state [desc_id] == 1) {
		/* Dependency cycle within this admission DFS. Break it -- but INSTALL first, because the caller
		 * about to go live will call_indirect this f-slot and generated indirect calls carry no liveness
		 * check. See wj_admit_install_only. */
		if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_CYCLE_BREAK_INSTALL);
		if (!wj_install_closure_root (desc_id, re)) {
			/* The ONLY refusal on this path that had no counter, and it is also the only one that
			 * returns while leaving wj_desc_state[desc_id] == 1. Everything else either counts itself
			 * or goes through `fail:`, which clears the visiting state for this descriptor and its
			 * batch siblings. Counted, not fixed, deliberately: whether state 1 is the right thing to
			 * leave behind here is a separate question from being able to see how often it happens.
			 *
			 * MEASURED ZERO ON FIRST READING, and unlike most zeros this one is INFORMATIVE, because its
			 * sibling proves the path runs: 2026-09-12, full Minecraft boot + worldgen + in-game,
			 * cycle_break_install = 2,513 with cycle_break_fail = 0. So the cycle break is common and
			 * wj_install_closure_root has never failed on this workload -- the uncounted route was
			 * harmless, which is a fact nobody could state before. Keep the counter: a zero next to a
			 * non-zero sibling distinguishes "cannot happen here" from "silently stopped happening",
			 * which a missing counter cannot. */
			if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_CYCLE_BREAK_FAIL);
			return 0;
		}
		return 1;
	}
	if (wj_desc_state [desc_id] == 3) {
		/* Split so the R167 bound is distinguishable from an ordinary permanent refusal. PERMFAIL means
		 * the generation reset above declined to clear state 3 because this worker has already burned
		 * WJ_PERMFAIL_MAX attempts on bytes that would not instantiate -- NON-ZERO HERE IS HEALTHY, it
		 * is the bound doing its job, and its absence is what R167 measured as 959,405 refusals at
		 * 0.02 fps. STATE3 is permanent refusal below the bound. */
		if (G_UNLIKELY (mono_wasm_jit_stats))
			mono_wasm_jit_count (wj_desc_permfail [desc_id] >= WJ_PERMFAIL_MAX
			                     ? WJC_ADMIT_PERMFAIL : WJC_ADMIT_STATE3);
		return 0;
	}
	wj_desc_state [desc_id] = 1;
	/* R320: the bytes and depset this admission uses, read in ONE consistent window. */
	void *snap_bytes = NULL;
	int snap_len = 0;
	WjDepSet *snap_ds = NULL;
	guint32 snap_payload = 0;
	if (!wj_pub_snapshot2 (re, &batch, &snap_bytes, &snap_len, &snap_ds, &snap_payload)) {
		mono_wasm_jit_counters [WJC_ADMIT_PAYLOAD_TORN]++;   /* ungated: a race catch; non-zero is healthy */
		batch = NULL;   /* no sibling was premarked yet: the fail path must not reset any */
		goto fail;
	}
	/* W1 C0 diagnostics only: what the generation-keyed install test would have decided (see the install test). */
	guint32 gen_before_premark = wj_desc_generation [desc_id];
	if (batch) {
		/* Instantiating any member installs every export, but that does NOT make every sibling
		 * dispatchable: each sibling can have different unchecked external call_indirect targets.
		 * Mark the complete generation visiting first (so intra-batch edges are DFS cycles), then
		 * admit the union of all sibling dependency closures before publishing any sibling live.
		 *
		 * The old code walked only the triggering member and then marked all siblings state=2. On a
		 * secondary worker, RealEmitOpCode became live through sibling DoEmit while its
		 * RuntimeILGenerator.Emit dependency was still the table placeholder, producing V8's
		 * "function signature mismatch" trap. */
		for (i = 0; i < batch->n; ++i) {
			int sibling = batch->desc [i];
			WjRegEntry *sre;
			if (sibling <= 0 || sibling > wj_reg_n || !(sre = wj_reg_at (sibling - 1)) ||
			    sre->batch != batch)
				goto fail;
			wj_desc_state_ensure (sibling + 1);
			/* Same rule as the standalone reset above: a sibling that is VISITING is an ancestor of
			 * the current walk, and clearing its marker defeats the cycle break identically. */
			if (wj_desc_generation [sibling] != batch->generation) {
				if (wj_desc_state [sibling] == 1 && wj_admit_depth > 0)
					mono_wasm_jit_counters [WJC_ADMIT_GEN_RESET_VISITING]++;
				else
					wj_desc_state [sibling] = 0;
			}
			if (wj_desc_state [sibling] == 3)
				goto fail;
			wj_desc_state [sibling] = 1;
			wj_desc_generation [sibling] = batch->generation;
		}
		for (i = 0; i < batch->n; ++i) {
			int sibling = batch->desc [i];
			WjRegEntry *sre = wj_reg_at (sibling - 1);
			WjBatchDesc *sb = NULL;
			void *sbytes = NULL;
			int slen = 0, r;
			WjDepSet *sds = NULL;
			/* R320: this member's depset must belong to THIS group generation -- the one whose bytes are installed below. */
			if (!wj_pub_snapshot (sre, &sb, &sbytes, &slen, &sds) || sb != batch) {
				mono_wasm_jit_counters [WJC_ADMIT_PAYLOAD_TORN]++;
				goto fail;
			}
			r = wj_admit_dependencies (sre, sds, sibling, watch && sibling == desc_id);
			if (!r)
				goto fail;
		}
	} else {
		int r = wj_admit_dependencies (re, snap_ds, desc_id, watch);
		if (!r)
			goto fail;
	}
	/* The compiling worker already installed this descriptor; other workers instantiate it once here.
	 * A batch member brings up the ENTIRE module (its exports are e<i>/f<i>, so there is no way to
	 * instantiate one member alone) — which also installs its siblings, so they skip this. */
	/* THE MODULE IN THIS PTHREAD'S SLOTS DECIDES (W1 C0), not the generation it last admitted. The generation test
	 * this replaces could not see a batch at all -- the premark above had already written batch->generation where
	 * it looked, so only the compiling worker ever ran a re-framed group (R399) -- and it re-instantiated unchanged
	 * bytes whenever a rendezvous re-minted their generation. A payload is the identity of the bytes themselves.
	 * The two counters say where the old test would have been wrong: ADOPT_SKIP = it would have certified a module
	 * not installed here (R399's class), ADOPT_REINST = it would have re-instantiated one that is. */
	gboolean need_inst = !snap_payload || wj_slot_payload_at (re->e) != snap_payload ||
	    wj_slot_payload_at (re->f) != snap_payload;
	{
		gboolean old_test = !wj_slot_is_installed (re->e) || !wj_slot_is_installed (re->f) ||
		    wj_desc_generation [desc_id] != re->generation || (batch && gen_before_premark != batch->generation);
		gboolean old_r399 = !wj_slot_is_installed (re->e) || !wj_slot_is_installed (re->f) ||
		    wj_desc_generation [desc_id] != re->generation;
		if (need_inst && !old_r399)
			mono_wasm_jit_counters [WJC_ADOPT_SKIP]++;
		if (!need_inst && old_test)
			mono_wasm_jit_counters [WJC_ADOPT_REINST]++;
	}
	if (need_inst) {
		instantiated_here = TRUE;
		eb [0] = 0;
		/* `batch`, NOT `re->batch`: the snapshot taken before the premark loop. Re-reading the pointer
		 * here is what let a concurrent re-frame pair one module's bytes with another's slot list. */
		if (batch) {
			extern int mono_wasm_jit_instantiate_batch_local (const int *e_slots, const int *f_slots, int n, const void *bytes, int len, char *errbuf, int errcap, double *out_ms, guint32 payload);
			if (!mono_wasm_jit_instantiate_batch_local (batch->e, batch->f, batch->n,
			                                            batch->bytes, batch->len, eb, (int) sizeof (eb), &ms, snap_payload)) {
				printf ("WASM_JIT_ADMIT_FAIL desc=%d (batch n=%d) e=%d f=%d : %s\n", desc_id, batch->n, re->e, re->f, eb);
				wj_vslow_explain (eb);
				fail_perm = TRUE;   /* a LinkError/CompileError on these bytes will not fix itself */
				goto fail;
			}
		} else if (wj_batch_raced (re, batch)) {
			/* THE SNAPSHOT WENT STALE. `batch` was read before `re->bytes`, and batch_bind publishes
			 * `re->batch` then (now) a fence then `re->bytes` -- so a reader in THIS order can still pair
			 * a stale NULL batch with already-batched bytes, and then instantiate a multi-export module
			 * through the single-method path, which looks up "e"/"f" that a batched module does not have.
			 *
			 * Re-reading `re->batch` after the bytes closes it: if the group is visible NOW, the bytes we
			 * were about to use may already be the shared module, so refuse and let the next dispatch
			 * retry against a settled entry. TRANSIENT by construction -- state 0, not fail_perm -- which
			 * is the whole difference from the failure this replaces, where ~23 admissions per run were
			 * marked PERMANENTLY bad on bytes that were merely read at the wrong moment. */
			if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (WJC_ADMIT_BATCH_RACED);
			goto fail;
		} else if (!mono_wasm_jit_instantiate_local (re->e, re->f, snap_bytes, snap_len, eb, (int) sizeof (eb), &ms, snap_payload)) {
			printf ("WASM_JIT_ADMIT_FAIL desc=%d e=%d f=%d : %s\n", desc_id, re->e, re->f, eb);
			wj_vslow_explain (eb);
			fail_perm = TRUE;   /* as above: bad bytes, not a transient ordering miss */
			/* A LinkError here should be impossible: admission refuses to instantiate until every
			 * IMPORTED slot is admitted on THIS worker. Dump what it actually saw -- "the slot is not in
			 * the import list", "it is and reported admitted", and "it is not in the dependency list
			 * either" need three different fixes and the message above distinguishes none of them. This
			 * print is what ended two rounds of wrong diagnosis; keep it. */
			{
				int k;
				WjDepSet *fds = re->depset;
				printf ("WASM_JIT_ADMIT_FAIL_DEPS desc=%d ndeps=%d deps[", desc_id, fds ? fds->n : 0);
				for (k = 0; fds && k < fds->n; ++k)
					printf ("%s%d/state%d/live%d", k ? " " : "", fds->slot [k],
						wj_desc_for_fslot (fds->slot [k]) > 0 &&
						wj_desc_for_fslot (fds->slot [k]) < wj_desc_state_cap
							? wj_desc_state [wj_desc_for_fslot (fds->slot [k])] : -1,
						mono_wasm_jit_slot_live (fds->slot [k]));
				printf ("] imports[");
				printf ("]\n");
			}
			goto fail;
		}
		/* Path tag only; the total is counted inside instantiate_*_local. This is THE per-worker path --
		 * already demand-driven at dispatch, so a high count here is not by itself removable waste. */
		wj_census_instantiated++;
		wj_census_inst_us += (gint64) (ms * 1000.0);
		mono_atomic_inc_i32 (&wj_census_inst_admit);
	}
	/* H5: with nothing instantiated here the group install's own restub did not run; a hooked member keeps its stub. */
	if (batch && !instantiated_here)
		wj_hook_restub_slots (batch->f, batch->n);
	/* H5: A HOOK THAT LANDED DURING THE INSTANTIATE. It ran GC-safe, where a hook's wait counts this thread as
	 * acknowledged, and the drain on the way back skipped this descriptor (its install was not recorded yet) -- so what
	 * was just installed is the body the hook displaced. Hand back the stub instead. */
	if (!batch && instantiated_here && G_UNLIKELY (re->hooked)) {
		gboolean ok = wj_hook_restub_local (re);
		if (!ok)
			mono_wasm_jit_counters [WJC_HOOK_ROUTE_FAIL]++;
		wj_desc_state [desc_id] = ok ? 2 : 0;
		if (ok)
			wj_desc_generation [desc_id] = gen_snapshot;
		return ok ? 1 : 0;
	}
	/* Publish dispatchability only after every unchecked direct dependency is admitted. */
	/* MONO_WASM_JIT_VERIFY_DEPS=1: test the invariant directly, at the only moment it matters -- just
	 * before this descriptor becomes callable.
	 *
	 * Every f-slot in re->deps is a `call_indirect` target of a body about to go live, and generated
	 * indirect calls carry no liveness check, so each must already hold a function of the RIGHT TYPE on
	 * this worker.
	 *
	 * COMPARE AGAINST THE DEP'S OWN ARITY, not against a constant. The first version of this check reused
	 * mono_wasm_jit_eslot_probe's verdict, which is written for E-slots -- always `(i32,i32)->void`, arity
	 * 2 -- and applied it to F-slots, whose arity is the method's own parameter count. It reported 40
	 * "failures" per boot at arity 0 and 1, i.e. perfectly healthy zero- and one-argument methods, and it
	 * reported exactly the same 40 on a PASSING boot. A diagnostic that fires identically whether the run
	 * fails or not is measuring nothing; that it did so was visible in the first run and should have been
	 * the end of it.
	 *
	 * The f signature is (body->param_types[nparams]) -> body->ret_type, so the expected arity is exactly
	 * body->nparams. A mismatch means the slot holds something else: the jiterpreter prefill
	 * (mono_jiterp_placeholder_jit_call, arity 4) or a recycled slot's new occupant. Both are the bug. */
	{
		extern int mono_wasm_jit_verify_deps;
		if (G_UNLIKELY (mono_wasm_jit_verify_deps)) {
			int di;
			WjDepSet *vds = batch ? re->depset : snap_ds;   /* R320: the set this admission walked */
			for (di = 0; vds && di < vds->n; ++di) {
				int dd = wj_desc_for_fslot (vds->slot [di]);
				WjRegEntry *dre = dd > 0 ? wj_reg_at (dd - 1) : NULL;
				int want = dre ? wj_entry_nparams (dre) : -1;
				int len = -1, pr = mono_wasm_jit_eslot_probe (vds->slot [di], &len);
				if (want < 0 || pr == 0 || len != want) {
					static int _n = 0;
					if (_n++ < 40)
						/* `sib` is THE question: consecutive descriptor ids look like batch siblings but are
						 * not proof. If the bad dep shares this entry's WjBatchDesc then an INTRA-GROUP call
						 * failed to resolve to `call <funcidx>` and stayed an indirect dep -- and the batch
						 * instantiate that installs all 2N sibling slots evidently did not run before this
						 * member published. If it does NOT share it, the callee is a separate group that
						 * mono_wasm_jit_admit returned 1 for without installing. Different bugs, same symptom. */
						printf ("WASM_JIT_DEP_BAD desc=%d dep_fslot=%d dep_desc=%d probe=%d arity=%d want=%d batch=%d sib=%d desc_gen=%u dep_gen=%u dep_state=%d inst_e=%d inst_f=%d dep_e=%d dep_f=%d%s\n",
							desc_id, vds->slot [di], dd, pr, len, want,
							re->batch ? re->batch->n : 0,
							(dre && re->batch && dre->batch == re->batch) ? 1 : 0,
							re->generation, dre ? dre->generation : 0,
							(dd > 0 && dd < wj_desc_state_cap) ? wj_desc_state [dd] : -1,
							dre ? wj_slot_is_installed (dre->e) : -1,
							dre ? wj_slot_is_installed (dre->f) : -1,
							dre ? dre->e : -1, dre ? dre->f : -1,
							(len == 4 && want != 4) ? "  <-- JITERPRETER PLACEHOLDER" : "");
				}
			}
		}
	}
	wj_mark_slot_live (re->e);
	wj_mark_slot_live (re->f);
	/* STATE 2 MUST NOT OUTRUN THE BITMAP.
	 *
	 * wj_mark_slot_live REFUSES to publish a slot this thread never installed (R151's publisher
	 * invariant) -- and it refuses SILENTLY, while `wj_desc_state = 2` was set unconditionally right
	 * after. The two then disagree about the same fact: the state machine says "admitted, safe to
	 * dispatch" and the liveness bitmap says "not live".
	 *
	 * That disagreement is load-bearing, because mono_wasm_jit_admit's fast path trusts the STATE:
	 *     if (wj_desc_state [desc_id] == 2 && generation matches) return 1;
	 * so a dependent's dep walk gets an immediate success for a descriptor whose slots were never
	 * written on this worker, publishes itself, and call_indirects mono_jiterp_placeholder_jit_call.
	 *
	 * MEASURED, with the deps probe (R165):
	 *   WASM_JIT_DEP_BAD desc=8623 dep_desc=8621 arity=4 want=0 sib=0 dep_state=2 inst_e=0 inst_f=0
	 * -- state 2 with neither slot installed, holding the prefill, in a group the dependent is not even
	 * a member of. This is R151's finding one level up: it fixed the bitmap and left the state machine
	 * free to contradict it.
	 *
	 * State 0 rather than 3: not being installed HERE yet is a per-worker, transient condition, and the
	 * next dispatch through this descriptor should retry rather than lose the method for the run. */
	if (!mono_wasm_jit_slot_live (re->e) || !mono_wasm_jit_slot_live (re->f)) {
		static int _nl = 0;
		if (G_UNLIKELY (mono_wasm_jit_verify_deps) && _nl++ < 20)
			printf ("WASM_JIT_PUBLISH_REFUSED desc=%d e=%d f=%d inst_e=%d inst_f=%d (slots not installed here)\n",
				desc_id, re->e, re->f, wj_slot_is_installed (re->e), wj_slot_is_installed (re->f));
		/* goto fail, NOT `return 0` after setting state 0 on desc_id alone. The batch loop above marked
		 * every SIBLING state 1 (visiting); returning here leaves them there for the life of the worker,
		 * and state 1 is the worst of the three states to be stuck in -- mono_wasm_jit_admit's cycle-break
		 * returns 1 for it while mono_wasm_jit_desc_admitted returns 0, so mono_wasm_jit_admit_live is
		 * permanently 0 and every virtual call to the method falls to the interp residual, silently and
		 * with no counter. `fail:` clears the whole generation. */
		goto fail;
	}
	wj_desc_state [desc_id] = 2;
	/* W1 C0 TRIPWIRE, must read 0: this descriptor is being certified while its slots hold another module. */
	if (G_UNLIKELY (wj_slot_payload_at (re->e) != snap_payload || wj_slot_payload_at (re->f) != snap_payload))
		mono_wasm_jit_counters [WJC_STALE_CERTIFIED]++;
	/* Publish the generation this admission WALKED, and publish it unconditionally.
	 *
	 * The first version of this skipped the write whenever the recorded value differed from
	 * `re->generation` -- which on a FIRST admission is always (recorded 0 vs a live generation), so no
	 * descriptor was ever cached and every dispatch re-admitted from scratch: `gen_moved` measured
	 * 6,140,331 in one run, R244's retry storm introduced wholesale. The snapshot is taken before the
	 * dependency walk, so it still cannot certify this worker against a generation whose depset it never
	 * walked; if the generation moved underneath, the recorded value is simply behind and the next
	 * dispatch re-admits. Counted, not skipped. */
	if (gen_snapshot != re->generation)
		mono_wasm_jit_counters [WJC_ADMIT_GEN_MOVED_MIDWALK]++;
	wj_desc_generation [desc_id] = gen_snapshot;
	/* MUST be the snapshot, not re->batch: the premark loop above validated membership against `batch`,
	 * so publishing from a different descriptor would mark liveness for a set this call never premarked
	 * and never instantiated. Counted, because a swap here is the race itself. */
	if (batch != re->batch)
		mono_wasm_jit_counters [WJC_ADMIT_BATCH_SWAPPED]++;
	if (batch) {
		/* THE PREMARK MUST ALWAYS BE UNDONE, AND `instantiated_here` USED TO GATE THE UNDOING.
		 *
		 * This loop was `if (re->batch && instantiated_here)`. The reasoning was about the LIVENESS
		 * BITMAP and it was right about that: marking siblings live after skipping the instantiate would
		 * publish slots this worker never wrote, so wj_mark_slot_live has to stay guarded. What the guard
		 * also skipped, wrongly, is the STATE assignment -- and the premark loop at the top of this
		 * function has by then set `wj_desc_state [sibling] = 1` for EVERY member of the batch.
		 *
		 * The instantiate above is conditional on `!wj_slot_is_installed (re->e) || ...`, so a worker that
		 * already installed these slots (admitting a different member of the same batch earlier) skips it,
		 * leaves instantiated_here FALSE, and returns with all n siblings still at state 1. State 1 is the
		 * one state that cannot recover on its own: mono_wasm_jit_admit's cycle-break returns 1 for it
		 * while mono_wasm_jit_desc_admitted requires 2, so mono_wasm_jit_admit_live is 0 for those methods
		 * for the life of the worker, and every virtual call to them goes to the interpreter. The old
		 * comment asserted the siblings "were already marked by whichever admission did instantiate";
		 * that holds for the bitmap and is false for the state, which THIS call just clobbered.
		 *
		 * MEASURED (R166): 106,724,167 vfbNotLive in a 120 s window with ADMIT_FAIL_PERM and
		 * ADMIT_FAIL_RETRY both 0 -- i.e. `fail:` never reached, admit() returning 1, desc_admitted()
		 * returning 0. Fixing the four `fail:` leaks first moved that number by 2.6%, because they were
		 * not the path being taken.
		 *
		 * So: always run the loop, and gate only the marking. On the skip path the bitmap is simply read
		 * rather than written, which is exactly the invariant the guard was protecting. */
		for (i = 0; i < batch->n; ++i) {
			int sibling = batch->desc [i];
			if (sibling <= 0)
				continue;
			wj_desc_state_ensure (sibling + 1);
			/* Same invariant as the self publish above, and this loop had it backwards: it set state 2
			 * BEFORE asking wj_mark_slot_live to publish liveness, so a sibling whose slots this worker
			 * never wrote was announced as admitted regardless of what the bitmap decided. Mark first,
			 * then believe the bitmap. */
			if (instantiated_here) {
				wj_mark_slot_live (batch->e [i]);
				wj_mark_slot_live (batch->f [i]);
			}
			if (!mono_wasm_jit_slot_live (batch->e [i]) || !mono_wasm_jit_slot_live (batch->f [i])) {
				/* Third leak of the same invariant: `continue` used to leave this sibling on the state 1
				 * set by the visiting loop. Put it back to 0 so the next dispatch retries it. */
				wj_desc_state [sibling] = 0;
				continue;
			}
			wj_desc_state [sibling] = 2;
			wj_desc_generation [sibling] = batch->generation;
#ifdef HOST_BROWSER
			/* Patch EVERY sibling, not just the descriptor that triggered this admission.
			 * mono_wasm_jit_batch_bind unpatches all n members before rebinding them (their e/f slots are
			 * reused by the new generation), so repatching only the triggering member strands the other
			 * n-1 on the guarded interp-entry trampoline for the rest of the process. At the batch sizes
			 * this planner produces (211 members on the jbox2d workload) that is the difference between
			 * ~0% and ~12% of steady-state cycles spent in interp_entry. */
			{
				WjRegEntry *sre = (sibling <= wj_reg_n) ? wj_reg_at (sibling - 1) : NULL;
				if (sre && sre->logical_imethod)
						mono_jiterp_wasm_jit_patch_interp_entry (sre->logical_imethod);
			}
#endif
		}
	}
#ifdef HOST_BROWSER
	/* The native/AOT vtable entry initially points at a guarded interp-entry trampoline. Admission is
	 * per worker, just like the function table, so this is the earliest point where THIS worker may
	 * replace it with the generated guard-free pointer-ABI -> scalar-ABI adapter. If the adapter has
	 * not crossed its own compilation threshold yet the TS side records nothing; its later install
	 * checks the already-live f-slot and completes the patch in the opposite ordering.
	 *
	 * Batched descriptors were already covered by the sibling loop above (desc_id is one of them). */
	if (!re->batch && re->logical_imethod)
			mono_jiterp_wasm_jit_patch_interp_entry (re->logical_imethod);
#endif
	if (watch) printf ("WASM_JIT_ADMIT_OK desc=%d e_live=%d f_live=%d\n", desc_id, mono_wasm_jit_slot_live (re->e), mono_wasm_jit_slot_live (re->f));
	return 1;
fail:
	/* STATE 3 IS PERMANENT, AND MOST FAILURES HERE ARE NOT.
	 *
	 * This label was reached by six `goto`s and answered all of them with 3 -- "this worker will never
	 * dispatch to these methods again". Only two deserve it (the instantiate calls: bad bytes stay bad).
	 * The rest are ORDERING misses -- a dependency not yet live on THIS worker, a sibling lookup racing a
	 * rebatch -- which the next dispatch would resolve.
	 *
	 * The scope is what made it expensive. A standalone descriptor condemns one method; a batch condemns
	 * all n members, because they share this label. So one transient dep miss anywhere in a 132-member
	 * group removed the whole group from that worker's JIT tier for the rest of the run.
	 *
	 * MEASURED (R166, 120 s plateau window, colocate_deps=1 vs control): vfbThresh -- a virtual call to a
	 * target with slot > 0 that nonetheless fell back to the interpreter -- 11,860 -> 109,624,991. Its
	 * three sub-counters summed to 1,399, i.e. 99.999% of the fallbacks were the uncounted `default:`
	 * arm, slot > 0 with admit_live == 0. Downstream: residual 8.1x, interpRouted 9.6x, invoke 13.5x,
	 * fastvcall 0.51x, and 85.99 ms/frame against a 53.09 ms control.
	 *
	 * State 0 also costs less when it IS a real failure: the retry re-walks the dep closure, which is
	 * cheap, and the instantiate is guarded by wj_slot_is_installed. */
	if (G_UNLIKELY (mono_wasm_jit_stats))
		mono_wasm_jit_count (fail_perm ? WJC_ADMIT_FAIL_PERM : WJC_ADMIT_FAIL_RETRY);
	if (fail_perm && desc_id > 0 && desc_id < wj_desc_state_cap && wj_desc_permfail [desc_id] < 255)
		wj_desc_permfail [desc_id]++;
	if (batch) {
		for (i = 0; i < batch->n; ++i) {
			int sibling = batch->desc [i];
			if (sibling <= 0 || sibling >= wj_desc_state_cap)
				continue;
			/* THE GENERATION GUARD LEAKED THE VISITING MARKER. This walk set state 1 on every sibling
			 * above; if a rebatch or a re-emission bumped the generation while the walk was running,
			 * the guard below stopped it being un-set and the sibling stayed VISITING FOREVER. That is
			 * survivable only as long as something else clears it -- which the generation reset used to
			 * do by accident, until R262 correctly stopped clearing in-flight markers. Then it became
			 * permanent, and a permanent state 1 routes every later admit into the install-only cycle
			 * break: admitted without its closure, dependency f-slot still the jiterpreter placeholder,
			 * and a signature-mismatch trap on the first call. That chain is REAL but is NOT what the
			 * observed trap is -- WJC_ADMIT_STALE_VISITING measured 0 while it still fired. Fixed anyway,
			 * because the leak itself is real: always un-mark a VISITING sibling.
			 * Only the PERMANENT verdict stays generation-scoped, because condemning a descriptor whose
			 * bytes someone else has since replaced is not this walk's call to make. */
			if (wj_desc_generation [sibling] == batch->generation)
				wj_desc_state [sibling] = fail_perm ? 3 : 0;
			else if (wj_desc_state [sibling] == 1)
				wj_desc_state [sibling] = 0;
		}
	} else {
		wj_desc_state [desc_id] = fail_perm ? 3 : 0;
	}
	return 0;
}

int
mono_wasm_jit_admit (int desc_id)
{
	int result;
	wj_reg_read_enter ();
	result = wj_admit_impl (desc_id);
	wj_reg_read_leave ();
	if (G_UNLIKELY (wj_walk_epoch_timing) && wj_admit_depth == 0)
		wj_walk_epoch_end ();
	return result;
}
#include "mini-wasm-publish.inc"
/*
 * GC-safe object references for JITted methods — C-STACK FRAMES.
 *
 * The JIT keeps vregs in wasm locals (registers) for speed, but wasm locals are NOT GC-scanned. So an
 * object reference held in a wasm local across a GC point (an allocation in a residual callee, a loop
 * safepoint, ...) would be collected or moved out from under the JITted method -> dangling ptr.
 *
 * Fix: each JITted method's reference (and address-taken) vregs live in a real stack frame on the
 * emscripten C stack (__stack_pointer), which sgen already scans CONSERVATIVELY for every thread —
 * the exact mechanism AOT'd LLVM code relies on for refs in C locals. This replaced a custom
 * per-thread "ref shadow stack" arena (mono_gc_register_root + enter/leave + zero-on-pop + balance
 * guards): with real frames, a popped/unwound frame falls below the SP and is simply no longer
 * scanned, and C++/wasm-EH landing pads restore the SP like every LLVM-compiled catch does — whatever
 * guarantee AOT frames have, JIT frames inherit by construction.
 *
 * Frame layout (stack grows DOWN; entry_sp is the SP at method entry):
 *   entry_sp                                  <- restored at every exit (global.set of s.p)
 *     ref slots   [refbase + slot*4)          <- refbase = frame base; zeroed in the prologue
 *     addr slots  [addrbase + offset)         <- addrbase = refbase + align8(nrefslots*4)
 *   frame = align16(entry_sp - framebytes)    <- the new __stack_pointer after the prologue
 * SP access from JITted code uses the imported __stack_pointer wasm global (s.p, global 0):
 * global.get/set 0 for the entry-SP capture and frame save/restore. The main module exports
 * __stack_pointer (-Wl,--export=__stack_pointer) and the instantiation passes it as s.p.
 *
 * PIN-PRESSURE / PERF LEVERS on top of the base model (each env-gated, see the flags below; all
 * three mirror or extend what LLVM AOT does with its gc_pin alloca in mini-llvm.c emit_gc_pin):
 *   - MONO_WASM_JIT_REF_WT (write-through): the wasm LOCAL is the ref vreg's value home and the
 *     frame slot is only a def-mirrored pin copy — reads become local.get (AOT parity; AOT keeps
 *     refs in SSA registers and volatile-stores each def into the scanned alloca).
 *   - MONO_WASM_JIT_SLOTLIVE (slot elision): only refs a GC can actually OBSERVE (live across a
 *     GC-capable instruction, or spanning bbs) get a slot at all; the rest stay in plain locals.
 *   - MONO_WASM_JIT_SLOTZERO (dead-slot zeroing): a single-bb slotted ref's slot is zeroed after
 *     its last use, so dead objects stop pinning inside long-lived frames.
 * The whole scheme rests on two invariants:
 *   (I1) a pinned object never MOVES — so a cached wasm-local copy (REF_WT) can't go stale. The same
 *        invariant AOT code depends on for refs in registers.
 *   (I2) every slot is CURRENT at every GC point — the slot store is emitted adjacent to each def
 *        with no GC point in between, so a multithreaded STW at an OP_GC_SAFE_POINT poll always
 *        sees live values.
 * Rejected alternatives, for the record: precise/moving roots (incompatible with I1-dependent
 * local caching and wasm operand-stack transients across GC points) and a
 * registered arena root (the pre-frame design this section replaced — loses the by-construction
 * EH guarantees of real C-stack frames).
 *
 * QUALIFY THE ARENA REJECTION (R191). It is sound for an arena whose bump pointer is a GLOBAL, which
 * is what the pre-frame design had (enter/leave + zero-on-pop + balance guards). It does NOT follow for
 * an arena whose pointer is THREADED as a call parameter: a parameter is per-frame and per-stack by
 * construction, so unwinding to a caller restores that caller's value with no explicit pop. CoreCLR's wasm backend threads exactly such a pointer
 * (WellKnownArg::WasmShadowStackPointer, added to every managed call at morph.cpp:1803-1809) and
 * NativeAOT-wasm scans a separate TLS-bounded region conservatively on top of it
 * (nativeaot/Runtime/thread.cpp:419). Threading is not an alternative to a private region — it is what
 * makes one safe. Their ABI also MANDATES our (I1): clr-abi.md "GC References at Call Sites" requires
 * on-frame GC refs be reported pinned so wasm locals need not be updated after a call, and PR #131374
 * fixed an intermittent NullReferenceException from not doing it.
 *
 * What does NOT transfer is their publish: CoreCLR's __stack_pointer accesses sit in main-module C
 * helpers where it is a MODULE-DEFINED global (one hoisted load + constant-offset store) and R2R code
 * never touches it. Ours is an IMPORTED MUTABLE global — 4 loads + 3 decompressions, non-hoistable,
 * measured at 5.25% of the in-game window (R190). Publishing before every GC point would therefore be
 * ~4x MORE traffic than today's 3 ops per framed method.
 */
#ifdef HOST_BROWSER
#include <emscripten/stack.h>
#endif

/*
 * Per-thread "addressable locals" frame stack (linear memory) for OP_LDADDR.
 *
 * A JITted method that takes the address of a SCALAR local — e.g. the `bool& lock_taken` out-arg of a
 * synchronized wrapper's Monitor.Enter, or any `ref local` / `out local` passed to a callee — can't keep
 * that local in a wasm local (wasm locals have no address). Instead the emitter backs each address-taken
 * scalar local with an 8-byte slot in this per-thread frame: the method does base = addr_enter(framebytes)
 * at entry, reads/writes the local at base+offset, passes base+offset as the &local, and addr_leave(base)
 * at every exit (folded into EMIT_REF_LEAVE). The same value funnels through the one memory slot whether it
 * is touched via OP_MOVE (ldloc/stloc) or written through the escaped pointer by a callee, so they stay
 * consistent.
 *
 * The addr slots live in the same C-stack frame as the ref slots (addrbase = refbase + align8(refbytes)).
 * Being on the C stack they ARE now conservatively scanned — same as any C local in AOT'd code; that is
 * harmless for scalars (a value that happens to look like a heap pointer just over-pins) and it is what
 * allows address-taken REF locals to use frame slots too. The frame is zeroed in the prologue (.NET
 * locals are zero-init). */

/* MONO_WASM_JIT_STOREGUARD: 1 = emit a bounds-check call_indirect before every ref-slot / addr-slot
 * store. DEBUG ONLY (a C call per such store); used to catch the wild store that scribbles random in-bounds
 * C-heap (the arenas are g_malloc'd, so an overrun via a drifted base hits neighbours like the marshal cache
 * / jiterp tlqueue). Default off. */
int mono_wasm_jit_storeguard = 0;
/* MONO_WASM_JIT_OBJGUARD: 1 = before every reference-field store, validate the OBJECT BASE is a live heap
 * object (mono_wasm_jit_check_store kind=2), trapping at the culprit JITted method if it's stale/garbage —
 * the missed-ref / dangling-base detector (the heap-store analog of STOREGUARD, which only guards the
 * shadow-stack/addr-frame stores). DEBUG ONLY (a C call per ref store). Default off. */
int mono_wasm_jit_objguard = 0;

/*
 * THE PERMANENTLY-UN-JITTABLE SET -- answering a predicate about a MonoMethod* WITHOUT DEREFERENCING IT.
 *
 * mono_wasm_jit_callee_perm_unjittable is four lines and needs exactly ONE BIT ("has this callee been
 * marked slot == -1"), yet reaching that bit cost four dereferences of a pointer the emitter does not own:
 *
 *     InterpMethod *im = mono_interp_peek_imethod (method);     // -> jit_mm_for_method (method)
 *     return (im && im->wasm_jit_slot == -1) ? 1 : 0;           //    -> m_method_get_mem_manager (m)
 *
 * The emitter consults it about ARBITRARY callees, on a worker, while IKVM generates and frees dynamic
 * types continuously -- so `method` is not always dereferenceable. It has crashed twice at this one site,
 * from two DIFFERENT hazards:
 *
 *   2026-09-10  mono-internal-hash.c:47 `table->table != NULL'   -- an uninitialised interp_code_hash,
 *               fixed by switching get_imethod -> peek_imethod.
 *   2026-09-19  a MISALIGNED a_cas in mono_mem_manager_lock, reached through
 *               peek_imethod -> jit_mm_for_method -> m_method_get_mem_manager on a freed method.
 *               (In wasm, alignment is a hint for ordinary loads but ENFORCED for atomics, so a
 *               misaligned CAS means the mutex address itself was garbage.)
 *
 * PEEK DOES NOT PROTECT AGAINST THE SECOND, and two rounds leaned on "use peek here" as though it settled
 * the site. Peek avoids CREATING an InterpMethod; it still has to find the memory manager first, which is
 * four dereferences of the method and its class before any guard can run. Same four lines, two hazards,
 * one fix applied.
 *
 * THE FIX IS NOT A VALIDITY TEST. CLAUDE.md is right that a range check cannot fix this -- a freed pointer
 * is still in range -- and mono_wasm_jit_method_usable below only converts the DETECTABLE subset into a
 * counted refusal. So do not reach the bit that way at all: maintain the bit in a set keyed by the pointer
 * VALUE, populated where the fact becomes true (the five sites that write wasm_jit_slot = -1), and answer
 * by lookup. HASHING A POINTER NEVER DEREFERENCES IT -- which is the property no validity test can have.
 *
 * Failure modes, stated before building it rather than discovered afterwards:
 *
 *   ADDRESS REUSE (ABA). A freed method whose address is recycled reads as a false POSITIVE. Consequence:
 *   one call edge routes through the interp residual when it need not -- slower by one JIT->interp
 *   transition, still correct. The behaviour being replaced, for the same input, is a process kill.
 *
 *   STALENESS. The answer only ever goes 0 -> 1 in practice: WJC_RELINK_BAIL_CLEARED measures 0 over a
 *   full run (R252), i.e. nothing ever clears a permanent bail. So append-only with no removal is sound
 *   and the read path needs no lock -- and must not have one, because this runs per call site per emit
 *   across compile workers, where a global lock would contend.
 *
 *   FULL. Refuse by answering 0 ("not permanently un-JITtable"), which is the CONSERVATIVE direction: the
 *   island simply tries to pull the callee in, exactly as it does for any un-prepared callee. Counted, so
 *   a table that silently stopped working is visible rather than presenting as a codegen change.
 *
 * Open-addressed, power-of-two, linear probe, never resized. 64 Ki slots = 256 KiB on wasm32 against a
 * measured ~10.3k emit bails per run, so the load factor stays far below the point where probing degrades.
 */
#define WJ_PERM_SET_BITS  16
#define WJ_PERM_SET_SIZE  (1 << WJ_PERM_SET_BITS)
#define WJ_PERM_SET_MASK  (WJ_PERM_SET_SIZE - 1)
static gpointer wj_perm_set [WJ_PERM_SET_SIZE];
static volatile gint32 wj_perm_set_n;

/* Pointers are 4-byte aligned at minimum, so the low bits carry no entropy; mix the high ones down. */
static guint32
wj_perm_hash (gpointer p)
{
	guint32 h = (guint32) (guintptr) p;
	h ^= h >> 16;
	h *= 0x7feb352du;
	h ^= h >> 15;
	return h & WJ_PERM_SET_MASK;
}

/*
 * Record that `method` is permanently un-JITtable. Called from the sites that write wasm_jit_slot = -1,
 * i.e. where the fact becomes true rather than where it is later consulted -- "resolve and consume in the
 * same breath", applied to a fact instead of a pointer.
 *
 * Lock-free and idempotent. A racing insert of the SAME pointer can write the same slot twice, which is
 * harmless; a racing insert of a DIFFERENT pointer can lose a probe and land one slot later, also
 * harmless. Only a lost insert would matter, and a lost insert degrades to today's behaviour (the callee
 * reads as not-perm), never to a wrong dereference.
 */
void mono_wasm_jit_note_perm_unjittable (MonoMethod *method);
void
mono_wasm_jit_note_perm_unjittable (MonoMethod *method)
{
	guint32 i, h;
	if (!method)
		return;
	if (mono_atomic_load_i32 (&wj_perm_set_n) >= (WJ_PERM_SET_SIZE / 2)) {
		mono_wasm_jit_counters [WJC_PERM_SET_FULL]++;
		return;
	}
	h = wj_perm_hash (method);
	for (i = 0; i < 64; ++i) {
		guint32 k = (h + i) & WJ_PERM_SET_MASK;
		gpointer cur = wj_perm_set [k];
		if (cur == method)
			return;                       /* already recorded */
		if (!cur) {
			if (mono_atomic_cas_ptr (&wj_perm_set [k], method, NULL) == NULL) {
				mono_atomic_inc_i32 (&wj_perm_set_n);
				mono_wasm_jit_counters [WJC_PERM_SET_ADDS]++;
				return;
			}
			--i;                          /* lost the slot to a racer; re-examine it */
		}
	}
	/* 64 probes without a free slot: the table is pathologically clustered rather than full. Same
	 * conservative answer as full, and counted separately so the two are distinguishable. */
	mono_wasm_jit_counters [WJC_PERM_SET_FULL]++;
}

/*
 * Is `method` in the set? POINTER COMPARISON ONLY -- `method` is never dereferenced, so a freed or
 * recycled pointer is answered safely rather than detected.
 */
int mono_wasm_jit_perm_unjittable_known (MonoMethod *method);
int
mono_wasm_jit_perm_unjittable_known (MonoMethod *method)
{
	guint32 i, h;
	if (!method)
		return 0;
	h = wj_perm_hash (method);
	for (i = 0; i < 64; ++i) {
		guint32 k = (h + i) & WJ_PERM_SET_MASK;
		gpointer cur = wj_perm_set [k];
		if (cur == method) {
			mono_wasm_jit_counters [WJC_PERM_SET_HITS]++;
			return 1;
		}
		if (!cur)
			return 0;                     /* a run of occupied slots ended: it was never inserted */
	}
	return 0;
}

/*
 * Did this method's permanence just become STALE? The set is append-only, and the only thing that can
 * falsify an entry is the relink clearing wasm_jit_slot from -1 back to 0 (tiering.c, the
 * WJC_RELINK_BAIL_CLEARED arm). R252 measured that arm at ZERO over a full run -- IKVM's relink hook is
 * the method's first execution, where a method is untried or already live, so -1 is never reached there.
 *
 * Rather than rest the design on someone else's measurement, COUNT IT. Non-zero means the set is handing
 * out stale positives and the cost is real (an edge routed through the interp residual that need not be);
 * zero means the staleness window this design accepts has never once opened. Either way it is a reading,
 * and the alternative -- a removable entry -- would need tombstones and would cost the lock-free read.
 */
/* R315: mini.c's downgrade retry (mono_wasm_force_compile) cannot see the WJC_* enum; count through here. */
void mono_wasm_jit_note_inline_downgrade (gboolean ok);
void
mono_wasm_jit_note_inline_downgrade (gboolean ok)
{
	if (G_UNLIKELY (mono_wasm_jit_stats)) {
		mono_wasm_jit_count (WJC_INLINE_DOWNGRADE);
		if (ok)
			mono_wasm_jit_count (WJC_INLINE_DOWNGRADE_OK);
	}
}

void mono_wasm_jit_note_perm_cleared (MonoMethod *method);
void
mono_wasm_jit_note_perm_cleared (MonoMethod *method)
{
	if (method && mono_wasm_jit_perm_unjittable_known (method)) {
		mono_wasm_jit_counters [WJC_PERM_SET_STALE]++;
		/* Undo the HITS bump this probe just caused: it is bookkeeping, not a predicate answer. */
		mono_wasm_jit_counters [WJC_PERM_SET_HITS]--;
	}
}

/*
 * THE FREED-METHOD SET (MONO_WASM_JIT_DEADSET, R290). The backend retains raw MonoMethod * for the process
 * lifetime -- the call profile's id_targets[], wj_sync_inner_canon, the island blocker lists built from
 * them -- while IKVM frees dynamic methods continuously. Two stacks caught on 2026-09-22, both from
 * wasm_jit_force_island -> mono_interp_get_imethod on such a pointer:
 *     mono-internal-hash.c:47  `table->table != NULL'    (garbage jit-mm reached through the method)
 *     loader.c:1826            `mono_metadata_token_table (m->token) == MONO_TABLE_METHOD'  (garbage token)
 * A validity test cannot fix this (a freed pointer is still in range), so -- exactly as the perm set above
 * -- the fact is RECORDED where it becomes true (interp_free_method, before the memory is released) and
 * ANSWERED by pointer value, never by dereference.
 *
 * Unlike the perm set this one must forget: a freed address is soon recycled for a NEW method, and a
 * stale mark would silently exclude it from island forcing and devirt prediction forever. Creating an
 * InterpMethod for a pointer is proof that it names a live method, so mono_interp_get_imethod's creation
 * path clears the mark (a tombstone, so probe chains stay intact and the read path stays lock-free).
 *
 * What it does not close: a method freed BETWEEN a consumer's check and its dereference. That window is
 * the few instructions of one compile section, against the minutes-to-hours a retained pointer lives --
 * and a caught free in that window still reads as today's crash, so the per-site hit counters are the
 * measure of how much of the class this retires. FULL degrades to today's behaviour, counted.
 */
#define WJ_DEAD_SET_BITS  17
#define WJ_DEAD_SET_SIZE  (1 << WJ_DEAD_SET_BITS)
#define WJ_DEAD_SET_MASK  (WJ_DEAD_SET_SIZE - 1)
#define WJ_DEAD_TOMB      ((gpointer) (gsize) 1)
static gpointer wj_dead_set [WJ_DEAD_SET_SIZE];
static volatile gint32 wj_dead_set_n;   /* occupied slots, tombstones included: tombstones still cost probes */

static guint32
wj_dead_hash (gpointer p)
{
	guint32 h = (guint32) (guintptr) p;
	h ^= h >> 16;
	h *= 0x45d9f3bu;
	h ^= h >> 16;
	return h & WJ_DEAD_SET_MASK;
}

void mono_wasm_jit_note_method_freed (MonoMethod *method);
void
mono_wasm_jit_note_method_freed (MonoMethod *method)
{
	guint32 i, h;
	if (!method || !mono_wasm_jit_deadset)
		return;
	if (mono_atomic_load_i32 (&wj_dead_set_n) >= (WJ_DEAD_SET_SIZE / 2)) {
		mono_wasm_jit_counters [WJC_DEADSET_FULL]++;
		return;
	}
	h = wj_dead_hash (method);
	for (i = 0; i < 64; ++i) {
		guint32 k = (h + i) & WJ_DEAD_SET_MASK;
		gpointer cur = wj_dead_set [k];
		if (cur == method)
			return;
		if (!cur || cur == WJ_DEAD_TOMB) {
			if (mono_atomic_cas_ptr (&wj_dead_set [k], method, cur) == cur) {
				if (!cur)
					mono_atomic_inc_i32 (&wj_dead_set_n);
				mono_wasm_jit_counters [WJC_DEADSET_ADDS]++;
				return;
			}
			--i;
		}
	}
	mono_wasm_jit_counters [WJC_DEADSET_FULL]++;
}

/* Called where an InterpMethod is CREATED for `method`: the pointer names a live method again. */
void mono_wasm_jit_note_method_live (MonoMethod *method);
void
mono_wasm_jit_note_method_live (MonoMethod *method)
{
	guint32 i, h;
	if (!method || !mono_atomic_load_i32 (&wj_dead_set_n))
		return;
	h = wj_dead_hash (method);
	for (i = 0; i < 64; ++i) {
		guint32 k = (h + i) & WJ_DEAD_SET_MASK;
		gpointer cur = wj_dead_set [k];
		if (!cur)
			return;
		if (cur == method) {
			if (mono_atomic_cas_ptr (&wj_dead_set [k], WJ_DEAD_TOMB, method) == method)
				mono_wasm_jit_counters [WJC_DEADSET_REVIVED]++;
			return;
		}
	}
}

/* Pointer comparison only: `method` is never dereferenced. `site` is the WJC_DEAD_HIT_* counter to bump. */
/* Exported: the jiterpreter's per-worker infoTable (jiterpreter-interp-entry.ts) asks it before building
 * a trampoline from an entry the freeing worker has already dropped -- that table is per worker, and
 * mono_jiterp_free_method_data_interp_entry runs on the freeing thread only. */
WJ_KEEPALIVE int mono_wasm_jit_method_known_dead (MonoMethod *method, int site);
WJ_KEEPALIVE int
mono_wasm_jit_method_known_dead (MonoMethod *method, int site)
{
	guint32 i, h;
	if (!method || !mono_wasm_jit_deadset || !mono_atomic_load_i32 (&wj_dead_set_n))
		return 0;
	h = wj_dead_hash (method);
	for (i = 0; i < 64; ++i) {
		guint32 k = (h + i) & WJ_DEAD_SET_MASK;
		gpointer cur = wj_dead_set [k];
		if (!cur)
			return 0;
		if (cur == method) {
			if (site >= 0)
				mono_wasm_jit_counters [site]++;
			return 1;
		}
	}
	return 0;
}

/*
 * STACK HEADROOM PROBE (MONO_WASM_JIT_STACKPROBE). Diagnostic; default off.
 *
 * Two rounds have now been spent shaving C-stack arrays on the theory that
 *   maybe_compile -> force_compile -> ... -> compile_publish -> colocate_deps_now -> rebatch -> wj_assemble
 * overflows: R194 removed a 2 KB staging array after 8x `memory access out of bounds`, and R197 moved
 * `descs` to the heap (2048 -> 64 bytes) and took the same fault 12 -> 4. Neither confirmed anything.
 * The theory is not obviously right either -- the wasm C stack is 5 MB on the main thread and 1 MB on
 * workers ((SIZEOF_VOID_P / 4) * 1024 * 1024, mono-threads-wasm.c), which a few KB of locals should not
 * exhaust.
 *
 * So MEASURE the depth instead of inferring it from a fault count. Records the WORST (smallest)
 * headroom seen at each probe point, per thread bounds, so one run answers "is this chain near its
 * limit" or "this is not a stack problem at all". Racy min-tracking is deliberate: a diagnostic that
 * needs a lock changes the thing it measures.
 *
 * `emscripten_stack_get_end()` is the LOW address (the limit) and `_get_base()` the high one -- the
 * stack grows down -- so headroom is current - end and total is base - end.
 */
static inline void
wj_stack_probe (void)
{
	extern int mono_wasm_jit_stackprobe;
	if (G_LIKELY (!mono_wasm_jit_stackprobe))
		return;
	{
		gsize cur = (gsize) emscripten_stack_get_current ();
		gsize end = (gsize) emscripten_stack_get_end ();
		gsize base = (gsize) emscripten_stack_get_base ();
		gint32 head = (cur > end) ? (gint32) (cur - end) : 0;
		wj_stack_probe_hits++;
		if (head < wj_stack_min_headroom) {
			wj_stack_min_headroom = head;
			wj_stack_total_seen = (base > end) ? (gint32) (base - end) : 0;
			/* A0: the stats dump never runs in a run the overflow kills, so name each new low under 128 KB as it
			 * happens, with the two recursions that can take the stack there. */
			static gint32 lowprint = 131072 + 8192;   /* a line per 8 KB of new low, from 128 KB down */
			if (head + 8192 <= lowprint && (lowprint = head, TRUE))
				printf ("[wasm-jit stackprobe] LOW headroom=%d of %d admit_depth=%d walk_rdepth=%d walk_sp=%d\n",
					head, wj_stack_total_seen, wj_admit_depth, wj_walk_rdepth, wj_walk_sp);
		}
	}
}

/* Current linear-memory size in bytes, clamped so it is usable in 32-bit arithmetic: at 65536 pages
 * (a fully-grown 4GB memory) `pages << 16` overflows 32-bit gsize to 0. */
static inline gsize
wj_memsz (void)
{
	gsize s = (gsize) __builtin_wasm_memory_size (0) << 16;
	return s ? s : (gsize) -1;
}

/* Overflow-safe "is `a` a plausible aligned pointer we may speculatively READ 8 bytes at?" for the
 * OBJGUARD/MISSEDREF diagnostic probes. The naive form `a + 8 > memsz` WRAPS for a near 2^32 —
 * e.g. probing a heap word that holds a small negative int like -8 (0xFFFFFFF8): a+8 == 0 passes,
 * and the diagnostic's own deref becomes an OOB trap that kills the worker
 * and stalls the GC (seen live: MISSEDREF ICONST probe trapping inside mono_wasm_emit_method). */
static inline gboolean
wj_probe_ok (gsize a, gsize memsz)
{
	return !(a & 3) && a >= 1024 && a <= memsz - 8;
}

/* Is this pointer PLAUSIBLY a live runtime object? Alignment + heap range, nothing more.
 *
 * R151 wrote exactly this guard (`wj_method_ptr_ok`) for the "one boot in four dies in
 * mono_interp_get_imethod on a worker" fault, never wired it into a call path, and it was later deleted
 * with the reasoning: *"a range check cannot see a freed pointer that still lands in range and the fault
 * has not recurred"*. The first half is still true and is stated again at every call site. **The second
 * half expired on 2026-09-19**, when the fault recurred as a misaligned `a_cas` inside
 * `mono_mem_manager_lock`, reached from `mono_interp_peek_imethod` <- `callee_perm_unjittable` <-
 * `mono_wasm_emit_method`. So the guard is back, wired up this time, and honest about its reach: it
 * converts the DETECTABLE subset of a dangling dereference into a counted refusal, and does nothing
 * whatever about a freed pointer that still looks plausible. The real fix is to stop consulting retained
 * raw MonoMethod* at emit time; see scratchpad/wj/p0/DANGLING-MONOMETHOD.md. */
int mono_wasm_jit_ptr_plausible (gpointer p);
int
mono_wasm_jit_ptr_plausible (gpointer p)
{
#ifdef HOST_BROWSER
	return wj_probe_ok ((gsize) (intptr_t) p, wj_memsz ()) ? 1 : 0;
#else
	return p != NULL;
#endif
}

/*
 * Is this RETAINED MonoMethod* still usable, and if not, WHICH retainer produced it?
 *
 * The fault this catches is `loader.c:1826` -- `mono_metadata_token_table (m->token) == MONO_TABLE_METHOD'
 * -- and the `mono_signature_to_name` -> `g_string_append` -> `dlrealloc` OOB three seconds behind it
 * (R273). Both are a dead method reaching code that formats or resolves it, and by then the stack names
 * mono internals rather than whoever handed the pointer over. `site` is the whole point: the registry,
 * the call profile and the synchronized-wrapper canon table all retain for the process lifetime, so only
 * a per-site count says which one to fix.
 *
 * WHY THIS IS SAFE TO CALL ON A DEAD POINTER, which is the only interesting question here:
 *   - the range probe runs FIRST and short-circuits, so a wild pointer is never dereferenced at all;
 *   - a FREED-but-in-range pointer IS dereferenced, and that is survivable -- the allocation is still
 *     mapped, so `m->token` reads garbage rather than trapping. Reading one word of garbage is exactly
 *     what lets us reject it before mono walks it into a metadata table with that garbage as an index.
 * That asymmetry is why a range check alone was never enough (CLAUDE.md: "a freed pointer still lands in
 * range") and why a range check plus ONE cheap structural test is.
 *
 * It does NOT make a retained pointer safe. Address reuse defeats it: a freed method whose storage now
 * holds a live method passes both tests. This converts the DETECTABLE majority into a counted refusal and
 * localises the retainer; the fix is still to stop retaining (DANGLING-MONOMETHOD.md, option 2).
 */
int mono_wasm_jit_method_usable (MonoMethod *m, int site);
int
mono_wasm_jit_method_usable (MonoMethod *m, int site)
{
	if (!mono_wasm_jit_badmeth)
		return 1;

	mono_wasm_jit_count (WJC_BADMETH_SEEN);

	/* The AUTHORITATIVE answer first, and before anything below dereferences `m`: a method the free hook
	 * recorded is dead however plausible its pointer still looks (R290). */
	if (G_UNLIKELY (mono_wasm_jit_method_known_dead (m, site == WJ_BADMETH_SITE_PROFILE ? WJC_DEAD_HIT_PROF :
	                                                     site == WJ_BADMETH_SITE_CANON ? WJC_DEAD_HIT_CANON : -1)))
		goto dead;
	if (G_UNLIKELY (!mono_wasm_jit_ptr_plausible (m)))
		goto dead;

	/* MIRROR loader.c's OWN PRECONDITIONS, or this rejects live methods.
	 *
	 * `mono_method_signature_checked_slow` reaches the token assert only AFTER returning early for a
	 * cached `signature` and for `is_inflated` (loader.c:1800-1811). A wrapper, a dynamic method or an
	 * inflated generic legitimately carries a token that is not a METHOD token, and testing them all
	 * unconditionally is wrong: it made `peek_imethod` answer NULL for every such method, and IKVM emits
	 * them constantly. Measured: boot stalled 3/3 at ~6 s, and it survived an `IKVM_LAZY_RECOMPILE=0`
	 * arm, which is what proved the fault was here and not in the IKVM rewrite deployed alongside it.
	 *
	 * So the token test applies to exactly the population the assert applies to, and nothing else. */
	if (m->signature || m->is_inflated || m->wrapper_type != MONO_WRAPPER_NONE)
		return 1;
	if (G_UNLIKELY (mono_metadata_token_table (m->token) != MONO_TABLE_METHOD))
		goto dead;
	return 1;

dead:
	switch (site) {
	case WJ_BADMETH_SITE_PEEK:     mono_wasm_jit_count (WJC_BADMETH_PEEK); break;
	case WJ_BADMETH_SITE_REGISTRY: mono_wasm_jit_count (WJC_BADMETH_REGISTRY); break;
	case WJ_BADMETH_SITE_PROFILE:  mono_wasm_jit_count (WJC_BADMETH_PROFILE); break;
	case WJ_BADMETH_SITE_CANON:    mono_wasm_jit_count (WJC_BADMETH_CANON); break;
	default: break;
	}
	if (mono_wasm_jit_verbose)
		printf ("[wasm-jit badmeth] site=%d m=%p token=%x -- refused a dead retained MonoMethod\n",
			site, (void *) m, mono_wasm_jit_ptr_plausible (m) ? m->token : 0);
	return 0;
}

/* Called (when storeguard/objguard is on) right before a ref-shadow-stack (kind 0), addr-frame (kind 1),
 * object/base store (kind 2/3), generic membase access (kind 4), or vcall receiver deref (kind 5), with the computed target address. If the
 * address is outside the expected region — the signature of an enter/leave imbalance on an EH unwind drifting
 * the base past the region, or a corrupted base — trap HERE so the (MONO_WASM_JIT_NAMES-symbolicated) wasm
 * stack trace names the JITted method doing the bad access, instead of the random downstream OOB. */
void
mono_wasm_jit_check_store (guint8 *addr, int kind)
{
	guint8 *lo, *hi;
	if (kind == 4) {
		/* OBJGUARD generic membase load/store address: catch OOB loads and scalar-classified wild store bases
		 * that the ref/byref-specific kind 2/3 checks do not see. */
		if (G_UNLIKELY (addr != NULL)) {
			gsize a = (gsize) addr;
			gsize memsz = wj_memsz ();
			if (G_UNLIKELY (a < 1024 || a >= memsz)) {
				printf ("WASM_JIT_BAD_MEMADDR addr=%p — garbage JIT membase access address; method in the trap below:\n",
					(void *) addr);
				fflush (stdout);
				__builtin_trap ();
			}
		}
		return;
	}
	if (kind == 3) {
		/* OBJGUARD byref base: addr is the base of a store THROUGH a ref/byref (e.g. `*outparam = scalar`).
		 * A byref is not an object header (no vtable to validate), and a byref to a byte/short field is legally
		 * unaligned — so DON'T alignment-check (that would false-trap). Just a loose in-memory range check to
		 * catch a wildly stale byref. (The control-var check above already caught the specific in-range case
		 * where the byref points at the C-stack pointer — that is the real garbage-SP catch.) NULL is a NRE elsewhere. */
		if (G_UNLIKELY (addr != NULL)) {
			gsize a = (gsize) addr;
			gsize memsz = wj_memsz ();
			if (G_UNLIKELY (a < 1024 || a >= memsz)) {
				printf ("WASM_JIT_BAD_BYREF base=%p — garbage byref store base (stale out-param / drift?); storing method in the trap below:\n",
					(void *) addr);
				fflush (stdout);
				__builtin_trap ();
			}
		}
		return;
	}
	if (kind == 2 || kind == 5) {
		/* OBJGUARD: addr is the OBJECT BASE of a reference-field store. A missed reference (a managed pointer
		 * the isref pass left in a GC-invisible wasm local) goes stale/garbage when the GC moves or frees the
		 * object; using it as the store base (or its write-barrier card mark, (base>>9)+cardtable) scribbles
		 * random memory (the tlqueue/marshal-cache OOB). Validate it looks like a live heap object via raw word
		 * reads (no struct layout): obj->vtable and vtable->klass must be plausible in-memory pointers. NULL is
		 * legitimate (null store / NRE handled elsewhere). Trap HERE so the symbolicated wasm trace names the
		 * JITted method with the bad base. */
		if (G_UNLIKELY (addr != NULL)) {
			gsize a = (gsize) addr;
			gsize memsz = wj_memsz ();
			/* The base ADDRESS must itself be a sane aligned in-memory pointer; if not, it is a wild base. */
			if (G_UNLIKELY (!wj_probe_ok (a, memsz))) {
				if (kind == 5)
					printf ("WASM_JIT_BAD_VCALL_THIS obj=%p — receiver out of range / misaligned before vtable load; method in the trap below:\n", (void *) addr);
				else
					printf ("WASM_JIT_BAD_OBJBASE obj=%p — store base out of range / misaligned (wild base); method in the trap below:\n", (void *) addr);
				fflush (stdout);
				__builtin_trap ();
			}
			gsize vt = *(gsize *) addr;   /* obj->vtable */
			/* vtable == 0 is AMBIGUOUS, NOT a confirmed corruption — DON'T trap. A reference value is legitimately
			 * stored THROUGH a byref / interior pointer into a slot that is currently null (an `out` param or a ref
			 * field not yet assigned), so *base reads as 0. kind=2 cannot distinguish that benign shape from a
			 * collected/zeroed object, and hard-trapping on it was the consistent MemoryMappingTree$Entry:.ctor
			 * false positive that masked everything downstream. Rate-limited log only, so a genuinely suspicious
			 * zeroed-object pattern stays visible without killing the thread (a wasm trap kills the worker and
			 * stalls the GC). */
			if (vt == 0) {
				if (kind == 5) {
					printf ("WASM_JIT_BAD_VCALL_THIS obj=%p — receiver has null vtable before virtual dispatch; method in the trap below:\n", (void *) addr);
					fflush (stdout);
					__builtin_trap ();
				}
				static int z = 0;
				if (z++ < 20) { printf ("WASM_JIT_OBJBASE_NULLVT obj=%p — null first word (byref into a null slot, or zeroed object); NOT trapping\n", (void *) addr); fflush (stdout); }
				return;
			}
			/* Non-null vtable: it MUST look like a real vtable (aligned, in range) pointing at a real klass. A
			 * non-null-but-garbage vtable is the unambiguous stale/freed-object signature -> hard trap. */
			gboolean bad = !wj_probe_ok (vt, memsz);
			gsize klass = 0;
			if (!bad) { klass = *(gsize *) vt; bad = !klass || !wj_probe_ok (klass, memsz); } /* vtable->klass */
			if (G_UNLIKELY (bad)) {
				if (kind == 5)
					printf ("WASM_JIT_BAD_VCALL_THIS obj=%p vtable=0x%x klass=0x%x — stale/garbage receiver before virtual dispatch; method in the trap below:\n",
						(void *) addr, (unsigned) vt, (unsigned) klass);
				else
					printf ("WASM_JIT_BAD_OBJBASE obj=%p vtable=0x%x klass=0x%x — stale/garbage object base (non-null junk vtable); storing method in the trap below:\n",
						(void *) addr, (unsigned) vt, (unsigned) klass);
				fflush (stdout);
				__builtin_trap ();   /* deliberate: the symbolicated wasm trace names the culprit method */
			}
		}
		return;
	}
	/* kind 0/1: a JIT frame (ref or addr) slot store. The frame lives on the emscripten C stack, so a
	 * valid target must be within this thread's live stack region: at or above the deepest live SP
	 * (we are called FROM the JITted method, so our own C frame is below its frame) and below the
	 * stack base. Anything else is a wild/clobbered frame base. */
	lo = (guint8 *) emscripten_stack_get_current ();
	hi = (guint8 *) emscripten_stack_get_base ();
	if (G_UNLIKELY (!lo || addr < lo || addr >= hi)) {
		printf ("WASM_JIT_WILD_STORE kind=%d addr=%p stack=[%p,%p) — storing method in the trap below:\n",
			kind, (void *) addr, (void *) lo, (void *) hi);
		fflush (stdout);
		__builtin_trap ();   /* deliberate: the symbolicated wasm trace names the culprit method */
	}
}

/*
 * GC-tracked table for baked managed-object constants (a mini-GOT).
 *
 * ldstr / typeof / constant-folded Object.GetType() lower (non-AOT, in-line blocks) to
 * OP_PCONST(MonoObject*) — a raw, MOVABLE managed pointer the emitter would otherwise bake as a fixed
 * wasm i32.const immediate. The immediate is fixed but the object is not (SGen moves the nursery and
 * compacts the major heap), so after a GC the immediate dangles -> the "random" corruption (NPE, or a
 * null-function trap when the stale pointer reaches a vtable/dispatch). The AOT path already refuses
 * this exact thing (OP_AOTCONST bails: "a movable GC object can't be a wasm immediate"); this is the
 * non-AOT equivalent done correctly.
 *
 * Each distinct baked literal site gets a slot in this fixed, PRECISELY-scanned GC root. Because the
 * descriptor is precise (all-refs), the GC keeps the object alive AND updates the slot when the object
 * moves -> the objects stay movable (no pinning, no fragmentation). The emitter bakes the slot's
 * ADDRESS (native, in linear memory, never moves -> a legitimately constant immediate) and emits an
 * i32.load at the use, so every read yields the object's CURRENT address. The loaded value is routed
 * to the GC ref shadow stack (the isref pass marks the dreg), so it also survives the next GC point
 * while live in the frame.
 *
 * Process-wide (one table; the slot address is the same constant baked into every per-thread module
 * instance, and linear memory is shared). Appends are serialized under the loader lock; after the
 * append the only writer is the GC, and it writes only at a STW collection point (all mutators
 * suspended), so JITted reads are race-free. Slots are never freed/reused — bounded by the number of
 * distinct JITted literal sites, and these literals (interned strings / reflection types) are
 * effectively immortal anyway.
 */
#define WJ_LIT_SLOTS (64 * 1024)
static MonoObject **wj_lit_table = NULL;
static int wj_lit_n = 0;
/* CONTENT-keyed dedup for string literals: the same value collapses to ONE shared slot instead of one
 * per ldstr site per compiled method (which would exhaust the table on a big app). Keyed by string
 * content, which is move-stable — mono_ldstr already interns by content, and MonoGHashTable rebuckets
 * only on resize, NOT when the GC moves a key, so an address key would land in a stale bucket after a
 * move (and could even alias a reused address). The key is GC-tracked (kept alive + address-updated by
 * the GC); the value is the native slot address (MONO_HASH_KEY_GC => values are not GC-scanned).
 * Reflection-type literals (typeof/ldtoken) are rarer and left un-deduped. */
static MonoGHashTable *wj_lit_str_dedup = NULL;

/*
 * Intern a baked managed-object constant: store it in the precise-root table and return the stable
 * native address of its slot (stashed on the OP_PCONST as inst_p1; the emitter bakes it + i32.load).
 * Returns NULL if the table is full (caller bails the method to the interpreter).
 *
 * GC-safe by construction. Called from method-to-ir at the RESOLVE site — `obj` is the value
 * mono_ldstr_checked / mono_type_get_object_checked JUST returned, and there is NO managed allocation
 * between that resolve and this store (the one-time table g_malloc0 + root registration + descriptor
 * build are all native, and the loader lock does not GC) — so `obj` cannot have moved before it is
 * rooted. (Doing this at backend-emit instead would be unsafe: a literal freshly interned during this
 * very compile can be moved by a nursery GC before the backend runs, leaving the IR pointer stale;
 * rooting a stale pointer would make the next collection trace garbage — worse than the stock
 * immediate bake.) From the store onward the precise root tracks the object across every later move
 * (the rest of the compile AND at runtime), so the baked slot address always loads the current ptr.
 */
gpointer
mono_wasm_jit_intern_literal (MonoObject *obj)
{
	gpointer slot;
	gboolean is_str;
	mono_loader_lock ();
	if (G_UNLIKELY (!wj_lit_table)) {
		wj_lit_table = (MonoObject **) g_malloc0 (WJ_LIT_SLOTS * sizeof (MonoObject *));
		mono_gc_register_root ((char *) wj_lit_table, WJ_LIT_SLOTS * sizeof (MonoObject *),
			mono_gc_make_root_descr_all_refs (WJ_LIT_SLOTS), MONO_ROOT_SOURCE_JIT, NULL, "wasm-jit literal table");
		wj_lit_str_dedup = mono_g_hash_table_new_type_internal ((GHashFunc) mono_string_hash_internal,
			(GCompareFunc) mono_string_equal_internal, MONO_HASH_KEY_GC, MONO_ROOT_SOURCE_JIT, NULL, "wasm-jit literal string dedup");
	}
	/* Dedup string literals by content: same value -> the existing shared slot. (lookup/insert + any
	 * resize are all native — no managed allocation — so `obj` cannot move between here and the store
	 * below, keeping the resolve-time freshness guarantee intact.) */
	is_str = obj && mono_object_class (obj) == mono_defaults.string_class;
	if (is_str && (slot = mono_g_hash_table_lookup (wj_lit_str_dedup, obj))) {
		mono_loader_unlock ();
		return slot;
	}
	if (G_UNLIKELY (wj_lit_n >= WJ_LIT_SLOTS)) { mono_loader_unlock (); return NULL; }
	slot = &wj_lit_table [wj_lit_n];
	wj_lit_table [wj_lit_n] = obj;
	wj_lit_n++;
	if (is_str)
		mono_g_hash_table_insert_internal (wj_lit_str_dedup, obj, slot);
	mono_loader_unlock ();
	return slot;
}
#endif

 //FIXME figure out if we need to distingush between i,l,f,d types
typedef enum {
	ArgOnStack,
	ArgValuetypeAddrOnStack,
	ArgGsharedVTOnStack,
	ArgValuetypeAddrInIReg,
	ArgVtypeAsScalar,
	ArgInvalid,
} ArgStorage;

typedef struct {
	ArgStorage storage : 8;
	MonoType *type, *etype;
} ArgInfo;

struct CallInfo {
	int nargs;
	gboolean gsharedvt;

	ArgInfo ret;
	ArgInfo args [1];
};

// WASM ABI: https://github.com/WebAssembly/tool-conventions/blob/main/BasicCABI.md

static ArgStorage
get_storage (MonoType *type, MonoType **etype, gboolean is_return)
{
	switch (type->type) {
	case MONO_TYPE_I1:
	case MONO_TYPE_U1:
	case MONO_TYPE_I2:
	case MONO_TYPE_U2:
	case MONO_TYPE_I4:
	case MONO_TYPE_U4:
	case MONO_TYPE_I:
	case MONO_TYPE_U:
	case MONO_TYPE_PTR:
	case MONO_TYPE_FNPTR:
	case MONO_TYPE_OBJECT:
		return ArgOnStack;

	case MONO_TYPE_U8:
	case MONO_TYPE_I8:
		return ArgOnStack;

	case MONO_TYPE_R4:
		return ArgOnStack;

	case MONO_TYPE_R8:
		return ArgOnStack;

	case MONO_TYPE_GENERICINST: {
		if (!mono_type_generic_inst_is_valuetype (type))
			return ArgOnStack;

		if (mini_is_gsharedvt_variable_type (type))
			return ArgGsharedVTOnStack;

		if (mini_wasm_is_scalar_vtype (type, etype))
			return ArgVtypeAsScalar;

		return is_return ? ArgValuetypeAddrInIReg : ArgValuetypeAddrOnStack;
	}
	case MONO_TYPE_VALUETYPE:
	case MONO_TYPE_TYPEDBYREF: {
		if (mini_wasm_is_scalar_vtype (type, etype))
			return ArgVtypeAsScalar;

		return is_return ? ArgValuetypeAddrInIReg : ArgValuetypeAddrOnStack;
	}
	case MONO_TYPE_VAR:
	case MONO_TYPE_MVAR:
		g_assert (mini_is_gsharedvt_type (type));
		return ArgGsharedVTOnStack;
	case MONO_TYPE_VOID:
		g_assert (is_return);
		break;
	default:
		g_error ("Can't handle as return value 0x%x", type->type);
	}
	return ArgInvalid;
}

/*
 * DEAD CODE ON THIS TARGET, and worth saying so because its asserts look alarming.
 *
 * `get_call_info` is static and has ZERO callers: the wasm JIT never builds a mono CallInfo -- it has its
 * own WjCallInfo (mini-wasm-ir.inc) -- and mono_arch_allocate_vars / mono_local_regalloc / linear scan are
 * all excluded for COMPILE_WASM, so nothing reaches it. `get_storage` is likewise called only from here.
 *
 * So the `g_assert (mini_is_gsharedvt_type ...)`, `g_assert (is_return)`, the `g_error ("Can't handle as
 * return value ...")` and `g_assert (sig->call_convention != MONO_CALL_VARARG)` below are NOT reachable
 * aborts, and converting them would be churn presented as a stability fix. They are also not safely
 * convertible: the only failure value in scope, ArgInvalid, is returned in one place and handled by NO
 * consumer, so a bail would become silent bad codegen rather than a refusal.
 */
static CallInfo*
get_call_info (MonoMemPool *mp, MonoMethodSignature *sig)
{
	int n = sig->hasthis + sig->param_count;
	CallInfo *cinfo;

	if (mp)
		cinfo = (CallInfo *)mono_mempool_alloc0 (mp, sizeof (CallInfo) + (sizeof (ArgInfo) * n));
	else
		cinfo = (CallInfo *)g_malloc0 (sizeof (CallInfo) + (sizeof (ArgInfo) * n));

	cinfo->nargs = n;
	cinfo->gsharedvt = mini_is_gsharedvt_variable_signature (sig);

	/* return value */
	cinfo->ret.type = mini_get_underlying_type (sig->ret);
	cinfo->ret.storage = get_storage (cinfo->ret.type, &cinfo->ret.etype, TRUE);

	if (sig->hasthis)
		cinfo->args [0].storage = ArgOnStack;

	// not supported
	g_assert (sig->call_convention != MONO_CALL_VARARG);

	int i;
	for (i = 0; i < sig->param_count; ++i) {
		cinfo->args [i + sig->hasthis].type = mini_get_underlying_type (sig->params [i]);
		cinfo->args [i + sig->hasthis].storage = get_storage (cinfo->args [i + sig->hasthis].type, &cinfo->args [i + sig->hasthis].etype, FALSE);
	}

	return cinfo;
}

gboolean
mono_arch_have_fast_tls (void)
{
	return FALSE;
}

guint32
mono_arch_get_patch_offset (guint8 *code)
{
	g_error ("mono_arch_get_patch_offset");
	return 0;
}
gpointer
mono_arch_ip_from_context (void *sigctx)
{
	g_error ("mono_arch_ip_from_context");
}

gboolean
mono_arch_is_inst_imm (int opcode, int imm_opcode, gint64 imm)
{
	return TRUE;
}

void
mono_arch_lowering_pass (MonoCompile *cfg, MonoBasicBlock *bb)
{
}

gboolean
mono_arch_opcode_supported (int opcode)
{
	switch (opcode) {
	case OP_ATOMIC_ADD_I4:
	case OP_ATOMIC_ADD_I8:
	case OP_ATOMIC_EXCHANGE_U1:
	case OP_ATOMIC_EXCHANGE_U2:
	case OP_ATOMIC_EXCHANGE_I4:
	case OP_ATOMIC_EXCHANGE_I8:
	case OP_ATOMIC_CAS_U1:
	case OP_ATOMIC_CAS_U2:
	case OP_ATOMIC_CAS_I4:
	case OP_ATOMIC_CAS_I8:
	case OP_ATOMIC_LOAD_I1:
	case OP_ATOMIC_LOAD_I2:
	case OP_ATOMIC_LOAD_I4:
	case OP_ATOMIC_LOAD_I8:
	case OP_ATOMIC_LOAD_U1:
	case OP_ATOMIC_LOAD_U2:
	case OP_ATOMIC_LOAD_U4:
	case OP_ATOMIC_LOAD_U8:
	case OP_ATOMIC_LOAD_R4:
	case OP_ATOMIC_LOAD_R8:
	case OP_ATOMIC_STORE_I1:
	case OP_ATOMIC_STORE_I2:
	case OP_ATOMIC_STORE_I4:
	case OP_ATOMIC_STORE_I8:
	case OP_ATOMIC_STORE_U1:
	case OP_ATOMIC_STORE_U2:
	case OP_ATOMIC_STORE_U4:
	case OP_ATOMIC_STORE_U8:
	case OP_ATOMIC_STORE_R4:
	case OP_ATOMIC_STORE_R8:
		return TRUE;
	default:
		return FALSE;
	}
	return FALSE;
}

void
mono_arch_output_basic_block (MonoCompile *cfg, MonoBasicBlock *bb)
{
	g_error ("mono_arch_output_basic_block");
}

#include "mini-wasm-ir.inc"
#include "mini-wasm-batching.inc"
#include "mini-wasm-vslow.inc"
#include "mini-wasm-codeimage.inc"
#include "mini-wasm-emitter.inc"
#include "mini-wasm-lazy.inc"

#ifdef HOST_BROWSER
/*
 * R484: free a pthread's per-thread JIT state when it exits (MONO_WASM_JIT_THREAD_FREE).
 *
 * All of it is __thread, read and written only by its owner, and nothing else holds the arrays: JIT instances and the
 * jiterpreter's per-worker cell hold the ADDRESS of the __thread variable (inside the TLS block, freed by emscripten
 * when the pthread exits; R293), never the array. Before this, every exited pthread's arrays stayed allocated with
 * nothing pointing at them -- 122.7 of 194 MiB of this state at the 1.16.1 window belonged to no live thread (R481).
 *
 * Runs as a pthread-key destructor, on the exiting thread with its TLS still valid. Pointers and capacities are reset,
 * so code a later destructor runs on this thread sees empty state and reallocates (and stays unfreed: the key's value
 * is consumed).
 */
gint32 mono_wasm_jit_thread_free_count;   /* pthreads whose state was freed */
gint64 mono_wasm_jit_thread_free_bytes;   /* bytes those frees released */
static pthread_key_t wj_tfree_key;
static pthread_once_t wj_tfree_once = PTHREAD_ONCE_INIT;
static __thread gboolean wj_tfree_armed;
gint64 mono_wasm_jit_interp_thread_free (void);   /* interp.c */

/* The real allocation size for accounting. mono_wasm_jit_usable_size is 0 unless MONO_WASM_JIT_BYTES_CHECK is on:
 * it feeds the R471 free ring, which is gated, and must not be reused as a byte count. */
guint32
mono_wasm_jit_alloc_size (const void *p)
{
	return p ? (guint32) malloc_usable_size ((void *) p) : 0;
}

static void
wj_thread_state_free (void *unused)
{
	gint64 bytes = 0;
#define WJ_TFREE(p) do { if (p) { bytes += mono_wasm_jit_alloc_size (p); \
		mono_wasm_jit_free_note ((p), mono_wasm_jit_usable_size (p), "thread_exit"); g_free (p); (p) = NULL; } } while (0)
#ifdef HOST_BROWSER
	/* MODFREE: drop this worker's table references to every JIT module this pthread installed, so a worker parked in
	 * emscripten's pool (or never given another pthread) does not keep superseded modules alive. Worker reuse
	 * (jiterpreter-interp-entry.ts mono_jiterp_wasm_jit_worker_reuse) does the same fill when the NEXT pthread starts; this
	 * does it when this one ends. Nothing JITted runs on this pthread after its per-thread state is freed below. */
	if (mono_wasm_jit_exit_release) {
		extern void mono_jiterp_placeholder_jit_call (void *ret_sp, void *sp, void *ftndesc, gboolean *thrown);
		int nslots = EM_ASM_INT ({
			var m = Module.__wjSlotFn;
			var n = 0;
			Module.__wjUnit = null;
			if (!m)
				return 0;
			var ph = wasmTable.get ($0);
			m.forEach (function (v, k) { wasmTable.set (k, ph); n = n + 1; });
			m.clear ();
			return n;
		}, (int) (intptr_t) &mono_jiterp_placeholder_jit_call);
		if (nslots)
			mono_wasm_jit_add (WJC_MOD_EXIT_SLOTS, nslots);
		wj_modfree_gc ();
	}
#endif
	if (wj_payload_refs) {
		GHashTableIter it;
		gpointer pk, pv;
		mono_wasm_jit_add (WJC_MOD_EXIT_DROPPED, g_hash_table_size (wj_payload_refs));
		g_hash_table_iter_init (&it, wj_payload_refs);
		while (g_hash_table_iter_next (&it, &pk, &pv))
			wj_mod_hold_note (GPOINTER_TO_UINT (pk), -1);
		g_hash_table_destroy (wj_payload_refs);
		wj_payload_refs = NULL;
	}
	if (mono_atomic_load_i32 (&wj_mod_lock_state) == 2) {
		wj_mod_lock_take ();
		wj_mod_thread_locked ()->exited = 1;
		mono_os_mutex_unlock (&wj_mod_lock);
	}
	wj_slot_live_cap = 0; wj_slot_installed_cap = 0; wj_slot_payload_cap = 0; wj_slot_payload_lo = 0; wj_desc_state_cap = 0;
	wj_clo_cap = 0; wj_clo_n = 0; wj_inst_cap = 0; wj_reach_cap = 0;
	wj_walk_cap = 0; wj_walk_sp = 0; wj_walk_marks_cap = 0; wj_walk_marks_n = 0; wj_batch_deps_cap = 0; wj_asm_mi_cap = 0; wj_asm_mi_mem = NULL;
	mono_memory_barrier ();
	WJ_TFREE (wj_slot_live);
	WJ_TFREE (wj_slot_installed);
	WJ_TFREE (wj_slot_payload);
	WJ_TFREE (wj_desc_state);
	WJ_TFREE (wj_desc_generation);
	WJ_TFREE (wj_desc_permfail);
	WJ_TFREE (wj_clo_list);
	WJ_TFREE (wj_inst_stamp);
	WJ_TFREE (wj_walk_stack);
	WJ_TFREE (wj_walk_marks);
	WJ_TFREE (wj_batch_deps);
	WJ_TFREE (wj_asm_mi);
	WJ_TFREE (wj_census_seen);
	WJ_TFREE (wj_reach_stamp);
	WJ_TFREE (wj_reach_stack);
#undef WJ_TFREE
	if (wj_edge_buf) {
		g_array_free (wj_edge_buf, TRUE);
		wj_edge_buf = NULL;
	}
	bytes += mono_wasm_jit_interp_thread_free ();
	mono_atomic_inc_i32 (&mono_wasm_jit_thread_free_count);
	mono_atomic_add_i64 (&mono_wasm_jit_thread_free_bytes, bytes);
	if (G_UNLIKELY (mono_wasm_jit_verbose))
		printf ("[wasm-jit thread-free] pthread exit released %lld B of per-thread JIT state\n", (long long) bytes);
}

static void
wj_tfree_key_init (void)
{
	pthread_key_create (&wj_tfree_key, wj_thread_state_free);
}

static void
wj_thread_state_note (void)
{
	if (G_LIKELY (wj_tfree_armed) || !mono_wasm_jit_thread_free)
		return;
	wj_tfree_armed = TRUE;
	pthread_once (&wj_tfree_once, wj_tfree_key_init);
	pthread_setspecific (wj_tfree_key, (void *) 1);
}

/* For interp.c's per-thread allocations (PICs, memo, miss frames). */
void
mono_wasm_jit_thread_state_note (void)
{
	wj_thread_state_note ();
}
#endif

#endif // DISABLE_JIT


const char*
mono_arch_fregname (int reg)
{
	return "freg0";
}

const char*
mono_arch_regname (int reg)
{
	return "r0";
}

int
mono_arch_get_argument_info (MonoMethodSignature *csig, int param_count, MonoJitArgumentInfo *arg_info)
{
	g_error ("mono_arch_get_argument_info");
}

GSList*
mono_arch_get_delegate_invoke_impls (void)
{
	g_error ("mono_arch_get_delegate_invoke_impls");
}

gpointer
mono_arch_get_gsharedvt_call_info (MonoMemoryManager *mem_manager, gpointer addr, MonoMethodSignature *normal_sig, MonoMethodSignature *gsharedvt_sig, gboolean gsharedvt_in, gint32 vcall_offset, gboolean calli)
{
	g_error ("mono_arch_get_gsharedvt_call_info");
	return NULL;
}

gpointer
mono_arch_get_delegate_invoke_impl (MonoMethodSignature *sig, gboolean has_target)
{
	g_error ("mono_arch_get_delegate_invoke_impl");
}

#ifdef HOST_BROWSER

#include <emscripten.h>

//functions exported to be used by JS
G_BEGIN_DECLS

//JS functions imported that we use
#ifdef DISABLE_THREADS
EMSCRIPTEN_KEEPALIVE void mono_wasm_execute_timer (void);
EMSCRIPTEN_KEEPALIVE void mono_background_exec (void);
EMSCRIPTEN_KEEPALIVE void SystemJS_ExecuteDiagnosticServerCallback (void);
extern void SystemJS_ScheduleTimerImpl (int shortestDueTimeMs);
#else
extern void SystemJS_ScheduleSynchronizationContext(MonoNativeThreadId target_thread);
#endif // DISABLE_THREADS
G_END_DECLS

#endif // HOST_BROWSER

gpointer
mono_arch_get_this_arg_from_call (host_mgreg_t *regs, guint8 *code)
{
	g_error ("mono_arch_get_this_arg_from_call");
}

gpointer
mono_arch_get_delegate_virtual_invoke_impl (MonoMethodSignature *sig, MonoMethod *method, int offset, gboolean load_imt_reg)
{
	g_error ("mono_arch_get_delegate_virtual_invoke_impl");
}


void
mono_arch_cpu_init (void)
{
	// printf ("mono_arch_cpu_init\n");
}

void
mono_arch_finish_init (void)
{
	// printf ("mono_arch_finish_init\n");
}

void
mono_arch_init (void)
{
	// printf ("mono_arch_init\n");
}

void
mono_arch_cleanup (void)
{
}

void
mono_arch_register_lowlevel_calls (void)
{
}

void
mono_arch_flush_register_windows (void)
{
}

MonoMethod*
mono_arch_find_imt_method (host_mgreg_t *regs, guint8 *code)
{
	g_error ("mono_arch_find_static_call_vtable");
	return (MonoMethod*) regs [MONO_ARCH_IMT_REG];
}

MonoVTable*
mono_arch_find_static_call_vtable (host_mgreg_t *regs, guint8 *code)
{
	g_error ("mono_arch_find_static_call_vtable");
	return (MonoVTable*) regs [MONO_ARCH_RGCTX_REG];
}

GSList*
mono_arch_get_cie_program (void)
{
	GSList *l = NULL;

	return l;
}

gpointer
mono_arch_build_imt_trampoline (MonoVTable *vtable, MonoIMTCheckItem **imt_entries, int count, gpointer fail_tramp)
{
	g_error ("mono_arch_build_imt_trampoline");
}

guint32
mono_arch_cpu_optimizations (guint32 *exclude_mask)
{
	/* No arch specific passes yet */
	*exclude_mask = 0;
	return 0;
}

host_mgreg_t
mono_arch_context_get_int_reg (MonoContext *ctx, int reg)
{
	g_error ("mono_arch_context_get_int_reg");
	return 0;
}

host_mgreg_t*
mono_arch_context_get_int_reg_address (MonoContext *ctx, int reg)
{
	g_error ("mono_arch_context_get_int_reg_address");
	return 0;
}

#if defined(HOST_BROWSER) || defined(HOST_WASI)

void
mono_runtime_install_handlers (void)
{
}

void
mono_init_native_crash_info (void)
{
	return;
}

#endif

#ifdef HOST_BROWSER

void
mono_runtime_setup_stat_profiler (void)
{
}

gboolean
MONO_SIG_HANDLER_SIGNATURE (mono_chain_signal)
{
	g_error ("mono_chain_signal");

	return FALSE;
}

void
mono_chain_signal_to_default_sigsegv_handler (void)
{
	g_error ("mono_chain_signal_to_default_sigsegv_handler not supported on WASM");
}

gboolean
mono_thread_state_init_from_handle (MonoThreadUnwindState *tctx, MonoThreadInfo *info, void *sigctx)
{
	g_error ("WASM systems don't support mono_thread_state_init_from_handle");
	return FALSE;
}

#ifdef DISABLE_THREADS

// this points to System.Threading.TimerQueue.TimerHandler C# method

static void *timer_handler;

EMSCRIPTEN_KEEPALIVE void
mono_wasm_execute_timer (void)
{
	// callback could be null if timer was never used by the application, but only by prevent_timer_throttling_tick()
	if (timer_handler==NULL) {
		return;
	}

	background_job_cb cb = timer_handler;
	MONO_ENTER_GC_UNSAFE;
	cb ();
	MONO_EXIT_GC_UNSAFE;
}

void
SystemJS_ScheduleTimer (void *timerHandler, int shortestDueTimeMs)
{
	// NOTE: here the `timerHandler` callback is [UnmanagedCallersOnly] which wraps it with MONO_ENTER_GC_UNSAFE/MONO_EXIT_GC_UNSAFE

	g_assert (timerHandler);
	timer_handler = timerHandler;
    SystemJS_ScheduleTimerImpl (shortestDueTimeMs);
}
#endif
#endif

void
mono_arch_register_icall (void)
{
#ifdef HOST_BROWSER
#ifdef DISABLE_THREADS
	mono_add_internal_call_internal ("System.Threading.TimerQueue::MainThreadScheduleTimer", SystemJS_ScheduleTimer);
	mono_add_internal_call_internal ("System.Threading.ThreadPool::MainThreadScheduleBackgroundJob", SystemJS_ScheduleBackgroundJob);
#else
	mono_add_internal_call_internal ("System.Runtime.InteropServices.JavaScript.JSSynchronizationContext::ScheduleSynchronizationContext", SystemJS_ScheduleSynchronizationContext);
#endif /* DISABLE_THREADS */
#endif /* HOST_BROWSER */
}

void
mono_arch_patch_code_new (MonoCompile *cfg, guint8 *code, MonoJumpInfo *ji, gpointer target)
{
	g_error ("mono_arch_patch_code_new");
}

#ifdef HOST_BROWSER

G_BEGIN_DECLS

int inotify_init (void);
int inotify_rm_watch (int fd, int wd);
int inotify_add_watch (int fd, const char *pathname, uint32_t mask);
int sem_timedwait (sem_t *sem, const struct timespec *abs_timeout);

G_END_DECLS

G_BEGIN_DECLS

//llvm builtin's that we should not have used in the first place

#include <sys/types.h>
#include <pwd.h>
#include <uuid/uuid.h>

#ifndef __EMSCRIPTEN_PTHREADS__
int pthread_getschedparam (pthread_t thread, int *policy, struct sched_param *param)
{
	g_error ("pthread_getschedparam");
	return 0;
}
#endif

int
pthread_setschedparam(pthread_t thread, int policy, const struct sched_param *param)
{
	return 0;
}

int
sigsuspend(const sigset_t *sigmask)
{
	g_error ("sigsuspend");
	return 0;
}

int
inotify_init (void)
{
	g_error ("inotify_init");
}

int
inotify_rm_watch (int fd, int wd)
{
	g_error ("inotify_rm_watch");
	return 0;
}

int
inotify_add_watch (int fd, const char *pathname, uint32_t mask)
{
	g_error ("inotify_add_watch");
	return 0;
}

#ifndef __EMSCRIPTEN_PTHREADS__
int
sem_timedwait (sem_t *sem, const struct timespec *abs_timeout)
{
	g_error ("sem_timedwait");
	return 0;
}
#endif

ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count);

ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count)
{
	errno = ENOTSUP;
	return -1;
}

G_END_DECLS

/* Helper for runtime debugging */
void
mono_wasm_print_stack_trace (void)
{
	EM_ASM(
		   var err = new Error();
		   console.log ("Stacktrace: \n");
		   console.log (err.stack);
		   );
}

#endif // HOST_BROWSER

gpointer
mono_arch_load_function (MonoJitICallId jit_icall_id)
{
	return NULL;
}

MONO_API void
mono_wasm_enable_debugging (int log_level)
{
	mono_wasm_debug_level = log_level;
}

MONO_API int
mono_wasm_get_debug_level (void)
{
	return mono_wasm_debug_level;
}

/* Return whenever TYPE represents a vtype with only one scalar member */
gboolean
mini_wasm_is_scalar_vtype (MonoType *type, MonoType **etype)
{
	MonoClass *klass;
	MonoClassField *field;
	gpointer iter;

	if (etype)
		*etype = NULL;

	if (!MONO_TYPE_ISSTRUCT (type))
		return FALSE;
	klass = mono_class_from_mono_type_internal (type);
	mono_class_init_internal (klass);

	int size = mono_class_value_size (klass, NULL);
	if (size == 0 || size > 8)
		return FALSE;

	iter = NULL;
	int nfields = 0;
	field = NULL;
	while ((field = mono_class_get_fields_internal (klass, &iter))) {
		if (field->type->attrs & FIELD_ATTRIBUTE_STATIC)
			continue;
		nfields ++;
		if (nfields > 1)
			return FALSE;
		MonoType *t = mini_get_underlying_type (field->type);
		int align, field_size = mono_type_size (t, &align);
		// inlinearray and fixed both work by having a single field that is bigger than its element type.
		// we also don't want to scalarize a struct that has padding in its metadata, even if it would fit.
		if (field_size != size) {
			return FALSE;
		} else if (MONO_TYPE_ISSTRUCT (t)) {
			if (!mini_wasm_is_scalar_vtype (t, etype))
				return FALSE;
		} else if (!(MONO_TYPE_IS_PRIMITIVE (t) || MONO_TYPE_IS_REFERENCE (t) || MONO_TYPE_IS_POINTER (t))) {
			return FALSE;
		} else {
			if (etype)
				*etype = t;
		}
	}

	// empty struct
	if (nfields == 0 && etype) {
		*etype = m_class_get_byval_arg (mono_defaults.sbyte_class);
	}

	/*
	 * REFUSE, DO NOT ABORT. This used to be `g_assert (!etype || *etype)`, i.e. "a scalar vtype always
	 * yields a scalar type" -- but the JIT reaches this about arbitrary IKVM-generated value types on a
	 * compile worker, and an abort here loses the whole run over one method the interpreter is executing
	 * correctly. Returning FALSE costs that method the scalar-vtype ABI and nothing else.
	 *
	 * It is safe because THE CALLERS ALREADY HANDLE EXACTLY THIS CASE: mini-wasm-ir.inc:1402 is
	 * `if (!mini_wasm_is_scalar_vtype (ut, &etype) || !etype)` -- it declines on a TRUE return with no
	 * etype rather than trusting the assert. So the invariant was already not relied upon by the code it
	 * was protecting, which is the difference between this assert and the ones in get_call_info below
	 * (whose only failure representation, ArgInvalid, no consumer handles -- converting those would turn
	 * an abort into silent bad codegen, so they stay).
	 */
	if (etype && !*etype)
		return FALSE;

	return TRUE;
}
