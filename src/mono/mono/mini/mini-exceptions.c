/**
 * \file
 * generic exception support
 *
 * Authors:
 *   Dietmar Maurer (dietmar@ximian.com)
 *   Mono Team (mono-list@lists.ximian.com)
 *
 * Copyright 2001-2003 Ximian, Inc.
 * Copyright 2003-2008 Novell, Inc.
 * Copyright 2011 Xamarin Inc (http://www.xamarin.com).
 * Licensed under the MIT license. See LICENSE file in the project root for full license information.
 */

#include <config.h>
#include <glib.h>
#include <string.h>
#include <signal.h>

#ifdef HAVE_EXECINFO_H
#include <execinfo.h>
#endif

#ifdef HAVE_SYS_TYPES_H
#include <sys/types.h>
#endif

#ifdef HAVE_SYS_WAIT_H
#include <sys/wait.h>
#endif

#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif

#ifdef HAVE_SYS_SYSCALL_H
#include <sys/syscall.h>
#endif

#ifdef HAVE_SYS_PRCTL_H
#include <sys/prctl.h>
#endif

#ifdef HAVE_UNWIND_H
#include <unwind.h>
#endif

#include <mono/metadata/appdomain.h>
#include <mono/metadata/tabledefs.h>
#include <mono/metadata/threads.h>
#include <mono/metadata/threads-types.h>
#include <mono/metadata/debug-helpers.h>
#include <mono/metadata/exception.h>
#include <mono/metadata/exception-internals.h>
#include <mono/metadata/object-internals.h>
#include <mono/metadata/reflection-internals.h>
#include <mono/metadata/gc-internals.h>
#include <mono/metadata/debug-internals.h>
#include <mono/metadata/mono-debug.h>
#include <mono/metadata/profiler-private.h>
#include <mono/metadata/mono-endian.h>
#include <mono/metadata/environment.h>
#include <mono/metadata/handle.h>
#include <mono/metadata/icall-decl.h>
#include <mono/metadata/tokentype.h>
#include <mono/utils/mono-mmap.h>
#include <mono/utils/mono-logger-internals.h>
#include <mono/utils/mono-error.h>
#include <mono/utils/mono-error-internals.h>
#include <mono/utils/mono-threads-debug.h>
#include <mono/utils/w32subset.h>
#include <mono/metadata/components.h>

#include "mini.h"
#include "trace.h"
#include "seq-points.h"
#include "llvm-runtime.h"
#include "llvmonly-runtime.h"
#include "mini-llvm.h"
#include "aot-runtime.h"
#include "mini-runtime.h"
#include "llvm-runtime.h"
#include "interp/interp.h"

#ifdef ENABLE_LLVM
#include "mini-llvm-cpp.h"
#endif

#ifdef TARGET_ARM
#include "mini-arm.h"
#endif

#ifndef MONO_ARCH_CONTEXT_DEF
#define MONO_ARCH_CONTEXT_DEF
#endif

#include "mono/utils/mono-tls-inline.h"

/*
 * Raw frame information is stored in MonoException.trace_ips as an IntPtr[].
 * This structure represents one entry.
 * This should consists of pointers only.
 */
typedef struct
{
	gpointer ip;
	gpointer generic_info;
	/* Only for interpreter frames */
	MonoJitInfo *ji;
}  ExceptionTraceIp;

/* A trace_ips entry the V8-assisted walk recorded (R516): `generic_info` is this tag, `ji` the frame's jinfo (an AOT
 * method's, an interpreter compilation's, or a JIT member's synthetic one -- method only), and `ip` the frame's IL
 * offset + 2 rather than a code address: these frames have no native offset anyone could map. Never 0 (IL -1 is 1):
 * mini_llvmonly_load_exception cuts a trace at the first entry whose ip equals the return address, which is NULL on
 * wasm. The tag is a static address, which no generic context (a vtable or an mrgctx) can equal. */
static const char wasm_sw_trace_tag_obj = 0;
#define WASM_SW_TRACE_TAG ((gpointer) &wasm_sw_trace_tag_obj)
#define WASM_SW_TRACE_IP(il) ((gpointer) (gsize) ((il) + 2))
#define WASM_SW_TRACE_IL(ip) ((int) (gsize) (ip) - 2)

/* Number of words in trace_ips belonging to one entry */
#define TRACE_IP_ENTRY_SIZE (sizeof (ExceptionTraceIp) / sizeof (gpointer))

static gpointer restore_context_func, call_filter_func;
static gpointer throw_exception_func, rethrow_exception_func, rethrow_preserve_exception_func;
static gpointer throw_corlib_exception_func;

static MonoFtnPtrEHCallback ftnptr_eh_callback;

/*
 * Global flag signaling whenever native unwinding is in progress.
 * Accessed directly from AOTed code.
 * When set, native code should return to their caller until the unwinding
 * is finished.
 */
int mono_llvmonly_do_unwind_flag;

static void mono_walk_stack_full (MonoJitStackWalk func, MonoContext *start_ctx, MonoJitTlsData *jit_tls, MonoLMF *lmf, MonoUnwindOptions unwind_options, gpointer user_data);
static void mono_raise_exception_with_ctx (MonoException *exc, MonoContext *ctx);
static void mono_runtime_walk_stack_with_ctx (MonoJitStackWalk func, MonoContext *start_ctx, MonoUnwindOptions unwind_options, void *user_data);
static gboolean mono_current_thread_has_handle_block_guard (void);
static gboolean mono_install_handler_block_guard (MonoThreadUnwindState *ctx);
static void mono_uninstall_current_handler_block_guard (void);
static gboolean mono_exception_walk_trace_internal (MonoException *ex, MonoExceptionFrameWalk func, gpointer user_data);
static void throw_exception (MonoObject *ex, gboolean rethrow);
static void llvmonly_raise_exception (MonoException *e);
static void llvmonly_reraise_exception (MonoException *e);

static gboolean
first_managed (MonoStackFrameInfo *frame, MonoContext *ctx, gpointer addr)
{
	gpointer *data = (gpointer *)addr;

	if (!frame->managed)
		return FALSE;

	if (!ctx) {
		// FIXME: Happens with llvm_only
		*data = NULL;
		return TRUE;
	}

	*data = frame->frame_addr;
	g_assert (*data);
	return TRUE;
}

static gpointer
mono_thread_get_managed_sp (void)
{
	gpointer addr = NULL;
	mono_walk_stack (first_managed, MONO_UNWIND_NONE, &addr);
	return addr;
}

static void
mini_clear_abort_threshold (void)
{
	MonoJitTlsData *jit_tls = mono_get_jit_tls ();
	jit_tls->abort_exc_stack_threshold = NULL;
}

static void
mini_set_abort_threshold (StackFrameInfo *frame)
{
	gpointer sp = frame->frame_addr;
	MonoJitTlsData *jit_tls = mono_get_jit_tls ();
	// Only move it up, to avoid thrown/caught
	// exceptions lower in the stack from triggering
	// a rethrow
	gboolean above_threshold = (gsize) sp >= (gsize) jit_tls->abort_exc_stack_threshold;
	if (!jit_tls->abort_exc_stack_threshold || above_threshold) {
		jit_tls->abort_exc_stack_threshold = sp;
	}
}

// Note: In the case that the frame is above where the thread abort
// was set we bump the threshold so that functions called from the new,
// higher threshold don't trigger the thread abort exception
static gboolean
mini_above_abort_threshold (void)
{
	gpointer sp = mono_thread_get_managed_sp ();
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();

	if (!sp)
		return TRUE;

	gboolean above_threshold = (gsize) sp >= (gsize) jit_tls->abort_exc_stack_threshold;

	if (above_threshold)
		jit_tls->abort_exc_stack_threshold = sp;

	return above_threshold;
}

static int
mono_get_seq_point_for_native_offset (MonoMethod *method, gint32 native_offset)
{
	SeqPoint sp;
	if (mono_find_prev_seq_point_for_native_offset (method, native_offset, NULL, &sp))
		return sp.il_offset;
	return -1;
}

void
mono_exceptions_init (void)
{
	MonoRuntimeExceptionHandlingCallbacks cbs;
	if (mono_ee_features.use_aot_trampolines) {
		restore_context_func = mono_aot_get_trampoline ("restore_context");
		call_filter_func = mono_aot_get_trampoline ("call_filter");
		throw_exception_func = mono_aot_get_trampoline ("throw_exception");
		rethrow_exception_func = mono_aot_get_trampoline ("rethrow_exception");
		rethrow_preserve_exception_func = mono_aot_get_trampoline ("rethrow_preserve_exception");
	} else if (!mono_llvm_only) {
		MonoTrampInfo *info;

		restore_context_func = mono_arch_get_restore_context (&info, FALSE);
		mono_tramp_info_register (info, NULL);
		call_filter_func = mono_arch_get_call_filter (&info, FALSE);
		mono_tramp_info_register (info, NULL);
		throw_exception_func = mono_arch_get_throw_exception (&info, FALSE);
		mono_tramp_info_register (info, NULL);
		rethrow_exception_func = mono_arch_get_rethrow_exception (&info, FALSE);
		mono_tramp_info_register (info, NULL);
		rethrow_preserve_exception_func = mono_arch_get_rethrow_preserve_exception (&info, FALSE);
		mono_tramp_info_register (info, NULL);
	}

	mono_arch_exceptions_init ();

	cbs.mono_walk_stack_with_ctx = mono_runtime_walk_stack_with_ctx;
	cbs.mono_walk_stack_with_state = mono_walk_stack_with_state;

	if (mono_llvm_only) {
		cbs.mono_raise_exception = llvmonly_raise_exception;
		cbs.mono_reraise_exception = llvmonly_reraise_exception;
	} else {
		cbs.mono_raise_exception = (void (*)(MonoException *))mono_get_throw_exception ();
		cbs.mono_reraise_exception = (void (*)(MonoException *))mono_get_rethrow_exception ();
	}
	cbs.mono_raise_exception_with_ctx = mono_raise_exception_with_ctx;
	cbs.mono_exception_walk_trace = mono_exception_walk_trace;
	cbs.mono_install_handler_block_guard = mono_install_handler_block_guard;
	cbs.mono_uninstall_current_handler_block_guard = mono_uninstall_current_handler_block_guard;
	cbs.mono_current_thread_has_handle_block_guard = mono_current_thread_has_handle_block_guard;
	cbs.mono_clear_abort_threshold = mini_clear_abort_threshold;
	cbs.mono_above_abort_threshold = mini_above_abort_threshold;
	mono_install_eh_callbacks (&cbs);
	mono_install_get_seq_point (mono_get_seq_point_for_native_offset);
}

gpointer
mono_get_throw_exception (void)
{
	g_assert (throw_exception_func);
	return throw_exception_func;
}

gpointer
mono_get_rethrow_exception (void)
{
	g_assert (rethrow_exception_func);
	return rethrow_exception_func;
}

gpointer
mono_get_rethrow_preserve_exception (void)
{
	g_assert (rethrow_preserve_exception_func);
	return rethrow_preserve_exception_func;
}

static void
no_call_filter (void)
{
	g_assert_not_reached ();
}

gpointer
mono_get_call_filter (void)
{
	/* This is called even in llvmonly mode etc. */
	if (!call_filter_func)
		return (gpointer)no_call_filter;
	return call_filter_func;
}

gpointer
mono_get_restore_context (void)
{
	g_assert (restore_context_func);
	return restore_context_func;
}

gpointer
mono_get_throw_corlib_exception (void)
{
	gpointer code = NULL;
	MonoTrampInfo *info;

	/* This depends on corlib classes so cannot be inited in mono_exceptions_init () */
	if (throw_corlib_exception_func)
		return throw_corlib_exception_func;

	if (mono_ee_features.use_aot_trampolines)
		code = mono_aot_get_trampoline ("throw_corlib_exception");
	else {
		code = mono_arch_get_throw_corlib_exception (&info, FALSE);
		mono_tramp_info_register (info, NULL);
	}

	mono_memory_barrier ();

	throw_corlib_exception_func = code;

	return throw_corlib_exception_func;
}

/*
 * mono_get_throw_exception_addr:
 *
 *   Return an address which stores the result of
 * mono_get_throw_exception.
 */
gpointer
mono_get_throw_exception_addr (void)
{
	return &throw_exception_func;
}

gpointer
mono_get_rethrow_preserve_exception_addr (void)
{
	return &rethrow_preserve_exception_func;
}

static gboolean
is_address_protected (MonoJitInfo *ji, MonoJitExceptionInfo *ei, gpointer ip)
{
	MonoTryBlockHoleTableJitInfo *table;
	int i;
	guint32 offset;
	guint16 clause;

	ip = MINI_FTNPTR_TO_ADDR (ip);

	if (ei->try_start > ip || ip >= ei->try_end)
		return FALSE;

	if (!ji->has_try_block_holes)
		return TRUE;

	table = mono_jit_info_get_try_block_hole_table_info (ji);
	offset = (guint32)((char*)ip - (char*)ji->code_start);
	clause = (guint16)(ei - ji->clauses);
	g_assert (clause < ji->num_clauses);

	for (i = 0; i < table->num_holes; ++i) {
		MonoTryBlockHoleJitInfo *hole = &table->holes [i];
		if (hole->clause == clause && hole->offset <= offset && hole->offset + hole->length > offset)
			return FALSE;
	}
	return TRUE;
}

#ifdef HOST_BROWSER
/*
 * MONO_WASM_JIT_EH_JTAB (plan zany-beacon E0): for a JIT EH frame (a record-mode island), answer the clause loops of
 * pass 1/2 from the compiled body's own clause table (interp.c mono_wasm_jit_ehjt_frame: a synthetic jinfo whose
 * addresses encode the clause nesting tree) instead of the interpreter's jinfo for the method -- the foundation for
 * inlining methods with clauses, which the interpreter never had. Bit 1 substitutes, bit 2 compares the two answers
 * clause for clause, in the order the loops test them, and counts disagreements ([wasm-jit ehjt]). Only what the clause
 * loops read changes; callers run this after the stack trace was recorded from the interpreter's jinfo.
 * The interpreter's answer is the inexact one where two clauses share a try start: its address is the innermost
 * containing clause's interpreter try_start, which a shorter clause starting there also covers, so a frame past the
 * shorter clause's end is reported inside it (26.2's FabricModCompat.parseModMetadata, findings log round B2).
 */
static void
wasm_ehjt_frame (StackFrameInfo *frame, MonoJitInfo **ji, gpointer *ip)
{
	extern int mono_wasm_jit_eh_jtab;
	extern gboolean mono_wasm_jit_ehjt_frame (MonoMethodILState *il, MonoJitInfo **ji, gpointer *ip);
	extern void mono_wasm_jit_ehjt_note (gboolean disagree, MonoMethodILState *il, MonoJitInfo *iji, gpointer iip, int na,
		MonoJitExceptionInfo **pa, MonoJitInfo *tji, gpointer tip, int nb, MonoJitExceptionInfo **pb);
	MonoJitInfo *tji = NULL;
	gpointer tip = NULL;

	if (G_LIKELY (!mono_wasm_jit_eh_jtab) || frame->type != FRAME_TYPE_IL_STATE || !frame->il_state)
		return;
	if (!mono_wasm_jit_ehjt_frame (frame->il_state, &tji, &tip))
		return;
	if ((mono_wasm_jit_eh_jtab & 2) && *ji) {
		MonoJitExceptionInfo *pa [32], *pb [32];
		int na = 0, nb = 0;
		for (guint32 i = 0; i < (*ji)->num_clauses && na < 32; i++)
			if (is_address_protected (*ji, &(*ji)->clauses [i], *ip))
				pa [na++] = &(*ji)->clauses [i];
		for (guint32 i = 0; i < tji->num_clauses && nb < 32; i++)
			if (is_address_protected (tji, &tji->clauses [i], tip))
				pb [nb++] = &tji->clauses [i];
		gboolean same = na == nb;
		for (int k = 0; same && k < na; ++k)
			same = pa [k]->flags == pb [k]->flags &&
				(pa [k]->flags != MONO_EXCEPTION_CLAUSE_NONE || pa [k]->data.catch_class == pb [k]->data.catch_class);
		mono_wasm_jit_ehjt_note (!same, frame->il_state, *ji, *ip, na, pa, tji, tip, nb, pb);
	}
	if (mono_wasm_jit_eh_jtab & 1) {
		*ji = tji;
		*ip = tip;
		frame->ji = tji;
	}
}
#endif

#ifdef MONO_ARCH_HAVE_UNWIND_BACKTRACE

#if 0
static gboolean show_native_addresses = TRUE;
#else
static gboolean show_native_addresses = FALSE;
#endif

static _Unwind_Reason_Code
build_stack_trace (struct _Unwind_Context *frame_ctx, void *state)
{
	uintptr_t ip = _Unwind_GetIP (frame_ctx);

	if (show_native_addresses || mono_jit_info_table_find_internal ((char*)ip, TRUE, FALSE)) {
		GList **trace_ips = (GList **)state;
		*trace_ips = g_list_prepend (*trace_ips, (gpointer)ip);
	}

	return _URC_NO_REASON;
}

static GSList*
get_unwind_backtrace (void)
{
	GSList *ips = NULL;

	_Unwind_Backtrace (build_stack_trace, &ips);

	return g_slist_reverse (ips);
}

#else

static GSList*
get_unwind_backtrace (void)
{
	return NULL;
}

#endif

static gboolean
arch_unwind_frame (MonoJitTlsData *jit_tls,
				   MonoJitInfo *ji, MonoContext *ctx,
				   MonoContext *new_ctx, MonoLMF **lmf,
				   host_mgreg_t **save_locations,
				   StackFrameInfo *frame)
{
	if (!ji && *lmf) {
		if (((gsize)(*lmf)->previous_lmf) & 2) {
			MonoLMFExt *ext = (MonoLMFExt*)(*lmf);

			memset (frame, 0, sizeof (StackFrameInfo));
			frame->ji = ji;

			*new_ctx = *ctx;

			if (ext->kind == MONO_LMFEXT_DEBUGGER_INVOKE) {
				/*
				 * This LMF entry is created by the soft debug code to mark transitions to
				 * managed code done during invokes.
				 */
				frame->type = FRAME_TYPE_DEBUGGER_INVOKE;
				memcpy (new_ctx, &ext->ctx, sizeof (MonoContext));
			} else if (ext->kind == MONO_LMFEXT_INTERP_EXIT || ext->kind == MONO_LMFEXT_INTERP_EXIT_WITH_CTX) {
				frame->type = FRAME_TYPE_INTERP_TO_MANAGED;
				frame->interp_exit_data = ext->interp_exit_data;
				if (ext->kind == MONO_LMFEXT_INTERP_EXIT_WITH_CTX) {
					frame->type = FRAME_TYPE_INTERP_TO_MANAGED_WITH_CTX;
					memcpy (new_ctx, &ext->ctx, sizeof (MonoContext));
				}
			} else if (ext->kind == MONO_LMFEXT_JIT_ENTRY) {
				frame->type = FRAME_TYPE_JIT_ENTRY;
			} else if (ext->kind == MONO_LMFEXT_IL_STATE) {
				frame->type = FRAME_TYPE_IL_STATE;
				frame->managed = TRUE;
				frame->method = ext->il_state->method;
				frame->actual_method = ext->il_state->method;
				frame->il_state = ext->il_state;

				// FIXME: Do this somewhere else ?
				ERROR_DECL (error);
				frame->ji = mini_get_interp_callbacks ()->compile_interp_method (frame->method, ext->il_state, error);
				mono_error_assert_ok (error);
				g_assert (frame->ji);

				/* Find try clause containing IL offset.
				 *
				 * Ask the interpreter first, which snapshots the IL try ranges at transform time. The header
				 * parse below is the fallback, and it is worth avoiding: mono_method_get_header_checked
				 * "is allocated from malloc memory ... the user needs to free it" (loader.c), and
				 * mono_metadata_free_mh then frees the header AND one MonoType per local. That is several
				 * malloc/free pairs PER FRAME PER UNWIND, and on wasm every one of them contends the single
				 * dlmalloc lock across 16+ pthreads.
				 *
				 * Measured on this workload's boot: v8::base::Mutex::Lock is 9.27% of samples, 94.8% of those
				 * also contain dlmalloc/dlfree, 96.6% are under exception handling, and 83.0% contain
				 * mono_method_get_header_internal -- i.e. this line. It was the single largest identified boot
				 * cost, and it is pure bookkeeping: only try_offset/try_len are ever read from the header. */
				int il_offset = ((MonoMethodILState*)frame->il_state)->il_offset;
#ifdef HOST_BROWSER
				{   /* MONO_WASM_JIT_EH_INLINE (plan E1): an EH-inlined instance's position -> its root call site */
					extern int mono_wasm_jit_ehrec_root_il (MonoMethodILState *il);
					il_offset = mono_wasm_jit_ehrec_root_il ((MonoMethodILState*)frame->il_state);
				}
#endif
				int clause_index = mini_get_interp_callbacks ()->find_il_clause_for_offset (frame->method, frame->il_state, il_offset);

				if (clause_index == -2) {
					MonoMethodHeader *header = mono_method_get_header_checked (frame->method, error);
					mono_error_assert_ok (error);

					clause_index = -1;
					for (guint i = 0; i < header->num_clauses; ++i) {
						if (GINT_TO_UINT32(il_offset) >= header->clauses [i].try_offset && GINT_TO_UINT32(il_offset) < header->clauses [i].try_offset + header->clauses [i].try_len) {
							clause_index = i;
							break;
						}
					}

					mono_metadata_free_mh (header);
				}

				if (clause_index == -1) {
					frame->native_offset = 0xffffff;
				} else {
					/* Set ctx->ip to the beginning of the corresponding interpreter try clause */
					g_assert (GINT_TO_UINT32(clause_index) < frame->ji->num_clauses);
					frame->native_offset = GPTRDIFF_TO_INT ((guint8*)frame->ji->clauses [clause_index].try_start - (guint8*)frame->ji->code_start);
				}
			} else {
				/* Unreachable by construction: the block is entered on previous_lmf & 2 ("this is an LMFExt")
				 * and every defined kind is handled above (mini-runtime.h: DEBUGGER_INVOKE=1 .. IL_STATE=5). So
				 * getting here means kind is 0 or out of range -- an LMFExt published with the ext bit set whose
				 * kind was never initialized, or whose memory was clobbered.
				 *
				 * Identify the producer before dying. This is NOT the stale-LMF fault that cfcf341f867 /
				 * 2c5979f0d40 chased: WASM_JIT_LMF_NULL_METHOD stays silent across every occurrence here, i.e.
				 * (*lmf)->method is plausible and only `kind` is wrong. Reached deterministically (215 times in
				 * one boot) by the IKVM generational trampoline once its recompiled DynamicMethods are live, so
				 * the workload that prints this is the reproducer the earlier hunt lacked. */
				static int bad_kind_reported;
				if (bad_kind_reported < 8) {
					bad_kind_reported++;
					printf ("WASM_JIT_LMFEXT_BAD_KIND: kind=%d lmf=%p previous_lmf=%p method=%p ji=%p first_lmf=%p\n",
						ext->kind, (void *) *lmf, (void *) (*lmf)->previous_lmf, (void *) (*lmf)->method,
						(void *) ji, (void *) jit_tls->first_lmf);
				}

				/* Recovering here was TRIED and is worse: `return FALSE` ends the walk, the in-flight exception
				 * then never finds its handler, and the process WEDGES instead of aborting -- measured as a 90s
				 * no-output stall where the abort had at least been immediate and diagnosable. So keep the assert.
				 *
				 * That also rules out extending cfcf341f867's consumer-side recovery to this branch as a
				 * workaround. Its guard covers the direction where the wild store CLEARS bit 2, so the ext is
				 * misread as a plain LMF and caught by wasm_lmf_method_plausible; here bit 2 is SET on something
				 * that is not an LMFExt. Same corruption, opposite branch -- but the corrupted frame is load
				 * bearing for exception dispatch, so it cannot simply be skipped. The producer of the wild store
				 * is what needs finding. */
				g_assert_not_reached ();
			}

			*lmf = (MonoLMF *)(((gsize)(*lmf)->previous_lmf) & ~3);

			return TRUE;
		}
	}

	return mono_arch_unwind_frame (jit_tls, ji, ctx, new_ctx, lmf, save_locations, frame);
}

/*
 * find_jit_info:
 *
 * Translate between the mono_arch_unwind_frame function and the old API.
 */
static MonoJitInfo *
find_jit_info (MonoJitTlsData *jit_tls, MonoJitInfo *res, MonoJitInfo *prev_ji, MonoContext *ctx,
			   MonoContext *new_ctx, MonoLMF **lmf, gboolean *managed)
{
	StackFrameInfo frame;
	MonoJitInfo *ji;
	gboolean err;
	gpointer ip = MONO_CONTEXT_GET_IP (ctx);

	/* Avoid costly table lookup during stack overflow */
	if (prev_ji && (ip > prev_ji->code_start && ((guint8*)ip < ((guint8*)prev_ji->code_start) + prev_ji->code_size)))
		ji = prev_ji;
	else
		ji = mini_jit_info_table_find (ip);

	if (managed)
		*managed = FALSE;

	err = arch_unwind_frame (jit_tls, ji, ctx, new_ctx, lmf, NULL, &frame);
	if (!err)
		return (MonoJitInfo *)-1;

	if (*lmf && ((*lmf) != jit_tls->first_lmf) && ((gpointer)MONO_CONTEXT_GET_SP (new_ctx) >= (gpointer)(*lmf))) {
		/*
		 * Remove any unused lmf.
		 * Mask out the lower bits which might be used to hold additional information.
		 */
		*lmf = (MonoLMF *)(((gsize)(*lmf)->previous_lmf) & ~(TARGET_SIZEOF_VOID_P -1));
	}

	/* Convert between the new and the old APIs */
	switch (frame.type) {
	case FRAME_TYPE_MANAGED:
		if (managed)
			*managed = TRUE;
		return frame.ji;
	case FRAME_TYPE_TRAMPOLINE:
		return frame.ji;
	case FRAME_TYPE_MANAGED_TO_NATIVE:
		if (frame.ji)
			return frame.ji;
		else {
			memset (res, 0, sizeof (MonoJitInfo));
			res->d.method = frame.method;
			return res;
		}
	case FRAME_TYPE_DEBUGGER_INVOKE: {
		MonoContext tmp_ctx;

		/*
		 * The normal exception handling code can't handle this frame, so just
		 * skip it.
		 */
		ji = find_jit_info (jit_tls, res, NULL, new_ctx, &tmp_ctx, lmf, managed);
		memcpy (new_ctx, &tmp_ctx, sizeof (MonoContext));
		return ji;
	}
	default:
		g_assert_not_reached ();
		return NULL;
	}
}

/* mono_find_jit_info:
 *
 * This function is used to gather information from @ctx. It return the
 * MonoJitInfo of the corresponding function, unwinds one stack frame and
 * stores the resulting context into @new_ctx. It also stores a string
 * describing the stack location into @trace (if not NULL), and modifies
 * the @lmf if necessary. @native_offset return the IP offset from the
 * start of the function or -1 if that info is not available.
 */
MonoJitInfo *
mono_find_jit_info (MonoJitTlsData *jit_tls, MonoJitInfo *res, MonoJitInfo *prev_ji, MonoContext *ctx,
					MonoContext *new_ctx, char **trace, MonoLMF **lmf, int *native_offset,
					gboolean *managed)
{
	gboolean managed2;
	gpointer ip = MONO_CONTEXT_GET_IP (ctx);
	MonoJitInfo *ji;
	MonoMethod *method = NULL;

	if (trace)
		*trace = NULL;

	if (native_offset)
		*native_offset = -1;

	if (managed)
		*managed = FALSE;

	ji = find_jit_info (jit_tls, res, prev_ji, ctx, new_ctx, lmf, &managed2);

	if (ji == (gpointer)-1)
		return ji;

	if (ji && !ji->is_trampoline && !ji->async)
		method = jinfo_get_method (ji);

	if (managed2 || (method && method->wrapper_type)) {
		const char *real_ip, *start;
		gint32 offset;

		start = (const char *)ji->code_start;
		if (!managed2)
			/* ctx->ip points into native code */
			real_ip = (const char*)MONO_CONTEXT_GET_IP (new_ctx);
		else
			real_ip = (const char*)ip;

		real_ip = (const char*)MINI_FTNPTR_TO_ADDR (real_ip);
		if ((real_ip >= start) && (real_ip <= start + ji->code_size))
			offset = GPTRDIFF_TO_INT32 (real_ip - start);
		else
			offset = -1;

		if (native_offset)
			*native_offset = offset;

		if (managed)
			if (!method->wrapper_type || method->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD)
				*managed = TRUE;

		if (trace)
			*trace = mono_debug_print_stack_frame (method, offset, NULL);
	} else {
		if (trace) {
			char *fname = mono_method_full_name (jinfo_get_method (res), TRUE);
			*trace = g_strdup_printf ("in (unmanaged) %s", fname);
			g_free (fname);
		}
	}

	return ji;
}

/*
 * mono_find_jit_info_ext:
 *
 *   A version of mono_find_jit_info which returns all data in the StackFrameInfo
 * structure.
 * A note about frames of type FRAME_TYPE_MANAGED_TO_NATIVE:
 * - These frames are used to mark managed-to-native transitions, so CTX will refer to native
 * code, and new_ctx will refer to the last managed frame. The caller should unwind once more
 * to obtain the last managed frame.
 * If SAVE_LOCATIONS is not NULL, it should point to an array of size MONO_MAX_IREGS.
 * On return, it will be filled with the locations where callee saved registers are saved
 * by the current frame. This is returned outside of StackFrameInfo because it can be
 * quite large on some platforms.
 * If ASYNC true, this function will be async safe, but some fields of frame and frame->ji will
 * not be set.
 */
gboolean
mono_find_jit_info_ext (MonoJitTlsData *jit_tls,
						MonoJitInfo *prev_ji, MonoContext *ctx,
						MonoContext *new_ctx, char **trace, MonoLMF **lmf,
						host_mgreg_t **save_locations,
						StackFrameInfo *frame)
{
	gboolean err;
	gpointer ip = MONO_CONTEXT_GET_IP (ctx);
	MonoJitInfo *ji;
	MonoMethod *method = NULL;
	gboolean async = mono_thread_info_is_async_context ();

	if (trace)
		*trace = NULL;

	/* Avoid costly table lookup during stack overflow */
	if (prev_ji && (ip > prev_ji->code_start && ((guint8*)ip < ((guint8*)prev_ji->code_start) + prev_ji->code_size)))
		ji = prev_ji;
	else
		ji = mini_jit_info_table_find_ext (ip, TRUE);

	if (save_locations)
		memset (save_locations, 0, MONO_MAX_IREGS * sizeof (host_mgreg_t*));

	err = arch_unwind_frame (jit_tls, ji, ctx, new_ctx, lmf, save_locations, frame);
	if (!err)
		return FALSE;

	gboolean not_i2m = frame->type != FRAME_TYPE_INTERP_TO_MANAGED && frame->type != FRAME_TYPE_INTERP_TO_MANAGED_WITH_CTX;

	if (not_i2m && *lmf && ((*lmf) != jit_tls->first_lmf) && ((gpointer)MONO_CONTEXT_GET_SP (new_ctx) >= (gpointer)(*lmf))) {
		/*
		 * Remove any unused lmf.
		 * Mask out the lower bits which might be used to hold additional information.
		 */
		*lmf = (MonoLMF *)(((gsize)(*lmf)->previous_lmf) & ~(TARGET_SIZEOF_VOID_P -1));
	}

	if (frame->ji && !frame->ji->is_trampoline && !frame->ji->async)
		method = jinfo_get_method (frame->ji);

	if (frame->type == FRAME_TYPE_MANAGED && method) {
		if (!method->wrapper_type || method->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD)
			frame->managed = TRUE;
	}

	if (frame->type == FRAME_TYPE_MANAGED_TO_NATIVE) {
		/*
		 * This type of frame is just a marker, the caller should unwind once more to get the
		 * last managed frame.
		 */
		frame->ji = NULL;
		frame->method = NULL;
	}

	if (frame->type != FRAME_TYPE_IL_STATE)
		frame->native_offset = -1;
	frame->async_context = async;
	frame->frame_addr = MONO_CONTEXT_GET_SP (ctx);

	ji = frame->ji;

	if (frame->type == FRAME_TYPE_MANAGED)
		frame->method = method;

	if (ji && (frame->managed || (method && method->wrapper_type))) {
		const char *real_ip, *start;

		start = (const char *)ji->code_start;
		if (frame->type == FRAME_TYPE_MANAGED)
			real_ip = (const char*)ip;
		else
			/* ctx->ip points into native code */
			real_ip = (const char*)MONO_CONTEXT_GET_IP (new_ctx);

		if (frame->type != FRAME_TYPE_IL_STATE) {
			if ((real_ip >= start) && (real_ip <= start + ji->code_size))
				frame->native_offset = GPTRDIFF_TO_INT (real_ip - start);
			else {
				frame->native_offset = -1;
			}
		}

		if (trace)
			*trace = mono_debug_print_stack_frame (method, frame->native_offset, NULL);
	} else {
		if (trace && frame->method) {
			char *fname = mono_method_full_name (frame->method, TRUE);
			*trace = g_strdup_printf ("in (unmanaged) %s", fname);
			g_free (fname);
		}
	}

	return TRUE;
}

typedef struct {
	gboolean in_interp;
	MonoInterpStackIter interp_iter;
	gpointer last_frame_addr;
} Unwinder;

static void
unwinder_init (Unwinder *unwinder)
{
	memset (unwinder, 0, sizeof (Unwinder));
}

#if defined(__GNUC__) && defined(TARGET_ARM64) && !defined(__clang__)
/* gcc 4.9.2 seems to miscompile this on arm64 */
static __attribute__((optimize("O0"))) gboolean
#else
static gboolean
#endif
unwinder_unwind_frame (Unwinder *unwinder,
					   MonoJitTlsData *jit_tls,
					   MonoJitInfo *prev_ji, MonoContext *ctx,
					   MonoContext *new_ctx, char **trace, MonoLMF **lmf,
					   host_mgreg_t **save_locations,
					   StackFrameInfo *frame)
{
	if (unwinder->in_interp) {
		memcpy (new_ctx, ctx, sizeof (MonoContext));

		/* Process debugger invokes */
		/* The DEBUGGER_INVOKE should be returned before the first interpreter frame for the invoke */
		if (unwinder->last_frame_addr < (gpointer)(*lmf)) {
			if (((gsize)(*lmf)->previous_lmf) & 2) {
				MonoLMFExt *ext = (MonoLMFExt*)(*lmf);
				if (ext->kind == MONO_LMFEXT_DEBUGGER_INVOKE) {
					*lmf = (MonoLMF *)(((gsize)(*lmf)->previous_lmf) & ~7);
					frame->type = FRAME_TYPE_DEBUGGER_INVOKE;
					return TRUE;
				}
			}
		}

		unwinder->in_interp = mini_get_interp_callbacks ()->frame_iter_next (&unwinder->interp_iter, frame);
		if (frame->type == FRAME_TYPE_INTERP) {
			const gpointer parent = mini_get_interp_callbacks ()->frame_get_parent (frame->interp_frame);
			unwinder->last_frame_addr = parent;
		}

		if (!unwinder->in_interp)
			frame->type = FRAME_TYPE_INTERP_ENTRY;
		return TRUE;
	} else {
		gboolean res = mono_find_jit_info_ext (jit_tls, prev_ji, ctx, new_ctx, trace, lmf,
											   save_locations, frame);
		if (!res)
			return FALSE;
		if (frame->type == FRAME_TYPE_INTERP_TO_MANAGED || frame->type == FRAME_TYPE_INTERP_TO_MANAGED_WITH_CTX) {
			unwinder->in_interp = TRUE;
			mini_get_interp_callbacks ()->frame_iter_init (&unwinder->interp_iter, frame->interp_exit_data);
		}
		unwinder->last_frame_addr = frame->frame_addr;
		return TRUE;
	}
}

/*
 * This function is async-safe.
 */
gpointer
mono_get_generic_info_from_stack_frame (MonoJitInfo *ji, MonoContext *ctx)
{
	MonoGenericJitInfo *gi;
	MonoMethod *method;
	gpointer info;

	if (!ji->has_generic_jit_info)
		return NULL;
	gi = mono_jit_info_get_generic_jit_info (ji);
	if (!gi->has_this)
		return NULL;

	info = NULL;
	/*
	 * Search location list if available, it contains the precise location of the
	 * argument for every pc offset, even if the method was interrupted while it was in
	 * its prolog.
	 */
	if (gi->nlocs) {
		size_t offset = (gsize)MONO_CONTEXT_GET_IP (ctx) - (gsize)ji->code_start;
		int i;

		for (i = 0; i < gi->nlocs; ++i) {
			MonoDwarfLocListEntry *entry = &gi->locations [i];

			if (offset >= GINT_TO_SIZE(entry->from) && (offset < GINT_TO_UINT(entry->to) || entry->to == 0)) {
				if (entry->is_reg)
					info = (gpointer)mono_arch_context_get_int_reg (ctx, entry->reg);
				else
					info = *(gpointer*)(gpointer)((char*)mono_arch_context_get_int_reg (ctx, entry->reg) + entry->offset);
				break;
			}
		}
		g_assert (i < gi->nlocs);
	} else {
		if (gi->this_in_reg)
			info = (gpointer)mono_arch_context_get_int_reg (ctx, gi->this_reg);
		else
			info = *(gpointer*)(gpointer)((char*)mono_arch_context_get_int_reg (ctx, gi->this_reg) +
										  gi->this_offset);
	}

	method = jinfo_get_method (ji);
	if (mono_method_get_context (method)->method_inst || m_method_is_static (method) || m_class_is_valuetype (method->klass) || mini_method_is_default_method (method)) {
		/* A MonoMethodRuntimeGenericContext* */
		return info;
	} else {
		/* Avoid returning a managed object */
		MonoObject *this_obj = (MonoObject *)info;

		return this_obj ? this_obj->vtable : NULL;
	}
}

/*
 * generic_info is either a MonoMethodRuntimeGenericContext or a MonoVTable.
 */
MonoGenericContext
mono_get_generic_context_from_stack_frame (MonoJitInfo *ji, gpointer generic_info)
{
	MonoGenericContext context = { NULL, NULL };
	MonoClass *klass, *method_container_class;
	MonoMethod *method;

	g_assert (generic_info);

	method = jinfo_get_method (ji);
	g_assert (method->is_inflated);
	if (mono_method_get_context (method)->method_inst || mini_method_is_default_method (method) || m_method_is_static (method) || m_class_is_valuetype (method->klass)) {
		MonoMethodRuntimeGenericContext *mrgctx = (MonoMethodRuntimeGenericContext *)generic_info;

		klass = mrgctx->class_vtable->klass;
		context.method_inst = mrgctx->method_inst;
	} else {
		MonoVTable *vtable = (MonoVTable *)generic_info;

		klass = vtable->klass;
	}

	//g_assert (!mono_class_is_gtd (method->klass));
	if (mono_class_is_ginst (method->klass))
		method_container_class = mono_class_get_generic_class (method->klass)->container_class;
	else
		method_container_class = method->klass;

	if (mini_method_is_default_method (method)) {
		if (mono_class_is_ginst (klass) || mono_class_is_gtd (klass))
			context.class_inst = mini_class_get_context (klass)->class_inst;
		return context;
	}

	/* class might refer to a subclass of method's class */
	while (!(klass == method->klass || (mono_class_is_ginst (klass) && mono_class_get_generic_class (klass)->container_class == method_container_class))) {
		klass = m_class_get_parent (klass);
		g_assert (klass);
	}

	if (mono_class_is_ginst (klass) || mono_class_is_gtd (klass))
		context.class_inst = mini_class_get_context (klass)->class_inst;

	if (mono_class_is_ginst (klass))
		g_assert (mono_class_has_parent_and_ignore_generics (mono_class_get_generic_class (klass)->container_class, method_container_class));
	else
		g_assert (mono_class_has_parent_and_ignore_generics (klass, method_container_class));

	return context;
}


static MonoMethod*
get_method_from_stack_frame (MonoJitInfo *ji, gpointer generic_info)
{
	ERROR_DECL (error);
	MonoGenericContext context;
	MonoMethod *method;

	if (!ji->has_generic_jit_info || !mono_jit_info_get_generic_jit_info (ji)->has_this || !generic_info)
		return jinfo_get_method (ji);
	context = mono_get_generic_context_from_stack_frame (ji, generic_info);

	method = jinfo_get_method (ji);
	method = mono_method_get_declaring_generic_method (method);
	method = mono_class_inflate_generic_method_checked (method, &context, error);
	g_assert (is_ok (error)); /* FIXME don't swallow the error */

	return method;
}

/**
 * mono_exception_walk_native_trace:
 * \param ex The exception object whose frames should be walked
 * \param func callback to call for each stack frame
 * \param user_data data passed to the callback
 * This function walks the stacktrace of an exception. For
 * each frame the callback function is called with the relevant info.
 * The walk ends when no more stack frames are found or when the callback
 * returns a TRUE value.
 */

gboolean
mono_exception_walk_trace (MonoException *ex, MonoExceptionFrameWalk func, gpointer user_data)
{
	gboolean res;

	MONO_ENTER_GC_UNSAFE;
	res = mono_exception_walk_trace_internal (ex, func, user_data);
	MONO_EXIT_GC_UNSAFE;
	return res;
}

static gboolean
mono_exception_stackframe_obj_walk (MonoStackFrame *captured_frame, MonoExceptionFrameWalk func, gpointer user_data)
{
	if (!captured_frame)
		return TRUE;

	gpointer ip = GINT_TO_POINTER (captured_frame->method_address + captured_frame->native_offset);
	MonoJitInfo *ji = mono_jit_info_table_find_internal (ip, TRUE, TRUE);

	// Other domain maybe?
	if (!ji)
		return FALSE;
	MonoMethod *method = jinfo_get_method (ji);

	gboolean r = func (method, GINT_TO_POINTER (captured_frame->method_address), captured_frame->native_offset, TRUE, user_data);
	if (r)
		return TRUE;

	return FALSE;
}

static gboolean
mono_exception_stacktrace_obj_walk (MonoStackTrace *st, MonoExceptionFrameWalk func, gpointer user_data)
{
	int num_captured = st->captured_traces ? mono_array_length_internal (st->captured_traces) : 0;
	for (int i=0; i < num_captured; i++) {
		MonoStackTrace *curr_trace = mono_array_get_fast (st->captured_traces, MonoStackTrace *, i);
		mono_exception_stacktrace_obj_walk (curr_trace, func, user_data);
	}

	int num_frames = st->frames ? mono_array_length_internal (st->frames) : 0;
	for (int frame = 0; frame < num_frames; frame++) {
		gboolean r = mono_exception_stackframe_obj_walk (mono_array_get_fast (st->frames, MonoStackFrame *, frame), func, user_data);
		if (r)
			return TRUE;
	}

	return TRUE;
}

gboolean
mono_exception_walk_trace_internal (MonoException *ex, MonoExceptionFrameWalk func, gpointer user_data)
{
	MONO_REQ_GC_UNSAFE_MODE;

	MonoArray *ta = ex->trace_ips;

	/* Exception is not thrown yet */
	if (ta == NULL)
		return FALSE;

	int len = mono_array_length_internal (ta) / TRACE_IP_ENTRY_SIZE;
	gboolean otherwise_has_traces = len > 0;

	for (int i = 0; i < len; i++) {
		ExceptionTraceIp trace_ip;

		memcpy (&trace_ip, mono_array_addr_fast (ta, ExceptionTraceIp, i), sizeof (ExceptionTraceIp));
		gpointer ip = trace_ip.ip;
		gpointer generic_info = trace_ip.generic_info;

		MonoJitInfo *ji = NULL;
		if (trace_ip.ji) {
			ji = trace_ip.ji;
		} else {
			ji = mono_jit_info_table_find_internal (ip, TRUE, FALSE);
		}

		if (generic_info == WASM_SW_TRACE_TAG && ji) {
			/* a frame the V8-assisted walk recorded: no native offset exists; `ip` holds the IL offset (WASM_SW_TRACE_IP) */
			if (func (jinfo_get_method (ji), ji->code_start, 0, TRUE, user_data))
				break;
			continue;
		}

		if (ji == NULL) {
			gboolean r;
			MONO_ENTER_GC_SAFE;
			r = func (NULL, ip, 0, FALSE, user_data);
			MONO_EXIT_GC_SAFE;
			if (r)
				break;
		} else {
			MonoMethod *method = get_method_from_stack_frame (ji, generic_info);
			if (func (method, ji->code_start, (char *) ip - (char *) ji->code_start, TRUE, user_data))
				break;
		}
	}

	ta = (MonoArray *) ex->captured_traces;
	len = ta ? mono_array_length_internal (ta) : 0;
	gboolean captured_has_traces = len > 0;

	for (int i = 0; i < len; i++) {
		MonoStackTrace *captured_trace = mono_array_get_fast (ta, MonoStackTrace *, i);
		if (!captured_trace)
			break;

		mono_exception_stacktrace_obj_walk (captured_trace, func, user_data);
	}

	return captured_has_traces || otherwise_has_traces;
}

/* --- the current thread's trace in ONE walk ------------------------------------------------------------------------
 *
 * StackTrace.InitializeForCurrentThread used to build a trace by constructing `new StackFrame (skip++)` until one came
 * back empty: a full walk per frame, quadratic in depth. It now calls GetTrace with a null exception, which lands here.
 * Which frames to drop is decided by what they ARE -- the leading run of System.Diagnostics.StackFrame/StackTrace
 * frames, wrappers never reported -- not by a constant: the +2 the old loop added counted frames the walker could not
 * always see (AOT'd CoreLib was invisible on wasm until R516), and LLVM may inline among them. */

typedef struct {
	MonoMethod *method;
	int il_offset;
	int native_offset;
} CurTraceFrame;

/* A frame a trace reports: managed code, no wrapper other than a dynamic method. */
static gboolean
trace_frame_reportable (StackFrameInfo *f, MonoMethod **out)
{
	MonoMethod *m;
	if (f->type != FRAME_TYPE_INTERP && f->type != FRAME_TYPE_MANAGED && f->type != FRAME_TYPE_IL_STATE)
		return FALSE;
	m = f->actual_method ? f->actual_method : f->method;
	if (!m && f->ji)
		m = jinfo_get_method (f->ji);
	if (!m || (m->wrapper_type != MONO_WRAPPER_NONE && m->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD))
		return FALSE;
	*out = m;
	return TRUE;
}

/* A frame the stack-trace API itself contributes. */
static gboolean
trace_frame_is_stack_api (MonoMethod *m)
{
	MonoClass *k = m ? m->klass : NULL;
	const char *name;
	if (!k || m_class_get_image (k) != mono_defaults.corlib || strcmp (m_class_get_name_space (k), "System.Diagnostics"))
		return FALSE;
	name = m_class_get_name (k);
	return !strcmp (name, "StackFrame") || !strcmp (name, "StackTrace");
}

static gboolean
cur_trace_collect (StackFrameInfo *frame, MonoContext *ctx, gpointer data)
{
	CurTraceFrame t;
	if (!trace_frame_reportable (frame, &t.method))
		return FALSE;
	t.native_offset = frame->native_offset;
	t.il_offset = frame->il_offset;
	if (frame->type == FRAME_TYPE_IL_STATE && frame->il_state) {
#ifdef HOST_BROWSER
		extern int mono_wasm_jit_ehrec_root_il (MonoMethodILState *il);
		t.il_offset = mono_wasm_jit_ehrec_root_il ((MonoMethodILState *) frame->il_state);   /* plan E1 */
#else
		t.il_offset = ((MonoMethodILState *) frame->il_state)->il_offset;
#endif
	}
	g_array_append_val ((GArray *) data, t);
	return FALSE;
}

#ifdef HOST_BROWSER
static __thread int wasm_sw_consumer;   /* which API the next current-thread walk_stack_full serves, for the census */
static __thread gboolean wasm_sw_force_legacy;   /* the verify pass's own legacy walk */
static void wasm_sw_verify (GArray *merged, MonoContext *start_ctx, MonoJitTlsData *jit_tls, MonoLMF *lmf);
#endif

#ifdef HOST_BROWSER
/* Pass 1's view of the V8-assisted walk: the merged frames of the stack the exception was thrown on, copied out (pass
 * 1 runs filters, i.e. managed code, while it walks), and how far its trace has got through them. */
typedef struct {
	MonoWasmSwFrame *frames;
	int n, next;
	gboolean on;
	gboolean cut;   /* frames is the top of the stack only: past its end, wasm_sw_exc_extend takes the full walk */
} WasmSwExc;

/* MONO_WASM_EXC_SW_PREFIX: V8 frames in pass 1's first capture; 0 = capture the whole stack at every throw. A throw costs
 * a V8 capture of every frame it takes (~4 us a frame on the desktop E-cores: V8 summarizes each wasm frame by walking its
 * code's source positions, frames.cc WasmFrame::Summarize), but a caught exception's trace ends at its handler, which is
 * usually near the top: 26.4.1's RunningOnDifferentThreadException, thrown ~300 times a second in game on the Netty
 * threads, is caught ~8 managed frames up a 48-164-frame stack (2026-12-21, MONO_WASM_EXC_SAMPLE). Per walk, 26.4.1 GL in
 * game, desktop E-cores, n=1 each (findings 2026-12-21): whole stack 455 us; 48 frames 178 us, 0 of 96,876 extended;
 * 24 frames 104 us, 5 extended; 16 frames 95 us, 3,661 extended (each extension is a second, whole capture). */
static int wasm_exc_sw_prefix = 24;

/* MONO_WASM_EXC_REUSED: 1 = a fresh throw (`throw x`, not a rethrow) of an exception object that an earlier throw left a
 * trace on is traced by mono's own unwinder, which sees interpreter frames and frames with clauses (every trace before
 * R516), and takes no V8 capture; 0 = the V8-assisted trace for these too. Throwing one instance again and again is how
 * Java code throws a stackless exception: 26.4.1's PacketUtils throws the singleton
 * RunningOnDifferentThreadException.RUNNING_ON_DIFFERENT_THREAD for every packet that arrives on a Netty thread, ~300 a
 * second in game. IKVM reads a Java throwable's CLR trace only while its Java trace is unassigned
 * (ExceptionHelper.MapException), and the first catch that uses an instance assigns it. What reads the shorter trace:
 * a .NET `throw ex` of a caught instance (Exception.StackTrace), and a Java throwable that only catches which ignored it
 * have seen so far. An ExceptionDispatchInfo throw keeps the V8 trace (captured_traces is set). */
static int wasm_exc_reused_legacy = 1;
static gint32 wasm_exc_knobs_read;
static __thread MonoException *wasm_exc_reused;   /* compared, never dereferenced */

static void
wasm_exc_read_knobs (void)
{
	const char *v;
	if (wasm_exc_knobs_read)
		return;
	v = g_getenv ("MONO_WASM_EXC_SW_PREFIX");
	if (v && *v)
		wasm_exc_sw_prefix = MAX (atoi (v), 0);
	v = g_getenv ("MONO_WASM_EXC_REUSED");
	if (v && *v)
		wasm_exc_reused_legacy = atoi (v) != 0;
	wasm_exc_knobs_read = 1;
}

/* Called by the interpreter's and the JIT's throw paths for a fresh throw, BEFORE they clear the object's trace. The
 * llvmonly (AOT) throw clears nothing, so its re-thrown instances already reach pass 1 with initial_trace_ips set. */
void
mono_wasm_exc_note_fresh_throw (MonoException *mex)
{
	wasm_exc_reused = (mex->trace_ips && !mex->captured_traces) ? mex : NULL;
}

/* Whether pass 1 for mono_ex should skip the V8 capture because mono_wasm_exc_note_fresh_throw saw it thrown before. */
static gboolean
wasm_exc_take_reused (MonoException *mono_ex)
{
	MonoException *r = wasm_exc_reused;
	wasm_exc_reused = NULL;
	if (!mono_ex || r != mono_ex)
		return FALSE;
	wasm_exc_read_knobs ();
	if (!wasm_exc_reused_legacy)
		return FALSE;
	mono_wasm_stackwalk_note_exc_reused ();
	return TRUE;
}

static gboolean
wasm_sw_exc_capture (WasmSwExc *x, int want)
{
	MonoWasmSwFrame *sw;
	int n = mono_wasm_stackwalk_begin (MONO_WASM_SW_C_EXC, want, &sw);
	if (n < 0)
		return FALSE;
	g_free (x->frames);
	x->frames = (MonoWasmSwFrame *) g_memdup (sw, (guint) (sizeof (MonoWasmSwFrame) * (gsize) MAX (n, 1)));
	x->n = n;
	x->cut = want < 0 && mono_wasm_stackwalk_last_cut ();
	mono_wasm_stackwalk_end ();
	return TRUE;
}

/* The unwinder got past a cut capture: take the whole stack. The frames already recorded are the same top frames in the
 * full walk (both merge top down), so x->next stays a valid cursor. FALSE = the full walk failed, and the caller hands the
 * rest of the trace to the legacy recording, as it does for any frame out of step. */
static gboolean
wasm_sw_exc_extend (WasmSwExc *x)
{
	if (!x->cut)
		return FALSE;
	mono_wasm_stackwalk_note_exc_extend ();
	x->cut = FALSE;
	return wasm_sw_exc_capture (x, 0);
}

/* MONO_WASM_EXC_SAMPLE=<N>: every Nth exception dispatched (process-wide) prints `[wasm-exc] #k <class> <thread>` and its
 * first frames from the V8-assisted walk. Diagnostic: 0 = off. Asks which exceptions the game throws in steady state
 * (2026-12-21: ~475 a second on 264n in game, nearly every `[wasm-jit stackwalk]` walk). */
static int wasm_exc_sample = -1;
static gint32 wasm_exc_seq;

static void
wasm_exc_sample_print (MonoException *mono_ex, MonoWasmSwFrame *sw, int n)
{
	gint32 k;
	if (wasm_exc_sample < 0) {
		const char *v = g_getenv ("MONO_WASM_EXC_SAMPLE");
		wasm_exc_sample = (v && *v) ? MAX (atoi (v), 0) : 0;
	}
	if (wasm_exc_sample <= 0)
		return;
	k = mono_atomic_inc_i32 (&wasm_exc_seq);
	if (k % wasm_exc_sample != 1 % wasm_exc_sample)
		return;
	MonoClass *klass = mono_ex->object.vtable->klass;
	GString *s = g_string_new (NULL);
	char *tname = mono_thread_get_name_utf8 (mono_thread_current ());
	g_string_append_printf (s, "[wasm-exc] #%d %s.%s thread=%s n=%d |", k, m_class_get_name_space (klass), m_class_get_name (klass),
		tname ? tname : "?", n);
	g_free (tname);
	for (int i = 0; i < n && i < 10; ++i) {
		MonoMethod *m = sw [i].sfi.actual_method ? sw [i].sfi.actual_method : sw [i].sfi.method;
		if (!m && sw [i].sfi.ji)
			m = jinfo_get_method (sw [i].sfi.ji);
		if (m)
			g_string_append_printf (s, " %c:%s.%s::%s", sw [i].src == MONO_WASM_SW_SRC_INTERP ? 'i' : sw [i].src == MONO_WASM_SW_SRC_JIT ? 'j' : 'a',
				m_class_get_name_space (m->klass), m_class_get_name (m->klass), m->name);
		else
			g_string_append (s, " ?");
	}
	printf ("%s\n", s->str);
	g_string_free (s, TRUE);
}

static void
wasm_sw_exc_begin (WasmSwExc *x, MonoException *mono_ex)
{
	memset (x, 0, sizeof (*x));
	if (!mono_ex)
		return;
	wasm_exc_read_knobs ();
	if (!wasm_sw_exc_capture (x, wasm_exc_sw_prefix > 0 ? -wasm_exc_sw_prefix : 0))
		return;
	x->on = TRUE;
	wasm_exc_sample_print (mono_ex, x->frames, x->n);
}

static void
wasm_sw_exc_end (WasmSwExc *x)
{
	g_free (x->frames);
	x->frames = NULL;
	x->on = FALSE;
}

/* The merged frame this unwinder frame is: an interpreter frame by its InterpFrame, anything else (an IL_STATE record, a
 * plain LMF) by method. -1 = not ahead of the cursor, and the caller stops using the merged list for this exception. */
static int
wasm_sw_exc_find (WasmSwExc *x, StackFrameInfo *frame, MonoMethod *method)
{
	int k;
	if (frame->type == FRAME_TYPE_INTERP) {
		for (k = x->next; k < x->n; ++k)
			if (x->frames [k].src == MONO_WASM_SW_SRC_INTERP && x->frames [k].sfi.interp_frame == frame->interp_frame)
				return k;
		/* a phantom (interp.c interp_lmf_mark_phantom): the unwinder shows it as the interpreter frame of a callee the
		 * merged list has as its JIT or AOT frame */
	}
	for (k = x->next; k < x->n; ++k)
		if (x->frames [k].src != MONO_WASM_SW_SRC_INTERP && mono_wasm_stackwalk_same_method (x->frames [k].sfi.method, method))
			return k;
	return -1;
}

/* Record merged frames [x->next, upto) -- the ones the unwinder never reaches -- and, when `self`, frame `upto` itself
 * (the one it just reached), as tagged entries. Same rules as the legacy recording: runtime-invoke wrappers and
 * native transitions are left out, dynamic methods are kept alive, and the trace stops at 1000 frames. */
static GList *
wasm_sw_exc_record (WasmSwExc *x, int upto, gboolean self, GList *trace_ips, GSList **dynamic_methods, int *frame_count)
{
	int k, end = self ? upto + 1 : upto;
	for (k = x->next; k < end && k < x->n; ++k) {
		StackFrameInfo *f = &x->frames [k].sfi;
		MonoMethod *m = f->method;
		if (!m || !f->ji || (f->type != FRAME_TYPE_INTERP && f->type != FRAME_TYPE_MANAGED))
			continue;
		/* a frame only V8 sees is reported only when it is user code, as CoreCLR shows no stubs */
		if (k != upto && m->wrapper_type != MONO_WRAPPER_NONE && m->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD)
			continue;
		if (m->wrapper_type == MONO_WRAPPER_RUNTIME_INVOKE)
			continue;
		if ((*frame_count)++ >= 1000)
			continue;
		trace_ips = g_list_prepend (trace_ips, WASM_SW_TRACE_IP (f->il_offset));
		trace_ips = g_list_prepend (trace_ips, WASM_SW_TRACE_TAG);
		trace_ips = g_list_prepend (trace_ips, f->ji);
		if (m->dynamic)
			*dynamic_methods = g_slist_prepend (*dynamic_methods, m);
	}
	x->next = MAX (x->next, end);
	return trace_ips;
}
#endif

static MonoArray *
get_current_trace (gint32 skip, MonoBoolean need_file_info)
{
	ERROR_DECL (error);
	GArray *a = g_array_new (FALSE, FALSE, sizeof (CurTraceFrame));
	MonoArray *res = NULL;
	guint first = 0, i;

#ifdef HOST_BROWSER
	wasm_sw_consumer = MONO_WASM_SW_C_TRACE;
#endif
	mono_walk_stack_with_ctx (cur_trace_collect, NULL, MONO_UNWIND_LOOKUP_IL_OFFSET, a);
#ifdef HOST_BROWSER
	wasm_sw_consumer = 0;
#endif
	while (first < a->len && trace_frame_is_stack_api ((&g_array_index (a, CurTraceFrame, first))->method))
		first++;
	first += skip > 0 ? (guint) skip : 0;
	if (first > a->len)
		first = a->len;

	HANDLE_FUNCTION_ENTER ();
	res = mono_array_new_checked (mono_defaults.stack_frame_class, a->len - first, error);
	if (!is_ok (error))
		goto fail;
	MONO_HANDLE_PIN (res);
	MonoObjectHandle sf_h;
	sf_h = MONO_HANDLE_NEW (MonoObject, NULL);
	for (i = first; i < a->len; ++i) {
		CurTraceFrame *t = &g_array_index (a, CurTraceFrame, i);
		MonoStackFrame *sf = (MonoStackFrame *) mono_object_new_checked (mono_defaults.stack_frame_class, error);
		if (!is_ok (error))
			goto fail;
		MONO_HANDLE_ASSIGN_RAW (sf_h, sf);
		MonoReflectionMethod *rm = mono_method_get_object_checked (t->method, NULL, error);
		if (!is_ok (error))
			goto fail;
		MONO_OBJECT_SETREF_INTERNAL (sf, method, rm);
		sf->method_index = 0xffffff;
		sf->native_offset = t->native_offset;
		sf->il_offset = t->il_offset;
		if (need_file_info) {
			MonoDebugSourceLocation *location = t->il_offset >= 0 ? mono_debug_lookup_source_location_by_il (t->method, t->il_offset, NULL) : NULL;
			if (location && location->source_file) {
				MonoString *filename = mono_string_new_checked (location->source_file, error);
				if (!is_ok (error)) {
					mono_debug_free_source_location (location);
					goto fail;
				}
				MONO_OBJECT_SETREF_INTERNAL (sf, filename, filename);
				sf->line = location->row;
				sf->column = location->column;
			}
			mono_debug_free_source_location (location);
		}
		mono_array_setref_internal (res, i - first, sf);
	}
	goto exit;
fail:
	mono_error_set_pending_exception (error);
	res = NULL;
exit:
	g_array_free (a, TRUE);
	HANDLE_FUNCTION_RETURN_VAL (res);
}

MonoArray*
mono_get_trace (MonoException *exc, gint32 skip, MonoBoolean need_file_info)
{
	ERROR_DECL (error);
	MonoArray *res;
	MonoArray *ta;
	MonoDebugSourceLocation *location;
	int i, len;

	if (!exc)
		return get_current_trace (skip, need_file_info);
	ta = exc->trace_ips;
	if (ta == NULL) {
		/* Exception is not thrown yet */
		res = mono_array_new_checked (mono_defaults.stack_frame_class, 0, error);
		mono_error_set_pending_exception (error);
		return res;
	}

	HANDLE_FUNCTION_ENTER ();

	MONO_HANDLE_PIN (ta);

	len = mono_array_length_internal (ta) / TRACE_IP_ENTRY_SIZE;

	res = mono_array_new_checked (mono_defaults.stack_frame_class, len > skip ? len - skip : 0, error);
	if (!is_ok (error))
		goto fail;

	MONO_HANDLE_PIN (res);

	MonoObjectHandle sf_h;
	sf_h = MONO_HANDLE_NEW (MonoObject, NULL);

	for (i = skip; i < len; i++) {
		MonoJitInfo *ji;
		MonoStackFrame *sf = (MonoStackFrame *)mono_object_new_checked (mono_defaults.stack_frame_class, error);
		if (!is_ok (error))
			goto fail;
		MONO_HANDLE_ASSIGN_RAW (sf_h, sf);

		ExceptionTraceIp trace_ip;
		memcpy (&trace_ip, mono_array_addr_fast (ta, ExceptionTraceIp, i), sizeof (ExceptionTraceIp));
		gpointer ip = trace_ip.ip;
		gpointer generic_info = trace_ip.generic_info;
		MonoMethod *method;

		if (generic_info == WASM_SW_TRACE_TAG && trace_ip.ji) {
			/* a frame the V8-assisted walk recorded: method, and the IL offset in `ip` (WASM_SW_TRACE_IP) */
			MonoReflectionMethod *rm;
			method = jinfo_get_method (trace_ip.ji);
			rm = mono_method_get_object_checked (method, NULL, error);
			if (!is_ok (error))
				goto fail;
			MONO_OBJECT_SETREF_INTERNAL (sf, method, rm);
			sf->method_index = 0xffffff;
			sf->method_address = 0;
			sf->native_offset = -1;
			sf->il_offset = WASM_SW_TRACE_IL (ip);
			if (need_file_info) {
				location = sf->il_offset >= 0 ? mono_debug_lookup_source_location_by_il (method, sf->il_offset, NULL) : NULL;
				if (location && location->source_file) {
					MonoString *filename = mono_string_new_checked (location->source_file, error);
					if (!is_ok (error)) {
						mono_debug_free_source_location (location);
						goto fail;
					}
					MONO_OBJECT_SETREF_INTERNAL (sf, filename, filename);
					sf->line = location->row;
					sf->column = location->column;
				}
				mono_debug_free_source_location (location);
			}
			mono_array_setref_internal (res, i - skip, sf);
			continue;
		}

		if (trace_ip.ji) {
			ji = trace_ip.ji;
		} else {
			ji = mono_jit_info_table_find_internal (ip, TRUE, FALSE);
			if (ji == NULL) {
				/* Unmanaged frame. res is indexed from `skip`: writing at i overran it by `skip` (R516) */
				mono_array_setref_internal (res, i - skip, sf);
				continue;
			}
		}

		g_assert (ji != NULL);

		if (mono_llvm_only || !generic_info)
			/* Can't resolve actual method */
			method = jinfo_get_method (ji);
		else
			method = get_method_from_stack_frame (ji, generic_info);
		int wrapper_type = jinfo_get_method (ji)->wrapper_type;
		if (wrapper_type && wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD) {
			char *s;

			sf->method = NULL;
			s = mono_method_get_name_full (method, TRUE, FALSE, MONO_TYPE_NAME_FORMAT_REFLECTION);
			MonoString *name = mono_string_new_checked (s, error);
			g_free (s);
			if (!is_ok (error))
				goto fail;
			MONO_OBJECT_SETREF_INTERNAL (sf, internal_method_name, name);
		}
		else {
			MonoReflectionMethod *rm = mono_method_get_object_checked (method, NULL, error);
			if (!is_ok (error))
				goto fail;
			MONO_OBJECT_SETREF_INTERNAL (sf, method, rm);
		}

		sf->method_index = ji->from_aot ? mono_aot_find_method_index (method) : 0xffffff;
		sf->method_address = (gsize) ji->code_start;
		sf->native_offset = GPTRDIFF_TO_INT32 ((char *)ip - (char *)ji->code_start);

		/*
		 * mono_debug_lookup_source_location() returns both the file / line number information
		 * and the IL offset.  Note that computing the IL offset is already an expensive
		 * operation, so we shouldn't call this method twice.
		 */
		location = mono_debug_lookup_source_location (jinfo_get_method (ji), sf->native_offset, NULL);
		if (location) {
			sf->il_offset = location->il_offset;
		} else {
			SeqPoint sp;
			if (mono_find_prev_seq_point_for_native_offset (jinfo_get_method (ji), sf->native_offset, NULL, &sp))
				sf->il_offset = sp.il_offset;
			else
				sf->il_offset = -1;
		}

		if (need_file_info) {
			if (location && location->source_file) {
				MonoString *filename = mono_string_new_checked (location->source_file, error);
				if (!is_ok (error))
					goto fail;
				MONO_OBJECT_SETREF_INTERNAL (sf, filename, filename);
				sf->line = location->row;
				sf->column = location->column;
			} else {
				sf->line = sf->column = 0;
				sf->filename = NULL;
			}
		}

		mono_debug_free_source_location (location);
		mono_array_setref_internal (res, i - skip, sf);
	}
	goto exit;

 fail:
	mono_error_set_pending_exception (error);
	res = NULL;
 exit:
	HANDLE_FUNCTION_RETURN_VAL (res);
}

static void
mono_runtime_walk_stack_with_ctx (MonoJitStackWalk func, MonoContext *start_ctx, MonoUnwindOptions unwind_options, void *user_data)
{
	if (!start_ctx) {
		MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
		if (jit_tls && jit_tls->orig_ex_ctx_set)
			start_ctx = &jit_tls->orig_ex_ctx;
	}
	mono_walk_stack_with_ctx (func, start_ctx, unwind_options, user_data);
}
/**
 * mono_walk_stack_with_ctx:
 * Unwind the current thread starting at \p start_ctx.
 * If \p start_ctx is null, we capture the current context.
 */
void
mono_walk_stack_with_ctx (MonoJitStackWalk func, MonoContext *start_ctx, MonoUnwindOptions unwind_options, void *user_data)
{
	MonoContext extra_ctx;
	MonoThreadInfo *thread = mono_thread_info_current_unchecked ();
	MONO_ARCH_CONTEXT_DEF

	if (!thread || !thread->jit_data)
		return;

	if (!start_ctx) {
		mono_arch_flush_register_windows ();
		MONO_INIT_CONTEXT_FROM_FUNC (&extra_ctx, mono_walk_stack_with_ctx);
		start_ctx = &extra_ctx;
	}

	mono_walk_stack_full (func, start_ctx, thread->jit_data, mono_get_lmf (), unwind_options, user_data);
}

/**
 * mono_walk_stack_with_state:
 * Unwind a thread described by \p state.
 *
 * State must be valid (state->valid == TRUE).
 *
 * If you are using this function to unwind another thread, make sure it is suspended.
 *
 * If \p state is null, we capture the current context.
 */
void
mono_walk_stack_with_state (MonoJitStackWalk func, MonoThreadUnwindState *state, MonoUnwindOptions unwind_options, void *user_data)
{
	MonoThreadUnwindState extra_state;

	if (!state) {
		g_assert (!(unwind_options & MONO_UNWIND_SIGNAL_SAFE) && !mono_thread_info_is_async_context ());
		if (!mono_thread_state_init_from_current (&extra_state))
			return;
		state = &extra_state;
	}

	g_assert (state->valid);

	if (!state->unwind_data [MONO_UNWIND_DATA_DOMAIN])
		/* Not attached */
		return;

	mono_walk_stack_full (func,
		&state->ctx,
		(MonoJitTlsData *)state->unwind_data [MONO_UNWIND_DATA_JIT_TLS],
		(MonoLMF *)state->unwind_data [MONO_UNWIND_DATA_LMF],
		unwind_options, user_data);
}

void
mono_walk_stack (MonoJitStackWalk func, MonoUnwindOptions options, void *user_data)
{
	MonoThreadUnwindState state;
	if (!mono_thread_state_init_from_current (&state))
		return;
	mono_walk_stack_with_state (func, &state, options, user_data);
}

#ifndef TARGET_WASM
static void
walk_stack_full_llvm_only(MonoJitStackWalk func, MonoContext* start_ctx, MonoJitTlsData* jit_tls, MonoLMF* lmf, MonoUnwindOptions unwind_options, gpointer user_data)
{
	GSList *l, *ips;
	StackFrameInfo frame;

	g_assert(mono_llvm_only);

	memset (&frame, 0, sizeof (StackFrameInfo));

	// TODO: Fix async support.
	if (mono_thread_info_is_async_context ())
		return;

	ips = get_unwind_backtrace ();
	for (l = ips; l; l = l->next) {
		guint8 *ip = (guint8*)l->data;
		memset (&frame, 0, sizeof (StackFrameInfo));
		frame.ji = mini_jit_info_table_find (ip);
		if (!frame.ji || frame.ji->is_trampoline)
			continue;
		frame.type = FRAME_TYPE_MANAGED;
		frame.method = jinfo_get_method (frame.ji);
		// FIXME: Cannot lookup the actual method
		frame.actual_method = frame.method;
		if (frame.type == FRAME_TYPE_MANAGED) {
			if (!frame.method->wrapper_type || frame.method->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD)
				frame.managed = TRUE;
		}
		frame.native_offset = GPTRDIFF_TO_INT (ip - (guint8*)frame.ji->code_start);
		frame.il_offset = -1;

		if (func (&frame, NULL, user_data))
			break;
	}
	g_slist_free (ips);
	return;
}
#endif

static void
walk_stack_full(MonoJitStackWalk func, MonoContext* start_ctx, MonoJitTlsData* jit_tls, MonoLMF* lmf, MonoUnwindOptions unwind_options, gpointer user_data)
{
	gint il_offset;
	MonoContext ctx, new_ctx;
	StackFrameInfo frame;
	gboolean res;
	host_mgreg_t *reg_locations [MONO_MAX_IREGS];
	host_mgreg_t *new_reg_locations [MONO_MAX_IREGS];
	gboolean get_reg_locations = unwind_options & MONO_UNWIND_REG_LOCATIONS;
	gboolean async = mono_thread_info_is_async_context ();
	Unwinder unwinder;

	memset (&frame, 0, sizeof (StackFrameInfo));

	if (!start_ctx) {
		g_warning ("start_ctx required for stack walk");
		return;
	}

	if (!jit_tls) {
		g_warning ("jit_tls required for stack walk");
		return;
	}

	/*The LMF will be null if the target have no managed frames.*/
 	/* g_assert (lmf); */
	if (async && (unwind_options & MONO_UNWIND_LOOKUP_ACTUAL_METHOD)) {
		g_warning ("async && (unwind_options & MONO_UNWIND_LOOKUP_ACTUAL_METHOD) not legal");
		return;
	}

	memcpy (&ctx, start_ctx, sizeof (MonoContext));
	memset (reg_locations, 0, sizeof (reg_locations));

#ifdef HOST_BROWSER
	/* The current thread is walked by asking V8 (exceptions-wasm-stackwalk.inc), which also sees the JIT and AOT
	 * frames this unwinder cannot -- for the consumers that OPT IN (wasm_sw_consumer: a StackTrace). Every other
	 * caller keeps the LMF-only walk: mono_method_get_last_managed alone, for Type.GetType's assembly resolution, ran
	 * ~1 M walks by 26.2's title, which as V8 walks cost 47.6 s of boot (R516). Another thread's stack is not V8's to
	 * give, and an async walk must not call JS. */
	if (wasm_sw_consumer && jit_tls == mono_tls_get_jit_tls () && !async && !wasm_sw_force_legacy) {
		MonoWasmSwFrame *sw;
		int nsw = mono_wasm_stackwalk_begin (wasm_sw_consumer, 0, &sw);
		if (nsw >= 0) {
			GArray *merged = mono_wasm_stackwalk_verify_on () ? g_array_new (FALSE, FALSE, sizeof (MonoMethod *)) : NULL;
			gboolean stopped = FALSE;
			for (int i = 0; i < nsw && !stopped; ++i) {
				MonoMethod *m;
				frame = sw [i].sfi;
				if (!frame.actual_method)
					frame.actual_method = frame.method;
				if (!(unwind_options & MONO_UNWIND_LOOKUP_IL_OFFSET))
					frame.il_offset = -1;
				if (merged && trace_frame_reportable (&frame, &m))
					g_array_append_val (merged, m);
				stopped = func (&frame, &ctx, user_data);
			}
			mono_wasm_stackwalk_end ();
			if (merged) {
				if (!stopped)   /* a walk the callback cut short has nothing complete to compare */
					wasm_sw_verify (merged, start_ctx, jit_tls, lmf);
				g_array_free (merged, TRUE);
			}
			return;
		}
	}
#endif

	unwinder_init (&unwinder);

#ifdef HOST_WASI
	gboolean ignore_end_of_stack = true;
#else
	gboolean ignore_end_of_stack = false;
#endif
	while (ignore_end_of_stack || MONO_CONTEXT_GET_SP (&ctx) < jit_tls->end_of_stack) {
		frame.lmf = lmf;
		res = unwinder_unwind_frame (&unwinder, jit_tls, NULL, &ctx, &new_ctx, NULL, &lmf, get_reg_locations ? new_reg_locations : NULL, &frame);
		if (!res)
			return;

		if (frame.type == FRAME_TYPE_TRAMPOLINE)
			goto next;

		if ((unwind_options & MONO_UNWIND_LOOKUP_IL_OFFSET) && frame.ji) {
			MonoDebugSourceLocation *source = NULL;

			// Don't do this when we can be in a signal handler
			if (!async)
				source = mono_debug_lookup_source_location (jinfo_get_method (frame.ji), frame.native_offset, NULL);
			if (source) {
				il_offset = source->il_offset;
			} else {
				MonoSeqPointInfo *seq_points = NULL;

				// It's more reliable to look into the global cache if possible
				if (async)
					seq_points = (MonoSeqPointInfo *) frame.ji->seq_points;
				else
					seq_points = mono_get_seq_points (jinfo_get_method (frame.ji));

				SeqPoint sp;
				if (seq_points && mono_seq_point_find_prev_by_native_offset (seq_points, frame.native_offset, &sp))
					il_offset = sp.il_offset;
				else
					il_offset = -1;
			}
			mono_debug_free_source_location (source);
		} else
			il_offset = -1;

		frame.il_offset = il_offset;

		/* actual_method might already be set by mono_arch_unwind_frame () */
		if (!frame.actual_method) {
			if ((unwind_options & MONO_UNWIND_LOOKUP_ACTUAL_METHOD) && frame.ji)
				frame.actual_method = get_method_from_stack_frame (frame.ji, mono_get_generic_info_from_stack_frame (frame.ji, &ctx));
			else
				frame.actual_method = frame.method;
		}

		if (get_reg_locations)
			frame.reg_locations = reg_locations;

		if (func (&frame, &ctx, user_data))
			return;

next:
		if (get_reg_locations) {
			for (int i = 0; i < MONO_MAX_IREGS; ++i)
				if (new_reg_locations [i])
					reg_locations [i] = new_reg_locations [i];
		}

		ctx = new_ctx;
	}
}

#ifdef HOST_BROWSER
static gboolean
wasm_sw_verify_collect (StackFrameInfo *frame, MonoContext *ctx, gpointer data)
{
	MonoMethod *m;
	if (trace_frame_reportable (frame, &m))
		g_array_append_val ((GArray *) data, m);
	return FALSE;
}

/* MONO_WASM_STACKWALK_VERIFY: every frame the legacy walk finds must be in the merged list, in the same order. A frame
 * may match the same merged entry as the one before it -- the legacy walk lists an interpreter frame twice when a
 * finally or filter re-enters it, the merged one once. A failure is printed (first 8) with both lists. */
static void
wasm_sw_verify (GArray *merged, MonoContext *start_ctx, MonoJitTlsData *jit_tls, MonoLMF *lmf)
{
	static int printed;
	GArray *legacy = g_array_new (FALSE, FALSE, sizeof (MonoMethod *));
	guint i, j = 0;
	gboolean ok = TRUE;
	wasm_sw_force_legacy = TRUE;
	walk_stack_full (wasm_sw_verify_collect, start_ctx, jit_tls, lmf, MONO_UNWIND_DEFAULT, legacy);
	wasm_sw_force_legacy = FALSE;
	for (i = 0; i < legacy->len && ok; ++i) {
		MonoMethod *m = g_array_index (legacy, MonoMethod *, i);
		while (j < merged->len && !mono_wasm_stackwalk_same_method (g_array_index (merged, MonoMethod *, j), m))
			j++;
		ok = j < merged->len;
	}
	mono_wasm_stackwalk_verify_result (ok);
	if (!ok && printed++ < 8) {
		printf ("WASM_STACKWALK_VERIFY_FAIL legacy=%u merged=%u first_missing=%u\n", legacy->len, merged->len, i - 1);
		for (j = 0; j < legacy->len; ++j) {
			char *n = mono_method_get_full_name (g_array_index (legacy, MonoMethod *, j));
			printf ("  legacy[%u] %s\n", j, n);
			g_free (n);
		}
		for (j = 0; j < merged->len; ++j) {
			char *n = mono_method_get_full_name (g_array_index (merged, MonoMethod *, j));
			printf ("  merged[%u] %s\n", j, n);
			g_free (n);
		}
	}
	g_array_free (legacy, TRUE);
}
#endif

/**
 * mono_walk_stack_full:
 * \param func callback to call for each stack frame
 * \param unwind_options what extra information the unwinder should gather
 * \param start_ctx starting state of the stack walk, can be NULL.
 * \param thread the thread whose stack to walk, can be NULL to use the current thread
 * \param lmf the LMF of \p thread, can be NULL to use the LMF of the current thread
 * \param user_data data passed to the callback
 * This function walks the stack of a thread, starting from the state
 * represented by \p start_ctx. For each frame the callback
 * function is called with the relevant info. The walk ends when no more
 * managed stack frames are found or when the callback returns a TRUE value.
 */
static void
mono_walk_stack_full (MonoJitStackWalk func, MonoContext *start_ctx, MonoJitTlsData *jit_tls, MonoLMF *lmf, MonoUnwindOptions unwind_options, gpointer user_data)
{
	gboolean restore_async_context = FALSE;
	if ((unwind_options & MONO_UNWIND_SIGNAL_SAFE) && !mono_thread_info_is_async_context ()) {
		mono_thread_info_set_is_async_context (TRUE);
		restore_async_context = TRUE;
	}

#ifndef TARGET_WASM
	if (mono_llvm_only)
		walk_stack_full_llvm_only (func, start_ctx, jit_tls, lmf, unwind_options, user_data);
	else
		walk_stack_full (func, start_ctx, jit_tls, lmf, unwind_options, user_data);
#else
	walk_stack_full (func, start_ctx, jit_tls, lmf, unwind_options, user_data);
#endif

	if (restore_async_context)
		mono_thread_info_set_is_async_context (FALSE);
}

MonoBoolean
mono_get_frame_info (gint32 skip,
					 MonoMethod **out_method,
					 MonoDebugSourceLocation **out_location,
					 gint32 *iloffset, gint32 *native_offset)
{
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	MonoLMF *lmf = mono_get_lmf ();
	MonoJitInfo *ji = NULL;
	MonoContext ctx, new_ctx;
	MonoDebugSourceLocation *location;
	MonoMethod *jmethod = NULL, *actual_method;
	StackFrameInfo frame;
	gboolean res;
	Unwinder unwinder;
	int il_offset = -1;

	MONO_ARCH_CONTEXT_DEF;

	g_assert (skip >= 0);

	/* The icall reports *iloffset when no debug location exists. The legacy walk has always reported 0 there. */
	*iloffset = 0;

#ifdef HOST_BROWSER
	{
		/* The V8-assisted walk (exceptions-wasm-stackwalk.inc). The only caller is StackFrame.BuildStackFrame, which
		 * passes the user's skip + 3: its own three frames as the legacy unwinder counted them. Here the stack API's
		 * own frames are dropped by what they are (trace_frame_is_stack_api), so only the user's skip is applied, and
		 * every wrapper is invisible, as on CoreCLR. */
		MonoWasmSwFrame *sw;
		int nsw = mono_wasm_stackwalk_begin (MONO_WASM_SW_C_FRAMEINFO, skip + 4, &sw);
		if (nsw >= 0) {
			int left = skip >= 3 ? skip - 3 : 0, i;
			gboolean leading = TRUE, found = FALSE;
			for (i = 0; i < nsw && !found; ++i) {
				MonoMethod *m;
				if (!trace_frame_reportable (&sw [i].sfi, &m))
					continue;
				if (leading && trace_frame_is_stack_api (m))
					continue;
				leading = FALSE;
				if (left-- > 0)
					continue;
				*out_method = m;
				*native_offset = sw [i].sfi.native_offset;
				*iloffset = sw [i].sfi.il_offset;
				*out_location = sw [i].sfi.il_offset >= 0 ? mono_debug_lookup_source_location_by_il (m, sw [i].sfi.il_offset, NULL) : NULL;
				found = TRUE;
			}
			mono_wasm_stackwalk_end ();
			return found;
		}
	}
#endif

	if (mono_llvm_only && mono_aot_mode != MONO_AOT_MODE_LLVMONLY_INTERP) {
		GSList *l, *ips;
		guint8 *frame_ip = NULL;

		/* FIXME: Generalize this code with an interface which returns an array of StackFrame structures */
		jmethod = NULL;
		ips = get_unwind_backtrace ();
		for (l = ips; l && skip >= 0; l = l->next) {
			guint8 *ip = (guint8*)l->data;

			frame_ip = ip;

			ji = mini_jit_info_table_find (ip);
			if (!ji || ji->is_trampoline)
				continue;

			/* The skip count passed by the caller depends on us not filtering out MANAGED_TO_NATIVE */
			jmethod = jinfo_get_method (ji);
			if (jmethod->wrapper_type != MONO_WRAPPER_NONE && jmethod->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD && jmethod->wrapper_type != MONO_WRAPPER_MANAGED_TO_NATIVE)
				continue;
			skip--;
		}
		g_slist_free (ips);
		if (!jmethod || !l)
			return FALSE;
		/* No way to resolve generic instances */
		actual_method = jmethod;
		*native_offset = GPTRDIFF_TO_INT32 (frame_ip - (guint8*)ji->code_start);
	} else {
		mono_arch_flush_register_windows ();
		MONO_INIT_CONTEXT_FROM_FUNC (&ctx, mono_get_frame_info);

		unwinder_init (&unwinder);

		new_ctx = ctx;
		do {
			ctx = new_ctx;
			res = unwinder_unwind_frame (&unwinder, jit_tls, NULL, &ctx, &new_ctx, NULL, &lmf, NULL, &frame);
			if (!res)
				return FALSE;
			switch (frame.type) {
			case FRAME_TYPE_MANAGED_TO_NATIVE:
			case FRAME_TYPE_DEBUGGER_INVOKE:
			case FRAME_TYPE_TRAMPOLINE:
			case FRAME_TYPE_INTERP_TO_MANAGED:
			case FRAME_TYPE_INTERP_TO_MANAGED_WITH_CTX:
			case FRAME_TYPE_INTERP_ENTRY:
			case FRAME_TYPE_JIT_ENTRY:
				continue;
			case FRAME_TYPE_INTERP:
			case FRAME_TYPE_MANAGED:
				ji = frame.ji;
				*native_offset = frame.native_offset;

				/* The skip count passed by the caller depends on us not filtering out MANAGED_TO_NATIVE */
				jmethod = jinfo_get_method (ji);
				if (jmethod->wrapper_type != MONO_WRAPPER_NONE && jmethod->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD && jmethod->wrapper_type != MONO_WRAPPER_MANAGED_TO_NATIVE)
					continue;
				skip--;
				break;
			case FRAME_TYPE_IL_STATE:
				ji = frame.ji;
				*native_offset = frame.native_offset;
				jmethod = frame.method;
				il_offset = ((MonoMethodILState*)frame.il_state)->il_offset;

				if (jmethod->wrapper_type != MONO_WRAPPER_NONE && jmethod->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD && jmethod->wrapper_type != MONO_WRAPPER_MANAGED_TO_NATIVE)
					continue;
				skip--;
				break;
			default:
				g_assert_not_reached ();
			}
		} while (skip >= 0);

		if (frame.type == FRAME_TYPE_INTERP || frame.type == FRAME_TYPE_IL_STATE) {
			jmethod = frame.method;
			actual_method = frame.actual_method;
		} else {
			actual_method = get_method_from_stack_frame (ji, mono_get_generic_info_from_stack_frame (ji, &ctx));
		}
	}

	*out_method = actual_method;

	if (il_offset != -1) {
		location = mono_debug_lookup_source_location_by_il (jmethod, il_offset, NULL);
	} else {
		location = mono_debug_lookup_source_location (jmethod, *native_offset, NULL);
	}

	*out_location = location;

	return TRUE;
}

static MonoClass*
get_exception_catch_class (MonoJitExceptionInfo *ei, MonoJitInfo *ji, MonoContext *ctx)
{
	ERROR_DECL (error);
	MonoClass *catch_class = ei->data.catch_class;
	MonoType *inflated_type;
	MonoGenericContext context;

	/*MonoJitExceptionInfo::data is an union used by filter and finally clauses too.*/
	if (!catch_class || ei->flags != MONO_EXCEPTION_CLAUSE_NONE)
		return NULL;

	if (!ji->has_generic_jit_info || !mono_jit_info_get_generic_jit_info (ji)->has_this)
		return catch_class;
	context = mono_get_generic_context_from_stack_frame (ji, mono_get_generic_info_from_stack_frame (ji, ctx));

	/* FIXME: we shouldn't inflate but instead put the
	   type in the rgctx and fetch it from there.  It
	   might be a good idea to do this lazily, i.e. only
	   when the exception is actually thrown, so as not to
	   waste space for exception clauses which might never
	   be encountered. */
	inflated_type = mono_class_inflate_generic_type_checked (m_class_get_byval_arg (catch_class), &context, error);
	mono_error_assert_ok (error); /* FIXME don't swallow the error */

	catch_class = mono_class_from_mono_type_internal (inflated_type);
	mono_metadata_free_type (inflated_type);

	return catch_class;
}

/*
 * mini_jit_info_table_find_ext:
 *
 */
MonoJitInfo*
mini_jit_info_table_find_ext (gpointer addr, gboolean allow_trampolines)
{
	// FIXME: Transition all callers to this function
	addr = MINI_FTNPTR_TO_ADDR (addr);
	return mono_jit_info_table_find_internal (addr, TRUE, allow_trampolines);
}

MonoJitInfo*
mini_jit_info_table_find (gpointer addr)
{
	return mini_jit_info_table_find_ext (addr, FALSE);
}

/* Class lazy loading functions */
static GENERATE_GET_CLASS_WITH_CACHE (runtime_compat_attr, "System.Runtime.CompilerServices", "RuntimeCompatibilityAttribute")

/*
 * wrap_non_exception_throws:
 *
 *   Determine whenever M's assembly has a RuntimeCompatibilityAttribute with the
 * WrapNonExceptionThrows flag set.
 */
static gboolean
wrap_non_exception_throws (MonoMethod *m)
{
	ERROR_DECL (error);
	MonoAssembly *ass = m_class_get_image (m->klass)->assembly;
	MonoCustomAttrInfo* attrs;
	MonoClass *klass;
	int i;
	gboolean val = FALSE;

	if (m->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD) {
		MonoDynamicMethod *dm = (MonoDynamicMethod *)m;
		if (dm->assembly)
			ass = dm->assembly;
	}
	g_assert (ass);
	if (ass->wrap_non_exception_throws_inited)
		return ass->wrap_non_exception_throws;

	klass = mono_class_get_runtime_compat_attr_class ();

	attrs = mono_custom_attrs_from_assembly_checked (ass, FALSE, error);
	mono_error_cleanup (error); /* FIXME don't swallow the error */
	if (attrs) {
		for (i = 0; i < attrs->num_attrs; ++i) {
			MonoCustomAttrEntry *attr = &attrs->attrs [i];
			const gchar *p;
			int num_named, named_type, name_len;
			char *name;

			if (!attr->ctor || attr->ctor->klass != klass)
				continue;
			/* Decode the RuntimeCompatibilityAttribute. See reflection.c */
			p = (const char*)attr->data;
			g_assert (read16 (p) == 0x0001);
			p += 2;
			num_named = read16 (p);
			if (num_named != 1)
				continue;
			p += 2;
			named_type = *p;
			p ++;
			/* data_type = *p; */
			p ++;
			/* Property */
			if (named_type != 0x54)
				continue;
			name_len = mono_metadata_decode_blob_size (p, &p);
			name = (char *)g_malloc (name_len + 1);
			memcpy (name, p, name_len);
			name [name_len] = 0;
			p += name_len;
			g_assert (!strcmp (name, "WrapNonExceptionThrows"));
			g_free (name);
			/* The value is a BOOLEAN */
			val = *p;
		}
		mono_custom_attrs_free (attrs);
	}

	ass->wrap_non_exception_throws = !!val;
	mono_memory_barrier ();
	ass->wrap_non_exception_throws_inited = TRUE;

	return val;
}

#define MAX_UNMANAGED_BACKTRACE 128
static MonoArray*
build_native_trace (MonoError *error)
{
	error_init (error);
/* This puppy only makes sense on mobile, IOW, ARM. */
#if defined (HAVE_BACKTRACE_SYMBOLS) && defined (TARGET_ARM)
	MonoArray *res;
	void *native_trace [MAX_UNMANAGED_BACKTRACE];
	int size = -1;
	MONO_ENTER_GC_SAFE;
	size = backtrace (native_trace, MAX_UNMANAGED_BACKTRACE);
	MONO_EXIT_GC_SAFE;
	int i;

	if (!size)
		return NULL;
	res = mono_array_new_checked (mono_defaults.int_class, size, error);
	return_val_if_nok (error, NULL);

	for (i = 0; i < size; i++)
		mono_array_set_internal (res, gpointer, i, native_trace [i]);
	return res;
#else
	return NULL;
#endif
}

static void
remove_wrappers_from_trace (GList **trace_ips_p)
{
	GList *trace_ips = *trace_ips_p;
	GList *p = trace_ips;

	/* jit info, generic info, ip */
	while (p) {
		MonoJitInfo *jinfo = (MonoJitInfo*) p->data;
		GList *next_p = p->next->next->next;
		/* FIXME Maybe remove more wrapper types */
		if (jinfo->d.method->wrapper_type == MONO_WRAPPER_OTHER) {
			trace_ips = g_list_delete_link (trace_ips, p->next->next);
			trace_ips = g_list_delete_link (trace_ips, p->next);
			trace_ips = g_list_delete_link (trace_ips, p);
		}
		p = next_p;
	}

	*trace_ips_p = trace_ips;
}

/* This can be called more than once on a MonoException. */
static void
setup_stack_trace (MonoException *mono_ex, GSList **dynamic_methods, GList *trace_ips, gboolean remove_wrappers)
{
	if (mono_ex) {
		GList *trace_ips_copy = g_list_copy (trace_ips);
		if (remove_wrappers)
			remove_wrappers_from_trace (&trace_ips_copy);
		trace_ips_copy = g_list_reverse (trace_ips_copy);
		ERROR_DECL (error);
		MonoArray *ips_arr = mono_glist_to_array (trace_ips_copy, mono_defaults.int_class, error);
		mono_error_assert_ok (error);
		MONO_OBJECT_SETREF_INTERNAL (mono_ex, trace_ips, ips_arr);
		MONO_OBJECT_SETREF_INTERNAL (mono_ex, native_trace_ips, build_native_trace (error));
		mono_error_assert_ok (error);
		if (*dynamic_methods) {
			/* These methods could go away anytime, so save a reference to them in the exception object */
			int methods_len = g_slist_length (*dynamic_methods);
			int old_methods_len = 0;

			/* Take only the LENGTH here, and re-read the array pointer after the allocation below. A raw
			 * MonoArray* must not be held across an allocation: mono_array_new_checked can collect, sgen moves
			 * objects, and nothing updates a C local. On wasm it is worse than on other targets -- a value LLVM
			 * keeps in a wasm local does not live in linear memory at all, so the conservative stack scan cannot
			 * even see it to PIN it, which is the mechanism that accidentally rescues this pattern elsewhere.
			 *
			 * Held across the allocation, `old_methods` becomes the from-space image of an array that has just
			 * been promoted. Its references were never forwarded, so the copy below faithfully reproduces
			 * pointers to nursery objects that the same collection reclaimed -- and the resulting array is
			 * corrupt in the tail of its copied prefix, because the newest entries are the ones still pointing
			 * into the nursery while older ones already reference promoted objects. That is precisely the
			 * observed signature. */
			if (mono_ex->dynamic_methods) {
				old_methods_len = mono_array_length_internal (mono_ex->dynamic_methods);
				methods_len += old_methods_len;
			}

			/* The old, buggy read, kept ONLY as a probe: if the array moves during the allocation below, this
			 * raw local and the re-read field disagree, which is direct proof of the hazard rather than an
			 * inference from "the crash went away". Gated on an env var so it costs one static load normally.
			 * A static flag rather than sgen's, to keep mini-exceptions.c free of a GC-specific symbol. */
			static int probe_stale = -1;
			if (G_UNLIKELY (probe_stale < 0))
				probe_stale = g_hasenv ("MONO_DEBUG_STALE_OLDMETHODS") ? 1 : 0;
			MonoArray *old_before = probe_stale ? mono_ex->dynamic_methods : NULL;

			MonoArray *all_methods = mono_array_new_checked (mono_defaults.object_class, methods_len, error);
			mono_error_assert_ok (error);

			MonoArray *old_methods = mono_ex->dynamic_methods;
			if (G_UNLIKELY (probe_stale) && old_before != old_methods)
				g_print ("STALE_OLDMETHODS dynamic_methods moved across the allocation: %p -> %p (len %d, new len %d)\n",
						old_before, old_methods, old_methods_len, methods_len);
			if (old_methods)
				mono_array_full_copy_unchecked_size (old_methods, all_methods, mono_defaults.object_class, old_methods_len);
			int index = old_methods_len;

			for (GSList *l = *dynamic_methods; l; l = l->next) {
				MonoGCHandle dis_link = mono_method_to_dyn_method ((MonoMethod*)l->data);

				if (dis_link) {
					MonoObject *o = mono_gchandle_get_target_internal (dis_link);
					/* setref, not set: `all_methods` is an object[], so this is a REFERENCE store and needs a
					 * write barrier. mono_array_set_internal is the value-type store -- a bare *p = v -- and
					 * using it here loses the barrier, which is a live heap-corruption bug rather than a style
					 * problem. `all_methods` is freshly allocated, so it starts in the nursery where a missing
					 * barrier is harmless; but this array GROWS with every propagation step through a dynamic
					 * frame, and once it is promoted (or, past ~1996 elements, allocated straight into LOS) the
					 * unbarriered store creates an old->young reference that is in no remset. The young
					 * DynamicMethod is then never marked, gets collected, and the slot is left pointing at
					 * reclaimed nursery space -- which the next collection follows into a wasm OOB trap.
					 *
					 * That is exactly the failure this was found by: an Object[] densely packed with
					 * System.Reflection.Emit.DynamicMethod, corrupt only in its TAIL, because the prefix is
					 * copied by mono_array_full_copy_unchecked_size (which does barrier) and only the entries
					 * appended by this loop are unprotected. Workloads that throw through deep stacks of
					 * dynamic methods -- IKVM's MethodHandle/LambdaForm dispatch, here -- hit it constantly. */
					mono_array_setref_internal (all_methods, index, o);
					index++;
				}
			}

			MONO_OBJECT_SETREF_INTERNAL (mono_ex, dynamic_methods, all_methods);

			g_slist_free (*dynamic_methods);
			*dynamic_methods = NULL;
		}

		g_list_free (trace_ips_copy);
	}
}

typedef enum {
	MONO_FIRST_PASS_UNHANDLED,
	MONO_FIRST_PASS_CALLBACK_TO_NATIVE,
	MONO_FIRST_PASS_HANDLED,
} MonoFirstPassResult;

/*
 * handle_exception_first_pass:
 *
 *   The first pass of exception handling. Unwind the stack until a catch
 * clause which can catch OBJ is found. Store the index of the filter clause
 * which caught the exception into OUT_FILTER_IDX. Return
 * \c MONO_FIRST_PASS_HANDLED if the exception is caught,
 * \c MONO_FIRST_PASS_UNHANDLED otherwise, unless there is a native-to-managed
 * wrapper and an exception handling callback is installed (in which case
 * return \c MONO_FIRST_PASS_CALLBACK_TO_NATIVE).
 */
static MonoFirstPassResult
handle_exception_first_pass (MonoContext *ctx, MonoObject *obj, gint32 *out_filter_idx, MonoJitInfo **out_ji, MonoJitInfo **out_prev_ji,
							 MonoObject *non_exception, StackFrameInfo *catch_frame, gboolean *last_mono_wrapper_runtime_invoke, gboolean enable_trace)
{
	ERROR_DECL (error);
	MonoDomain *domain = mono_domain_get ();
	MonoJitInfo *ji = NULL;
	static int (*call_filter) (MonoContext *, gpointer) = NULL;
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	MonoLMF *lmf = mono_get_lmf ();
	GList *trace_ips = NULL;
	GSList *dynamic_methods = NULL;
	MonoException *mono_ex;
	gboolean stack_overflow = FALSE;
	MonoContext initial_ctx;
	MonoMethod *method;
	int frame_count = 0;
	gint32 filter_idx;
	MonoObject *ex_obj;
	Unwinder unwinder;
	gboolean in_interp;

	MonoFirstPassResult result = MONO_FIRST_PASS_UNHANDLED;

	g_assert (ctx != NULL);
	*last_mono_wrapper_runtime_invoke = TRUE;
	if (obj == (MonoObject *)domain->stack_overflow_ex)
		stack_overflow = TRUE;

	mono_ex = (MonoException*)obj;
	MonoArray *initial_trace_ips = mono_ex->trace_ips;
	/* The exception goes on after a finally block that the first pass of its throw already went past, up to the frame that
	 * catches it: these frames are in the trace, recording them again would double it at every such block. */
	const gboolean keep_trace = jit_tls->exc_after_finally && initial_trace_ips;
	jit_tls->exc_after_finally = FALSE;
	if (initial_trace_ips && !keep_trace) {
		int len = mono_array_length_internal (initial_trace_ips) / TRACE_IP_ENTRY_SIZE;

		// If we catch in managed/non-wrapper, we don't save the catching frame
		if (!mono_ex->caught_in_unmanaged)
			len -= 1;

		for (int i = 0; i < len; i++) {
			for (int j = 0; j < TRACE_IP_ENTRY_SIZE; ++j) {
				gpointer p = mono_array_get_internal (initial_trace_ips, gpointer, (i * TRACE_IP_ENTRY_SIZE) + j);
				trace_ips = g_list_prepend (trace_ips, p);
			}
		}
	}

	// Reset the state because we're making it be caught somewhere
	if (mono_ex->caught_in_unmanaged)
		MONO_OBJECT_SETREF_INTERNAL (mono_ex, caught_in_unmanaged, 0);

	if (!mono_object_isinst_checked (obj, mono_defaults.exception_class, error)) {
		mono_error_assert_ok (error);
		mono_ex = NULL;
	}

	if (!call_filter)
		call_filter = (int (*) (MonoContext *, void *))mono_get_call_filter ();

	g_assert (jit_tls->end_of_stack);
	g_assert (jit_tls->abort_func);

	if (out_filter_idx)
		*out_filter_idx = -1;
	if (out_ji)
		*out_ji = NULL;
	if (out_prev_ji)
		*out_prev_ji = NULL;
	filter_idx = 0;
	initial_ctx = *ctx;

	unwinder_init (&unwinder);
#ifdef HOST_BROWSER
	/* R516: the trace names the JIT and AOT frames this unwinder cannot see, from the V8-assisted walk. A continuation
	 * (a rethrow, whose trace so far was handed in) and a re-thrown instance (MONO_WASM_EXC_REUSED) keep the legacy
	 * recording. */
	WasmSwExc swx;
	wasm_sw_exc_begin (&swx, initial_trace_ips || wasm_exc_take_reused (mono_ex) ? NULL : mono_ex);
#endif

	while (1) {
		MonoContext new_ctx;
		guint32 clause_index_start = 0;
		gboolean unwind_res = TRUE;

		StackFrameInfo frame;

		if (out_prev_ji)
			*out_prev_ji = ji;

		unwind_res = unwinder_unwind_frame (&unwinder, jit_tls, NULL, ctx, &new_ctx, NULL, &lmf, NULL, &frame);
		if (!unwind_res) {
#ifdef HOST_BROWSER
			if (swx.on && swx.cut && !wasm_sw_exc_extend (&swx))
				swx.on = FALSE;
			if (swx.on)   /* the frames below the last one this unwinder reached */
				trace_ips = wasm_sw_exc_record (&swx, swx.n, FALSE, trace_ips, &dynamic_methods, &frame_count);
			wasm_sw_exc_end (&swx);
#endif
			if (!keep_trace)
				setup_stack_trace (mono_ex, &dynamic_methods, trace_ips, FALSE);
			g_list_free (trace_ips);
			return result;
		}

		switch (frame.type) {
		case FRAME_TYPE_DEBUGGER_INVOKE:
		case FRAME_TYPE_MANAGED_TO_NATIVE:
		case FRAME_TYPE_TRAMPOLINE:
		case FRAME_TYPE_INTERP_TO_MANAGED:
		case FRAME_TYPE_INTERP_TO_MANAGED_WITH_CTX:
		case FRAME_TYPE_JIT_ENTRY:
			*ctx = new_ctx;
			continue;
		case FRAME_TYPE_INTERP_ENTRY:
			*ctx = new_ctx;
			continue;
		case FRAME_TYPE_INTERP:
		case FRAME_TYPE_MANAGED:
			break;
		case FRAME_TYPE_IL_STATE:
			break;
		default:
			g_assert_not_reached ();
			break;
		}

		in_interp = (frame.type == FRAME_TYPE_INTERP) || (frame.type == FRAME_TYPE_IL_STATE);
		ji = frame.ji;

		gpointer ip;
		if (in_interp)
			ip = (guint8*)ji->code_start + frame.native_offset;
		else
			ip = MONO_CONTEXT_GET_IP (ctx);

		frame_count ++;
		method = jinfo_get_method (ji);
		//printf ("[%d]: %s.\n", frame_count, mono_method_full_name (method, TRUE));

		if (mini_debug_options.reverse_pinvoke_exceptions && method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED) {
			g_error ("A native frame was found while unwinding the stack after an exception.\n"
					 "The native frame called the managed method:\n%s\n",
					 mono_method_full_name (method, TRUE));
		}

		gboolean sw_recorded = FALSE;
#ifdef HOST_BROWSER
		if (swx.on && mono_ex) {
			int k = wasm_sw_exc_find (&swx, &frame, method);
			if (k < 0 && swx.cut && wasm_sw_exc_extend (&swx))
				k = wasm_sw_exc_find (&swx, &frame, method);
			if (k >= 0) {
				trace_ips = wasm_sw_exc_record (&swx, k, method->wrapper_type != MONO_WRAPPER_RUNTIME_INVOKE, trace_ips, &dynamic_methods, &frame_count);
				sw_recorded = TRUE;
			} else {
				swx.on = FALSE;   /* out of step with the merged list: the legacy recording takes over from here */
			}
		}
#endif
		if (!sw_recorded && method->wrapper_type != MONO_WRAPPER_RUNTIME_INVOKE && mono_ex && !keep_trace) {
			// avoid giant stack traces during a stack overflow
			if (frame_count < 1000) {
				trace_ips = g_list_prepend (trace_ips, ip);
				trace_ips = g_list_prepend (trace_ips, mono_get_generic_info_from_stack_frame (ji, ctx));
				trace_ips = g_list_prepend (trace_ips, ji);
			}
		}

		if (method->dynamic && !keep_trace)
			dynamic_methods = g_slist_prepend (dynamic_methods, method);

		if (method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED && ftnptr_eh_callback) {
			result = MONO_FIRST_PASS_CALLBACK_TO_NATIVE;
		}

#ifdef HOST_BROWSER
		if (in_interp)
			wasm_ehjt_frame (&frame, &ji, &ip);
#endif
		for (guint32 i = clause_index_start; i < ji->num_clauses; i++) {
			MonoJitExceptionInfo *ei = &ji->clauses [i];
			gboolean filtered = FALSE;

			// StackOverflowException shouldn't be caught
			if (stack_overflow)
				continue;

			if (is_address_protected (ji, ei, ip)) {
				/* catch block */
				MonoClass *catch_class = get_exception_catch_class (ei, ji, ctx);

				/*
				 * Have to unwrap RuntimeWrappedExceptions if the
				 * method's assembly doesn't have a RuntimeCompatibilityAttribute.
				 */
				if (non_exception && !wrap_non_exception_throws (method))
					ex_obj = non_exception;
				else
					ex_obj = obj;

				if (ei->flags == MONO_EXCEPTION_CLAUSE_FILTER) {
					if (!keep_trace)
						setup_stack_trace (mono_ex, &dynamic_methods, trace_ips, FALSE);


					if (!ji->is_interp) {
#ifndef MONO_CROSS_COMPILE
#ifdef MONO_CONTEXT_SET_LLVM_EXC_REG
						if (ji->from_llvm)
							MONO_CONTEXT_SET_LLVM_EXC_REG (ctx, ex_obj);
						else
							/* Can't pass the ex object in a register yet to filter clauses, because call_filter () might not support it */
							*((gpointer *)(gpointer)((char *)MONO_CONTEXT_GET_BP (ctx) + ei->exvar_offset)) = ex_obj;
#else
						g_assert (!ji->from_llvm);
						/* store the exception object in bp + ei->exvar_offset */
						*((gpointer *)(gpointer)((char *)MONO_CONTEXT_GET_BP (ctx) + ei->exvar_offset)) = ex_obj;
#endif
#endif

#ifdef MONO_CONTEXT_SET_LLVM_EH_SELECTOR_REG
						/*
						 * Pass the original il clause index to the landing pad so it can
						 * branch to the landing pad associated with the il clause.
						 * This is needed because llvm compiled code assumes that the EH
						 * code always branches to the innermost landing pad.
						 */
						if (ji->from_llvm)
							MONO_CONTEXT_SET_LLVM_EH_SELECTOR_REG (ctx, ei->clause_index);
#endif
					}

					mono_component_debugger ()->begin_exception_filter (mono_ex, ctx, &initial_ctx);

					if (G_UNLIKELY (mono_profiler_clauses_enabled ())) {
						jit_tls->orig_ex_ctx_set = TRUE;
						MONO_PROFILER_RAISE (exception_clause, (method, i, (MonoExceptionEnum)ei->flags, ex_obj));
						jit_tls->orig_ex_ctx_set = FALSE;
					}

					if (enable_trace) {
						char *name = mono_method_get_full_name (method);
						g_print ("[%p:] EXCEPTION running filter clause %d in '%s'.\n", (void*)(gsize)mono_native_thread_id_get (), i, name);
						g_free (name);
					}

					if (frame.type == FRAME_TYPE_IL_STATE) {
						if (mono_trace_is_enabled () && mono_trace_eval (method))
							g_print ("EXCEPTION: filter clause found in AOTed code, running it with the interpreter.\n");
						gboolean res = mini_get_interp_callbacks ()->run_clause_with_il_state (frame.il_state, i, ex_obj, &filtered);
						// FIXME:
						g_assert (!res);
					} else if (ji->is_interp) {
						/* The filter ends where the exception handler starts */
						filtered = mini_get_interp_callbacks ()->run_filter (&frame, (MonoException*)ex_obj, i, ei->data.filter, ei->handler_start);
					} else {
						filtered = call_filter (ctx, ei->data.filter);
					}

					if (enable_trace)
						g_print ("[%p:] EXCEPTION filter result: %d\n", (void*)(gsize)mono_native_thread_id_get (), filtered);

					mono_component_debugger ()->end_exception_filter (mono_ex, ctx, &initial_ctx);
					if (filtered && out_filter_idx)
						*out_filter_idx = filter_idx;
					if (out_ji)
						*out_ji = ji;
					filter_idx ++;

					if (filtered) {
						g_list_free (trace_ips);
						/* mono_debugger_agent_handle_exception () needs this */
						mini_set_abort_threshold (&frame);
						MONO_CONTEXT_SET_IP (ctx, ei->handler_start);
						frame.native_offset = GPTRDIFF_TO_INT ((char*)ei->handler_start - (char*)ji->code_start);
						*catch_frame = frame;
						result = MONO_FIRST_PASS_HANDLED;
						#ifdef HOST_BROWSER
						wasm_sw_exc_end (&swx);
						#endif
						return result;
					}
				}

				ERROR_DECL (isinst_error); // FIXME not used https://github.com/mono/mono/pull/3055/files#r240548187
				if (ei->flags == MONO_EXCEPTION_CLAUSE_NONE && !MONO_CLASS_IS_INTERFACE_INTERNAL (catch_class) && mono_object_isinst_checked (ex_obj, catch_class, error)) {
					/* runtime invokes catch even unhandled exceptions */
					if (!keep_trace)
						setup_stack_trace (mono_ex, &dynamic_methods, trace_ips, method->wrapper_type != MONO_WRAPPER_RUNTIME_INVOKE);
					g_list_free (trace_ips);

					if (out_ji)
						*out_ji = ji;

					/* mono_debugger_agent_handle_exception () needs this */
					if (!in_interp)
						MONO_CONTEXT_SET_IP (ctx, ei->handler_start);
					frame.native_offset = GPTRDIFF_TO_INT ((char*)ei->handler_start - (char*)ji->code_start);
					*catch_frame = frame;
					result = MONO_FIRST_PASS_HANDLED;
					if (method->wrapper_type == MONO_WRAPPER_RUNTIME_INVOKE) {
						//try to find threadpool_perform_wait_callback_method
						unwind_res = unwinder_unwind_frame (&unwinder, jit_tls, NULL, &new_ctx, &new_ctx, NULL, &lmf, NULL, &frame);
						while (unwind_res) {
							if (frame.ji && !frame.ji->is_trampoline && jinfo_get_method (frame.ji)->wrapper_type == MONO_WRAPPER_RUNTIME_INVOKE) {
								*last_mono_wrapper_runtime_invoke = FALSE;
								break;
							}
							unwind_res = unwinder_unwind_frame (&unwinder, jit_tls, NULL, &new_ctx, &new_ctx, NULL, &lmf, NULL, &frame);
						}
					}
					#ifdef HOST_BROWSER
					wasm_sw_exc_end (&swx);
					#endif
					return result;
				}
				mono_error_cleanup (isinst_error);
			}
		}

		*ctx = new_ctx;
	}

	g_assert_not_reached ();
}

static MonoException *
mono_get_exception_runtime_wrapped_checked (MonoObject *wrapped_exception_raw, MonoError *error)
{
	HANDLE_FUNCTION_ENTER ();
	MONO_HANDLE_DCL (MonoObject, wrapped_exception);
	MonoExceptionHandle ret = mono_get_exception_runtime_wrapped_handle (wrapped_exception, error);
	HANDLE_FUNCTION_RETURN_OBJ (ret);
}

#define MONO_PROFILER_RAISE_EXCEPTION_CLAUSE(clause_flags) \
	if (G_UNLIKELY (mono_profiler_clauses_enabled ())) { \
		jit_tls->orig_ex_ctx_set = TRUE; \
		MONO_PROFILER_RAISE (exception_clause, (method, i, clause_flags , ex_obj)); \
		jit_tls->orig_ex_ctx_set = FALSE; \
	}

#define MONO_PROFILER_RAISE_EXCEPTION_LEAVE \
	if (MONO_PROFILER_ENABLED (method_exception_leave) && \
			mono_profiler_get_call_instrumentation_flags (method) & MONO_PROFILER_CALL_INSTRUMENTATION_EXCEPTION_LEAVE) { \
		jit_tls->orig_ex_ctx_set = TRUE; \
		MONO_PROFILER_RAISE (method_exception_leave, (method, ex_obj)); \
		jit_tls->orig_ex_ctx_set = FALSE; \
	}


/**
 * mono_handle_exception_internal:
 * \param ctx saved processor state
 * \param obj the exception object
 * \param resume whenever to resume unwinding based on the state in \c MonoJitTlsData.
 */
static gboolean
mono_handle_exception_internal (MonoContext *ctx, MonoObject *obj, gboolean resume, MonoJitInfo **out_ji)
{
	ERROR_DECL (error);
	MonoDomain *domain = mono_domain_get ();
	MonoJitInfo *ji, *prev_ji;
	static int (*call_filter) (MonoContext *, gpointer) = NULL;
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	MonoLMF *lmf = mono_get_lmf ();
	MonoException *mono_ex;
	gboolean stack_overflow = FALSE;
	MonoMethod *method;
	// int frame_count = 0; // used for debugging
	gint32 filter_idx, first_filter_idx = 0;

	MonoObject *ex_obj = NULL;
	MonoObject *non_exception = NULL;
	Unwinder unwinder;
	gboolean in_interp;
	gboolean is_caught_unmanaged = FALSE;
	gboolean last_mono_wrapper_runtime_invoke = TRUE;

	g_assert (ctx != NULL);
	if (!obj) {
		MonoException *ex = mono_get_exception_null_reference ();
		MonoString *msg = mono_string_new_checked ("Object reference not set to an instance of an object", error);
		mono_error_assert_ok (error);
		MONO_OBJECT_SETREF_INTERNAL (ex, message, msg);
		obj = (MonoObject *)ex;
	}

	/*
	 * Allocate a new exception object instead of the preconstructed ones.
	 */
	if (obj == (MonoObject *)domain->stack_overflow_ex) {
		/*
		 * It is not a good idea to try and put even more pressure on the little stack available.
		 * obj = mono_get_exception_stack_overflow ();
		 */
		stack_overflow = TRUE;
	}
	else if (obj == (MonoObject *)domain->null_reference_ex) {
		obj = (MonoObject *)mono_get_exception_null_reference ();
	}

	if (!mono_object_isinst_checked (obj, mono_defaults.exception_class, error)) {
		mono_error_assert_ok (error);
		non_exception = obj;
		obj = (MonoObject *)mono_get_exception_runtime_wrapped_checked (obj, error);
		mono_error_assert_ok (error);
	}

	mono_ex = (MonoException*)obj;

	if (mini_debug_options.suspend_on_exception) {
		mono_runtime_printf_err ("Exception thrown, suspending...");
		while (1)
			;
	}

	if (mono_ex->caught_in_unmanaged)
		is_caught_unmanaged = TRUE;


	if (mono_object_isinst_checked (obj, mono_defaults.exception_class, error)) {
		mono_ex = (MonoException*)obj;
	} else {
		mono_error_assert_ok (error);
		mono_ex = NULL;
	}

	if (mono_ex && jit_tls->class_cast_from) {
		if (!strcmp (m_class_get_name (mono_ex->object.vtable->klass), "InvalidCastException")) {
			char *from_name = mono_type_get_full_name (jit_tls->class_cast_from);
			char *to_name = mono_type_get_full_name (jit_tls->class_cast_to);
			char *msg = g_strdup_printf ("Unable to cast object of type '%s' to type '%s'.", from_name, to_name);
			mono_ex->message = mono_string_new_checked (msg, error);
			g_free (from_name);
			g_free (to_name);
			if (!is_ok (error)) {
				mono_runtime_printf_err ("Error creating class cast exception message '%s'\n", msg);
				mono_error_assert_ok (error);
			}
			g_free (msg);
		}
		if (!strcmp (m_class_get_name (mono_ex->object.vtable->klass), "ArrayTypeMismatchException")) {
			char *from_name = mono_type_get_full_name (jit_tls->class_cast_from);
			char *to_name = mono_type_get_full_name (jit_tls->class_cast_to);
			char *msg = g_strdup_printf ("Source array of type '%s' cannot be cast to destination array type '%s'.", from_name, to_name);
			mono_ex->message = mono_string_new_checked (msg, error);
			g_free (from_name);
			g_free (to_name);
			if (!is_ok (error)) {
				mono_runtime_printf_err ("Error creating array type mismatch exception message '%s'\n", msg);
				mono_error_assert_ok (error);
			}
			g_free (msg);
		}
	}

	if (!call_filter)
		call_filter = (int (*)(MonoContext *, void*))mono_get_call_filter ();

	g_assert (jit_tls->end_of_stack);
	g_assert (jit_tls->abort_func);

	/*
	 * We set orig_ex_ctx_set to TRUE/FALSE around profiler calls to make sure it doesn't
	 * end up being TRUE on any code path.
	 */
	memcpy (&jit_tls->orig_ex_ctx, ctx, sizeof (MonoContext));

	gboolean enable_trace = FALSE;

	if (!resume) {
		MonoContext ctx_cp = *ctx;
		if (mono_trace_is_enabled ()) {
			error_init_reuse (error);
			MonoMethod *system_exception_get_message = mono_class_get_method_from_name_checked (mono_defaults.exception_class, "get_Message", 0, 0, error);
			mono_error_cleanup (error);
			MonoMethod *get_message = system_exception_get_message == NULL ? NULL : mono_object_get_virtual_method_internal (obj, system_exception_get_message);
			MonoObject *message;
			const char *type_name = m_class_get_name (mono_object_class (mono_ex));
			char *msg = NULL;
			error_init_reuse (error);
			if (get_message == NULL) {
				message = NULL;
			} else if (!strcmp (type_name, "OutOfMemoryException") || !strcmp (type_name, "StackOverflowException")) {
				message = NULL;
				msg = g_strdup_printf ("(No exception message for: %s)\n", type_name);
			} else {
				MonoObject *exc = NULL;
				message = mono_runtime_try_invoke (get_message, obj, NULL, &exc, error);
				g_assert (exc == NULL);
				mono_error_assert_ok (error);
			}
			if (msg == NULL) {
				if (message) {
					msg = mono_string_to_utf8_checked_internal ((MonoString *) message, error);
					if (!is_ok (error)) {
						mono_error_cleanup (error);
						msg = g_strdup ("(error while display System.Exception.Message property)");
					}
				} else {
					msg = g_strdup ("(System.Exception.Message property not available)");
				}
			}
			g_print ("[%p:] EXCEPTION handling: %s.%s: %s\n", (void*)(gsize)mono_native_thread_id_get (), m_class_get_name_space (mono_object_class (obj)), m_class_get_name (mono_object_class (obj)), msg);
			g_free (msg);
			if (mono_ex && mono_trace_eval_exception (mono_object_class (mono_ex))) {
				enable_trace = TRUE;
				mono_print_thread_dump_from_ctx (ctx);
			}
		}

		jit_tls->orig_ex_ctx_set = TRUE;
		MONO_PROFILER_RAISE (exception_throw, (obj));
		jit_tls->orig_ex_ctx_set = FALSE;

		mono_first_chance_exception_internal (obj);

		StackFrameInfo catch_frame;
		MonoFirstPassResult res;
		res = handle_exception_first_pass (&ctx_cp, obj, &first_filter_idx, &ji, &prev_ji, non_exception, &catch_frame, &last_mono_wrapper_runtime_invoke, enable_trace);

		if (res == MONO_FIRST_PASS_UNHANDLED) {
			if (mini_debug_options.break_on_exc)
				G_BREAKPOINT ();
			mono_component_debugger ()->handle_exception ((MonoException *)obj, ctx, NULL, NULL);

			// FIXME: This runs managed code so it might cause another stack overflow when
			// we are handling a stack overflow
			mini_set_abort_threshold (&catch_frame);
			mono_unhandled_exception_internal (obj);
		} else {
			if (!ji || (jinfo_get_method (ji)->wrapper_type == MONO_WRAPPER_RUNTIME_INVOKE)) {
				if (last_mono_wrapper_runtime_invoke && !mono_thread_internal_current ()->threadpool_thread) {
					mono_component_debugger ()->handle_exception ((MonoException *)obj, ctx, NULL, NULL);
					if (mini_get_debug_options ()->top_runtime_invoke_unhandled) {
						mini_set_abort_threshold (&catch_frame);
						mono_unhandled_exception_internal (obj);
					}
				} else {
					mono_component_debugger ()->handle_exception ((MonoException *)obj, ctx, &ctx_cp, &catch_frame);
				}
			}
			else if (res != MONO_FIRST_PASS_CALLBACK_TO_NATIVE)
				if (!is_caught_unmanaged)
					mono_component_debugger ()->handle_exception ((MonoException *)obj, ctx, &ctx_cp, &catch_frame);
		}
	}

	if (out_ji)
		*out_ji = NULL;
	filter_idx = 0;

	unwinder_init (&unwinder);

	while (1) {
		MonoContext new_ctx;
		int clause_index_start = 0;
		gboolean unwind_res = TRUE;
		StackFrameInfo frame;
		gpointer ip;

		if (resume) {
			resume = FALSE;
			ji = jit_tls->resume_state.ji;
			new_ctx = jit_tls->resume_state.new_ctx;
			clause_index_start = jit_tls->resume_state.clause_index;
			lmf = jit_tls->resume_state.lmf;
			first_filter_idx = jit_tls->resume_state.first_filter_idx;
			filter_idx = jit_tls->resume_state.filter_idx;
			in_interp = FALSE;
			frame.native_offset = 0;
		} else {
			unwind_res = unwinder_unwind_frame (&unwinder, jit_tls, NULL, ctx, &new_ctx, NULL, &lmf, NULL, &frame);
			if (!unwind_res) {
				*(mono_get_lmf_addr ()) = lmf;

				jit_tls->abort_func (obj);
				g_assert_not_reached ();
			}
			in_interp = FALSE;
			switch (frame.type) {
			case FRAME_TYPE_DEBUGGER_INVOKE:
			case FRAME_TYPE_MANAGED_TO_NATIVE:
			case FRAME_TYPE_TRAMPOLINE:
			case FRAME_TYPE_INTERP_TO_MANAGED_WITH_CTX:
			case FRAME_TYPE_INTERP_ENTRY:
			case FRAME_TYPE_JIT_ENTRY:
				*ctx = new_ctx;
				continue;
			case FRAME_TYPE_INTERP_TO_MANAGED:
				continue;
			case FRAME_TYPE_MANAGED:
				break;
			case FRAME_TYPE_INTERP:
			case FRAME_TYPE_IL_STATE:
				in_interp = TRUE;
				break;
			default:
				g_assert_not_reached ();
				break;
			}
			ji = frame.ji;
		}

		if (in_interp)
			ip = (guint8*)ji->code_start + frame.native_offset;
		else
			ip = MONO_CONTEXT_GET_IP (ctx);
#ifdef HOST_BROWSER
		if (in_interp && clause_index_start == 0)   /* a resumed LLVM finally indexes the jinfo it started with */
			wasm_ehjt_frame (&frame, &ji, &ip);
#endif

		method = jinfo_get_method (ji);
		// frame_count ++;
		// printf ("[%d] %s.\n", frame_count, mono_method_full_name (method, TRUE));

		if (method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED && ftnptr_eh_callback) {
			MonoGCHandle handle = mono_gchandle_new_internal (obj, FALSE);
			MONO_STACKDATA (stackptr);

			mono_threads_enter_gc_safe_region_unbalanced_internal (&stackptr);
			mono_set_lmf (lmf);
			ftnptr_eh_callback (handle);
			g_error ("Did not expect ftnptr_eh_callback to return.");
		}

		for (int i = clause_index_start; GINT_TO_UINT32(i) < ji->num_clauses; i++) {
			MonoJitExceptionInfo *ei = &ji->clauses [i];
			gboolean filtered = FALSE;

			// StackOverflowException shouldn't be caught
			if (stack_overflow)
				continue;

			if (is_address_protected (ji, ei, ip)) {
				/* catch block */
				MonoClass *catch_class = get_exception_catch_class (ei, ji, ctx);

				/*
				 * Have to unwrap RuntimeWrappedExceptions if the
				 * method's assembly doesn't have a RuntimeCompatibilityAttribute.
				 */
				if (non_exception && !wrap_non_exception_throws (method))
					ex_obj = non_exception;
				else
					ex_obj = obj;

				if (((ei->flags == MONO_EXCEPTION_CLAUSE_NONE) || (ei->flags == MONO_EXCEPTION_CLAUSE_FILTER))) {
#ifndef MONO_CROSS_COMPILE
#ifdef MONO_CONTEXT_SET_LLVM_EXC_REG
					MONO_CONTEXT_SET_LLVM_EXC_REG (ctx, ex_obj);
#else
					g_assert (!ji->from_llvm);
					/* store the exception object in bp + ei->exvar_offset */
					*((gpointer *)(gpointer)((char *)MONO_CONTEXT_GET_BP (ctx) + ei->exvar_offset)) = ex_obj;
#endif
#endif
				}

#ifdef MONO_CONTEXT_SET_LLVM_EH_SELECTOR_REG
				if (ji->from_llvm)
					MONO_CONTEXT_SET_LLVM_EH_SELECTOR_REG (ctx, ei->clause_index);
#endif

				if (ei->flags == MONO_EXCEPTION_CLAUSE_FILTER) {
					/*
					 * Filter clauses should only be run in the
					 * first pass of exception handling.
					 */
					filtered = (filter_idx == first_filter_idx);
					filter_idx ++;
				}

				error_init (error);
				if ((ei->flags == MONO_EXCEPTION_CLAUSE_NONE &&
					 !MONO_CLASS_IS_INTERFACE_INTERNAL (catch_class) &&
				     mono_object_isinst_checked (ex_obj, catch_class, error)) || filtered) {
					/*
					 * This guards against the situation that we abort a thread that is executing a finally clause
					 * that was called by the EH machinery. It won't have a guard trampoline installed, so we must
					 * check for this situation here and resume interruption if we are below the guarded block.
					 */
					if (G_UNLIKELY (jit_tls->handler_block)) {
						gboolean is_outside = FALSE;
						gpointer prot_bp = MONO_CONTEXT_GET_BP (&jit_tls->handler_block_context);
						gpointer catch_bp = MONO_CONTEXT_GET_BP (ctx);
						//FIXME make this stack direction aware

						if (catch_bp > prot_bp) {
							is_outside = TRUE;
						} else if (catch_bp == prot_bp) {
							/* Can be either try { try { } catch {} } finally {} or try { try { } finally {} } catch {}
							 * So we check if the catch handler_start is protected by the guarded handler protected region
							 *
							 * Assumptions:
							 *	If there is an outstanding guarded_block return address, it means the current thread must be aborted.
							 *	This is the only way to reach out the guarded block as other cases are handled by the trampoline.
							 *	There aren't any further finally/fault handler blocks down the stack over this exception.
							 *   This must be ensured by the code that installs the guard trampoline.
							 */
							g_assert (ji == mini_jit_info_table_find ((char *)MONO_CONTEXT_GET_IP (&jit_tls->handler_block_context)));

							if (!is_address_protected (ji, jit_tls->handler_block, ei->handler_start)) {
								is_outside = TRUE;
							}
						}
						if (is_outside) {
							jit_tls->handler_block = NULL;
							mono_thread_resume_interruption (TRUE); /*We ignore the exception here, it will be raised later*/
						}
					}

					if (mono_trace_is_enabled () && mono_trace_eval (method))
						g_print ("EXCEPTION: catch found at clause %d of %s\n", i, mono_method_full_name (method, TRUE));

					/*
					 * At this point, ei->flags can be either MONO_EXCEPTION_CLAUSE_NONE for a
					 * a try-catch clause or MONO_EXCEPTION_CLAUSE_FILTER for a try-filter-catch
					 * clause. Since we specifically want to indicate that we're executing the
					 * catch portion of this EH clause, pass MONO_EXCEPTION_CLAUSE_NONE explicitly
					 * instead of ei->flags.
					 */
					MONO_PROFILER_RAISE_EXCEPTION_CLAUSE ( MONO_EXCEPTION_CLAUSE_NONE );

					MONO_PROFILER_RAISE_EXCEPTION_LEAVE;

					mini_set_abort_threshold (&frame);

#ifdef HOST_BROWSER
					{
						/* AOT-style wasm-JIT in-method EH: this catch is in a JITted wasm method's il_state frame
						 * (an "island", pushed by the method prologue). Its handler runs in the method's OWN wasm
						 * landing pad, reached by a native (C++/wasm-EH) unwind — NOT the interpreter (the island
						 * il_state has no frame data, so run_clause_with_il_state can't run it). STOP pass-1 here
						 * (this island is the nearest handler) so no outer frame's finally runs and we never fall
						 * into the IL_STATE path below. Keyed on is_island (ANY active island, not just the
						 * innermost) so a handler in an OUTER nested JITted method is delivered the same way.
						 *
						 * Set up the landing-pad handoff UNCONDITIONALLY — identical for a native throw and a
						 * cooperative interp_throw, so no native-unwinding flag is needed (which also removes its
						 * nested-throw reentrancy hazard): (1) jit_tls->thrown_exc is what the landing pad's
						 * dispatch (mini_llvmonly_load_exception) reads — a native thrower re-sets it after pass-1
						 * (idempotent), a cooperative interp_throw never would (that missing set was the
						 * uncaught-WebAssembly.Exception escape); (2) interp resume-state with a NULL handler_frame
						 * makes a cooperative throw's need_native_unwind perform the unwind, and is harmless for a
						 * native throw (the thrower unwinds directly; the dispatch clears the resume-state on the
						 * catch). Leave jit_tls->lmf as-is so the island LMF stays live for the landing pad. */
						extern int mono_wasm_jit_is_island (MonoMethodILState *il_state);
						if (frame.type == FRAME_TYPE_IL_STATE && mono_wasm_jit_is_island (frame.il_state)) {
							if (jit_tls->thrown_exc)
								mono_gchandle_set_target (jit_tls->thrown_exc, obj);
							else
								jit_tls->thrown_exc = mono_gchandle_new_internal (obj, TRUE);
							mini_get_interp_callbacks ()->set_resume_state (jit_tls, ex_obj, ei, NULL, NULL);
							return 0;
						}
					}
#endif

					if (frame.type == FRAME_TYPE_IL_STATE) {
						if (mono_trace_is_enabled () && mono_trace_eval (method))
							g_print ("EXCEPTION: catch clause found in AOTed code.\n");
						/*
						 * Save the state needed to execute the catch clause in TLS, then
						 * throw a c++ exception which is going to be caught by AOTed
						 * methods, then execute the clause and the rest of the method
						 * using the interpreter.
						 */
						/*
						 * resume_state.ex_gchandle is shared with the finally-resume path
						 * (mono_handle_exception_internal above). If a finally handler threw a
						 * superseding exception that is now being caught here, that path left a
						 * handle behind that will never be resumed; free it instead of
						 * asserting, mirroring the finally path.
						 */
						if (jit_tls->resume_state.ex_gchandle)
							mono_gchandle_free_internal (jit_tls->resume_state.ex_gchandle);
						jit_tls->resume_state.ex_gchandle = mono_gchandle_new_internal ((MonoObject*)obj, FALSE);
						jit_tls->resume_state.ji = ji;
						jit_tls->resume_state.clause_index = i;
						jit_tls->resume_state.il_state = frame.il_state;

						/* Instruct the interpreter to unwind back to AOTed code */
						mini_get_interp_callbacks ()->set_resume_state (jit_tls, ex_obj, ei, NULL, NULL);
					}

					if (in_interp) {
						/*
						 * ctx->pc points into the interpreter, after the call which transitioned to
						 * JITted code. Store the unwind state into the
						 * interpreter state, then resume, the interpreter will unwind itself until
						 * it reaches the target frame and will continue execution from there.
						 * The resuming is kinda hackish, from the native code standpoint, it looks
						 * like the call which transitioned to JITted code has succeeded, but the
						 * return value register etc. is not set, so we have to be careful.
						 */
						mini_get_interp_callbacks ()->set_resume_state (jit_tls, ex_obj, ei, frame.interp_frame, ei->handler_start);
						/* Undo the IP adjustment done by mono_arch_unwind_frame () */
						/* ip == 0 means an interpreter frame */
						if (MONO_CONTEXT_GET_IP (ctx) != 0)
							mono_arch_undo_ip_adjustment (ctx);
					} else {
						MONO_CONTEXT_SET_IP (ctx, ei->handler_start);
					}
					mono_set_lmf (lmf);
					if (obj == (MonoObject *)domain->stack_overflow_ex)
						jit_tls->handling_stack_ovf = FALSE;

					return 0;
				}
				mono_error_cleanup (error);
				if (ei->flags == MONO_EXCEPTION_CLAUSE_FAULT) {
					if (mono_trace_is_enabled () && mono_trace_eval (method))
						g_print ("EXCEPTION: fault clause %d of %s\n", i, mono_method_full_name (method, TRUE));

						MONO_PROFILER_RAISE_EXCEPTION_CLAUSE ((MonoExceptionEnum)ei->flags);

						MONO_PROFILER_RAISE_EXCEPTION_LEAVE;
				}
				if (ei->flags == MONO_EXCEPTION_CLAUSE_FINALLY) {
					if (mono_trace_is_enabled () && mono_trace_eval (method))
						g_print ("EXCEPTION: finally clause %d of %s\n", i, mono_method_full_name (method, TRUE));

					MONO_PROFILER_RAISE_EXCEPTION_CLAUSE ((MonoExceptionEnum)ei->flags);

					MONO_PROFILER_RAISE_EXCEPTION_LEAVE;
				}
				if (ei->flags == MONO_EXCEPTION_CLAUSE_FAULT || ei->flags == MONO_EXCEPTION_CLAUSE_FINALLY) {
#ifdef HOST_BROWSER
					{
						/* A finally in a JITted wasm island frame: it runs in the method's wasm landing pad
						 * (reached by the native unwind), then OP_ENDFINALLY re-raises (a fresh native throw) to
						 * continue unwinding to the next enclosing clause. STOP pass-1 here (no OUTER finally runs
						 * prematurely, and we never interpret the island's zeroed clause frame via
						 * run_clause_with_il_state). Same unconditional landing-pad handoff as the catch stop above —
						 * thrown_exc is also read by the OP_ENDFINALLY re-raise. Leave jit_tls->lmf as-is. */
						extern int mono_wasm_jit_is_island (MonoMethodILState *il_state);
						if (frame.type == FRAME_TYPE_IL_STATE && mono_wasm_jit_is_island (frame.il_state)) {
							if (jit_tls->thrown_exc)
								mono_gchandle_set_target (jit_tls->thrown_exc, obj);
							else
								jit_tls->thrown_exc = mono_gchandle_new_internal (obj, TRUE);
							mini_get_interp_callbacks ()->set_resume_state (jit_tls, ex_obj, ei, NULL, NULL);
							return 0;
						}
					}
#endif
					mono_set_lmf (lmf);
					if (ji->from_llvm) {
						/*
						 * LLVM compiled finally handlers follow the design
						 * of the c++ ehabi, i.e. they call a resume function
						 * at the end instead of returning to the caller.
						 * So save the exception handling state,
						 * mono_resume_unwind () will call us again to continue
						 * the unwinding.
						 */
						/*
						 * Keep the exception object alive across the (managed) finally
						 * handler using a GC handle. The handler can reach a GC
						 * safepoint, and a moving GC would otherwise collect the exception
						 * (or invalidate a raw pointer stored here); the handle keeps it
						 * alive and tracks relocation (see mono_resume_unwind ()).
						 */
						if (jit_tls->resume_state.ex_gchandle)
							mono_gchandle_free_internal (jit_tls->resume_state.ex_gchandle);
						jit_tls->resume_state.ex_gchandle = mono_gchandle_new_internal (obj, FALSE);
						jit_tls->resume_state.ji = ji;
						jit_tls->resume_state.clause_index = i + 1;
						jit_tls->resume_state.ctx = *ctx;
						jit_tls->resume_state.new_ctx = new_ctx;
						jit_tls->resume_state.lmf = lmf;
						jit_tls->resume_state.first_filter_idx = first_filter_idx;
						jit_tls->resume_state.filter_idx = filter_idx;
						mini_set_abort_threshold (&frame);
						MONO_CONTEXT_SET_IP (ctx, ei->handler_start);
						return 0;
					} else {
						mini_set_abort_threshold (&frame);
						if (frame.type == FRAME_TYPE_IL_STATE) {
							if (mono_trace_is_enabled () && mono_trace_eval (method))
								g_print ("EXCEPTION: finally/fault clause found in AOTed code, running it with the interpreter.\n");
							mini_get_interp_callbacks ()->run_clause_with_il_state (frame.il_state, i, NULL, NULL);
						} else if (in_interp) {
							gboolean has_ex = mini_get_interp_callbacks ()->run_finally (&frame, i);
							if (has_ex) {
								/*
								 * If run_finally didn't resume to a context, it means that the handler frame
								 * is linked to the frame calling finally through interpreter frames. This
								 * means that we will reach the handler frame by resuming the current context.
								 */
								if (MONO_CONTEXT_GET_IP (ctx) != 0)
									mono_arch_undo_ip_adjustment (ctx);
								return 0;
							}
						} else {
							call_filter (ctx, ei->handler_start);
						}
					}
				}
			}
		}

		*ctx = new_ctx;
	}

	g_assert_not_reached ();
}

/**
 * mono_debugger_run_finally:
 * \param start_ctx saved processor state
 * This method is called by the Mono Debugger to call all \c finally clauses of the
 * current stack frame.  It's used when the user issues a \c return command to make
 * the current stack frame return.  After returning from this method, the debugger
 * unwinds the stack one frame and gives control back to the user.
 * NOTE: This method is only used when running inside the Mono Debugger.
 */
void
mono_debugger_run_finally (MonoContext *start_ctx)
{
	static int (*call_filter) (MonoContext *, gpointer) = NULL;
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	MonoLMF *lmf = mono_get_lmf ();
	MonoContext ctx, new_ctx;
	MonoJitInfo *ji, rji;

	ctx = *start_ctx;

	ji = mono_find_jit_info (jit_tls, &rji, NULL, &ctx, &new_ctx, NULL, &lmf, NULL, NULL);
	if (!ji || ji == (gpointer)-1)
		return;

	if (!call_filter)
		call_filter = (int (*)(MonoContext *, void *))mono_get_call_filter ();

	for (guint32 i = 0; i < ji->num_clauses; i++) {
		MonoJitExceptionInfo *ei = &ji->clauses [i];

		if (is_address_protected (ji, ei, MONO_CONTEXT_GET_IP (&ctx)) &&
		    (ei->flags & MONO_EXCEPTION_CLAUSE_FINALLY)) {
			call_filter (&ctx, ei->handler_start);
		}
	}
}

static gint32 exceptions_thrown;

/**
 * mono_handle_exception:
 * \param ctx saved processor state
 * \param obj the exception object
 *
 *   Handle the exception OBJ starting from the state CTX. Modify CTX to point to the handler clause if the exception is caught, and
 * return TRUE.
 */
gboolean
mono_handle_exception (MonoContext *ctx, gpointer void_obj)
{
	MonoObject *obj = (MonoObject*)void_obj;

	MONO_REQ_GC_UNSAFE_MODE;

	mono_atomic_inc_i32 (&exceptions_thrown);

	return mono_handle_exception_internal (ctx, obj, FALSE, NULL);
}

guint32
mono_get_exception_count (void)
{
	return (guint32)exceptions_thrown;
}

#ifdef MONO_ARCH_SIGSEGV_ON_ALTSTACK

#ifndef MONO_ARCH_USE_SIGACTION
#error "Can't use sigaltstack without sigaction"
#endif

void
mono_setup_altstack (MonoJitTlsData *tls)
{
	size_t stsize = 0;
	stack_t sa;
	guint8 *staddr = NULL;
#if defined(TARGET_OSX) || defined(_AIX)
	/*
	 * On macOS Mojave we are encountering a bug when changing mapping for main thread
	 * stack pages. Stack overflow on main thread will kill the app.
	 *
	 * AIX seems problematic as well; it gives ENOMEM for mprotect and valloc, if we
	 * do this for thread 1 with its stack at the top of memory. Other threads seem
	 * fine for the altstack guard page, though.
	 */
	gboolean disable_stack_guard = mono_threads_platform_is_main_thread ();
#else
	gboolean disable_stack_guard = FALSE;
#endif

	if (mono_running_on_valgrind ())
		return;

	mono_thread_info_get_stack_bounds (&staddr, &stsize);

	g_assert (staddr);

	tls->end_of_stack = staddr + stsize;
	tls->stack_size = stsize;

	/*g_print ("thread %p, stack_base: %p, stack_size: %d\n", (gpointer)pthread_self (), staddr, stsize);*/

	if (!disable_stack_guard) {
		tls->stack_ovf_guard_base = staddr + mono_pagesize ();
		tls->stack_ovf_guard_size = ALIGN_TO (MONO_STACK_OVERFLOW_GUARD_SIZE, mono_pagesize ());

		g_assert ((guint8*)&sa >= (guint8*)tls->stack_ovf_guard_base + tls->stack_ovf_guard_size);

		if (mono_mprotect (tls->stack_ovf_guard_base, tls->stack_ovf_guard_size, MONO_MMAP_NONE)) {
			/* mprotect can fail for the main thread stack */
			gpointer gaddr = mono_valloc (tls->stack_ovf_guard_base, tls->stack_ovf_guard_size, MONO_MMAP_NONE|MONO_MMAP_PRIVATE|MONO_MMAP_ANON|MONO_MMAP_FIXED, MONO_MEM_ACCOUNT_EXCEPTIONS);
			if (gaddr) {
				g_assert (gaddr == tls->stack_ovf_guard_base);
				tls->stack_ovf_valloced = TRUE;
			} else {
				g_warning ("couldn't allocate guard page, continue without it");
				tls->stack_ovf_guard_base = NULL;
				tls->stack_ovf_guard_size = 0;
			}
		}
	}

	/* Setup an alternate signal stack */
	tls->signal_stack = mono_valloc (0, MONO_ARCH_SIGNAL_STACK_SIZE, MONO_MMAP_READ|MONO_MMAP_WRITE|MONO_MMAP_PRIVATE|MONO_MMAP_ANON, MONO_MEM_ACCOUNT_EXCEPTIONS);
	tls->signal_stack_size = MONO_ARCH_SIGNAL_STACK_SIZE;

	g_assert (tls->signal_stack);

	sa.ss_sp = tls->signal_stack;
	sa.ss_size = MONO_ARCH_SIGNAL_STACK_SIZE;
	sa.ss_flags = 0;
	g_assert (sigaltstack (&sa, NULL) == 0);

	if (tls->stack_ovf_guard_base)
		mono_gc_register_altstack ((char*)tls->stack_ovf_guard_base + tls->stack_ovf_guard_size, (char*)staddr + stsize - ((char*)tls->stack_ovf_guard_base + tls->stack_ovf_guard_size), tls->signal_stack, tls->signal_stack_size);
	else
		mono_gc_register_altstack (staddr, stsize, tls->signal_stack, tls->signal_stack_size);

}

void
mono_free_altstack (MonoJitTlsData *tls)
{
	stack_t sa;
	int err;

	sa.ss_sp = tls->signal_stack;
	sa.ss_size = MONO_ARCH_SIGNAL_STACK_SIZE;
	sa.ss_flags = SS_DISABLE;
	err = sigaltstack  (&sa, NULL);
	g_assert (err == 0);

	if (tls->signal_stack)
		mono_vfree (tls->signal_stack, MONO_ARCH_SIGNAL_STACK_SIZE, MONO_MEM_ACCOUNT_EXCEPTIONS);

	if (!tls->stack_ovf_guard_base)
		return;
	if (tls->stack_ovf_valloced)
		mono_vfree (tls->stack_ovf_guard_base, tls->stack_ovf_guard_size, MONO_MEM_ACCOUNT_EXCEPTIONS);
	else
		mono_mprotect (tls->stack_ovf_guard_base, tls->stack_ovf_guard_size, MONO_MMAP_READ|MONO_MMAP_WRITE);
}

#elif HAVE_API_SUPPORT_WIN32_SET_THREAD_STACK_GUARANTEE && defined(HOST_WIN32)
void
mono_setup_altstack (MonoJitTlsData *tls)
{
	// Alt stack is not supported on Windows, but we can use this point to at least
	// reserve a stack guarantee of available stack memory when handling stack overflow.
	ULONG new_stack_guarantee = (ULONG)ALIGN_TO (MONO_STACK_OVERFLOW_GUARD_SIZE, ((gssize)mono_pagesize ()));
	SetThreadStackGuarantee (&new_stack_guarantee);
}

void
mono_free_altstack (MonoJitTlsData *tls)
{
}

#else /* !MONO_ARCH_SIGSEGV_ON_ALTSTACK */

void
mono_setup_altstack (MonoJitTlsData *tls)
{
}

void
mono_free_altstack (MonoJitTlsData *tls)
{
}

#endif /* MONO_ARCH_SIGSEGV_ON_ALTSTACK */

gboolean
mono_handle_soft_stack_ovf (MonoJitTlsData *jit_tls, MonoJitInfo *ji, void *ctx, MONO_SIG_HANDLER_INFO_TYPE *siginfo, guint8* fault_addr)
{
	if (!jit_tls)
		return FALSE;

	if (mono_llvm_only)
		return FALSE;

	/* we got a stack overflow in the soft-guard pages
	 * There are two cases:
	 * 1) managed code caused the overflow: we unprotect the soft-guard page
	 * and let the arch-specific code trigger the exception handling mechanism
	 * in the thread stack. The soft-guard pages will be protected again as the stack is unwound.
	 * 2) unmanaged code caused the overflow: we unprotect the soft-guard page
	 * and hope we can continue with those enabled, at least until the hard-guard page
	 * is hit. The alternative to continuing here is to just print a message and abort.
	 * We may add in the future the code to protect the pages again in the codepath
	 * when we return from unmanaged to managed code.
	 */
	if (jit_tls->stack_ovf_guard_size && fault_addr >= (guint8*)jit_tls->stack_ovf_guard_base &&
			fault_addr < (guint8*)jit_tls->stack_ovf_guard_base + jit_tls->stack_ovf_guard_size) {
		gboolean handled = FALSE;

		mono_mprotect (jit_tls->stack_ovf_guard_base, jit_tls->stack_ovf_guard_size, MONO_MMAP_READ|MONO_MMAP_WRITE);
#ifdef MONO_ARCH_SIGSEGV_ON_ALTSTACK
		if (ji) {
			mono_arch_handle_altstack_exception (ctx, siginfo, fault_addr, TRUE);
			handled = TRUE;
		}
#endif
		if (!handled) {
			/* We print a message: after this even managed stack overflows
			 * may crash the runtime
			 */
			mono_runtime_printf_err ("Stack overflow in unmanaged: IP: %p, fault addr: %p", mono_arch_ip_from_context (ctx), fault_addr);
			if (!jit_tls->handling_stack_ovf) {
				jit_tls->handling_stack_ovf = 1;
			} else {
				/*fprintf (stderr, "Already handling stack overflow\n");*/
			}
		}
		return TRUE;
	}
	return FALSE;
}

typedef struct {
	MonoMethod *omethod;
	int count;
} PrintOverflowUserData;

static gboolean
print_overflow_stack_frame (StackFrameInfo *frame, MonoContext *ctx, gpointer data)
{
	MonoMethod *method = NULL;
	PrintOverflowUserData *user_data = (PrintOverflowUserData *)data;
	gchar *location;

	if (frame->ji && frame->type != FRAME_TYPE_TRAMPOLINE)
		method = jinfo_get_method (frame->ji);

	if (method) {
		if (user_data->count == 0) {
			/* The first frame is in its prolog, so a line number cannot be computed */
			user_data->count ++;
			return FALSE;
		}

		/* If this is a one method overflow, skip the other instances */
		if (method == user_data->omethod)
			return FALSE;

		location = mono_debug_print_stack_frame (method, frame->native_offset, NULL);
		mono_runtime_printf_err ("  %s", location);
		g_free (location);

		if (user_data->count == 1) {
			mono_runtime_printf_err ("  <...>");
			user_data->omethod = method;
		} else {
			user_data->omethod = NULL;
		}

		user_data->count ++;
	} else
		mono_runtime_printf_err ("  at <unknown> <0x%05x>", frame->native_offset);

	return FALSE;
}

void
mono_handle_hard_stack_ovf (MonoJitTlsData *jit_tls, MonoJitInfo *ji, MonoContext *mctx, guint8* fault_addr)
{
	PrintOverflowUserData ud;

	/* we don't do much now, but we can warn the user with a useful message */
	mono_runtime_printf_err ("Stack overflow: IP: %p, fault addr: %p", MONO_CONTEXT_GET_IP (mctx), fault_addr);

	mono_runtime_printf_err ("Stacktrace:");

	memset (&ud, 0, sizeof (ud));

	mono_walk_stack_with_ctx (print_overflow_stack_frame, mctx, MONO_UNWIND_LOOKUP_ACTUAL_METHOD, &ud);

	_exit (1);
}

static gboolean
print_stack_frame_signal_safe (StackFrameInfo *frame, MonoContext *ctx, gpointer data)
{
	MonoMethod *method = NULL;

	if (frame->ji && frame->type != FRAME_TYPE_TRAMPOLINE && !frame->ji->async)
		method = jinfo_get_method (frame->ji);

	if (method) {
		const char *name_space = m_class_get_name_space (method->klass);
		g_async_safe_printf("\t  at %s%s%s:%s <0x%05x>\n", name_space, (name_space [0] != '\0' ? "." : ""), m_class_get_name (method->klass), method->name, frame->native_offset);
	} else {
		g_async_safe_printf("\t  at <unknown> <0x%05x>\n", frame->native_offset);
	}

	return FALSE;
}

static G_GNUC_UNUSED gboolean
print_stack_frame_to_string (StackFrameInfo *frame, MonoContext *ctx, gpointer data)
{
	GString *p = (GString*)data;
	MonoMethod *method = NULL;

	if (frame->ji && frame->type != FRAME_TYPE_TRAMPOLINE)
		method = jinfo_get_method (frame->ji);

	if (method) {
		gchar *location = mono_debug_print_stack_frame (method, frame->native_offset, NULL);
		g_string_append_printf (p, "  %s\n", location);
		g_free (location);
	} else
		g_string_append_printf (p, "  at <unknown> <0x%05x>\n", frame->native_offset);

	return FALSE;
}

#ifndef MONO_CROSS_COMPILE

/*
 * mono_handle_native_crash:
 *
 *   Handle a native crash (e.g. SIGSEGV) while in native code by
 *   printing diagnostic information and aborting.
 */
void
mono_handle_native_crash (const char *signal, MonoContext *mctx, MONO_SIG_HANDLER_INFO_TYPE *info)
{
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();

#ifdef MONO_ARCH_USE_SIGACTION
	/* Remove our SIGABRT handler */
	mono_runtime_posix_restore_handler (SIGABRT);

	/* On some systems we get a SIGILL when calling abort (), because it might
	 * fail to raise SIGABRT */
	mono_runtime_posix_restore_handler (SIGILL);

	/* Remove SIGCHLD, it uses the finalizer thread */
	mono_runtime_posix_restore_handler (SIGCHLD);

	/* Remove SIGQUIT, we are already dumping threads */
	mono_runtime_posix_restore_handler (SIGQUIT);
#endif

	if (mini_debug_options.suspend_on_native_crash) {
		g_async_safe_printf ("Received %s, suspending...\n", signal);
		while (1) {
			// Sleep for 1 second.
			g_usleep (1000 * 1000);
		}
	}

	/*
	 * A crash indicates something went very wrong so we can no longer depend
	 * on anything working. So try to print out lots of diagnostics, starting
	 * with ones which have a greater chance of working.
	 */

	g_async_safe_printf("\n=================================================================\n");
	g_async_safe_printf("\tNative Crash Reporting\n");
	g_async_safe_printf("=================================================================\n");
	g_async_safe_printf("Got a %s while executing native code. This usually indicates\n", signal);
	g_async_safe_printf("a fatal error in the mono runtime or one of the native libraries \n");
	g_async_safe_printf("used by your application.\n");
	g_async_safe_printf("=================================================================\n");
	mono_dump_native_crash_info (signal, mctx, info);

	/* !jit_tls means the thread was not registered with the runtime */
	// This must be below the native crash dump, because we can't safely
	// do runtime state probing after we have walked the managed stack here.
	if (jit_tls && mono_thread_internal_current () && mctx) {
		g_async_safe_printf ("\n=================================================================\n");
		g_async_safe_printf ("\tManaged Stacktrace:\n");
		g_async_safe_printf ("=================================================================\n");

		mono_walk_stack_full (print_stack_frame_signal_safe, mctx, jit_tls, mono_get_lmf (), MONO_UNWIND_LOOKUP_IL_OFFSET | MONO_UNWIND_SIGNAL_SAFE, NULL);

		g_async_safe_printf ("=================================================================\n");
	}

	mono_post_native_crash_handler (signal, mctx, info, mono_do_crash_chaining);
}

#else

void
mono_handle_native_crash (const char *signal, MonoContext *mctx, MONO_SIG_HANDLER_INFO_TYPE *info)
{
	g_assert_not_reached ();
}

#endif /* !MONO_CROSS_COMPILE */

static void
mono_print_thread_dump_internal (void *sigctx, MonoContext *start_ctx)
{
	MonoInternalThread *thread = mono_thread_internal_current ();
	MonoContext ctx;
	GString* text;

	if (!thread)
		return;

	text = g_string_new (0);

	mono_gstring_append_thread_name (text, thread);

	g_string_append_printf (text, " tid=%p this=%p ", (gpointer)(gsize)thread->tid, thread);
	mono_thread_internal_describe (thread, text);
	g_string_append (text, "\n");

	if (start_ctx) {
		memcpy (&ctx, start_ctx, sizeof (MonoContext));
	} else if (!sigctx)
		MONO_INIT_CONTEXT_FROM_FUNC (&ctx, mono_print_thread_dump);
	else
		mono_sigctx_to_monoctx (sigctx, &ctx);

	mono_walk_stack_with_ctx (print_stack_frame_to_string, &ctx, MONO_UNWIND_LOOKUP_ALL, text);

#if HOST_WASM
	mono_runtime_printf_err ("%s\n", text->str); //to print the native callstack
#else
	mono_runtime_printf ("%s", text->str);
#endif

#if HOST_WIN32 && TARGET_WIN32 && _DEBUG
	OutputDebugStringA(text->str);
#endif

	g_string_free (text, TRUE);
	mono_runtime_stdout_fflush ();
}

/**
 * mono_print_thread_dump:
 *
 * Print information about the current thread to stdout.
 * \p sigctx can be NULL, allowing this to be called from gdb.
 */
void
mono_print_thread_dump (void *sigctx)
{
	mono_print_thread_dump_internal (sigctx, NULL);
}

void
mono_print_thread_dump_from_ctx (MonoContext *ctx)
{
	mono_print_thread_dump_internal (NULL, ctx);
}

/*
 * mono_resume_unwind:
 *
 *   This is called by a trampoline from LLVM compiled finally clauses to continue
 * unwinding.
 */
void
mono_resume_unwind (MonoContext *ctx)
{
	MONO_REQ_GC_UNSAFE_MODE;

	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	MonoContext new_ctx;

	MONO_CONTEXT_SET_IP (ctx, MONO_CONTEXT_GET_IP (&jit_tls->resume_state.ctx));
	MONO_CONTEXT_SET_SP (ctx, MONO_CONTEXT_GET_SP (&jit_tls->resume_state.ctx));
	new_ctx = *ctx;

	/*
	 * Copy the GC handle to a local and clear resume_state.ex_gchandle *before* calling
	 * mono_handle_exception_internal (). That call runs the managed catch/finally search,
	 * which can trigger a GC or a nested LLVM finally resume that installs its own
	 * ex_gchandle. Keeping the handle alive across the call (and freeing it only afterwards)
	 * ensures ex_obj stays rooted, and clearing the field first avoids accidentally freeing a
	 * newly-installed handle from a nested resume.
	 */
	MonoGCHandle ex_gchandle = jit_tls->resume_state.ex_gchandle;
	jit_tls->resume_state.ex_gchandle = NULL;

	MonoObject *ex_obj = ex_gchandle ? mono_gchandle_get_target_internal (ex_gchandle) : NULL;

	mono_handle_exception_internal (&new_ctx, ex_obj, TRUE, NULL);

	if (ex_gchandle)
		mono_gchandle_free_internal (ex_gchandle);

	mono_restore_context (&new_ctx);
}

typedef struct {
	MonoJitInfo *ji;
	MonoContext ctx;
	MonoJitExceptionInfo *ei;
} FindHandlerBlockData;

static gboolean
find_last_handler_block (StackFrameInfo *frame, MonoContext *ctx, gpointer data)
{
	gpointer ip;
	FindHandlerBlockData *pdata = (FindHandlerBlockData *)data;
	MonoJitInfo *ji = frame->ji;

	if (!ji)
		return FALSE;

	ip = MINI_FTNPTR_TO_ADDR (MONO_CONTEXT_GET_IP (ctx));

	for (guint32 i = 0; i < ji->num_clauses; ++i) {
		MonoJitExceptionInfo *ei = ji->clauses + i;
		if (ei->flags != MONO_EXCEPTION_CLAUSE_FINALLY)
			continue;
		/*If ip points to the first instruction it means the handler block didn't start
		 so we can leave its execution to the EH machinery*/
		if (MINI_FTNPTR_TO_ADDR (ei->handler_start) <= ip && ip < MINI_FTNPTR_TO_ADDR (ei->data.handler_end)) {
			pdata->ji = ji;
			pdata->ei = ei;
			pdata->ctx = *ctx;
			break;
		}
	}
	return FALSE;
}


static void
install_handler_block_guard (MonoJitInfo *ji, MonoContext *ctx)
{
	guint32 i;
	MonoJitExceptionInfo *clause = NULL;
	gpointer ip;
	guint8 *bp;

	ip = MINI_FTNPTR_TO_ADDR (MONO_CONTEXT_GET_IP (ctx));

	for (i = 0; i < ji->num_clauses; ++i) {
		clause = &ji->clauses [i];
		if (clause->flags != MONO_EXCEPTION_CLAUSE_FINALLY)
			continue;
		if (MINI_FTNPTR_TO_ADDR (clause->handler_start) <= ip && MINI_FTNPTR_TO_ADDR (clause->data.handler_end) > ip)
			break;
	}

	/*no matching finally - can't happen, we parallel the logic in find_last_handler_block. */
	g_assert (i < ji->num_clauses);

	/*Load the spvar*/
	bp = (guint8*)MONO_CONTEXT_GET_BP (ctx);
	*(bp + clause->exvar_offset) = 1;
}

/*
 * Finds the bottom handler block running and install a block guard if needed.
 */
static gboolean
mono_install_handler_block_guard (MonoThreadUnwindState *ctx)
{
	FindHandlerBlockData data = { 0 };
	MonoJitTlsData *jit_tls = (MonoJitTlsData *)ctx->unwind_data [MONO_UNWIND_DATA_JIT_TLS];

	/* Guard against a null MonoJitTlsData. This can happens if the thread receives the
	 * interrupt signal before the JIT has time to initialize its TLS data for the given thread.
	 */
	if (!jit_tls || jit_tls->handler_block)
		return FALSE;

	/* Do an async safe stack walk */
	mono_walk_stack_with_state (find_last_handler_block, ctx, MONO_UNWIND_SIGNAL_SAFE, &data);

	if (!data.ji)
		return FALSE;

	memcpy (&jit_tls->handler_block_context, &data.ctx, sizeof (MonoContext));

	install_handler_block_guard (data.ji, &data.ctx);

	jit_tls->handler_block = data.ei;

	return TRUE;
}

static void
mono_uninstall_current_handler_block_guard (void)
{
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	if (jit_tls)
		jit_tls->handler_block = NULL;
}


static gboolean
mono_current_thread_has_handle_block_guard (void)
{
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	return jit_tls && jit_tls->handler_block != NULL;
}

void
mono_set_cast_details (MonoClass *from, MonoClass *to)
{
	MonoJitTlsData *jit_tls = NULL;

	if (mini_debug_options.better_cast_details) {
		jit_tls = mono_tls_get_jit_tls ();
		jit_tls->class_cast_from = from;
		jit_tls->class_cast_to = to;
	}
}


/*returns false if the thread is not attached*/
gboolean
mono_thread_state_init_from_sigctx (MonoThreadUnwindState *ctx, void *sigctx)
{
	MonoThreadInfo *thread = mono_thread_info_current_unchecked ();
	if (!thread) {
		ctx->valid = FALSE;
		return FALSE;
	}

	if (sigctx) {
		mono_sigctx_to_monoctx (sigctx, &ctx->ctx);

		ctx->unwind_data [MONO_UNWIND_DATA_DOMAIN] = mono_domain_get ();
		ctx->unwind_data [MONO_UNWIND_DATA_LMF] = mono_get_lmf ();
		ctx->unwind_data [MONO_UNWIND_DATA_JIT_TLS] = thread->jit_data;
	}
	else {
		mono_thread_state_init (ctx);
	}

	if (!ctx->unwind_data [MONO_UNWIND_DATA_DOMAIN] || !ctx->unwind_data [MONO_UNWIND_DATA_LMF])
		return FALSE;

	ctx->valid = TRUE;
	return TRUE;
}

MONO_DISABLE_WARNING(4740) /* flow in or out of inline asm code suppresses global optimization, x86 only */
void
mono_thread_state_init (MonoThreadUnwindState *ctx)
{
	MonoThreadInfo *thread = mono_thread_info_current_unchecked ();

#if defined(MONO_CROSS_COMPILE)
	ctx->valid = FALSE; //A cross compiler doesn't need to suspend.
#elif defined(HOST_WASM)
   MONO_INIT_CONTEXT_FROM_FUNC (&(ctx->ctx), mono_thread_state_init);
#elif defined(HOST_WASI)
	// TODO: For WASI, we need to review how thread state is initialized
#elif MONO_ARCH_HAS_MONO_CONTEXT
	MONO_CONTEXT_GET_CURRENT (ctx->ctx);
#else
	g_error ("Use a null sigctx requires a working mono-context");
#endif

	ctx->unwind_data [MONO_UNWIND_DATA_DOMAIN] = mono_domain_get ();
	ctx->unwind_data [MONO_UNWIND_DATA_LMF] = mono_get_lmf ();
	ctx->unwind_data [MONO_UNWIND_DATA_JIT_TLS] = thread ? thread->jit_data : NULL;
	ctx->valid = TRUE;
}
MONO_RESTORE_WARNING

gboolean
mono_thread_state_init_from_monoctx (MonoThreadUnwindState *ctx, MonoContext *mctx)
{
	MonoThreadInfo *thread = mono_thread_info_current_unchecked ();
	if (!thread) {
		ctx->valid = FALSE;
		return FALSE;
	}

	ctx->ctx = *mctx;
	ctx->unwind_data [MONO_UNWIND_DATA_DOMAIN] = mono_domain_get ();
	ctx->unwind_data [MONO_UNWIND_DATA_LMF] = mono_get_lmf ();
	ctx->unwind_data [MONO_UNWIND_DATA_JIT_TLS] = thread->jit_data;
	ctx->valid = TRUE;
	return TRUE;
}

/*returns false if the thread is not attached*/
gboolean
mono_thread_state_init_from_current (MonoThreadUnwindState *ctx)
{
	MonoThreadInfo *thread = mono_thread_info_current_unchecked ();
	MONO_ARCH_CONTEXT_DEF

	mono_arch_flush_register_windows ();

	if (!thread || !thread->jit_data) {
		ctx->valid = FALSE;
		return FALSE;
	}
	MONO_INIT_CONTEXT_FROM_FUNC (&ctx->ctx, mono_thread_state_init_from_current);

	ctx->unwind_data [MONO_UNWIND_DATA_DOMAIN] = mono_domain_get ();
	ctx->unwind_data [MONO_UNWIND_DATA_LMF] = mono_get_lmf ();
	ctx->unwind_data [MONO_UNWIND_DATA_JIT_TLS] = thread->jit_data;
	ctx->valid = TRUE;
	return TRUE;
}

static void
mono_raise_exception_with_ctx (MonoException *exc, MonoContext *ctx)
{
	mono_handle_exception (ctx, (MonoObject *)exc);
	mono_restore_context (ctx);
}

/*FIXME Move all monoctx -> sigctx conversion to signal handlers once all archs support utils/mono-context */
void
mono_setup_async_callback (MonoContext *ctx, void (*async_cb)(void *fun), gpointer user_data)
{
#ifdef MONO_ARCH_HAVE_SETUP_ASYNC_CALLBACK
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	jit_tls->ex_ctx = *ctx;

	mono_arch_setup_async_callback (ctx, async_cb, user_data);
#else
	g_error ("This target doesn't support mono_arch_setup_async_callback");
#endif
}

/*
 * mono_restore_context:
 *
 *   Call the architecture specific restore context function.
 */
void
mono_restore_context (MonoContext *ctx)
{
	static void (*restore_context) (MonoContext *);

	if (!restore_context)
		restore_context = (void (*)(MonoContext *))mono_get_restore_context ();
	restore_context (ctx);
	g_assert_not_reached ();
}

/*
 * mono_jinfo_get_unwind_info:
 *
 *   Return the unwind info for JI.
 */
guint8*
mono_jinfo_get_unwind_info (MonoJitInfo *ji, guint32 *unwind_info_len)
{
	if (ji->has_unwind_info) {
		/* The address/length in the MonoJitInfo structure itself */
		MonoUnwindJitInfo *info = mono_jit_info_get_unwind_info (ji);
		*unwind_info_len = info->unw_info_len;
		return info->unw_info;
	} else if (ji->from_aot)
		return mono_aot_get_unwind_info (ji, unwind_info_len);
	else
		return mono_get_cached_unwind_info (ji->unwind_info, unwind_info_len);
}

int
mono_jinfo_get_epilog_size (MonoJitInfo *ji)
{
	MonoArchEHJitInfo *info;

	info = mono_jit_info_get_arch_eh_info (ji);
	g_assert (info);

	return info->epilog_size;
}

/*
 * mono_install_ftnptr_eh_callback:
 *
 *   Install a callback that should be called when there is a managed exception
 *   in a native-to-managed wrapper. This is mainly used by iOS to convert a
 *   managed exception to a native exception, to properly unwind the native
 *   stack; this native exception will then be converted back to a managed
 *   exception in their managed-to-native wrapper.
 */
void
mono_install_ftnptr_eh_callback (MonoFtnPtrEHCallback callback)
{
	ftnptr_eh_callback = callback;
}

/*
 * LLVM/Bitcode exception handling.
 */

static void
llvmonly_setup_exception (MonoObject *ex, gboolean rethrow)
{
	MONO_REQ_GC_UNSAFE_MODE;

	ERROR_DECL (error);
	MonoJitTlsData *jit_tls = mono_get_jit_tls ();
	MonoException *mono_ex;

	if (!mono_object_isinst_checked (ex, mono_defaults.exception_class, error)) {
		mono_error_assert_ok (error);
		mono_ex = mono_get_exception_runtime_wrapped_checked (ex, error);
		mono_error_assert_ok (error);
		jit_tls->thrown_non_exc = mono_gchandle_new_internal (ex, FALSE);
	}
	else
		mono_ex = (MonoException*)ex;

	if (jit_tls->thrown_exc)
		/* Already set in mini_llvmonly_throw_corlib_exception () */
		mono_gchandle_set_target (jit_tls->thrown_exc, (MonoObject*)mono_ex);
	else
		jit_tls->thrown_exc = mono_gchandle_new_internal ((MonoObject*)mono_ex, TRUE);

	if (!rethrow) {
#ifdef MONO_ARCH_HAVE_UNWIND_BACKTRACE
		GList *l, *ips = NULL;
		GList *trace;

		_Unwind_Backtrace (build_stack_trace, &ips);
		/* The list contains ip-gshared info pairs */
		trace = NULL;
		ips = g_list_reverse (ips);
		for (l = ips; l; l = l->next) {
			trace = g_list_append (trace, l->data);
			trace = g_list_append (trace, NULL);
			trace = g_list_append (trace, NULL);
		}
		MonoArray *ips_arr = mono_glist_to_array (trace, mono_defaults.int_class, error);
		mono_error_assert_ok (error);
		MONO_OBJECT_SETREF_INTERNAL (mono_ex, trace_ips, ips_arr);
		g_list_free (l);
		g_list_free (trace);
#endif
	}
}

void
mini_llvmonly_throw_exception (MonoObject *ex)
{
	g_assert (mono_llvm_only);

	/*
	 * There are native frames above us, possibly followed by
	 * interpreter frames. Handle the exception here to
	 * allow the finally clauses in the native frames to be ran.
	 * Then throw the c++ exception to unwind back to the interpreter.
	 */
	MonoContext ctx;
	memset (&ctx, 0, sizeof (MonoContext));
	MONO_CONTEXT_SET_SP (&ctx, &ctx);

	mono_handle_exception (&ctx, (MonoObject*)ex);

	llvmonly_setup_exception (ex, FALSE);

	/* Unwind back to either an AOTed frame or to the interpreter */
	mono_llvm_start_native_unwind ();
}

void
mini_llvmonly_rethrow_exception (MonoObject *ex)
{
	llvmonly_setup_exception (ex, TRUE);

	MonoContext ctx;
	MonoJitInfo *out_ji;
	memset (&ctx, 0, sizeof (MonoContext));

	mono_handle_exception_internal (&ctx, ex, FALSE, &out_ji);

	/* Unwind back to either an AOTed frame or to the interpreter */
	mono_llvm_start_native_unwind ();
}

void
mini_llvmonly_throw_corlib_exception (guint32 ex_token_index)
{
	guint32 ex_token = MONO_TOKEN_TYPE_DEF | ex_token_index;
	MonoJitTlsData *jit_tls = mono_get_jit_tls ();
	MonoException *ex;

	ex = mono_exception_from_token (m_class_get_image (mono_defaults.exception_class), ex_token);
	/*
	 * Retarget an existing handle instead of overwriting the field: a plain assignment leaks the
	 * previous exception's gchandle, and because it is PINNED the leaked object can never be moved
	 * out of the nursery, so each leak permanently raises the nursery's fragmentation floor. Every
	 * other writer of thrown_exc (including mini_llvmonly_throw_exception below) already does this.
	 */
	if (jit_tls->thrown_exc)
		mono_gchandle_set_target (jit_tls->thrown_exc, (MonoObject*)ex);
	else
		jit_tls->thrown_exc = mono_gchandle_new_internal ((MonoObject*)ex, TRUE);

	mini_llvmonly_throw_exception ((MonoObject*)ex);
}

static void
llvmonly_raise_exception (MonoException *e)
{
	mini_llvmonly_throw_exception ((MonoObject*)e);
}

static void
llvmonly_reraise_exception (MonoException *e)
{
	mini_llvmonly_rethrow_exception ((MonoObject*)e);
}

static G_GNUC_UNUSED void
print_lmf_chain (MonoLMF *lmf)
{
	MonoJitTlsData *jit_tls = mono_get_jit_tls ();

	while (lmf && lmf != jit_tls->first_lmf) {
		printf ("LMF: %p ", lmf);

		if (((gsize)lmf->previous_lmf) & 2) {
			MonoLMFExt *ext = (MonoLMFExt*)lmf;

			switch (ext->kind) {
			case MONO_LMFEXT_DEBUGGER_INVOKE:
				printf ("dbg invoke");
				break;
			case MONO_LMFEXT_INTERP_EXIT:
			case MONO_LMFEXT_INTERP_EXIT_WITH_CTX:
				printf ("interp exit");
				break;
			case MONO_LMFEXT_JIT_ENTRY:
				printf ("jit entry");
				break;
			case MONO_LMFEXT_IL_STATE:
				printf ("il state ['%s']", mono_method_get_full_name (ext->il_state->method));
				break;
			default:
				g_assert_not_reached ();
				break;
			}
			printf ("\n");

			lmf = (MonoLMF *)(((gsize)lmf->previous_lmf) & ~3);
		}
	}
}

/*
 * mini_llvmonly_resume_exception_il_state:
 *
 *   Called from AOTed code to execute catch clauses.
 */
void
mini_llvmonly_resume_exception_il_state (MonoLMF *lmf, gpointer info)
{
	MonoMethodILState *il_state = (MonoMethodILState *)info;
	MonoJitTlsData *jit_tls = mono_get_jit_tls ();

#ifdef HOST_WASM
	//mono_wasm_print_stack_trace ();
#endif

	//print_lmf_chain (lmf);

	if (jit_tls->resume_state.il_state != il_state) {
		/* Call from an AOT method which doesn't catch this exception, continue unwinding */
		mono_llvm_start_native_unwind ();
		return;
	}
	jit_tls->resume_state.il_state = NULL;

	MonoObject *ex_obj = mono_gchandle_get_target_internal (jit_tls->resume_state.ex_gchandle);
	mono_gchandle_free_internal (jit_tls->resume_state.ex_gchandle);
	jit_tls->resume_state.ex_gchandle = NULL;

	/* Pop the LMF frame so the caller doesn't have to do it */
	mono_set_lmf ((MonoLMF *)(((gsize)lmf->previous_lmf) & ~3));

	int clause_index = jit_tls->resume_state.clause_index;
	gboolean r = mini_get_interp_callbacks ()->run_clause_with_il_state (il_state, clause_index, ex_obj, NULL);
	if (r) {
		/* Another exception thrown, continue unwinding */
		mono_llvm_start_native_unwind ();
		return;
	}
}

/*
 * mini_llvmonly_load_exception:
 *
 *   Return the currently thrown exception.
 */
MonoObject *
mini_llvmonly_load_exception (void)
{
	HANDLE_FUNCTION_ENTER ();
	ERROR_DECL (error);

	MonoJitTlsData *jit_tls = mono_get_jit_tls ();
	MonoException *mono_ex = (MonoException*)mono_gchandle_get_target_internal (jit_tls->thrown_exc);

	MONO_HANDLE_PIN (mono_ex);

	MonoArray *ta = mono_ex->trace_ips;

	if (ta) {
		gpointer ip = MONO_RETURN_ADDRESS ();
		gsize upper = mono_array_length_internal (ta), keep = upper;

		/* MONO_RETURN_ADDRESS () is NULL on wasm: comparing it would cut the trace at the first entry whose ip
		 * word is 0, a position that means nothing here (R516) */
		for (gsize i = 0; ip && i < upper; i += TRACE_IP_ENTRY_SIZE) {
			if (ip == mono_array_get_internal (ta, gpointer, i)) {
				keep = i + TRACE_IP_ENTRY_SIZE;
				break;
			}
		}

		// FIXME: Does this work correctly for rethrows?
		// We may be discarding useful information
		// when this gets GC'ed
		/* This runs in every frame with a handler that the exception passes: copy only what is cut short */
		if (keep < upper) {
			MonoArray *ips_arr = mono_array_new_checked (mono_defaults.int_class, keep, error);
			mono_error_assert_ok (error);
			ta = mono_ex->trace_ips;   /* the allocation can have moved it */
			for (gsize i = 0; i < keep; ++i)
				mono_array_set_internal (ips_arr, gpointer, i, mono_array_get_internal (ta, gpointer, i));
			MONO_OBJECT_SETREF_INTERNAL (mono_ex, trace_ips, ips_arr);
		}

		// FIXME:
		//MONO_OBJECT_SETREF_INTERNAL (mono_ex, stack_trace, ves_icall_System_Exception_get_trace (mono_ex));
	} else {
		MONO_OBJECT_SETREF_INTERNAL (mono_ex, trace_ips, mono_array_new_checked (mono_defaults.int_class, 0, error));
		mono_error_assert_ok (error);
		MONO_OBJECT_SETREF_INTERNAL (mono_ex, stack_trace, mono_array_new_checked (mono_defaults.stack_frame_class, 0, error));
		mono_error_assert_ok (error);
	}

	HANDLE_FUNCTION_RETURN_VAL (&mono_ex->object);
}

/*
 * mini_llvmonly_clear_exception:
 *
 *   Mark the currently thrown exception as handled.
 */
void
mini_llvmonly_clear_exception (void)
{
	MonoJitTlsData *jit_tls = mono_get_jit_tls ();

	mono_gchandle_free_internal (jit_tls->thrown_exc);
	jit_tls->thrown_exc = 0;
	if (jit_tls->thrown_non_exc)
		mono_gchandle_free_internal (jit_tls->thrown_non_exc);
	jit_tls->thrown_non_exc = 0;

	mono_memory_barrier ();
}

#if defined(ENABLE_LLVM) && defined(HAVE_UNWIND_H)
G_EXTERN_C _Unwind_Reason_Code mono_debug_personality (int a, _Unwind_Action b,
	uint64_t c, struct _Unwind_Exception *d, struct _Unwind_Context *e)
{
	g_assert_not_reached ();
}
#else
G_EXTERN_C void mono_debug_personality (void);

void
mono_debug_personality (void)
{
	g_assert_not_reached ();
}
#endif

/*
 * mono_llvm_catch_exception:
 *
 *   Call CB(ARG), catching native exceptions.
 * Set OUT_THROW to true if a native exceptions was thrown.
 */
void
mono_llvm_catch_exception (MonoLLVMInvokeCallback cb, gpointer arg, gboolean *out_thrown)
{
	*out_thrown = FALSE;

	if (mono_opt_llvm_emulate_unwind) {
#ifndef DISABLE_THREADS
		// FIXME: The flag needs to be thread local
		g_assert_not_reached ();
#endif
		// FIXME:
		//g_assert (!mono_llvmonly_do_unwind_flag);
		mono_llvmonly_do_unwind_flag = FALSE;
		cb (arg);
		if (mono_llvmonly_do_unwind_flag) {
			mono_llvmonly_do_unwind_flag = FALSE;
			*out_thrown = TRUE;
		}
	} else {
		mono_llvm_cpp_catch_exception (cb, arg, out_thrown);
	}
}

/*
 * mono_llvm_start_native_unwind:
 *
 *   Start native unwinding.
 * This will either throw a c++ exception or set a flag.
 * If this returns, the caller should manually unwind by
 * returning to its caller.
 */
void
mono_llvm_start_native_unwind (void)
{
	if (mono_opt_llvm_emulate_unwind) {
		g_assert (!mono_llvmonly_do_unwind_flag);
		mono_llvmonly_do_unwind_flag = TRUE;
	} else {
		mono_llvm_cpp_throw_exception ();
	}
}

/*
 * mono_llvm_stop_native_unwind:
 *
 *   Stop native unwinding.
 */
void
mono_llvm_stop_native_unwind (void)
{
	if (mono_opt_llvm_emulate_unwind) {
		g_assert (mono_llvmonly_do_unwind_flag);
		mono_llvmonly_do_unwind_flag = FALSE;
	}
}
