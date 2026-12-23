/**
 * \file
 * Convert CIL to the JIT internal representation
 *
 * Author:
 *   Paolo Molaro (lupus@ximian.com)
 *   Dietmar Maurer (dietmar@ximian.com)
 *
 * (C) 2002 Ximian, Inc.
 * Copyright 2003-2010 Novell, Inc (http://www.novell.com)
 * Copyright 2011 Xamarin, Inc (http://www.xamarin.com)
 * Licensed under the MIT license. See LICENSE file in the project root for full license information.
 */

#include <config.h>
#include <glib.h>
#include <mono/utils/mono-compiler.h>
#include "mini.h"
#include <mono/metadata/body-override.h>

#ifndef DISABLE_JIT

#include <signal.h>

#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif

#include <math.h>
#include <string.h>
#include <ctype.h>

#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif

#ifdef HAVE_ALLOCA_H
#include <alloca.h>
#endif

#include <mono/utils/memcheck.h>
#include <mono/metadata/abi-details.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/assembly-internals.h>
#include <mono/metadata/attrdefs.h>
#include <mono/metadata/loader.h>
#include <mono/metadata/tabledefs.h>
#include <mono/metadata/class.h>
#include <mono/metadata/class-abi-details.h>
#include <mono/metadata/object.h>
#include <mono/metadata/exception.h>
#include <mono/metadata/exception-internals.h>
#include <mono/metadata/opcodes.h>
#include <mono/metadata/mono-endian.h>
#include <mono/metadata/tokentype.h>
#include <mono/metadata/tabledefs.h>
#include <mono/metadata/marshal.h>
#include <mono/metadata/debug-helpers.h>
#include <mono/metadata/debug-internals.h>
#include <mono/metadata/gc-internals.h>
#include <mono/metadata/threads-types.h>
#include <mono/metadata/profiler-private.h>
#include <mono/metadata/profiler.h>
#include <mono/metadata/monitor.h>
#include <mono/utils/mono-memory-model.h>
#include <mono/utils/mono-error-internals.h>
#include <mono/metadata/mono-basic-block.h>
#include <mono/metadata/reflection-internals.h>
#include <mono/utils/mono-threads-coop.h>
#include <mono/utils/mono-logger-internals.h>
#include <mono/metadata/verify-internals.h>
#include <mono/metadata/icall-decl.h>
#include "mono/metadata/icall-signatures.h"

#include "trace.h"

#include "ir-emit.h"

#include "jit-icalls.h"
#include <mono/jit/jit.h>
#include "seq-points.h"
#include "aot-compiler.h"
#include "mini-llvm.h"
#include "mini-runtime.h"
#include "llvmonly-runtime.h"
#include "mono/utils/mono-tls-inline.h"
#ifdef HOST_BROWSER
#include "mini-wasm.h"
/* Guarded devirtualized inlining. Declared here rather than in a header because this is the only
 * consumer outside the wasm emitter, and mono_wasm_jit_prof_predict deliberately takes the caller's
 * InterpMethod as an opaque gpointer so mini/ files need not see interp-internals.h. */
extern int mono_wasm_jit_guarded_inline;
extern int mono_wasm_jit_guarded_inline_size;
extern int mono_wasm_jit_inline_leaf;
extern int mono_wasm_jit_stats;
extern void mono_wasm_jit_count (int idx);
extern gboolean mono_wasm_jit_prof_predict (gpointer caller, MonoMethod *base, MonoVTable **out_vt,
	MonoMethod **out_target, guint32 *out_samples, int *out_why);
gpointer mono_wasm_jit_prof_ancestor (MonoCompile *cfg, MonoMethod *base);   /* R407, defined below */
/* Stats-gated, so a timing run pays two loads and a predictable branch per virtual site and nothing
 * else. Every bump sits where the ACTION happens, never where it is decided -- R215 spent a round on
 * DelegateDevirtArm reading 750 with FastDelegateDevirt at 0 because the two lived in different
 * branches. GI_ADMITTED == GI_EMITTED + GI_REFUSED_LATE is the identity to assert. */
#define wj_gi_count(C) do { if (G_UNLIKELY (mono_wasm_jit_stats)) mono_wasm_jit_count (C); } while (0)

/* --- MONO_WASM_JIT_RECV_CLASS (knob comment in mini-wasm.c): the class a virtual call's receiver is known to be an
 * instance of. The knowledge is per frame and per ARGUMENT (cfg->wasm_arg_class, parallel to cfg->args), and holds only
 * for a frame whose IL never writes an argument, so a load of the argument anywhere in the frame reads the value the
 * frame was entered with. Nothing here trusts MonoInst.klass: a stack merge types its temporary from the first branch. */
extern int mono_wasm_jit_recv_class;
extern int mono_wasm_jit_cha_novt, mono_wasm_jit_cha_trust, mono_wasm_jit_cha_miss_mid, mono_wasm_jit_cha_fb_nogc, mono_wasm_jit_cha_depchk, mono_wasm_jit_cha_retired;
extern int mono_wasm_jit_cha_deopt;
extern int mono_wasm_jit_cha_census;   /* MONO_WASM_JIT_CHA_CENSUS (an instrument, mini-wasm.c) */
extern gint32 *mono_class_cha_word (MonoMethod *m);   /* class-init.h: a method's own CHA word */
extern gint32 mono_wasm_jit_cha_never_word, mono_wasm_jit_cha_trap_n [2];   /* mini-wasm.c: MONO_WASM_JIT_CHA_TRUST=5 */
extern int mono_wasm_jit_idhash;   /* MONO_WASM_JIT_IDHASH (knob comment in mini-wasm.c) */
extern gboolean mono_wasm_jit_recv_compatible (MonoClass *k, MonoMethod *target);

/* TRUE if the IL can write an argument or take its address (starg, ldarga), or leaves by tail. / jmp (which store the
 * outgoing arguments into the argument variables). Pure IL decoding, as wj_il_is_call_free below; undecodable IL
 * answers TRUE. */
static gboolean
wj_il_writes_args (const unsigned char *code, guint32 size)
{
	const unsigned char *ip = code, *end = code + size;
	while (ip < end) {
		MonoOpcodeEnum op;
		const unsigned char *p = ip;
		int n = mono_opcode_value_and_size (&p, end, &op);
		if (n <= 0)
			return TRUE;
		switch (op) {
		case MONO_CEE_STARG: case MONO_CEE_STARG_S: case MONO_CEE_LDARGA: case MONO_CEE_LDARGA_S:
		case MONO_CEE_TAIL_: case MONO_CEE_JMP:
			return TRUE;
		default:
			break;
		}
		ip += n;
	}
	return FALSE;
}

/* A class a site can resolve against: a plain class whose vtable is built (so its interface offsets are too). */
static gboolean
wj_recv_class_ok (MonoClass *k)
{
	return k && !mono_class_is_interface (k) && !mono_class_is_ginst (k) && !mono_class_is_gtd (k) &&
		!m_class_is_valuetype (k) && !m_class_get_rank (k) && m_class_get_vtable (k) && m_class_get_supertypes (k) &&
		m_class_get_idepth (k) > 0;
}

/* The class the value `ins` is known to be an instance of, or NULL. `ins` must be a plain load of one of the current
 * frame's argument variables (NEW_ARGLOAD: OP_MOVE from the variable's vreg) that the frame carries a class for. */
static MonoClass *
wj_recv_arg_class (MonoCompile *cfg, MonoInst *ins)
{
	if (!cfg->wasm_arg_class || !cfg->args || !ins || ins->opcode != OP_MOVE)
		return NULL;
	for (int k = 0; k < cfg->wasm_arg_class_n; ++k)
		if (cfg->wasm_arg_class [k] && cfg->args [k] && ins->sreg1 == cfg->args [k]->dreg)
			return cfg->wasm_arg_class [k];
	return NULL;
}

/* The method class `k` holds for a virtual call of `base`, and the slot of k's vtable it sits in. A class-virtual base
 * keeps its own slot; an interface base's is k's offset for the interface plus the method's index in it, an offset every
 * subclass of k shares (class-setup-vtable.c: "Force the sharing of interface offsets between parent and subtypes").
 * So for a receiver that IS a k, `receiver->vtable->klass->vtable [slot] == the method returned` says exactly that this
 * receiver dispatches the call there. NULL when there is nothing to predict: k does not have the base, the slot holds an
 * abstract, generic or wrapper method, or the target's signature was never resolved (resolving one here could load a
 * class from inside a compile). Reads only what a built vtable holds. */
static MonoMethod *
wj_recv_static_target (MonoClass *k, MonoMethod *base, int *out_slot)
{
	MonoMethod *m;
	int slot;
	if (!wj_recv_class_ok (k) || !base || !base->klass || base->is_inflated || base->is_generic || base->slot < 0)
		return NULL;
	if (mono_class_is_interface (base->klass)) {
		int io;
		if (mono_class_is_ginst (base->klass) || mono_class_is_gtd (base->klass))
			return NULL;
		io = mono_class_interface_offset (k, base->klass);
		if (io < 0)
			return NULL;
		slot = io + base->slot;
	} else {
		if (!m_class_get_supertypes (base->klass) || m_class_get_idepth (base->klass) <= 0 || !mono_class_has_parent_fast (k, base->klass))
			return NULL;
		slot = base->slot;
	}
	if (slot < 0 || slot >= m_class_get_vtable_size (k))
		return NULL;
	m = m_class_get_vtable (k) [slot];
	if (!m || !m->klass || !m->signature || m->is_inflated || m->is_generic || m->wrapper_type != MONO_WRAPPER_NONE ||
	    (m->flags & (METHOD_ATTRIBUTE_ABSTRACT | METHOD_ATTRIBUTE_PINVOKE_IMPL)) ||
	    (m->iflags & (METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL | METHOD_IMPL_ATTRIBUTE_RUNTIME)) ||
	    mono_class_is_interface (m->klass) || m_class_is_valuetype (m->klass))
		return NULL;
	*out_slot = slot;
	return m;
}

/* MONO_WASM_JIT_CHA_CENSUS & 2 (fields' comment in mini.h): a vreg's fact, and setting one (the array grows on demand) */
static inline int
wj_vfact_get (MonoCompile *cfg, int vreg)
{
	return (cfg->wasm_vfact && vreg >= 0 && vreg < cfg->wasm_vfact_n) ? cfg->wasm_vfact [vreg] : 0;
}

static void
wj_vfact_set (MonoCompile *cfg, int vreg, int f)
{
	if (vreg < 0)
		return;
	if (vreg >= cfg->wasm_vfact_n) {
		int n = MAX (vreg + 1, MAX (256, cfg->wasm_vfact_n * 2));
		guint8 *a = (guint8 *) mono_mempool_alloc0 (cfg->mempool, n);
		if (cfg->wasm_vfact)
			memcpy (a, cfg->wasm_vfact, cfg->wasm_vfact_n);
		cfg->wasm_vfact = a;
		cfg->wasm_vfact_n = n;
	}
	cfg->wasm_vfact [vreg] = (guint8) f;
}

/* ... the root frame: every argument is the value the activation was entered with, if the IL writes none */
static void
wj_stable_root_args (MonoCompile *cfg, MonoMethod *method, MonoMethodSignature *sig, MonoMethodHeader *header)
{
	int n;
	cfg->wasm_arg_stable = NULL;
	cfg->wasm_arg_stable_n = 0;
	cfg->wasm_vfact = NULL;
	cfg->wasm_vfact_n = 0;
	if (!(mono_wasm_jit_cha_census & 2) || !COMPILE_WASM (cfg) || !sig || method->wrapper_type != MONO_WRAPPER_NONE || !header ||
	    wj_il_writes_args (header->code, header->code_size))
		return;
	n = (int) sig->param_count + (sig->hasthis ? 1 : 0);
	if (n <= 0)
		return;
	cfg->wasm_arg_stable = (guint8 *) mono_mempool_alloc (cfg->mempool, n);
	memset (cfg->wasm_arg_stable, 1, n);
	cfg->wasm_arg_stable_n = n;
}

/* ... an inlinee's frame: argument i has the fact of the caller's value sp [i], if the inlinee's IL writes no argument */
static guint8 *
wj_stable_inline_args (MonoCompile *cfg, MonoMethodSignature *fsig, MonoInst **sp, MonoMethodHeader *cheader, int *out_n)
{
	int n = fsig ? (int) fsig->param_count + (fsig->hasthis ? 1 : 0) : 0, found = 0;
	guint8 *res;
	*out_n = 0;
	if (!cfg->wasm_vfact || n <= 0 || !sp || !cheader || wj_il_writes_args (cheader->code, cheader->code_size))
		return NULL;
	res = (guint8 *) mono_mempool_alloc0 (cfg->mempool, n);
	for (int i = 0; i < n; ++i)
		if (sp [i] && (res [i] = (guint8) wj_vfact_get (cfg, sp [i]->dreg)))
			found++;
	if (!found)
		return NULL;
	*out_n = n;
	return res;
}

/* The root frame (tier 2): `this` of an instance method of a plain class is an instance of that class. */
static void
wj_recv_root_args (MonoCompile *cfg, MonoMethod *method, MonoMethodSignature *sig, MonoMethodHeader *header)
{
	cfg->wasm_arg_class = NULL;
	cfg->wasm_arg_class_n = 0;
	if (!mono_wasm_jit_recv_class || !COMPILE_WASM (cfg) || cfg->wasm_jit_tier < 2 || cfg->gshared || !sig || !sig->hasthis ||
	    method->wrapper_type != MONO_WRAPPER_NONE || !wj_recv_class_ok (method->klass) || !header ||
	    wj_il_writes_args (header->code, header->code_size))
		return;
	cfg->wasm_arg_class_n = sig->param_count + 1;
	cfg->wasm_arg_class = (MonoClass **) mono_mempool_alloc0 (cfg->mempool, sizeof (MonoClass *) * cfg->wasm_arg_class_n);
	cfg->wasm_arg_class [0] = method->klass;
}

/* An inlinee's frame, computed in the CALLER's frame from the call's arguments `sp`. Its `this` is an instance of the
 * inlinee's class -- what a guarded inline's guard established (a receiver vtable, a method identity or a CHA word each
 * imply it) or what a non-virtual call's own typing does -- narrowed to the caller's class for the value when that is
 * the more specific; any other argument keeps what the caller knows of the value passed. NULL (*out_n 0) when nothing
 * is known or the inlinee's IL writes its arguments. */
static MonoClass **
wj_recv_inline_args (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodSignature *fsig, MonoInst **sp, MonoMethodHeader *cheader, int *out_n)
{
	int n = fsig ? (int) fsig->param_count + (fsig->hasthis ? 1 : 0) : 0, found = 0;
	MonoClass **res;
	*out_n = 0;
	if (!mono_wasm_jit_recv_class || !COMPILE_WASM (cfg) || cfg->wasm_jit_tier < 2 || cfg->gshared || n <= 0 || !sp || !cheader ||
	    cmethod->wrapper_type != MONO_WRAPPER_NONE || wj_il_writes_args (cheader->code, cheader->code_size))
		return NULL;
	res = (MonoClass **) mono_mempool_alloc0 (cfg->mempool, sizeof (MonoClass *) * n);
	for (int i = 0; i < n; ++i) {
		MonoClass *k = wj_recv_arg_class (cfg, sp [i]);
		if (i == 0 && fsig->hasthis) {
			MonoClass *tk = wj_recv_class_ok (cmethod->klass) ? cmethod->klass : NULL;
			if (!k || (tk && !mono_class_has_parent_fast (k, tk)))
				k = tk;
		}
		if (k && wj_recv_class_ok (k)) {
			res [i] = k;
			found++;
		}
	}
	if (!found)
		return NULL;
	wj_gi_count (WJC_RECV_FRAMES);
	*out_n = n;
	return res;
}

/* R310: WHY the profile refused a GI site, and whether the answer existed somewhere the key did not look.
 * Called only for a `prof` refusal and only under stats. `why` is mono_wasm_jit_prof_predict's out_why:
 * 1 no_rec, 2 cold, 3 poly, 4 poly >= 90%, 5 torn (the WJ_PRED_* codes, interp.c). `method` is the method
 * whose IL is being translated -- an INLINED callee when it differs from cfg->method, and the interpreter
 * recorded that callee's calls under its own InterpMethod, which cfg->wasm_jit_caller_imethod is not. The
 * peek is safe here: `method` is live (it is being compiled), and peek never creates an InterpMethod. */
static void
wj_gi_prof_census (MonoCompile *cfg, MonoMethod *method, MonoMethod *cmethod, int why)
{
	extern gboolean mono_wasm_jit_prof_same_target (gpointer caller, MonoMethod *base);
	extern gboolean mono_wasm_jit_prof_full (gpointer caller);
	extern gpointer mono_interp_peek_imethod (MonoMethod *method);
	switch (why) {
	case 1:
		mono_wasm_jit_count (WJC_GI_PROF_NOREC);
		if (mono_wasm_jit_prof_full (cfg->wasm_jit_caller_imethod))
			mono_wasm_jit_count (WJC_GI_PROF_NOREC_FULL);
		break;
	case 2:
		mono_wasm_jit_count (WJC_GI_PROF_COLD);
		break;
	case 3: case 4:
		mono_wasm_jit_count (WJC_GI_PROF_POLY);
		if (mono_wasm_jit_prof_same_target (cfg->wasm_jit_caller_imethod, cmethod))
			mono_wasm_jit_count (WJC_GI_PROF_POLY_SAMETGT);
		break;
	default:
		break;
	}
	if (method && method != cfg->method) {
		gpointer im = mono_interp_peek_imethod (method);
		MonoVTable *vt = NULL;
		MonoMethod *t = NULL;
		guint32 n = 0;
		int w = 0;
		mono_wasm_jit_count (WJC_GI_PROF_INL);
		if (!im)
			mono_wasm_jit_count (WJC_GI_PROF_INL_NOIM);
		else if (mono_wasm_jit_prof_predict (im, cmethod, &vt, &t, &n, &w))
			mono_wasm_jit_count (WJC_GI_PROF_INL_REC);
	}
}

/* R311: the GI gate's prediction, with the two fallbacks R310 sized. First the caller's own record, exactly as
 * before. Then, for a class-virtual site (mid_slot >= 0) the vtable-keyed predictor refused as POLY, the
 * METHOD: every recorded receiver resolving to one method is a site a method-identity guard takes whole.
 * Then, for a site that came from an inlined callee, the callee's own record -- where the interpreter put
 * it. *why keeps the CALLER's refusal reason, so wj_gi_prof_census still describes what the first key saw.
 * The peek never creates an InterpMethod, and `method` is live because it is being compiled. */
/* R316k: the inlinee-record verdict of the last wj_gi_predict: -1 = the site is the root's own, 0 = inlinee site but the
 * inlinee has no InterpMethod, else 10 + the inlinee record's WJ_PRED_* (11 no record, 12 cold, 13/14 poly, 15 torn). */
static __thread int wj_gi_last_inl;
/* R407: 0, or 20 + the WJ_PRED_* verdict of the enclosing inlinee's record the last wj_gi_predict fell back to. */
static __thread int wj_gi_last_anc;
/* R411: the call profile the last wj_gi_predict's prediction came from (NULL: static / CHA, no profile behind it). */
static __thread gpointer wj_gi_pred_im;
/* W3 census: costs of the last inline_method (< 0 = the inlinee's IR aborted, else it exceeded the cost cap). */
static __thread int wj_inline_last_costs;
/* R329: TRUE iff the last wj_gi_predict answered from the static fallback (so the emission can count the ACTION). */
static __thread gboolean wj_gi_static;

/* MONO_WASM_JIT_GI_SHARE (knob comment in mini-wasm.c): the share bar on record `rec`, tier 2 only, for a verdict the
 * margin predictor refused as cold or polymorphic. Ranked by target behind a method-identity guard (mid). Counted where
 * it decides: WJC_GI_SHARE_PRED, and _REFUSED for a warm record under the bar. */
static gboolean
wj_gi_share (MonoCompile *cfg, gpointer rec, MonoMethod *cmethod, gboolean mid, int why,
             MonoVTable **vt, MonoMethod **target, guint32 *samples)
{
	extern int mono_wasm_jit_gi_share, mono_wasm_jit_gi_min_n;
	extern gboolean mono_wasm_jit_prof_predict_share (gpointer caller, MonoMethod *base, gboolean by_target, int min_n,
		int lb_pct, MonoVTable **out_vt, MonoMethod **out_target, guint32 *out_samples, int *out_verdict);
	int verdict = 0;
	if (mono_wasm_jit_gi_share <= 0 || cfg->wasm_jit_tier < 2 || !rec || (why != 2 && why != 3 && why != 4))
		return FALSE;
	if (mono_wasm_jit_prof_predict_share (rec, cmethod, mid, mono_wasm_jit_gi_min_n, mono_wasm_jit_gi_share,
	                                      vt, target, samples, &verdict)) {
		mono_wasm_jit_count (WJC_GI_SHARE_PRED);
		return TRUE;
	}
	if (verdict == 3)
		mono_wasm_jit_count (WJC_GI_SHARE_REFUSED);
	return FALSE;
}

static gboolean
wj_gi_predict (MonoCompile *cfg, MonoMethod *method, MonoMethod *cmethod, int mid_slot,
               MonoVTable **vt, MonoMethod **target, guint32 *samples, int *why)
{
	extern int mono_wasm_jit_pred_mid, mono_wasm_jit_prof_inlinee;
	extern gboolean mono_wasm_jit_prof_predict_method (gpointer caller, MonoMethod *base,
		MonoVTable **out_vt, MonoMethod **out_target, guint32 *out_samples);
	extern gpointer mono_interp_peek_imethod (MonoMethod *method);
	gboolean mid = mono_wasm_jit_pred_mid && mid_slot >= 0;
	int why2 = 0;

	wj_gi_last_inl = (method && method != cfg->method) ? 0 : -1;
	wj_gi_last_anc = 0;
	wj_gi_pred_im = NULL;
	wj_gi_static = FALSE;
	if (mono_wasm_jit_prof_predict (cfg->wasm_jit_caller_imethod, cmethod, vt, target, samples, why)) {
		wj_gi_pred_im = cfg->wasm_jit_caller_imethod;
		return TRUE;
	}
	if (mid && (*why == 3 || *why == 4) &&
	    mono_wasm_jit_prof_predict_method (cfg->wasm_jit_caller_imethod, cmethod, vt, target, samples)) {
		wj_gi_count (WJC_MID_PRED_GI);
		wj_gi_pred_im = cfg->wasm_jit_caller_imethod;
		return TRUE;
	}
	gpointer inl_im = NULL;
	if (mono_wasm_jit_prof_inlinee && method && method != cfg->method) {
		gpointer im = inl_im = mono_interp_peek_imethod (method);
		if (im && (mono_wasm_jit_prof_predict (im, cmethod, vt, target, samples, &why2) ||
		           (mid && (why2 == 3 || why2 == 4) &&
		            mono_wasm_jit_prof_predict_method (im, cmethod, vt, target, samples)))) {
			wj_gi_count (WJC_MID_PRED_INL);
			wj_gi_pred_im = im;
			return TRUE;
		}
		if (im)
			wj_gi_last_inl = 10 + why2;
	}
	/* MONO_WASM_JIT_GI_SHARE: where both records' own predictors refused -- the root's record, then the inlinee's */
	if (wj_gi_share (cfg, cfg->wasm_jit_caller_imethod, cmethod, mid, *why, vt, target, samples)) {
		wj_gi_pred_im = cfg->wasm_jit_caller_imethod;
		return TRUE;
	}
	if (inl_im && wj_gi_last_inl >= 10 && wj_gi_share (cfg, inl_im, cmethod, mid, why2, vt, target, samples)) {
		wj_gi_pred_im = inl_im;
		return TRUE;
	}
	/* R405: a COLD verdict whose record saw ONE receiver predicts it (interp.c mono_wasm_jit_prof_predict_cold) -- the
	 * root's record, then the inlinee's. Before the static prediction below, which names the BASE: the recorded target is
	 * what the site actually dispatched to. Tier 2 only. */
	{
		extern int mono_wasm_jit_t2_cold_pred;
		extern gboolean mono_wasm_jit_prof_predict_cold (gpointer caller, MonoMethod *base,
			MonoVTable **out_vt, MonoMethod **out_target, guint32 *out_samples);
		if ((mono_wasm_jit_t2_cold_pred & 1) && cfg->wasm_jit_tier >= 2) {
			if (*why == 2 && mono_wasm_jit_prof_predict_cold (cfg->wasm_jit_caller_imethod, cmethod, vt, target, samples)) {
				wj_gi_count (WJC_T2_COLD_PRED_GI);
				wj_gi_pred_im = cfg->wasm_jit_caller_imethod;
				return TRUE;
			}
			if (wj_gi_last_inl == 12 && inl_im && mono_wasm_jit_prof_predict_cold (inl_im, cmethod, vt, target, samples)) {
				wj_gi_count (WJC_T2_COLD_PRED_GI);
				wj_gi_count (WJC_T2_COLD_PRED_GI_INL);
				wj_gi_pred_im = inl_im;
				return TRUE;
			}
		}
	}
	/* R411: a POLYMORPHIC verdict (the root's record, or the inlinee's) predicts its top arm when bimorphic GI is on; the
	 * fallback then gets the second arm (the GI emission). Ranked by method under a method-identity guard, else by
	 * receiver vtable. Tier 2 only, and only above the knob's share. */
	{
		extern int mono_wasm_jit_t2_gi_bimorphic;
		extern gboolean mono_wasm_jit_prof_predict_second (gpointer caller, MonoMethod *base, MonoMethod *skip_target,
			MonoVTable *skip_vt, gboolean by_target, MonoVTable **out_vt, MonoMethod **out_target, guint32 *out_pct);
		guint32 pct = 0;
		if (mono_wasm_jit_t2_gi_bimorphic > 0 && cfg->wasm_jit_tier >= 2 && !cfg->wasm_no_gi2) {
			gpointer rec = (*why == 3 || *why == 4) ? cfg->wasm_jit_caller_imethod
				: (wj_gi_last_inl == 13 || wj_gi_last_inl == 14) ? inl_im : NULL;
			if (rec && mono_wasm_jit_prof_predict_second (rec, cmethod, NULL, NULL, mid, vt, target, &pct) &&
			    pct >= (guint32) mono_wasm_jit_t2_gi_bimorphic) {
				wj_gi_count (WJC_T2_GI2_POLY_ARM1);
				cfg->wasm_gi2_n++;
				wj_gi_pred_im = rec;
				*samples = pct;
				return TRUE;
			}
		}
	}
	/* R407: nothing in the root's record or the inlinee's -- an enclosing inlinee's (mono_wasm_jit_prof_ancestor). */
	{
		extern int mono_wasm_jit_prof_ancestors, mono_wasm_jit_t2_cold_pred;
		extern gboolean mono_wasm_jit_prof_predict_cold (gpointer caller, MonoMethod *base,
			MonoVTable **out_vt, MonoMethod **out_target, guint32 *out_samples);
		if ((mono_wasm_jit_prof_ancestors & 1) && cfg->wasm_jit_tier >= 2 && *why == 1 &&
		    (wj_gi_last_inl < 0 || wj_gi_last_inl == 0 || wj_gi_last_inl == 11)) {
			gpointer anc = mono_wasm_jit_prof_ancestor (cfg, cmethod);
			int why3 = 0;
			if (anc) {
				wj_gi_count (WJC_PROF_ANC_FOUND);
				if (mono_wasm_jit_prof_predict (anc, cmethod, vt, target, samples, &why3) ||
				    (mid && (why3 == 3 || why3 == 4) && mono_wasm_jit_prof_predict_method (anc, cmethod, vt, target, samples)) ||
				    ((mono_wasm_jit_t2_cold_pred & 1) && why3 == 2 &&
				     mono_wasm_jit_prof_predict_cold (anc, cmethod, vt, target, samples))) {
					wj_gi_count (WJC_PROF_ANC_GI);
					wj_gi_pred_im = anc;
					return TRUE;
				}
				wj_gi_last_anc = 20 + why3;   /* census: the ancestor's verdict */
			}
		}
	}
	/* R329: nothing observed at all (the caller's record, and an inlinee's, say NO RECORD) -- predict the method the
	 * callvirt names. Only behind a method-identity guard (mid): any receiver that inherits it takes the inlined body,
	 * an override falls back, whatever loads later. Never for a cold or polymorphic verdict: those are observations
	 * that the static guess would contradict. Tier 2 only: its bodies are the sampled hot set. */
	{
		extern int mono_wasm_jit_t2_static_pred;
		/* R333: =2 also takes a COLD verdict -- at an IC-cached site one observation (the first miss) is all a hot
		 * monomorphic site ever records. */
		gboolean cold_ok = mono_wasm_jit_t2_static_pred >= 2;
		if (mono_wasm_jit_t2_static_pred && cfg->wasm_jit_tier >= 2 && mid && (*why == 1 || (cold_ok && *why == 2)) &&
		    (wj_gi_last_inl < 0 || wj_gi_last_inl == 0 || wj_gi_last_inl == 11 || (cold_ok && wj_gi_last_inl == 12)) &&
		    !(cmethod->flags & (METHOD_ATTRIBUTE_ABSTRACT | METHOD_ATTRIBUTE_PINVOKE_IMPL)) &&
		    !(cmethod->iflags & (METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL | METHOD_IMPL_ATTRIBUTE_RUNTIME))) {
			*vt = NULL;   /* no vtable to compare first: the guard goes straight to the method identity */
			*target = cmethod;
			*samples = 0;
			wj_gi_static = TRUE;
			wj_gi_count (WJC_T2_GI_STATIC_PRED);
			return TRUE;
		}
	}
	return FALSE;
}

/* WHICH CALLEES WERE ACTUALLY INLINED, and at how many sites.
 *
 * This exists to answer the one question the census cannot: `sites` is an UNWEIGHTED site count, and
 * R205's rule is absolute -- a site executed a billion times counts the same as one executed twice. So
 * "3,445 inlines emitted" says nothing about whether any of them run.
 *
 * The cheap way to weight them is NOT an execution counter. An IR-level counter would have to be
 * emitted into the inlined body, which perturbs exactly the thing being measured (it lengthens the body
 * that has to fit under a size limit, and adds a store to a hot path). Instead: record WHICH methods
 * were inlined, then cross-reference those names against a perf capture's client-thread self-time
 * census, which is already on disk and costs nothing to re-read. Same method the GVN sizing used.
 *
 * NEITHER END MAY RESOLVE A NAME, and getting that wrong cost a run. There are two traps and they
 * point in opposite directions:
 *
 *   - mono_method_get_full_name walks the signature (mono_signature_get_desc -> mono_type_get_desc) and
 *     can trigger LAZY signature/type resolution. On a WORKER inside the compile section that is R199's
 *     intermittent `memory access out of bounds`, ~33%% incidence. So not at record time.
 *   - ...but the main-thread dump must not take a lock either, which is exactly why wj_iroute_note and
 *     wj_vperm_note cache their names at RECORD time. Resolving in the dump instead produced
 *     `[MONO] Cannot transition thread ... from STATE_BLOCKING with DO_BLOCKING` and wedged the
 *     renderer mid-dump -- a coop-GC state error from doing lazy metadata work on the main thread
 *     while workers compile.
 *
 * The way out is to resolve NOTHING. `m->name` and m_class_get_name (m->klass) are direct field reads
 * on metadata that is already loaded -- the callee's header was just read by check_inlining and
 * inline_method -- and both strings are owned by the image and stable for the process lifetime. So
 * store the two pointers and print them. `Class:method` is all the cross-reference needs; perf symbols
 * for our tier are `<ret> <Type>:<method> (<args>)`, and this matches on the middle field. */
#define WJ_GI_INLINED_SLOTS 1024
static MonoMethod * volatile wj_gi_inlined [WJ_GI_INLINED_SLOTS];
static gint32 wj_gi_inlined_n [WJ_GI_INLINED_SLOTS];
static const char *wj_gi_inlined_cls [WJ_GI_INLINED_SLOTS];
static const char *wj_gi_inlined_mth [WJ_GI_INLINED_SLOTS];

static void
wj_gi_note_inlined (MonoMethod *m)
{
	gsize h = ((gsize) m >> 4) & (WJ_GI_INLINED_SLOTS - 1);
	int i;
	for (i = 0; i < 6; ++i) {
		int idx = (h + i) & (WJ_GI_INLINED_SLOTS - 1);
		if (wj_gi_inlined [idx] == m) { wj_gi_inlined_n [idx]++; return; }
		if (!wj_gi_inlined [idx]) {
			/* Field reads only -- see the note above. No signature walk, no lazy resolution, no lock. */
			wj_gi_inlined_cls [idx] = m->klass ? m_class_get_name (m->klass) : "?";
			wj_gi_inlined_mth [idx] = m->name ? m->name : "?";
			wj_gi_inlined_n [idx] = 1;
			mono_memory_barrier ();      /* publish the strings before the key the reader scans for */
			wj_gi_inlined [idx] = m;
			return;
		}
	}
}

/* Top-N inlined callees by SITE COUNT, main thread only. Cross-reference these names against
 * `perfraw.py <dir> --phase ingame --marker realize_glenv`: if the top of this list is absent from the
 * top of that one, the pass is inlining cold code and the site count is a vanity metric. */
void mono_wasm_jit_dump_guarded_inlines (int topn);
void
mono_wasm_jit_dump_guarded_inlines (int topn)
{
	/* lastw ALONE IS NOT ENOUGH, and getting that wrong made this dump useless on its first run: with a
	 * strict `w < lastw` bound, every callee TIED on a site count collapses into one printed line, so
	 * 768 distinct callees printed as 33 -- one per distinct COUNT VALUE.
	 *
	 * `lastk` breaks the tie, but ONLY together with picking the SMALLEST k among ties below. The idiom
	 * in interp.c's iroute/retry/vperm dumps picks the largest and has the same defect: it prints one
	 * tied entry, sets lastk past all the others, and drops them. Those three are fixed alongside. */
	gint64 lastw = G_MAXINT64;
	int lastk = -1;
	int shown = 0, distinct = 0, k;
	gint64 total = 0;

	for (k = 0; k < WJ_GI_INLINED_SLOTS; ++k)
		if (wj_gi_inlined [k]) { distinct++; total += wj_gi_inlined_n [k]; }
	if (!distinct)
		return;
	printf ("[wasm-jit gi-inlined] callees inlined, by SITE count -- weight these against a perf census\n"
		"  before believing the emitted total: a site count is not an execution count (R205).\n");
	while (shown < topn) {
		int best = -1;
		gint64 bestw = 0;
		for (k = 0; k < WJ_GI_INLINED_SLOTS; ++k) {
			gint64 w = wj_gi_inlined [k] ? wj_gi_inlined_n [k] : 0;
			if (!w || w > lastw || (w == lastw && k <= lastk)) continue;
			/* SMALLEST k among ties, not largest. With `k > best` the loop selects the LAST tied slot
			 * and then sets lastk to it, so every other slot at that count is skipped forever -- 768
			 * callees printed as 33, one per distinct COUNT VALUE. Ascending k is what enumerates them. */
			if (best < 0 || w > bestw || (w == bestw && k < best)) { bestw = w; best = k; }
		}
		if (best < 0)
			break;
		printf ("  %8lld  %s:%s\n", (long long) bestw,
			wj_gi_inlined_cls [best] ? wj_gi_inlined_cls [best] : "?",
			wj_gi_inlined_mth [best] ? wj_gi_inlined_mth [best] : "?");
		lastw = bestw; lastk = best; shown++;
	}
	printf ("  -- %d distinct callees, %lld inlined sites (table holds %d)\n",
		distinct, (long long) total, WJ_GI_INLINED_SLOTS);
}

/* CALLEES inline_method HAS ALREADY REFUSED, so a later site does not pay for the same answer twice.
 *
 * inline_method can only report failure by running the inlinee through mono_method_to_ir and watching
 * it fail, and it restores cfg->cbb on the way out -- so by the time we know, the GUARD IS ALREADY
 * EMITTED and cannot be withdrawn. That guard is a vtable load, a compare and a branch on a hot
 * dispatch path, buying nothing.
 *
 * Measured, and it is the dominant inefficiency of the pass rather than a rounding error: late refusals
 * are 1,607 / 3,197 / 4,552 at GUARDED_INLINE_SIZE 20 / 60 / 100, i.e. 36% / 48% / 57% of everything
 * admitted -- and past 60 they are ESSENTIALLY ALL of the extra admissions (60 -> 100 admits 1,357 more
 * and emits 2 more). Refusal is overwhelmingly a property of the CALLEE's IL, not of the call site, so
 * one observation generalises.
 *
 * Deliberately racy and deliberately one-way. A missed entry costs one wasted guard; a spurious entry
 * costs one missed inline. Neither is a correctness question, so this needs no lock -- and a lock here
 * would be a metadata-adjacent operation inside the compile section, which this tree does not allow.
 * Pointer stores are naturally atomic on wasm32. Never cleared: a method's IL does not become
 * inlineable later. */
#define WJ_GI_NOINLINE_SLOTS 2048
static MonoMethod * volatile wj_gi_noinline [WJ_GI_NOINLINE_SLOTS];

static gboolean
wj_gi_refused_before (MonoMethod *m)
{
	gsize h = ((gsize) m >> 4) & (WJ_GI_NOINLINE_SLOTS - 1);
	int i;
	for (i = 0; i < 4; ++i) {
		MonoMethod *e = wj_gi_noinline [(h + i) & (WJ_GI_NOINLINE_SLOTS - 1)];
		if (!e)
			return FALSE;      /* empty slot ends the probe: never inserted */
		if (e == m)
			return TRUE;
	}
	return FALSE;
}

static void
wj_gi_note_refused (MonoMethod *m)
{
	gsize h = ((gsize) m >> 4) & (WJ_GI_NOINLINE_SLOTS - 1);
	int i;
	for (i = 0; i < 4; ++i) {
		int idx = (h + i) & (WJ_GI_NOINLINE_SLOTS - 1);
		if (!wj_gi_noinline [idx] || wj_gi_noinline [idx] == m) { wj_gi_noinline [idx] = m; return; }
	}
	/* Probe full: drop it. The cost is that this callee keeps re-paying its own guard, which is exactly
	 * the pre-memo behaviour, so a full table degrades to the old cost rather than to anything worse. */
}

/* MONO_WASM_JIT_NATIVE_CALLI (mini-wasm.c): may this calli to a native function pointer skip the managed-to-native
 * wrapper? Only when the wrapper would MARSHAL nothing: every parameter and the return a primitive scalar the wasm C ABI
 * passes as-is. Refused: references and byrefs (the wrapper pins/converts), value types (struct ABI), CHAR (the
 * marshaller may convert it to an ANSI byte), varargs and Swift. BOOLEAN is the 4-byte BOOL either way on wasm (an i32),
 * and its return is normalised to 0/1 by the emitter. */
extern int mono_wasm_jit_native_calli;
extern gint32 mono_wasm_jit_native_calli_routed;
static gboolean
wj_native_calli_type_ok (MonoType *t, gboolean ret)
{
	if (m_type_is_byref (t))
		return FALSE;
	t = mini_get_underlying_type (t);
	switch (t->type) {
	case MONO_TYPE_VOID:
		return ret;
	case MONO_TYPE_BOOLEAN: case MONO_TYPE_I1: case MONO_TYPE_U1: case MONO_TYPE_I2: case MONO_TYPE_U2:
	case MONO_TYPE_I4: case MONO_TYPE_U4: case MONO_TYPE_I8: case MONO_TYPE_U8: case MONO_TYPE_R4: case MONO_TYPE_R8:
	case MONO_TYPE_I: case MONO_TYPE_U: case MONO_TYPE_PTR: case MONO_TYPE_FNPTR:
		return TRUE;
	default:
		return FALSE;
	}
}

static gboolean
wj_native_calli_sig_ok (MonoMethodSignature *sig)
{
	if (sig->hasthis || sig->explicit_this || sig->has_type_parameters || sig->call_convention == MONO_CALL_VARARG ||
	    mono_method_signature_has_ext_callconv (sig, MONO_EXT_CALLCONV_SWIFTCALL))
		return FALSE;
	if (!wj_native_calli_type_ok (sig->ret, TRUE))
		return FALSE;
	for (int i = 0; i < sig->param_count; ++i)
		if (!wj_native_calli_type_ok (sig->params [i], FALSE))
			return FALSE;
	return TRUE;
}
#endif

/* The R315 counters, usable from code compiled into both the runtime and mono-aot-cross (wj_gi_count lives in the
 * HOST_BROWSER region above). */
#ifdef HOST_BROWSER
#define wj_p3_count(C) wj_gi_count (C)
#else
#define wj_p3_count(C) do { } while (0)
#endif

/* R376: [AggressiveInlining] lifts the inline size limit, the "an inlinee keeps no calls" rule and the cost test, with
 * no budget at all, so a tree of such methods inlines without bound -- IKVM.ByteCode Instruction.TryRead (TryPeekOpCode
 * + TryMeasure -> a 200-way switch over 200 aggressive TryMeasure bodies -> SequenceReader) reached 121,577 basic blocks
 * and mono_optimize_branches, O(blocks^2), never returned. A wasm-JIT compile honours the attribute only while it has at
 * most mono_wasm_jit_aggr_inline_blocks blocks; past that an aggressive callee is an ordinary one. */
static gboolean
wj_aggr_inline (MonoCompile *cfg, MonoMethod *m)
{
	if (!m_method_is_aggressive_inlining (m))
		return FALSE;
#ifdef TARGET_WASM
	{
		extern int mono_wasm_jit_aggr_inline_blocks;
		if (COMPILE_WASM (cfg) && mono_wasm_jit_aggr_inline_blocks > 0 && cfg->num_bblocks > mono_wasm_jit_aggr_inline_blocks) {
			wj_p3_count (WJC_AGGR_INLINE_CAPPED);
			return FALSE;
		}
	}
#endif
	return TRUE;
}

/* R315 (plan Phase 3.2): may the inlinee being IR'd keep this ordinary call / ctor call instead of aborting the
 * inline? Only under the per-compile policy, and only inside an inlinee (at the root INLINE_FAILURE is a no-op
 * anyway). Refused, and counted: a callee that needs a stack walk (REQSECOBJ / StackCrawlMark, the interpreter's own
 * rule). The backend keys on no source compiler's names: R315 also refused IKVM's relink hook by name until 2026-12-09
 * (findings log). Plain field reads only: this runs inside the compile section, where no metadata operation may be
 * added (CLAUDE.md). */
static gboolean
wj_inline_call_allowed (MonoCompile *cfg, MonoMethod *cmethod)
{
	if (!COMPILE_WASM (cfg) || !cfg->wasm_inline_allow_calls || cfg->method == cfg->current_method || !cmethod)
		return FALSE;
	if (cmethod->flags & METHOD_ATTRIBUTE_REQSECOBJ) {
		wj_p3_count (WJC_INLINE_STACKWALK_REFUSED);
		return FALSE;
	}
	cfg->wasm_inline_used_calls = TRUE;
	wj_p3_count (WJC_INLINE_CALLS_LIFTED);
	return TRUE;
}

#ifdef HOST_BROWSER
/* Remember an interned managed-object constant by the pointer value it was interned at (WjLitNote, mini-wasm.h). */
#define WJ_LIT_NOTE(cfg, ins) do { \
		if ((ins)->inst_p1) { \
			WjLitNote *_ln = (WjLitNote *) mono_mempool_alloc0 ((cfg)->mempool, sizeof (WjLitNote)); \
			_ln->obj = (ins)->inst_p0; _ln->slot = (ins)->inst_p1; \
			_ln->next = (WjLitNote *) (cfg)->wasm_jit_literals; (cfg)->wasm_jit_literals = _ln; \
		} \
	} while (0)
#endif
/* MONO_WASM_JIT_INLINE_COLD_CALL (2026-11-05): is the call at `ip` inside an IL basic block that ends in a `throw`? The
 * get_basic_blocks pre-pass marks such a block out_of_line before import. A call there runs at most once, on the way
 * to the throw -- exception-message construction, mostly -- so the importer neither inlines it nor charges it the
 * ramped CALL_COST: inlining Validate.inclusiveBetween's String.format and StringBuilder message builds is what took
 * the hot block-access chain over T2_COST (findings log, 2026-11-05). R318 discounts the same blocks from the SIZE
 * gate only. Where a call may stay only (the per-compile policy: tier 2, INLINE_CALLS): at tier 1 a call left inside
 * an inlinee aborts the outer inline. The block is found in cil_offset_to_bb, scanning back as the pre-pass does --
 * never through cfg->cbb, which an inlined call or an emitted branch moves to a new bblock without the flag. Inside an
 * inlinee, cil_start / cil_offset_to_bb are the inlinee's own (inline_method swaps them). Plain field reads only. */
static gboolean wj_eh_off_in_handler (MonoCompile *cfg, guint32 off, gboolean cold_only);   /* E1, below */

static gboolean
wj_cold_call_site (MonoCompile *cfg, MonoMethod *method, MonoMethod *cmethod, const guint8 *ip)
{
#ifdef HOST_BROWSER
	extern int mono_wasm_jit_inline_cold_call, mono_wasm_jit_eh_inline;
	if (!COMPILE_WASM (cfg) || !cfg->wasm_inline_allow_calls)
		return FALSE;
	if (!method || method->wrapper_type != MONO_WRAPPER_NONE || !cmethod ||
	    (cmethod->iflags & METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL))
		return FALSE;
	if (!cfg->cil_start || !ip || ip < cfg->cil_start)
		return FALSE;
	/* MONO_WASM_JIT_EH_INLINE bit 32 (plan E1): a call in an EH instance's catch/fault handler is cold as well (and
	 * lands in the same cold_call counters) */
	if (cfg->wasm_eh_inline && (mono_wasm_jit_eh_inline & 32) && cfg->wasm_eh_base > 0 &&
	    wj_eh_off_in_handler (cfg, GPTRDIFF_TO_UINT32 (ip - cfg->cil_start), TRUE))
		return TRUE;
	if (G_LIKELY (!mono_wasm_jit_inline_cold_call) || !cfg->cil_offset_to_bb)
		return FALSE;
	for (gssize off = ip - cfg->cil_start; off >= 0; --off) {
		if (off < cfg->cil_offset_to_bb_len && cfg->cil_offset_to_bb [off])
			return cfg->cil_offset_to_bb [off]->out_of_line;
	}
	return FALSE;
#else
	return FALSE;
#endif
}

/* R316b (plan Phase 3.5): the InterpMethod whose call profile describes the call sites IR'd inside the inlinee being
 * entered -- where the interpreter, and that method's own tier-1 IC misses, filed them. Only under the per-compile
 * policy: a tier-1 inlinee keeps no calls. The peek never creates, and `cmethod` is live because it is being
 * inlined; it is the same lookup wj_gi_predict already makes in this compile section. */
static gpointer
wj_inline_origin_imethod (MonoCompile *cfg, MonoMethod *cmethod)
{
#ifdef HOST_BROWSER
	extern int mono_wasm_jit_prof_origin;
	extern gpointer mono_interp_peek_imethod (MonoMethod *method);
	if (COMPILE_WASM (cfg) && cfg->wasm_inline_allow_calls && mono_wasm_jit_prof_origin && cmethod)
		return mono_interp_peek_imethod (cmethod);
#endif
	return NULL;
}

/* R407 (MONO_WASM_JIT_PROF_ANCESTORS): the nearest ENCLOSING inlinee -- not the root, not the method whose IL holds the
 * site -- whose call profile has a site for `base`. A JITted IC records under the root of the compile that emitted it,
 * so a site that a tier-1 root R1 had inlined from M is recorded under R1; once a tier-2 root R2 inlines R1, the site's
 * record is neither R2's nor M's. Tier 2 only. Peeks (never creates) an InterpMethod per level; the methods are live,
 * being compiled. NULL when none has one. */
gpointer mono_wasm_jit_prof_ancestor (MonoCompile *cfg, MonoMethod *base);
gpointer
mono_wasm_jit_prof_ancestor (MonoCompile *cfg, MonoMethod *base)
{
#ifdef HOST_BROWSER
	extern gpointer mono_interp_peek_imethod (MonoMethod *method);
	extern gboolean mono_wasm_jit_prof_has_site (gpointer caller, MonoMethod *base);
	int i = MIN (cfg->wasm_inl_sp, (int) G_N_ELEMENTS (cfg->wasm_inl_stack)) - 2;
	if (!COMPILE_WASM (cfg) || cfg->wasm_jit_tier < 2 || !base)
		return NULL;
	for (; i >= 0; --i) {
		gpointer im = mono_interp_peek_imethod (cfg->wasm_inl_stack [i]);
		if (im && mono_wasm_jit_prof_has_site (im, base))
			return im;
	}
#endif
	return NULL;
}

/* R316f: per-callee inline refusals in TIER-2 compiles, by gate -- SIZE (IL, with the cold-throw-discounted size),
 * COST (inline_method's cost cap, with the largest cost seen), ABORT (an INLINE_FAILURE inside the inlinee, with its
 * message), OTHER (any other check_inlining gate: clauses, NOINLINING, class init, depth, ...). A SITE count over tier-2
 * compiles, not an execution count: read it against the callee census. Names are field reads (as wj_gi_note_inlined).
 * Tier-2 compiles are serialized by the broker's compile lock, so the slot claim does not race in practice; a lost
 * race would only mislabel a diagnostic row. */
enum { WJ_T2R_SIZE, WJ_T2R_COST, WJ_T2R_ABORT, WJ_T2R_OTHER, WJ_T2R_N };
#ifdef HOST_BROWSER
#define WJ_T2R_SLOTS 2048
typedef struct {
	MonoMethod *m;
	const char *cls, *mth, *abort_msg, *other_msg;
	gint32 n [WJ_T2R_N];
	gint32 code_size, hot_size, max_cost;
} WjT2Refusal;
static WjT2Refusal wj_t2r [WJ_T2R_SLOTS];
/* W3 census (R406): the last tier-2 refusal's site char, read by the ordinary inliner's call site: Z size, L cost cap,
 * A inlinee aborted, E clauses, D depth, n NoInlining, s S2 (site never ran at tier 1), r does not return, c class init
 * / cctor, O any other gate. 0 = nothing filed since the call site cleared it. */
static __thread char wj_t2r_last_char;

static void
wj_t2_refuse (MonoCompile *cfg, MonoMethod *m, int reason, int a, int b, const char *msg)
{
	gsize h;
	int i;
	if (!COMPILE_WASM (cfg) || cfg->wasm_jit_tier < 2 || !m)
		return;
	wj_t2r_last_char = reason == WJ_T2R_SIZE ? 'Z' : reason == WJ_T2R_COST ? 'L' : reason == WJ_T2R_ABORT ? 'A'
		: !msg ? 'O' : !strcmp (msg, "clauses") ? 'E' : !strcmp (msg, "depth") ? 'D' : !strcmp (msg, "NoInlining") ? 'n'
		: !strncmp (msg, "s2:", 3) ? 's' : !strcmp (msg, "does not return") ? 'r'
		: (strstr (msg, "cctor") || strstr (msg, "class") || strstr (msg, "vtable")) ? 'c' : 'O';
	h = ((gsize) m >> 4) & (WJ_T2R_SLOTS - 1);
	for (i = 0; i < 8; ++i) {
		WjT2Refusal *r = &wj_t2r [(h + i) & (WJ_T2R_SLOTS - 1)];
		if (r->m != m && r->m)
			continue;
		if (!r->m) {
			r->cls = m->klass ? m_class_get_name (m->klass) : "?";
			r->mth = m->name ? m->name : "?";
			mono_memory_barrier ();
			r->m = m;
		}
		r->n [reason]++;
		if (reason == WJ_T2R_SIZE) {
			r->code_size = a;
			r->hot_size = b;
		} else if (reason == WJ_T2R_COST && a > r->max_cost) {
			r->max_cost = a;
		} else if (reason == WJ_T2R_ABORT && msg) {
			r->abort_msg = msg;
		} else if (reason == WJ_T2R_OTHER && msg) {
			r->other_msg = msg;
		}
		return;
	}
}

void mono_wasm_jit_dump_t2_refusals (int topn);
void
mono_wasm_jit_dump_t2_refusals (int topn)
{
	guint8 *done = g_new0 (guint8, WJ_T2R_SLOTS);
	gint64 tot [WJ_T2R_N] = { 0 };
	int k, j, shown = 0, distinct = 0;
	for (k = 0; k < WJ_T2R_SLOTS; ++k) {
		if (!wj_t2r [k].m)
			continue;
		distinct++;
		for (j = 0; j < WJ_T2R_N; ++j)
			tot [j] += wj_t2r [k].n [j];
	}
	extern int mono_wasm_jit_t2_limit, mono_wasm_jit_t2_gi_size;
	printf ("[wasm-jit t2 refused] %d callees, site refusals in tier-2 compiles: size %lld cost %lld abort %lld other %lld (limit %d, gi_size %d)\n",
		distinct, (long long) tot [WJ_T2R_SIZE], (long long) tot [WJ_T2R_COST], (long long) tot [WJ_T2R_ABORT],
		(long long) tot [WJ_T2R_OTHER], mono_wasm_jit_t2_limit, mono_wasm_jit_t2_gi_size);
	while (shown < topn) {
		int best = -1, bestn = 0;
		for (k = 0; k < WJ_T2R_SLOTS; ++k) {
			int n;
			if (done [k] || !wj_t2r [k].m)
				continue;
			n = wj_t2r [k].n [0] + wj_t2r [k].n [1] + wj_t2r [k].n [2] + wj_t2r [k].n [3];
			if (best < 0 || n > bestn) {
				best = k;
				bestn = n;
			}
		}
		if (best < 0)
			break;
		done [best] = 1;
		{
			WjT2Refusal *r = &wj_t2r [best];
			printf ("  %5d  size %4d (IL %4d hot %4d)  cost %4d (max %4d)  abort %4d (%s)  other %4d (%s)  %s:%s\n", bestn,
				r->n [WJ_T2R_SIZE], r->code_size, r->hot_size, r->n [WJ_T2R_COST], r->max_cost, r->n [WJ_T2R_ABORT],
				r->abort_msg ? r->abort_msg : "-", r->n [WJ_T2R_OTHER], r->other_msg ? r->other_msg : "-", r->cls, r->mth);
		}
		shown++;
	}
	g_free (done);
}
#endif

MONO_DISABLE_WARNING(4127) /* conditional expression is constant */

#define BRANCH_COST 10
#define CALL_COST 10
/* MONO_WASM_JIT_INLINE_COLD_CALL: what a call site inside a throw block is charged (flat; num_calls is not advanced) */
#define WJ_COLD_CALL_COST CALL_COST
/* Used for the JIT */
#define INLINE_LENGTH_LIMIT 20
/*
 * The aot and jit inline limits should be different,
 * since aot sees the whole program so we can let opt inline methods for us,
 * while the jit only sees one method, so we have to inline things ourselves.
 */
/* Used by LLVM AOT */
#define LLVM_AOT_INLINE_LENGTH_LIMIT 30

/* Used to LLVM JIT */
#define LLVM_JIT_INLINE_LENGTH_LIMIT 100

static const gboolean debug_tailcall = FALSE;               // logging
static const gboolean debug_tailcall_try_all = FALSE;       // consider any call followed by ret

gboolean
mono_tailcall_print_enabled (void)
{
	return debug_tailcall || MONO_TRACE_IS_TRACED (G_LOG_LEVEL_DEBUG, MONO_TRACE_TAILCALL);
}

void
mono_tailcall_print (const char *format, ...)
{
	if (!mono_tailcall_print_enabled ())
		return;
	va_list args;
	va_start (args, format);
	g_printv (format, args);
	va_end (args);
}

/* These have 'cfg' as an implicit argument */
#define INLINE_FAILURE(msg) do {									\
	if ((cfg->method != cfg->current_method) && (cfg->current_method->wrapper_type == MONO_WRAPPER_NONE)) { \
		inline_failure (cfg, msg);										\
		goto exception_exit;											\
	} \
	} while (0)
#define CHECK_CFG_EXCEPTION do {\
		if (cfg->exception_type != MONO_EXCEPTION_NONE)	\
			goto exception_exit;						\
	} while (0)
#define FIELD_ACCESS_FAILURE(method, field) do {					\
		field_access_failure ((cfg), (method), (field));			\
		goto exception_exit;	\
	} while (0)
#define GENERIC_SHARING_FAILURE(opcode) do {		\
		if (cfg->gshared) {									\
			gshared_failure (cfg, opcode, __FILE__, __LINE__);	\
			goto exception_exit;	\
		}			\
	} while (0)
#define GSHAREDVT_FAILURE(opcode) do {		\
	if (cfg->gsharedvt) {												\
		gsharedvt_failure (cfg, opcode, __FILE__, __LINE__);			\
		goto exception_exit;											\
	}																	\
	} while (0)
#define OUT_OF_MEMORY_FAILURE do {	\
		mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);		\
		mono_error_set_out_of_memory (cfg->error, "");					\
		goto exception_exit;	\
	} while (0)
#define DISABLE_AOT(cfg) do { \
		if ((cfg)->verbose_level >= 2)						  \
			printf ("AOT disabled: %s:%d\n", __FILE__, __LINE__);	\
		(cfg)->disable_aot = TRUE;							  \
	} while (0)
#define LOAD_ERROR do { \
		break_on_unverified ();								\
		mono_cfg_set_exception (cfg, MONO_EXCEPTION_TYPE_LOAD); \
		goto exception_exit;									\
	} while (0)

#define TYPE_LOAD_ERROR(klass) do { \
		cfg->exception_ptr = klass; \
		LOAD_ERROR; \
	} while (0)

#define CHECK_CFG_ERROR do {\
		if (!is_ok (cfg->error)) { \
			mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);	\
			goto mono_error_exit; \
		} \
	} while (0)

int mono_op_to_op_imm (int opcode);
int mono_op_to_op_imm_noemul (int opcode);

static int inline_method (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodSignature *fsig, MonoInst **sp,
						  guchar *ip, guint real_offset, gboolean inline_always, gboolean *is_empty);
static MonoInst*
convert_value (MonoCompile *cfg, MonoType *type, MonoInst *ins);

/*
 * Instruction metadata
 */
#ifdef MINI_OP
#undef MINI_OP
#endif
#ifdef MINI_OP3
#undef MINI_OP3
#endif
#define MINI_OP(a,b,dest,src1,src2) dest, src1, src2, ' ',
#define MINI_OP3(a,b,dest,src1,src2,src3) dest, src1, src2, src3,
#define NONE ' '
#define IREG 'i'
#define FREG 'f'
#define VREG 'v'
#define XREG 'x'
#if SIZEOF_REGISTER == 8 && SIZEOF_REGISTER == TARGET_SIZEOF_VOID_P
#define LREG IREG
#else
#define LREG 'l'
#endif
/* keep in sync with the enum in mini.h */
const char
mini_ins_info[] = {
#include "mini-ops.h"
};
#undef MINI_OP
#undef MINI_OP3

#define MINI_OP(a,b,dest,src1,src2) ((src2) != NONE ? 2 : ((src1) != NONE ? 1 : 0)),
#define MINI_OP3(a,b,dest,src1,src2,src3) ((src3) != NONE ? 3 : ((src2) != NONE ? 2 : ((src1) != NONE ? 1 : 0))),
/*
 * This should contain the index of the last sreg + 1. This is not the same
 * as the number of sregs for opcodes like IA64_CMP_EQ_IMM.
 */
const gint8 mini_ins_sreg_counts[] = {
#include "mini-ops.h"
};
#undef MINI_OP
#undef MINI_OP3

guint32
mono_alloc_ireg (MonoCompile *cfg)
{
	return alloc_ireg (cfg);
}

guint32
mono_alloc_lreg (MonoCompile *cfg)
{
	return alloc_lreg (cfg);
}

guint32
mono_alloc_freg (MonoCompile *cfg)
{
	return alloc_freg (cfg);
}

guint32
mono_alloc_preg (MonoCompile *cfg)
{
	return alloc_preg (cfg);
}

guint32
mono_alloc_dreg (MonoCompile *cfg, MonoStackType stack_type)
{
	return alloc_dreg (cfg, stack_type);
}

/*
 * mono_alloc_ireg_ref:
 *
 *   Allocate an IREG, and mark it as holding a GC ref.
 */
guint32
mono_alloc_ireg_ref (MonoCompile *cfg)
{
	return alloc_ireg_ref (cfg);
}

/*
 * mono_alloc_ireg_mp:
 *
 *   Allocate an IREG, and mark it as holding a managed pointer.
 */
guint32
mono_alloc_ireg_mp (MonoCompile *cfg)
{
	return alloc_ireg_mp (cfg);
}

/*
 * mono_alloc_ireg_copy:
 *
 *   Allocate an IREG with the same GC type as VREG.
 */
guint32
mono_alloc_ireg_copy (MonoCompile *cfg, guint32 vreg)
{
	if (vreg_is_ref (cfg, vreg))
		return alloc_ireg_ref (cfg);
	else if (vreg_is_mp (cfg, vreg))
		return alloc_ireg_mp (cfg);
	else
		return alloc_ireg (cfg);
}

guint
mono_type_to_regmove (MonoCompile *cfg, MonoType *type)
{
	if (m_type_is_byref (type))
		return OP_MOVE;

	type = mini_get_underlying_type (type);
handle_enum:
	switch (type->type) {
	case MONO_TYPE_I1:
	case MONO_TYPE_U1:
		return OP_MOVE;
	case MONO_TYPE_I2:
	case MONO_TYPE_U2:
		return OP_MOVE;
	case MONO_TYPE_I4:
	case MONO_TYPE_U4:
		return OP_MOVE;
	case MONO_TYPE_I:
	case MONO_TYPE_U:
	case MONO_TYPE_PTR:
	case MONO_TYPE_FNPTR:
		return OP_MOVE;
	case MONO_TYPE_CLASS:
	case MONO_TYPE_STRING:
	case MONO_TYPE_OBJECT:
	case MONO_TYPE_SZARRAY:
	case MONO_TYPE_ARRAY:
		return OP_MOVE;
	case MONO_TYPE_I8:
	case MONO_TYPE_U8:
#if SIZEOF_REGISTER == 8
		return OP_MOVE;
#else
		return OP_LMOVE;
#endif
	case MONO_TYPE_R4:
		return cfg->r4fp ? OP_RMOVE : OP_FMOVE;
	case MONO_TYPE_R8:
		return OP_FMOVE;
	case MONO_TYPE_VALUETYPE:
		if (m_class_is_enumtype (m_type_data_get_klass_unchecked (type))) {
			type = mono_class_enum_basetype_internal (m_type_data_get_klass_unchecked (type));
			goto handle_enum;
		}
		if (mini_class_is_simd (cfg, mono_class_from_mono_type_internal (type)))
			return OP_XMOVE;
		return OP_VMOVE;
	case MONO_TYPE_TYPEDBYREF:
		return OP_VMOVE;
	case MONO_TYPE_GENERICINST:
		if (mini_class_is_simd (cfg, mono_class_from_mono_type_internal (type)))
			return OP_XMOVE;
		type = m_class_get_byval_arg (m_type_data_get_generic_class_unchecked (type)->container_class);
		goto handle_enum;
	case MONO_TYPE_VAR:
	case MONO_TYPE_MVAR:
		g_assert (cfg->gshared);
		if (mini_type_var_is_vt (type))
			return OP_VMOVE;
		else
			return mono_type_to_regmove (cfg, mini_get_underlying_type (type));
	default:
		g_error ("unknown type 0x%02x in type_to_regstore", type->type);
	}
	return -1;
}

void
mono_print_bb (MonoBasicBlock *bb, const char *msg)
{
	int i;
	MonoInst *tree;
	GString *str = g_string_new ("");

	g_string_append_printf (str, "%s %d: [IN: ", msg, bb->block_num);
	for (i = 0; i < bb->in_count; ++i)
		g_string_append_printf (str, " BB%d(%d)", bb->in_bb [i]->block_num, bb->in_bb [i]->dfn);
	g_string_append_printf (str, ", OUT: ");
	for (i = 0; i < bb->out_count; ++i)
		g_string_append_printf (str, " BB%d(%d)", bb->out_bb [i]->block_num, bb->out_bb [i]->dfn);
	g_string_append_printf (str, " ]\n");

	g_print ("%s", str->str);
	g_string_free (str, TRUE);

	for (tree = bb->code; tree; tree = tree->next)
		mono_print_ins_index (-1, tree);
}

static MONO_NEVER_INLINE gboolean
break_on_unverified (void)
{
	if (mini_debug_options.break_on_unverified) {
		G_BREAKPOINT ();
		return TRUE;
	}
	return FALSE;
}

static void
clear_cfg_error (MonoCompile *cfg)
{
	mono_error_cleanup (cfg->error);
	error_init (cfg->error);
}

static MONO_NEVER_INLINE void
field_access_failure (MonoCompile *cfg, MonoMethod *method, MonoClassField *field)
{
	char *method_fname = mono_method_full_name (method, TRUE);
	char *field_fname = mono_field_full_name (field);
	mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
	mono_error_set_generic_error (cfg->error, "System", "FieldAccessException", "Field `%s' is inaccessible from method `%s'\n", field_fname, method_fname);
	g_free (method_fname);
	g_free (field_fname);
}

/* A WasmDetour stub calls its target with the hooked method's own argument list: an instance method's `this`
 * becomes the static target's first parameter (a reference, or a byref for a value type's method), and every other
 * parameter and the return must match exactly. Only then may the JIT call the target directly (CEE_CALLI). */
/* W3 census (MONO_WASM_JIT_SITE_COUNT): the guarded-inline verdict at a virtual call site, read back by the emitter's
 * site record of the call that survives (mini-wasm-ir.inc). N/C/P no prediction (no record, cold, polymorphic), S
 * self, V valuetype, B refused before, G signature, X census only, E clauses, Z size, O other check_inlining, L
 * refused late, I inlined (what survives is the fallback call), T a call in a throw block left a call on purpose
 * (MONO_WASM_JIT_INLINE_COLD_CALL). */
static void
wj_site_gi_note (MonoCompile *cfg, const guint8 *ip, char code)
{
#ifdef HOST_BROWSER
	extern int mono_wasm_jit_site_count;
	if (G_LIKELY (!mono_wasm_jit_site_count))
		return;
	if (!cfg->wasm_site_gi)
		cfg->wasm_site_gi = g_hash_table_new (NULL, NULL);
	g_hash_table_insert (cfg->wasm_site_gi, (gpointer) ip, GINT_TO_POINTER ((int) code));
#endif
}

static gboolean
wasm_detour_target_compatible (MonoMethod *src, MonoMethodSignature *fsig, MonoMethod *dst)
{
	MonoMethodSignature *dsig = mono_method_signature_internal (dst);
	int shift = 0, i;
	if (!dsig || dsig->generic_param_count)
		return FALSE;
	if (fsig->hasthis && !dsig->hasthis) {
		MonoType *t0;
		if (dsig->param_count != fsig->param_count + 1)
			return FALSE;
		t0 = dsig->params [0];
		if (m_class_is_valuetype (src->klass) ? !m_type_is_byref (t0) : (m_type_is_byref (t0) || !MONO_TYPE_IS_REFERENCE (t0)))
			return FALSE;
		shift = 1;
	} else if (fsig->hasthis != dsig->hasthis || dsig->param_count != fsig->param_count) {
		return FALSE;
	}
	for (i = 0; i < fsig->param_count; ++i)
		if (!mono_metadata_type_equal (fsig->params [i], dsig->params [i + shift]))
			return FALSE;
	return mono_metadata_type_equal (fsig->ret, dsig->ret);
}

static MONO_NEVER_INLINE void
inline_failure (MonoCompile *cfg, const char *msg)
{
	cfg->wasm_inline_fail_msg = msg;   /* R316f: every INLINE_FAILURE passes a string literal */
	if (cfg->verbose_level >= 2)
		printf ("inline failed: %s\n", msg);
	mono_cfg_set_exception (cfg, MONO_EXCEPTION_INLINE_FAILED);
}

static MONO_NEVER_INLINE void
gshared_failure (MonoCompile *cfg, int opcode, const char *file, int line)
{
	if (cfg->verbose_level > 2)
		printf ("sharing failed for method %s.%s.%s/%d opcode %s line %d\n", m_class_get_name_space (cfg->current_method->klass), m_class_get_name (cfg->current_method->klass), cfg->current_method->name, cfg->current_method->signature->param_count, mono_opcode_name (opcode), line);
	mono_cfg_set_exception (cfg, MONO_EXCEPTION_GENERIC_SHARING_FAILED);
}

static MONO_NEVER_INLINE void
gsharedvt_failure (MonoCompile *cfg, int opcode, const char *file, int line)
{
	cfg->exception_message = g_strdup_printf ("gsharedvt failed for method %s.%s.%s/%d opcode %s %s:%d", m_class_get_name_space (cfg->current_method->klass), m_class_get_name (cfg->current_method->klass), cfg->current_method->name, cfg->current_method->signature->param_count, mono_opcode_name ((opcode)), file, line);
	if (cfg->verbose_level >= 2)
		printf ("%s\n", cfg->exception_message);
	mono_cfg_set_exception (cfg, MONO_EXCEPTION_GENERIC_SHARING_FAILED);
}

void
mini_set_inline_failure (MonoCompile *cfg, const char *msg)
{
	if (cfg->verbose_level >= 2)
		printf ("inline failed: %s\n", msg);
	mono_cfg_set_exception (cfg, MONO_EXCEPTION_INLINE_FAILED);
}

/*
 * When using gsharedvt, some instatiations might be verifiable, and some might be not. i.e.
 * foo<T> (int i) { ldarg.0; box T; }
 */
#define UNVERIFIED do { \
	if (cfg->gsharedvt) { \
		if (cfg->verbose_level > 2) \
			printf ("gsharedvt method failed to verify, falling back to instantiation.\n"); \
		mono_cfg_set_exception (cfg, MONO_EXCEPTION_GENERIC_SHARING_FAILED); \
		goto exception_exit; \
	} \
	break_on_unverified (); \
	goto unverified; \
} while (0)

#define GET_BBLOCK(cfg,tblock,ip) do { \
		if ((ip) >= end || (ip) < header->code) { UNVERIFIED; }	\
		(tblock) = cfg->cil_offset_to_bb [(ip) - cfg->cil_start]; \
		if (!(tblock)) { \
			NEW_BBLOCK (cfg, (tblock)); \
			(tblock)->cil_code = (ip); \
			ADD_BBLOCK (cfg, (tblock)); \
		} \
	} while (0)

/* Emit conversions so both operands of a binary opcode are of the same type */
static void
add_widen_op (MonoCompile *cfg, MonoInst *ins, MonoInst **arg1_ref, MonoInst **arg2_ref)
{
	MonoInst *arg1 = *arg1_ref;
	MonoInst *arg2 = *arg2_ref;

	if (cfg->r4fp &&
		((arg1->type == STACK_R4 && arg2->type == STACK_R8) ||
		 (arg1->type == STACK_R8 && arg2->type == STACK_R4))) {
		MonoInst *conv;

		/* Mixing r4/r8 is allowed by the spec */
		if (arg1->type == STACK_R4) {
			int dreg = alloc_freg (cfg);

			EMIT_NEW_UNALU (cfg, conv, OP_RCONV_TO_R8, dreg, arg1->dreg);
			conv->type = STACK_R8;
			ins->sreg1 = dreg;
			*arg1_ref = conv;
		}
		if (arg2->type == STACK_R4) {
			int dreg = alloc_freg (cfg);

			EMIT_NEW_UNALU (cfg, conv, OP_RCONV_TO_R8, dreg, arg2->dreg);
			conv->type = STACK_R8;
			ins->sreg2 = dreg;
			*arg2_ref = conv;
		}
	}

#if SIZEOF_REGISTER == 8
	/* FIXME: Need to add many more cases */
	if ((arg1)->type == STACK_PTR && (arg2)->type == STACK_I4) {
		MonoInst *widen;

		int dr = alloc_preg (cfg);
		EMIT_NEW_UNALU (cfg, widen, OP_SEXT_I4, dr, (arg2)->dreg);
		(ins)->sreg2 = widen->dreg;
	}
#endif
}

#define ADD_UNOP(op) do { \
		MONO_INST_NEW (cfg, ins, (op)); \
		sp--; \
		ins->sreg1 = sp [0]->dreg; \
		type_from_op (cfg, ins, sp [0], NULL); \
		CHECK_TYPE (ins); \
		(ins)->dreg = alloc_dreg ((cfg), (MonoStackType)(ins)->type); \
		MONO_ADD_INS ((cfg)->cbb, (ins)); \
		*sp++ = mono_decompose_opcode (cfg, ins); \
	} while (0)

#define ADD_BINCOND(next_block) do { \
		MonoInst *cmp; \
		sp -= 2; \
		MONO_INST_NEW(cfg, cmp, OP_COMPARE); \
		cmp->sreg1 = sp [0]->dreg; \
		cmp->sreg2 = sp [1]->dreg; \
		add_widen_op (cfg, cmp, &sp [0], &sp [1]); \
		type_from_op (cfg, cmp, sp [0], sp [1]); \
		CHECK_TYPE (cmp); \
		type_from_op (cfg, ins, sp [0], sp [1]); \
		ins->inst_many_bb = (MonoBasicBlock **)mono_mempool_alloc (cfg->mempool, sizeof(gpointer)*2); \
		GET_BBLOCK (cfg, tblock, target); \
		link_bblock (cfg, cfg->cbb, tblock); \
		ins->inst_true_bb = tblock; \
		MONO_DISABLE_WARNING(4127) \
		if ((next_block)) { \
			link_bblock (cfg, cfg->cbb, (next_block)); \
			ins->inst_false_bb = (next_block); \
			start_new_bblock = 1; \
		} else { \
			GET_BBLOCK (cfg, tblock, next_ip); \
			link_bblock (cfg, cfg->cbb, tblock); \
			ins->inst_false_bb = tblock; \
			start_new_bblock = 2; \
		} \
		MONO_RESTORE_WARNING \
		if (sp != stack_start) { \
			handle_stack_args (cfg, stack_start, GPTRDIFF_TO_INT (sp - stack_start)); \
			CHECK_UNVERIFIABLE (cfg); \
		} \
		MONO_ADD_INS (cfg->cbb, cmp); \
		MONO_ADD_INS (cfg->cbb, ins); \
	} while (0)

/* *
 * link_bblock: Links two basic blocks
 *
 * links two basic blocks in the control flow graph, the 'from'
 * argument is the starting block and the 'to' argument is the block
 * the control flow ends to after 'from'.
 */
static void
link_bblock (MonoCompile *cfg, MonoBasicBlock *from, MonoBasicBlock* to)
{
	MonoBasicBlock **newa;
	int i, found;

#if 0
	if (from->cil_code) {
		if (to->cil_code)
			printf ("edge from IL%04x to IL_%04x\n", from->cil_code - cfg->cil_code, to->cil_code - cfg->cil_code);
		else
			printf ("edge from IL%04x to exit\n", from->cil_code - cfg->cil_code);
	} else {
		if (to->cil_code)
			printf ("edge from entry to IL_%04x\n", to->cil_code - cfg->cil_code);
		else
			printf ("edge from entry to exit\n");
	}
#endif

	found = FALSE;
	for (i = 0; i < from->out_count; ++i) {
		if (to == from->out_bb [i]) {
			found = TRUE;
			break;
		}
	}
	if (!found) {
		newa = (MonoBasicBlock **)mono_mempool_alloc (cfg->mempool, sizeof (gpointer) * (from->out_count + 1));
		for (i = 0; i < from->out_count; ++i) {
			newa [i] = from->out_bb [i];
		}
		newa [i] = to;
		from->out_count++;
		from->out_bb = newa;
	}

	found = FALSE;
	for (i = 0; i < to->in_count; ++i) {
		if (from == to->in_bb [i]) {
			found = TRUE;
			break;
		}
	}
	if (!found) {
		newa = (MonoBasicBlock **)mono_mempool_alloc (cfg->mempool, sizeof (gpointer) * (to->in_count + 1));
		for (i = 0; i < to->in_count; ++i) {
			newa [i] = to->in_bb [i];
		}
		newa [i] = from;
		to->in_count++;
		to->in_bb = newa;
	}
}

void
mono_link_bblock (MonoCompile *cfg, MonoBasicBlock *from, MonoBasicBlock* to)
{
	link_bblock (cfg, from, to);
}

static void
mono_create_spvar_for_region (MonoCompile *cfg, int region);

#ifdef TARGET_WASM
/* Counted, not silent: a guard that catches a race must count its catches (mini-wasm.h). */
void mono_wasm_jit_note_bad_eh_clause (MonoMethod *method, guint32 off, guint32 code_size);
#endif

static gboolean
mark_bb_in_region (MonoCompile *cfg, guint region, uint32_t start, uint32_t end)
{
	MonoBasicBlock *bb;

	/* start must exist in cil_offset_to_bb as those are il offsets used by EH which should have
	 * GET_BBLOCK early -- so if it does not, the header's CLAUSE TABLE DOES NOT DESCRIBE THIS BODY.
	 *
	 * That is malformed metadata rather than a JIT bug, and on this runtime it can arrive at any
	 * time: mono_interp_replace_method_body (interp/tiering.c) swaps a whole MonoMethodHeader --
	 * code, locals AND clauses -- into a live wrapper for IKVM's generation-2 relink, so a bad clause
	 * table reaches us as a compile request rather than at load time. This used to be a g_assert, and
	 * an assert here kills the PROCESS over one method: declining costs that method its tier and
	 * nothing else, since the interpreter already ran the same body to get it hot.
	 *
	 * Bounds first, and against cil_offset_to_bb_len rather than code_size: an out-of-range clause
	 * offset made the ORIGINAL line read past the end of the array before the assert could fire, so
	 * the abort was already the good case.
	 *
	 * THIS IS NOW A BACKSTOP, NOT THE FIX. The cause actually observed (R280) was a DEAD clause, and
	 * compute_bb_regions below now skips those -- so reaching here means a clause table that is live
	 * and still wrong, which is the header-swap case and nothing else. Keeping the check costs one
	 * predictable branch per clause and is what makes the counter mean something: if
	 * WJC_BAD_EH_CLAUSE is non-zero on a run, the dead-clause explanation does NOT cover it. */
	if (G_UNLIKELY (start >= (uint32_t) cfg->cil_offset_to_bb_len) ||
	    G_UNLIKELY (!(bb = cfg->cil_offset_to_bb [start]))) {
#ifdef TARGET_WASM
		mono_wasm_jit_note_bad_eh_clause (cfg->method, start, (guint32) cfg->cil_offset_to_bb_len);
#endif
		return FALSE;
	}

	if (cfg->verbose_level > 1)
		g_print ("FIRST BB for %d is BB_%d\n", start, bb->block_num);
	for (; bb && bb->real_offset < end; bb = bb->next_bb) {
		//no one claimed this bb, take it.
		if (bb->region == -1) {
			bb->region = region;
			continue;
		}

		//current region is an early handler, bail
		if ((bb->region & (0xf << 4)) != MONO_REGION_TRY) {
			continue;
		}

		//current region is a try, only overwrite if new region is a handler
		if ((region & (0xf << 4)) != MONO_REGION_TRY) {
			bb->region = region;
		}
	}

	if (cfg->spvars)
		mono_create_spvar_for_region (cfg, region);

	return TRUE;
}

static void
compute_bb_regions (MonoCompile *cfg)
{
	MonoMethodHeader *header = cfg->header;

	for (MonoBasicBlock *bb = cfg->bb_entry; bb; bb = bb->next_bb)
		bb->region = -1;

	/* Any clause whose offsets do not land on a basic block means the table does not describe this
	 * body -- see mark_bb_in_region. Fail the COMPILE (invalid program), which mono_method_to_ir
	 * turns into a -1 return at `cleanup:` and mini_method_compile hands back as a failed cfg; the
	 * wasm JIT then bails this one method and the interpreter keeps running it. */
	/* E1 (wj_eh_regions): appended inlinee clauses carry EH positions, not root IL offsets */
	guint nroot = cfg->wasm_eh_ninst > 1 ? (guint) cfg->wasm_eh_root_nclauses : header->num_clauses;
	for (guint i = 0; i < nroot; ++i) {
		MonoExceptionClause *clause = &header->clauses [i];
		gboolean ok = TRUE;

		/* A DEAD CLAUSE HAS NO BASIC BLOCKS LEFT TO MARK, and asking for them is the actual cause of
		 * the abort described above. method_make_alwaysthrow_typeloadfailure (this file) handles a
		 * method that references a type which failed to load by REMOVING every basic block the body
		 * produced, emitting one that throws, and setting clause_is_dead for all clauses -- and it
		 * runs DURING mono_method_to_ir, before this. The clause offsets then name blocks that no
		 * longer exist.
		 *
		 * Every other consumer of clause_is_dead already guards on it (mini.c:2386, :2535, :3960,
		 * mini-llvm.c:13480); this loop was the one that did not, so the always-throw path asserted
		 * instead of compiling. It goes first on IKVM's workload because an unloadable type IS a
		 * type-load failure, so this fires on ordinary managed code rather than on corrupt input. */
		if (cfg->clause_is_dead && cfg->clause_is_dead [i])
			continue;

		if (clause->flags == MONO_EXCEPTION_CLAUSE_FILTER)
			ok &= mark_bb_in_region (cfg, ((i + 1) << 8) | MONO_REGION_FILTER | clause->flags, clause->data.filter_offset, clause->handler_offset);

		guint handler_region;
		if (clause->flags == MONO_EXCEPTION_CLAUSE_FINALLY)
			handler_region = ((i + 1) << 8) | MONO_REGION_FINALLY | clause->flags;
		else if (clause->flags == MONO_EXCEPTION_CLAUSE_FAULT)
			handler_region = ((i + 1) << 8) | MONO_REGION_FAULT | clause->flags;
		else
			handler_region = ((i + 1) << 8) | MONO_REGION_CATCH | clause->flags;

		ok &= mark_bb_in_region (cfg, handler_region, clause->handler_offset, clause->handler_offset + clause->handler_len);
		ok &= mark_bb_in_region (cfg, ((i + 1) << 8) | clause->flags, clause->try_offset, clause->try_offset + clause->try_len);

		if (G_UNLIKELY (!ok)) {
			mono_cfg_set_exception_invalid_program (cfg, g_strdup_printf ("EH clause %u does not describe this body (try %u+%u, handler %u+%u, code %d bytes) -- WASM_JIT_BAD_EH_CLAUSE",
				i, clause->try_offset, clause->try_len, clause->handler_offset, clause->handler_len, cfg->cil_offset_to_bb_len));
			return;
		}
	}

	if (cfg->verbose_level > 2) {
		for (MonoBasicBlock *bb = cfg->bb_entry; bb; bb = bb->next_bb)
			g_print ("REGION BB%d IL_%04x ID_%08X\n", bb->block_num, bb->real_offset, bb->region);
	}

}


/* ---- MONO_WASM_JIT_EH_INLINE (plan zany-beacon E1): importing an inlinee's exception clauses ----------------------
 * EH positions (WjEhInst, mini.h): the root's IL offsets, then each EH-inlined instance's own IL shifted to
 * [base, base + size), past everything allocated before it. The import keeps the position of the IL instruction being
 * imported in cfg->wasm_eh_pos and stamps it on cfg->cbb and on every new block, like real_offset; an inlinee without
 * clauses of its own keeps its call site's position (base -1), as real_offset keeps the root's. Clauses appended to
 * cfg->header (a clone) carry positions. While a method is being imported, LEAVE / ENDFINALLY consult its own header at
 * its own IL offsets, and exception variables are keyed by position (wj_eh_key), so the root's and an inlinee's
 * handler offsets cannot collide. After the root's import, compute_bb_regions marks the root's clauses and
 * wj_eh_regions the instances' blocks; the emitter gives instance blocks their positions and repeats the clauses around
 * each call site over the instance's range ("shadow" entries, mini-wasm-emitter.inc). Inert unless cfg->wasm_eh_inline. */

/* the exception-variable key of a handler at `off` in the method being imported */
static inline int
wj_eh_key (MonoCompile *cfg, guint32 off)
{
	return cfg->wasm_eh_inline && cfg->wasm_eh_base > 0 ? cfg->wasm_eh_base + (int) off : (int) off;
}

/* the clauses of the method being imported, at its own IL offsets: NULL when cfg->header answers (no EH inlining), or
 * when it has no clauses of its own (*n = 0) */
static MonoMethodHeader *
wj_eh_cur_clauses (MonoCompile *cfg, guint *n, guint *first)
{
	*n = 0;
	*first = 0;
	if (!cfg->wasm_eh_inline || !cfg->wasm_eh_cur_header)
		return NULL;
	if (cfg->wasm_eh_base < 0)
		return cfg->wasm_eh_cur_header;
	*n = cfg->wasm_eh_cur_header->num_clauses;
	*first = (guint) cfg->wasm_eh_first;
	return cfg->wasm_eh_cur_header;
}

/* is IL offset `off` of the method being imported inside one of its handlers (any kind)? */
static gboolean
wj_eh_off_in_handler (MonoCompile *cfg, guint32 off, gboolean cold_only)
{
	guint n, first;
	MonoMethodHeader *h = wj_eh_cur_clauses (cfg, &n, &first);
	for (guint i = 0; h && i < n; ++i) {
		MonoExceptionClause *c = &h->clauses [i];
		if (cold_only && c->flags != MONO_EXCEPTION_CLAUSE_NONE && c->flags != MONO_EXCEPTION_CLAUSE_FAULT)
			continue;
		if (MONO_OFFSET_IN_HANDLER (c, off) || (c->flags == MONO_EXCEPTION_CLAUSE_FILTER && MONO_OFFSET_IN_FILTER (c, off)))
			return TRUE;
	}
	/* bit 128: cold also covers what only a handler reaches -- IKVM's Java catch body, placed after the clauses */
	if (cold_only && h && n && cfg->wasm_eh_cur > 0 && cfg->wasm_eh_cur < cfg->wasm_eh_ninst) {
		WjEhInst *k = &cfg->wasm_eh_inst [cfg->wasm_eh_cur];
		if (k->cold && off < (guint32) k->size && k->cold [off])
			return TRUE;
	}
	return FALSE;
}

/* The region an EH position gets, by compute_bb_regions' precedence (the first handler holding it, by clause index,
 * else the first try): an instance's own clauses, then those around its call site, out to the root's. */
static int
wj_eh_region_at (MonoCompile *cfg, gint32 pos)
{
	while (pos >= cfg->wasm_eh_root_size) {
		WjEhInst *k = NULL;
		for (int i = 1; i < cfg->wasm_eh_ninst; ++i)
			if (pos >= cfg->wasm_eh_inst [i].base && pos < cfg->wasm_eh_inst [i].base + cfg->wasm_eh_inst [i].size) {
				k = &cfg->wasm_eh_inst [i];
				break;
			}
		if (!k)
			return -1;
		guint32 o = (guint32) (pos - k->base);
		for (int i = 0; i < k->n; ++i) {
			MonoExceptionClause *c = &k->local [i];
			if (MONO_OFFSET_IN_HANDLER (c, o)) {
				int kind = c->flags == MONO_EXCEPTION_CLAUSE_FINALLY ? MONO_REGION_FINALLY :
					c->flags == MONO_EXCEPTION_CLAUSE_FAULT ? MONO_REGION_FAULT : MONO_REGION_CATCH;
				return ((k->first + i + 1) << 8) | kind | c->flags;
			}
		}
		for (int i = 0; i < k->n; ++i)
			if (MONO_OFFSET_IN_CLAUSE (&k->local [i], o))
				return ((k->first + i + 1) << 8) | k->local [i].flags;
		pos = k->parent_pos;
	}
	/* a root IL offset: the region compute_bb_regions gave the root block holding it */
	for (gint32 off = MIN (pos, cfg->cil_offset_to_bb_len - 1); off >= 0; --off)
		if (cfg->cil_offset_to_bb [off])
			return cfg->cil_offset_to_bb [off]->region;
	return -1;
}

/* after compute_bb_regions (root blocks, and every inlined block at its root call site): the instances' blocks */
static void
wj_eh_regions (MonoCompile *cfg)
{
	for (MonoBasicBlock *bb = cfg->bb_entry; bb; bb = bb->next_bb)
		if (bb->wasm_eh_pos >= cfg->wasm_eh_root_size)
			bb->region = wj_eh_region_at (cfg, bb->wasm_eh_pos);
}

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_EH_INLINE bit 128: the IL bytes of an EH method that run when nothing throws -- what the size gate
 * weighs instead of its IL size (findings log, 2026-11-06 "the EH callees' IL, broken down"). IKVM's IL is mostly
 * something else there: a CLR catch handler holds only the MapException stub, and the Java catch body is placed after
 * the clauses, reached by the stub's leave; javac's finally is a fault copy per try range; and the clause layout
 * leaves unreachable leaves, br.s self-loops and doubled endfinallys (DataTracker.getEntry: 309 IL bytes, 139 run).
 * Counted: instructions reachable from offset 0 without entering a catch / fault / filter handler (a finally handler
 * is entered when reachable code lies in its try), less those from which every path throws (R318's segments are a
 * subset), nops, and br / leave to the next instruction. `cold`, if given (code_size bytes, zeroed here), marks the
 * bytes reachable only through a handler or not at all. Pure IL decoding and the header's clause table, as
 * wj_il_hot_size: no token is resolved. Anything undecodable, a branch off an instruction boundary, or a method past
 * WJ_EH_HOT_SCAN_MAX answers code_size and leaves `cold` all zero, i.e. changes nothing. */
#define WJ_EH_HOT_SCAN_MAX 4096
static guint32
wj_il_eh_hot_size (const unsigned char *code, guint32 size, const MonoExceptionClause *cl, guint ncl, guint8 *cold)
{
	enum { INS = 1, NORMAL = 2, ANY = 4, THROWS = 8, PAD = 16 };
	guint8 *st;
	guint32 *work, nwork = 0, hot = 0;
	gboolean ok = TRUE, changed;

	if (cold)
		memset (cold, 0, size);
	if (!code || !size || size > WJ_EH_HOT_SCAN_MAX)
		return size;
	st = (guint8 *) g_malloc0 (size + 1);
	work = (guint32 *) g_malloc ((size + ncl + 1) * sizeof (guint32));
	/* instruction boundaries */
	for (const unsigned char *ip = code; ip < code + size;) {
		const unsigned char *p = ip;
		MonoOpcodeEnum op;
		int n = mono_opcode_value_and_size (&p, code + size, &op);
		if (n <= 0 || ip + n > code + size) {
			ok = FALSE;
			break;
		}
		st [ip - code] |= INS;
		ip += n;
	}
	for (guint i = 0; ok && i < ncl; ++i)
		if (cl [i].try_offset + cl [i].try_len > size || cl [i].handler_offset + cl [i].handler_len > size ||
		    !(st [cl [i].handler_offset] & INS))
			ok = FALSE;

/* the successors of the instruction at `o`, as `t`; a target off a boundary fails the whole measure */
#define WJ_EH_FOR_SUCC(o, t, body) do { \
		const unsigned char *_ip = code + (o), *_p = _ip; \
		MonoOpcodeEnum _op; \
		int _n = mono_opcode_value_and_size (&_p, code + size, &_op); \
		guint32 _next = (o) + (guint32) _n; \
		gint64 _t; \
		switch (mono_opcodes [_op].argument) { \
		case MonoShortInlineBrTarget: \
			_t = (gint64) _next + (gint8) _ip [_n - 1]; \
			if (_t < 0 || _t >= (gint64) size || !(st [_t] & INS)) { ok = FALSE; break; } \
			{ guint32 t = (guint32) _t; body; } \
			break; \
		case MonoInlineBrTarget: \
			_t = (gint64) _next + (gint32) read32 (_ip + _n - 4); \
			if (_t < 0 || _t >= (gint64) size || !(st [_t] & INS)) { ok = FALSE; break; } \
			{ guint32 t = (guint32) _t; body; } \
			break; \
		case MonoInlineSwitch: { \
			guint32 _cnt = read32 (_ip + 1); \
			if ((gint64) 5 + 4 * (gint64) _cnt != _n) { ok = FALSE; break; } \
			for (guint32 _j = 0; _j < _cnt && ok; ++_j) { \
				_t = (gint64) _next + (gint32) read32 (_ip + 5 + 4 * _j); \
				if (_t < 0 || _t >= (gint64) size || !(st [_t] & INS)) { ok = FALSE; break; } \
				{ guint32 t = (guint32) _t; body; } \
			} \
			break; \
		} \
		default: \
			break; \
		} \
		if (ok && _next < size && _op != MONO_CEE_JMP && _op != MONO_CEE_THROW && _op != MONO_CEE_RETHROW && \
		    mono_opcodes [_op].flow_type != MONO_FLOW_BRANCH && mono_opcodes [_op].flow_type != MONO_FLOW_RETURN) { \
			guint32 t = _next; body; \
		} \
	} while (0)

#define WJ_EH_REACH(flag) do { \
		while (ok && nwork) { \
			guint32 o = work [--nwork]; \
			WJ_EH_FOR_SUCC (o, t, if (!(st [t] & (flag))) { st [t] |= (flag); work [nwork++] = t; }); \
		} \
	} while (0)

	/* the normal path: from 0, then each finally whose try it reaches, until none is added */
	if (ok) {
		st [0] |= NORMAL;
		work [nwork++] = 0;
		WJ_EH_REACH (NORMAL);
	}
	do {
		changed = FALSE;
		for (guint i = 0; ok && i < ncl; ++i) {
			if (cl [i].flags != MONO_EXCEPTION_CLAUSE_FINALLY || (st [cl [i].handler_offset] & NORMAL))
				continue;
			for (guint32 o = cl [i].try_offset; o < cl [i].try_offset + cl [i].try_len; ++o)
				if (st [o] & NORMAL) {
					st [cl [i].handler_offset] |= NORMAL;
					work [nwork++] = cl [i].handler_offset;
					WJ_EH_REACH (NORMAL);
					changed = TRUE;
					break;
				}
		}
	} while (ok && changed);
	/* everything reachable at all: the normal path, and every handler and filter from there */
	for (guint32 o = 0; ok && o < size; ++o)
		if (st [o] & NORMAL)
			st [o] |= ANY;
	for (guint i = 0; ok && i < ncl; ++i) {
		guint32 roots [2] = { cl [i].handler_offset, cl [i].flags == MONO_EXCEPTION_CLAUSE_FILTER ? cl [i].data.filter_offset : cl [i].handler_offset };
		for (int r = 0; r < 2 && ok; ++r) {
			if (roots [r] >= size || !(st [roots [r]] & INS)) {
				ok = FALSE;
				break;
			}
			if (!(st [roots [r]] & ANY)) {
				st [roots [r]] |= ANY;
				work [nwork++] = roots [r];
				WJ_EH_REACH (ANY);
			}
		}
	}
	/* must throw: the least fixpoint over the normal path, scanned backward (straight-line code settles in one pass) */
	for (int pass = 0; ok && pass < 64; ++pass) {
		changed = FALSE;
		for (gint64 o = (gint64) size - 1; o >= 0; --o) {
			if ((st [o] & (INS | NORMAL | THROWS)) != (INS | NORMAL))
				continue;
			const unsigned char *p = code + o;
			MonoOpcodeEnum op;
			mono_opcode_value_and_size (&p, code + size, &op);
			gboolean all = op == MONO_CEE_THROW || op == MONO_CEE_RETHROW, any = FALSE;
			if (!all && op != MONO_CEE_JMP && mono_opcodes [op].flow_type != MONO_FLOW_RETURN) {
				all = TRUE;
				WJ_EH_FOR_SUCC ((guint32) o, t, { any = TRUE; if (!(st [t] & THROWS)) all = FALSE; });
				all = all && any;
			}
			if (all) {
				st [o] |= THROWS;
				changed = TRUE;
			}
		}
		if (!changed)
			break;
	}
	/* the count, and the cold map */
	for (const unsigned char *ip = code; ok && ip < code + size;) {
		const unsigned char *p = ip;
		MonoOpcodeEnum op;
		int n = mono_opcode_value_and_size (&p, code + size, &op);
		guint32 o = (guint32) (ip - code), next = o + (guint32) n;
		gboolean pad = op == MONO_CEE_NOP;
		if (!pad && mono_opcodes [op].flow_type == MONO_FLOW_BRANCH) {
			guint32 tgt = 0;
			WJ_EH_FOR_SUCC (o, t, tgt = t);
			pad = tgt == next;
		}
		if ((st [o] & (NORMAL | THROWS)) == NORMAL && !pad)
			hot += (guint32) n;
		if (cold && !(st [o] & NORMAL))
			memset (cold + o, 1, n);
		ip += n;
	}
#undef WJ_EH_REACH
#undef WJ_EH_FOR_SUCC
	g_free (work);
	g_free (st);
	if (!ok) {
		if (cold)
			memset (cold, 0, size);
		return size;
	}
	return hot;
}
#endif

/* An inlinee whose clauses inline_method admitted: check their shape, then make it an instance -- clone cfg->header
 * (once), append its clauses at EH positions, and make it the method being imported. FALSE (counted) refuses it. */
static gboolean
wj_eh_inst_begin (MonoCompile *cfg, MonoMethod *method, MonoMethodHeader *header)
{
#ifdef HOST_BROWSER
	extern int mono_wasm_jit_eh_inline, mono_wasm_jit_eh_inline_maxcl;
	guint n = header->num_clauses;

	/* the kinds the knob admits (never a filter: the emitter has none), resolved catch classes, clauses inside the
	 * code, nested or disjoint, and no finally/fault try inside a finally/fault handler (the emitter's one
	 * finally_ind would make it bail the ROOT) */
	for (guint i = 0; i < n; ++i) {
		MonoExceptionClause *c = &header->clauses [i];
		gboolean fin = c->flags == MONO_EXCEPTION_CLAUSE_FINALLY || c->flags == MONO_EXCEPTION_CLAUSE_FAULT;
		if (c->flags == MONO_EXCEPTION_CLAUSE_NONE ? !(mono_wasm_jit_eh_inline & 2) : !fin || !(mono_wasm_jit_eh_inline & 1)) {
			mono_wasm_jit_count (WJC_EHINL_REFUSED_KIND);
			return FALSE;
		}
		if (c->flags == MONO_EXCEPTION_CLAUSE_NONE && !c->data.catch_class) {
			mono_wasm_jit_count (WJC_EHINL_REFUSED_CLASS);
			return FALSE;
		}
		if (c->try_offset + c->try_len > header->code_size || c->handler_offset + c->handler_len > header->code_size) {
			mono_wasm_jit_count (WJC_EHINL_REFUSED_NEST);
			return FALSE;
		}
		for (guint j = 0; j < n; ++j) {
			MonoExceptionClause *d = &header->clauses [j];
			guint32 cs = c->try_offset, ce = cs + c->try_len, ds = d->try_offset, de = ds + d->try_len;
			if (j == i)
				continue;
			if (!(ce <= ds || de <= cs) && !((cs <= ds && de <= ce) || (ds <= cs && ce <= de))) {
				mono_wasm_jit_count (WJC_EHINL_REFUSED_NEST);
				return FALSE;
			}
			if (fin && (d->flags == MONO_EXCEPTION_CLAUSE_FINALLY || d->flags == MONO_EXCEPTION_CLAUSE_FAULT) &&
			    MONO_OFFSET_IN_HANDLER (d, c->try_offset)) {
				mono_wasm_jit_count (WJC_EHINL_REFUSED_NEST);
				return FALSE;
			}
		}
	}
	/* inside a handler: its code would run under a clause whose handler is executing -- a second finally_ind user, or
	 * a try nested in a catch the liveness pass does not see as nested (RyuJIT refuses catch and filter sites too) */
	if (cfg->wasm_eh_in_handler) {
		mono_wasm_jit_count (WJC_EHINL_REFUSED_SITE);
		return FALSE;
	}
	if ((int) (cfg->header->num_clauses + n) > mono_wasm_jit_eh_inline_maxcl) {
		mono_wasm_jit_count (WJC_EHINL_REFUSED_CAP);
		return FALSE;
	}
	extern gboolean mono_wasm_jit_eh_inline_listed (MonoMethod *method);
	if (cfg->gshared || cfg->method->wrapper_type != MONO_WRAPPER_NONE || method->wrapper_type != MONO_WRAPPER_NONE ||
	    (cfg->wasm_eh_root_nclauses == 0 && !(mono_wasm_jit_eh_inline & 4)) || !mono_wasm_jit_eh_inline_listed (method)) {
		mono_wasm_jit_count (WJC_EHINL_REFUSED_OTHER);
		return FALSE;
	}
	/* bit 256: the FIRST instance of a root without clauses makes it an EH root, which pays the R353 record on every
	 * activation; the callee's own activations pay it too, and inlining removes theirs. So only at a site the profile
	 * puts at >= EH_INLINE_ROOT_PCT calls per 100 root entries (cfg->wasm_eh_ctx: inline_method set it to this site's
	 * EH frequency, which continues through guarded inlines; -1 = unknown, refused). The root's BB_ILOFS stores still
	 * grow with its body. */
	if ((mono_wasm_jit_eh_inline & 256) && cfg->wasm_eh_root_nclauses == 0 && cfg->wasm_eh_ninst <= 1) {
		extern int mono_wasm_jit_eh_inline_root_pct;
		if (cfg->wasm_eh_ctx < 0 || cfg->wasm_eh_ctx * 100.0 < (double) mono_wasm_jit_eh_inline_root_pct) {
			mono_wasm_jit_count (WJC_EHINL_ROOT_COLD);
			return FALSE;
		}
		mono_wasm_jit_count (WJC_EHINL_ROOT_HOT);
	}

	/* clone cfg->header once, so its clause array can grow; mono_destroy_compile frees the original */
	if (!cfg->wasm_eh_orig_header) {
		MonoMethodHeader *o = cfg->header;
		gsize sz = MONO_SIZEOF_METHOD_HEADER + o->num_locals * sizeof (MonoType *);
		MonoMethodHeader *h = (MonoMethodHeader *) mono_mempool_alloc0 (cfg->mempool, sz);
		memcpy (h, o, sz);
		h->is_transient = FALSE;
		cfg->wasm_eh_orig_header = o;
		cfg->header = h;
	}
	MonoMethodHeader *h = cfg->header;
	guint old = h->num_clauses;
	MonoExceptionClause *cl = (MonoExceptionClause *) mono_mempool_alloc0 (cfg->mempool, sizeof (MonoExceptionClause) * (old + n));
	if (old)
		memcpy (cl, h->clauses, sizeof (MonoExceptionClause) * old);
	if (cfg->wasm_eh_ninst + 1 >= cfg->wasm_eh_inst_cap) {
		int cap = cfg->wasm_eh_inst_cap ? cfg->wasm_eh_inst_cap * 2 : 8;
		WjEhInst *a = (WjEhInst *) mono_mempool_alloc0 (cfg->mempool, sizeof (WjEhInst) * cap);
		if (cfg->wasm_eh_ninst)
			memcpy (a, cfg->wasm_eh_inst, sizeof (WjEhInst) * cfg->wasm_eh_ninst);
		cfg->wasm_eh_inst = a;
		cfg->wasm_eh_inst_cap = cap;
	}
	if (cfg->wasm_eh_ninst == 0)
		cfg->wasm_eh_ninst = 1;   /* index 0 stands for the root */
	WjEhInst *k = &cfg->wasm_eh_inst [cfg->wasm_eh_ninst];
	memset (k, 0, sizeof (*k));
	k->base = cfg->wasm_eh_next_base;
	k->size = (gint32) header->code_size;
	k->parent_pos = cfg->wasm_eh_pos;
	k->first = (gint32) old;
	k->n = (gint32) n;
	k->local = (MonoExceptionClause *) mono_mempool_alloc0 (cfg->mempool, sizeof (MonoExceptionClause) * n);
	memcpy (k->local, header->clauses, sizeof (MonoExceptionClause) * n);
	k->handler_bb = (MonoBasicBlock **) mono_mempool_alloc0 (cfg->mempool, sizeof (MonoBasicBlock *) * n);
	if ((mono_wasm_jit_eh_inline & 128) && header->code_size <= WJ_EH_HOT_SCAN_MAX) {
		k->cold = (guint8 *) mono_mempool_alloc0 (cfg->mempool, header->code_size);
		wj_il_eh_hot_size (header->code, header->code_size, header->clauses, n, k->cold);
	}
	for (guint i = 0; i < n; ++i) {
		cl [old + i] = header->clauses [i];
		cl [old + i].try_offset += (guint32) k->base;
		cl [old + i].handler_offset += (guint32) k->base;
	}
	h->clauses = cl;
	h->num_clauses = old + n;
	{
		gboolean *dead = (gboolean *) mono_mempool_alloc0 (cfg->mempool, sizeof (gboolean) * (old + n));
		if (cfg->clause_is_dead && old)
			memcpy (dead, cfg->clause_is_dead, sizeof (gboolean) * old);
		cfg->clause_is_dead = dead;
	}
	if (!cfg->exvars)
		cfg->exvars = g_hash_table_new (NULL, NULL);
	if (!cfg->spvars)
		cfg->spvars = g_hash_table_new (NULL, NULL);
	cfg->wasm_eh_next_base += (gint32) header->code_size;
	cfg->wasm_eh_base = k->base;
	cfg->wasm_eh_first = (gint32) old;
	cfg->wasm_eh_cur = cfg->wasm_eh_ninst;
	cfg->wasm_eh_ninst++;
	return TRUE;
#else
	return FALSE;
#endif
}

/*
 * Return the index of the innermost finally/fault clause whose handler contains
 * OFFSET, or -1 if there is none. The clauses are ordered from inner to outer,
 * so the first match is the innermost one.
 */
static int
ip_get_finally_clause_index (MonoCompile *cfg, int offset)
{
	MonoMethodHeader *header = cfg->header;
	MonoExceptionClause *clause;
	guint e1_n, e1_first;
	MonoMethodHeader *e1_h = wj_eh_cur_clauses (cfg, &e1_n, &e1_first);

	if (e1_h) {   /* E1: the method being imported, at its own IL offsets; the index is into cfg->header */
		for (guint i = 0; i < e1_n; ++i) {
			clause = &e1_h->clauses [i];
			if ((clause->flags == MONO_EXCEPTION_CLAUSE_FINALLY || clause->flags == MONO_EXCEPTION_CLAUSE_FAULT) &&
			    MONO_OFFSET_IN_HANDLER (clause, GINT_TO_UINT32 (offset)))
				return GUINT_TO_INT (e1_first + i);
		}
		return -1;
	}
	for (guint i = 0; i < header->num_clauses; ++i) {
		clause = &header->clauses [i];
		if (clause->flags != MONO_EXCEPTION_CLAUSE_FINALLY && clause->flags != MONO_EXCEPTION_CLAUSE_FAULT)
			continue;

		if (MONO_OFFSET_IN_HANDLER (clause, GINT_TO_UINT32(offset)))
			return GUINT_TO_INT (i);
	}
	return -1;
}

/* Find clauses between ip and target, from inner to outer */
static GList*
mono_find_leave_clauses (MonoCompile *cfg, guchar *ip, guchar *target)
{
	MonoMethodHeader *header = cfg->header;
	MonoExceptionClause *clause;
	GList *res = NULL;
	guint n = header->num_clauses, first = 0;
	guint e1_n, e1_first;
	MonoMethodHeader *e1_h = wj_eh_cur_clauses (cfg, &e1_n, &e1_first);

	if (e1_h) {   /* E1: the method being imported, at its own IL offsets; indices into cfg->header */
		header = e1_h;
		n = e1_n;
		first = e1_first;
	}
	for (guint i = 0; i < n; ++i) {
		clause = &header->clauses [i];
		if (MONO_OFFSET_IN_CLAUSE (clause, GPTRDIFF_TO_UINT32(ip - header->code)) &&
		    (!MONO_OFFSET_IN_CLAUSE (clause, GPTRDIFF_TO_UINT32(target - header->code)))) {
			MonoLeaveClause *leave = mono_mempool_alloc0 (cfg->mempool, sizeof (MonoLeaveClause));
			leave->index = first + i;
			leave->clause = clause;

			res = g_list_append_mempool (cfg->mempool, res, leave);
		}
	}
	return res;
}

static void
mono_create_spvar_for_region (MonoCompile *cfg, int region)
{
	MonoInst *var;

	var = (MonoInst *)g_hash_table_lookup (cfg->spvars, GINT_TO_POINTER (region));
	if (var)
		return;

	var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
	/* prevent it from being register allocated */
	var->flags |= MONO_INST_VOLATILE;

	g_hash_table_insert (cfg->spvars, GINT_TO_POINTER (region), var);
}

MonoInst *
mono_find_exvar_for_offset (MonoCompile *cfg, int offset)
{
	return (MonoInst *)g_hash_table_lookup (cfg->exvars, GINT_TO_POINTER (offset));
}

static MonoInst*
mono_create_exvar_for_offset (MonoCompile *cfg, int offset)
{
	MonoInst *var;

	var = (MonoInst *)g_hash_table_lookup (cfg->exvars, GINT_TO_POINTER (offset));
	if (var)
		return var;

	var = mono_compile_create_var (cfg, mono_get_object_type (), OP_LOCAL);
	/* prevent it from being register allocated */
	var->flags |= MONO_INST_VOLATILE;

	g_hash_table_insert (cfg->exvars, GINT_TO_POINTER (offset), var);

	return var;
}

/*
 * Returns the type used in the eval stack when @type is loaded.
 * FIXME: return a MonoType/MonoClass for the byref and VALUETYPE cases.
 */
void
mini_type_to_eval_stack_type (MonoCompile *cfg, MonoType *type, MonoInst *inst)
{
	MonoClass *klass;

	type = mini_get_underlying_type (type);
	inst->klass = klass = mono_class_from_mono_type_internal (type);
	if (m_type_is_byref (type)) {
		inst->type = STACK_MP;
		return;
	}

handle_enum:
	switch (type->type) {
	case MONO_TYPE_VOID:
		inst->type = STACK_INV;
		return;
	case MONO_TYPE_I1:
	case MONO_TYPE_U1:
	case MONO_TYPE_I2:
	case MONO_TYPE_U2:
	case MONO_TYPE_I4:
	case MONO_TYPE_U4:
		inst->type = STACK_I4;
		return;
	case MONO_TYPE_I:
	case MONO_TYPE_U:
	case MONO_TYPE_PTR:
	case MONO_TYPE_FNPTR:
		inst->type = STACK_PTR;
		return;
	case MONO_TYPE_CLASS:
	case MONO_TYPE_STRING:
	case MONO_TYPE_OBJECT:
	case MONO_TYPE_SZARRAY:
	case MONO_TYPE_ARRAY:
		inst->type = STACK_OBJ;
		return;
	case MONO_TYPE_I8:
	case MONO_TYPE_U8:
		inst->type = STACK_I8;
		return;
	case MONO_TYPE_R4:
		inst->type = GINT_TO_UINT8 (cfg->r4_stack_type);
		break;
	case MONO_TYPE_R8:
		inst->type = STACK_R8;
		return;
	case MONO_TYPE_VALUETYPE:
		if (m_class_is_enumtype (m_type_data_get_klass_unchecked (type))) {
			type = mono_class_enum_basetype_internal (m_type_data_get_klass_unchecked (type));
			goto handle_enum;
		} else {
			inst->klass = klass;
			inst->type = STACK_VTYPE;
			return;
		}
	case MONO_TYPE_TYPEDBYREF:
		inst->klass = mono_defaults.typed_reference_class;
		inst->type = STACK_VTYPE;
		return;
	case MONO_TYPE_GENERICINST:
		type = m_class_get_byval_arg (m_type_data_get_generic_class_unchecked (type)->container_class);
		goto handle_enum;
	case MONO_TYPE_VAR:
	case MONO_TYPE_MVAR:
		g_assert (cfg->gshared);
		if (mini_is_gsharedvt_type (type)) {
			g_assert (cfg->gsharedvt);
			inst->type = STACK_VTYPE;
		} else {
			mini_type_to_eval_stack_type (cfg, mini_get_underlying_type (type), inst);
		}
		return;
	default:
		g_error ("unknown type 0x%02x in eval stack type", type->type);
	}
}

/*
 * The following tables are used to quickly validate the IL code in type_from_op ().
 */
#define IF_P8(v) (SIZEOF_VOID_P == 8 ? v : STACK_INV)
#define IF_P8_I8 IF_P8(STACK_I8)
#define IF_P8_PTR IF_P8(STACK_PTR)

static const char
bin_num_table [STACK_MAX] [STACK_MAX] = {
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_I4,  IF_P8_I8,  STACK_PTR, STACK_INV, STACK_MP,  STACK_INV, STACK_INV},
	{STACK_INV, IF_P8_I8,  STACK_I8,  IF_P8_PTR, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_PTR, IF_P8_PTR, STACK_PTR, STACK_INV, STACK_MP,  STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_R8,  STACK_INV, STACK_INV, STACK_INV, STACK_R8},
	{STACK_INV, STACK_MP,  STACK_INV, STACK_MP,  STACK_INV, STACK_PTR, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_R8, STACK_INV, STACK_INV, STACK_INV, STACK_R4}
};

static const char
neg_table [] = {
	STACK_INV, STACK_I4, STACK_I8, STACK_PTR, STACK_R8, STACK_INV, STACK_INV, STACK_INV, STACK_R4
};

/* reduce the size of this table */
static const char
bin_int_table [STACK_MAX] [STACK_MAX] = {
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_I4,  IF_P8_I8,  STACK_PTR, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, IF_P8_I8,  STACK_I8,  IF_P8_PTR, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_PTR, IF_P8_PTR, STACK_PTR, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV}
};

#define P1 (SIZEOF_VOID_P == 8)
static const char
bin_comp_table [STACK_MAX] [STACK_MAX] = {
/*	Inv i  L  p  F  &  O  vt r4 */
	{0},
	{0, 1, 0, 1, 0, 0, 0, 0}, /* i, int32 */
	{0, 0, 1,P1, 0, 0, 0, 0}, /* L, int64 */
	{0, 1,P1, 1, 0, 2, 4, 0}, /* p, ptr */
	{0, 0, 0, 0, 1, 0, 0, 0, 1}, /* F, R8 */
	{0, 0, 0, 2, 0, 1, 0, 0}, /* &, managed pointer */
	{0, 0, 0, 4, 0, 0, 3, 0}, /* O, reference */
	{0, 0, 0, 0, 0, 0, 0, 0}, /* vt value type */
	{0, 0, 0, 0, 1, 0, 0, 0, 1}, /* r, r4 */
};
#undef P1

/* reduce the size of this table */
static const char
shift_table [STACK_MAX] [STACK_MAX] = {
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_I4,  STACK_INV, STACK_I4,  STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_I8,  STACK_INV, STACK_I8,  STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_PTR, STACK_INV, STACK_PTR, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV},
	{STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV, STACK_INV}
};

/*
 * Tables to map from the non-specific opcode to the matching
 * type-specific opcode.
 */
/* handles from CEE_ADD to CEE_SHR_UN (CEE_REM_UN for floats) */
static const guint16
binops_op_map [STACK_MAX] = {
	0, OP_IADD-CEE_ADD, OP_LADD-CEE_ADD, OP_PADD-CEE_ADD, OP_FADD-CEE_ADD, OP_PADD-CEE_ADD, 0, 0, OP_RADD-CEE_ADD
};

/* handles from CEE_NEG to CEE_CONV_U8 */
static const guint16
unops_op_map [STACK_MAX] = {
	0, OP_INEG-CEE_NEG, OP_LNEG-CEE_NEG, OP_PNEG-CEE_NEG, OP_FNEG-CEE_NEG, OP_PNEG-CEE_NEG, 0, 0, OP_RNEG-CEE_NEG
};

/* handles from CEE_CONV_U2 to CEE_SUB_OVF_UN */
static const guint16
ovfops_op_map [STACK_MAX] = {
	0, OP_ICONV_TO_U2-CEE_CONV_U2, OP_LCONV_TO_U2-CEE_CONV_U2, OP_PCONV_TO_U2-CEE_CONV_U2, OP_FCONV_TO_U2-CEE_CONV_U2, OP_PCONV_TO_U2-CEE_CONV_U2, OP_PCONV_TO_U2-CEE_CONV_U2, 0, OP_RCONV_TO_U2-CEE_CONV_U2
};

/* handles from CEE_CONV_OVF_I1_UN to CEE_CONV_OVF_U_UN */
static const guint16
ovf2ops_op_map [STACK_MAX] = {
	0, OP_ICONV_TO_OVF_I1_UN-CEE_CONV_OVF_I1_UN, OP_LCONV_TO_OVF_I1_UN-CEE_CONV_OVF_I1_UN, OP_PCONV_TO_OVF_I1_UN-CEE_CONV_OVF_I1_UN, OP_FCONV_TO_OVF_I1_UN-CEE_CONV_OVF_I1_UN, OP_PCONV_TO_OVF_I1_UN-CEE_CONV_OVF_I1_UN, 0, 0, OP_RCONV_TO_OVF_I1_UN-CEE_CONV_OVF_I1_UN
};

/* handles from CEE_CONV_OVF_I1 to CEE_CONV_OVF_U8 */
static const guint16
ovf3ops_op_map [STACK_MAX] = {
	0, OP_ICONV_TO_OVF_I1-CEE_CONV_OVF_I1, OP_LCONV_TO_OVF_I1-CEE_CONV_OVF_I1, OP_PCONV_TO_OVF_I1-CEE_CONV_OVF_I1, OP_FCONV_TO_OVF_I1-CEE_CONV_OVF_I1, OP_PCONV_TO_OVF_I1-CEE_CONV_OVF_I1, 0, 0, OP_RCONV_TO_OVF_I1-CEE_CONV_OVF_I1
};

/* handles from CEE_BEQ to CEE_BLT_UN */
static const guint16
beqops_op_map [STACK_MAX] = {
	0, OP_IBEQ-CEE_BEQ, OP_LBEQ-CEE_BEQ, OP_PBEQ-CEE_BEQ, OP_FBEQ-CEE_BEQ, OP_PBEQ-CEE_BEQ, OP_PBEQ-CEE_BEQ, 0, OP_FBEQ-CEE_BEQ
};

/* handles from CEE_CEQ to CEE_CLT_UN */
static const guint16
ceqops_op_map [STACK_MAX] = {
	0, OP_ICEQ-OP_CEQ, OP_LCEQ-OP_CEQ, OP_PCEQ-OP_CEQ, OP_FCEQ-OP_CEQ, OP_PCEQ-OP_CEQ, OP_PCEQ-OP_CEQ, 0, OP_RCEQ-OP_CEQ
};

/*
 * Sets ins->type (the type on the eval stack) according to the
 * type of the opcode and the arguments to it.
 * Invalid IL code is marked by setting ins->type to the invalid value STACK_INV.
 *
 * FIXME: this function sets ins->type unconditionally in some cases, but
 * it should set it to invalid for some types (a conv.x on an object)
 */
static void
type_from_op (MonoCompile *cfg, MonoInst *ins, MonoInst *src1, MonoInst *src2)
{
	switch (ins->opcode) {
	/* binops */
	case MONO_CEE_ADD:
	case MONO_CEE_SUB:
	case MONO_CEE_MUL:
	case MONO_CEE_DIV:
	case MONO_CEE_REM:
		/* FIXME: check unverifiable args for STACK_MP */
		ins->type = bin_num_table [src1->type] [src2->type];
		ins->opcode += binops_op_map [ins->type];
		break;
	case MONO_CEE_DIV_UN:
	case MONO_CEE_REM_UN:
	case MONO_CEE_AND:
	case MONO_CEE_OR:
	case MONO_CEE_XOR:
		ins->type = bin_int_table [src1->type] [src2->type];
		ins->opcode += binops_op_map [ins->type];
		break;
	case MONO_CEE_SHL:
	case MONO_CEE_SHR:
	case MONO_CEE_SHR_UN:
		ins->type = shift_table [src1->type] [src2->type];
		ins->opcode += binops_op_map [ins->type];
		break;
	case OP_COMPARE:
	case OP_LCOMPARE:
	case OP_ICOMPARE:
		ins->type = bin_comp_table [src1->type] [src2->type] ? STACK_I4: STACK_INV;
		if ((src1->type == STACK_I8) || ((TARGET_SIZEOF_VOID_P == 8) && ((src1->type == STACK_PTR) || (src1->type == STACK_OBJ) || (src1->type == STACK_MP))))
			ins->opcode = OP_LCOMPARE;
		else if (src1->type == STACK_R4)
			ins->opcode = OP_RCOMPARE;
		else if (src1->type == STACK_R8)
			ins->opcode = OP_FCOMPARE;
		else
			ins->opcode = OP_ICOMPARE;
		break;
	case OP_ICOMPARE_IMM:
		ins->type = bin_comp_table [src1->type] [src1->type] ? STACK_I4 : STACK_INV;
		if ((src1->type == STACK_I8) || ((TARGET_SIZEOF_VOID_P == 8) && ((src1->type == STACK_PTR) || (src1->type == STACK_OBJ) || (src1->type == STACK_MP))))
			ins->opcode = OP_LCOMPARE_IMM;
		break;
	case MONO_CEE_BEQ:
	case MONO_CEE_BGE:
	case MONO_CEE_BGT:
	case MONO_CEE_BLE:
	case MONO_CEE_BLT:
	case MONO_CEE_BNE_UN:
	case MONO_CEE_BGE_UN:
	case MONO_CEE_BGT_UN:
	case MONO_CEE_BLE_UN:
	case MONO_CEE_BLT_UN:
		ins->opcode += beqops_op_map [src1->type];
		break;
	case OP_CEQ:
		ins->type = bin_comp_table [src1->type] [src2->type] ? STACK_I4: STACK_INV;
		ins->opcode += ceqops_op_map [src1->type];
		break;
	case OP_CGT:
	case OP_CGT_UN:
	case OP_CLT:
	case OP_CLT_UN:
		ins->type = (bin_comp_table [src1->type] [src2->type] & 1) ? STACK_I4: STACK_INV;
		ins->opcode += ceqops_op_map [src1->type];
		break;
	/* unops */
	case MONO_CEE_NEG:
		ins->type = neg_table [src1->type];
		ins->opcode += unops_op_map [ins->type];
		break;
	case MONO_CEE_NOT:
		if (src1->type >= STACK_I4 && src1->type <= STACK_PTR)
			ins->type = src1->type;
		else
			ins->type = STACK_INV;
		ins->opcode += unops_op_map [ins->type];
		break;
	case MONO_CEE_CONV_I1:
	case MONO_CEE_CONV_I2:
	case MONO_CEE_CONV_I4:
	case MONO_CEE_CONV_U4:
		ins->type = STACK_I4;
		ins->opcode += unops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_R_UN:
		ins->type = STACK_R8;
		switch (src1->type) {
		case STACK_I4:
#if TARGET_SIZEOF_VOID_P == 4
		case STACK_PTR:
#endif
			ins->opcode = OP_ICONV_TO_R_UN;
			break;
		case STACK_I8:
#if TARGET_SIZEOF_VOID_P == 8
		case STACK_PTR:
#endif
			ins->opcode = OP_LCONV_TO_R_UN;
			break;
		case STACK_R4:
			ins->opcode = OP_RCONV_TO_R8;
			break;
		case STACK_R8:
			ins->opcode = OP_FMOVE;
			break;
		}
		break;
	case MONO_CEE_CONV_OVF_I1:
	case MONO_CEE_CONV_OVF_U1:
	case MONO_CEE_CONV_OVF_I2:
	case MONO_CEE_CONV_OVF_U2:
	case MONO_CEE_CONV_OVF_I4:
	case MONO_CEE_CONV_OVF_U4:
		ins->type = STACK_I4;
		ins->opcode += ovf3ops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_OVF_I_UN:
	case MONO_CEE_CONV_OVF_U_UN:
		ins->type = STACK_PTR;
		ins->opcode += ovf2ops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_OVF_I1_UN:
	case MONO_CEE_CONV_OVF_I2_UN:
	case MONO_CEE_CONV_OVF_I4_UN:
	case MONO_CEE_CONV_OVF_U1_UN:
	case MONO_CEE_CONV_OVF_U2_UN:
	case MONO_CEE_CONV_OVF_U4_UN:
		ins->type = STACK_I4;
		ins->opcode += ovf2ops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_U:
		ins->type = STACK_PTR;
		switch (src1->type) {
		case STACK_I4:
			ins->opcode = OP_ICONV_TO_U;
			break;
		case STACK_PTR:
		case STACK_MP:
		case STACK_OBJ:
#if TARGET_SIZEOF_VOID_P == 8
			ins->opcode = OP_LCONV_TO_U;
#else
			ins->opcode = OP_MOVE;
#endif
			break;
		case STACK_I8:
			ins->opcode = OP_LCONV_TO_U;
			break;
		case STACK_R8:
			if (TARGET_SIZEOF_VOID_P == 8)
				ins->opcode = OP_FCONV_TO_U8;
			else
				ins->opcode = OP_FCONV_TO_U4;
			break;
		case STACK_R4:
			if (TARGET_SIZEOF_VOID_P == 8)
				ins->opcode = OP_RCONV_TO_U8;
			else
				ins->opcode = OP_RCONV_TO_U4;
			break;
		}
		break;
	case MONO_CEE_CONV_I8:
	case MONO_CEE_CONV_U8:
		ins->type = STACK_I8;
		ins->opcode += unops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_OVF_I8:
	case MONO_CEE_CONV_OVF_U8:
		ins->type = STACK_I8;
		ins->opcode += ovf3ops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_OVF_U8_UN:
	case MONO_CEE_CONV_OVF_I8_UN:
		ins->type = STACK_I8;
		ins->opcode += ovf2ops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_R4:
		ins->type = GINT_TO_UINT8 (cfg->r4_stack_type);
		ins->opcode += unops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_R8:
		ins->type = STACK_R8;
		ins->opcode += unops_op_map [src1->type];
		break;
	case OP_CKFINITE:
		ins->type = STACK_R8;
		break;
	case MONO_CEE_CONV_U2:
	case MONO_CEE_CONV_U1:
		ins->type = STACK_I4;
		ins->opcode += ovfops_op_map [src1->type];
		break;
	case MONO_CEE_CONV_I:
	case MONO_CEE_CONV_OVF_I:
	case MONO_CEE_CONV_OVF_U:
		ins->type = STACK_PTR;
		ins->opcode += ovfops_op_map [src1->type];

		switch (ins->opcode) {
		case OP_FCONV_TO_I:
			ins->opcode = TARGET_SIZEOF_VOID_P == 4 ? OP_FCONV_TO_I4 : OP_FCONV_TO_I8;
			break;
		case OP_RCONV_TO_I:
			ins->opcode = TARGET_SIZEOF_VOID_P == 4 ? OP_RCONV_TO_I4 : OP_RCONV_TO_I8;
			break;
		default:
			break;
		}
		break;
	case MONO_CEE_ADD_OVF:
	case MONO_CEE_ADD_OVF_UN:
	case MONO_CEE_MUL_OVF:
	case MONO_CEE_MUL_OVF_UN:
	case MONO_CEE_SUB_OVF:
	case MONO_CEE_SUB_OVF_UN:
		ins->type = bin_num_table [src1->type] [src2->type];
		ins->opcode += ovfops_op_map [src1->type];
		if (ins->type == STACK_R8)
			ins->type = STACK_INV;
		break;
	case OP_LOAD_MEMBASE:
		ins->type = STACK_PTR;
		break;
	case OP_LOADI1_MEMBASE:
	case OP_LOADU1_MEMBASE:
	case OP_LOADI2_MEMBASE:
	case OP_LOADU2_MEMBASE:
	case OP_LOADI4_MEMBASE:
	case OP_LOADU4_MEMBASE:
		ins->type = STACK_PTR;
		break;
	case OP_LOADI8_MEMBASE:
		ins->type = STACK_I8;
		break;
	case OP_LOADR4_MEMBASE:
		ins->type = GINT_TO_UINT8 (cfg->r4_stack_type);
		break;
	case OP_LOADR8_MEMBASE:
		ins->type = STACK_R8;
		break;
	default:
		g_error ("opcode 0x%04x not handled in type from op", ins->opcode);
		break;
	}

	if (ins->type == STACK_MP) {
		if (src1->type == STACK_MP)
			ins->klass = src1->klass;
		else
			ins->klass = mono_defaults.object_class;
	}
}

void
mini_type_from_op (MonoCompile *cfg, MonoInst *ins, MonoInst *src1, MonoInst *src2)
{
	type_from_op (cfg, ins, src1, src2);
}

static MonoClass*
ldind_to_type (int op)
{
	switch (op) {
	case MONO_CEE_LDIND_I1: return mono_defaults.sbyte_class;
	case MONO_CEE_LDIND_U1: return mono_defaults.byte_class;
	case MONO_CEE_LDIND_I2: return mono_defaults.int16_class;
	case MONO_CEE_LDIND_U2: return mono_defaults.uint16_class;
	case MONO_CEE_LDIND_I4: return mono_defaults.int32_class;
	case MONO_CEE_LDIND_U4: return mono_defaults.uint32_class;
	case MONO_CEE_LDIND_I8: return mono_defaults.int64_class;
	case MONO_CEE_LDIND_I: return mono_defaults.int_class;
	case MONO_CEE_LDIND_R4: return mono_defaults.single_class;
	case MONO_CEE_LDIND_R8: return mono_defaults.double_class;
	case MONO_CEE_LDIND_REF:return mono_defaults.object_class; //FIXME we should try to return a more specific type
	default: g_error ("Unknown ldind type %d", op);
	}
}

static MonoClass*
stind_to_type (int op)
{
	switch (op) {
	case MONO_CEE_STIND_I1: return mono_defaults.sbyte_class;
	case MONO_CEE_STIND_I2: return mono_defaults.int16_class;
	case MONO_CEE_STIND_I4: return mono_defaults.int32_class;
	case MONO_CEE_STIND_I8: return mono_defaults.int64_class;
	case MONO_CEE_STIND_I: return mono_defaults.int_class;
	case MONO_CEE_STIND_R4: return mono_defaults.single_class;
	case MONO_CEE_STIND_R8: return mono_defaults.double_class;
	case MONO_CEE_STIND_REF: return mono_defaults.object_class;
	default: g_error ("Unknown stind type %d", op);
	}
}

#if 0

static const char
param_table [STACK_MAX] [STACK_MAX] = {
	{0},
};

static int
check_values_to_signature (MonoInst *args, MonoType *this_ins, MonoMethodSignature *sig)
{
	int i;

	if (sig->hasthis) {
		switch (args->type) {
		case STACK_I4:
		case STACK_I8:
		case STACK_R8:
		case STACK_VTYPE:
		case STACK_INV:
			return 0;
		}
		args++;
	}
	for (i = 0; i < sig->param_count; ++i) {
		switch (args [i].type) {
		case STACK_INV:
			return 0;
		case STACK_MP:
			if (m_type_is_byref (!sig->params [i]))
				return 0;
			continue;
		case STACK_OBJ:
			if (m_type_is_byref (sig->params [i]))
				return 0;
			switch (m_type_is_byref (sig->params [i])) {
			case MONO_TYPE_CLASS:
			case MONO_TYPE_STRING:
			case MONO_TYPE_OBJECT:
			case MONO_TYPE_SZARRAY:
			case MONO_TYPE_ARRAY:
				break;
			default:
				return 0;
			}
			continue;
		case STACK_R8:
			if (m_type_is_byref (sig->params [i]))
				return 0;
			if (sig->params [i]->type != MONO_TYPE_R4 && sig->params [i]->type != MONO_TYPE_R8)
				return 0;
			continue;
		case STACK_PTR:
		case STACK_I4:
		case STACK_I8:
		case STACK_VTYPE:
			break;
		}
		/*if (!param_table [args [i].type] [sig->params [i]->type])
			return 0;*/
	}
	return 1;
}
#endif

/*
 * The got_var contains the address of the Global Offset Table when AOT
 * compiling.
 */
MonoInst *
mono_get_got_var (MonoCompile *cfg)
{
	if (!cfg->compile_aot || !cfg->backend->need_got_var || cfg->llvm_only)
		return NULL;
	if (!cfg->got_var) {
		cfg->got_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
	}
	return cfg->got_var;
}

static void
mono_create_rgctx_var (MonoCompile *cfg)
{
	if (!cfg->rgctx_var) {
		cfg->rgctx_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
		/* force the var to be stack allocated */
		if (!COMPILE_LLVM (cfg))
			cfg->rgctx_var->flags |= MONO_INST_VOLATILE;
		if (cfg->verbose_level > 2) {
			printf ("\trgctx : ");
			mono_print_ins (cfg->rgctx_var);
		}
	}
}

static MonoInst *
mono_get_mrgctx_var (MonoCompile *cfg)
{
	g_assert (cfg->gshared);

	mono_create_rgctx_var (cfg);

	return cfg->rgctx_var;
}

static MonoInst *
mono_get_vtable_var (MonoCompile *cfg)
{
	g_assert (cfg->gshared);

	/* The mrgctx and the vtable are stored in the same var */
	mono_create_rgctx_var (cfg);

	return cfg->rgctx_var;
}

static MonoType*
type_from_stack_type (MonoInst *ins) {
	switch (ins->type) {
	case STACK_I4: return mono_get_int32_type ();
	case STACK_I8: return m_class_get_byval_arg (mono_defaults.int64_class);
	case STACK_PTR: return mono_get_int_type ();
	case STACK_R4: return m_class_get_byval_arg (mono_defaults.single_class);
	case STACK_R8: return m_class_get_byval_arg (mono_defaults.double_class);
	case STACK_MP:
		return m_class_get_this_arg (ins->klass);
	case STACK_OBJ: return mono_get_object_type ();
	case STACK_VTYPE: return m_class_get_byval_arg (ins->klass);
	default:
		g_error ("stack type %d to monotype not handled\n", ins->type);
	}
	return NULL;
}

MonoStackType
mini_type_to_stack_type (MonoCompile *cfg, MonoType *t)
{
	t = mini_type_get_underlying_type (t);
	switch (t->type) {
	case MONO_TYPE_I1:
	case MONO_TYPE_U1:
	case MONO_TYPE_I2:
	case MONO_TYPE_U2:
	case MONO_TYPE_I4:
	case MONO_TYPE_U4:
		return STACK_I4;
	case MONO_TYPE_I:
	case MONO_TYPE_U:
	case MONO_TYPE_PTR:
	case MONO_TYPE_FNPTR:
		return STACK_PTR;
	case MONO_TYPE_CLASS:
	case MONO_TYPE_STRING:
	case MONO_TYPE_OBJECT:
	case MONO_TYPE_SZARRAY:
	case MONO_TYPE_ARRAY:
		return STACK_OBJ;
	case MONO_TYPE_I8:
	case MONO_TYPE_U8:
		return STACK_I8;
	case MONO_TYPE_R4:
		return (MonoStackType)cfg->r4_stack_type;
	case MONO_TYPE_R8:
		return STACK_R8;
	case MONO_TYPE_VALUETYPE:
	case MONO_TYPE_TYPEDBYREF:
		return STACK_VTYPE;
	case MONO_TYPE_GENERICINST:
		if (mono_type_generic_inst_is_valuetype (t))
			return STACK_VTYPE;
		else
			return STACK_OBJ;
		break;
	default:
		g_assert_not_reached ();
	}

	return (MonoStackType)-1;
}

static MonoClass*
array_access_to_klass (int opcode)
{
	switch (opcode) {
	case MONO_CEE_LDELEM_U1:
		return mono_defaults.byte_class;
	case MONO_CEE_LDELEM_U2:
		return mono_defaults.uint16_class;
	case MONO_CEE_LDELEM_I:
	case MONO_CEE_STELEM_I:
		return mono_defaults.int_class;
	case MONO_CEE_LDELEM_I1:
	case MONO_CEE_STELEM_I1:
		return mono_defaults.sbyte_class;
	case MONO_CEE_LDELEM_I2:
	case MONO_CEE_STELEM_I2:
		return mono_defaults.int16_class;
	case MONO_CEE_LDELEM_I4:
	case MONO_CEE_STELEM_I4:
		return mono_defaults.int32_class;
	case MONO_CEE_LDELEM_U4:
		return mono_defaults.uint32_class;
	case MONO_CEE_LDELEM_I8:
	case MONO_CEE_STELEM_I8:
		return mono_defaults.int64_class;
	case MONO_CEE_LDELEM_R4:
	case MONO_CEE_STELEM_R4:
		return mono_defaults.single_class;
	case MONO_CEE_LDELEM_R8:
	case MONO_CEE_STELEM_R8:
		return mono_defaults.double_class;
	case MONO_CEE_LDELEM_REF:
	case MONO_CEE_STELEM_REF:
		return mono_defaults.object_class;
	default:
		g_assert_not_reached ();
	}
	return NULL;
}

/*
 * We try to share variables when possible
 */
static MonoInst *
mono_compile_get_interface_var (MonoCompile *cfg, int slot, MonoInst *ins)
{
	MonoInst *res;
	int pos, vnum;
	MonoType *type;

	type = type_from_stack_type (ins);

	/* inlining can result in deeper stacks */
	if (cfg->inline_depth || slot >= cfg->header->max_stack)
		return mono_compile_create_var (cfg, type, OP_LOCAL);

	pos = ins->type - 1 + slot * STACK_MAX;

	switch (ins->type) {
	case STACK_I4:
	case STACK_I8:
	case STACK_R8:
	case STACK_PTR:
	case STACK_MP:
	case STACK_OBJ:
		if ((vnum = cfg->intvars [pos]))
			return cfg->varinfo [vnum];
		res = mono_compile_create_var (cfg, type, OP_LOCAL);
		cfg->intvars [pos] = GTMREG_TO_UINT16 (res->inst_c0);
		break;
	default:
		res = mono_compile_create_var (cfg, type, OP_LOCAL);
	}
	return res;
}

static void
mono_save_token_info (MonoCompile *cfg, MonoImage *image, guint32 token, gpointer key)
{
	/*
	 * Don't use this if a generic_context is set, since that means AOT can't
	 * look up the method using just the image+token.
	 * table == 0 means this is a reference made from a wrapper.
	 */
	if (cfg->compile_aot && !cfg->generic_context && (mono_metadata_token_table (token) > 0)) {
		MonoJumpInfoToken *jump_info_token = (MonoJumpInfoToken *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoJumpInfoToken));
		jump_info_token->image = image;
		jump_info_token->token = token;
		g_hash_table_insert (cfg->token_info_hash, key, jump_info_token);
	}
}

/*
 * This function is called to handle items that are left on the evaluation stack
 * at basic block boundaries. What happens is that we save the values to local variables
 * and we reload them later when first entering the target basic block (with the
 * handle_loaded_temps () function).
 * A single joint point will use the same variables (stored in the array bb->out_stack or
 * bb->in_stack, if the basic block is before or after the joint point).
 *
 * This function needs to be called _before_ emitting the last instruction of
 * the bb (i.e. before emitting a branch).
 * If the stack merge fails at a join point, cfg->unverifiable is set.
 */
static void
handle_stack_args (MonoCompile *cfg, MonoInst **sp, int count)
{
	MonoBasicBlock *bb = cfg->cbb;
	MonoBasicBlock *outb;
	MonoInst *inst, **locals;
	gboolean found;

	if (!count)
		return;
	if (cfg->verbose_level > 3)
		printf ("%d item(s) on exit from B%d\n", count, bb->block_num);
	if (!bb->out_scount) {
		bb->out_scount = GINT_TO_UINT16 (count);
		//printf ("bblock %d has out:", bb->block_num);
		found = FALSE;
		for (gint16 i = 0; i < bb->out_count; ++i) {
			outb = bb->out_bb [i];
			/* exception handlers are linked, but they should not be considered for stack args */
			if (outb->flags & BB_EXCEPTION_HANDLER)
				continue;
			//printf (" %d", outb->block_num);
			if (outb->in_stack) {
				found = TRUE;
				bb->out_stack = outb->in_stack;
				break;
			}
		}
		//printf ("\n");
		if (!found) {
			bb->out_stack = (MonoInst **)mono_mempool_alloc (cfg->mempool, sizeof (MonoInst*) * count);
			for (int i = 0; i < count; ++i) {
				/*
				 * try to reuse temps already allocated for this purpouse, if they occupy the same
				 * stack slot and if they are of the same type.
				 * This won't cause conflicts since if 'local' is used to
				 * store one of the values in the in_stack of a bblock, then
				 * the same variable will be used for the same outgoing stack
				 * slot as well.
				 * This doesn't work when inlining methods, since the bblocks
				 * in the inlined methods do not inherit their in_stack from
				 * the bblock they are inlined to. See bug #58863 for an
				 * example.
				 */
				bb->out_stack [i] = mono_compile_get_interface_var (cfg, i, sp [i]);
			}
		}
	}

	for (gint16 i = 0; i < bb->out_count; ++i) {
		outb = bb->out_bb [i];
		/* exception handlers are linked, but they should not be considered for stack args */
		if (outb->flags & BB_EXCEPTION_HANDLER)
			continue;
		if (outb->in_scount) {
			if (outb->in_scount != bb->out_scount) {
				cfg->unverifiable = TRUE;
				return;
			}
			continue; /* check they are the same locals */
		}
		outb->in_scount = GINT_TO_UINT16 (count);
		outb->in_stack = bb->out_stack;
	}

	locals = bb->out_stack;
	cfg->cbb = bb;
	for (int i = 0; i < count; ++i) {
		sp [i] = convert_value (cfg, locals [i]->inst_vtype, sp [i]);
		EMIT_NEW_TEMPSTORE (cfg, inst, locals [i]->inst_c0, sp [i]);
		inst->cil_code = sp [i]->cil_code;
		sp [i] = locals [i];
		if (cfg->verbose_level > 3)
			printf ("storing %d to temp %d\n", i, (int)locals [i]->inst_c0);
	}

	/*
	 * It is possible that the out bblocks already have in_stack assigned, and
	 * the in_stacks differ. In this case, we will store to all the different
	 * in_stacks.
	 */

	found = TRUE;
	gint16 bindex = 0;
	while (found) {
		/* Find a bblock which has a different in_stack */
		found = FALSE;
		while (bindex < bb->out_count) {
			outb = bb->out_bb [bindex];
			/* exception handlers are linked, but they should not be considered for stack args */
			if (outb->flags & BB_EXCEPTION_HANDLER) {
				bindex++;
				continue;
			}
			if (outb->in_stack != locals) {
				for (int i = 0; i < count; ++i) {
					sp [i] = convert_value (cfg, outb->in_stack [i]->inst_vtype, sp [i]);
					EMIT_NEW_TEMPSTORE (cfg, inst, outb->in_stack [i]->inst_c0, sp [i]);
					inst->cil_code = sp [i]->cil_code;
					sp [i] = locals [i];
					if (cfg->verbose_level > 3)
						printf ("storing %d to temp %d\n", i, (int)outb->in_stack [i]->inst_c0);
				}
				locals = outb->in_stack;
				found = TRUE;
				break;
			}
			bindex ++;
		}
	}
}

MonoInst*
mini_emit_runtime_constant (MonoCompile *cfg, MonoJumpInfoType patch_type, gpointer data)
{
	MonoInst *ins;

	if (cfg->compile_aot) {
MONO_DISABLE_WARNING (4306) // 'type cast': conversion from 'MonoJumpInfoType' to 'MonoInst *' of greater size
		EMIT_NEW_AOTCONST (cfg, ins, patch_type, data);
MONO_RESTORE_WARNING
	} else {
		MonoJumpInfo ji;
		gpointer target;
		ERROR_DECL (error);

		ji.type = patch_type;
		ji.data.target = data;
		target = mono_resolve_patch_target_ext (cfg->mem_manager, NULL, NULL, &ji, FALSE, error);
		mono_error_assert_ok (error);

		EMIT_NEW_PCONST (cfg, ins, WJ_NAMED (cfg, target, WJ_SYM_PATCH + (int) patch_type, data));
	}
	return ins;
}

static MonoInst*
mono_create_fast_tls_getter (MonoCompile *cfg, MonoTlsKey key)
{
	if (cfg->compile_aot)
		return NULL;

	/* Check for fast-TLS support BEFORE looking up the offset: on targets without fast TLS
	 * (wasm) the offsets are never registered and mono_tls_get_tls_offset () asserts — hit by
	 * the runtime wasm JIT compiling a save_lmf method (emit_push_lmf -> TLS_KEY_LMF_ADDR).
	 * Returning NULL routes the caller to the icall getter fallback instead. */
	if (!mono_arch_have_fast_tls ())
		return NULL;

	int tls_offset = mono_tls_get_tls_offset (key);

	if (tls_offset != -1) {
		MonoInst *ins;
		MONO_INST_NEW (cfg, ins, OP_TLS_GET);
		ins->dreg = mono_alloc_preg (cfg);
		ins->inst_offset = tls_offset;
		return ins;
	}
	return NULL;
}

static MonoInst*
mono_create_tls_get (MonoCompile *cfg, MonoTlsKey key)
{
	MonoInst *fast_tls = NULL;

	if (!mini_debug_options.use_fallback_tls)
		fast_tls = mono_create_fast_tls_getter (cfg, key);

	if (fast_tls) {
		MONO_ADD_INS (cfg->cbb, fast_tls);
		return fast_tls;
	}

	const MonoJitICallId jit_icall_id = mono_get_tls_key_to_jit_icall_id (key);

	if (cfg->compile_aot && !cfg->llvm_only) {
		MonoInst *addr;
		/*
		 * tls getters are critical pieces of code and we don't want to resolve them
		 * through the standard plt/tramp mechanism since we might expose ourselves
		 * to crashes and infinite recursions.
		 * Therefore the NOCALL part of MONO_PATCH_INFO_JIT_ICALL_ADDR_NOCALL, FALSE in is_plt_patch.
		 */
		EMIT_NEW_AOTCONST (cfg, addr, MONO_PATCH_INFO_JIT_ICALL_ADDR_NOCALL, GUINT_TO_POINTER (jit_icall_id));
		return mini_emit_calli (cfg, mono_icall_sig_ptr, NULL, addr, NULL, NULL);
	} else {
		return mono_emit_jit_icall_id (cfg, jit_icall_id, NULL);
	}
}

/*
 * emit_push_lmf:
 *
 *   Emit IR to push the current LMF onto the LMF stack.
 */
static void
emit_push_lmf (MonoCompile *cfg)
{
	/*
	 * Emit IR to push the LMF:
	 * lmf_addr = <lmf_addr from tls>
	 * lmf->lmf_addr = lmf_addr
	 * lmf->prev_lmf = *lmf_addr
	 * *lmf_addr = lmf
	 */
	MonoInst *ins, *lmf_ins;

	if (!cfg->lmf_ir)
		return;

	int lmf_reg, prev_lmf_reg;
	/*
	 * Store lmf_addr in a variable, so it can be allocated to a global register.
	 */
	if (!cfg->lmf_addr_var)
		cfg->lmf_addr_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);

	if (!cfg->lmf_var) {
		MonoInst *lmf_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
		lmf_var->flags |= MONO_INST_VOLATILE;
		lmf_var->flags |= MONO_INST_LMF;
		cfg->lmf_var = lmf_var;
	}

	lmf_ins = mono_create_tls_get (cfg, TLS_KEY_LMF_ADDR);
	g_assert (lmf_ins);

	lmf_ins->dreg = cfg->lmf_addr_var->dreg;

	EMIT_NEW_VARLOADA (cfg, ins, cfg->lmf_var, NULL);
	lmf_reg = ins->dreg;

	prev_lmf_reg = alloc_preg (cfg);
	/* Save previous_lmf */
	EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, prev_lmf_reg, cfg->lmf_addr_var->dreg, 0);
	if (cfg->deopt)
		/* Mark this as an LMFExt */
		EMIT_NEW_BIALU_IMM (cfg, ins, OP_POR_IMM, prev_lmf_reg, prev_lmf_reg, 2);
	EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, lmf_reg, MONO_STRUCT_OFFSET (MonoLMF, previous_lmf), prev_lmf_reg);
	/* Set new lmf */
	EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, cfg->lmf_addr_var->dreg, 0, lmf_reg);
}

/*
 * emit_pop_lmf:
 *
 *   Emit IR to pop the current LMF from the LMF stack.
 */
static void
emit_pop_lmf (MonoCompile *cfg)
{
	int lmf_reg, lmf_addr_reg;
	MonoInst *ins;

	if (!cfg->lmf_ir)
		return;

 	EMIT_NEW_VARLOADA (cfg, ins, cfg->lmf_var, NULL);
 	lmf_reg = ins->dreg;

	int prev_lmf_reg;
	/*
	 * Emit IR to pop the LMF:
	 * *(lmf->lmf_addr) = lmf->prev_lmf
	 */
	/* This could be called before emit_push_lmf () */
	if (!cfg->lmf_addr_var)
		cfg->lmf_addr_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
	lmf_addr_reg = cfg->lmf_addr_var->dreg;

	prev_lmf_reg = alloc_preg (cfg);
	EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, prev_lmf_reg, lmf_reg, MONO_STRUCT_OFFSET (MonoLMF, previous_lmf));
	if (cfg->deopt)
		/* Clear out the bit set by push_lmf () to mark this as LMFExt */
		EMIT_NEW_BIALU_IMM (cfg, ins, OP_PXOR_IMM, prev_lmf_reg, prev_lmf_reg, 2);
	EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, lmf_addr_reg, 0, prev_lmf_reg);
}

/*
 * target_type_is_incompatible:
 * @cfg: MonoCompile context
 *
 * Check that the item @arg on the evaluation stack can be stored
 * in the target type (can be a local, or field, etc).
 * The cfg arg can be used to check if we need verification or just
 * validity checks.
 *
 * Returns: non-0 value if arg can't be stored on a target.
 */
static int
target_type_is_incompatible (MonoCompile *cfg, MonoType *target, MonoInst *arg)
{
	MonoType *simple_type;
	MonoClass *klass;

	if (m_type_is_byref (target)) {
		/* FIXME: check that the pointed to types match */
		if (arg->type == STACK_MP) {
			/* This is needed to handle gshared types + ldaddr. We lower the types so we can handle enums and other typedef-like types. */
			MonoClass *target_class_lowered = mono_class_from_mono_type_internal (mini_get_underlying_type (m_class_get_byval_arg (mono_class_from_mono_type_internal (target))));
			MonoClass *source_class_lowered = mono_class_from_mono_type_internal (mini_get_underlying_type (m_class_get_byval_arg (arg->klass)));

			/* if the target is native int& or X* or same type */
			if (target->type == MONO_TYPE_I || target->type == MONO_TYPE_PTR || target_class_lowered == source_class_lowered)
				return 0;

			/* Both are primitive type byrefs and the source points to a larger type that the destination */
			if (MONO_TYPE_IS_PRIMITIVE_SCALAR (m_class_get_byval_arg (target_class_lowered)) && MONO_TYPE_IS_PRIMITIVE_SCALAR (m_class_get_byval_arg (source_class_lowered)) &&
				mono_class_instance_size (target_class_lowered) <= mono_class_instance_size (source_class_lowered))
				return 0;
			return 1;
		}
		if (arg->type == STACK_PTR)
			return 0;
		return 1;
	}

	simple_type = mini_get_underlying_type (target);
	switch (simple_type->type) {
	case MONO_TYPE_VOID:
		return 1;
	case MONO_TYPE_I1:
	case MONO_TYPE_U1:
	case MONO_TYPE_I2:
	case MONO_TYPE_U2:
	case MONO_TYPE_I4:
	case MONO_TYPE_U4:
		if (arg->type != STACK_I4 && arg->type != STACK_PTR)
			return 1;
		return 0;
	case MONO_TYPE_PTR:
		/* STACK_MP is needed when setting pinned locals */
		if (arg->type != STACK_I4 && arg->type != STACK_PTR && arg->type != STACK_MP)
#if SIZEOF_VOID_P == 8
			if (arg->type != STACK_I8)
#endif
				return 1;
		return 0;
	case MONO_TYPE_I:
	case MONO_TYPE_U:
	case MONO_TYPE_FNPTR:
		/*
		 * Some opcodes like ldloca returns 'transient pointers' which can be stored in
		 * in native int. (#688008).
		 */
		if (arg->type != STACK_I4 && arg->type != STACK_PTR && arg->type != STACK_MP)
			return 1;
		return 0;
	case MONO_TYPE_CLASS:
	case MONO_TYPE_STRING:
	case MONO_TYPE_OBJECT:
	case MONO_TYPE_SZARRAY:
	case MONO_TYPE_ARRAY:
		if (arg->type != STACK_OBJ)
			return 1;
		/* FIXME: check type compatibility */
		return 0;
	case MONO_TYPE_I8:
	case MONO_TYPE_U8:
		if (arg->type != STACK_I8)
#if SIZEOF_VOID_P == 8
			if (arg->type != STACK_PTR)
#endif
				return 1;
		return 0;
	case MONO_TYPE_R4:
		if (arg->type != cfg->r4_stack_type)
			return 1;
		return 0;
	case MONO_TYPE_R8:
		if (arg->type != STACK_R8)
			return 1;
		return 0;
	case MONO_TYPE_VALUETYPE:
		if (arg->type != STACK_VTYPE)
			return 1;
		klass = mono_class_from_mono_type_internal (simple_type);
		if (klass != arg->klass)
			return 1;
		return 0;
	case MONO_TYPE_TYPEDBYREF:
		if (arg->type != STACK_VTYPE)
			return 1;
		klass = mono_class_from_mono_type_internal (simple_type);
		if (klass != arg->klass)
			return 1;
		return 0;
	case MONO_TYPE_GENERICINST:
		if (mono_type_generic_inst_is_valuetype (simple_type)) {
			MonoClass *target_class;
			if (arg->type != STACK_VTYPE)
				return 1;
			klass = mono_class_from_mono_type_internal (simple_type);
			target_class = mono_class_from_mono_type_internal (target);
			/* The second cases is needed when doing partial sharing */
			if (klass != arg->klass && target_class != arg->klass && target_class != mono_class_from_mono_type_internal (mini_get_underlying_type (m_class_get_byval_arg (arg->klass))))
				return 1;
			return 0;
		} else {
			if (arg->type != STACK_OBJ)
				return 1;
			/* FIXME: check type compatibility */
			return 0;
		}
	case MONO_TYPE_VAR:
	case MONO_TYPE_MVAR:
		g_assert (cfg->gshared);
		if (mini_type_var_is_vt (simple_type)) {
			if (arg->type != STACK_VTYPE)
				return 1;
		} else {
			if (arg->type != STACK_OBJ)
				return 1;
		}
		return 0;
	default:
		g_error ("unknown type 0x%02x in target_type_is_incompatible", simple_type->type);
	}
	return 1;
}

/*
 * convert_value:
 *
 *   Emit some implicit conversions which are not part of the .net spec, but are allowed by MS.NET.
 */
static MonoInst*
convert_value (MonoCompile *cfg, MonoType *type, MonoInst *ins)
{
	if (!cfg->r4fp)
		return ins;
	type = mini_get_underlying_type (type);
	switch (type->type) {
	case MONO_TYPE_R4:
		if (ins->type == STACK_R8) {
			int dreg = alloc_freg (cfg);
			MonoInst *conv;
			EMIT_NEW_UNALU (cfg, conv, OP_FCONV_TO_R4, dreg, ins->dreg);
			conv->type = STACK_R4;
			return conv;
		}
		break;
	case MONO_TYPE_R8:
		if (ins->type == STACK_R4) {
			int dreg = alloc_freg (cfg);
			MonoInst *conv;
			EMIT_NEW_UNALU (cfg, conv, OP_RCONV_TO_R8, dreg, ins->dreg);
			conv->type = STACK_R8;
			return conv;
		}
		break;
	default:
		break;
	}
	return ins;
}

/*
 * Prepare arguments for passing to a function call.
 * Return a non-zero value if the arguments can't be passed to the given
 * signature.
 * The type checks are not yet complete and some conversions may need
 * casts on 32 or 64 bit architectures.
 *
 * FIXME: implement this using target_type_is_incompatible ()
 */
static gboolean
check_call_signature (MonoCompile *cfg, MonoMethodSignature *sig, MonoInst **args)
{
	MonoType *simple_type;
	int i;

	if (sig->hasthis) {
		if (args [0]->type != STACK_OBJ && args [0]->type != STACK_MP && args [0]->type != STACK_PTR)
			return TRUE;
		args++;
	}
	for (i = 0; i < sig->param_count; ++i) {
		if (m_type_is_byref (sig->params [i])) {
			if (args [i]->type != STACK_MP && args [i]->type != STACK_PTR)
				return TRUE;
			continue;
		}
		simple_type = mini_get_underlying_type (sig->params [i]);
handle_enum:
		switch (simple_type->type) {
		case MONO_TYPE_VOID:
			return TRUE;
		case MONO_TYPE_I1:
		case MONO_TYPE_U1:
		case MONO_TYPE_I2:
		case MONO_TYPE_U2:
		case MONO_TYPE_I4:
		case MONO_TYPE_U4:
			if (args [i]->type != STACK_I4 && args [i]->type != STACK_PTR)
				return TRUE;
			continue;
		case MONO_TYPE_I:
		case MONO_TYPE_U:
			if (args [i]->type != STACK_I4 && args [i]->type != STACK_PTR && args [i]->type != STACK_MP && args [i]->type != STACK_OBJ)
				return TRUE;
			continue;
		case MONO_TYPE_PTR:
		case MONO_TYPE_FNPTR:
			if (args [i]->type != STACK_I4 && !(SIZEOF_VOID_P == 8 && args [i]->type == STACK_I8) &&
				args [i]->type != STACK_PTR && args [i]->type != STACK_MP && args [i]->type != STACK_OBJ)
				return TRUE;
			continue;
		case MONO_TYPE_CLASS:
		case MONO_TYPE_STRING:
		case MONO_TYPE_OBJECT:
		case MONO_TYPE_SZARRAY:
		case MONO_TYPE_ARRAY:
			if (args [i]->type != STACK_OBJ)
				return TRUE;
			continue;
		case MONO_TYPE_I8:
		case MONO_TYPE_U8:
			if (args [i]->type != STACK_I8 &&
				!(SIZEOF_VOID_P == 8 && (args [i]->type == STACK_I4 || args [i]->type == STACK_PTR)))
				return TRUE;
			continue;
		case MONO_TYPE_R4:
			if (args [i]->type != cfg->r4_stack_type)
				return TRUE;
			continue;
		case MONO_TYPE_R8:
			if (args [i]->type != STACK_R8)
				return TRUE;
			continue;
		case MONO_TYPE_VALUETYPE:
			if (m_class_is_enumtype (m_type_data_get_klass_unchecked (simple_type))) {
				simple_type = mono_class_enum_basetype_internal (m_type_data_get_klass_unchecked (simple_type));
				goto handle_enum;
			}
			if (args [i]->type != STACK_VTYPE)
				return TRUE;
			continue;
		case MONO_TYPE_TYPEDBYREF:
			if (args [i]->type != STACK_VTYPE)
				return TRUE;
			continue;
		case MONO_TYPE_GENERICINST:
			simple_type = m_class_get_byval_arg (m_type_data_get_generic_class_unchecked (simple_type)->container_class);
			goto handle_enum;
		case MONO_TYPE_VAR:
		case MONO_TYPE_MVAR:
			/* gsharedvt */
			if (args [i]->type != STACK_VTYPE)
				return TRUE;
			continue;
		default:
			g_error ("unknown type 0x%02x in check_call_signature",
				 simple_type->type);
		}
	}
	return FALSE;
}

MonoJumpInfo *
mono_patch_info_new (MonoMemPool *mp, int ip, MonoJumpInfoType type, gconstpointer target)
{
	MonoJumpInfo *ji = (MonoJumpInfo *)mono_mempool_alloc (mp, sizeof (MonoJumpInfo));

	ji->ip.i = ip;
	ji->type = type;
	ji->data.target = target;

	return ji;
}

int
mini_class_check_context_used (MonoCompile *cfg, MonoClass *klass)
{
	if (cfg->gshared)
		return mono_class_check_context_used (klass);
	else
		return 0;
}

int
mini_method_check_context_used (MonoCompile *cfg, MonoMethod *method)
{
	if (cfg->gshared)
		return mono_method_check_context_used (method);
	else
		return 0;
}

/*
 * need_mrgctx_arg:
 *
 *   Check whenever the mrgctx needs to be passed when calling CMETHOD.
 */
static gboolean
need_mrgctx_arg (MonoCompile *cfg, MonoMethod *cmethod)
{
	gboolean pass_mrgctx = FALSE;

	if (((cmethod->flags & METHOD_ATTRIBUTE_STATIC) || m_class_is_valuetype (cmethod->klass)) &&
		(mono_class_is_ginst (cmethod->klass) || mono_class_is_gtd (cmethod->klass))) {
		gboolean sharable = FALSE;

		if (mono_method_is_generic_sharable_full (cmethod, TRUE, TRUE, TRUE))
			sharable = TRUE;

		/*
		 * Pass mrgctx iff target method might
		 * be shared, which means that sharing
		 * is enabled for its class and its
		 * context is sharable (and it's not a
		 * generic method).
		 */
		if (sharable && !(mini_method_get_context (cmethod) && mini_method_get_context (cmethod)->method_inst))
			pass_mrgctx = TRUE;
	}

	if (mini_method_needs_mrgctx (cmethod)) {
		if (mono_method_is_generic_sharable_full (cmethod, TRUE, TRUE, TRUE)) {
			pass_mrgctx = TRUE;
		} else {
			if (cfg->gsharedvt && mini_is_gsharedvt_signature (mono_method_signature_internal (cmethod)))
				pass_mrgctx = TRUE;
		}
	}

	return pass_mrgctx;
}

static gboolean
direct_icalls_enabled (MonoCompile *cfg, MonoMethod *method)
{
	if (cfg->gen_sdb_seq_points || cfg->disable_direct_icalls)
		return FALSE;

	if (method && cfg->compile_aot && mono_aot_direct_icalls_enabled_for_method (cfg, method))
		return TRUE;

	/* LLVM on amd64 can't handle calls to non-32 bit addresses */
#ifdef TARGET_AMD64
	if (cfg->compile_llvm && !cfg->llvm_only)
		return FALSE;
#endif

	return FALSE;
}

MonoInst*
mono_emit_jit_icall_by_info (MonoCompile *cfg, int il_offset, MonoJitICallInfo *info, MonoInst **args)
{
	/*
	 * Call the jit icall without a wrapper if possible.
	 * The wrapper is needed to be able to do stack walks for asynchronously suspended
	 * threads when debugging.
	 */
	if (direct_icalls_enabled (cfg, NULL)) {
		int costs;

		if (!info->wrapper_method) {
			info->wrapper_method = mono_marshal_get_icall_wrapper (info, TRUE);
			mono_memory_barrier ();
		}

		/*
		 * Inline the wrapper method, which is basically a call to the C icall, and
		 * an exception check.
		 */
		costs = inline_method (cfg, info->wrapper_method, NULL,
							   args, NULL, il_offset, TRUE, NULL);
		g_assert (costs > 0);
		g_assert (!MONO_TYPE_IS_VOID (info->sig->ret));

		return args [0];
	}
	return mono_emit_jit_icall_id (cfg, mono_jit_icall_info_id (info), args);
}

static MonoInst*
mono_emit_widen_call_res (MonoCompile *cfg, MonoInst *ins, MonoMethodSignature *fsig)
{
	if (!MONO_TYPE_IS_VOID (fsig->ret)) {
		// FIXME
		// LLVM code doesn't uses zero extend the full word while jit expects it.
		// A proper fix would be to detect if we are actually using llvm code from aot images
		// or make sure llvm code actually zero extends the return.
#ifdef MONO_ARCH_LLVM_SUPPORTED
		gboolean might_use_llvm = TRUE;
#else
		gboolean might_use_llvm = FALSE;
#endif
		if ((fsig->pinvoke || might_use_llvm) && !m_type_is_byref (fsig->ret)) {
			int widen_op = -1;

			/*
			 * Native code might return non register sized integers
			 * without initializing the upper bits.
			 */
			switch (mono_type_to_load_membase (cfg, fsig->ret)) {
			case OP_LOADI1_MEMBASE:
				widen_op = OP_ICONV_TO_I1;
				break;
			case OP_LOADU1_MEMBASE:
				widen_op = OP_ICONV_TO_U1;
				break;
			case OP_LOADI2_MEMBASE:
				widen_op = OP_ICONV_TO_I2;
				break;
			case OP_LOADU2_MEMBASE:
				widen_op = OP_ICONV_TO_U2;
				break;
			default:
				break;
			}

			if (widen_op != -1) {
				int dreg = alloc_preg (cfg);
				MonoInst *widen;

				EMIT_NEW_UNALU (cfg, widen, widen_op, dreg, ins->dreg);
				widen->type = ins->type;
				ins = widen;
			}
		}
	}

	return ins;
}

static MonoInst*
emit_get_rgctx_method (MonoCompile *cfg, int context_used,
					   MonoMethod *cmethod, MonoRgctxInfoType rgctx_type);

static void
emit_method_access_failure (MonoCompile *cfg, MonoMethod *caller, MonoMethod *callee)
{
	MonoInst *args [2];
	args [0] = emit_get_rgctx_method (cfg, mono_method_check_context_used (caller), caller, MONO_RGCTX_INFO_METHOD);
	args [1] = emit_get_rgctx_method (cfg, mono_method_check_context_used (callee), callee, MONO_RGCTX_INFO_METHOD);
	mono_emit_jit_icall (cfg, mono_throw_method_access, args);
}

static void
emit_bad_image_failure (MonoCompile *cfg, MonoMethod *caller, MonoMethod *callee)
{
	mono_emit_jit_icall (cfg, mono_throw_bad_image, NULL);
}

static void
emit_not_supported_failure (MonoCompile *cfg)
{
	mono_emit_jit_icall (cfg, mono_throw_not_supported, NULL);
}

static void
emit_type_load_failure (MonoCompile* cfg, MonoClass* klass)
{
	MonoInst* iargs[1];
	if (G_LIKELY (klass)) {
		EMIT_NEW_CLASSCONST (cfg, iargs [0], klass);
	} else {
		EMIT_NEW_PCONST (cfg, iargs [0], NULL);
	}
	mono_emit_jit_icall (cfg, mono_throw_type_load, iargs);
}

static void
emit_invalid_program_with_msg (MonoCompile *cfg, char *error_msg)
{
	MonoInst *iargs[1];
	if (cfg->compile_aot)
		EMIT_NEW_LDSTRLITCONST (cfg, iargs [0], error_msg);
	else
		EMIT_NEW_PCONST (cfg, iargs [0], WJ_NAMED (cfg, error_msg, WJ_SYM_PATCH + MONO_PATCH_INFO_LDSTR_LIT, error_msg));
	mono_emit_jit_icall (cfg, mono_throw_invalid_program, iargs);
}

// FIXME Consolidate the multiple functions named get_method_nofail.
static MonoMethod*
get_method_nofail (MonoClass *klass, const char *method_name, int num_params, int flags)
{
	MonoMethod *method;
	ERROR_DECL (error);
	method = mono_class_get_method_from_name_checked (klass, method_name, num_params, flags, error);
	mono_error_assert_ok (error);
	g_assertf (method, "Could not lookup method %s in %s", method_name, m_class_get_name (klass));
	return method;
}

MonoMethod*
mini_get_memcpy_method (void)
{
	static MonoMethod *memcpy_method = NULL;
	if (!memcpy_method) {
		memcpy_method = get_method_nofail (mono_defaults.string_class, "memcpy", 3, 0);
		if (!memcpy_method)
			g_error ("Old corlib found. Install a new one");
	}
	return memcpy_method;
}

MonoInst*
mini_emit_storing_write_barrier (MonoCompile *cfg, MonoInst *ptr, MonoInst *value)
{
	MonoInst *store;

	/*
	 * Add a release memory barrier so the object contents are flushed
	 * to memory before storing the reference into another object.
	 */
	if (!mini_debug_options.weak_memory_model)
		mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);

	EMIT_NEW_STORE_MEMBASE (cfg, store, OP_STORE_MEMBASE_REG, ptr->dreg, 0, value->dreg);

	mini_emit_write_barrier (cfg, ptr, value);
	return store;
}

void
mini_emit_write_barrier (MonoCompile *cfg, MonoInst *ptr, MonoInst *value)
{
	int card_table_shift_bits;
	target_mgreg_t card_table_mask;
	guint8 *card_table;
	MonoInst *dummy_use;
	int nursery_shift_bits;
	size_t nursery_size;

	if (!cfg->gen_write_barriers)
		return;

	//method->wrapper_type != MONO_WRAPPER_WRITE_BARRIER && !MONO_INS_IS_PCONST_NULL (sp [1])

	card_table = mono_gc_get_target_card_table (&card_table_shift_bits, &card_table_mask);

	mono_gc_get_nursery (&nursery_shift_bits, &nursery_size);

	if (cfg->backend->have_card_table_wb && !cfg->compile_aot && card_table && nursery_shift_bits > 0 && !COMPILE_LLVM (cfg)) {
		MonoInst *wbarrier;

		MONO_INST_NEW (cfg, wbarrier, OP_CARD_TABLE_WBARRIER);
		wbarrier->sreg1 = ptr->dreg;
		wbarrier->sreg2 = value->dreg;
		MONO_ADD_INS (cfg->cbb, wbarrier);
	} else if (card_table) {
		int offset_reg = alloc_preg (cfg);
		int card_reg;
		MonoInst *ins;

		/*
		 * We emit a fast light weight write barrier. This always marks cards as in the concurrent
		 * collector case, so, for the serial collector, it might slightly slow down nursery
		 * collections. We also expect that the host system and the target system have the same card
		 * table configuration, which is the case if they have the same pointer size.
		 */

		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_SHR_UN_IMM, offset_reg, ptr->dreg, card_table_shift_bits);
		if (card_table_mask)
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PAND_IMM, offset_reg, offset_reg, card_table_mask);

		/*We can't use PADD_IMM since the cardtable might end up in high addresses and amd64 doesn't support
		 * IMM's larger than 32bits.
		 */
		ins = mini_emit_runtime_constant (cfg, MONO_PATCH_INFO_GC_CARD_TABLE_ADDR, NULL);
		card_reg = ins->dreg;

		MONO_EMIT_NEW_BIALU (cfg, OP_PADD, offset_reg, offset_reg, card_reg);
		MONO_EMIT_NEW_STORE_MEMBASE_IMM (cfg, OP_STOREI1_MEMBASE_IMM, offset_reg, 0, 1);
	} else {
		MonoMethod *write_barrier = mono_gc_get_write_barrier ();
		mono_emit_method_call (cfg, write_barrier, &ptr, NULL);
	}

	EMIT_NEW_DUMMY_USE (cfg, dummy_use, value);
}

MonoMethod*
mini_get_memset_method (void)
{
	static MonoMethod *memset_method = NULL;
	if (!memset_method) {
		memset_method = get_method_nofail (mono_defaults.string_class, "memset", 3, 0);
		if (!memset_method)
			g_error ("Old corlib found. Install a new one");
	}
	return memset_method;
}

void
mini_emit_initobj (MonoCompile *cfg, MonoInst *dest, const guchar *ip, MonoClass *klass)
{
	MonoInst *iargs [3];
	int n;
	guint32 align;
	MonoMethod *memset_method;
	MonoInst *size_ins = NULL;
	MonoInst *bzero_ins = NULL;
	static MonoMethod *bzero_method;

	/* FIXME: Optimize this for the case when dest is an LDADDR */
	mono_class_init_internal (klass);
	if (mini_is_gsharedvt_klass (klass)) {
		size_ins = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_VALUE_SIZE);
		bzero_ins = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_BZERO);
		if (!bzero_method)
			bzero_method = get_method_nofail (mono_defaults.string_class, "bzero_aligned_1", 2, 0);
		g_assert (bzero_method);
		iargs [0] = dest;
		iargs [1] = size_ins;
		mini_emit_calli (cfg, mono_method_signature_internal (bzero_method), iargs, bzero_ins, NULL, NULL);
		return;
	}

	klass = mono_class_from_mono_type_internal (mini_get_underlying_type (m_class_get_byval_arg (klass)));

	n = mono_class_value_size (klass, &align);

	if (n <= TARGET_SIZEOF_VOID_P * 8) {
		mini_emit_memset (cfg, dest->dreg, 0, n, 0, align);
	}
	else {
		memset_method = mini_get_memset_method ();
		iargs [0] = dest;
		EMIT_NEW_ICONST (cfg, iargs [1], 0);
		EMIT_NEW_ICONST (cfg, iargs [2], n);
		mono_emit_method_call (cfg, memset_method, iargs, NULL);
	}
}

static gboolean
context_used_is_mrgctx (MonoCompile *cfg, int context_used)
{
	if (mono_opt_experimental_gshared_mrgctx)
		return context_used != 0;

	/* gshared dim methods use an mrgctx */
	if (mini_method_is_default_method (cfg->method))
		return context_used != 0;
	return context_used & MONO_GENERIC_CONTEXT_USED_METHOD;
}

/*
 * emit_get_rgctx:
 *
 *   Emit IR to return either the vtable or the mrgctx.
 */
static MonoInst*
emit_get_rgctx (MonoCompile *cfg, int context_used)
{
	g_assert (cfg->gshared);

	/* Data whose context contains method type vars is stored in the mrgctx */
	if (context_used_is_mrgctx (cfg, context_used) || cfg->gshared_info) {
		MonoInst *mrgctx_loc, *mrgctx_var;

		g_assert (cfg->rgctx_access == MONO_RGCTX_ACCESS_MRGCTX);

		/*
		if (!mini_method_is_default_method (method))
			g_assert (method->is_inflated && mono_method_get_context (method)->method_inst);
		*/

		if (COMPILE_LLVM (cfg)) {
			mrgctx_var = mono_get_mrgctx_var (cfg);
		} else {
			/* Volatile */
			mrgctx_loc = mono_get_mrgctx_var (cfg);
			g_assert (mrgctx_loc->flags & MONO_INST_VOLATILE);
			EMIT_NEW_TEMPLOAD (cfg, mrgctx_var, mrgctx_loc->inst_c0);
		}
		return mrgctx_var;
	}

	/*
	 * The rest of the entries are stored in vtable->runtime_generic_context so
	 * have to return a vtable.
	 */
	if (cfg->rgctx_access == MONO_RGCTX_ACCESS_MRGCTX) {
		MonoInst *mrgctx_loc, *mrgctx_var, *vtable_var;
		int vtable_reg;

		/* We are passed an mrgctx, return mrgctx->class_vtable */

		if (cfg->llvm_only) {
			mrgctx_var = mono_get_mrgctx_var (cfg);
		} else {
			mrgctx_loc = mono_get_mrgctx_var (cfg);
			g_assert (mrgctx_loc->flags & MONO_INST_VOLATILE);
			EMIT_NEW_TEMPLOAD (cfg, mrgctx_var, mrgctx_loc->inst_c0);
		}

		vtable_reg = alloc_preg (cfg);
		EMIT_NEW_LOAD_MEMBASE (cfg, vtable_var, OP_LOAD_MEMBASE, vtable_reg, mrgctx_var->dreg, MONO_STRUCT_OFFSET (MonoMethodRuntimeGenericContext, class_vtable));
		vtable_var->type = STACK_PTR;
		return vtable_var;
	} else {
		MonoInst *ins, *this_ins;
		int vtable_reg;

		/* We are passed a this pointer, return this->vtable */

		EMIT_NEW_VARLOAD (cfg, this_ins, cfg->this_arg, mono_get_object_type ());

		vtable_reg = alloc_preg (cfg);
		EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, vtable_reg, this_ins->dreg, MONO_STRUCT_OFFSET (MonoObject, vtable));
		return ins;
	}
}

static MonoJumpInfoRgctxEntry *
mono_patch_info_rgctx_entry_new (MonoMemPool *mp, MonoMethod *method, gboolean in_mrgctx, MonoJumpInfoType patch_type, gconstpointer patch_data, MonoRgctxInfoType info_type)
{
	MonoJumpInfoRgctxEntry *res = (MonoJumpInfoRgctxEntry *)mono_mempool_alloc0 (mp, sizeof (MonoJumpInfoRgctxEntry));
	if (in_mrgctx)
		res->d.method = method;
	else
		res->d.klass = method->klass;
	res->in_mrgctx = in_mrgctx;
	res->data = (MonoJumpInfo *)mono_mempool_alloc0 (mp, sizeof (MonoJumpInfo));
	res->data->type = patch_type;
	res->data->data.target = patch_data;
	res->info_type = info_type;

	return res;
}

static MonoInst*
emit_get_gsharedvt_info (MonoCompile *cfg, gpointer data, MonoRgctxInfoType rgctx_type);

/*
 * get_gshared_info_slot:
 *
 *   Return a slot index in the mrgctx. PATCH_INFO describes a runtime structure, while
 * RGCTX_TYPE is a property of that structure.
 */
static int
get_gshared_info_slot (MonoCompile *cfg, MonoJumpInfo *patch_info, MonoRgctxInfoType rgctx_type)
{
	MonoGSharedMethodInfo *info = cfg->gshared_info;
	int idx;
	gpointer data;

	// Check that this is not called after the init call is eliminated
	g_assert (cfg->init_method_rgctx_ins);

	g_assert (info);

	/* The MonoRuntimeGenericContextInfoTemplate structure contains the 'resolved' patch_info, i.e. a MonoClass pointer etc. */
	// FIXME: Use another type instead, but mini-generic-sharing.c uses it to resolve information
	switch (patch_info->type) {
	case MONO_PATCH_INFO_CLASS:
		data = m_class_get_byval_arg (patch_info->data.klass);
		break;
	case MONO_PATCH_INFO_METHODCONST:
	case MONO_PATCH_INFO_FIELD:
	case MONO_PATCH_INFO_VIRT_METHOD:
	case MONO_PATCH_INFO_DELEGATE_INFO:
	case MONO_PATCH_INFO_GSHAREDVT_METHOD:
	case MONO_PATCH_INFO_GSHAREDVT_CALL:
	case MONO_PATCH_INFO_SIGNATURE:
		data = (gpointer)patch_info->data.target;
		break;
	default:
		g_assert_not_reached ();
		break;
	}
	g_assert (data);

	for (int i = 0; i < info->num_entries; ++i) {
		// FIXME: Make it work with VIRT_METHOD etc. as well
		if (info->entries [i].info_type == rgctx_type && info->entries [i].data == data && rgctx_type != MONO_RGCTX_INFO_LOCAL_OFFSET)
			return i;
	}

	if (info->num_entries == info->count_entries) {
		MonoRuntimeGenericContextInfoTemplate *new_entries;
		int new_count_entries = info->count_entries ? info->count_entries * 2 : 16;

		new_entries = (MonoRuntimeGenericContextInfoTemplate *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoRuntimeGenericContextInfoTemplate) * new_count_entries);

		memcpy (new_entries, info->entries, sizeof (MonoRuntimeGenericContextInfoTemplate) * info->count_entries);
		info->entries = new_entries;
		info->count_entries = new_count_entries;
	}

	idx = info->num_entries;
	info->entries [idx].info_type = rgctx_type;
	info->entries [idx].data = data;

	info->num_entries++;

	return idx;
}

static MonoInst*
emit_rgctx_fetch_inline (MonoCompile *cfg, MonoInst *rgctx, MonoJumpInfoRgctxEntry *entry)
{
	MonoInst *call;

	MonoInst *slot_ins;
	EMIT_NEW_AOTCONST (cfg, slot_ins, MONO_PATCH_INFO_RGCTX_SLOT_INDEX, entry);

	// Can't add basic blocks during interp entry mode
	if (cfg->disable_inline_rgctx_fetch || cfg->interp_entry_only) {
		MonoInst *args [2] = { rgctx, slot_ins };
		if (entry->in_mrgctx)
			call = mono_emit_jit_icall (cfg, mono_fill_method_rgctx, args);
		else
			call = mono_emit_jit_icall (cfg, mono_fill_class_rgctx, args);
		return call;
	}

	MonoBasicBlock *slowpath_bb, *end_bb;
	MonoInst *ins, *res;
	int rgctx_reg, res_reg;

	/*
	 * rgctx = vtable->runtime_generic_context;
	 * if (rgctx) {
	 *    val = rgctx [slot + 1];
	 *    if (val)
	 *       return val;
	 * }
	 * <slowpath>
	 */
	NEW_BBLOCK (cfg, end_bb);
	NEW_BBLOCK (cfg, slowpath_bb);

	if (entry->in_mrgctx) {
		rgctx_reg = rgctx->dreg;
	} else {
		rgctx_reg = alloc_preg (cfg);
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, rgctx_reg, rgctx->dreg, MONO_STRUCT_OFFSET (MonoVTable, runtime_generic_context));
		// FIXME: Avoid this check by allocating the table when the vtable is created etc.
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, rgctx_reg, 0);
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, slowpath_bb);
	}

	int table_size = mono_class_rgctx_get_array_size (0, entry->in_mrgctx);
	if (entry->in_mrgctx)
		table_size -= MONO_SIZEOF_METHOD_RUNTIME_GENERIC_CONTEXT / TARGET_SIZEOF_VOID_P;
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, slot_ins->dreg, table_size - 1);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBGE, slowpath_bb);

	int shifted_slot_reg = alloc_ireg (cfg);
	EMIT_NEW_BIALU_IMM (cfg, ins, OP_ISHL_IMM, shifted_slot_reg, slot_ins->dreg, TARGET_SIZEOF_VOID_P == 8 ? 3 : 2);

	int addr_reg = alloc_preg (cfg);
	EMIT_NEW_UNALU (cfg, ins, OP_MOVE, addr_reg, rgctx_reg);
	EMIT_NEW_BIALU (cfg, ins, OP_PADD, addr_reg, addr_reg, shifted_slot_reg);
	int val_reg = alloc_preg (cfg);
	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, val_reg, addr_reg, TARGET_SIZEOF_VOID_P + (entry->in_mrgctx ? MONO_SIZEOF_METHOD_RUNTIME_GENERIC_CONTEXT : 0));

	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, val_reg, 0);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, slowpath_bb);

	res_reg = alloc_preg (cfg);
	EMIT_NEW_UNALU (cfg, ins, OP_MOVE, res_reg, val_reg);
	res = ins;
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

	MONO_START_BB (cfg, slowpath_bb);
	slowpath_bb->out_of_line = TRUE;

	MonoInst *args[2] = { rgctx, slot_ins };
	if (entry->in_mrgctx)
		call = mono_emit_jit_icall (cfg, mono_fill_method_rgctx, args);
	else
		call = mono_emit_jit_icall (cfg, mono_fill_class_rgctx, args);
	EMIT_NEW_UNALU (cfg, ins, OP_MOVE, res_reg, call->dreg);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

	MONO_START_BB (cfg, end_bb);

	return res;
}

/*
 * emit_rgctx_fetch:
 *
 *   Emit IR to load the value of the rgctx entry ENTRY from the rgctx.
 */
static MonoInst*
emit_rgctx_fetch (MonoCompile *cfg, int context_used, MonoJumpInfoRgctxEntry *entry)
{
	MonoInst *rgctx = emit_get_rgctx (cfg, context_used);

	if (cfg->gshared_info) {
		MonoInst *ins;
		int dreg, entries_reg, idx;
		int ninlines = mono_class_rgctx_get_array_size (0, TRUE);

		idx = get_gshared_info_slot (cfg, entry->data, entry->info_type);

		/* The first few entries are stored inline, the rest are stored in mrgctx->entries */
		if (idx < ninlines) {
			/* Load mrgctx->infos [idx] */
			dreg = alloc_preg (cfg);
			EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, dreg, rgctx->dreg, MONO_STRUCT_OFFSET (MonoMethodRuntimeGenericContext, infos) + idx * TARGET_SIZEOF_VOID_P);
		} else {
			/* Load mrgctx->entries [idx - ninlines] */
			entries_reg = alloc_preg (cfg);
			EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, entries_reg, rgctx->dreg, MONO_STRUCT_OFFSET (MonoMethodRuntimeGenericContext, entries));
			dreg = alloc_preg (cfg);
			EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, dreg, entries_reg, (idx - ninlines) * TARGET_SIZEOF_VOID_P);
		}
		return ins;
	}

	if (cfg->llvm_only)
		return emit_rgctx_fetch_inline (cfg, rgctx, entry);
	else
		return mini_emit_abs_call (cfg, MONO_PATCH_INFO_RGCTX_FETCH, entry, mono_icall_sig_ptr_ptr, &rgctx);
}

/*
 * mini_emit_get_rgctx_klass:
 *
 *   Emit IR to load the property RGCTX_TYPE of KLASS. If context_used is 0, emit
 * normal constants, else emit a load from the rgctx.
 */
MonoInst*
mini_emit_get_rgctx_klass (MonoCompile *cfg, int context_used,
						   MonoClass *klass, MonoRgctxInfoType rgctx_type)
{
	if (!context_used) {
		MonoInst *ins;

		switch (rgctx_type) {
		case MONO_RGCTX_INFO_KLASS:
			EMIT_NEW_CLASSCONST (cfg, ins, klass);
			return ins;
		case MONO_RGCTX_INFO_VTABLE: {
			MonoVTable *vtable = mono_class_vtable_checked (klass, cfg->error);
			CHECK_CFG_ERROR;
			EMIT_NEW_VTABLECONST (cfg, ins, vtable);
			return ins;
		}
		default:
			g_assert_not_reached ();
		}
	}

	// Its cheaper to load these from the gsharedvt info struct
	if (cfg->llvm_only && cfg->gsharedvt && !cfg->gshared_info)
		return mini_emit_get_gsharedvt_info_klass (cfg, klass, rgctx_type);

	MonoJumpInfoRgctxEntry *entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_CLASS, klass, rgctx_type);

	return emit_rgctx_fetch (cfg, context_used, entry);

mono_error_exit:
	return NULL;
}

static MonoInst*
emit_get_rgctx_sig (MonoCompile *cfg, int context_used,
					MonoMethodSignature *sig, MonoRgctxInfoType rgctx_type)
{
	MonoJumpInfoRgctxEntry *entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_SIGNATURE, sig, rgctx_type);

	return emit_rgctx_fetch (cfg, context_used, entry);
}

static MonoInst*
emit_get_rgctx_gsharedvt_call (MonoCompile *cfg, int context_used,
							   MonoMethodSignature *sig, MonoMethod *cmethod, MonoRgctxInfoType rgctx_type)
{
	MonoJumpInfoGSharedVtCall *call_info;
	MonoJumpInfoRgctxEntry *entry;

	call_info = (MonoJumpInfoGSharedVtCall *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoJumpInfoGSharedVtCall));
	call_info->sig = sig;
	call_info->method = cmethod;

	entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_GSHAREDVT_CALL, call_info, rgctx_type);

	return emit_rgctx_fetch (cfg, context_used, entry);
}

/*
 * emit_get_rgctx_virt_method:
 *
 *   Return data for method VIRT_METHOD for a receiver of type KLASS.
 */
static MonoInst*
emit_get_rgctx_virt_method (MonoCompile *cfg, int context_used,
							MonoClass *klass, MonoMethod *virt_method, MonoRgctxInfoType rgctx_type)
{
	MonoJumpInfoVirtMethod *info;
	MonoJumpInfoRgctxEntry *entry;

	if (context_used == -1)
		context_used = mono_class_check_context_used (klass) | mono_method_check_context_used (virt_method);

	info = (MonoJumpInfoVirtMethod *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoJumpInfoVirtMethod));
	info->klass = klass;
	info->method = virt_method;

	entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_VIRT_METHOD, info, rgctx_type);

	return emit_rgctx_fetch (cfg, context_used, entry);
}

static MonoInst*
emit_get_rgctx_gsharedvt_method (MonoCompile *cfg, int context_used,
								 MonoMethod *cmethod, MonoGSharedVtMethodInfo *info)
{
	MonoJumpInfoRgctxEntry *entry;

	entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_GSHAREDVT_METHOD, info, MONO_RGCTX_INFO_METHOD_GSHAREDVT_INFO);

	return emit_rgctx_fetch (cfg, context_used, entry);
}

/*
 * emit_get_rgctx_method:
 *
 *   Emit IR to load the property RGCTX_TYPE of CMETHOD. If context_used is 0, emit
 * normal constants, else emit a load from the rgctx.
 */
static MonoInst*
emit_get_rgctx_method (MonoCompile *cfg, int context_used,
					   MonoMethod *cmethod, MonoRgctxInfoType rgctx_type)
{
	if (context_used == -1)
		context_used = mono_method_check_context_used (cmethod);

	if (!context_used) {
		MonoInst *ins;

		switch (rgctx_type) {
		case MONO_RGCTX_INFO_METHOD:
			EMIT_NEW_METHODCONST (cfg, ins, cmethod);
			return ins;
		case MONO_RGCTX_INFO_METHOD_RGCTX:
			EMIT_NEW_METHOD_RGCTX_CONST (cfg, ins, cmethod);
			return ins;
		case MONO_RGCTX_INFO_METHOD_FTNDESC:
			EMIT_NEW_AOTCONST (cfg, ins, MONO_PATCH_INFO_METHOD_FTNDESC, cmethod);
			return ins;
		case MONO_RGCTX_INFO_LLVMONLY_INTERP_ENTRY:
			EMIT_NEW_AOTCONST (cfg, ins, MONO_PATCH_INFO_LLVMONLY_INTERP_ENTRY, cmethod);
			return ins;
		default:
			g_assert_not_reached ();
		}
	} else {
		// Its cheaper to load these from the gsharedvt info struct
		if (cfg->llvm_only && cfg->gsharedvt && !cfg->gshared_info)
			return emit_get_gsharedvt_info (cfg, cmethod, rgctx_type);

		MonoJumpInfoRgctxEntry *entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_METHODCONST, cmethod, rgctx_type);

		return emit_rgctx_fetch (cfg, context_used, entry);
	}
}

static MonoInst*
emit_get_rgctx_field (MonoCompile *cfg, int context_used,
					  MonoClassField *field, MonoRgctxInfoType rgctx_type)
{
	// Its cheaper to load these from the gsharedvt info struct
	if (cfg->llvm_only && cfg->gsharedvt && !cfg->gshared_info)
		return emit_get_gsharedvt_info (cfg, field, rgctx_type);

	MonoJumpInfoRgctxEntry *entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_FIELD, field, rgctx_type);

	return emit_rgctx_fetch (cfg, context_used, entry);
}

MonoInst*
mini_emit_get_rgctx_method (MonoCompile *cfg, int context_used,
							MonoMethod *cmethod, MonoRgctxInfoType rgctx_type)
{
	return emit_get_rgctx_method (cfg, context_used, cmethod, rgctx_type);
}

static int
get_gsharedvt_info_slot (MonoCompile *cfg, gpointer data, MonoRgctxInfoType rgctx_type)
{
	MonoGSharedVtMethodInfo *info = cfg->gsharedvt_info;
	MonoRuntimeGenericContextInfoTemplate *template_;
	int i, idx;

	g_assert (info);

	for (i = 0; i < info->num_entries; ++i) {
		MonoRuntimeGenericContextInfoTemplate *otemplate = &info->entries [i];

		if (otemplate->info_type == rgctx_type && otemplate->data == data && rgctx_type != MONO_RGCTX_INFO_LOCAL_OFFSET)
			return i;
	}

	if (info->num_entries == info->count_entries) {
		MonoRuntimeGenericContextInfoTemplate *new_entries;
		int new_count_entries = info->count_entries ? info->count_entries * 2 : 16;

		new_entries = (MonoRuntimeGenericContextInfoTemplate *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoRuntimeGenericContextInfoTemplate) * new_count_entries);

		memcpy (new_entries, info->entries, sizeof (MonoRuntimeGenericContextInfoTemplate) * info->count_entries);
		info->entries = new_entries;
		info->count_entries = new_count_entries;
	}

	idx = info->num_entries;
	template_ = &info->entries [idx];
	template_->info_type = rgctx_type;
	template_->data = data;

	info->num_entries ++;

	return idx;
}

/*
 * emit_get_gsharedvt_info:
 *
 *   This is similar to emit_get_rgctx_.., but loads the data from the gsharedvt info var instead of calling an rgctx fetch trampoline.
 */
static MonoInst*
emit_get_gsharedvt_info (MonoCompile *cfg, gpointer data, MonoRgctxInfoType rgctx_type)
{
	MonoInst *ins;
	int idx, dreg;

	idx = get_gsharedvt_info_slot (cfg, data, rgctx_type);
	/* Load info->entries [idx] */
	dreg = alloc_preg (cfg);
	EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, dreg, cfg->gsharedvt_info_var->dreg, MONO_STRUCT_OFFSET (MonoGSharedVtMethodRuntimeInfo, entries) + (idx * TARGET_SIZEOF_VOID_P));

	return ins;
}

MonoInst*
mini_emit_get_gsharedvt_info_klass (MonoCompile *cfg, MonoClass *klass, MonoRgctxInfoType rgctx_type)
{
	return emit_get_gsharedvt_info (cfg, m_class_get_byval_arg (klass), rgctx_type);
}

/*
 * On return the caller must check @klass for load errors.
 */
static void
emit_class_init (MonoCompile *cfg, MonoClass *klass, gboolean for_field_access)
{
	MonoInst *vtable_arg;
	int context_used;

	context_used = mini_class_check_context_used (cfg, klass);

	if (cfg->compile_aot && !for_field_access && mono_class_is_before_field_init (klass))
		/* Only field accesses trigger initialization */
		return;

	if (context_used) {
		vtable_arg = mini_emit_get_rgctx_klass (cfg, context_used,
										   klass, MONO_RGCTX_INFO_VTABLE);
	} else {
		MonoVTable *vtable = mono_class_vtable_checked (klass, cfg->error);
		if (!is_ok (cfg->error)) {
			mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
			return;
		}

		EMIT_NEW_VTABLECONST (cfg, vtable_arg, vtable);
	}

	if (!COMPILE_LLVM (cfg) && cfg->backend->have_op_generic_class_init) {
		MonoInst *ins;

		/*
		 * Using an opcode instead of emitting IR here allows the hiding of the call inside the opcode,
		 * so this doesn't have to clobber any regs and it doesn't break basic blocks.
		 */
		MONO_INST_NEW (cfg, ins, OP_GENERIC_CLASS_INIT);
		ins->sreg1 = vtable_arg->dreg;
		MONO_ADD_INS (cfg->cbb, ins);
	} else {
		int inited_reg;
		MonoBasicBlock *inited_bb;

		inited_reg = alloc_ireg (cfg);

		MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, inited_reg, vtable_arg->dreg, MONO_STRUCT_OFFSET (MonoVTable, initialized));

		NEW_BBLOCK (cfg, inited_bb);

		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, inited_reg, 0);
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBNE_UN, inited_bb);

		cfg->cbb->out_of_line = TRUE;
		mono_emit_jit_icall (cfg, mono_generic_class_init, &vtable_arg);

		MONO_START_BB (cfg, inited_bb);
	}
}

static void
emit_seq_point (MonoCompile *cfg, MonoMethod *method, guint8* ip, gboolean intr_loc, gboolean nonempty_stack)
{
	MonoInst *ins;

	if (cfg->gen_seq_points && cfg->method == method) {
		NEW_SEQ_POINT (cfg, ins, GPTRDIFF_TO_TMREG (ip - cfg->header->code), intr_loc);
		if (nonempty_stack)
			ins->flags |= MONO_INST_NONEMPTY_STACK;
		MONO_ADD_INS (cfg->cbb, ins);
		cfg->last_seq_point = ins;
	}
}

void
mini_save_cast_details (MonoCompile *cfg, MonoClass *klass, int obj_reg, gboolean null_check)
{
	if (mini_debug_options.better_cast_details) {
		int vtable_reg = alloc_preg (cfg);
		int klass_reg = alloc_preg (cfg);
		MonoBasicBlock *is_null_bb = NULL;
		MonoInst *tls_get;

		if (null_check) {
			NEW_BBLOCK (cfg, is_null_bb);

			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, obj_reg, 0);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, is_null_bb);
		}

		tls_get = mono_create_tls_get (cfg, TLS_KEY_JIT_TLS);
		if (!tls_get) {
			fprintf (stderr, "error: --debug=casts not supported on this platform.\n.");
			exit (1);
		}

		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, vtable_reg, obj_reg, MONO_STRUCT_OFFSET (MonoObject, vtable));
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));

		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, tls_get->dreg, MONO_STRUCT_OFFSET (MonoJitTlsData, class_cast_from), klass_reg);

		MonoInst *class_ins = mini_emit_get_rgctx_klass (cfg, mini_class_check_context_used (cfg, klass), klass, MONO_RGCTX_INFO_KLASS);
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, tls_get->dreg, MONO_STRUCT_OFFSET (MonoJitTlsData, class_cast_to), class_ins->dreg);

		if (null_check)
			MONO_START_BB (cfg, is_null_bb);
	}
}

void
mini_reset_cast_details (MonoCompile *cfg)
{
	/* Reset the variables holding the cast details */
	if (mini_debug_options.better_cast_details) {
		MonoInst *tls_get = mono_create_tls_get (cfg, TLS_KEY_JIT_TLS);
		/* It is enough to reset the from field */
		MONO_EMIT_NEW_STORE_MEMBASE_IMM (cfg, OP_STORE_MEMBASE_IMM, tls_get->dreg, MONO_STRUCT_OFFSET (MonoJitTlsData, class_cast_from), 0);
	}
}

/*
 * On return the caller must check @array_class for load errors
 */
static void
mini_emit_check_array_type (MonoCompile *cfg, MonoInst *obj, MonoClass *array_class)
{
	int vtable_reg = alloc_preg (cfg);
	int context_used;

	context_used = mini_class_check_context_used (cfg, array_class);

	mini_save_cast_details (cfg, array_class, obj->dreg, FALSE);

	MONO_EMIT_NEW_LOAD_MEMBASE_FAULT (cfg, vtable_reg, obj->dreg, MONO_STRUCT_OFFSET (MonoObject, vtable));

	if (context_used) {
		MonoInst *vtable_ins;

		vtable_ins = mini_emit_get_rgctx_klass (cfg, context_used, array_class, MONO_RGCTX_INFO_VTABLE);
		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, vtable_reg, vtable_ins->dreg);
	} else {
		if (cfg->compile_aot) {
			int vt_reg;
			MonoVTable *vtable;

			if (!(vtable = mono_class_vtable_checked (array_class, cfg->error))) {
				mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
				return;
			}
			vt_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_VTABLECONST (cfg, vt_reg, vtable);
			MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, vtable_reg, vt_reg);
		} else {
			MonoVTable *vtable;
			if (!(vtable = mono_class_vtable_checked (array_class, cfg->error))) {
				mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
				return;
			}
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, vtable_reg, (gssize) WJ_NAMED (cfg, vtable, WJ_SYM_VTABLE, vtable));
		}
	}

	MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "ArrayTypeMismatchException");

	mini_reset_cast_details (cfg);
}

/**
 * Handles unbox of a Nullable<T>. If context_used is non zero, then shared
 * generic code is generated.
 */
static MonoInst*
handle_unbox_nullable (MonoCompile* cfg, MonoInst* val, MonoClass* klass, int context_used)
{
	MonoMethod* method;

	if (m_class_is_enumtype (mono_class_get_nullable_param_internal (klass)))
		method = get_method_nofail (klass, "UnboxExact", 1, 0);
	else
		method = get_method_nofail (klass, "Unbox", 1, 0);
	g_assert (method);

	if (context_used) {
		MonoInst *rgctx, *addr;

		/* FIXME: What if the class is shared?  We might not
		   have to get the address of the method from the
		   RGCTX. */
		if (cfg->llvm_only) {
			addr = emit_get_rgctx_method (cfg, context_used, method,
										  MONO_RGCTX_INFO_METHOD_FTNDESC);
			cfg->signatures = g_slist_prepend_mempool (cfg->mempool, cfg->signatures, mono_method_signature_internal (method));
			return mini_emit_llvmonly_calli (cfg, mono_method_signature_internal (method), &val, addr);
		} else {
			addr = emit_get_rgctx_method (cfg, context_used, method,
										  MONO_RGCTX_INFO_GENERIC_METHOD_CODE);
			rgctx = emit_get_rgctx (cfg, context_used);

			return mini_emit_calli (cfg, mono_method_signature_internal (method), &val, addr, NULL, rgctx);
		}
	} else {
		MonoInst *rgctx_arg = NULL;

		if (need_mrgctx_arg (cfg, method))
			rgctx_arg = emit_get_rgctx_method (cfg, context_used, method,
											   MONO_RGCTX_INFO_METHOD_RGCTX);

		return mini_emit_method_call_full (cfg, method, NULL, FALSE, &val, NULL, NULL, rgctx_arg);
	}
}

MonoInst*
mini_handle_unbox (MonoCompile *cfg, MonoClass *klass, MonoInst *val, int context_used)
{
	MonoInst *add;
	int obj_reg;
	int vtable_reg = alloc_dreg (cfg ,STACK_PTR);
	int klass_reg = alloc_dreg (cfg ,STACK_PTR);
	int eclass_reg = alloc_dreg (cfg ,STACK_PTR);
	int rank_reg = alloc_dreg (cfg ,STACK_I4);

	obj_reg = val->dreg;
	MONO_EMIT_NEW_LOAD_MEMBASE_FAULT (cfg, vtable_reg, obj_reg, MONO_STRUCT_OFFSET (MonoObject, vtable));
	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, rank_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, rank));

	/* FIXME: generics */
	g_assert (m_class_get_rank (klass) == 0);

	// Check rank == 0
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, rank_reg, 0);
	MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");

	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, eclass_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_element_class ()));

	if (context_used) {
		MonoInst *element_class;

		/* This assertion is from the unboxcast insn */
		g_assert (m_class_get_rank (klass) == 0);

		element_class = mini_emit_get_rgctx_klass (cfg, context_used,
				klass, MONO_RGCTX_INFO_ELEMENT_KLASS);

		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, eclass_reg, element_class->dreg);
		MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");
	} else {
		mini_save_cast_details (cfg, m_class_get_element_class (klass), obj_reg, FALSE);
		mini_emit_class_check (cfg, eclass_reg, m_class_get_element_class (klass));
		mini_reset_cast_details (cfg);
	}

	NEW_BIALU_IMM (cfg, add, OP_ADD_IMM, alloc_dreg (cfg, STACK_MP), obj_reg, MONO_ABI_SIZEOF (MonoObject));
	MONO_ADD_INS (cfg->cbb, add);
	add->type = STACK_MP;
	add->klass = klass;

	return add;
}

static MonoInst*
handle_unbox_gsharedvt (MonoCompile *cfg, MonoClass *klass, MonoInst *obj)
{
	MonoInst *addr, *klass_inst, *is_ref, *args[16];
	MonoBasicBlock *is_ref_bb, *is_nullable_bb, *end_bb;
	MonoInst *ins;
	int dreg, addr_reg;

	klass_inst = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_KLASS);

	/* obj */
	args [0] = obj;

	/* klass */
	args [1] = klass_inst;

	/* CASTCLASS */
	obj = mono_emit_jit_icall (cfg, mono_object_castclass_unbox, args);

	NEW_BBLOCK (cfg, is_ref_bb);
	NEW_BBLOCK (cfg, is_nullable_bb);
	NEW_BBLOCK (cfg, end_bb);
	is_ref = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_CLASS_BOX_TYPE);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, is_ref->dreg, MONO_GSHAREDVT_BOX_TYPE_REF);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBEQ, is_ref_bb);

	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, is_ref->dreg, MONO_GSHAREDVT_BOX_TYPE_NULLABLE);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBEQ, is_nullable_bb);

	/* This will contain either the address of the unboxed vtype, or an address of the temporary where the ref is stored */
	addr_reg = alloc_dreg (cfg, STACK_MP);

	/* Non-ref case */
	/* UNBOX */
	NEW_BIALU_IMM (cfg, addr, OP_ADD_IMM, addr_reg, obj->dreg, MONO_ABI_SIZEOF (MonoObject));
	MONO_ADD_INS (cfg->cbb, addr);

	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

	/* Ref case */
	MONO_START_BB (cfg, is_ref_bb);

	/* Save the ref to a temporary */
	dreg = alloc_ireg (cfg);
	EMIT_NEW_VARLOADA_VREG (cfg, addr, dreg, m_class_get_byval_arg (klass));
	addr->dreg = addr_reg;
	MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, addr->dreg, 0, obj->dreg);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

	/* Nullable case */
	MONO_START_BB (cfg, is_nullable_bb);

	{
		MonoInst *unbox_addr = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_NULLABLE_CLASS_UNBOX);
		MonoInst *unbox_call;
		MonoMethodSignature *unbox_sig;

		unbox_sig = (MonoMethodSignature *)mono_mempool_alloc0 (cfg->mempool, MONO_SIZEOF_METHOD_SIGNATURE + (1 * sizeof (MonoType *)));
		unbox_sig->ret = m_class_get_byval_arg (klass);
		unbox_sig->param_count = 1;
		unbox_sig->params [0] = mono_get_object_type ();

		if (cfg->llvm_only)
			unbox_call = mini_emit_llvmonly_calli (cfg, unbox_sig, &obj, unbox_addr );
		else
			unbox_call = mini_emit_calli (cfg, unbox_sig, &obj, unbox_addr , NULL, NULL);

		EMIT_NEW_VARLOADA_VREG (cfg, unbox_addr , unbox_call->dreg, m_class_get_byval_arg (klass));
		unbox_addr ->dreg = addr_reg;
	}

	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

	/* End */
	MONO_START_BB (cfg, end_bb);

	/* LDOBJ */
	EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), addr_reg, 0);

	return ins;
}

/*
 * Returns NULL and set the cfg exception on error.
 */
static MonoInst*
handle_alloc (MonoCompile *cfg, MonoClass *klass, gboolean for_box, int context_used)
{
	MonoInst *iargs [2];
	MonoJitICallId alloc_ftn;

	if (mono_class_get_flags (klass) & TYPE_ATTRIBUTE_ABSTRACT) {
		char* full_name = mono_type_get_full_name (klass);
		mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
		mono_error_set_member_access (cfg->error, "Cannot create an abstract class: %s", full_name);
		g_free (full_name);
		return NULL;
	}

	if (context_used) {
		gboolean known_instance_size = !mini_is_gsharedvt_klass (klass);

		/* The runtime wasm JIT can't use the managed allocator wrapper (it has CEE_MONO_TLS/atomic
		 * opcodes the interp can't transform, and it gets residualed into the interp on wasm) — fall
		 * through to the plain alloc icall, which the wasm backend lowers as a direct call_indirect. */
		MonoMethod *managed_alloc = COMPILE_WASM (cfg) ? NULL : mono_gc_get_managed_allocator (klass, for_box, known_instance_size);

		iargs [0] = mini_emit_get_rgctx_klass (cfg, context_used, klass, MONO_RGCTX_INFO_VTABLE);
		alloc_ftn = MONO_JIT_ICALL_ves_icall_object_new_specific;

		if (managed_alloc) {
			if (known_instance_size) {
				int size = mono_class_instance_size (klass);
				if (size < MONO_ABI_SIZEOF (MonoObject))
					g_error ("Invalid size %d for class %s", size, mono_type_get_full_name (klass));

				EMIT_NEW_ICONST (cfg, iargs [1], size);
			}
			return mono_emit_method_call (cfg, managed_alloc, iargs, NULL);
		}

		return mono_emit_jit_icall_id (cfg, alloc_ftn, iargs);
	}

	if (cfg->compile_aot && cfg->cbb->out_of_line && m_class_get_type_token (klass) && m_class_get_image (klass) == mono_defaults.corlib && !mono_class_is_ginst (klass)) {
		/* This happens often in argument checking code, eg. throw new FooException... */
		/* Avoid relocations and save some space by calling a helper function specialized to mscorlib */
		EMIT_NEW_ICONST (cfg, iargs [0], mono_metadata_token_index (m_class_get_type_token (klass)));
		alloc_ftn = MONO_JIT_ICALL_mono_helper_newobj_mscorlib;
	} else {
		MonoVTable *vtable = mono_class_vtable_checked (klass, cfg->error);

		if (!is_ok (cfg->error)) {
			mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
			return NULL;
		}

#if HOST_BROWSER
		/* wasm JIT, R305: bump-allocate inline from the thread's TLAB (OP_WASM_JIT_ALLOC_FAST), and call the
		 * allocator icall only when the op yields 0 -- TLAB exhausted, or the thread detached. This is the
		 * managed allocator wrapper's fast path without the wrapper, which a JIT call cannot reach anyway (see
		 * the comment above: it resolves to the interpreter, which cannot run its TLS opcodes). The op DEFINES
		 * the result vreg and the slow block overwrites it, so the fast path adds no second ref definition.
		 *
		 * NOT after method_to_ir: mono_decompose_vtype_opts lowers OP_BOX through mini_emit_box -> here and asserts
		 * the replacement stays in ONE basic block (decompose.c `cfg->cbb == first_bb`), which the slow block breaks
		 * -- it aborted boot in p28. Those late boxes take the plain icall, as they did before. The same reason is why
		 * decompose sets disable_inline_rgctx_fetch, which the inline rgctx fetch honours for its own blocks. */
		if (COMPILE_WASM (cfg) && !cfg->after_method_to_ir && !cfg->disable_inline_rgctx_fetch) {
			extern int mono_wasm_jit_inline_alloc;
			extern gint32 mono_wasm_jit_inline_alloc_sites;
			extern int mono_gc_wasm_inline_alloc_size (MonoClass *klass);
			int isize = mono_wasm_jit_inline_alloc ? mono_gc_wasm_inline_alloc_size (klass) : 0;
			if (isize > 0) {
				MonoBasicBlock *slow_bb, *end_bb;
				MonoInst *fast, *vt_arg, *call;
				NEW_BBLOCK (cfg, slow_bb);
				NEW_BBLOCK (cfg, end_bb);
				MONO_INST_NEW (cfg, fast, OP_WASM_JIT_ALLOC_FAST);
				fast->dreg = alloc_ireg_ref (cfg);
				fast->inst_p0 = vtable;
				fast->inst_c1 = isize;
				fast->type = STACK_OBJ;
				fast->klass = klass;
				MONO_ADD_INS (cfg->cbb, fast);
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, fast->dreg, 0);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, slow_bb);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);
				MONO_START_BB (cfg, slow_bb);
				slow_bb->out_of_line = TRUE;
				EMIT_NEW_VTABLECONST (cfg, vt_arg, vtable);
				call = mono_emit_jit_icall_id (cfg, MONO_JIT_ICALL_ves_icall_object_new_specific, &vt_arg);
				MONO_EMIT_NEW_UNALU (cfg, OP_MOVE, fast->dreg, call->dreg);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);
				MONO_START_BB (cfg, end_bb);
				mono_atomic_inc_i32 (&mono_wasm_jit_inline_alloc_sites);
				return fast;
			}
		}
#endif
		/* wasm JIT: skip the managed allocator wrapper (see above), use the alloc icall. */
		MonoMethod *managed_alloc = COMPILE_WASM (cfg) ? NULL : mono_gc_get_managed_allocator (klass, for_box, TRUE);

		if (managed_alloc) {
			int size = mono_class_instance_size (klass);
			if (size < MONO_ABI_SIZEOF (MonoObject))
				g_error ("Invalid size %d for class %s", size, mono_type_get_full_name (klass));

			EMIT_NEW_VTABLECONST (cfg, iargs [0], vtable);
			EMIT_NEW_ICONST (cfg, iargs [1], size);
			return mono_emit_method_call (cfg, managed_alloc, iargs, NULL);
		}
		alloc_ftn = MONO_JIT_ICALL_ves_icall_object_new_specific;
		EMIT_NEW_VTABLECONST (cfg, iargs [0], vtable);
	}

	return mono_emit_jit_icall_id (cfg, alloc_ftn, iargs);
}

/*
 * Box a gsharedvt Nullable<T> via a non-generic runtime helper, passing the value by
 * address and the concrete class from the rgctx. This avoids a per-T box wrapper that
 * cannot be emitted at AOT time when the consuming assembly runs interpreted.
 */
static MonoInst*
mini_emit_nullable_box_helper (MonoCompile *cfg, MonoInst *val, MonoClass *klass, int context_used)
{
	MonoInst *iargs [2], *addr, *var;

	var = get_vreg_to_inst (cfg, val->dreg);
	if (!var)
		var = mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (klass), OP_LOCAL, val->dreg);
	EMIT_NEW_VARLOADA (cfg, addr, var, var->inst_vtype);

	iargs [0] = addr;
	iargs [1] = mini_emit_get_rgctx_klass (cfg, context_used, klass, MONO_RGCTX_INFO_KLASS);
	return mono_emit_jit_icall (cfg, mono_helper_box_nullable, iargs);
}

/*
 * Returns NULL and set the cfg exception on error.
 */
MonoInst*
mini_emit_box (MonoCompile *cfg, MonoInst *val, MonoClass *klass, int context_used)
{
	MonoInst *alloc, *ins;

	if (G_UNLIKELY (m_class_is_byreflike (klass))) {
		mono_error_set_invalid_program (cfg->error, "Cannot box IsByRefLike type '%s.%s'", m_class_get_name_space (klass), m_class_get_name (klass));
		mono_cfg_set_exception (cfg, MONO_EXCEPTION_INVALID_PROGRAM);
		return NULL;
	}

	if (mono_class_is_nullable (klass)) {
		MonoMethod* method = get_method_nofail (klass, "Box", 1, 0);

		if (context_used) {
			if (cfg->llvm_only) {
				MonoInst *addr;
				MonoMethodSignature *sig = mono_method_signature_internal (method);
				if (mini_is_gsharedvt_klass (klass))
					return mini_emit_nullable_box_helper (cfg, val, klass, context_used);
				addr = emit_get_rgctx_method (cfg, context_used, method,
											  MONO_RGCTX_INFO_METHOD_FTNDESC);
				cfg->interp_in_signatures = g_slist_prepend_mempool (cfg->mempool, cfg->interp_in_signatures, sig);
				return mini_emit_llvmonly_calli (cfg, sig, &val, addr);
			} else {
				/* FIXME: What if the class is shared?  We might not
				   have to get the method address from the RGCTX. */
				MonoInst *addr = emit_get_rgctx_method (cfg, context_used, method,
														MONO_RGCTX_INFO_GENERIC_METHOD_CODE);
				MonoInst *rgctx = emit_get_rgctx (cfg, context_used);

				return mini_emit_calli (cfg, mono_method_signature_internal (method), &val, addr, NULL, rgctx);
			}
		} else {
			MonoInst *rgctx_arg = NULL;

			if (need_mrgctx_arg (cfg, method))
				rgctx_arg = emit_get_rgctx_method (cfg, context_used, method,
												   MONO_RGCTX_INFO_METHOD_RGCTX);

			return mini_emit_method_call_full (cfg, method, NULL, FALSE, &val, NULL, NULL, rgctx_arg);
		}
	}

	if (mini_is_gsharedvt_klass (klass)) {
		MonoBasicBlock *is_ref_bb, *is_nullable_bb, *end_bb;
		MonoInst *res, *is_ref, *src_var, *addr;
		int dreg;

		dreg = alloc_ireg (cfg);

		NEW_BBLOCK (cfg, is_ref_bb);
		NEW_BBLOCK (cfg, is_nullable_bb);
		NEW_BBLOCK (cfg, end_bb);
		is_ref = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_CLASS_BOX_TYPE);
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, is_ref->dreg, MONO_GSHAREDVT_BOX_TYPE_REF);
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBEQ, is_ref_bb);

		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, is_ref->dreg, MONO_GSHAREDVT_BOX_TYPE_NULLABLE);
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBEQ, is_nullable_bb);

		/* Non-ref case */
		alloc = handle_alloc (cfg, klass, TRUE, context_used);
		if (!alloc)
			return NULL;
		EMIT_NEW_STORE_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), alloc->dreg, MONO_ABI_SIZEOF (MonoObject), val->dreg);
		ins->opcode = OP_STOREV_MEMBASE;

		EMIT_NEW_UNALU (cfg, res, OP_MOVE, dreg, alloc->dreg);
		res->type = STACK_OBJ;
		res->klass = klass;
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

		/* Ref case */
		MONO_START_BB (cfg, is_ref_bb);

		/* val is a vtype, so has to load the value manually */
		src_var = get_vreg_to_inst (cfg, val->dreg);
		if (!src_var)
			src_var = mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (klass), OP_LOCAL, val->dreg);
		EMIT_NEW_VARLOADA (cfg, addr, src_var, src_var->inst_vtype);
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, dreg, addr->dreg, 0);
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

		/* Nullable case */
		MONO_START_BB (cfg, is_nullable_bb);

		if (cfg->llvm_only) {
			MonoInst *box_call = mini_emit_nullable_box_helper (cfg, val, klass, context_used);
			EMIT_NEW_UNALU (cfg, res, OP_MOVE, dreg, box_call->dreg);
			res->type = STACK_OBJ;
			res->klass = klass;
		} else {
			MonoInst *box_addr = mini_emit_get_gsharedvt_info_klass (cfg, klass,
										MONO_RGCTX_INFO_NULLABLE_CLASS_BOX);
			MonoInst *box_call;
			MonoMethodSignature *box_sig;

			/*
			 * klass is Nullable<T>, need to call Nullable<T>.Box () using a gsharedvt signature, but we cannot
			 * construct that method at JIT time, so have to do things by hand.
			 */
			box_sig = (MonoMethodSignature *)mono_mempool_alloc0 (cfg->mempool, MONO_SIZEOF_METHOD_SIGNATURE + (1 * sizeof (MonoType *)));
			box_sig->ret = mono_get_object_type ();
			box_sig->param_count = 1;
			box_sig->params [0] = m_class_get_byval_arg (klass);

			box_call = mini_emit_calli (cfg, box_sig, &val, box_addr, NULL, NULL);
			EMIT_NEW_UNALU (cfg, res, OP_MOVE, dreg, box_call->dreg);
			res->type = STACK_OBJ;
			res->klass = klass;
		}

		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

		MONO_START_BB (cfg, end_bb);

		return res;
	}

	alloc = handle_alloc (cfg, klass, TRUE, context_used);
	if (!alloc)
		return NULL;

	EMIT_NEW_STORE_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), alloc->dreg, MONO_ABI_SIZEOF (MonoObject), val->dreg);
	return alloc;
}

static gboolean
method_needs_stack_walk (MonoCompile *cfg, MonoMethod *cmethod)
{
	if (cmethod->klass == mono_defaults.systemtype_class) {
		if (!strcmp (cmethod->name, "GetType"))
			return TRUE;
	}

	/*
	 * Methods which do stack walks are marked with [System.Security.DynamicSecurityMethod] in the bcl.
	 * This check won't work for StackCrawlMark.LookForMyCallersCaller, but thats not currently by the
	 * stack walk code anyway.
	 */
	return (cmethod->flags & METHOD_ATTRIBUTE_REQSECOBJ) != 0;
}

G_GNUC_UNUSED MonoInst*
mini_handle_enum_has_flag (MonoCompile *cfg, MonoClass *klass, MonoInst *enum_this, int enum_val_reg, MonoInst *enum_flag)
{
	MonoType *enum_type = mono_type_get_underlying_type (m_class_get_byval_arg (klass));
	guint32 load_opc = mono_type_to_load_membase (cfg, enum_type);
	gboolean is_i4;

	switch (enum_type->type) {
	case MONO_TYPE_I8:
	case MONO_TYPE_U8:
#if SIZEOF_REGISTER == 8
	case MONO_TYPE_I:
	case MONO_TYPE_U:
#endif
		is_i4 = FALSE;
		break;
	default:
		is_i4 = TRUE;
		break;
	}

	{
		MonoInst *load = NULL, *and_, *cmp, *ceq;
		int enum_reg = is_i4 ? alloc_ireg (cfg) : alloc_lreg (cfg);
		int and_reg = is_i4 ? alloc_ireg (cfg) : alloc_lreg (cfg);
		int dest_reg = alloc_ireg (cfg);

		if (enum_this) {
			EMIT_NEW_LOAD_MEMBASE (cfg, load, load_opc, enum_reg, enum_this->dreg, 0);
		} else {
			g_assert (enum_val_reg != -1);
			enum_reg = enum_val_reg;
		}
		EMIT_NEW_BIALU (cfg, and_, is_i4 ? OP_IAND : OP_LAND, and_reg, enum_reg, enum_flag->dreg);
		EMIT_NEW_BIALU (cfg, cmp, is_i4 ? OP_ICOMPARE : OP_LCOMPARE, -1, and_reg, enum_flag->dreg);
		EMIT_NEW_UNALU (cfg, ceq, is_i4 ? OP_ICEQ : OP_LCEQ, dest_reg, -1);

		ceq->type = STACK_I4;

		if (!is_i4) {
			load = load ? mono_decompose_opcode (cfg, load) : NULL;
			and_ = mono_decompose_opcode (cfg, and_);
			cmp = mono_decompose_opcode (cfg, cmp);
			ceq = mono_decompose_opcode (cfg, ceq);
		}

		return ceq;
	}
}

static void
emit_set_deopt_il_offset (MonoCompile *cfg, int offset)
{
	MonoInst *ins;

	if (!(cfg->deopt && cfg->method == cfg->current_method))
		return;

	EMIT_NEW_VARLOADA (cfg, ins, cfg->il_state_var, NULL);
	MONO_EMIT_NEW_STORE_MEMBASE_IMM (cfg, OP_STOREI4_MEMBASE_IMM, ins->dreg, MONO_STRUCT_OFFSET (MonoMethodILState, il_offset), offset);
}

static MonoInst*
emit_get_rgctx_dele_tramp_info (MonoCompile *cfg, int context_used,
								MonoClass *klass, MonoMethod *method, gboolean is_virtual, MonoRgctxInfoType rgctx_type)
{
	MonoDelegateClassMethodPair *info;
	MonoJumpInfoRgctxEntry *entry;

	info = (MonoDelegateClassMethodPair *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoDelegateClassMethodPair));
	info->klass = klass;
	info->method = method;
	info->is_virtual = is_virtual;

	if (!context_used) {
		MonoInst *ins;

		g_assert (rgctx_type == MONO_RGCTX_INFO_DELEGATE_TRAMP_INFO);
		if (cfg->compile_aot) {
			EMIT_NEW_AOTCONST (cfg, ins, MONO_PATCH_INFO_DELEGATE_INFO, info);
		} else {
			MonoDelegateTrampInfo *tramp_info = mono_create_delegate_trampoline_info (klass, method, is_virtual);
			EMIT_NEW_PCONST (cfg, ins, WJ_NAMED (cfg, tramp_info, WJ_SYM_PATCH + MONO_PATCH_INFO_DELEGATE_INFO, tramp_info));
		}
		return ins;
	}

	entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_DELEGATE_INFO, info, rgctx_type);

	return emit_rgctx_fetch (cfg, context_used, entry);
}

/*
 * Returns NULL and set the cfg exception on error.
 */
static G_GNUC_UNUSED MonoInst*
handle_delegate_ctor (MonoCompile *cfg, MonoClass *klass, MonoInst *target, MonoMethod *method, int target_method_context_used, int invoke_context_used, gboolean is_virtual)
{
	MonoInst *ptr;
	int dreg;
	MonoInst *obj, *info_ins;

	if (is_virtual && !cfg->llvm_only) {
		MonoMethod *invoke = mono_get_delegate_invoke_internal (klass);
		g_assert (invoke);

		//FIXME verify & fix any issue with removing invoke_context_used restriction
		if (invoke_context_used || !mono_get_delegate_virtual_invoke_impl (mono_method_signature_internal (invoke), target_method_context_used ? NULL : method))
			return NULL;
	}

	obj = handle_alloc (cfg, klass, FALSE, invoke_context_used);
	if (!obj)
		return NULL;

	/* Inline the contents of mini_init_delegate */

	/* Set target field */
	/* Optimize away setting of NULL target */
	if (!MONO_INS_IS_PCONST_NULL (target)) {
		if (!(method->flags & METHOD_ATTRIBUTE_STATIC)) {
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, target->dreg, 0);
			MONO_EMIT_NEW_COND_EXC (cfg, EQ, "NullReferenceException");
		}
		if (!mini_debug_options.weak_memory_model)
			mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, target), target->dreg);
		if (cfg->gen_write_barriers) {
			dreg = alloc_preg (cfg);
			EMIT_NEW_BIALU_IMM (cfg, ptr, OP_PADD_IMM, dreg, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, target));
			mini_emit_write_barrier (cfg, ptr, target);
		}
	}

	info_ins = emit_get_rgctx_dele_tramp_info (cfg, target_method_context_used | invoke_context_used, klass, method, is_virtual, MONO_RGCTX_INFO_DELEGATE_TRAMP_INFO);

	/* The wasm JIT compiles with cfg->llvm_only FALSE inside an llvm-only RUNTIME. There a MonoDelegateTrampInfo's
	 * method_ptr and invoke_impl hold the MonoFtnDesc*s mini_llvmonly_init_delegate caches in them, not code
	 * addresses, so the stores below would copy a descriptor's ADDRESS into del->method_ptr, and an AOT
	 * delegate-invoke wrapper then call_indirects it ("table index is out of bounds", R376: JIT'd IKVM.CoreLib
	 * handing a lambda to AOT'd ConditionalWeakTable.GetValue). So initialize the delegate the llvm-only way.
	 * invoke_info is stored as well because the JIT's delegate dispatch reads its recipe from it; interp_init_delegate
	 * publishes the same (class, method) info for a non-virtual delegate. */
	if (cfg->llvm_only || (COMPILE_WASM (cfg) && mono_llvm_only)) {
		MonoInst *args [] = {
			obj,
			info_ins
		};
		if (COMPILE_WASM (cfg) && !is_virtual)
			MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, invoke_info), info_ins->dreg);
		mono_emit_jit_icall (cfg, mini_llvmonly_init_delegate, args);
		return obj;
	}

	/* Set invoke_info field */
	MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, invoke_info), info_ins->dreg);

	/* Set method field */
	if (target_method_context_used || invoke_context_used) {
		// We copy from the delegate trampoline info as it's faster than a rgctx fetch
		dreg = alloc_preg (cfg);
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, dreg, info_ins->dreg, MONO_STRUCT_OFFSET (MonoDelegateTrampInfo, method));
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, method), dreg);
	} else {
		// This is emitted as a constant store for the non-shared case.
		MonoInst *method_ins = emit_get_rgctx_method (cfg, target_method_context_used, method, MONO_RGCTX_INFO_METHOD);
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, method), method_ins->dreg);
	}

	/* Set invoke_impl field */
	dreg = alloc_preg (cfg);
	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, dreg, info_ins->dreg, MONO_STRUCT_OFFSET (MonoDelegateTrampInfo, invoke_impl));
	MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, invoke_impl), dreg);

	if (!is_virtual) {
		dreg = alloc_preg (cfg);
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, dreg, info_ins->dreg, MONO_STRUCT_OFFSET (MonoDelegateTrampInfo, method_ptr));
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, method_ptr), dreg);
	}

	if (is_virtual) {
		dreg = alloc_preg (cfg);
		MONO_EMIT_NEW_ICONST (cfg, dreg, 1);
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI1_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, method_is_virtual), dreg);
	}

	/* All the checks which are in mono_delegate_ctor () are done by the delegate trampoline */

	return obj;
}

static MonoInst*
mono_emit_cached_localloc (MonoCompile *cfg, int cache_index, int new_size)
{
	g_assert (cache_index < (int)G_N_ELEMENTS (cfg->localloc_cache));
	MonoCachedLocallocInfo *info = &cfg->localloc_cache [cache_index];

	// Create var or update the size. All locallocs will be patched to the max size after IR code emit ends.
	if (info->alloc_size == 0) {
		info->addr_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
		info->alloc_size = new_size;
	} else if (info->alloc_size < new_size) {
		info->alloc_size = new_size;
	}

	int cache_dreg = info->addr_var->dreg;
	MonoInst* ins;
	MonoBasicBlock *done_bb;

	NEW_BBLOCK (cfg, done_bb);

	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, cache_dreg, 0);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, done_bb);

	// If we have no localloc-ed memory, allocate it now and save it in the cache
	MONO_INST_NEW (cfg, ins, OP_LOCALLOC_IMM);
	ins->dreg = alloc_preg (cfg);
	ins->inst_imm = new_size;
	MONO_ADD_INS (cfg->cbb, ins);

	info->localloc_ins = g_slist_append (info->localloc_ins, ins);

	MONO_EMIT_NEW_UNALU (cfg, OP_MOVE, cache_dreg, ins->dreg);

	// Return the value from the cache
	MONO_START_BB (cfg, done_bb);
	EMIT_NEW_UNALU (cfg, ins, OP_MOVE, alloc_preg (cfg), cache_dreg);
	return ins;
}

/*
 * handle_constrained_gsharedvt_call:
 *
 *   Handle constrained calls where the receiver is a gsharedvt type.
 * Return the instruction representing the call. Set the cfg exception on failure.
 */
static MonoInst*
handle_constrained_gsharedvt_call (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodSignature *fsig, MonoInst **sp, MonoClass *constrained_class,
								   gboolean *ref_emit_widen)
{
	MonoInst *ins = NULL;
	gboolean emit_widen = *ref_emit_widen;
	gboolean supported;
	MonoJumpInfoVirtMethod *info;
	MonoJumpInfoRgctxEntry *entry;
	MonoInst *call_info_ins;
	int context_used;
	MonoBasicBlock *end_bb = NULL, *slowpath_bb = NULL;
	MonoInst *calls [2];
	MonoInst *args [7];
	MonoInst *orig_receiver = sp [0];

	/*
	 * The calls are of the form:
	 * .constrained T_GSHAREDVT
	 * callvirt <method>
	 *
	 * There are 3 basic cases:
	 * - T is a vtype and the called method is a vtype method (ie. on T).
	 *   In this case a normal call is made.
	 * - T is a vtype, and the called method is a method on a reference type
	 *   (i.e. a method on Object/Valuetype/Enum)
	 *   In this case the receiver needs to be boxed.
	 * - T is a reference type.
	 *   In this case, it needs to be dereferenced (since its type is T&), and
	 *   a virtual call is made based on its runtime type.
	 *
	 * This is implemented by precomputing some data into an rgctx slot, then
	 * passing that data to jit icalls.
	 */
	supported = ((cmethod->klass == mono_defaults.object_class) || mono_class_is_interface (cmethod->klass) || (!m_class_is_valuetype (cmethod->klass) && m_class_get_image (cmethod->klass) != mono_defaults.corlib));
	if (supported)
		supported = (MONO_TYPE_IS_VOID (fsig->ret) || MONO_TYPE_IS_PRIMITIVE (fsig->ret) || MONO_TYPE_IS_REFERENCE (fsig->ret) || MONO_TYPE_ISSTRUCT (fsig->ret) || m_class_is_enumtype (mono_class_from_mono_type_internal (fsig->ret)) || mini_is_gsharedvt_type (fsig->ret));
	if (supported) {
		if (fsig->param_count == 0 || (!fsig->hasthis && fsig->param_count == 1)) {
			supported = TRUE;
		} else {
			supported = TRUE;
			for (int i = 0; i < fsig->param_count; ++i) {
				if (!(m_type_is_byref (fsig->params [i]) || MONO_TYPE_IS_PRIMITIVE (fsig->params [i]) || MONO_TYPE_IS_REFERENCE (fsig->params [i]) || MONO_TYPE_ISSTRUCT (fsig->params [i]) || mini_is_gsharedvt_type (fsig->params [i])))
					supported = FALSE;
			}
		}
	}
	if (!supported)
		GSHAREDVT_FAILURE (CEE_CALLVIRT);

	/* rgctx entry containing precomputed data */
	context_used = mono_method_check_context_used (cmethod) | mono_class_check_context_used (constrained_class);

	info = (MonoJumpInfoVirtMethod *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoJumpInfoVirtMethod));
	info->klass = constrained_class;
	info->method = cmethod;

	entry = mono_patch_info_rgctx_entry_new (cfg->mempool, cfg->method, context_used_is_mrgctx (cfg, context_used), MONO_PATCH_INFO_VIRT_METHOD, info, MONO_RGCTX_INFO_GSHAREDVT_CONSTRAINED_CALL_INFO);
	call_info_ins = emit_rgctx_fetch (cfg, context_used, entry);

	/*
	 * Fastpath: call mono_gsharedvt_constrained_call_fast, which returns
	 * both the boxed/unboxed etc. receiver and the address to call, then
	 * do an indirect call.
	 */
	calls [0] = NULL;
	// FIXME: Add more cases
	if (fsig->hasthis && (fsig->ret->type == MONO_TYPE_VOID || MONO_TYPE_IS_PRIMITIVE (fsig->ret) || MONO_TYPE_IS_REFERENCE (fsig->ret)) && !mini_is_gsharedvt_signature (fsig)) {
		/* Call mono_gsharedvt_constrained_call_fast (receiver, info, &new_receiver) */
		args [0] = sp [0];
		args [1] = call_info_ins;
		int receiver_vreg = alloc_preg (cfg);
		MONO_EMIT_NEW_PCONST (cfg, receiver_vreg, NULL);
		EMIT_NEW_VARLOADA_VREG (cfg, args [2], receiver_vreg, mono_get_int_type ());

		/* This returns the address/ftndesc to call */
		MonoInst *code_ins = mono_emit_jit_icall (cfg, mono_gsharedvt_constrained_call_fast, args);

		NEW_BBLOCK (cfg, end_bb);
		NEW_BBLOCK (cfg, slowpath_bb);

		/* If NULL, go to slowpath */
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, code_ins->dreg, 0);
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, slowpath_bb);

		/* Change the receiver to the new receiver returned by mono_gsharedvt_constrained_call_fast () */
		int tmp_reg = alloc_preg (cfg);
		EMIT_NEW_UNALU (cfg, ins, OP_MOVE, tmp_reg, receiver_vreg);
		sp [0] = ins;

		if (cfg->llvm_only)
			calls [0] = mini_emit_llvmonly_calli (cfg, fsig, sp, code_ins);
		else
			calls [0] = mini_emit_calli (cfg, fsig, sp, code_ins, NULL, NULL);

		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

		MONO_START_BB (cfg, slowpath_bb);
	}

	/*
	 * Slowpath: store the arguments to an array on the stack, then call
	 * mono_gsharedvt_constrained_call () which computes the target method and calls it using
	 * runtime invoke.
	 */
	if (fsig->hasthis)
		args [0] = orig_receiver;
	else
		EMIT_NEW_PCONST (cfg, args [0], NULL);
	args [1] = emit_get_rgctx_method (cfg, mono_method_check_context_used (cmethod), cmethod, MONO_RGCTX_INFO_METHOD);
	args [2] = mini_emit_get_rgctx_klass (cfg, mono_class_check_context_used (constrained_class), constrained_class, MONO_RGCTX_INFO_KLASS);
	args [3] = call_info_ins;

	MonoInst *is_gsharedvt_ins = NULL, *args_ins = NULL;

	/* !fsig->hasthis is for the wrapper for the Object.GetType () icall or static virtual methods */
	if ((fsig->hasthis || m_method_is_static (cmethod)) && fsig->param_count) {
		/* Call mono_gsharedvt_constrained_call () */
		gboolean has_gsharedvt = FALSE;
		for (int i = 0; i < fsig->param_count; ++i) {
			if (mini_is_gsharedvt_type (fsig->params [i]))
				has_gsharedvt = TRUE;
		}

		/* Pass an array of bools which signal whenever the corresponding argument is a gsharedvt ref type */
		if (has_gsharedvt) {
			is_gsharedvt_ins = mono_emit_cached_localloc (cfg, 0, fsig->param_count);
		} else {
			EMIT_NEW_PCONST (cfg, is_gsharedvt_ins, 0);
		}
		/* Pass the arguments using a localloc-ed array using the format expected by runtime_invoke () */
		args_ins = mono_emit_cached_localloc (cfg, 1, fsig->param_count * sizeof (target_mgreg_t));

		for (int i = 0; i < fsig->param_count; ++i) {
			int addr_reg;

			if (mini_is_gsharedvt_type (fsig->params [i])) {
				ins = mini_emit_get_gsharedvt_info_klass (cfg, mono_class_from_mono_type_internal (fsig->params [i]), MONO_RGCTX_INFO_CLASS_BOX_TYPE);
				MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI1_MEMBASE_REG, is_gsharedvt_ins->dreg, i, ins->dreg);
			} else if (has_gsharedvt) {
				MONO_EMIT_NEW_STORE_MEMBASE_IMM (cfg, OP_STOREI1_MEMBASE_IMM, is_gsharedvt_ins->dreg, i, 0);
			}

			MonoInst *arg = sp [i + fsig->hasthis];
			if (mini_is_gsharedvt_type (fsig->params [i]) || MONO_TYPE_IS_PRIMITIVE (fsig->params [i]) || MONO_TYPE_ISSTRUCT (fsig->params [i])) {
				EMIT_NEW_VARLOADA_VREG (cfg, ins, arg->dreg, fsig->params [i]);
				addr_reg = ins->dreg;
				EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, args_ins->dreg, i * sizeof (target_mgreg_t), addr_reg);
			} else {
				EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, args_ins->dreg, i * sizeof (target_mgreg_t), arg->dreg);
			}
		}
	} else {
		EMIT_NEW_ICONST (cfg, is_gsharedvt_ins, 0);
		EMIT_NEW_ICONST (cfg, args_ins, 0);
	}

	args [4] = is_gsharedvt_ins;
	args [5] = args_ins;

	ins = mono_emit_jit_icall (cfg, mono_gsharedvt_constrained_call, args);
	emit_widen = FALSE;

	/* Unbox the return value */
	if (mini_is_gsharedvt_type (fsig->ret)) {
		ins = handle_unbox_gsharedvt (cfg, mono_class_from_mono_type_internal (fsig->ret), ins);
	} else if (MONO_TYPE_IS_PRIMITIVE (fsig->ret) || MONO_TYPE_ISSTRUCT (fsig->ret) || m_class_is_enumtype (mono_class_from_mono_type_internal (fsig->ret))) {
		MonoInst *add;

		/* Unbox */
		NEW_BIALU_IMM (cfg, add, OP_ADD_IMM, alloc_dreg (cfg, STACK_MP), ins->dreg, MONO_ABI_SIZEOF (MonoObject));
		MONO_ADD_INS (cfg->cbb, add);
		/* Load value */
		NEW_LOAD_MEMBASE_TYPE (cfg, ins, fsig->ret, add->dreg, 0);
		MONO_ADD_INS (cfg->cbb, ins);
	}
	calls [1] = ins;

	/* Merge fastpath/slowpath */
	if (slowpath_bb) {
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);
		MONO_START_BB (cfg, end_bb);
	}
	if (calls [0] && fsig->ret->type != MONO_TYPE_VOID)
		calls [0]->dreg = calls [1]->dreg;

	*ref_emit_widen = emit_widen;

	return calls [1];

 exception_exit:
	return NULL;
}

static void
mono_emit_load_got_addr (MonoCompile *cfg)
{
	MonoInst *getaddr, *dummy_use;

	if (!cfg->got_var || cfg->got_var_allocated)
		return;

	MONO_INST_NEW (cfg, getaddr, OP_LOAD_GOTADDR);
	getaddr->cil_code = cfg->header->code;
	getaddr->dreg = cfg->got_var->dreg;

	/* Add it to the start of the first bblock */
	if (cfg->bb_entry->code) {
		getaddr->next = cfg->bb_entry->code;
		cfg->bb_entry->code = getaddr;
	}
	else
		MONO_ADD_INS (cfg->bb_entry, getaddr);

	cfg->got_var_allocated = TRUE;

	/*
	 * Add a dummy use to keep the got_var alive, since real uses might
	 * only be generated by the back ends.
	 * Add it to end_bblock, so the variable's lifetime covers the whole
	 * method.
	 * It would be better to make the usage of the got var explicit in all
	 * cases when the backend needs it (i.e. calls, throw etc.), so this
	 * wouldn't be needed.
	 */
	NEW_DUMMY_USE (cfg, dummy_use, cfg->got_var);
	MONO_ADD_INS (cfg->bb_exit, dummy_use);
}

static MonoMethod*
get_constrained_method (MonoCompile *cfg, MonoImage *image, guint32 token,
						MonoMethod *cil_method, MonoClass *constrained_class,
						MonoGenericContext *generic_context)
{
	MonoMethod *cmethod = cil_method;
	gboolean constrained_is_generic_param =
		m_class_get_byval_arg (constrained_class)->type == MONO_TYPE_VAR ||
		m_class_get_byval_arg (constrained_class)->type == MONO_TYPE_MVAR;

	if (cfg->current_method->wrapper_type != MONO_WRAPPER_NONE) {
		if (cfg->verbose_level > 2)
			printf ("DM Constrained call to %s\n", mono_type_get_full_name (constrained_class));
		if (!(constrained_is_generic_param &&
			  cfg->gshared)) {
			cmethod = mono_get_method_constrained_with_method (image, cil_method, constrained_class, generic_context, cfg->error);
			CHECK_CFG_ERROR;
		}
	} else {
		if (cfg->verbose_level > 2)
			printf ("Constrained call to %s\n", mono_type_get_full_name (constrained_class));

		if (constrained_is_generic_param && cfg->gshared) {
			/*
			 * This is needed since get_method_constrained can't find
			 * the method in klass representing a type var.
			 * The type var is guaranteed to be a reference type in this
			 * case.
			 */
			if (!mini_is_gsharedvt_klass (constrained_class))
				g_assert (!m_class_is_valuetype (cmethod->klass));
		} else {
			cmethod = mono_get_method_constrained_checked (image, token, constrained_class, generic_context, &cil_method, cfg->error);
			CHECK_CFG_ERROR;
		}
	}
	return cmethod;

 mono_error_exit:
	return NULL;
}

static gboolean
method_does_not_return (MonoMethod *method)
{
	// FIXME: Under netcore, these are decorated with the [DoesNotReturn] attribute
	return m_class_get_image (method->klass) == mono_defaults.corlib &&
		!strcmp (m_class_get_name (method->klass), "ThrowHelper") &&
		strstr (method->name, "Throw") == method->name &&
		!method->is_inflated;
}

static int inline_limit, llvm_jit_inline_limit, llvm_aot_inline_limit;
static gboolean inline_limit_inited;

static gboolean mono_method_check_inlining_limit (MonoCompile *cfg, MonoMethod *method, int limit_override);

gboolean
mono_method_check_inlining (MonoCompile *cfg, MonoMethod *method)
{
	return mono_method_check_inlining_limit (cfg, method, 0);
}

/* R316f: the ordinary inliner's gate, with a refusal the size gate did not already record counted as OTHER. */
static gboolean
wj_check_inlining_t2 (MonoCompile *cfg, MonoMethod *method)
{
	gboolean ok;
	cfg->wasm_t2r_noted = FALSE;
	cfg->wasm_t2r_why = NULL;
	ok = mono_method_check_inlining (cfg, method);
#ifdef HOST_BROWSER
	if (!ok && !cfg->wasm_t2r_noted)
		wj_t2_refuse (cfg, method, WJ_T2R_OTHER, 0, 0, cfg->wasm_t2r_why);
#endif
	return ok;
}

/*
 * As mono_method_check_inlining, but with an optional IL-size LIMIT OVERRIDE (0 = use the global one).
 *
 * This exists because the global limit is not reachable any other way, and it is what bounds guarded
 * devirtualized inlining. The size test below is INSIDE this function, so a caller that applies its own
 * cap afterwards can only ever make the limit smaller -- which is why MONO_WASM_JIT_GUARDED_INLINE_SIZE
 * measured `size` refusals of exactly 0 over 16,110 sites: every candidate reaching it was already under
 * 20 bytes. A second cap after a first cap is not a knob, it is decoration.
 *
 * Why a bigger limit is worth having HERE specifically, when R118 closed raising it globally: R118
 * measured the NON-VIRTUAL remainder (bodies +3.5-4.4%, calls per method UP 1.0%, saturating by 60),
 * because that is the only population mono's inliner can reach -- the gate at the call site admits a
 * virtual site only if the target is FINAL, and IKVM emits callvirt for every non-final Java method. A
 * guarded devirtualized site is a different population, and HotSpot sizes the difference: -XX:-Inline is
 * 1.205x stock, while MaxInlineSize=20 (mono's limit) is 1.132x -- so 13.2 of those 20.5 points need a
 * limit above 20 and are unreachable while this function caps everything at 20.
 */
#ifdef HOST_BROWSER
/* MONO_WASM_JIT_INLINE_LEAF support: TRUE iff the IL makes no call and allocates nothing. Reads only the
 * raw IL the header SUMMARY already located -- no locals signature is parsed, so nothing here can load a
 * class (and through it reach IKVM's classloader) from inside a compile. Undecodable IL answers FALSE. */
static gboolean
wj_il_is_call_free (const unsigned char *code, guint32 size)
{
	const unsigned char *ip = code, *end = code + size;
	while (ip < end) {
		MonoOpcodeEnum op;
		const unsigned char *p = ip;
		int n = mono_opcode_value_and_size (&p, end, &op);
		if (n <= 0)
			return FALSE;
		switch (op) {
		case MONO_CEE_CALL: case MONO_CEE_CALLVIRT: case MONO_CEE_CALLI: case MONO_CEE_JMP:
		case MONO_CEE_NEWOBJ: case MONO_CEE_NEWARR: case MONO_CEE_BOX: case MONO_CEE_LOCALLOC:
		case MONO_CEE_THROW: case MONO_CEE_RETHROW: case MONO_CEE_LDFTN: case MONO_CEE_LDVIRTFTN:
		case MONO_CEE_MKREFANY:
			return FALSE;
		default:
			break;
		}
		ip += n;
	}
	return TRUE;
}

/* R318 (plan Phase 3.4, MONO_WASM_JIT_INLINE_COLD_THROW): the callee's IL size NOT counting straight-line segments
 * that end in `throw`. Such a segment has no branch inside it, so every execution that enters it throws: its bytes
 * only run on a failing path -- Java's `if (bad) throw new X(String.format(...))`, whose message building is what
 * pushes a two-comparison bounds check such as commons-lang3's Validate.inclusiveBetween (14 k calls/tick left
 * standing in tier-2 bodies, R316) past the limit. A segment starts at 0, at every branch target and after every
 * unconditional transfer. Pure IL decoding, as wj_il_is_call_free: nothing here resolves a token. Anything
 * undecodable, out of range or longer than the scan bound answers the full size, i.e. changes nothing. */
#define WJ_HOT_SCAN_MAX 1024
/* MONO_WASM_JIT_INLINE_FWD (G6, findings M48): is this body only a forwarder -- `ldarg*; call|callvirt <m>; ret`? A wrapper,
 * a bridge or an IKVM default-method forwarder (`ldarg*; call I::<default>m; ret`) has this shape; inlining one adds no code
 * of its own, so it should not spend a level of the inline depth cap. Reads only the IL bytes. */
static gboolean
wj_il_is_forwarder (const unsigned char *code, guint32 size)
{
	guint32 i = 0;
	if (!code)
		return FALSE;
	while (i < size) {
		guint8 op = code [i];
		if (op >= CEE_LDARG_0 && op <= CEE_LDARG_3)
			i += 1;
		else if (op == CEE_LDARG_S)
			i += 2;
		else if (op == CEE_PREFIX1 && i + 1 < size && code [i + 1] == (CEE_LDARG & 0xff))
			i += 4;
		else
			break;
	}
	if (i + 6 != size || (code [i] != CEE_CALL && code [i] != CEE_CALLVIRT))
		return FALSE;
	return code [i + 5] == CEE_RET;
}

static guint32
wj_il_hot_size (const unsigned char *code, guint32 size)
{
	guint8 seg [WJ_HOT_SCAN_MAX + 1];
	const unsigned char *ip, *end = code + size;
	guint32 cold = 0, begin = 0;
	int last_op = -1;

	if (!code || size > WJ_HOT_SCAN_MAX)
		return size;
	memset (seg, 0, size + 1);
	seg [0] = 1;
	for (ip = code; ip < end;) {
		const unsigned char *p = ip;
		MonoOpcodeEnum op;
		int n = mono_opcode_value_and_size (&p, end, &op);
		gint64 next, t;
		if (n <= 0 || ip + n > end)
			return size;
		next = (gint64) (ip - code) + n;
		switch (mono_opcodes [op].argument) {
		case MonoShortInlineBrTarget:
			t = next + (gint8) ip [n - 1];
			if (t < 0 || t > (gint64) size)
				return size;
			seg [t] = 1;
			break;
		case MonoInlineBrTarget:
			t = next + (gint32) read32 (ip + n - 4);
			if (t < 0 || t > (gint64) size)
				return size;
			seg [t] = 1;
			break;
		case MonoInlineSwitch: {
			guint32 cnt = read32 (ip + 1), j;
			if ((gint64) 5 + 4 * (gint64) cnt != n)
				return size;
			for (j = 0; j < cnt; ++j) {
				t = next + (gint32) read32 (ip + 5 + 4 * j);
				if (t < 0 || t > (gint64) size)
					return size;
				seg [t] = 1;
			}
			break;
		}
		default:
			break;
		}
		if (mono_opcodes [op].flow_type == MONO_FLOW_BRANCH || mono_opcodes [op].flow_type == MONO_FLOW_RETURN ||
		    mono_opcodes [op].flow_type == MONO_FLOW_ERROR)
			seg [next] = 1;
		ip += n;
	}
	for (ip = code; ip < end;) {
		const unsigned char *p = ip;
		MonoOpcodeEnum op;
		int n = mono_opcode_value_and_size (&p, end, &op);
		guint32 off = (guint32) (ip - code);
		if (off != begin && seg [off]) {
			if (last_op == MONO_CEE_THROW)
				cold += off - begin;
			begin = off;
		}
		last_op = op;
		ip += n;
	}
	if (last_op == MONO_CEE_THROW)
		cold += size - begin;
	return size - cold;
}

static gboolean
wj_il_is_ldloc (int op)
{
	return (op >= MONO_CEE_LDLOC_0 && op <= MONO_CEE_LDLOC_3) || op == MONO_CEE_LDLOC_S || op == MONO_CEE_LDLOC;
}

static gboolean
wj_il_is_stloc (int op)
{
	return (op >= MONO_CEE_STLOC_0 && op <= MONO_CEE_STLOC_3) || op == MONO_CEE_STLOC_S || op == MONO_CEE_STLOC;
}

/* MONO_WASM_JIT_INLINE_CAST_DISCOUNT (knob comment in mini-wasm.c): the IL bytes of a method's castclass instructions,
 * and of each whole IKVM_CAST_MEMO sequence around one (`dup; ldloc m; beq HIT; castclass T; dup; stloc m; br DONE; HIT:
 * pop; ldloc m`, IKVM compiler.cs EmitRetypedFieldCastMemo). A castclass cannot be told from metadata-free IL to be a
 * lazy-linking cast rather than a Java checkcast; both lower to a few loads and a compare here (CAST_ELIM, CLASS_RECORD)
 * and neither brings a call site into the caller. Pure IL decoding, as wj_il_hot_size; 0 on anything undecodable. */
static guint32
wj_il_cast_bytes (const unsigned char *code, guint32 size)
{
	guint16 ops [WJ_HOT_SCAN_MAX], offs [WJ_HOT_SCAN_MAX + 1];
	const unsigned char *ip, *end = code + size;
	guint32 n = 0, i, bytes = 0;

	if (!code || size > WJ_HOT_SCAN_MAX)
		return 0;
	for (ip = code; ip < end;) {
		const unsigned char *p = ip;
		MonoOpcodeEnum op;
		int len = mono_opcode_value_and_size (&p, end, &op);
		if (len <= 0 || ip + len > end || n >= WJ_HOT_SCAN_MAX)
			return 0;
		ops [n] = (guint16) op;
		offs [n++] = (guint16) (ip - code);
		ip += len;
	}
	offs [n] = (guint16) size;
	for (i = 0; i < n; ++i) {
		if (ops [i] != MONO_CEE_CASTCLASS)
			continue;
		if (i >= 3 && i + 5 < n && ops [i - 3] == MONO_CEE_DUP && wj_il_is_ldloc (ops [i - 2]) &&
		    (ops [i - 1] == MONO_CEE_BEQ_S || ops [i - 1] == MONO_CEE_BEQ) && ops [i + 1] == MONO_CEE_DUP &&
		    wj_il_is_stloc (ops [i + 2]) && (ops [i + 3] == MONO_CEE_BR_S || ops [i + 3] == MONO_CEE_BR) &&
		    ops [i + 4] == MONO_CEE_POP && wj_il_is_ldloc (ops [i + 5])) {
			bytes += offs [i + 6] - offs [i - 3];   /* the memo sequence, castclass included */
			i += 5;
		} else {
			bytes += offs [i + 1] - offs [i];
		}
	}
	return bytes;
}
#endif

/* R316g: every refusal below names its gate for `[wasm-jit t2 refused]` (read only by wj_check_inlining_t2). */
#define WJ_T2R_WHY(msg) do { cfg->wasm_t2r_why = (msg); return FALSE; } while (0)
static gboolean
mono_method_check_inlining_limit (MonoCompile *cfg, MonoMethod *method, int limit_override)
{
	MonoMethodHeaderSummary header;
	MonoVTable *vtable;
	int limit;
#ifdef MONO_ARCH_SOFT_FLOAT_FALLBACK
	MonoMethodSignature *sig = mono_method_signature_internal (method);
	int i;
#endif

	if (cfg->disable_inline)
		WJ_T2R_WHY ("disable_inline");
	if (cfg->gsharedvt)
		WJ_T2R_WHY ("gsharedvt");

	if (cfg->inline_depth > (cfg->wasm_inline_depth_cap > 0 ? cfg->wasm_inline_depth_cap : 10)) {
		gboolean trivial = FALSE;
#ifdef HOST_BROWSER
		/* I1 (MONO_WASM_JIT_INLINE_TRIVIAL): a trivial callee is exempt from the depth cap, to depth 16 */
		extern int mono_wasm_jit_inline_trivial, mono_wasm_jit_inline_aggr_depth;
		if (COMPILE_WASM (cfg) && mono_wasm_jit_inline_trivial > 0 && cfg->inline_depth <= 16 &&
		    mono_method_get_header_summary (method, &header) && header.code &&
		    wj_il_hot_size (header.code, header.code_size) <= GINT_TO_UINT32 (mono_wasm_jit_inline_trivial)) {
			trivial = TRUE;
			wj_gi_count (WJC_INLINE_TRIVIAL_DEPTH);
		} else if (COMPILE_WASM (cfg) && mono_wasm_jit_inline_aggr_depth && cfg->inline_depth <= 16 && wj_aggr_inline (cfg, method)) {
			trivial = TRUE;   /* MONO_WASM_JIT_INLINE_AGGR_DEPTH */
			wj_gi_count (WJC_INLINE_TRIVIAL_DEPTH);
		}
#endif
		if (!trivial)
			WJ_T2R_WHY ("depth");
	}

	if (!mono_method_get_header_summary (method, &header))
		WJ_T2R_WHY ("no header summary");

	/*runtime, icall and pinvoke are checked by summary call*/
	if (method->iflags & METHOD_IMPL_ATTRIBUTE_NOINLINING)
		WJ_T2R_WHY ("NoInlining");
	if (method->iflags & METHOD_IMPL_ATTRIBUTE_SYNCHRONIZED)
		WJ_T2R_WHY ("synchronized");
	/* MONO_WASM_JIT_EH_INLINE (plan E1): inline_method / mono_method_to_ir import the clauses (wj_eh_inst_begin) */
	if (header.has_clauses && !(cfg->wasm_eh_inline && method->wrapper_type == MONO_WRAPPER_NONE))
		WJ_T2R_WHY ("clauses");

	if (method->flags & METHOD_ATTRIBUTE_REQSECOBJ)
		/* Used to mark methods containing StackCrawlMark locals */
		WJ_T2R_WHY ("REQSECOBJ");

	/* also consider num_locals? */
	/* Do the size check early to avoid creating vtables */
	if (!inline_limit_inited) {
		char *inlinelimit;
		if ((inlinelimit = g_getenv ("MONO_INLINELIMIT"))) {
			inline_limit = atoi (inlinelimit);
			llvm_jit_inline_limit = inline_limit;
			llvm_aot_inline_limit = inline_limit;
			g_free (inlinelimit);
		} else {
			inline_limit = INLINE_LENGTH_LIMIT;
			llvm_jit_inline_limit = LLVM_JIT_INLINE_LENGTH_LIMIT;
			llvm_aot_inline_limit = LLVM_AOT_INLINE_LENGTH_LIMIT;
		}
		inline_limit_inited = TRUE;
	}

	if (COMPILE_LLVM (cfg)) {
		if (cfg->compile_aot)
			limit = llvm_aot_inline_limit;
		else
			limit = llvm_jit_inline_limit;
	} else {
		limit = inline_limit;
	}

	/* R315: the wasm tier's per-compile limit. Only set together with allow_calls -- raising the limit alone is a
	 * closed lead (an inlinee with a call was refused regardless of its size). */
	if (COMPILE_WASM (cfg) && cfg->wasm_inline_limit > 0)
		limit = cfg->wasm_inline_limit;

	if (limit_override > 0)
		limit = limit_override;

#ifdef HOST_BROWSER
	/* the size the S2 gates weigh: the IL size, or with MONO_WASM_JIT_EH_INLINE bit 128 an EH callee's hot bytes */
	guint32 s2_size = header.code_size;
	gint64 eh_hot = -1;
	{
		extern int mono_wasm_jit_eh_inline;
		if (header.has_clauses && cfg->wasm_eh_inline && (mono_wasm_jit_eh_inline & 128) && header.code_size <= WJ_EH_HOT_SCAN_MAX) {
			ERROR_DECL (hot_err);
			MonoMethodHeader *mh = mono_method_get_header_checked (method, hot_err);
			if (mh) {
				eh_hot = wj_il_eh_hot_size (mh->code, mh->code_size, mh->clauses, mh->num_clauses, NULL);
				if (eh_hot < (gint64) s2_size)
					s2_size = (guint32) eh_hot;
				mono_metadata_free_mh (mh);
			} else {
				mono_error_cleanup (hot_err);
			}
		}
	}
	cfg->wasm_s2_gate_size = (gint32) s2_size;
	/* plan2x S2 (MONO_WASM_JIT_S2 & 2): tier 2's ORDINARY inliner (limit_override <= 0; a guarded-inline site's
	 * tier-1 counter sees only its fallback) reads the site's tier-1 frequency. Never executed -> refused; hot ->
	 * a larger limit, if the callee has a tier-1 body of its own or makes no call (R372: an AOT-backed callee's
	 * virtual sites become JIT IC traffic once inlined). The verdict is left for inline_method to consume. */
	cfg->wasm_s2_gate_ip = NULL;
	{
		extern int mono_wasm_jit_s2, mono_wasm_jit_s2_cold, mono_wasm_jit_s2_hot_pct, mono_wasm_jit_s2_hot_limit, mono_wasm_jit_s2_budget;
		extern double mono_wasm_jit_s2_site_freq (MonoCompile *cfg);
		extern gboolean mono_wasm_jit_s2_has_body (MonoMethod *m);
		if (COMPILE_WASM (cfg) && cfg->wasm_t2_strict && limit_override <= 0 && !(mono_wasm_jit_s2 & 2)) {
			/* plan2x S0b without S2: every site is unknown -- the strict limit everywhere */
			extern int mono_wasm_jit_t2_strict_limit;
			if (limit > mono_wasm_jit_t2_strict_limit)
				limit = mono_wasm_jit_t2_strict_limit;
		}
		/* !wasm_gi_cha_site: b8 (R396) measured S2 v2 + S3 WORSE than S3 alone -- this gate also judged CHA-guarded
		 * inlines, whose target CHA proved; leave them to the static GI size. */
		if (COMPILE_WASM (cfg) && (mono_wasm_jit_s2 & 6) == 6 && cfg->wasm_jit_tier >= 2 && limit_override > 0 && !cfg->wasm_gi_cha_site) {
			/* plan2x S2 & 4: the guarded-inline gate, on hot arm + fallback */
			extern double mono_wasm_jit_s2_gi_site_freq (MonoCompile *cfg);
			double gf = mono_wasm_jit_s2_gi_site_freq (cfg);
			cfg->wasm_s2_gate_ip = cfg->ip;
			cfg->wasm_s2_gate_callee = method;
			cfg->wasm_s2_gate_f = gf;
			cfg->wasm_s2_gate_hot = FALSE;
			if (gf < 0) {
				wj_gi_count (WJC_S2_GI_UNKNOWN);
			} else if (gf == 0 && mono_wasm_jit_s2_cold) {
				wj_gi_count (WJC_S2_GI_COLD);
				cfg->wasm_s2_gate_ip = NULL;
				WJ_T2R_WHY ("s2: the guarded site never executed at tier 1");
			} else if (gf * 100.0 >= (double) mono_wasm_jit_s2_hot_pct && s2_size >= GINT_TO_UINT32 (limit) &&
			           limit < mono_wasm_jit_s2_hot_limit && s2_size < GINT_TO_UINT32 (mono_wasm_jit_s2_hot_limit) &&
			           cfg->wasm_s2_spent + (int) s2_size <= mono_wasm_jit_s2_budget &&
			           (mono_wasm_jit_s2_has_body (method) || (header.code && wj_il_is_call_free (header.code, header.code_size)))) {
				wj_gi_count (WJC_S2_GI_RAISED);
				limit = mono_wasm_jit_s2_hot_limit;
				cfg->wasm_s2_gate_hot = TRUE;
			}
		} else if (COMPILE_WASM (cfg) && (mono_wasm_jit_s2 & 14) == 14 && cfg->wasm_jit_tier >= 2 && limit_override > 0 && cfg->wasm_gi_cha_site) {
			/* MONO_WASM_JIT_S2 & 8 (mini-wasm.c): a CHA-guarded inline -- the gate above skips it -- passes its frequency
			 * to inline_method as its inlinee's S2 context, and nothing else: the limit stands, a cold site is not
			 * refused. A zero or unknown frequency passes none (the sites under it read "unknown", as before). */
			extern double mono_wasm_jit_s2_gi_site_freq (MonoCompile *cfg);
			double gf = mono_wasm_jit_s2_gi_site_freq (cfg);
			if (gf > 0) {
				cfg->wasm_s2_gate_ip = cfg->ip;
				cfg->wasm_s2_gate_callee = method;
				cfg->wasm_s2_gate_f = gf;
				cfg->wasm_s2_gate_hot = FALSE;
				wj_gi_count (WJC_S2_GI_CHA_CTX);
			}
		}
		if (COMPILE_WASM (cfg) && (mono_wasm_jit_s2 & 2) && cfg->wasm_jit_tier >= 2 && limit_override <= 0) {
			double f = mono_wasm_jit_s2_site_freq (cfg);
			extern int mono_wasm_jit_t2_strict_limit;
			/* plan2x S0b: an unknown or warm site gets the strict limit in the strict retry (hot keeps the tier-2 one) */
			if (cfg->wasm_t2_strict && (f < 0 || f * 100.0 < (double) mono_wasm_jit_s2_hot_pct) && limit > mono_wasm_jit_t2_strict_limit)
				limit = mono_wasm_jit_t2_strict_limit;
			cfg->wasm_s2_gate_ip = cfg->ip;
			cfg->wasm_s2_gate_callee = method;
			cfg->wasm_s2_gate_f = f;
			cfg->wasm_s2_gate_hot = FALSE;
			if (f < 0) {
				wj_gi_count (WJC_S2_UNKNOWN);
			} else if (f == 0 && mono_wasm_jit_s2_cold) {
				wj_gi_count (WJC_S2_COLD);
				cfg->wasm_s2_gate_ip = NULL;
				WJ_T2R_WHY ("s2: the site never executed at tier 1");
			} else if (f * 100.0 < (double) mono_wasm_jit_s2_hot_pct) {
				wj_gi_count (WJC_S2_WARM);
			} else {
				wj_gi_count (WJC_S2_HOT);
				if (s2_size >= GINT_TO_UINT32 (limit) && limit < mono_wasm_jit_s2_hot_limit &&
				    s2_size < GINT_TO_UINT32 (mono_wasm_jit_s2_hot_limit)) {
					if (cfg->wasm_s2_spent + (int) s2_size > mono_wasm_jit_s2_budget)
						wj_gi_count (WJC_S2_BUDGET_OUT);
					else if (!mono_wasm_jit_s2_has_body (method) &&
					         !(header.code && wj_il_is_call_free (header.code, header.code_size)))
						wj_gi_count (WJC_S2_NOPROF);
					else {
						wj_gi_count (WJC_S2_RAISED);
						limit = mono_wasm_jit_s2_hot_limit;
						cfg->wasm_s2_gate_hot = TRUE;
					}
				}
			}
		}
		/* MONO_WASM_JIT_EH_INLINE bits 128 / 256: the EH frequency -- S2's, but continued through GUARDED inlines too (a
		 * GI site sets no S2 context unless MONO_WASM_JIT_S2 & 4), read only by the EH decisions: inline_method makes it
		 * the inlinee's cfg->wasm_eh_ctx, bit 256's new-root rule reads that, and below an EH callee at a site S2 has
		 * no frequency for gets the hot-site limit from it. DataTracker.getEntry is the case: its sites are inside
		 * DataTracker.get, GI-inlined into one-call getters (findings log, 2026-11-06). */
		cfg->wasm_eh_gate_ip = NULL;
		if (COMPILE_WASM (cfg) && cfg->wasm_eh_inline && cfg->wasm_jit_tier >= 2 && (mono_wasm_jit_s2 & 1)) {
			extern double mono_wasm_jit_s2_eh_site_freq (MonoCompile *cfg);
			double ef = mono_wasm_jit_s2_eh_site_freq (cfg);
			cfg->wasm_eh_gate_ip = cfg->ip;
			cfg->wasm_eh_gate_callee = method;
			cfg->wasm_eh_gate_f = ef;
			if (eh_hot >= 0 && limit_override <= 0 && (mono_wasm_jit_s2 & 2) && cfg->wasm_s2_gate_ip == cfg->ip &&
			    cfg->wasm_s2_gate_callee == method && cfg->wasm_s2_gate_f < 0 && !cfg->wasm_s2_gate_hot &&
			    ef * 100.0 >= (double) mono_wasm_jit_s2_hot_pct && s2_size >= GINT_TO_UINT32 (limit) &&
			    limit < mono_wasm_jit_s2_hot_limit && s2_size < GINT_TO_UINT32 (mono_wasm_jit_s2_hot_limit) &&
			    cfg->wasm_s2_spent + (int) s2_size <= mono_wasm_jit_s2_budget &&
			    (mono_wasm_jit_s2_has_body (method) || (header.code && wj_il_is_call_free (header.code, header.code_size)))) {
				mono_wasm_jit_count (WJC_EHINL_FREQ_RAISED);
				limit = mono_wasm_jit_s2_hot_limit;
				cfg->wasm_s2_gate_hot = TRUE;
			}
		}
	}
#endif

	guint32 eff_size = header.code_size;
#ifdef HOST_BROWSER
	/* R318: cold throw segments do not count -- only where their calls may stay (the per-compile policy); at tier 1
	 * a call in the cold segment aborts the inline anyway, so discounting it there would only waste the attempt. */
	{
		extern int mono_wasm_jit_inline_cold_throw;
		if (COMPILE_WASM (cfg) && cfg->wasm_inline_allow_calls && mono_wasm_jit_inline_cold_throw &&
		    header.code_size >= GINT_TO_UINT32 (limit) && header.code) {
			eff_size = wj_il_hot_size (header.code, header.code_size);
			if (eff_size < GINT_TO_UINT32 (limit))
				wj_gi_count (WJC_INLINE_COLD_THROW_ADMIT);
		}
	}
	/* MONO_WASM_JIT_EH_INLINE bit 32 (plan E1): an EH callee's catch/fault handler IL does not count either -- the
	 * smaller of the two sizes, since R318's throw segments can be those same handlers. Nested handlers count once. */
	{
		extern int mono_wasm_jit_eh_inline;
		if (header.has_clauses && cfg->wasm_eh_inline && (mono_wasm_jit_eh_inline & 32) && eff_size >= GINT_TO_UINT32 (limit)) {
			ERROR_DECL (eh_err);
			MonoMethodHeader *mh = mono_method_get_header_checked (method, eh_err);
			if (mh) {
				guint32 cold = 0;
				for (guint i = 0; i < mh->num_clauses; ++i) {
					MonoExceptionClause *c = &mh->clauses [i];
					gboolean inner = FALSE;
					if (c->flags != MONO_EXCEPTION_CLAUSE_NONE && c->flags != MONO_EXCEPTION_CLAUSE_FAULT)
						continue;
					for (guint j = 0; j < mh->num_clauses && !inner; ++j)
						inner = j != i && (mh->clauses [j].flags == MONO_EXCEPTION_CLAUSE_NONE || mh->clauses [j].flags == MONO_EXCEPTION_CLAUSE_FAULT) &&
							MONO_OFFSET_IN_HANDLER (&mh->clauses [j], c->handler_offset);
					if (!inner)
						cold += c->handler_len;
				}
				if (cold < header.code_size && header.code_size - cold < eff_size)
					eff_size = header.code_size - cold;
				mono_metadata_free_mh (mh);
			} else {
				mono_error_cleanup (eh_err);
			}
		}
	}
	/* bit 128: the hot bytes, when fewer (counted where they decide). Each callee measured is printed once, the first
	 * 512 (the pointer is compared, never dereferenced; a race between compile threads can only repeat a line). */
	if (eh_hot >= 0) {
		static MonoMethod *hot_seen [512];
		static int hot_nseen;
		int hi;
		for (hi = 0; hi < hot_nseen && hot_seen [hi] != method; ++hi)
			;
		if (hi == hot_nseen && hot_nseen < (int) G_N_ELEMENTS (hot_seen)) {
			hot_seen [hot_nseen++] = method;
			printf ("[wasm-jit ehinl] hot %s:%s il=%u gate=%u hot=%lld limit=%d\n", m_class_get_name (method->klass),
				method->name, header.code_size, eff_size, (long long) eh_hot, limit);
		}
		if ((guint32) eh_hot < eff_size) {
			if (eff_size >= GINT_TO_UINT32 (limit) && (guint32) eh_hot < GINT_TO_UINT32 (limit))
				mono_wasm_jit_count (WJC_EHINL_HOT_ADMIT);
			eff_size = (guint32) eh_hot;
		}
	}
	/* MONO_WASM_JIT_INLINE_CAST_DISCOUNT (plan v3 L6(d)): castclass bytes do not count. The size gate only; the cost gate
	 * (inline_method's) still sees the cast's IR. Counted where it turns a refusal into an admission. */
	{
		extern int mono_wasm_jit_inline_cast_discount;
		if (COMPILE_WASM (cfg) && mono_wasm_jit_inline_cast_discount && eff_size >= GINT_TO_UINT32 (limit) && header.code) {
			guint32 cb = wj_il_cast_bytes (header.code, header.code_size);
			if (cb && cb < eff_size) {
				if (eff_size - cb < GINT_TO_UINT32 (limit))
					mono_wasm_jit_count (WJC_INLINE_CAST_DISCOUNTED);
				eff_size -= cb;
			}
		}
	}
#endif
	if (eff_size >= GINT_TO_UINT32(limit) && !wj_aggr_inline (cfg, method)) {
		gboolean leaf_ok = FALSE;
#ifdef HOST_BROWSER
		/* MONO_WASM_JIT_INLINE_LEAF (R290): a larger limit, for the wasm JIT's ORDINARY inliner only
		 * (limit_override is the guarded inliner's own cap), and only for callees whose IL makes no call.
		 * R118 closed raising the global limit because an inlined callee drags its own call sites into the
		 * caller; a call-free callee has none to drag. The population is the one R290 measured at the top
		 * of the executed call_indirect ranking -- ChunkPos.toLong, HashCommon.mix: arithmetic statics a
		 * pair of 9-byte ldc.i8 pushes past 20 IL bytes. */
		leaf_ok = COMPILE_WASM (cfg) && limit_override <= 0 && mono_wasm_jit_inline_leaf > limit &&
			header.code_size < GINT_TO_UINT32 (mono_wasm_jit_inline_leaf) && header.code &&
			wj_il_is_call_free (header.code, header.code_size);
		if (leaf_ok)
			wj_gi_count (WJC_INLINE_LEAF_ADMIT);
		if (!leaf_ok) {
			wj_t2_refuse (cfg, method, WJ_T2R_SIZE, (int) header.code_size, (int) eff_size, NULL);   /* R316f */
			cfg->wasm_t2r_noted = TRUE;
		}
#endif
		if (!leaf_ok)
			WJ_T2R_WHY ("size");
	}

	/*
	 * if we can initialize the class of the method right away, we do,
	 * otherwise we don't allow inlining if the class needs initialization,
	 * since it would mean inserting a call to mono_runtime_class_init()
	 * inside the inlined code
	 */
	if (cfg->gshared && m_class_has_cctor (method->klass) && mini_class_check_context_used (cfg, method->klass))
		WJ_T2R_WHY ("gshared cctor context");

	{
		/* The AggressiveInlining hint is a good excuse to force that cctor to run. */
		if ((cfg->opt & MONO_OPT_AGGRESSIVE_INLINING) || method->iflags & METHOD_IMPL_ATTRIBUTE_AGGRESSIVE_INLINING) {
			if (m_class_has_cctor (method->klass)) {
				ERROR_DECL (error);
				vtable = mono_class_vtable_checked (method->klass, error);
				if (!is_ok (error)) {
					mono_error_cleanup (error);
					WJ_T2R_WHY ("aggressive: vtable error");
				}
				if (WJ_AHEAD (cfg)) {
					if (!mono_class_is_before_field_init (method->klass))
						WJ_T2R_WHY ("aggressive: ahead of time");
				} else if (!cfg->compile_aot) {
					if (!mono_runtime_class_init_full (vtable, error)) {
						mono_error_cleanup (error);
						WJ_T2R_WHY ("aggressive: class init failed");
					}
				}
			}
		} else if (mono_class_is_before_field_init (method->klass)) {
			if (cfg->run_cctors && m_class_has_cctor (method->klass)) {
				ERROR_DECL (error);
				/*FIXME it would easier and lazier to just use mono_class_try_get_vtable */
				if (!m_class_get_runtime_vtable (method->klass))
					/* No vtable created yet */
					WJ_T2R_WHY ("bfi: no vtable yet");
				vtable = mono_class_vtable_checked (method->klass, error);
				if (!is_ok (error)) {
					mono_error_cleanup (error);
					WJ_T2R_WHY ("bfi: vtable error");
				}
				/* This makes so that inline cannot trigger */
				/* .cctors: too many apps depend on them */
				/* running with a specific order... */
				WJ_ASSUME (cfg, WJ_ASSUME_INIT, method->klass, 0);
				if (! vtable->initialized || WJ_AHEAD (cfg)) {
#ifdef HOST_BROWSER
					/* R319: see MONO_WASM_JIT_INLINE_BFI (mini-wasm.c). Admitted WITHOUT running the cctor; a static
					 * field access inside the inlinee still aborts the inline ("class init") or gets its own check. */
					extern int mono_wasm_jit_inline_bfi;
					if (COMPILE_WASM (cfg) && mono_wasm_jit_inline_bfi)
						wj_gi_count (WJC_INLINE_BFI_UNINIT);
					else
#endif
					WJ_T2R_WHY ("bfi: class not initialized");
				} else if (!mono_runtime_class_init_full (vtable, error)) {
					mono_error_cleanup (error);
					WJ_T2R_WHY ("bfi: class init failed");
				}
			}
		} else if (mono_class_needs_cctor_run (method->klass, NULL)) {
			ERROR_DECL (error);
			WJ_ASSUME (cfg, WJ_ASSUME_INIT, method->klass, 0);
			if (!m_class_get_runtime_vtable (method->klass))
				/* No vtable created yet */
				WJ_T2R_WHY ("cctor: no vtable yet");
			vtable = mono_class_vtable_checked (method->klass, error);
			if (!is_ok (error)) {
				mono_error_cleanup (error);
				WJ_T2R_WHY ("cctor: vtable error");
			}
			if (!vtable->initialized || WJ_AHEAD (cfg))
				WJ_T2R_WHY ("cctor: class not initialized");
		}
	}

#ifdef MONO_ARCH_SOFT_FLOAT_FALLBACK
	if (mono_arch_is_soft_float ()) {
		/* FIXME: */
		if (sig->ret && sig->ret->type == MONO_TYPE_R4)
			WJ_T2R_WHY ("soft-float ret");
		for (i = 0; i < sig->param_count; ++i)
			if (!m_type_is_byref (sig->params [i]) && sig->params [i]->type == MONO_TYPE_R4)
				WJ_T2R_WHY ("soft-float arg");
	}
#endif

	if (g_list_find (cfg->dont_inline, method))
		WJ_T2R_WHY ("dont_inline list");

	if (mono_profiler_get_call_instrumentation_flags (method))
		WJ_T2R_WHY ("profiler call instrumentation");

	if (mono_profiler_coverage_instrumentation_enabled (method))
		WJ_T2R_WHY ("coverage");

	if (method_does_not_return (method))
		WJ_T2R_WHY ("does not return");

	MonoAotModule *amodule = m_class_get_image (method->klass)->aot_module;
	// If method is present in aot image compiled with llvm and it uses hw intrinsics we don't inline it,
	// since we might not have support for those intrinsics with JIT
	if (amodule && (amodule != AOT_MODULE_NOT_FOUND) && (mono_aot_get_module_flags (amodule) & MONO_AOT_FILE_FLAG_WITH_LLVM)) {
		ERROR_DECL (error);
		mono_class_init_internal (method->klass);
		gpointer addr = mono_aot_get_method (method, error);
		if (addr && is_ok (error)) {
			MonoAotMethodFlags flags = mono_aot_get_method_flags (addr);
                        if (flags & MONO_AOT_METHOD_FLAG_HAS_LLVM_INTRINSICS)
                                WJ_T2R_WHY ("llvm intrinsics");
		}
	}

	return TRUE;
}

/* What the case below folds, as one number: for WJ_ASSUME_FOLD. */
gint64
wj_ro_field_value (gconstpointer addr, int type)
{
	switch (type) {
	case MONO_TYPE_BOOLEAN: case MONO_TYPE_U1: case MONO_TYPE_I1: return *(const guint8 *) addr;
	case MONO_TYPE_CHAR: case MONO_TYPE_U2: case MONO_TYPE_I2: return *(const guint16 *) addr;
	case MONO_TYPE_I8: case MONO_TYPE_U8: return *(const gint64 *) addr;
	case MONO_TYPE_R4: case MONO_TYPE_R8: case MONO_TYPE_VALUETYPE: return 0;   /* not folded */
	default: return *(const guint32 *) addr;
	}
}

static gboolean
mini_field_access_needs_cctor_run (MonoCompile *cfg, MonoMethod *method, MonoClass *klass, MonoVTable *vtable)
{
	if (!cfg->compile_aot) {
		g_assert (vtable);
		WJ_ASSUME (cfg, WJ_ASSUME_INIT, klass, 0);
		if (vtable->initialized && !WJ_AHEAD (cfg))
			return FALSE;
	}

	if (mono_class_is_before_field_init (klass)) {
		if (WJ_AHEAD (cfg))   /* nothing has initialized it for the method, as compiling the method now does otherwise */
			return mono_class_needs_cctor_run (klass, method);
		if (cfg->method == method)
			return FALSE;
	}

	if (!mono_class_needs_cctor_run (klass, method))
		return FALSE;

	if (! (method->flags & METHOD_ATTRIBUTE_STATIC) && (klass == method->klass))
		/* The initialization is already done before the method is called */
		return FALSE;

	return TRUE;
}

int
mini_emit_sext_index_reg (MonoCompile *cfg, MonoInst *index, gboolean *need_sext)
{
	int index_reg = index->dreg;
	int index2_reg;

	*need_sext = FALSE;

#if SIZEOF_REGISTER == 8
	// If index is not I4 don't sign extend otherwise we lose high word
	if (index->type != STACK_I4)
		return index_reg;

	/* The array reg is 64 bits but the index reg is only 32 */
	if (cfg->opt & MONO_OPT_ABCREM) {
		/*
		 * abcrem can't handle the OP_SEXT_I4, so add this after abcrem,
		 * during OP_BOUNDS_CHECK decomposition, and in the implementation
		 * of OP_X86_LEA for llvm.
		 */
		index2_reg = index_reg;
		*need_sext = TRUE;
	} else {
		index2_reg = alloc_preg (cfg);
		MONO_EMIT_NEW_UNALU (cfg, OP_SEXT_I4, index2_reg, index_reg);
	}
#else
	if (index->type == STACK_I8) {
		index2_reg = alloc_preg (cfg);
		MONO_EMIT_NEW_UNALU (cfg, OP_LCONV_TO_I4, index2_reg, index_reg);
	} else {
		index2_reg = index_reg;
	}
#endif

	return index2_reg;
}

MonoInst*
mini_emit_ldelema_1_ins (MonoCompile *cfg, MonoClass *klass, MonoInst *arr, MonoInst *index, gboolean bcheck, gboolean bounded)
{
	MonoInst *ins;
	guint32 size;
	int mult_reg, add_reg, array_reg, index2_reg, bounds_reg, lower_bound_reg, realidx2_reg;
	int context_used;

	if (mini_is_gsharedvt_variable_klass (klass)) {
		size = -1;
	} else {
		mono_class_init_internal (klass);
		size = mono_class_array_element_size (klass);
	}

	mult_reg = alloc_preg (cfg);
	array_reg = arr->dreg;

	gboolean need_sext;

	realidx2_reg = index2_reg = mini_emit_sext_index_reg (cfg, index, &need_sext);

	if (bounded) {
		bounds_reg = alloc_preg (cfg);
		lower_bound_reg = alloc_preg (cfg);
		realidx2_reg = alloc_preg (cfg);

		MonoBasicBlock *is_null_bb = NULL;
		NEW_BBLOCK (cfg, is_null_bb);

		// gint32 lower_bound = 0;
		// if (arr->bounds)
		//		lower_bound = arr->bounds.lower_bound;
		// realidx2 = index2 - lower_bound;
		MONO_EMIT_NEW_PCONST (cfg, lower_bound_reg, NULL);
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, bounds_reg, arr->dreg, MONO_STRUCT_OFFSET (MonoArray, bounds));
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, bounds_reg, 0);
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, is_null_bb);
		MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, lower_bound_reg, bounds_reg, MONO_STRUCT_OFFSET (MonoArrayBounds, lower_bound));
		MONO_START_BB (cfg, is_null_bb);
		MONO_EMIT_NEW_BIALU (cfg, OP_PSUB, realidx2_reg, index2_reg, lower_bound_reg);
	}

	if (bcheck)
		MONO_EMIT_BOUNDS_CHECK (cfg, array_reg, MonoArray, max_length, realidx2_reg, need_sext);

#if defined(TARGET_X86) || defined(TARGET_AMD64)
	if (size == 1 || size == 2 || size == 4 || size == 8) {
		static const int fast_log2 [] = { 1, 0, 1, -1, 2, -1, -1, -1, 3 };

		EMIT_NEW_X86_LEA (cfg, ins, array_reg, realidx2_reg, fast_log2 [size], MONO_STRUCT_OFFSET (MonoArray, vector));
		ins->klass = klass;
		ins->type = STACK_MP;

		return ins;
	}
#endif

	add_reg = alloc_ireg_mp (cfg);

	if (size == -1) {
		MonoInst *rgctx_ins;

		/* gsharedvt */
		g_assert (cfg->gshared);
		context_used = mini_class_check_context_used (cfg, klass);
		g_assert (context_used);
		rgctx_ins = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_ARRAY_ELEMENT_SIZE);
		MONO_EMIT_NEW_BIALU (cfg, OP_IMUL, mult_reg, realidx2_reg, rgctx_ins->dreg);
	} else {
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_MUL_IMM, mult_reg, realidx2_reg, size);
	}
	MONO_EMIT_NEW_BIALU (cfg, OP_PADD, add_reg, array_reg, mult_reg);
	NEW_BIALU_IMM (cfg, ins, OP_PADD_IMM, add_reg, add_reg, MONO_STRUCT_OFFSET (MonoArray, vector));
	ins->klass = klass;
	ins->type = STACK_MP;
	MONO_ADD_INS (cfg->cbb, ins);

	return ins;
}

static MonoInst*
mini_emit_ldelema_2_ins (MonoCompile *cfg, MonoClass *klass, MonoInst *arr, MonoInst *index_ins1, MonoInst *index_ins2)
{
	int bounds_reg = alloc_preg (cfg);
	int add_reg = alloc_ireg_mp (cfg);
	int mult_reg = alloc_preg (cfg);
	int mult2_reg = alloc_preg (cfg);
	int low1_reg = alloc_preg (cfg);
	int low2_reg = alloc_preg (cfg);
	int high1_reg = alloc_preg (cfg);
	int high2_reg = alloc_preg (cfg);
	int realidx1_reg = alloc_preg (cfg);
	int realidx2_reg = alloc_preg (cfg);
	int sum_reg = alloc_preg (cfg);
	int index1, index2;
	MonoInst *ins;
	guint32 size;

	mono_class_init_internal (klass);
	size = mono_class_array_element_size (klass);

	index1 = index_ins1->dreg;
	index2 = index_ins2->dreg;

#if SIZEOF_REGISTER == 8
	/* The array reg is 64 bits but the index reg is only 32 */
	if (COMPILE_LLVM (cfg)) {
		/* Not needed */
	} else {
		int tmpreg = alloc_preg (cfg);
		MONO_EMIT_NEW_UNALU (cfg, OP_SEXT_I4, tmpreg, index1);
		index1 = tmpreg;
		tmpreg = alloc_preg (cfg);
		MONO_EMIT_NEW_UNALU (cfg, OP_SEXT_I4, tmpreg, index2);
		index2 = tmpreg;
	}
#else
	// FIXME: Do we need to do something here for i8 indexes, like in ldelema_1_ins ?
#endif

	/* range checking */
	MONO_EMIT_NEW_LOAD_MEMBASE_FAULT (cfg, bounds_reg,
				       arr->dreg, MONO_STRUCT_OFFSET (MonoArray, bounds));

	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, low1_reg,
				       bounds_reg, MONO_STRUCT_OFFSET (MonoArrayBounds, lower_bound));
	MONO_EMIT_NEW_BIALU (cfg, OP_PSUB, realidx1_reg, index1, low1_reg);
	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, high1_reg,
				       bounds_reg, MONO_STRUCT_OFFSET (MonoArrayBounds, length));
	MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, high1_reg, realidx1_reg);
	MONO_EMIT_NEW_COND_EXC (cfg, LE_UN, "IndexOutOfRangeException");

	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, low2_reg,
				       bounds_reg, sizeof (MonoArrayBounds) + MONO_STRUCT_OFFSET (MonoArrayBounds, lower_bound));
	MONO_EMIT_NEW_BIALU (cfg, OP_PSUB, realidx2_reg, index2, low2_reg);
	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, high2_reg,
				       bounds_reg, sizeof (MonoArrayBounds) + MONO_STRUCT_OFFSET (MonoArrayBounds, length));
	MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, high2_reg, realidx2_reg);
	MONO_EMIT_NEW_COND_EXC (cfg, LE_UN, "IndexOutOfRangeException");

	MONO_EMIT_NEW_BIALU (cfg, OP_PMUL, mult_reg, high2_reg, realidx1_reg);
	MONO_EMIT_NEW_BIALU (cfg, OP_PADD, sum_reg, mult_reg, realidx2_reg);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PMUL_IMM, mult2_reg, sum_reg, size);
	MONO_EMIT_NEW_BIALU (cfg, OP_PADD, add_reg, mult2_reg, arr->dreg);
	NEW_BIALU_IMM (cfg, ins, OP_PADD_IMM, add_reg, add_reg, MONO_STRUCT_OFFSET (MonoArray, vector));

	ins->type = STACK_MP;
	ins->klass = klass;
	MONO_ADD_INS (cfg->cbb, ins);

	return ins;
}

static MonoInst*
mini_emit_ldelema_ins (MonoCompile *cfg, MonoMethod *cmethod, MonoInst **sp, guchar *ip, gboolean is_set)
{
	int rank;
	MonoInst *addr;
	MonoMethod *addr_method;
	int element_size;
	MonoClass *eclass = m_class_get_element_class (cmethod->klass);

	gboolean bounded = m_class_get_byval_arg (cmethod->klass) ? m_class_get_byval_arg (cmethod->klass)->type == MONO_TYPE_ARRAY : FALSE;

	rank = mono_method_signature_internal (cmethod)->param_count - (is_set? 1: 0);

	if (rank == 1)
		return mini_emit_ldelema_1_ins (cfg, eclass, sp [0], sp [1], TRUE, bounded);

	/* emit_ldelema_2 depends on OP_LMUL */
	if (!cfg->backend->emulate_mul_div && rank == 2 && (cfg->opt & MONO_OPT_INTRINS) && !mini_is_gsharedvt_variable_klass (eclass)) {
		return mini_emit_ldelema_2_ins (cfg, eclass, sp [0], sp [1], sp [2]);
	}

	if (mini_is_gsharedvt_variable_klass (eclass))
		element_size = 0;
	else
		element_size = mono_class_array_element_size (eclass);
	addr_method = mono_marshal_get_array_address (rank, element_size);
	addr = mono_emit_method_call (cfg, addr_method, sp, NULL);

	return addr;
}

static gboolean
mini_class_is_reference (MonoClass *klass)
{
	return mini_type_is_reference (m_class_get_byval_arg (klass));
}

MonoInst*
mini_emit_array_store (MonoCompile *cfg, MonoClass *klass, MonoInst **sp, gboolean safety_checks)
{
	if (safety_checks && mini_class_is_reference (klass) &&
		!(MONO_INS_IS_PCONST_NULL (sp [2]))) {
		MonoClass *obj_array = mono_array_class_get_cached (mono_defaults.object_class);
		MonoMethod *helper;
		MonoInst *iargs [3];

		if (sp [0]->type != STACK_OBJ)
			return NULL;
		if (sp [2]->type != STACK_OBJ)
			return NULL;

		MonoInst *index_ins = sp [1];
#if SIZEOF_REGISTER == 8
		if (sp [1]->type == STACK_I4) {
			// stelemref wrapper receives index as native int, sign extend it
			guint32 dreg = alloc_preg (cfg);
			guint32 sreg = index_ins->dreg;
			EMIT_NEW_UNALU (cfg, index_ins, OP_SEXT_I4, dreg, sreg);
		}
#endif

		iargs [2] = sp [2];
		iargs [1] = index_ins;
		iargs [0] = sp [0];

		/*
		 * WASM: inline the exact-runtime-type fast path.
		 *
		 * Every reference array store otherwise costs a VIRTUAL call into the stelemref wrapper
		 * (virtual because the element class is usually not sealed, so array covariance means the
		 * runtime array may be a subtype array and only its own vtable knows the real element
		 * class). On the jbox2d profile that wrapper is 6.90% of total time across its JITted and
		 * AOT'd copies -- about 85% of ALL runtime-wrapper time and the single most concentrated
		 * cost in the program.
		 *
		 * The wrapper's own logic (marshal-lightweight.c, STELEMREF_CLASS) is:
		 *     slot = ldelema (array, index)            // bound check
		 *     if (!value) goto store
		 *     aklass = array->vtable->klass->element_class
		 *     vklass = value->vtable->klass
		 *     if (vklass->idepth < aklass->idepth)                  throw
		 *     if (vklass->supertypes [aklass->idepth - 1] != aklass) throw
		 *     store
		 * We inline the two cases that need no supertype walk at all:
		 *   - value == NULL   -- null is assignable to any reference array.
		 *   - vklass == aklass -- an EXACT runtime match. Sound because supertypes[idepth-1] of a
		 *     class is the class itself, so the wrapper's second test would pass trivially. Note
		 *     this compares the element class loaded from the ACTUAL array at runtime, NOT the
		 *     static sp[0]->klass: comparing against the static type would be unsound under
		 *     covariance (a Pair[]-typed local can hold a SubPair[], where storing a Pair must
		 *     throw). Anything else -- including every genuinely polymorphic store -- falls
		 *     through to the unchanged wrapper call, so semantics and exceptions are preserved.
		 *
		 * Exception ordering is preserved too. The wrapper bound-checks before the type check, and
		 * so does this: a null value branches straight to the store whose ldelema carries the same
		 * bound check, and a type mismatch reaches the wrapper which redoes ldelema first. A null
		 * ARRAY faults on the vtable load here (FAULT flag) and in ldelema there -- NRE either way.
		 */
		MonoBasicBlock *fast_store_bb = NULL, *slow_bb = NULL, *end_bb = NULL;
		if (COMPILE_WASM (cfg)) {
			int avt_reg = alloc_preg (cfg), ak_reg = alloc_preg (cfg), aec_reg = alloc_preg (cfg);
			int vvt_reg = alloc_preg (cfg), vk_reg = alloc_preg (cfg);

			NEW_BBLOCK (cfg, fast_store_bb);
			NEW_BBLOCK (cfg, slow_bb);
			NEW_BBLOCK (cfg, end_bb);

			/* if (value == NULL) goto fast_store */
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, sp [2]->dreg, 0);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, fast_store_bb);

			/* aklass = array->vtable->klass->element_class */
			MONO_EMIT_NEW_LOAD_MEMBASE_FAULT (cfg, avt_reg, sp [0]->dreg, MONO_STRUCT_OFFSET (MonoObject, vtable));
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, ak_reg, avt_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, aec_reg, ak_reg, GINTPTR_TO_TMREG (m_class_offsetof_element_class ()));
#ifdef HOST_BROWSER
			/* Plan B8a (MONO_WASM_JIT_STELEM_OBJ, R423): a RUNTIME object[] takes any reference, so its stores need
			 * no check at all -- test the array's element class before touching the value. Without this every
			 * store into an object[] (ArrayList.elementData, TimSort's tmp) misses the exact-class test below,
			 * loads the value's vtable first and then makes the virtual wrapper call. Sound under covariance: the
			 * element class compared is the ACTUAL array's, as for the exact test. */
			{
				extern int mono_wasm_jit_stelem_obj;
				if (mono_wasm_jit_stelem_obj) {
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, aec_reg, (target_mgreg_t) (gsize) WJ_NAMED (cfg, mono_defaults.object_class, WJ_SYM_CLASS, mono_defaults.object_class));
					MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, fast_store_bb);
				}
			}
#endif

			/* vklass = value->vtable->klass  (value is known non-null here) */
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, vvt_reg, sp [2]->dreg, MONO_STRUCT_OFFSET (MonoObject, vtable));
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, vk_reg, vvt_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));

			/* if (vklass != aklass) goto slow */
			MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, vk_reg, aec_reg);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, slow_bb);

			/* fast store: same sequence the non-reference path below emits, plus the barrier */
			MONO_START_BB (cfg, fast_store_bb);
			{
				MonoInst *addr, *sins;
				addr = mini_emit_ldelema_1_ins (cfg, klass, sp [0], sp [1], TRUE, FALSE);
				if (!mini_debug_options.weak_memory_model)
					mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
				EMIT_NEW_STORE_MEMBASE_TYPE (cfg, sins, m_class_get_byval_arg (klass), addr->dreg, 0, sp [2]->dreg);
				mini_emit_write_barrier (cfg, addr, sp [2]);
			}
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

			MONO_START_BB (cfg, slow_bb);
		}

		MonoInst *res;
		MonoClass *array_class = sp [0]->klass;
		if (array_class && m_class_get_rank (array_class) == 1 &&
			m_class_is_sealed (m_class_get_element_class (array_class))) {
			helper = mono_marshal_get_virtual_stelemref (array_class);
			/* Make a non-virtual call if possible */
			res = mono_emit_method_call (cfg, helper, iargs, NULL);
		} else {
			helper = mono_marshal_get_virtual_stelemref (obj_array);
			if (!helper->slot)
				mono_class_setup_vtable (obj_array);
			g_assert (helper->slot);

			res = mono_emit_method_call (cfg, helper, iargs, sp [0]);
		}

		if (COMPILE_WASM (cfg))
			MONO_START_BB (cfg, end_bb);
		return res;
	} else {
		MonoInst *ins;

		if (mini_is_gsharedvt_variable_klass (klass)) {
			MonoInst *addr;

			// FIXME-VT: OP_ICONST optimization
			addr = mini_emit_ldelema_1_ins (cfg, klass, sp [0], sp [1], TRUE, FALSE);
			EMIT_NEW_STORE_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), addr->dreg, 0, sp [2]->dreg);
			ins->opcode = OP_STOREV_MEMBASE;
		} else if (sp [1]->opcode == OP_ICONST) {
			int array_reg = sp [0]->dreg;
			int index_reg = sp [1]->dreg;
			size_t offset = (mono_class_array_element_size (klass) * sp [1]->inst_c0) + MONO_STRUCT_OFFSET (MonoArray, vector);

			if (SIZEOF_REGISTER == 8 && COMPILE_LLVM (cfg) && sp [1]->inst_c0 < 0)
				MONO_EMIT_NEW_UNALU (cfg, OP_ZEXT_I4, index_reg, index_reg);

			if (safety_checks)
				MONO_EMIT_BOUNDS_CHECK (cfg, array_reg, MonoArray, max_length, index_reg, FALSE);
			EMIT_NEW_STORE_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), array_reg, (target_mgreg_t)offset, sp [2]->dreg);
		} else {
			MonoInst *addr = mini_emit_ldelema_1_ins (cfg, klass, sp [0], sp [1], safety_checks, FALSE);
			if (!mini_debug_options.weak_memory_model && mini_class_is_reference (klass))
				mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
			EMIT_NEW_STORE_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), addr->dreg, 0, sp [2]->dreg);
			if (mini_class_is_reference (klass))
				mini_emit_write_barrier (cfg, addr, sp [2]);
		}
		return ins;
	}
}

MonoInst*
mini_emit_memory_barrier (MonoCompile *cfg, int kind)
{
	MonoInst *ins = NULL;
	MONO_INST_NEW (cfg, ins, OP_MEMORY_BARRIER);
	MONO_ADD_INS (cfg->cbb, ins);
	ins->backend.memory_barrier_kind = kind;

	return ins;
}

/*
 * This entry point could be used later for arbitrary method
 * redirection.
 */
inline static MonoInst*
mini_redirect_call (MonoCompile *cfg, MonoMethod *method,
					MonoMethodSignature *signature, MonoInst **args, MonoInst *this_ins)
{
	if (method->klass == mono_defaults.string_class) {
		/* managed string allocation support */
		if (strcmp (method->name, "FastAllocateString") == 0) {
			MonoInst *iargs [2];
			MonoVTable *vtable = mono_class_vtable_checked (method->klass, cfg->error);
			MonoMethod *managed_alloc = NULL;

			mono_error_assert_ok (cfg->error); /*Should not fail since it System.String*/
#ifndef MONO_CROSS_COMPILE
			/* wasm JIT: don't use the managed string allocator wrapper; returning NULL leaves
			 * FastAllocateString as a normal call the interpreter handles. */
			if (!COMPILE_WASM (cfg))
				managed_alloc = mono_gc_get_managed_allocator (method->klass, FALSE, FALSE);
#endif
			if (!managed_alloc)
				return NULL;
			EMIT_NEW_VTABLECONST (cfg, iargs [0], vtable);
			iargs [1] = args [0];
			return mono_emit_method_call (cfg, managed_alloc, iargs, this_ins);
		}
	}
	return NULL;
}

static void
mono_save_args (MonoCompile *cfg, MonoMethodSignature *sig, MonoInst **sp)
{
	MonoInst *store, *temp;

	for (guint i = 0; i < sig->param_count + sig->hasthis; ++i) {
		MonoType *argtype = (sig->hasthis && (i == 0)) ? type_from_stack_type (*sp) : sig->params [i - sig->hasthis];

		/*
		 * FIXME: We should use *args++ = sp [0], but that would mean the arg
		 * would be different than the MonoInst's used to represent arguments, and
		 * the ldelema implementation can't deal with that.
		 * Solution: When ldelema is used on an inline argument, create a var for
		 * it, emit ldelema on that var, and emit the saving code below in
		 * inline_method () if needed.
		 */
		temp = mono_compile_create_var (cfg, argtype, OP_LOCAL);
		cfg->args [i] = temp;
		/* This uses cfg->args [i] which is set by the preceding line */
		EMIT_NEW_ARGSTORE (cfg, store, i, *sp);
		store->cil_code = sp [0]->cil_code;
		sp++;
	}
}

#define MONO_INLINE_CALLED_LIMITED_METHODS 1
#define MONO_INLINE_CALLER_LIMITED_METHODS 1

#if (MONO_INLINE_CALLED_LIMITED_METHODS)
static gboolean
check_inline_called_method_name_limit (MonoMethod *called_method)
{
	int strncmp_result;
	static const char *limit = NULL;

	if (limit == NULL) {
		const char *limit_string = g_getenv ("MONO_INLINE_CALLED_METHOD_NAME_LIMIT");

		if (limit_string != NULL)
			limit = limit_string;
		else
			limit = "";
	}

	if (limit [0] != '\0') {
		char *called_method_name = mono_method_full_name (called_method, TRUE);

		strncmp_result = strncmp (called_method_name, limit, strlen (limit));
		g_free (called_method_name);

		//return (strncmp_result <= 0);
		return (strncmp_result == 0);
	} else {
		return TRUE;
	}
}
#endif

#if (MONO_INLINE_CALLER_LIMITED_METHODS)
static gboolean
check_inline_caller_method_name_limit (MonoMethod *caller_method)
{
	int strncmp_result;
	static const char *limit = NULL;

	if (limit == NULL) {
		const char *limit_string = g_getenv ("MONO_INLINE_CALLER_METHOD_NAME_LIMIT");
		if (limit_string != NULL) {
			limit = limit_string;
		} else {
			limit = "";
		}
	}

	if (limit [0] != '\0') {
		char *caller_method_name = mono_method_full_name (caller_method, TRUE);

		strncmp_result = strncmp (caller_method_name, limit, strlen (limit));
		g_free (caller_method_name);

		//return (strncmp_result <= 0);
		return (strncmp_result == 0);
	} else {
		return TRUE;
	}
}
#endif

void
mini_emit_init_rvar (MonoCompile *cfg, int dreg, MonoType *rtype)
{
	static double r8_0 = 0.0;
	static float r4_0 = 0.0;
	MonoInst *ins;
	int t;

	rtype = mini_get_underlying_type (rtype);
	t = rtype->type;

	if (m_type_is_byref (rtype)) {
		MONO_EMIT_NEW_PCONST (cfg, dreg, NULL);
	} else if (t >= MONO_TYPE_BOOLEAN && t <= MONO_TYPE_U4) {
		MONO_EMIT_NEW_ICONST (cfg, dreg, 0);
	} else if (t == MONO_TYPE_I8 || t == MONO_TYPE_U8) {
		MONO_EMIT_NEW_I8CONST (cfg, dreg, 0);
	} else if (cfg->r4fp && t == MONO_TYPE_R4) {
		MONO_INST_NEW (cfg, ins, OP_R4CONST);
		ins->type = STACK_R4;
		ins->inst_p0 = (void*)&r4_0;
		ins->dreg = dreg;
		MONO_ADD_INS (cfg->cbb, ins);
	} else if (t == MONO_TYPE_R4 || t == MONO_TYPE_R8) {
		MONO_INST_NEW (cfg, ins, OP_R8CONST);
		ins->type = STACK_R8;
		ins->inst_p0 = (void*)&r8_0;
		ins->dreg = dreg;
		MONO_ADD_INS (cfg->cbb, ins);
	} else if ((t == MONO_TYPE_VALUETYPE) || (t == MONO_TYPE_TYPEDBYREF) ||
		   ((t == MONO_TYPE_GENERICINST) && mono_type_generic_inst_is_valuetype (rtype))) {
		MONO_EMIT_NEW_VZERO (cfg, dreg, mono_class_from_mono_type_internal (rtype));
	} else if (((t == MONO_TYPE_VAR) || (t == MONO_TYPE_MVAR)) && mini_type_var_is_vt (rtype)) {
		MONO_EMIT_NEW_VZERO (cfg, dreg, mono_class_from_mono_type_internal (rtype));
	} else {
		MONO_EMIT_NEW_PCONST (cfg, dreg, NULL);
	}
}

static void
emit_dummy_init_rvar (MonoCompile *cfg, int dreg, MonoType *rtype)
{
	int t;

	rtype = mini_get_underlying_type (rtype);
	t = rtype->type;

	if (m_type_is_byref (rtype)) {
		MONO_EMIT_NEW_DUMMY_INIT (cfg, dreg, OP_DUMMY_PCONST);
	} else if (t >= MONO_TYPE_BOOLEAN && t <= MONO_TYPE_U4) {
		MONO_EMIT_NEW_DUMMY_INIT (cfg, dreg, OP_DUMMY_ICONST);
	} else if (t == MONO_TYPE_I8 || t == MONO_TYPE_U8) {
		MONO_EMIT_NEW_DUMMY_INIT (cfg, dreg, OP_DUMMY_I8CONST);
	} else if (cfg->r4fp && t == MONO_TYPE_R4) {
		MONO_EMIT_NEW_DUMMY_INIT (cfg, dreg, OP_DUMMY_R4CONST);
	} else if (t == MONO_TYPE_R4 || t == MONO_TYPE_R8) {
		MONO_EMIT_NEW_DUMMY_INIT (cfg, dreg, OP_DUMMY_R8CONST);
	} else if ((t == MONO_TYPE_VALUETYPE) || (t == MONO_TYPE_TYPEDBYREF) ||
		   ((t == MONO_TYPE_GENERICINST) && mono_type_generic_inst_is_valuetype (rtype))) {
		MONO_EMIT_NEW_DUMMY_INIT (cfg, dreg, OP_DUMMY_VZERO);
	} else if (((t == MONO_TYPE_VAR) || (t == MONO_TYPE_MVAR)) && mini_type_var_is_vt (rtype)) {
		MONO_EMIT_NEW_DUMMY_INIT (cfg, dreg, OP_DUMMY_VZERO);
	} else {
		mini_emit_init_rvar (cfg, dreg, rtype);
	}
}

/* If INIT is FALSE, emit dummy initialization statements to keep the IR valid */
static void
emit_init_local (MonoCompile *cfg, int local, MonoType *type, gboolean init)
{
	MonoInst *var = cfg->locals [local];
	if (COMPILE_SOFT_FLOAT (cfg)) {
		MonoInst *store;
		int reg = alloc_dreg (cfg, (MonoStackType)var->type);
		mini_emit_init_rvar (cfg, reg, type);
		EMIT_NEW_LOCSTORE (cfg, store, local, cfg->cbb->last_ins);
	} else {
		if (init)
			mini_emit_init_rvar (cfg, var->dreg, type);
		else
			emit_dummy_init_rvar (cfg, var->dreg, type);
	}
}

int
mini_inline_method (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodSignature *fsig, MonoInst **sp, guchar *ip, guint real_offset, gboolean inline_always)
{
	return inline_method (cfg, cmethod, fsig, sp, ip, real_offset, inline_always, NULL);
}

static gboolean
aggressive_inline_method (MonoCompile *cfg, MonoMethod *cmethod)
{
	gboolean aggressive_inline = wj_aggr_inline (cfg, cmethod);
	if (aggressive_inline)
		aggressive_inline = !mono_simd_unsupported_aggressive_inline_intrinsic_type (cfg, cmethod);
	return aggressive_inline;
}

/*
 * inline_method:
 *
 * Return the cost of inlining CMETHOD, or zero if it should not be inlined.
 */
static int
inline_method (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodSignature *fsig, MonoInst **sp,
			   guchar *ip, guint real_offset, gboolean inline_always, gboolean *is_empty)
{
	ERROR_DECL (error);
	MonoInst *ins, *rvar = NULL;
	MonoMethodHeader *cheader;
	MonoBasicBlock *ebblock, *sbblock;
	int i, costs;
	gboolean wj_fwd_skip = FALSE;
	MonoInst **prev_locals, **prev_args;
	MonoType **prev_arg_types;
	guint prev_real_offset;
	GHashTable *prev_cbb_hash;
	MonoBasicBlock **prev_cil_offset_to_bb;
	MonoBasicBlock *prev_cbb;
	const guchar *prev_ip;
	guchar *prev_cil_start;
	guint32 prev_cil_offset_to_bb_len;
	MonoMethod *prev_current_method;
	MonoGenericContext *prev_generic_context;
	gboolean ret_var_set, prev_ret_var_set, prev_disable_inline, virtual_ = FALSE;
	gpointer prev_wasm_inline_im;
#ifdef HOST_BROWSER
	MonoClass **prev_arg_class, **inl_arg_class;   /* MONO_WASM_JIT_RECV_CLASS */
	int prev_arg_class_n, inl_arg_class_n = 0;
	guint8 *prev_arg_stable;   /* MONO_WASM_JIT_CHA_CENSUS & 2 */
	int prev_arg_stable_n;
#endif
	double prev_s2_ctx, prev_eh_ctx;
	gboolean s2_hot;
	gint32 s2_charge = 0;
	int s2_cap;
	/* E1 (MONO_WASM_JIT_EH_INLINE): the importing method's EH state, and what to roll back if this inline is abandoned */
	gboolean eh_want = FALSE, eh_site_in_handler = FALSE, eh_made, prev_eh_in_handler;
	int eh_self;   /* the instance this callee became (0: none; a nested callee's does not count) */
	gint32 prev_eh_base, prev_eh_pos, prev_eh_first, prev_eh_cur, prev_eh_next_base;
	MonoMethodHeader *prev_eh_cur_header;
	int prev_eh_ninst;
	guint prev_eh_nclauses;

	g_assert (cfg->exception_type == MONO_EXCEPTION_NONE);

#if (MONO_INLINE_CALLED_LIMITED_METHODS)
	if ((! inline_always) && ! check_inline_called_method_name_limit (cmethod))
		return 0;
#endif
#if (MONO_INLINE_CALLER_LIMITED_METHODS)
	if ((! inline_always) && ! check_inline_caller_method_name_limit (cfg->method))
		return 0;
#endif

	if (!fsig)
		fsig = mono_method_signature_internal (cmethod);

	if (cfg->verbose_level > 2)
		printf ("INLINE START %p %s -> %s\n", cmethod,  mono_method_full_name (cfg->method, TRUE), mono_method_full_name (cmethod, TRUE));

	if (!cmethod->inline_info) {
		cfg->stat_inlineable_methods++;
		cmethod->inline_info = 1;
	}

	if (is_empty)
		*is_empty = FALSE;

	/* allocate local variables */
	cheader = mono_method_get_header_checked (cmethod, error);
	if (!cheader) {
		if (inline_always) {
			mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
			mono_error_move (cfg->error, error);
		} else {
			mono_error_cleanup (error);
		}
		return 0;
	}

	/* R315: re-check clauses on the header actually being inlined. check_inlining read a header SUMMARY; an IKVM
	 * in-place body swap (tiering.c replace_method_body_locked) can install a generation-2 header in between, and
	 * inlinee clauses are never imported (only the root's are), so a clause here would be silently dropped. Only
	 * reachable in practice once generation-1 bodies stop being excluded by their calls (MONO_WASM_JIT_INLINE_CALLS). */
	/* E1: is the call site inside a handler -- of the method being imported, or (transitively) of a method it was
	 * inlined into? No call site (ip NULL) counts as one. */
	if (cfg->wasm_eh_inline)
		eh_site_in_handler = cfg->wasm_eh_in_handler || !ip || !cfg->cil_start ||
			wj_eh_off_in_handler (cfg, GPTRDIFF_TO_UINT32 (ip - cfg->cil_start), FALSE);
	if (COMPILE_WASM (cfg) && !inline_always && cheader->num_clauses) {
		if (cfg->wasm_eh_inline && cmethod->wrapper_type == MONO_WRAPPER_NONE) {
			eh_want = TRUE;   /* E1: mono_method_to_ir checks the clauses of the header it imports (wj_eh_inst_begin) */
		} else {
			wj_p3_count (WJC_INLINE_CLAUSE_RECHECK);
			mono_metadata_free_mh (cheader);
			return 0;
		}
	}

	if (is_empty && cheader->code_size == 1 && cheader->code [0] == CEE_RET)
		*is_empty = TRUE;

	/* allocate space to store the return value */
	if (!MONO_TYPE_IS_VOID (fsig->ret)) {
		rvar = mono_compile_create_var (cfg, fsig->ret, OP_LOCAL);
	}

	prev_locals = cfg->locals;
	cfg->locals = (MonoInst **)mono_mempool_alloc0 (cfg->mempool, cheader->num_locals * sizeof (MonoInst*));
	for (i = 0; i < cheader->num_locals; ++i)
		cfg->locals [i] = mono_compile_create_var (cfg, cheader->locals [i], OP_LOCAL);

	/* allocate start and end blocks */
	/* This is needed so if the inline is aborted, we can clean up */
	NEW_BBLOCK (cfg, sbblock);
	sbblock->real_offset = real_offset;

	NEW_BBLOCK (cfg, ebblock);
	ebblock->block_num = cfg->num_bblocks++;
	ebblock->real_offset = real_offset;

	prev_args = cfg->args;
	prev_arg_types = cfg->arg_types;
	prev_ret_var_set = cfg->ret_var_set;
	prev_real_offset = cfg->real_offset;
	prev_cbb_hash = cfg->cbb_hash;
	prev_cil_offset_to_bb = cfg->cil_offset_to_bb;
	prev_cil_offset_to_bb_len = cfg->cil_offset_to_bb_len;
	prev_cil_start = cfg->cil_start;
	prev_ip = cfg->ip;
	prev_cbb = cfg->cbb;
	prev_current_method = cfg->current_method;
	prev_generic_context = cfg->generic_context;
	prev_disable_inline = cfg->disable_inline;
	prev_wasm_inline_im = cfg->wasm_cur_inline_im;

	cfg->ret_var_set = FALSE;
#ifdef HOST_BROWSER
	{ extern int mono_wasm_jit_inline_fwd;   /* MONO_WASM_JIT_INLINE_FWD: a forwarder takes no depth (bounded per stack) */
	  wj_fwd_skip = COMPILE_WASM (cfg) && mono_wasm_jit_inline_fwd && cfg->wasm_inline_fwd_skips < mono_wasm_jit_inline_fwd &&
		wj_il_is_forwarder (cheader->code, cheader->code_size); }
#endif
	if (wj_fwd_skip) {
		cfg->wasm_inline_fwd_skips ++;
		wj_p3_count (WJC_INLINE_FWD_SKIP);
	} else {
		cfg->inline_depth ++;
	}
	cfg->wasm_cur_inline_im = wj_inline_origin_imethod (cfg, cmethod);
	/* plan2x S2: take the size gate's verdict for THIS site (it ran on this ip and callee, or it is stale), and give
	 * the inlinee its context frequency; nested gates overwrite the cfg fields, so both live in locals here. */
	prev_s2_ctx = cfg->wasm_s2_ctx;
	s2_hot = FALSE;
	if (COMPILE_WASM (cfg) && cfg->wasm_s2_gate_ip && cfg->wasm_s2_gate_ip == ip && cfg->wasm_s2_gate_callee == cmethod) {
		s2_hot = cfg->wasm_s2_gate_hot;
		s2_charge = cfg->wasm_s2_gate_size > 0 ? cfg->wasm_s2_gate_size : (gint32) cheader->code_size;
		cfg->wasm_s2_ctx = cfg->wasm_s2_gate_f;
		wj_p3_count (WJC_S2_CTX_MATCH);
	} else {
		cfg->wasm_s2_ctx = -1;
		if (COMPILE_WASM (cfg) && cfg->wasm_jit_tier >= 2)
			wj_p3_count (WJC_S2_CTX_MISS);
	}
	cfg->wasm_s2_gate_ip = NULL;
	/* EH_INLINE bits 128 / 256: the inlinee's EH frequency (calls per root entry; -1 unknown), from the gate's */
	prev_eh_ctx = cfg->wasm_eh_ctx;
	cfg->wasm_eh_ctx = cfg->wasm_eh_gate_ip && cfg->wasm_eh_gate_ip == ip && cfg->wasm_eh_gate_callee == cmethod ? cfg->wasm_eh_gate_f : -1;
	cfg->wasm_eh_gate_ip = NULL;

	if (ip && *ip == CEE_CALLVIRT && !(cmethod->flags & METHOD_ATTRIBUTE_STATIC))
		virtual_ = TRUE;

	if (cfg->wasm_inl_sp < (int) G_N_ELEMENTS (cfg->wasm_inl_stack))
		cfg->wasm_inl_stack [cfg->wasm_inl_sp] = cmethod;
	cfg->wasm_inl_sp++;
	prev_eh_base = cfg->wasm_eh_base;
	prev_eh_pos = cfg->wasm_eh_pos;
	prev_eh_first = cfg->wasm_eh_first;
	prev_eh_cur = cfg->wasm_eh_cur;
	prev_eh_cur_header = cfg->wasm_eh_cur_header;
	prev_eh_in_handler = cfg->wasm_eh_in_handler;
	prev_eh_ninst = cfg->wasm_eh_ninst;
	prev_eh_nclauses = cfg->header->num_clauses;
	prev_eh_next_base = cfg->wasm_eh_next_base;
	if (cfg->wasm_eh_inline) {
		cfg->wasm_eh_in_handler = eh_site_in_handler;
		cfg->wasm_eh_base = -1;   /* no clauses of its own, unless wj_eh_inst_begin makes it an instance */
		cfg->wasm_eh_want = eh_want;
	}
#ifdef HOST_BROWSER
	/* MONO_WASM_JIT_RECV_CLASS: the inlinee's argument classes, read off the caller's frame (cfg->args is still the
	 * caller's here; mono_method_to_ir replaces it) and in force for exactly the inlinee's IR */
	prev_arg_class = cfg->wasm_arg_class;
	prev_arg_class_n = cfg->wasm_arg_class_n;
	inl_arg_class = wj_recv_inline_args (cfg, cmethod, fsig, sp, cheader, &inl_arg_class_n);
	cfg->wasm_arg_class = inl_arg_class;
	cfg->wasm_arg_class_n = inl_arg_class_n;
	/* MONO_WASM_JIT_CHA_CENSUS & 2: the same for the arguments' facts */
	prev_arg_stable = cfg->wasm_arg_stable;
	prev_arg_stable_n = cfg->wasm_arg_stable_n;
	cfg->wasm_arg_stable = wj_stable_inline_args (cfg, fsig, sp, cheader, &cfg->wasm_arg_stable_n);
#endif
	costs = mono_method_to_ir (cfg, cmethod, sbblock, ebblock, rvar, sp, real_offset, virtual_);
#ifdef HOST_BROWSER
	cfg->wasm_arg_class = prev_arg_class;
	cfg->wasm_arg_class_n = prev_arg_class_n;
	cfg->wasm_arg_stable = prev_arg_stable;
	cfg->wasm_arg_stable_n = prev_arg_stable_n;
#endif
	cfg->wasm_eh_want = FALSE;
	eh_self = cfg->wasm_eh_inline && cfg->wasm_eh_base > 0 ? cfg->wasm_eh_cur : 0;   /* before the restore below */
	cfg->wasm_eh_base = prev_eh_base;
	cfg->wasm_eh_pos = prev_eh_pos;
	cfg->wasm_eh_first = prev_eh_first;
	cfg->wasm_eh_cur = prev_eh_cur;
	cfg->wasm_eh_cur_header = prev_eh_cur_header;
	cfg->wasm_eh_in_handler = prev_eh_in_handler;
	eh_made = cfg->wasm_eh_ninst > prev_eh_ninst;
	cfg->wasm_inl_sp--;
#ifdef HOST_BROWSER
	wj_inline_last_costs = costs;   /* W3 census: the outermost inline_method's costs, read by the GI gate's late refusal */
#endif

	ret_var_set = cfg->ret_var_set;

	cfg->real_offset = prev_real_offset;
	cfg->cbb_hash = prev_cbb_hash;
	cfg->cil_offset_to_bb = prev_cil_offset_to_bb;
	cfg->cil_offset_to_bb_len = prev_cil_offset_to_bb_len;
	cfg->cil_start = prev_cil_start;
	cfg->ip = prev_ip;
	cfg->locals = prev_locals;
	cfg->args = prev_args;
	cfg->arg_types = prev_arg_types;
	cfg->current_method = prev_current_method;
	cfg->generic_context = prev_generic_context;
	cfg->ret_var_set = prev_ret_var_set;
	cfg->disable_inline = prev_disable_inline;
	cfg->wasm_cur_inline_im = prev_wasm_inline_im;
	cfg->wasm_s2_ctx = prev_s2_ctx;
	cfg->wasm_eh_ctx = prev_eh_ctx;
	if (wj_fwd_skip)
		cfg->wasm_inline_fwd_skips --;
	else
		cfg->inline_depth --;

	{ extern int mono_wasm_jit_s2_hot_cost;   /* plan2x S2: a hot site's cost cap, when it is the larger */
	  s2_cap = COMPILE_WASM (cfg) && cfg->wasm_inline_cost_cap > 0 ? cfg->wasm_inline_cost_cap : 60;
	  if (s2_hot && mono_wasm_jit_s2_hot_cost > s2_cap)
		s2_cap = mono_wasm_jit_s2_hot_cost; }
	if ((costs >= 0 && costs < s2_cap) ||
	    inline_always || (costs >= 0 && aggressive_inline_method (cfg, cmethod))) {
		if (cfg->verbose_level > 2)
			printf ("INLINE END %s -> %s\n", mono_method_full_name (cfg->method, TRUE), mono_method_full_name (cmethod, TRUE));
		if (COMPILE_WASM (cfg)) {
			wj_p3_count (WJC_INLINE_ACCEPTED);   /* the ACTION: counted at the accepted return (R315) */
#ifdef HOST_BROWSER
			if (eh_self) {   /* E1: counted once per accepted EH instance, with the clauses it brought */
				WjEhInst *k = &cfg->wasm_eh_inst [eh_self];
				mono_wasm_jit_count (WJC_EHINL_ACCEPTED);
				for (int c = 0; c < k->n; ++c)
					mono_wasm_jit_count (k->local [c].flags == MONO_EXCEPTION_CLAUSE_NONE ? WJC_EHINL_CATCH :
						k->local [c].flags == MONO_EXCEPTION_CLAUSE_FINALLY ? WJC_EHINL_FINALLY : WJC_EHINL_FAULT);
			}
#endif
			if (s2_hot) {   /* plan2x S2: a raised site, accepted -- paid out of the root's S2 budget */
				wj_p3_count (WJC_S2_INLINED);
				cfg->wasm_s2_spent += s2_charge;
			}
			if (cfg->wasm_jit_tier >= 2)
				cfg->wasm_jit_result.t2_inlined++;   /* R316d */
#ifdef HOST_BROWSER
			{ extern int mono_wasm_jit_origin, mono_wasm_jit_s2;
			  extern void mono_wasm_jit_origin_note_inline (MonoCompile *, MonoMethod *, MonoMethodHeader *);
			  /* plan2x S2 & 1 needs the inlinees' IL ranges too: a tier-1 site inside an inlinee is counted against
			   * that inlinee's IL buffer (the names stay ORIGIN-only). */
			  if (G_UNLIKELY (mono_wasm_jit_origin || (mono_wasm_jit_s2 & 1)))
				mono_wasm_jit_origin_note_inline (cfg, cmethod, cheader); }
			{ extern void mono_wasm_jit_sw_note_inline (MonoCompile *, MonoMethod *, MonoMethodHeader *, const guint8 *, const guint8 *);
			  /* R516: always -- the stack walk reports inlined frames from it (mini-wasm-ir.inc, WjSwInlRec) */
			  mono_wasm_jit_sw_note_inline (cfg, cmethod, cheader, prev_cil_start, ip); }
#endif
		}

		mono_error_assert_ok (cfg->error);

		cfg->stat_inlined_methods++;

		/* always add some code to avoid block split failures */
		MONO_INST_NEW (cfg, ins, OP_NOP);
		MONO_ADD_INS (prev_cbb, ins);

		prev_cbb->next_bb = sbblock;
		link_bblock (cfg, prev_cbb, sbblock);

		/*
		 * Get rid of the begin and end bblocks if possible to aid local
		 * optimizations.
		 */
		if (prev_cbb->out_count == 1)
			mono_merge_basic_blocks (cfg, prev_cbb, sbblock);

		/* E1: not an EH instance's first block -- a try starting at its IL 0 would merge into the call site's block
		 * and lose its EH position (and its try region) */
		if (!eh_self && (prev_cbb->out_count == 1) && (prev_cbb->out_bb [0]->in_count == 1) && (prev_cbb->out_bb [0] != ebblock))
			mono_merge_basic_blocks (cfg, prev_cbb, prev_cbb->out_bb [0]);

		if ((ebblock->in_count == 1) && ebblock->in_bb [0]->out_count == 1) {
			MonoBasicBlock *prev = ebblock->in_bb [0];

			if (prev->next_bb == ebblock) {
				mono_merge_basic_blocks (cfg, prev, ebblock);
				cfg->cbb = prev;
				if (!eh_self && (prev_cbb->out_count == 1) && (prev_cbb->out_bb [0]->in_count == 1) && (prev_cbb->out_bb [0] == prev)) {
					mono_merge_basic_blocks (cfg, prev_cbb, prev);
					cfg->cbb = prev_cbb;
				}
			} else {
				/* There could be a bblock after 'prev', and making 'prev' the current bb could cause problems */
				cfg->cbb = ebblock;
			}
		} else {
			/*
			 * Its possible that the rvar is set in some prev bblock, but not in others.
			 * (#1835).
			 */
			if (rvar) {
				MonoBasicBlock *bb;

				for (i = 0; i < ebblock->in_count; ++i) {
					bb = ebblock->in_bb [i];

					if (bb->last_ins && bb->last_ins->opcode == OP_NOT_REACHED) {
						cfg->cbb = bb;

						mini_emit_init_rvar (cfg, rvar->dreg, fsig->ret);
					}
				}
			}

			cfg->cbb = ebblock;
		}

		if (rvar) {
			/*
			 * If the inlined method contains only a throw, then the ret var is not
			 * set, so set it to a dummy value.
			 */
			if (!ret_var_set)
				mini_emit_init_rvar (cfg, rvar->dreg, fsig->ret);

			EMIT_NEW_TEMPLOAD (cfg, ins, rvar->inst_c0);
			*sp++ = ins;
		}
		cfg->headers_to_free = g_slist_prepend_mempool (cfg->mempool, cfg->headers_to_free, cheader);
		return costs + 1;
	} else {
#ifdef HOST_BROWSER
		/* R316f: costs < 0 is an INLINE_FAILURE inside the inlinee, otherwise the cost cap refused it */
		if (costs < 0)
			wj_t2_refuse (cfg, cmethod, WJ_T2R_ABORT, 0, 0, cfg->wasm_inline_fail_msg);
		else
			wj_t2_refuse (cfg, cmethod, WJ_T2R_COST, costs, 0, NULL);
#endif
		if (cfg->verbose_level > 2) {
			const char *msg = mono_error_get_message (cfg->error);
			printf ("INLINE ABORTED %s (cost %d) %s\n", mono_method_full_name (cmethod, TRUE), costs, msg ? msg : "");
		}
		cfg->exception_type = MONO_EXCEPTION_NONE;

		clear_cfg_error (cfg);

		/* E1: the abandoned inline's clauses and instances (its nested ones too) go; their blocks are unlinked, and
		 * exception variables left keyed in the abandoned range are reused harmlessly by whatever is laid there next */
		if (eh_made) {
			cfg->header->num_clauses = prev_eh_nclauses;
			cfg->wasm_eh_ninst = prev_eh_ninst;
			cfg->wasm_eh_next_base = prev_eh_next_base;
#ifdef HOST_BROWSER
			mono_wasm_jit_count (WJC_EHINL_ROLLBACK);
#endif
		}

		/* This gets rid of the newly added bblocks */
		cfg->cbb = prev_cbb;
	}
	cfg->headers_to_free = g_slist_prepend_mempool (cfg->mempool, cfg->headers_to_free, cheader);
	return 0;
}

/*
 * Some of these comments may well be out-of-date.
 * Design decisions: we do a single pass over the IL code (and we do bblock
 * splitting/merging in the few cases when it's required: a back jump to an IL
 * address that was not already seen as bblock starting point).
 * Code is validated as we go (full verification is still better left to metadata/verify.c).
 * Complex operations are decomposed in simpler ones right away. We need to let the
 * arch-specific code peek and poke inside this process somehow (except when the
 * optimizations can take advantage of the full semantic info of coarse opcodes).
 * All the opcodes of the form opcode.s are 'normalized' to opcode.
 * MonoInst->opcode initially is the IL opcode or some simplification of that
 * (OP_LOAD, OP_STORE). The arch-specific code may rearrange it to an arch-specific
 * opcode with value bigger than OP_LAST.
 * At this point the IR can be handed over to an interpreter, a dumb code generator
 * or to the optimizing code generator that will translate it to SSA form.
 *
 * Profiling directed optimizations.
 * We may compile by default with few or no optimizations and instrument the code
 * or the user may indicate what methods to optimize the most either in a config file
 * or through repeated runs where the compiler applies offline the optimizations to
 * each method and then decides if it was worth it.
 */

#define CHECK_TYPE(ins) if (!(ins)->type) UNVERIFIED
#define CHECK_STACK(num) if ((sp - stack_start) < (num)) UNVERIFIED
#define CHECK_STACK_OVF() if (((sp - stack_start) + 1) > header->max_stack) UNVERIFIED
#define CHECK_ARG(num) if ((unsigned)(num) >= (unsigned)num_args) UNVERIFIED
#ifdef TARGET_WASM
/* A local whose type is no type (seen once, 2026-12-21, on a boot): the memory was reused while this compile ran, as the local's
 * variable was made from a good one. The interpreter has the method; g_error in mono_type_to_regmove ended the process. */
gboolean mono_wasm_jit_note_bad_local (MonoMethod *root, MonoMethod *method, MonoMethodHeader *header, int num);
#define CHECK_LOCAL(num) if ((unsigned)(num) >= (unsigned)header->num_locals || \
	(G_UNLIKELY (header->locals [num]->type == MONO_TYPE_END) && COMPILE_WASM (cfg) && mono_wasm_jit_note_bad_local (cfg->method, method, header, (num)))) UNVERIFIED
#else
#define CHECK_LOCAL(num) if ((unsigned)(num) >= (unsigned)header->num_locals) UNVERIFIED
#endif
#define CHECK_OPSIZE(size) if ((size) < 1 || ip + (size) > end) UNVERIFIED
#define CHECK_UNVERIFIABLE(cfg) if (cfg->unverifiable) UNVERIFIED
#define CHECK_TYPELOAD(klass) if (!(klass) || mono_class_has_failure (klass)) TYPE_LOAD_ERROR ((klass))

#define CLEAR_TYPELOAD_EXCEPTION(cfg) if (cfg->exception_type == MONO_EXCEPTION_TYPE_LOAD) { clear_cfg_error (cfg); cfg->exception_type = MONO_EXCEPTION_NONE; }
#define CLASS_HAS_FAILURE(klass) (!(klass) || mono_class_has_failure (klass))
#define HANDLE_TYPELOAD_ERROR(cfg,klass) do { \
		if (!cfg->compile_aot) \
			TYPE_LOAD_ERROR ((klass)); \
		emit_type_load_failure (cfg, klass); \
		CLEAR_TYPELOAD_EXCEPTION (cfg); \
	} while (0)

/* offset from br.s -> br like opcodes */
#define BIG_BRANCH_OFFSET 13

static gboolean
ip_in_bb (MonoCompile *cfg, MonoBasicBlock *bb, const guint8* ip)
{
	MonoBasicBlock *b = cfg->cil_offset_to_bb [ip - cfg->cil_start];

	return b == NULL || b == bb;
}

static int
get_basic_blocks (MonoCompile *cfg, MonoMethodHeader* header, guint real_offset, guchar *start, guchar *end, guchar **pos)
{
	guchar *ip = start;
	guchar *target;
	int i;
	guint cli_addr;
	MonoBasicBlock *bblock;
	const MonoOpcode *opcode;

	while (ip < end) {
		cli_addr = GPTRDIFF_TO_UINT (ip - start);
		i = mono_opcode_value ((const guint8 **)&ip, end);
		if (i < 0)
			UNVERIFIED;
		opcode = &mono_opcodes [i];
		switch (opcode->argument) {
		case MonoInlineNone:
			ip++;
			break;
		case MonoInlineString:
		case MonoInlineType:
		case MonoInlineField:
		case MonoInlineMethod:
		case MonoInlineTok:
		case MonoInlineSig:
		case MonoShortInlineR:
		case MonoInlineI:
			ip += 5;
			break;
		case MonoInlineVar:
			ip += 3;
			break;
		case MonoShortInlineVar:
		case MonoShortInlineI:
			ip += 2;
			break;
		case MonoShortInlineBrTarget:
			target = start + cli_addr + 2 + (signed char)ip [1];
			GET_BBLOCK (cfg, bblock, target);
			ip += 2;
			if (ip < end)
				GET_BBLOCK (cfg, bblock, ip);
			break;
		case MonoInlineBrTarget:
			target = start + cli_addr + 5 + (gint32)read32 (ip + 1);
			GET_BBLOCK (cfg, bblock, target);
			ip += 5;
			if (ip < end)
				GET_BBLOCK (cfg, bblock, ip);
			break;
		case MonoInlineSwitch: {
			guint32 n = read32 (ip + 1);
			guint32 j;
			ip += 5;
			cli_addr += 5 + 4 * n;
			target = start + cli_addr;
			GET_BBLOCK (cfg, bblock, target);

			for (j = 0; j < n; ++j) {
				target = start + cli_addr + (gint32)read32 (ip);
				GET_BBLOCK (cfg, bblock, target);
				ip += 4;
			}
			break;
		}
		case MonoInlineR:
		case MonoInlineI8:
			ip += 9;
			break;
		default:
			g_assert_not_reached ();
		}

		if (i == CEE_THROW) {
			guchar *bb_start = ip - 1;

			/* Find the start of the bblock containing the throw */
			bblock = NULL;
			while ((bb_start >= start) && !bblock) {
				bblock = cfg->cil_offset_to_bb [(bb_start) - start];
				bb_start --;
			}
			if (bblock)
				bblock->out_of_line = 1;
		}
	}
	return 0;
unverified:
exception_exit:
	*pos = ip;
	return 1;
}

static MonoMethod *
mini_get_method_allow_open (MonoMethod *m, guint32 token, MonoClass *klass, MonoGenericContext *context, MonoError *error)
{
	MonoMethod *method;

	error_init (error);

	if (m->wrapper_type != MONO_WRAPPER_NONE) {
		method = (MonoMethod *)mono_method_get_wrapper_data (m, token);
		if (context) {
			method = mono_class_inflate_generic_method_checked (method, context, error);
		}
	} else {
		method = mono_get_method_checked (m_class_get_image (m->klass), token, klass, context, error);
	}

	return method;
}

static MonoMethod *
mini_get_method (MonoCompile *cfg, MonoMethod *m, guint32 token, MonoClass *klass, MonoGenericContext *context)
{
	ERROR_DECL (error);
	MonoMethod *method = mini_get_method_allow_open (m, token, klass, context, cfg ? cfg->error : error);

	if (method && cfg && !cfg->gshared && mono_class_is_open_constructed_type (m_class_get_byval_arg (method->klass))) {
		mono_error_set_bad_image (cfg->error, m_class_get_image (cfg->method->klass), "Method with open type while not compiling gshared");
		method = NULL;
	}

	if (!method && !cfg)
		mono_error_cleanup (error); /* FIXME don't swallow the error */

	return method;
}

static MonoMethodSignature*
mini_get_signature (MonoMethod *method, guint32 token, MonoGenericContext *context, MonoError *error)
{
	MonoMethodSignature *fsig;

	error_init (error);
	if (method->wrapper_type != MONO_WRAPPER_NONE) {
		fsig = (MonoMethodSignature *)mono_method_get_wrapper_data (method, token);
	} else {
		fsig = mono_metadata_parse_signature_checked (m_class_get_image (method->klass), token, error);
		return_val_if_nok (error, NULL);
	}
	if (context) {
		fsig = mono_inflate_generic_signature(fsig, context, error);
	}
	return fsig;
}

/*
 * Return the original method is a wrapper is specified. We can only access
 * the custom attributes from the original method.
 */
static MonoMethod*
get_original_method (MonoMethod *method)
{
	if (method->wrapper_type == MONO_WRAPPER_NONE)
		return method;

	/* native code (which is like Critical) can call any managed method XXX FIXME XXX to validate all usages */
	if (method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED)
		return NULL;

	/* in other cases we need to find the original method */
	return mono_marshal_method_from_wrapper (method);
}

static guchar*
il_read_op (guchar *ip, guchar *end, guchar first_byte, MonoOpcodeEnum desired_il_op)
// If ip is desired_il_op, return the next ip, else NULL.
{
	if (G_LIKELY (ip < end) && G_UNLIKELY (*ip == first_byte)) {
		MonoOpcodeEnum il_op = MonoOpcodeEnum_Invalid;
		// mono_opcode_value_and_size updates ip, but not in the expected way.
		const guchar *temp_ip = ip;
		const int size = mono_opcode_value_and_size (&temp_ip, end, &il_op);
		return (G_LIKELY (size > 0) && G_UNLIKELY (il_op == desired_il_op)) ? (ip + size) : NULL;
	}
	return NULL;
}

static guchar*
il_read_op_and_token (guchar *ip, guchar *end, guchar first_byte, MonoOpcodeEnum desired_il_op, guint32 *token)
{
	ip = il_read_op (ip, end, first_byte, desired_il_op);
	if (ip)
		*token = read32 (ip - 4); // could be +1 or +2 from start
	return ip;
}

static guchar*
il_read_branch_and_target (guchar *ip, guchar *end, guchar first_byte, MonoOpcodeEnum desired_il_op, int size, guchar **target)
{
	ip = il_read_op (ip, end, first_byte, desired_il_op);
	if (ip) {
		gint32 delta = 0;
		switch (size) {
		case  1:
			delta = (signed char)ip [-1];
			break;
		case  4:
			delta = (gint32)read32 (ip - 4);
			break;
		}
		// FIXME verify it is within the function and start of an instruction.
		*target = ip + delta;
		return ip;
	}
	return NULL;
}

#define il_read_brtrue(ip, end, target) 	(il_read_branch_and_target (ip, end, CEE_BRTRUE,    MONO_CEE_BRTRUE,    4, target))
#define il_read_brtrue_s(ip, end, target) 	(il_read_branch_and_target (ip, end, CEE_BRTRUE_S,  MONO_CEE_BRTRUE_S,  1, target))
#define il_read_brfalse(ip, end, target) 	(il_read_branch_and_target (ip, end, CEE_BRFALSE,   MONO_CEE_BRFALSE,   4, target))
#define il_read_brfalse_s(ip, end, target) 	(il_read_branch_and_target (ip, end, CEE_BRFALSE_S, MONO_CEE_BRFALSE_S, 1, target))
#define il_read_dup(ip, end) 			(il_read_op 		   (ip, end, CEE_DUP, MONO_CEE_DUP))
#define il_read_newobj(ip, end, token) 		(il_read_op_and_token 	   (ip, end, CEE_NEW_OBJ, MONO_CEE_NEWOBJ, token))
#define il_read_ldtoken(ip, end, token) 	(il_read_op_and_token 	   (ip, end, CEE_LDTOKEN, MONO_CEE_LDTOKEN, token))
#define il_read_call(ip, end, token) 		(il_read_op_and_token      (ip, end, CEE_CALL, MONO_CEE_CALL, token))
#define il_read_callvirt(ip, end, token)	(il_read_op_and_token 	   (ip, end, CEE_CALLVIRT, MONO_CEE_CALLVIRT, token))
#define il_read_initobj(ip, end, token)         (il_read_op_and_token 	   (ip, end, CEE_PREFIX1, MONO_CEE_INITOBJ, token))
#define il_read_constrained(ip, end, token)     (il_read_op_and_token      (ip, end, CEE_PREFIX1, MONO_CEE_CONSTRAINED_, token))
#define il_read_unbox_any(ip, end, token)     (il_read_op_and_token      (ip, end, CEE_UNBOX_ANY, MONO_CEE_UNBOX_ANY, token))

/*
 * Check that the IL instructions at ip are the array initialization
 * sequence and return the pointer to the data and the size.
 */
static const char*
initialize_array_data (MonoCompile *cfg, MonoMethod *method, gboolean aot, guchar *ip,
		guchar *end, MonoClass *klass, guint32 len, int *out_size,
		guint32 *out_field_token, MonoOpcodeEnum *il_op, guchar **next_ip)
{
	/*
	 * newarr[System.Int32]
	 * dup
	 * ldtoken field valuetype ...
	 * call void class [mscorlib]System.Runtime.CompilerServices.RuntimeHelpers::InitializeArray(class [mscorlib]System.Array, valuetype [mscorlib]System.RuntimeFieldHandle)
	 */

	guint32 token;
	guint32 field_token;

	if  ((ip = il_read_dup (ip, end))
			&& ip_in_bb (cfg, cfg->cbb, ip)
			&& (ip = il_read_ldtoken (ip, end, &field_token))
			&& IS_FIELD_DEF (field_token)
			&& ip_in_bb (cfg, cfg->cbb, ip)
			&& (ip = il_read_call (ip, end, &token))) {
		ERROR_DECL (error);
		guint32 rva;
		const char *data_ptr;
		int size = 0;
		MonoMethod *cmethod;
		MonoClass *dummy_class;
		MonoClassField *field = mono_field_from_token_checked (m_class_get_image (method->klass), field_token, &dummy_class, NULL, error);
		int dummy_align;

		if (!field) {
			mono_error_cleanup (error); /* FIXME don't swallow the error */
			return NULL;
		}

		*out_field_token = field_token;

		cmethod = mini_get_method (NULL, method, token, NULL, NULL);
		if (!cmethod)
			return NULL;
		if (strcmp (cmethod->name, "InitializeArray") || strcmp (m_class_get_name (cmethod->klass), "RuntimeHelpers") || m_class_get_image (cmethod->klass) != mono_defaults.corlib)
			return NULL;
		switch (mini_get_underlying_type (m_class_get_byval_arg (klass))->type) {
		case MONO_TYPE_I1:
		case MONO_TYPE_U1:
			size = 1; break;
		/* we need to swap on big endian, so punt. Should we handle R4 and R8 as well? */
#if TARGET_BYTE_ORDER == G_LITTLE_ENDIAN
		case MONO_TYPE_I2:
		case MONO_TYPE_U2:
			size = 2; break;
		case MONO_TYPE_I4:
		case MONO_TYPE_U4:
		case MONO_TYPE_R4:
			size = 4; break;
		case MONO_TYPE_R8:
		case MONO_TYPE_I8:
		case MONO_TYPE_U8:
			size = 8; break;
#endif
		default:
			return NULL;
		}
		size *= len;
		if (size > mono_type_size (field->type, &dummy_align))
		    return NULL;
		*out_size = size;
		/*g_print ("optimized in %s: size: %d, numelems: %d\n", method->name, size, newarr->inst_newa_len->inst_c0);*/
		MonoImage *method_klass_image = m_class_get_image (method->klass);
		if (!image_is_dynamic (method_klass_image)) {
			guint32 field_index = mono_metadata_token_index (field_token);
			mono_metadata_field_info (method_klass_image, field_index - 1, NULL, &rva, NULL);
			data_ptr = mono_image_rva_map_sized (method_klass_image, rva, (guint32)size);
			/*g_print ("field: 0x%08x, rva: %d, rva_ptr: %p\n", read32 (ip + 2), rva, data_ptr);*/
			/* for aot code we do the lookup on load */
			if (aot && data_ptr)
				data_ptr = (const char *)GUINT_TO_POINTER (rva);
		} else {
			/*FIXME is it possible to AOT a SRE assembly not meant to be saved? */
			g_assert (!aot);
			data_ptr = mono_field_get_data (field);
		}
		if (!data_ptr)
			return NULL;
		*il_op = MONO_CEE_CALL;
		*next_ip = ip;
		return data_ptr;
	}
	return NULL;
}

static void
set_exception_type_from_invalid_il (MonoCompile *cfg, MonoMethod *method, guchar *ip)
{
	ERROR_DECL (error);
	char *method_fname = mono_method_full_name (method, TRUE);
	char *method_code;
	MonoMethodHeader *header = mono_method_get_header_checked (method, error);

	if (!header) {
		method_code = g_strdup_printf ("could not parse method body due to %s", mono_error_get_message (error));
		mono_error_cleanup (error);
	} else if (header->code_size == 0)
		method_code = g_strdup ("method body is empty.");
	else
		method_code = mono_disasm_code_one (NULL, method, ip, NULL);
	mono_cfg_set_exception_invalid_program (cfg, g_strdup_printf ("Invalid IL code in %s: %s\n", method_fname, method_code));
 	g_free (method_fname);
 	g_free (method_code);
	cfg->headers_to_free = g_slist_prepend_mempool (cfg->mempool, cfg->headers_to_free, header);
}

guint32
mono_type_to_stloc_coerce (MonoType *type)
{
	if (m_type_is_byref (type))
		return 0;

	type = mini_get_underlying_type (type);
handle_enum:
	switch (type->type) {
	case MONO_TYPE_I1:
		return OP_ICONV_TO_I1;
	case MONO_TYPE_U1:
		return OP_ICONV_TO_U1;
	case MONO_TYPE_I2:
		return OP_ICONV_TO_I2;
	case MONO_TYPE_U2:
		return OP_ICONV_TO_U2;
	case MONO_TYPE_I4:
	case MONO_TYPE_U4:
	case MONO_TYPE_I:
	case MONO_TYPE_U:
	case MONO_TYPE_PTR:
	case MONO_TYPE_FNPTR:
	case MONO_TYPE_CLASS:
	case MONO_TYPE_STRING:
	case MONO_TYPE_OBJECT:
	case MONO_TYPE_SZARRAY:
	case MONO_TYPE_ARRAY:
	case MONO_TYPE_I8:
	case MONO_TYPE_U8:
	case MONO_TYPE_R4:
	case MONO_TYPE_R8:
	case MONO_TYPE_TYPEDBYREF:
	case MONO_TYPE_GENERICINST:
		return 0;
	case MONO_TYPE_VALUETYPE:
		if (m_class_is_enumtype (m_type_data_get_klass_unchecked (type))) {
			type = mono_class_enum_basetype_internal (m_type_data_get_klass_unchecked (type));
			goto handle_enum;
		}
		return 0;
	case MONO_TYPE_VAR:
	case MONO_TYPE_MVAR: //TODO I believe we don't need to handle gsharedvt as there won't be match and, for example, u1 is not covariant to u32
		return 0;
	default:
		g_error ("unknown type 0x%02x in mono_type_to_stloc_coerce", type->type);
	}
	return -1;
}

static void
emit_stloc_ir (MonoCompile *cfg, MonoInst **sp, MonoMethodHeader *header, int n)
{
	MonoInst *ins;
	guint32 coerce_op = mono_type_to_stloc_coerce (header->locals [n]);

	if (coerce_op) {
		if (cfg->cbb->last_ins == sp [0] && sp [0]->opcode == coerce_op) {
			if (cfg->verbose_level > 2)
				printf ("Found existing coercing is enough for stloc\n");
		} else {
			MONO_INST_NEW (cfg, ins, coerce_op);
			ins->dreg = alloc_ireg (cfg);
			ins->sreg1 = sp [0]->dreg;
			ins->type = STACK_I4;
			ins->klass = mono_class_from_mono_type_internal (header->locals [n]);
			MONO_ADD_INS (cfg->cbb, ins);
			*sp = mono_decompose_opcode (cfg, ins);
		}
	}

	guint32 opcode = mono_type_to_regmove (cfg, header->locals [n]);
	if (!cfg->deopt && (opcode == OP_MOVE) && cfg->cbb->last_ins == sp [0]  &&
			((sp [0]->opcode == OP_ICONST) || (sp [0]->opcode == OP_I8CONST))) {
		/* Optimize reg-reg moves away */
		/*
		 * Can't optimize other opcodes, since sp[0] might point to
		 * the last ins of a decomposed opcode.
		 */
		sp [0]->dreg = (cfg)->locals [n]->dreg;
	} else {
		EMIT_NEW_LOCSTORE (cfg, ins, n, *sp);
	}
}

static void
emit_starg_ir (MonoCompile *cfg, MonoInst **sp, int n)
{
	MonoInst *ins;
	guint32 coerce_op = mono_type_to_stloc_coerce (cfg->arg_types [n]);

	if (coerce_op) {
		if (cfg->cbb->last_ins == sp [0] && sp [0]->opcode == coerce_op) {
			if (cfg->verbose_level > 2)
				printf ("Found existing coercing is enough for starg\n");
		} else {
			MONO_INST_NEW (cfg, ins, coerce_op);
			ins->dreg = alloc_ireg (cfg);
			ins->sreg1 = sp [0]->dreg;
			ins->type = STACK_I4;
			ins->klass = mono_class_from_mono_type_internal (cfg->arg_types [n]);
			MONO_ADD_INS (cfg->cbb, ins);
			*sp = mono_decompose_opcode (cfg, ins);
		}
	}

	EMIT_NEW_ARGSTORE (cfg, ins, n, *sp);
}

/*
 * ldloca inhibits many optimizations so try to get rid of it in common
 * cases.
 */
static guchar *
emit_optimized_ldloca_ir (MonoCompile *cfg, guchar *ip, guchar *end, int local)
{
	guint32 token;
	MonoClass *klass;
	MonoType *type;

	guchar *start = ip;

	if  ((ip = il_read_initobj (ip, end, &token)) && ip_in_bb (cfg, cfg->cbb, start + 1)) {
		/* From the INITOBJ case */
		klass = mini_get_class (cfg->current_method, token, cfg->generic_context);
		if (CLASS_HAS_FAILURE (klass)) {
			HANDLE_TYPELOAD_ERROR (cfg, klass);
		}
		type = mini_get_underlying_type (m_class_get_byval_arg (klass));
		emit_init_local (cfg, local, type, TRUE);
		return ip;
	}
 exception_exit:
	return NULL;
}

static MonoInst*
handle_call_res_devirt (MonoCompile *cfg, MonoMethod *cmethod, MonoInst *call_res)
{
	MonoClass *ret_klass = mini_handle_call_res_devirt (cmethod);

	if (ret_klass) {
		MonoInst *typed_objref;
		MONO_INST_NEW (cfg, typed_objref, OP_TYPED_OBJREF);
		typed_objref->type = STACK_OBJ;
		typed_objref->dreg = alloc_ireg_ref (cfg);
		typed_objref->sreg1 = call_res->dreg;
		typed_objref->klass = ret_klass;
		MONO_ADD_INS (cfg->cbb, typed_objref);

		call_res = typed_objref;

		/* Force decompose */
		cfg->flags |= MONO_CFG_NEEDS_DECOMPOSE;
		cfg->cbb->needs_decompose = TRUE;
	}

	return call_res;
}

static gboolean
is_exception_class (MonoClass *klass)
{
	if (G_LIKELY (m_class_get_supertypes (klass)))
		return mono_class_has_parent_fast (klass, mono_defaults.exception_class);
	while (klass) {
		if (klass == mono_defaults.exception_class)
			return TRUE;
		klass = m_class_get_parent (klass);
	}
	return FALSE;
}

/*
 * is_jit_optimizer_disabled:
 *
 *   Determine whenever M's assembly has a DebuggableAttribute with the
 * IsJITOptimizerDisabled flag set.
 */
static gboolean
is_jit_optimizer_disabled (MonoMethod *m)
{
	MonoAssembly *ass = m_class_get_image (m->klass)->assembly;

	g_assert (ass);
	if (ass->jit_optimizer_disabled_inited)
		return ass->jit_optimizer_disabled;
	return mono_assembly_is_jit_optimizer_disabled (ass);
}

gboolean
mono_is_supported_tailcall_helper (gboolean value, const char *svalue)
{
	if (!value)
		mono_tailcall_print ("%s %s\n", __func__, svalue);
	return value;
}

static gboolean
mono_is_not_supported_tailcall_helper (gboolean value, const char *svalue, MonoMethod *method, MonoMethod *cmethod)
{
	// Return value, printing if it inhibits tailcall.

	if (value && mono_tailcall_print_enabled ()) {
		const char *lparen = strchr (svalue, ' ') ? "(" : "";
		const char *rparen = *lparen ? ")" : "";
		mono_tailcall_print ("%s %s -> %s %s%s%s:%d\n", __func__, method->name, cmethod->name, lparen, svalue, rparen, value);
	}
	return value;
}

#define IS_NOT_SUPPORTED_TAILCALL(x) (mono_is_not_supported_tailcall_helper((x), #x, method, cmethod))

static gboolean
is_supported_tailcall (MonoCompile *cfg, const guint8 *ip, MonoMethod *method, MonoMethod *cmethod, MonoMethodSignature *fsig,
	gboolean virtual_, gboolean extra_arg, gboolean *ptailcall_calli)
{
	// Some checks apply to "regular", some to "calli", some to both.
	// To ease burden on caller, always compute regular and calli.

	gboolean tailcall = TRUE;
	gboolean tailcall_calli = TRUE;

	if (IS_NOT_SUPPORTED_TAILCALL (virtual_ && !cfg->backend->have_op_tailcall_membase))
		tailcall = FALSE;

	if (IS_NOT_SUPPORTED_TAILCALL (!cfg->backend->have_op_tailcall_reg))
		tailcall_calli = FALSE;

	if (!tailcall && !tailcall_calli)
		goto exit;

	// FIXME in calli, there is no type for the this parameter,
	// so we assume it might be valuetype; in future we should issue a range
	// check, so rule out pointing to frame (for other reference parameters also)

	if (       IS_NOT_SUPPORTED_TAILCALL (cmethod && fsig->hasthis && m_class_is_valuetype (cmethod->klass)) // This might point to the current method's stack. Emit range check?
		|| IS_NOT_SUPPORTED_TAILCALL (cmethod && (cmethod->flags & METHOD_ATTRIBUTE_PINVOKE_IMPL))
		|| IS_NOT_SUPPORTED_TAILCALL (fsig->pinvoke) // i.e. if !cmethod (calli)
		|| IS_NOT_SUPPORTED_TAILCALL (cfg->method->save_lmf)
		|| IS_NOT_SUPPORTED_TAILCALL (!cmethod && fsig->hasthis) // FIXME could be valuetype to current frame; range check
		|| IS_NOT_SUPPORTED_TAILCALL (cmethod && cmethod->wrapper_type && cmethod->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD)

		// http://www.mono-project.com/docs/advanced/runtime/docs/generic-sharing/
		//
		// 1. Non-generic non-static methods of reference types have access to the
		//    RGCTX via the "this" argument (this->vtable->rgctx).
		// 2. a Non-generic static methods of reference types and b. non-generic methods
		//    of value types need to be passed a pointer to the caller's class's VTable in the MONO_ARCH_RGCTX_REG register.
		// 3. Generic methods need to be passed a pointer to the MRGCTX in the MONO_ARCH_RGCTX_REG register
		//
		// That is what vtable_arg is here (always?).
		//
		// Passing vtable_arg uses (requires?) a volatile non-parameter register,
		// such as AMD64 rax, r10, r11, or the return register on many architectures.
		// ARM32 does not always clearly have such a register. ARM32's return register
		// is a parameter register.
		// iPhone could use r9 except on old systems. iPhone/ARM32 is not particularly
		// important. Linux/arm32 is less clear.
		// ARM32's scratch r12 might work but only with much collateral change.
		//
		// Imagine F1 calls F2, and F2 tailcalls F3.
		// F2 and F3 are managed. F1 is native.
		// Without a tailcall, F2 can save and restore everything needed for F1.
		// However if the extra parameter were in a non-volatile, such as ARM32 V5/R8,
		// F3 cannot easily restore it for F1, in the current scheme. The current
		// scheme where the extra parameter is not merely an extra parameter, but
		// passed "outside of the ABI".
		//
		// If all native to managed transitions are intercepted and wrapped (w/o tailcall),
		// then they can preserve this register and the rest of the managed callgraph
		// treat it as volatile.
		//
		// Interface method dispatch has the same problem (imt_arg).

		|| IS_NOT_SUPPORTED_TAILCALL (extra_arg && !cfg->backend->have_volatile_non_param_register)
		|| IS_NOT_SUPPORTED_TAILCALL (cfg->gsharedvt)
		) {
		tailcall_calli = FALSE;
		tailcall = FALSE;
		goto exit;
	}

	for (int i = 0; i < fsig->param_count; ++i) {
		if (IS_NOT_SUPPORTED_TAILCALL (m_type_is_byref (fsig->params [i]) || fsig->params [i]->type == MONO_TYPE_PTR || fsig->params [i]->type == MONO_TYPE_FNPTR)) {
			tailcall_calli = FALSE;
			tailcall = FALSE; // These can point to the current method's stack. Emit range check?
			goto exit;
		}
	}

	MonoMethodSignature *caller_signature;
	MonoMethodSignature *callee_signature;
	caller_signature = mono_method_signature_internal (method);
	callee_signature = cmethod ? mono_method_signature_internal (cmethod) : fsig;

	g_assert (caller_signature);
	g_assert (callee_signature);

	// Require an exact match on return type due to various conversions in emit_move_return_value that would be skipped.
	// The main troublesome conversions are double <=> float.
	// CoreCLR allows some conversions here, such as integer truncation.
	// As well I <=> I[48] and U <=> U[48] would be ok, for matching size.
	if (IS_NOT_SUPPORTED_TAILCALL (mini_get_underlying_type (caller_signature->ret)->type != mini_get_underlying_type (callee_signature->ret)->type)
		|| IS_NOT_SUPPORTED_TAILCALL (!mono_arch_tailcall_supported (cfg, caller_signature, callee_signature, virtual_))) {
		tailcall_calli = FALSE;
		tailcall = FALSE;
		goto exit;
	}

	/* Debugging support */
#if 0
	if (!mono_debug_count ()) {
		tailcall_calli = FALSE;
		tailcall = FALSE;
		goto exit;
	}
#endif
	// See check_sp in mini_emit_calli_full.
	if (tailcall_calli && IS_NOT_SUPPORTED_TAILCALL (mini_should_check_stack_pointer (cfg)))
		tailcall_calli = FALSE;
exit:
	mono_tailcall_print ("tail.%s %s -> %s tailcall:%d tailcall_calli:%d gshared:%d extra_arg:%d virtual_:%d\n",
			mono_opcode_name (*ip), method->name, cmethod ? cmethod->name : "calli", tailcall, tailcall_calli,
			cfg->gshared, extra_arg, virtual_);

	*ptailcall_calli = tailcall_calli;
	return tailcall;
}

/*
 * is_addressable_valuetype_load
 *
 *    Returns true if a previous load can be done without doing an extra copy, given the new instruction ip and the type of the object being loaded ldtype
 */
static gboolean
is_addressable_valuetype_load (MonoCompile* cfg, guint8* ip, MonoType* ldtype)
{
	/* Avoid loading a struct just to load one of its fields */
	gboolean is_load_instruction = (*ip == CEE_LDFLD);
	gboolean is_in_previous_bb = ip_in_bb(cfg, cfg->cbb, ip);
	gboolean is_struct = MONO_TYPE_ISSTRUCT(ldtype);
	return is_load_instruction && is_in_previous_bb && is_struct;
}

/*
 * check_get_virtual_method_assumptions:
 *
 * This shadows mono_class_get_virtual_method, but instead of actually resolving
 * the virtual method, this only checks if mono_class_get_virtual_method would
 * succeed. This is in place because that function fails catastrophically in some
 * cases, bringing down the entire runtime. Returns TRUE if the function is safe
 * to call, FALSE otherwise.
 */
static gboolean
check_get_virtual_method_assumptions (MonoClass* klass, MonoMethod* method)
{
	if (m_class_is_abstract(klass))
		return FALSE;

	if (((method->flags & METHOD_ATTRIBUTE_FINAL) || !(method->flags & METHOD_ATTRIBUTE_VIRTUAL)))
		return TRUE;

	mono_class_setup_vtable (klass);
	if (m_class_get_vtable (klass) == NULL)
		return FALSE;

	if (method->slot == -1) {
		if (method->is_inflated) {
			if (((MonoMethodInflated*)method)->declaring->slot == -1)
				return FALSE;
		} else {
			return FALSE;
		}
	}

	if (method->slot != -1 && mono_class_is_interface (method->klass)) {
		gboolean variance_used = FALSE;
		int iface_offset = mono_class_interface_offset_with_variance (klass, method->klass, &variance_used);
		if (iface_offset <= 0)
			return FALSE;
    }

	if (method->is_inflated)
		return FALSE;

	return TRUE;
}

/*
 * try_prepare_objaddr_callvirt_optimization:
 *
 * Determine in a load+callvirt optimization can be performed and if so,
 * resolve the callvirt target method, so that it can behave as call.
 * Returns null, if the optimization cannot be performed.
 */
static MonoMethod*
try_prepare_objaddr_callvirt_optimization (MonoCompile *cfg, guchar *next_ip, guchar* end, MonoMethod *method, MonoGenericContext* generic_context, MonoType *param_type)
{
	g_assert(param_type);
	MonoClass *klass = mono_class_from_mono_type_internal (param_type);

	// TODO: relax the _is_def requirement?
	if (cfg->compile_aot || cfg->compile_llvm || !klass || !mono_class_is_def (klass))
		return NULL;

	guchar* callvirt_ip;
	guint32 callvirt_proc_token;
	if (!(callvirt_ip = il_read_callvirt (next_ip, end, &callvirt_proc_token)) ||
		!ip_in_bb (cfg, cfg->cbb, callvirt_ip))
		return NULL;

	MonoMethod* iface_method = mini_get_method (cfg, method, callvirt_proc_token, NULL, generic_context);
	if (!iface_method ||
		iface_method->is_generic ||
		iface_method->dynamic || 					// Reflection.Emit-generated methods should have this flag
		!strcmp (iface_method->name, "GetHashCode") || // the callvirt handler itself optimizes those
		(iface_method->iflags & METHOD_IMPL_ATTRIBUTE_RUNTIME))
		return NULL;

	MonoMethodSignature* iface_method_sig;
	if (!((iface_method_sig = mono_method_signature_internal (iface_method)) &&
		iface_method_sig->hasthis &&
		iface_method_sig->param_count == 0 &&
		!iface_method_sig->has_type_parameters &&
		iface_method_sig->generic_param_count == 0))
		return NULL;

	if (!check_get_virtual_method_assumptions (klass, iface_method))
		return NULL;

	ERROR_DECL (struct_method_error);
	MonoMethod* struct_method = mono_class_get_virtual_method (klass, iface_method, struct_method_error);

	if (is_ok (struct_method_error)) {
		if (!struct_method || !MONO_METHOD_IS_FINAL (struct_method))
			return NULL;

		MonoMethodSignature* struct_method_sig = mono_method_signature_internal (struct_method);
		if (!struct_method_sig ||
			struct_method_sig->has_type_parameters ||
			!mono_method_can_access_method (method, struct_method)) {
			return NULL;
			}
	} else {
		mono_error_cleanup (struct_method_error);
		return NULL;
	}

	return struct_method;
}

/*
 * handle_ctor_call:
 *
 *   Handle calls made to ctors from NEWOBJ opcodes.
 */
static void
handle_ctor_call (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodSignature *fsig, int context_used,
				  MonoInst **sp, guint8 *ip, int *inline_costs)
{
	MonoInst *rgctx_arg = NULL, *callvirt_this_arg = NULL, *ins;

	if (cmethod && (ins = mini_emit_inst_for_ctor (cfg, cmethod, fsig, sp))) {
		g_assert (MONO_TYPE_IS_VOID (fsig->ret));
		CHECK_CFG_EXCEPTION;
		return;
	}

	/* MONO_WASM_JIT_INLINE_COLD_CALL: a constructor called in a throw block (the StringBuilder of an exception message)
	 * stays a call. Decided before the gate, which has side effects; counted only where inlining was otherwise possible
	 * (exception constructors are never inlined anyway). */
	gboolean ctor_cold = wj_cold_call_site (cfg, cfg->current_method, cmethod, ip);
	if (ctor_cold && (cfg->opt & MONO_OPT_INLINE) &&
	    !mono_class_is_subclass_of_internal (cmethod->klass, mono_defaults.exception_class, FALSE))
		wj_p3_count (cfg->method == cfg->current_method ? WJC_INLINE_COLD_CALL_ROOT : WJC_INLINE_COLD_CALL);
	if ((cfg->opt & MONO_OPT_INLINE) && !ctor_cold && wj_check_inlining_t2 (cfg, cmethod) &&
			   !mono_class_is_subclass_of_internal (cmethod->klass, mono_defaults.exception_class, FALSE)) {
		int costs;

		costs = inline_method (cfg, cmethod, fsig, sp, ip, cfg->real_offset, FALSE, NULL);
		if (costs) {
			cfg->real_offset += 5;

			*inline_costs += costs - 5;
			return;
		}
	}

	if (mono_class_generic_sharing_enabled (cmethod->klass) && mono_method_is_generic_sharable (cmethod, TRUE)) {
		MonoRgctxAccess access = mini_get_rgctx_access_for_method (cmethod);

		if (access == MONO_RGCTX_ACCESS_MRGCTX) {
			rgctx_arg = emit_get_rgctx_method (cfg, context_used,
												cmethod, MONO_RGCTX_INFO_METHOD_RGCTX);
		} else {
			g_assert (access == MONO_RGCTX_ACCESS_THIS);
		}
	}

	/* Avoid virtual calls to ctors if possible */
	if (!context_used && !rgctx_arg) {
		if (!wj_aggr_inline (cfg, cfg->current_method) && !wj_aggr_inline (cfg, cmethod) &&
		    !wj_inline_call_allowed (cfg, cmethod))
			INLINE_FAILURE ("ctor call");
		// FIXME-VT: Clean this up
		if (cfg->gsharedvt && mini_is_gsharedvt_signature (fsig))
			GSHAREDVT_FAILURE(*ip);
		mini_emit_method_call_full (cfg, cmethod, fsig, FALSE, sp, callvirt_this_arg, NULL, NULL);
	} else if (cfg->gsharedvt && mini_is_gsharedvt_signature (fsig)) {
		MonoInst *addr;

		addr = emit_get_rgctx_gsharedvt_call (cfg, context_used, fsig, cmethod, MONO_RGCTX_INFO_METHOD_GSHAREDVT_OUT_TRAMPOLINE);

		if (cfg->llvm_only) {
			// FIXME: Avoid initializing rgctx_arg
			mini_emit_llvmonly_calli (cfg, fsig, sp, addr);
		} else {
			mini_emit_calli (cfg, fsig, sp, addr, NULL, rgctx_arg);
		}
	} else if (context_used &&
			   ((!mono_method_is_generic_sharable_full (cmethod, TRUE, FALSE, FALSE) ||
				 !mono_class_generic_sharing_enabled (cmethod->klass)) || cfg->gsharedvt)) {
		MonoInst *cmethod_addr;

		/* Generic calls made out of gsharedvt methods cannot be patched, so use an indirect call */

		if (cfg->llvm_only) {
			MonoInst *addr = emit_get_rgctx_method (cfg, context_used, cmethod,
													MONO_RGCTX_INFO_METHOD_FTNDESC);

			/* Need wrappers for this signature to be able to enter interpreter */
			cfg->interp_in_signatures = g_slist_prepend_mempool (cfg->mempool, cfg->interp_in_signatures, fsig);

			mini_emit_llvmonly_calli (cfg, fsig, sp, addr);
		} else {
			cmethod_addr = emit_get_rgctx_method (cfg, context_used,
												  cmethod, MONO_RGCTX_INFO_GENERIC_METHOD_CODE);

			mini_emit_calli (cfg, fsig, sp, cmethod_addr, NULL, rgctx_arg);
		}
	} else {
		if (!wj_inline_call_allowed (cfg, cmethod))
			INLINE_FAILURE ("ctor call");
		ins = mini_emit_method_call_full (cfg, cmethod, fsig, FALSE, sp,
						  callvirt_this_arg, NULL, rgctx_arg);
	}
 exception_exit:
	return;
}

typedef struct {
	MonoMethod *method;
	gboolean inst_tailcall;
} HandleCallData;

/*
 * handle_constrained_call:
 *
 *   Handle constrained calls. Return a MonoInst* representing the call or NULL.
 * May overwrite sp [0] and modify the ref_... parameters.
 */
static MonoInst*
handle_constrained_call (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodSignature *fsig, MonoClass *constrained_class, MonoInst **sp,
						 HandleCallData *cdata, MonoMethod **ref_cmethod, gboolean *ref_virtual, gboolean *ref_emit_widen)
{
	MonoInst *ins, *addr;
	MonoMethod *method = cdata->method;
	gboolean constrained_partial_call = FALSE;
	gboolean constrained_is_generic_param =
		m_class_get_byval_arg (constrained_class)->type == MONO_TYPE_VAR ||
		m_class_get_byval_arg (constrained_class)->type == MONO_TYPE_MVAR;
	MonoType *gshared_constraint = NULL;

	if (constrained_is_generic_param && cfg->gshared) {
		if (!mini_is_gsharedvt_klass (constrained_class)) {
			g_assert (!m_class_is_valuetype (cmethod->klass));
			if (!mini_type_is_reference (m_class_get_byval_arg (constrained_class)))
				constrained_partial_call = TRUE;

			MonoType *t = m_class_get_byval_arg (constrained_class);
			MonoGenericParam *gparam = m_type_data_get_generic_param (t);
			gshared_constraint = gparam->gshared_constraint;
		}
	}

	if (mini_is_gsharedvt_klass (constrained_class)) {
		if ((cmethod->klass != mono_defaults.object_class) && m_class_is_valuetype (constrained_class) && m_class_is_valuetype (cmethod->klass)) {
			/* The 'Own method' case below */
		} else if (m_class_get_image (cmethod->klass) != mono_defaults.corlib && !mono_class_is_interface (cmethod->klass) && !m_class_is_valuetype (cmethod->klass)) {
			/* 'The type parameter is instantiated as a reference type' case below. */
		} else {
			ins = handle_constrained_gsharedvt_call (cfg, cmethod, fsig, sp, constrained_class, ref_emit_widen);
			CHECK_CFG_EXCEPTION;
			g_assert (ins);
			if (cdata->inst_tailcall) // FIXME
				mono_tailcall_print ("missed tailcall constrained_class %s -> %s\n", method->name, cmethod->name);
			return ins;
		}
	}

	if (m_method_is_static (cmethod)) {
		/* Call to an abstract static method, handled normally */
		return NULL;
	} else if (constrained_partial_call) {
		gboolean need_box = TRUE;

		/*
		 * The receiver is a valuetype, but the exact type is not known at compile time. This means the
		 * called method is not known at compile time either. The called method could end up being
		 * one of the methods on the parent classes (object/valuetype/enum), in which case we need
		 * to box the receiver.
		 * A simple solution would be to box always and make a normal virtual call, but that would
		 * be bad performance wise.
		 */
		if (mono_class_is_interface (cmethod->klass) && mono_class_is_ginst (cmethod->klass) &&
		    (cmethod->flags & METHOD_ATTRIBUTE_ABSTRACT)) {
			/*
			 * The parent classes implement no generic interfaces, so the called method will be a vtype method, so no boxing necessary.
			 */
			/* If the method is not abstract, it's a default interface method, and we need to box */
			need_box = FALSE;
		}

		if (gshared_constraint && MONO_TYPE_IS_PRIMITIVE (gshared_constraint) && cmethod->klass == mono_defaults.object_class &&
			!strcmp (cmethod->name, "GetHashCode")) {
			/*
			 * The receiver is constrained to a primitive type or an enum with the same basetype.
			 * Enum.GetHashCode () returns the hash code of the underlying type (see comments in Enum.cs),
			 * so the constrained call can be replaced with a normal call to the basetype GetHashCode ()
			 * method.
			 */
			MonoClass *gshared_constraint_class = mono_class_from_mono_type_internal (gshared_constraint);
			cmethod = get_method_nofail (gshared_constraint_class, cmethod->name, 0, 0);
			g_assert (cmethod);
			*ref_cmethod = cmethod;
			*ref_virtual = FALSE;
			if (cfg->verbose_level)
				printf (" -> %s\n", mono_method_get_full_name (cmethod));
			return NULL;
		}

		if (!(cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL) && (cmethod->klass == mono_defaults.object_class || cmethod->klass == m_class_get_parent (mono_defaults.enum_class) || cmethod->klass == mono_defaults.enum_class)) {
			/* The called method is not virtual, i.e. Object:GetType (), the receiver is a vtype, has to box */
			EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (constrained_class), sp [0]->dreg, 0);
			ins->klass = constrained_class;
			sp [0] = mini_emit_box (cfg, ins, constrained_class, mono_class_check_context_used (constrained_class));
			CHECK_CFG_EXCEPTION;
		} else if (need_box) {
			MonoInst *box_type;
			MonoBasicBlock *is_ref_bb, *end_bb;
			MonoInst *nonbox_call, *nonbox_addr;

			/*
			 * Determine at runtime whenever the called method is defined on object/valuetype/enum, and emit a boxing call
			 * if needed.
			 * FIXME: It is possible to inline the called method in a lot of cases, i.e. for T_INT,
			 * the no-box case goes to a method in Int32, while the box case goes to a method in Enum.
			 */
			nonbox_addr = emit_get_rgctx_virt_method (cfg, mono_class_check_context_used (constrained_class), constrained_class, cmethod, MONO_RGCTX_INFO_VIRT_METHOD_CODE);

			NEW_BBLOCK (cfg, is_ref_bb);
			NEW_BBLOCK (cfg, end_bb);

			box_type = emit_get_rgctx_virt_method (cfg, mono_class_check_context_used (constrained_class), constrained_class, cmethod, MONO_RGCTX_INFO_VIRT_METHOD_BOX_TYPE);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, box_type->dreg, MONO_GSHAREDVT_BOX_TYPE_REF);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBEQ, is_ref_bb);

			/* Non-ref case */
			if (cfg->llvm_only)
				/* nonbox_addr is an ftndesc in this case */
				nonbox_call = mini_emit_llvmonly_calli (cfg, fsig, sp, nonbox_addr);
			else
				nonbox_call = (MonoInst*)mini_emit_calli (cfg, fsig, sp, nonbox_addr, NULL, NULL);

			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

			/* Ref case */
			MONO_START_BB (cfg, is_ref_bb);
			EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (constrained_class), sp [0]->dreg, 0);
			ins->klass = constrained_class;
			sp [0] = mini_emit_box (cfg, ins, constrained_class, mono_class_check_context_used (constrained_class));
			CHECK_CFG_EXCEPTION;
			if (cfg->llvm_only)
				ins = mini_emit_llvmonly_calli (cfg, fsig, sp, nonbox_addr);
			else
				ins = (MonoInst*)mini_emit_calli (cfg, fsig, sp, nonbox_addr, NULL, NULL);

			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

			MONO_START_BB (cfg, end_bb);
			cfg->cbb = end_bb;

			nonbox_call->dreg = ins->dreg;
			if (cdata->inst_tailcall) // FIXME
				mono_tailcall_print ("missed tailcall constrained_partial_need_box %s -> %s\n", method->name, cmethod->name);
			return ins;
		} else {
			g_assert (mono_class_is_interface (cmethod->klass));
			addr = emit_get_rgctx_virt_method (cfg, mono_class_check_context_used (constrained_class), constrained_class, cmethod, MONO_RGCTX_INFO_VIRT_METHOD_CODE);
			if (cfg->llvm_only)
				ins = mini_emit_llvmonly_calli (cfg, fsig, sp, addr);
			else
				ins = (MonoInst*)mini_emit_calli (cfg, fsig, sp, addr, NULL, NULL);
			if (cdata->inst_tailcall) // FIXME
				mono_tailcall_print ("missed tailcall constrained_partial %s -> %s\n", method->name, cmethod->name);
			return ins;
		}
	} else if (!m_class_is_valuetype (constrained_class)) {
		int dreg = alloc_ireg_ref (cfg);

		/*
		 * The type parameter is instantiated as a reference
		 * type.  We have a managed pointer on the stack, so
		 * we need to dereference it here.
		 */
		EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, dreg, sp [0]->dreg, 0);
		ins->type = STACK_OBJ;
		sp [0] = ins;
	} else if (cmethod->klass == mono_defaults.object_class || cmethod->klass == m_class_get_parent (mono_defaults.enum_class) || cmethod->klass == mono_defaults.enum_class) {
		/*
		 * The type parameter is instantiated as a valuetype,
		 * but that type doesn't override the method we're
		 * calling, so we need to box `this'.
		 */
		EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (constrained_class), sp [0]->dreg, 0);
		ins->klass = constrained_class;
		sp [0] = mini_emit_box (cfg, ins, constrained_class, mono_class_check_context_used (constrained_class));
		CHECK_CFG_EXCEPTION;
	} else {
		if (cmethod->klass != constrained_class) {
			/* Enums/default interface methods */
			EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (constrained_class), sp [0]->dreg, 0);
			ins->klass = constrained_class;
			sp [0] = mini_emit_box (cfg, ins, constrained_class, mono_class_check_context_used (constrained_class));
			CHECK_CFG_EXCEPTION;
		}
		*ref_virtual = FALSE;
	}

 exception_exit:
	return NULL;
}

static void
emit_setret (MonoCompile *cfg, MonoInst *val)
{
	MonoType *ret_type = mini_get_underlying_type (mono_method_signature_internal (cfg->method)->ret);
	MonoInst *ins;

	if (mini_type_to_stind (cfg, ret_type) == CEE_STOBJ) {
		MonoInst *ret_addr;

		if (!cfg->vret_addr) {
			EMIT_NEW_VARSTORE (cfg, ins, cfg->ret, ret_type, val);
		} else {
			EMIT_NEW_RETLOADA (cfg, ret_addr);

			MonoClass *ret_class = mono_class_from_mono_type_internal (ret_type);
			if (mini_class_is_simd (cfg, ret_class))
				EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STOREX_MEMBASE, ret_addr->dreg, 0, val->dreg);
			else
				EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STOREV_MEMBASE, ret_addr->dreg, 0, val->dreg);
			ins->klass = ret_class;
		}
	} else {
#ifdef MONO_ARCH_SOFT_FLOAT_FALLBACK
		if (COMPILE_SOFT_FLOAT (cfg) && !m_type_is_byref (ret_type) && ret_type->type == MONO_TYPE_R4) {
			MonoInst *conv;

			MonoInst *iargs [ ] = { val };
			conv = mono_emit_jit_icall (cfg, mono_fload_r4_arg, iargs);
			mono_arch_emit_setret (cfg, cfg->method, conv);
		} else {
			mono_arch_emit_setret (cfg, cfg->method, val);
		}
#else
		mono_arch_emit_setret (cfg, cfg->method, val);
#endif
	}
}

/*
 * Emit a call to enter the interpreter for methods with filter clauses.
 */
static void
emit_llvmonly_interp_entry (MonoCompile *cfg, MonoMethodHeader *header)
{
	MonoInst *ins;

	MonoInst **iargs;
	MonoMethodSignature *sig = mono_method_signature_internal (cfg->method);

	MonoInst *ftndesc;

	cfg->interp_in_signatures = g_slist_prepend_mempool (cfg->mempool, cfg->interp_in_signatures, sig);

	/*
	 * Emit a call to the interp entry function. We emit it here instead of the llvm backend since
	 * calling conventions etc. are easier to handle here. The LLVM backend will only emit the
	 * entry/exit bblocks.
	 */
	g_assert (cfg->cbb == cfg->bb_init);

	if (cfg->gsharedvt && mini_is_gsharedvt_variable_signature (sig)) {
		/*
		 * Would have to generate a gsharedvt out wrapper which calls the interp entry wrapper, but
		 * the gsharedvt out wrapper might not exist if the caller is also a gsharedvt method since
		 * the concrete signature of the call might not exist in the program.
		 * So transition directly to the interpreter without the wrappers.
		 */
		MonoInst *args_ins;
		MONO_INST_NEW (cfg, ins, OP_LOCALLOC_IMM);
		ins->dreg = alloc_preg (cfg);
		ins->inst_imm = sig->param_count * sizeof (target_mgreg_t);
		MONO_ADD_INS (cfg->cbb, ins);
		args_ins = ins;

		for (unsigned int i = 0; i < sig->hasthis + sig->param_count; ++i) {
			MonoInst *arg_addr_ins;
			EMIT_NEW_VARLOADA ((cfg), arg_addr_ins, cfg->args [i], cfg->arg_types [i]);
			EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, args_ins->dreg, i * sizeof (target_mgreg_t), arg_addr_ins->dreg);
		}

		MonoInst *ret_var = NULL;
		MonoInst *ret_arg_ins;
		if (!MONO_TYPE_IS_VOID (sig->ret)) {
			ret_var = mono_compile_create_var (cfg, sig->ret, OP_LOCAL);
			EMIT_NEW_VARLOADA (cfg, ret_arg_ins, ret_var, sig->ret);
		} else {
			EMIT_NEW_PCONST (cfg, ret_arg_ins, NULL);
		}

		iargs = g_newa (MonoInst*, 3);
		iargs [0] = emit_get_rgctx_method (cfg, -1, cfg->method, MONO_RGCTX_INFO_INTERP_METHOD);
		iargs [1] = ret_arg_ins;
		iargs [2] = args_ins;
		mono_emit_jit_icall_id (cfg, MONO_JIT_ICALL_mini_llvmonly_interp_entry_gsharedvt, iargs);

		if (!MONO_TYPE_IS_VOID (sig->ret))
			EMIT_NEW_VARLOAD (cfg, ins, ret_var, sig->ret);
		else
			ins = NULL;
	} else {
		/* Obtain the interp entry function */
		ftndesc = emit_get_rgctx_method (cfg, -1, cfg->method, MONO_RGCTX_INFO_LLVMONLY_INTERP_ENTRY);

		/* Call it */
		iargs = g_newa (MonoInst*, sig->param_count + 1);
		for (unsigned int i = 0; i < sig->param_count + sig->hasthis; ++i)
			EMIT_NEW_ARGLOAD (cfg, iargs [i], i);

		ins = mini_emit_llvmonly_calli (cfg, sig, iargs, ftndesc);
	}

	/* Do a normal return */
	if (cfg->ret) {
		emit_setret (cfg, ins);
		/*
		 * Since only bb_entry/bb_exit is emitted if interp_entry_only is set,
		 * its possible that the return value becomes an OP_PHI node whose inputs
		 * are not emitted. Make it volatile to prevent that.
		 */
		cfg->ret->flags |= MONO_INST_VOLATILE;
	}
	MONO_INST_NEW (cfg, ins, OP_BR);
	ins->inst_target_bb = cfg->bb_exit;
	MONO_ADD_INS (cfg->cbb, ins);
	link_bblock (cfg, cfg->cbb, cfg->bb_exit);
}

static void
method_make_alwaysthrow_typeloadfailure (MonoCompile* cfg, MonoClass* klass)
{
	// Get rid of all out-BBs from the entry BB. (all but init BB)
	for (gint16 i = cfg->bb_entry->out_count - 1; i >= 0; i--) {
		if (cfg->bb_entry->out_bb [i] != cfg->bb_init) {
			mono_unlink_bblock (cfg, cfg->bb_entry, cfg->bb_entry->out_bb [i]);
			mono_remove_bblock (cfg, cfg->bb_entry->out_bb [i]);
		}
	}

	// Discard all out-BBs from the init BB.
	for (gint16 i = cfg->bb_init->out_count - 1; i >= 0; i--) {
		if (cfg->bb_init->out_bb [i] != cfg->bb_exit) {
			mono_unlink_bblock (cfg, cfg->bb_init, cfg->bb_init->out_bb [i]);
			mono_remove_bblock (cfg, cfg->bb_init->out_bb [i]);
		}
	}

	// Maintain linked list consistency. This BB should have been added as the last,
	// ignoring the ones that held actual method code.
	cfg->cbb = cfg->bb_init;

	// Create a new BB that only throws, link it after the entry.
	MonoBasicBlock* bb;
	NEW_BBLOCK (cfg, bb);
	bb->cil_code = NULL;
	bb->cil_length = 0;
	cfg->cbb->next_bb = bb;
	cfg->cbb = bb;

	emit_type_load_failure (cfg, klass);
	MonoInst* ins;
	MONO_INST_NEW (cfg, ins, OP_NOT_REACHED);
	MONO_ADD_INS (cfg->cbb, ins);

	ADD_BBLOCK (cfg, bb);
	mono_link_bblock (cfg, cfg->bb_init, bb);
	mono_link_bblock (cfg, bb, cfg->bb_exit);

	cfg->disable_inline = TRUE;

	for (guint i = 0; i < cfg->header->num_clauses; i++)
		cfg->clause_is_dead [i] = TRUE;
}

typedef union _MonoOpcodeParameter {
	gint32 i32;
	gint64 i64;
	float f;
	double d;
	guchar *branch_target;
} MonoOpcodeParameter;

typedef struct _MonoOpcodeInfo {
	guint constant : 4; // private
	gint  pops     : 3; // public -1 means variable
	gint  pushes   : 3; // public -1 means variable
} MonoOpcodeInfo;

static const MonoOpcodeInfo*
mono_opcode_decode (guchar *ip, guint op_size, MonoOpcodeEnum il_op, MonoOpcodeParameter *parameter)
{
#define Push0 (0)
#define Pop0 (0)
#define Push1 (1)
#define Pop1 (1)
#define PushI (1)
#define PopI (1)
#define PushI8 (1)
#define PopI8 (1)
#define PushRef (1)
#define PopRef (1)
#define PushR4 (1)
#define PopR4 (1)
#define PushR8 (1)
#define PopR8 (1)
#define VarPush (-1)
#define VarPop (-1)

	static const MonoOpcodeInfo mono_opcode_info [ ] = {
#define OPDEF(name, str, pops, pushes, param, param_constant, a, b, c, flow) {param_constant + 1, pops, pushes },
#include "mono/cil/opcode.def"
#undef OPDEF
	};

#undef Push0
#undef Pop0
#undef Push1
#undef Pop1
#undef PushI
#undef PopI
#undef PushI8
#undef PopI8
#undef PushRef
#undef PopRef
#undef PushR4
#undef PopR4
#undef PushR8
#undef PopR8
#undef VarPush
#undef VarPop

	gint32 delta;
	guchar *next_ip = ip + op_size;

	const MonoOpcodeInfo *info = &mono_opcode_info [il_op];

	switch (mono_opcodes [il_op].argument) {
	case MonoInlineNone:
		parameter->i32 = (int)info->constant - 1;
		break;
	case MonoInlineString:
	case MonoInlineType:
	case MonoInlineField:
	case MonoInlineMethod:
	case MonoInlineTok:
	case MonoInlineSig:
	case MonoShortInlineR:
	case MonoInlineI:
		parameter->i32 = read32 (next_ip - 4);
		// FIXME check token type?
		break;
	case MonoShortInlineI:
		parameter->i32 = (signed char)next_ip [-1];
		break;
	case MonoInlineVar:
		parameter->i32 = read16 (next_ip - 2);
		break;
	case MonoShortInlineVar:
		parameter->i32 = next_ip [-1];
		break;
	case MonoInlineR:
	case MonoInlineI8:
		parameter->i64 = read64 (next_ip - 8);
		break;
	case MonoShortInlineBrTarget:
		delta = (signed char)next_ip [-1];
		goto branch_target;
	case MonoInlineBrTarget:
		delta = (gint32)read32 (next_ip - 4);
branch_target:
		parameter->branch_target = delta + next_ip;
		break;
	case MonoInlineSwitch: // complicated
		break;
	default:
		g_error ("%s %d %d\n", __func__, il_op, mono_opcodes [il_op].argument);
	}
	return info;
}

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_OSR (mini-wasm.c has the design). An OSR body's entry: after the init block's own setup, take the
 * transfer state (mono_wasm_jit_osr_take: the buffer the leaving frame filled, read before anything in this activation can
 * run managed code), load every IL local from it at mono_wasm_jit_osr_layout's offsets, and branch to the loop header
 * instead of falling into IL offset 0. The arguments arrive as the ordinary parameters. FALSE: no such header. */
static gboolean
wj_osr_emit_entry (MonoCompile *cfg, MonoMethodHeader *header, MonoBasicBlock *init_bb)
{
	extern int mono_wasm_jit_osr_layout (MonoMethodHeader *header, guint32 *offs);
	int il = cfg->wasm_osr_entry - 1, i;
	MonoBasicBlock *hb, *first;
	MonoInst *state, *ins, *store;
	guint32 *offs;
	if (il < 0 || (guint32) il >= header->code_size || !init_bb)
		return FALSE;
	hb = cfg->cil_offset_to_bb [il];
	if (!hb || hb->in_scount != 0)
		return FALSE;
	offs = (guint32 *) mono_mempool_alloc0 (cfg->mempool, sizeof (guint32) * MAX (1, header->num_locals));
	mono_wasm_jit_osr_layout (header, offs);
	cfg->cbb = init_bb;
	state = mono_emit_jit_icall (cfg, mono_wasm_jit_osr_take, NULL);
	for (i = 0; i < header->num_locals; ++i) {
		EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, header->locals [i], state->dreg, offs [i]);
		EMIT_NEW_LOCSTORE (cfg, store, i, ins);
	}
	first = cfg->cil_offset_to_bb [0];
	if (hb != first) {
		if (first)
			mono_unlink_bblock (cfg, init_bb, first);
		MONO_INST_NEW (cfg, ins, OP_BR);
		ins->inst_target_bb = hb;
		MONO_ADD_INS (init_bb, ins);
		link_bblock (cfg, init_bb, hb);
	}
	return TRUE;
}

/* MONO_WASM_JIT_OSR & 2: a tier-1 body's transfer point at the start of a loop header (an empty IL stack, outside every
 * clause). Every pass counts down ENTRY's word, shared by all activations; at 0 the out-of-line arm asks
 * mono_wasm_jit_osr_prepare for the OSR body's f-slot (0: not now; it re-arms the word) and jumps to the method's one
 * transfer block (*XFER, made by the first point): spill each IL local into the transfer state (mono_wasm_jit_osr_buf) at
 * OFFS, call the OSR body with this activation's argument values, return its result. All of it is IR, so SSA and copy
 * propagation see the spill's uses of the locals. */
static void
wj_osr_emit_point (MonoCompile *cfg, MonoMethodHeader *header, MonoMethodSignature *sig, gpointer entry,
                   const guint32 *offs, MonoBasicBlock *end_bblock, MonoBasicBlock **xfer, MonoInst **slot_var)
{
	extern gint32 *mono_wasm_jit_osr_budget_addr (gpointer entry);
	MonoBasicBlock *cold, *cold2, *cont, *xb;
	MonoInst *addr, *ins, *eins, *slot, *buf, *call, *store, *sv, **args;
	int w1, w2, i, nargs;
	gboolean first = *xfer == NULL;
	NEW_BBLOCK (cfg, cold);
	NEW_BBLOCK (cfg, cold2);
	NEW_BBLOCK (cfg, cont);
	cold->out_of_line = TRUE; cold->wasm_cold = TRUE;
	cold2->out_of_line = TRUE; cold2->wasm_cold = TRUE;
	if (first) {
		NEW_BBLOCK (cfg, *xfer);
		(*xfer)->out_of_line = TRUE; (*xfer)->wasm_cold = TRUE;
		*slot_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
	}
	xb = *xfer;
	EMIT_NEW_PCONST (cfg, addr, WJ_NAMED (cfg, mono_wasm_jit_osr_budget_addr (entry), WJ_SYM_OSR, entry));
	w1 = alloc_ireg (cfg);
	w2 = alloc_ireg (cfg);
	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, w1, addr->dreg, 0);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ISUB_IMM, w2, w1, 1);
	MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI4_MEMBASE_REG, addr->dreg, 0, w2);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, w2, 0);
	MONO_EMIT_NEW_BRANCH_BLOCK2 (cfg, OP_IBEQ, cold, cont);
	MONO_START_BB (cfg, cold);
	EMIT_NEW_PCONST (cfg, eins, WJ_NAMED (cfg, entry, WJ_SYM_OSR, entry));
	slot = mono_emit_jit_icall (cfg, mono_wasm_jit_osr_prepare, &eins);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, slot->dreg, 0);
	MONO_EMIT_NEW_BRANCH_BLOCK2 (cfg, OP_PBEQ, cont, cold2);
	MONO_START_BB (cfg, cold2);
	EMIT_NEW_TEMPSTORE (cfg, store, (*slot_var)->inst_c0, slot);
	MONO_INST_NEW (cfg, ins, OP_BR);
	ins->inst_target_bb = xb;
	MONO_ADD_INS (cfg->cbb, ins);
	link_bblock (cfg, cfg->cbb, xb);
	if (first) {
		MONO_START_BB (cfg, xb);
		buf = mono_emit_jit_icall (cfg, mono_wasm_jit_osr_buf, NULL);
		for (i = 0; i < header->num_locals; ++i) {
			EMIT_NEW_LOCLOAD (cfg, ins, i);
			EMIT_NEW_STORE_MEMBASE_TYPE (cfg, store, header->locals [i], buf->dreg, offs [i], ins->dreg);
		}
		nargs = sig->param_count + (sig->hasthis ? 1 : 0);
		args = (MonoInst **) mono_mempool_alloc0 (cfg->mempool, sizeof (MonoInst *) * MAX (1, nargs));
		for (i = 0; i < nargs; ++i)
			EMIT_NEW_ARGLOAD (cfg, args [i], i);
		EMIT_NEW_TEMPLOAD (cfg, sv, (*slot_var)->inst_c0);
		call = mini_emit_calli (cfg, sig, args, sv, NULL, NULL);
		((MonoCallInst *) call)->wasm_osr_call = 1;
		if (cfg->lmf_var && (!cfg->llvm_only || cfg->deopt))
			emit_pop_lmf (cfg);
		if (!MONO_TYPE_IS_VOID (sig->ret))
			emit_setret (cfg, mono_emit_widen_call_res (cfg, call, sig));
		MONO_INST_NEW (cfg, ins, OP_BR);
		ins->inst_target_bb = end_bblock;
		MONO_ADD_INS (cfg->cbb, ins);
		link_bblock (cfg, cfg->cbb, end_bblock);
	}
	MONO_START_BB (cfg, cont);
	mono_wasm_jit_count (WJC_OSR_T1_POINTS);
}
#endif

/*
 * mono_method_to_ir:
 *
 * Translate the .net IL into linear IR.
 *
 * @start_bblock: if not NULL, the starting basic block, used during inlining.
 * @end_bblock: if not NULL, the ending basic block, used during inlining.
 * @return_var: if not NULL, the place where the return value is stored, used during inlining.
 * @inline_args: if not NULL, contains the arguments to the inline call
 * @inline_offset: if not zero, the real offset from the inline call, or zero otherwise.
 * @is_virtual_call: whether this method is being called as a result of a call to callvirt
 *
 * This method is used to turn ECMA IL into Mono's internal Linear IR
 * reprensetation.  It is used both for entire methods, as well as
 * inlining existing methods.  In the former case, the @start_bblock,
 * @end_bblock, @return_var, @inline_args are all set to NULL, and the
 * inline_offset is set to zero.
 *
 * Returns: the inline cost, or -1 if there was an error processing this method.
 */
int
mono_method_to_ir (MonoCompile *cfg, MonoMethod *method, MonoBasicBlock *start_bblock, MonoBasicBlock *end_bblock,
		   MonoInst *return_var, MonoInst **inline_args,
		   guint inline_offset, gboolean is_virtual_call)
{
	ERROR_DECL (error);
	// Buffer to hold parameters to mono_new_array, instead of varargs.
	MonoInst *array_new_localalloc_ins = NULL;
	MonoInst *ins, **sp, **stack_start;
	MonoBasicBlock *tblock = NULL;
	MonoBasicBlock *init_localsbb = NULL, *init_localsbb2 = NULL;
	MonoSimpleBasicBlock *bb = NULL, *original_bb = NULL;
	/*
	 * For each finally clause, the bblocks containing its ENDFINALLY instructions and the
	 * targets of the LEAVE instructions which invoke it. Only used by the LLVM backend.
	 */
	GSList **llvm_clause_endfinally_bbs = NULL;
	GSList **llvm_clause_leave_target_bbs = NULL;
	MonoMethod *method_definition;
	MonoInst **arg_array;
	MonoMethodHeader *header;
	MonoImage *image;
	guint32 token, ins_flag;
	MonoClass *klass;
	MonoClass *constrained_class = NULL;
	gboolean save_last_error = FALSE;
	guchar *ip, *end, *target, *err_pos;
	MonoMethodSignature *sig;
	MonoGenericContext *generic_context = NULL;
	MonoGenericContainer *generic_container = NULL;
	MonoType **param_types;
	int n, start_new_bblock;
	int num_calls = 0, inline_costs = 0;
	/* E1 (MONO_WASM_JIT_EH_INLINE bit 32): costs an EH instance accrues inside its catch/fault handlers */
	int wj_cold_costs = 0, wj_cold_prev_costs = 0;
	gboolean wj_cold_prev = FALSE, wj_cold_on = FALSE;
	guint num_args;
	GSList *class_inits = NULL;
	gboolean dont_verify, dont_verify_stloc, readonly = FALSE;
	int context_used;
	gboolean init_locals, seq_points, skip_dead_blocks;
	gboolean sym_seq_points = FALSE;
#ifdef HOST_BROWSER
	guint8 *osr_hdr = NULL;     /* MONO_WASM_JIT_OSR & 2: the root's eligible loop headers, by IL offset (a tier-1 compile) */
	guint32 *osr_offs = NULL;   /* ... and its transfer-state layout */
	MonoBasicBlock *osr_xfer = NULL;   /* ... the one transfer block its points share */
	MonoInst *osr_slot_var = NULL;
	int osr_npoints = 0;
#endif
	MonoDebugMethodInfo *minfo;
	MonoBitSet *seq_point_locs = NULL;
	MonoBitSet *seq_point_set_locs = NULL;
	const char *ovf_exc = NULL;
	gboolean emitted_funccall_seq_point = FALSE;
	gboolean detached_before_ret = FALSE;
	gboolean ins_has_side_effect;
	MonoMethod* cmethod_override = NULL; // this is ised in call/callvirt handler to override the method to be called (e.g. from box handler)

	if (!cfg->disable_inline)
		cfg->disable_inline = (method->iflags & METHOD_IMPL_ATTRIBUTE_NOOPTIMIZATION) || is_jit_optimizer_disabled (method);
	cfg->current_method = method;

	image = m_class_get_image (method->klass);

	/* serialization and xdomain stuff may need access to private fields and methods */
	dont_verify = FALSE;
 	dont_verify |= method->wrapper_type == MONO_WRAPPER_MANAGED_TO_NATIVE; /* bug #77896 */

	/* still some type unsafety issues in marshal wrappers... (unknown is PtrToStructure) */
	dont_verify_stloc = method->wrapper_type == MONO_WRAPPER_MANAGED_TO_NATIVE;
	dont_verify_stloc |= method->wrapper_type == MONO_WRAPPER_OTHER;
	dont_verify_stloc |= method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED;
	dont_verify_stloc |= method->wrapper_type == MONO_WRAPPER_STELEMREF;

	header = mono_method_get_header_checked (method, cfg->error);
	if (!header) {
		mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
		goto exception_exit;
	} else {
		cfg->headers_to_free = g_slist_prepend_mempool (cfg->mempool, cfg->headers_to_free, header);
	}
	/* MONO_WASM_JIT_EH_DROP: the root's IL is cfg->header's clause-free copy (mini.c) */
	if (G_UNLIKELY (cfg->wasm_eh_dropped) && !inline_args) {
		if (method != cfg->method || header->code_size != cfg->header->code_size) {
			mono_cfg_set_exception_invalid_program (cfg, g_strdup ("MONO_WASM_JIT_EH_DROP: the root is not the method whose header was copied"));
			goto exception_exit;
		}
		header = cfg->header;
	}

	generic_container = mono_method_get_generic_container (method);
	sig = mono_method_signature_internal (method);
	num_args = sig->hasthis + sig->param_count;
	ip = (guchar*)header->code;
	cfg->cil_start = ip;
	end = ip + header->code_size;
	cfg->stat_cil_code_size += header->code_size;
#ifdef HOST_BROWSER
	{
		extern int mono_wasm_jit_osr;
		extern gboolean mono_wasm_jit_osr_scan (MonoMethod *method, MonoMethodHeader *header, guint8 *headers, gboolean in_try, const char **why);
		extern int mono_wasm_jit_osr_layout (MonoMethodHeader *header, guint32 *offs);
		const char *osr_why = NULL;
		/* a vtype result is not lowered by OP_CALL_REG (mini-wasm-emitter.inc), and the transfer call is one */
		if (cfg->method == method && COMPILE_WASM (cfg) && (mono_wasm_jit_osr & 2) && cfg->wasm_jit_tier < 2 && !cfg->wasm_osr_entry &&
		    cfg->wasm_jit_caller_imethod && header->code_size > 0 && header->code_size < (1 << 20) &&
		    !MONO_TYPE_ISSTRUCT (mini_get_underlying_type (sig->ret))) {
			osr_hdr = (guint8 *) mono_mempool_alloc0 (cfg->mempool, header->code_size);
			if (!mono_wasm_jit_osr_scan (method, header, osr_hdr, FALSE, &osr_why)) {
				osr_hdr = NULL;
			} else {
				osr_offs = (guint32 *) mono_mempool_alloc0 (cfg->mempool, sizeof (guint32) * MAX (1, header->num_locals));
				mono_wasm_jit_osr_layout (header, osr_offs);
			}
		}
	}
#endif

	seq_points = cfg->gen_seq_points && cfg->method == method;

	if (method->wrapper_type == MONO_WRAPPER_NATIVE_TO_MANAGED) {
		/* We could hit a seq point before attaching to the JIT (#8338) */
		seq_points = FALSE;
	}

	if (method->wrapper_type == MONO_WRAPPER_OTHER)	{
		WrapperInfo *info = mono_marshal_get_wrapper_info (method);
		if (info->subtype == WRAPPER_SUBTYPE_INTERP_IN) {
			/* We could hit a seq point before attaching to the JIT (#8338) */
			seq_points = FALSE;
		}
	}

	if (cfg->prof_coverage) {
		if (cfg->compile_aot)
			g_error ("Coverage profiling is not supported with AOT.");

		INLINE_FAILURE ("coverage profiling");

		cfg->coverage_info = mono_profiler_coverage_alloc (cfg->method, header->code_size);
	}

	if ((cfg->gen_sdb_seq_points && cfg->method == method) || cfg->prof_coverage) {
		minfo = mono_debug_lookup_method (method);
		if (minfo) {
			MonoSymSeqPoint *sps;
			int n_il_offsets;

			mono_debug_get_seq_points (minfo, NULL, NULL, NULL, &sps, &n_il_offsets);
			seq_point_locs = mono_bitset_mem_new (mono_mempool_alloc0 (cfg->mempool, mono_bitset_alloc_size (header->code_size, 0)), header->code_size, 0);
			seq_point_set_locs = mono_bitset_mem_new (mono_mempool_alloc0 (cfg->mempool, mono_bitset_alloc_size (header->code_size, 0)), header->code_size, 0);
			sym_seq_points = TRUE;
			for (int i = 0; i < n_il_offsets; ++i) {
				if (GINT_TO_UINT32(sps [i].il_offset) < header->code_size)
					mono_bitset_set_fast (seq_point_locs, sps [i].il_offset);
			}
			g_free (sps);

			MonoDebugMethodAsyncInfo* asyncMethod = mono_debug_lookup_method_async_debug_info (method);
			if (asyncMethod) {
				for (int i = 0; asyncMethod != NULL && i < asyncMethod->num_awaits; i++)
				{
					mono_bitset_set_fast (seq_point_locs, asyncMethod->resume_offsets[i]);
					mono_bitset_set_fast (seq_point_locs, asyncMethod->yield_offsets[i]);
				}
				mono_debug_free_method_async_debug_info (asyncMethod);
			}
		} else if (!method->wrapper_type && !method->dynamic && mono_debug_image_has_debug_info (m_class_get_image (method->klass))) {
			/* Methods without line number info like auto-generated property accessors */
			seq_point_locs = mono_bitset_mem_new (mono_mempool_alloc0 (cfg->mempool, mono_bitset_alloc_size (header->code_size, 0)), header->code_size, 0);
			seq_point_set_locs = mono_bitset_mem_new (mono_mempool_alloc0 (cfg->mempool, mono_bitset_alloc_size (header->code_size, 0)), header->code_size, 0);
			sym_seq_points = TRUE;
		}
	}

	/*
	 * Methods without init_locals set could cause asserts in various passes
	 * (#497220). To work around this, we emit dummy initialization opcodes
	 * (OP_DUMMY_ICONST etc.) which generate no code. These are only supported
	 * on some platforms.
	 */
	if (cfg->opt & MONO_OPT_UNSAFE)
		init_locals = header->init_locals;
	else
		init_locals = TRUE;

	method_definition = method;
	while (method_definition->is_inflated) {
		MonoMethodInflated *imethod = (MonoMethodInflated *) method_definition;
		method_definition = imethod->declaring;
	}

	if (sig->is_inflated)
		generic_context = mono_method_get_context (method);
	else if (generic_container)
		generic_context = &generic_container->context;
	cfg->generic_context = generic_context;

	if (!cfg->gshared) {
		gboolean check_type_parameter = TRUE;
		if (method->wrapper_type == MONO_WRAPPER_OTHER) {
			WrapperInfo *info = mono_marshal_get_wrapper_info (method);
			g_assert (info);
			if (info->subtype == WRAPPER_SUBTYPE_UNSAFE_ACCESSOR)
				check_type_parameter = FALSE;
		}

		if (check_type_parameter)
			g_assert (!sig->has_type_parameters);
	}

	if (sig->generic_param_count && method->wrapper_type == MONO_WRAPPER_NONE) {
		g_assert (method->is_inflated);
		g_assert (mono_method_get_context (method)->method_inst);
	}
	if (method->is_inflated && mono_method_get_context (method)->method_inst)
		g_assert (sig->generic_param_count);

	if (cfg->method == method) {
		cfg->real_offset = 0;
		/* E1: the root's IL offsets are EH positions; instances are laid out past its code */
		cfg->wasm_eh_cur_header = header;
		cfg->wasm_eh_base = 0;
		cfg->wasm_eh_pos = 0;
		cfg->wasm_eh_first = 0;
		cfg->wasm_eh_cur = 0;
		cfg->wasm_eh_root_size = (gint32) header->code_size;
		cfg->wasm_eh_root_nclauses = (gint32) header->num_clauses;
		cfg->wasm_eh_next_base = (gint32) header->code_size;
	} else {
		cfg->real_offset = inline_offset;
		cfg->wasm_eh_cur_header = header;
		if (cfg->wasm_eh_want) {
			/* E1: inline_method admitted this callee's clauses (it read them on its own fetch of the header; these
			 * are the ones being imported) */
			cfg->wasm_eh_want = FALSE;
			if (header->num_clauses && !wj_eh_inst_begin (cfg, method, header)) {
				/* not INLINE_FAILURE: it does nothing for a wrapper, and this import must not go on without its clauses */
				inline_failure (cfg, "EH inline shape");
				goto exception_exit;
			}
#ifdef HOST_BROWSER
			{ extern int mono_wasm_jit_eh_inline;
			  wj_cold_on = cfg->wasm_eh_base > 0 && (mono_wasm_jit_eh_inline & 32); }
#endif
		}
	}

	cfg->cil_offset_to_bb = (MonoBasicBlock **)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoBasicBlock*) * header->code_size);
	cfg->cil_offset_to_bb_len = header->code_size;

	if (cfg->verbose_level > 2) {
		printf ("method to IR %s\n", mono_method_full_name (method, TRUE));
		/* The clause table, so a verbose listing's IL can be split into try bodies and handlers. Field reads only:
		 * catch_class was resolved with the header. */
		printf ("[il clauses] code_size %u, %u clauses\n", header->code_size, header->num_clauses);
		for (guint ci = 0; ci < header->num_clauses; ++ci) {
			MonoExceptionClause *c = &header->clauses [ci];
			MonoClass *cc = c->flags == MONO_EXCEPTION_CLAUSE_NONE ? c->data.catch_class : NULL;
			printf ("[il clause] %u %s try IL_%04x-IL_%04x handler IL_%04x-IL_%04x %s%s%s\n", ci,
				c->flags == MONO_EXCEPTION_CLAUSE_NONE ? "catch" : c->flags == MONO_EXCEPTION_CLAUSE_FINALLY ? "finally"
				: c->flags == MONO_EXCEPTION_CLAUSE_FAULT ? "fault" : c->flags == MONO_EXCEPTION_CLAUSE_FILTER ? "filter" : "?",
				c->try_offset, c->try_offset + c->try_len, c->handler_offset, c->handler_offset + c->handler_len,
				cc ? m_class_get_name_space (cc) : "", cc && *m_class_get_name_space (cc) ? "." : "", cc ? m_class_get_name (cc) : "-");
		}
	}

	param_types = (MonoType **)mono_mempool_alloc (cfg->mempool, sizeof (MonoType*) * num_args);
	if (sig->hasthis)
		param_types [0] = m_class_is_valuetype (method->klass) ? m_class_get_this_arg (method->klass) : m_class_get_byval_arg (method->klass);
	for (n = 0; n < sig->param_count; ++n)
		param_types [n + sig->hasthis] = sig->params [n];
	cfg->arg_types = param_types;

	cfg->dont_inline = g_list_prepend (cfg->dont_inline, method);
#ifdef HOST_BROWSER
	if (cfg->method == method) {
		wj_recv_root_args (cfg, method, sig, header);   /* MONO_WASM_JIT_RECV_CLASS; an inlinee's come from inline_method */
		wj_stable_root_args (cfg, method, sig, header);   /* MONO_WASM_JIT_CHA_CENSUS & 2; likewise */
	}
#endif
	if (cfg->method == method) {
		/* ENTRY BLOCK */
		NEW_BBLOCK (cfg, start_bblock);
		cfg->bb_entry = start_bblock;
		start_bblock->cil_code = NULL;
		start_bblock->cil_length = 0;

		/* EXIT BLOCK */
		NEW_BBLOCK (cfg, end_bblock);
		cfg->bb_exit = end_bblock;
		end_bblock->cil_code = NULL;
		end_bblock->cil_length = 0;
		end_bblock->flags |= BB_INDIRECT_JUMP_TARGET;
		g_assert (cfg->num_bblocks == 2);

		arg_array = cfg->args;

		if (header->num_clauses) {
			cfg->spvars = g_hash_table_new (NULL, NULL);
			cfg->exvars = g_hash_table_new (NULL, NULL);

			if (COMPILE_LLVM (cfg)) {
				llvm_clause_endfinally_bbs = mono_mempool_alloc0 (cfg->mempool, sizeof (GSList*) * header->num_clauses);
				llvm_clause_leave_target_bbs = mono_mempool_alloc0 (cfg->mempool, sizeof (GSList*) * header->num_clauses);
			}
		}
		cfg->clause_is_dead = mono_mempool_alloc0 (cfg->mempool, sizeof (gboolean) * header->num_clauses);

		/* handle exception clauses */
		for (unsigned int i = 0; i < header->num_clauses; ++i) {
			MonoBasicBlock *try_bb;
			MonoExceptionClause *clause = &header->clauses [i];
			GET_BBLOCK (cfg, try_bb, ip + clause->try_offset);

			try_bb->real_offset = clause->try_offset;
			try_bb->try_start = TRUE;
			GET_BBLOCK (cfg, tblock, ip + clause->handler_offset);
			tblock->real_offset = clause->handler_offset;
			tblock->flags |= BB_EXCEPTION_HANDLER;

			if (clause->flags == MONO_EXCEPTION_CLAUSE_FINALLY)
				mono_create_exvar_for_offset (cfg, clause->handler_offset);
			/*
			 * Linking the try block with the EH block hinders inlining as we won't be able to
			 * merge the bblocks from inlining and produce an artificial hole for no good reason.
			 */
			if (COMPILE_LLVM (cfg))
				link_bblock (cfg, try_bb, tblock);

			if (*(ip + clause->handler_offset) == CEE_POP)
				tblock->flags |= BB_EXCEPTION_DEAD_OBJ;

			if (clause->flags == MONO_EXCEPTION_CLAUSE_FINALLY ||
			    clause->flags == MONO_EXCEPTION_CLAUSE_FILTER ||
			    clause->flags == MONO_EXCEPTION_CLAUSE_FAULT) {
				MONO_INST_NEW (cfg, ins, OP_START_HANDLER);
				MONO_ADD_INS (tblock, ins);

				if (seq_points && clause->flags != MONO_EXCEPTION_CLAUSE_FINALLY && clause->flags != MONO_EXCEPTION_CLAUSE_FILTER) {
					/* finally clauses already have a seq point */
					/* seq points for filter clauses are emitted below */
					NEW_SEQ_POINT (cfg, ins, clause->handler_offset, TRUE);
					MONO_ADD_INS (tblock, ins);
				}

				/* todo: is a fault block unsafe to optimize? */
				if (clause->flags == MONO_EXCEPTION_CLAUSE_FAULT)
					tblock->flags |= BB_EXCEPTION_UNSAFE;
			}

			/*printf ("clause try IL_%04x to IL_%04x handler %d at IL_%04x to IL_%04x\n", clause->try_offset, clause->try_offset + clause->try_len, clause->flags, clause->handler_offset, clause->handler_offset + clause->handler_len);
			  while (p < end) {
			  printf ("%s", mono_disasm_code_one (NULL, method, p, &p));
			  }*/
			/* catch and filter blocks get the exception object on the stack */
			if (clause->flags == MONO_EXCEPTION_CLAUSE_NONE ||
			    clause->flags == MONO_EXCEPTION_CLAUSE_FILTER) {

				/* mostly like handle_stack_args (), but just sets the input args */
				/* printf ("handling clause at IL_%04x\n", clause->handler_offset); */
				tblock->in_scount = 1;
				tblock->in_stack = (MonoInst **)mono_mempool_alloc (cfg->mempool, sizeof (MonoInst*));
				tblock->in_stack [0] = mono_create_exvar_for_offset (cfg, clause->handler_offset);

				cfg->cbb = tblock;

#ifdef MONO_CONTEXT_SET_LLVM_EXC_REG
				/* The EH code passes in the exception in a register to both JITted and LLVM compiled code */
				if (!cfg->compile_llvm) {
					MONO_INST_NEW (cfg, ins, OP_GET_EX_OBJ);
					ins->dreg = tblock->in_stack [0]->dreg;
					MONO_ADD_INS (tblock, ins);
				}
#else
				MonoInst *dummy_use;

				/*
				 * Add a dummy use for the exvar so its liveness info will be
				 * correct.
				 */
				EMIT_NEW_DUMMY_USE (cfg, dummy_use, tblock->in_stack [0]);
#endif

				if (seq_points && clause->flags == MONO_EXCEPTION_CLAUSE_FILTER) {
					NEW_SEQ_POINT (cfg, ins, clause->handler_offset, TRUE);
					MONO_ADD_INS (tblock, ins);
				}

				if (clause->flags == MONO_EXCEPTION_CLAUSE_FILTER) {
					GET_BBLOCK (cfg, tblock, ip + clause->data.filter_offset);
					tblock->flags |= BB_EXCEPTION_HANDLER;
					tblock->real_offset = clause->data.filter_offset;
					tblock->in_scount = 1;
					tblock->in_stack = (MonoInst **)mono_mempool_alloc (cfg->mempool, sizeof (MonoInst*));
					/* The filter block shares the exvar with the handler block */
					tblock->in_stack [0] = mono_create_exvar_for_offset (cfg, clause->handler_offset);
					MONO_INST_NEW (cfg, ins, OP_START_HANDLER);
					MONO_ADD_INS (tblock, ins);
				}
			}

			if (clause->flags != MONO_EXCEPTION_CLAUSE_FILTER &&
					clause->data.catch_class &&
					cfg->gshared &&
					mono_class_check_context_used (clause->data.catch_class)) {
				/*
				 * In shared generic code with catch
				 * clauses containing type variables
				 * the exception handling code has to
				 * be able to get to the rgctx.
				 * Therefore we have to make sure that
				 * the vtable/mrgctx argument (for
				 * static or generic methods) or the
				 * "this" argument (for non-static
				 * methods) are live.
				 */
				if ((method->flags & METHOD_ATTRIBUTE_STATIC) ||
						mini_method_get_context (method)->method_inst ||
						m_class_is_valuetype (method->klass)) {
					mono_get_vtable_var (cfg);
				} else {
					MonoInst *dummy_use;

					EMIT_NEW_DUMMY_USE (cfg, dummy_use, arg_array [0]);
				}
			}
		}
	} else {
		arg_array = g_newa (MonoInst*, num_args);
		cfg->cbb = start_bblock;
		cfg->args = arg_array;
		mono_save_args (cfg, sig, inline_args);

		/* E1: an EH instance's clauses, set up as the root's are above -- try starts, handler blocks (flagged, or
		 * mono_bb_ordering empties them: nothing branches to a handler), finally exception variables, the catch
		 * object -- with exception variables keyed by EH position, and each handler entry block recorded for the
		 * emitter's clause table */
		if (cfg->wasm_eh_inline && cfg->wasm_eh_base > 0 && cfg->wasm_eh_cur > 0) {
			WjEhInst *k = &cfg->wasm_eh_inst [cfg->wasm_eh_cur];
			for (unsigned int i = 0; i < header->num_clauses; ++i) {
				MonoBasicBlock *try_bb;
				MonoExceptionClause *clause = &header->clauses [i];
				GET_BBLOCK (cfg, try_bb, ip + clause->try_offset);
				try_bb->try_start = TRUE;
				GET_BBLOCK (cfg, tblock, ip + clause->handler_offset);
				tblock->flags |= BB_EXCEPTION_HANDLER;
				k->handler_bb [i] = tblock;
				if (clause->flags == MONO_EXCEPTION_CLAUSE_FINALLY)
					mono_create_exvar_for_offset (cfg, wj_eh_key (cfg, clause->handler_offset));
				if (*(ip + clause->handler_offset) == CEE_POP)
					tblock->flags |= BB_EXCEPTION_DEAD_OBJ;
				if (clause->flags == MONO_EXCEPTION_CLAUSE_FINALLY || clause->flags == MONO_EXCEPTION_CLAUSE_FAULT) {
					MONO_INST_NEW (cfg, ins, OP_START_HANDLER);
					MONO_ADD_INS (tblock, ins);
					if (clause->flags == MONO_EXCEPTION_CLAUSE_FAULT)
						tblock->flags |= BB_EXCEPTION_UNSAFE;
				}
				if (clause->flags == MONO_EXCEPTION_CLAUSE_NONE) {
					tblock->in_scount = 1;
					tblock->in_stack = (MonoInst **)mono_mempool_alloc (cfg->mempool, sizeof (MonoInst*));
					tblock->in_stack [0] = mono_create_exvar_for_offset (cfg, wj_eh_key (cfg, clause->handler_offset));
					cfg->cbb = tblock;
#ifdef MONO_CONTEXT_SET_LLVM_EXC_REG
					if (!cfg->compile_llvm) {
						MONO_INST_NEW (cfg, ins, OP_GET_EX_OBJ);
						ins->dreg = tblock->in_stack [0]->dreg;
						MONO_ADD_INS (tblock, ins);
					}
#else
					{
						MonoInst *dummy_use;
						EMIT_NEW_DUMMY_USE (cfg, dummy_use, tblock->in_stack [0]);
					}
#endif
				}
			}
			cfg->cbb = start_bblock;
		}
	}

	if (cfg->method == method && cfg->self_init && cfg->compile_aot && !COMPILE_LLVM (cfg)) {
		MonoMethod *wrapper;
		MonoInst *args [2];
		int idx;

		/*
		 * Emit code to initialize this method by calling the init wrapper emitted by LLVM.
		 * This is not efficient right now, but its only used for the methods which fail
		 * LLVM compilation.
		 * FIXME: Optimize this
		 */
		g_assert (!cfg->gshared);
		wrapper = mono_marshal_get_aot_init_wrapper (AOT_INIT_METHOD);
		/* Emit this into the entry bb so it comes before the GC safe point which depends on an inited GOT */
		cfg->cbb = cfg->bb_entry;
		idx = mono_aot_get_method_index (cfg->method);
		EMIT_NEW_ICONST (cfg, args [0], idx);
		/* Dummy */
		EMIT_NEW_ICONST (cfg, args [1], 0);
		mono_emit_method_call (cfg, wrapper, args, NULL);
	}

	if (cfg->llvm_only)
		g_assert (cfg->interp);

	if (cfg->llvm_only && cfg->interp && cfg->method == method && !cfg->deopt && !cfg->interp_entry_only) {
		if (header->num_clauses) {
			for (guint i = 0; i < header->num_clauses; ++i) {
				MonoExceptionClause *clause = &header->clauses [i];
				/* Finally clauses are checked after the remove_finally pass */

				if (clause->flags != MONO_EXCEPTION_CLAUSE_FINALLY)
					cfg->interp_entry_only = TRUE;
			}
		}
	}

	/* we use a separate basic block for the initialization code */
	NEW_BBLOCK (cfg, init_localsbb);
	if (cfg->method == method)
		cfg->bb_init = init_localsbb;
	init_localsbb->real_offset = cfg->real_offset;
	start_bblock->next_bb = init_localsbb;
	link_bblock (cfg, start_bblock, init_localsbb);
	init_localsbb2 = init_localsbb;
	cfg->cbb = init_localsbb;

	/*
	 * If the method receives an mrgctx, store all rgctx entries in mrgctx->entries instead of in the
	 * class rgctx.
	 * Disable for gsharedvt for now since the handling of gsharedvt related rgctx entries for
	 * MONO_PATCH_INFO_GSHARED_METHOD_INFO is not implemented yet.
	 */
	if (cfg->gshared && cfg->method == method && cfg->rgctx_access == MONO_RGCTX_ACCESS_MRGCTX) {
		MonoGSharedMethodInfo *info;
		MonoInst *args [2];

		/* Allocate into permanent memory since its the key in MonoJumpInfo */
		info = (MonoGSharedMethodInfo *)mono_mem_manager_alloc0 (cfg->mem_manager, sizeof (MonoGSharedMethodInfo));
		/* Will be copied into permanent memory in mini_method_compile () */
		info->method = cfg->method;
		info->count_entries = 16;
		info->entries = (MonoRuntimeGenericContextInfoTemplate *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoRuntimeGenericContextInfoTemplate) * info->count_entries);
		cfg->gshared_info = info;

		args [0] = mono_get_mrgctx_var (cfg);

		if (COMPILE_LLVM (cfg) || cfg->backend->have_init_mrgctx) {
			if (COMPILE_LLVM (cfg))
				/* OP_INIT_MRGCTX emits it itself */
				EMIT_NEW_PCONST (cfg, args [1], NULL);
			else if (cfg->compile_aot)
				args [1] = mini_emit_runtime_constant (cfg, MONO_PATCH_INFO_GSHARED_METHOD_INFO, info);
			else
				EMIT_NEW_PCONST (cfg, args [1], WJ_NAMED (cfg, info, WJ_SYM_PATCH + MONO_PATCH_INFO_GSHARED_METHOD_INFO, info));
			cfg->init_method_rgctx_ins_arg = args [1];

			MONO_INST_NEW (cfg, ins, OP_INIT_MRGCTX);
			ins->sreg1 = args [0]->dreg;
			ins->sreg2 = args [1]->dreg;
			MONO_ADD_INS (cfg->cbb, ins);
			cfg->init_method_rgctx_ins = ins;
			cfg->has_calls = TRUE;
		} else {
			MonoBasicBlock *end_bb;
			int mrgctx_reg, entries_reg;

			NEW_BBLOCK (cfg, end_bb);

			mrgctx_reg = mono_get_mrgctx_var (cfg)->dreg;
			entries_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, entries_reg, mrgctx_reg, MONO_STRUCT_OFFSET (MonoMethodRuntimeGenericContext, entries));
			cfg->init_method_rgctx_ins_load = cfg->cbb->last_ins;
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, entries_reg, 0);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, end_bb);

			/* Slowpath */
			cfg->cbb->out_of_line = TRUE;
			if (cfg->compile_aot)
				args [1] = mini_emit_runtime_constant (cfg, MONO_PATCH_INFO_GSHARED_METHOD_INFO, info);
			else
				EMIT_NEW_PCONST (cfg, args [1], WJ_NAMED (cfg, info, WJ_SYM_PATCH + MONO_PATCH_INFO_GSHARED_METHOD_INFO, info));
			// FIXME: Eliminate the whole code not just the slowpath
			cfg->init_method_rgctx_ins_arg = args [1];
			cfg->init_method_rgctx_ins = mono_emit_jit_icall (cfg, mini_init_method_rgctx, args);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

			MONO_START_BB (cfg, end_bb);
			init_localsbb = cfg->cbb;
			init_localsbb2 = cfg->cbb;
		}
	}

	if (cfg->gsharedvt && cfg->method == method) {
		MonoGSharedVtMethodInfo *info;
		MonoInst *var, *locals_var;
		int dreg;

		info = (MonoGSharedVtMethodInfo *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoGSharedVtMethodInfo));
		info->method = cfg->method;
		info->count_entries = 16;
		info->entries = (MonoRuntimeGenericContextInfoTemplate *)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoRuntimeGenericContextInfoTemplate) * info->count_entries);
		cfg->gsharedvt_info = info;

		var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
		/*
		 * Decomposing ldaddr creates uses for this and gsharedvt_locals_var, so
		 * when we emit an ldaddr, we emit dummy uses for these in handle_gsharedvt_ldaddr ().
		 */
		//var->flags |= MONO_INST_VOLATILE;
		cfg->gsharedvt_info_var = var;

		ins = emit_get_rgctx_gsharedvt_method (cfg, mini_method_check_context_used (cfg, method), method, info);
		MONO_EMIT_NEW_UNALU (cfg, OP_MOVE, var->dreg, ins->dreg);

		/* Allocate locals */
		locals_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
		/* prevent it from being register allocated */
		//locals_var->flags |= MONO_INST_VOLATILE;
		cfg->gsharedvt_locals_var = locals_var;

		dreg = alloc_ireg (cfg);
		MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, dreg, var->dreg, MONO_STRUCT_OFFSET (MonoGSharedVtMethodRuntimeInfo, locals_size));

		MONO_INST_NEW (cfg, ins, OP_LOCALLOC);
		ins->dreg = locals_var->dreg;
		ins->sreg1 = dreg;
		MONO_ADD_INS (cfg->cbb, ins);
		cfg->gsharedvt_locals_var_ins = ins;

		cfg->flags |= MONO_CFG_HAS_ALLOCA;
		/*
		if (init_locals)
			ins->flags |= MONO_INST_INIT;
		*/
		if (cfg->llvm_only) {
			init_localsbb = cfg->cbb;
			init_localsbb2 = cfg->cbb;
		}
	}

	if (cfg->deopt) {
		/*
		 * Push an LMFExt frame which points to a MonoMethodILState structure.
		 */
		emit_push_lmf (cfg);

		/* The type doesn't matter, the llvm backend will use the correct type */
		MonoInst *il_state_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
		il_state_var->flags |= MONO_INST_VOLATILE;
		cfg->il_state_var = il_state_var;

		EMIT_NEW_VARLOADA (cfg, ins, cfg->il_state_var, NULL);
		int il_state_addr_reg = ins->dreg;

		/* il_state->method = method */
		MonoInst *method_ins = emit_get_rgctx_method (cfg, -1, cfg->method, MONO_RGCTX_INFO_METHOD);
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, il_state_addr_reg, MONO_STRUCT_OFFSET (MonoMethodILState, method), method_ins->dreg);

		EMIT_NEW_VARLOADA (cfg, ins, cfg->lmf_var, NULL);
		int lmf_reg = ins->dreg;

		/* lmf->kind = MONO_LMFEXT_IL_STATE */
		MONO_EMIT_NEW_STORE_MEMBASE_IMM (cfg, OP_STOREI4_MEMBASE_IMM, lmf_reg, MONO_STRUCT_OFFSET (MonoLMFExt, kind), MONO_LMFEXT_IL_STATE);

		/* lmf->il_state = il_state */
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, lmf_reg, MONO_STRUCT_OFFSET (MonoLMFExt, il_state), il_state_addr_reg);

		/* emit_get_rgctx_method () might create new bblocks */
		if (cfg->llvm_only) {
			init_localsbb = cfg->cbb;
			init_localsbb2 = cfg->cbb;
		}
	}

	if (cfg->llvm_only && cfg->interp && cfg->method == method) {
		if (cfg->interp_entry_only)
			emit_llvmonly_interp_entry (cfg, header);
	}

	/* FIRST CODE BLOCK */
	NEW_BBLOCK (cfg, tblock);
	tblock->cil_code = ip;
	cfg->cbb = tblock;
	cfg->ip = ip;

	init_localsbb->next_bb = cfg->cbb;
	link_bblock (cfg, init_localsbb, cfg->cbb);

	ADD_BBLOCK (cfg, tblock);

	CHECK_CFG_EXCEPTION;

	if (header->code_size == 0)
		UNVERIFIED;

	if (get_basic_blocks (cfg, header, cfg->real_offset, ip, end, &err_pos)) {
		ip = err_pos;
		UNVERIFIED;
	}

	if (cfg->method == method) {
		int breakpoint_id = mono_debugger_method_has_breakpoint (method);
		if (breakpoint_id) {
			if (COMPILE_LLVM (cfg)) {
				mono_emit_jit_icall (cfg, mono_break, NULL);
			} else {
				MONO_INST_NEW (cfg, ins, OP_BREAK);
				MONO_ADD_INS (cfg->cbb, ins);
			}
		}
		mono_debug_init_method (cfg, cfg->cbb, breakpoint_id);
	}

	for (n = 0; n < header->num_locals; ++n) {
		if (header->locals [n]->type == MONO_TYPE_VOID && !m_type_is_byref (header->locals [n]))
			UNVERIFIED;
	}
	class_inits = NULL;

	/* We force the vtable variable here for all shared methods
	   for the possibility that they might show up in a stack
	   trace where their exact instantiation is needed. */
	if (cfg->gshared && method == cfg->method) {
		if ((method->flags & METHOD_ATTRIBUTE_STATIC) ||
				mini_method_get_context (method)->method_inst ||
				m_class_is_valuetype (method->klass)) {
			mono_get_vtable_var (cfg);
		} else {
			/* FIXME: Is there a better way to do this?
			   We need the variable live for the duration
			   of the whole method. */
			if (!COMPILE_LLVM (cfg))
				cfg->args [0]->flags |= MONO_INST_VOLATILE;
		}
	}

	/* add a check for this != NULL to inlined methods */
	if (is_virtual_call) {
		MonoInst *arg_ins;

		//
		// This is just a hack to avoid checks in empty methods which could get inlined
		// into finally clauses preventing the removal of empty finally clauses, since all
		// variables in finally clauses are marked volatile so the check can't be removed
		//
		if (!(cfg->llvm_only && m_class_is_valuetype (method->klass) && header->code_size == 1 && header->code [0] == CEE_RET)) {
			NEW_ARGLOAD (cfg, arg_ins, 0);
			MONO_ADD_INS (cfg->cbb, arg_ins);
			MONO_EMIT_NEW_CHECK_THIS (cfg, arg_ins->dreg);
		}
	}

	skip_dead_blocks = !dont_verify;
	if (skip_dead_blocks) {
		original_bb = bb = mono_basic_block_split (method, cfg->error, header);
		CHECK_CFG_ERROR;
		g_assert (bb);
	}

	if (cfg->gsharedvt_min) {
		if (mini_is_gsharedvt_variable_signature (sig))
			GSHAREDVT_FAILURE (*cfg->cil_start);

		for (int i = 0; i < header->num_locals; ++i) {
			if (mini_is_gsharedvt_variable_type (header->locals [i]))
				GSHAREDVT_FAILURE (*cfg->cil_start);
		}
	}

	/* we use a spare stack slot in SWITCH and NEWOBJ and others */
	stack_start = sp = (MonoInst **)mono_mempool_alloc0 (cfg->mempool, sizeof (MonoInst*) * (header->max_stack + 1));

	ins_flag = 0;
	start_new_bblock = 0;
	MonoOpcodeEnum il_op; il_op = MonoOpcodeEnum_Invalid;

	emit_set_deopt_il_offset (cfg, GPTRDIFF_TO_INT (ip - cfg->cil_start));

	for (guchar *next_ip = ip; ip < end; ip = next_ip) {
		MonoOpcodeEnum previous_il_op = il_op;
		const guchar *tmp_ip = ip;
		const int op_size = mono_opcode_value_and_size (&tmp_ip, end, &il_op);
		CHECK_OPSIZE (op_size);
		next_ip += op_size;

		if (cfg->method == method)
			cfg->real_offset = GPTRDIFF_TO_UINT (ip - header->code);
		else
			cfg->real_offset = inline_offset;
		if (cfg->wasm_eh_inline) {
			/* E1: this instruction's EH position (an inlinee without clauses keeps its call site's) */
			if (cfg->wasm_eh_base >= 0)
				cfg->wasm_eh_pos = cfg->wasm_eh_base + GPTRDIFF_TO_INT (ip - header->code);
			/* bit 32: what the previous instruction cost is not charged if it sat in a catch/fault handler */
			if (wj_cold_on) {
				if (wj_cold_prev)
					wj_cold_costs += inline_costs - wj_cold_prev_costs;
				wj_cold_prev = wj_eh_off_in_handler (cfg, GPTRDIFF_TO_UINT32 (ip - header->code), TRUE);
				wj_cold_prev_costs = inline_costs;
			}
		}
		cfg->ip = ip;

		context_used = 0;

		if (start_new_bblock) {
			cfg->cbb->cil_length = GPTRDIFF_TO_INT32 (ip - cfg->cbb->cil_code);
			if (start_new_bblock == 2) {
				g_assert (ip == tblock->cil_code);
			} else {
				GET_BBLOCK (cfg, tblock, ip);
			}
			cfg->cbb->next_bb = tblock;
			cfg->cbb = tblock;
			start_new_bblock = 0;
			for (int i = 0; i < cfg->cbb->in_scount; ++i) {
				if (cfg->verbose_level > 3)
					printf ("loading %d from temp %d\n", i, (int)cfg->cbb->in_stack [i]->inst_c0);
				EMIT_NEW_TEMPLOAD (cfg, ins, cfg->cbb->in_stack [i]->inst_c0);
				*sp++ = ins;
			}
			if (class_inits)
				g_slist_free (class_inits);
			class_inits = NULL;
			emit_set_deopt_il_offset (cfg, GPTRDIFF_TO_INT (ip - cfg->cil_start));
		} else {
			if ((tblock = cfg->cil_offset_to_bb [ip - cfg->cil_start]) && (tblock != cfg->cbb)) {
				if (sp != stack_start) {
					link_bblock (cfg, cfg->cbb, tblock);
					handle_stack_args (cfg, stack_start, GPTRDIFF_TO_INT (sp - stack_start));
					sp = stack_start;
					CHECK_UNVERIFIABLE (cfg);
				} else {
					if (!(cfg->cbb->last_ins && cfg->cbb->last_ins->opcode == OP_NOT_REACHED))
						link_bblock (cfg, cfg->cbb, tblock);
				}
				cfg->cbb->next_bb = tblock;
				cfg->cbb = tblock;
				for (int i = 0; i < cfg->cbb->in_scount; ++i) {
					if (cfg->verbose_level > 3)
						printf ("loading %d from temp %d\n", i, (int)cfg->cbb->in_stack [i]->inst_c0);
					EMIT_NEW_TEMPLOAD (cfg, ins, cfg->cbb->in_stack [i]->inst_c0);
					*sp++ = ins;
				}
				g_slist_free (class_inits);
				class_inits = NULL;
				emit_set_deopt_il_offset (cfg, GPTRDIFF_TO_INT (ip - cfg->cil_start));
			}
		}

#ifdef HOST_BROWSER
		/* MONO_WASM_JIT_OSR & 2: at the start of an eligible loop header's block, once */
		if (G_UNLIKELY (osr_hdr) && osr_hdr [ip - header->code] && sp == stack_start &&
		    cfg->cbb == cfg->cil_offset_to_bb [ip - cfg->cil_start] && cfg->cbb->in_scount == 0) {
			extern gpointer mono_wasm_jit_osr_entry_for (gpointer im, MonoMethod *method, MonoMethodHeader *header, int il_offset);
			gpointer osr_entry = mono_wasm_jit_osr_entry_for (cfg->wasm_jit_caller_imethod, method, header, GPTRDIFF_TO_INT (ip - header->code));
			osr_hdr [ip - header->code] = 0;
			/* at most 16 points a method: each adds a countdown to its loop and an out-of-line arm (the spill is shared) */
			if (osr_entry && osr_npoints++ < 16)
				wj_osr_emit_point (cfg, header, sig, osr_entry, osr_offs, end_bblock, &osr_xfer, &osr_slot_var);
		}
#endif
		/*
		 * Methods with AggressiveInline flag could be inlined even if the class has a cctor.
		 * This might create a branch so emit it in the first code bblock instead of into initlocals_bb.
		 */
		if (ip - header->code == 0 && cfg->method != method && cfg->compile_aot && (method->iflags & METHOD_IMPL_ATTRIBUTE_AGGRESSIVE_INLINING) && mono_class_needs_cctor_run (method->klass, method))
			emit_class_init (cfg, method->klass, FALSE);

		if (skip_dead_blocks) {
			int ip_offset = GPTRDIFF_TO_INT (ip - header->code);

			if (ip_offset == bb->end)
				bb = bb->next;

			if (bb->dead) {
				g_assert (op_size > 0); /*The BB formation pass must catch all bad ops*/

				if (cfg->verbose_level > 3) printf ("SKIPPING DEAD OP at %x\n", ip_offset);

				if (ip_offset + op_size == bb->end) {
					MONO_INST_NEW (cfg, ins, OP_NOP);
					MONO_ADD_INS (cfg->cbb, ins);
					start_new_bblock = 1;
				}
				continue;
			}
		}
		/*
		 * Sequence points are points where the debugger can place a breakpoint.
		 * Currently, we generate these automatically at points where the IL
		 * stack is empty.
		 */
		if (seq_points && ((!sym_seq_points && (sp == stack_start)) || (sym_seq_points && mono_bitset_test_fast (seq_point_locs, ip - header->code)))) {
			/*
			 * Make methods interruptible at the beginning, and at the targets of
			 * backward branches.
			 * Also, do this at the start of every bblock in methods with clauses too,
			 * to be able to handle instructions with inprecise control flow like
			 * throw/endfinally.
			 * Backward branches are handled at the end of method-to-ir ().
			 */
			gboolean intr_loc = ip == header->code || (!cfg->cbb->last_ins && cfg->header->num_clauses);
			gboolean sym_seq_point = sym_seq_points && mono_bitset_test_fast (seq_point_locs, ip - header->code);

			/* Avoid sequence points on empty IL like .volatile */
			// FIXME: Enable this
			//if (!(cfg->cbb->last_ins && cfg->cbb->last_ins->opcode == OP_SEQ_POINT)) {
			NEW_SEQ_POINT (cfg, ins, GPTRDIFF_TO_TMREG (ip - header->code), intr_loc);
			if ((sp != stack_start) && !sym_seq_point)
				ins->flags |= MONO_INST_NONEMPTY_STACK;
			MONO_ADD_INS (cfg->cbb, ins);

			if (sym_seq_points)
				mono_bitset_set_fast (seq_point_set_locs, ip - header->code);

			if (cfg->prof_coverage) {
				ptrdiff_t cil_offset = ip - header->code;
				gpointer counter = &cfg->coverage_info->data [cil_offset].count;
				cfg->coverage_info->data [cil_offset].cil_code = ip;

				if (mono_arch_opcode_supported (OP_ATOMIC_ADD_I4)) {
					MonoInst *one_ins, *load_ins;

					EMIT_NEW_PCONST (cfg, load_ins, counter);
					EMIT_NEW_ICONST (cfg, one_ins, 1);
					MONO_INST_NEW (cfg, ins, OP_ATOMIC_ADD_I4);
					ins->dreg = mono_alloc_ireg (cfg);
					ins->inst_basereg = load_ins->dreg;
					ins->inst_offset = 0;
					ins->sreg2 = one_ins->dreg;
					ins->type = STACK_I4;
					MONO_ADD_INS (cfg->cbb, ins);
				} else {
					EMIT_NEW_PCONST (cfg, ins, counter);
					MONO_EMIT_NEW_STORE_MEMBASE_IMM (cfg, OP_STORE_MEMBASE_IMM, ins->dreg, 0, 1);
				}
			}
		}

		cfg->cbb->real_offset = cfg->real_offset;
		if (cfg->wasm_eh_inline)
			cfg->cbb->wasm_eh_pos = cfg->wasm_eh_pos;

		if (cfg->verbose_level > 3)
			printf ("converting (in B%d: stack: %d) %s", cfg->cbb->block_num, GPTRDIFF_TO_INT (sp - stack_start), mono_disasm_code_one (NULL, method, ip, NULL));

		/*
		 * This is used to compute BB_HAS_SIDE_EFFECTS, which is used for the elimination of
		 * foreach finally clauses, so only IL opcodes which occur in such clauses
		 * need to set this.
		 */
		ins_has_side_effect = TRUE;

		// Variables shared by CEE_CALLI CEE_CALL CEE_CALLVIRT CEE_JMP MONO_CEE_MONO_ICALL_ADDR MONO_CEE_MONO_CALLI_EXTRA_ARG.
		// Initialize to either what they all need or zero.
		gboolean emit_widen = TRUE;
		gboolean tailcall = FALSE;
		gboolean common_call = FALSE;
		MonoInst *keep_this_alive = NULL;
		MonoMethod *cmethod = NULL;
		MonoMethodSignature *fsig = NULL;

		// These are used only in CALL/CALLVIRT but must be initialized also for CALLI,
		// since it jumps into CALL/CALLVIRT.
		gboolean need_seq_point = FALSE;
		gboolean push_res = TRUE;
		gboolean skip_ret = FALSE;
		gboolean tailcall_remove_ret = FALSE;
#ifdef HOST_BROWSER
		/* Guarded devirtualized inlining (MONO_WASM_JIT_GUARDED_INLINE): the diamond opened at the
		 * inline gate and closed at call_end. Per-opcode, like every other flag here, so a nested
		 * site cannot inherit a stale one. */
		gboolean gi_active = FALSE, gi_late_refused = FALSE;
		MonoBasicBlock *gi_fallback_bb = NULL, *gi_end_bb = NULL;
		MonoBasicBlock *gi_cm_miss_bb = NULL;   /* CHA_MISS_MID's miss block, marked cold with the fallback */
		MonoInst *gi_ret_var = NULL;
#endif

		// FIXME split 500 lines load/store field into separate file/function.

		MonoOpcodeParameter parameter;
		const MonoOpcodeInfo* info = mono_opcode_decode (ip, op_size, il_op, &parameter);
		g_assert (info);
		n = parameter.i32;
		token = parameter.i32;
		target = parameter.branch_target;

		// Check stack size for push/pop except variable cases -- -1 like call/ret/newobj.
		const int pushes = info->pushes;
		const int pops = info->pops;
		if (pushes >= 0 && pops >= 0) {
			g_assert (pushes - pops <= 1);
			if (pushes - pops == 1)
				CHECK_STACK_OVF ();
		}
		if (pops >= 0)
			CHECK_STACK (pops);

		switch (il_op) {
		case MONO_CEE_NOP:
			if (seq_points && !sym_seq_points && sp != stack_start) {
				/*
				 * The C# compiler uses these nops to notify the JIT that it should
				 * insert seq points.
				 */
				NEW_SEQ_POINT (cfg, ins, GPTRDIFF_TO_TMREG (ip - header->code), FALSE);
				MONO_ADD_INS (cfg->cbb, ins);
			}
			if (cfg->keep_cil_nops)
				MONO_INST_NEW (cfg, ins, OP_HARD_NOP);
			else
				MONO_INST_NEW (cfg, ins, OP_NOP);
			MONO_ADD_INS (cfg->cbb, ins);
			emitted_funccall_seq_point = FALSE;
			ins_has_side_effect = FALSE;
			break;
		case MONO_CEE_BREAK:
			if (mini_should_insert_breakpoint (cfg->method)) {
				ins = mono_emit_jit_icall (cfg, mono_debugger_agent_user_break, NULL);
			} else {
				MONO_INST_NEW (cfg, ins, OP_NOP);
				MONO_ADD_INS (cfg->cbb, ins);
			}
			break;
		case MONO_CEE_LDARG_0:
		case MONO_CEE_LDARG_1:
		case MONO_CEE_LDARG_2:
		case MONO_CEE_LDARG_3:
		case MONO_CEE_LDARG_S:
		case MONO_CEE_LDARG:
			CHECK_ARG (n);
			if (next_ip < end && is_addressable_valuetype_load (cfg, next_ip, cfg->arg_types [n])) {
				EMIT_NEW_ARGLOADA (cfg, ins, n);
			} else {
				EMIT_NEW_ARGLOAD (cfg, ins, n);
#ifdef HOST_BROWSER
				if (G_UNLIKELY (cfg->wasm_arg_stable != NULL) && n < cfg->wasm_arg_stable_n && cfg->wasm_arg_stable [n])
					wj_vfact_set (cfg, ins->dreg, cfg->wasm_arg_stable [n]);   /* MONO_WASM_JIT_CHA_CENSUS & 2 */
#endif
			}
			*sp++ = ins;
			/*if (!m_method_is_icall (method)) */{
				MonoMethod* callvirt_target = try_prepare_objaddr_callvirt_optimization (cfg, next_ip, end, method, generic_context, param_types [n]);
				if (callvirt_target)
					cmethod_override = callvirt_target;
			}
			break;
		case MONO_CEE_LDLOC_0:
		case MONO_CEE_LDLOC_1:
		case MONO_CEE_LDLOC_2:
		case MONO_CEE_LDLOC_3:
		case MONO_CEE_LDLOC_S:
		case MONO_CEE_LDLOC:
			CHECK_LOCAL (n);
			if (next_ip < end && is_addressable_valuetype_load (cfg, next_ip, header->locals [n])) {
				EMIT_NEW_LOCLOADA (cfg, ins, n);
			} else {
				EMIT_NEW_LOCLOAD (cfg, ins, n);
			}
			*sp++ = ins;
			break;
		case MONO_CEE_STLOC_0:
		case MONO_CEE_STLOC_1:
		case MONO_CEE_STLOC_2:
		case MONO_CEE_STLOC_3:
		case MONO_CEE_STLOC_S:
		case MONO_CEE_STLOC:
			CHECK_LOCAL (n);
			--sp;
			*sp = convert_value (cfg, header->locals [n], *sp);
			if (!dont_verify_stloc && target_type_is_incompatible (cfg, header->locals [n], *sp))
				UNVERIFIED;
			emit_stloc_ir (cfg, sp, header, n);
			inline_costs += 1;
			break;
		case MONO_CEE_LDARGA_S:
		case MONO_CEE_LDARGA:
			CHECK_ARG (n);
			NEW_ARGLOADA (cfg, ins, n);
			MONO_ADD_INS (cfg->cbb, ins);
			*sp++ = ins;
			break;
		case MONO_CEE_STARG_S:
		case MONO_CEE_STARG:
			--sp;
			CHECK_ARG (n);
			*sp = convert_value (cfg, param_types [n], *sp);
			if (!dont_verify_stloc && target_type_is_incompatible (cfg, param_types [n], *sp))
				UNVERIFIED;
			emit_starg_ir (cfg, sp, n);
			break;
		case MONO_CEE_LDLOCA:
		case MONO_CEE_LDLOCA_S: {
			guchar *ldloca_ip;
			CHECK_LOCAL (n);

			if ((ldloca_ip = emit_optimized_ldloca_ir (cfg, next_ip, end, n))) {
				next_ip = ldloca_ip;
				il_op = MONO_CEE_INITOBJ;
				inline_costs += 1;
				break;
			}

			ins_has_side_effect = FALSE;
			EMIT_NEW_LOCLOADA (cfg, ins, n);
			*sp++ = ins;
			break;
		}
		case MONO_CEE_LDNULL:
			EMIT_NEW_PCONST (cfg, ins, NULL);
			ins->type = STACK_OBJ;
			*sp++ = ins;
			break;
		case MONO_CEE_LDC_I4_M1:
		case MONO_CEE_LDC_I4_0:
		case MONO_CEE_LDC_I4_1:
		case MONO_CEE_LDC_I4_2:
		case MONO_CEE_LDC_I4_3:
		case MONO_CEE_LDC_I4_4:
		case MONO_CEE_LDC_I4_5:
		case MONO_CEE_LDC_I4_6:
		case MONO_CEE_LDC_I4_7:
		case MONO_CEE_LDC_I4_8:
		case MONO_CEE_LDC_I4_S:
		case MONO_CEE_LDC_I4:
			EMIT_NEW_ICONST (cfg, ins, n);
			(void) WJ_NAMED (cfg, GINT_TO_POINTER (n), WJ_SYM_PLAIN, NULL);
			*sp++ = ins;
			break;
		case MONO_CEE_LDC_I8:
			MONO_INST_NEW (cfg, ins, OP_I8CONST);
			ins->type = STACK_I8;
			ins->dreg = alloc_dreg (cfg, STACK_I8);
			ins->inst_l = parameter.i64;
			MONO_ADD_INS (cfg->cbb, ins);
			(void) WJ_NAMED (cfg, GINT_TO_POINTER ((gint32) parameter.i64), WJ_SYM_PLAIN, NULL);
			*sp++ = ins;
			break;
		case MONO_CEE_LDC_R4: {
			float *f;
			gboolean use_aotconst = FALSE;

#ifdef TARGET_POWERPC
			/* FIXME: Clean this up */
			if (cfg->compile_aot)
				use_aotconst = TRUE;
#endif
			/* FIXME: we should really allocate this only late in the compilation process */
			f = (float *)mono_mem_manager_alloc (cfg->mem_manager, sizeof (float));

			if (use_aotconst) {
				MonoInst *cons;
				int dreg;

				EMIT_NEW_AOTCONST (cfg, cons, MONO_PATCH_INFO_R4, f);

				dreg = alloc_freg (cfg);
				EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOADR4_MEMBASE, dreg, cons->dreg, 0);
				ins->type = GINT_TO_UINT8 (cfg->r4_stack_type);
			} else {
				MONO_INST_NEW (cfg, ins, OP_R4CONST);
				ins->type = GINT_TO_UINT8 (cfg->r4_stack_type);
				ins->dreg = alloc_dreg (cfg, STACK_R8);
				ins->inst_p0 = f;
				MONO_ADD_INS (cfg->cbb, ins);
			}
			*f = parameter.f;
			*sp++ = ins;
			break;
		}
		case MONO_CEE_LDC_R8: {
			double *d;
			gboolean use_aotconst = FALSE;

#ifdef TARGET_POWERPC
			/* FIXME: Clean this up */
			if (cfg->compile_aot)
				use_aotconst = TRUE;
#endif

			/* FIXME: we should really allocate this only late in the compilation process */
			d = (double *)mono_mem_manager_alloc (cfg->mem_manager, sizeof (double));

			if (use_aotconst) {
				MonoInst *cons;
				int dreg;

				EMIT_NEW_AOTCONST (cfg, cons, MONO_PATCH_INFO_R8, d);

				dreg = alloc_freg (cfg);
				EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOADR8_MEMBASE, dreg, cons->dreg, 0);
				ins->type = STACK_R8;
			} else {
				MONO_INST_NEW (cfg, ins, OP_R8CONST);
				ins->type = STACK_R8;
				ins->dreg = alloc_dreg (cfg, STACK_R8);
				ins->inst_p0 = d;
				MONO_ADD_INS (cfg->cbb, ins);
			}
			*d = parameter.d;
			*sp++ = ins;
			break;
		}
		case MONO_CEE_DUP: {
			MonoInst *temp, *store;
			sp--;
			ins = *sp;
			klass = ins->klass;

			temp = mono_compile_create_var (cfg, type_from_stack_type (ins), OP_LOCAL);
			EMIT_NEW_TEMPSTORE (cfg, store, temp->inst_c0, ins);

			EMIT_NEW_TEMPLOAD (cfg, ins, temp->inst_c0);
			ins->klass = klass;
			*sp++ = ins;

			EMIT_NEW_TEMPLOAD (cfg, ins, temp->inst_c0);
			ins->klass = klass;
			*sp++ = ins;

			inline_costs += 2;
			break;
		}
		case MONO_CEE_POP:
			--sp;
			break;
		case MONO_CEE_JMP: {
			MonoCallInst *call;

			INLINE_FAILURE ("jmp");
			GSHAREDVT_FAILURE (il_op);

			if (stack_start != sp)
				UNVERIFIED;
			/* FIXME: check the signature matches */
			cmethod = mini_get_method (cfg, method, token, NULL, generic_context);
			CHECK_CFG_ERROR;

			if (cfg->gshared && mono_method_check_context_used (cmethod))
				GENERIC_SHARING_FAILURE (CEE_JMP);

			mini_profiler_emit_tail_call (cfg, cmethod);

			fsig = mono_method_signature_internal (cmethod);
			int nargs = fsig->param_count + fsig->hasthis;
			if (cfg->llvm_only || cfg->compile_aot) {
				MonoInst **args;

				/*
				 * A real tailcall (OP_TAILCALL) disables AOT for the method (see DISABLE_AOT
				 * below), which under aot-only/full-AOT leaves the method out of the image and
				 * crashes at runtime. For AOT (and llvm_only) emit the jmp as a normal call
				 * followed by a return instead. This preserves the jmp semantics that matter
				 * here (transfer to the target with the current arguments and return its
				 * result), but it is not a true tailcall: it adds a stack frame, so observable
				 * details such as stack traces can differ. Keep the real tailcall for the JIT.
				 */
				args = (MonoInst **)mono_mempool_alloc (cfg->mempool, sizeof (MonoInst*) * nargs);
				for (int i = 0; i < nargs; ++i)
					EMIT_NEW_ARGLOAD (cfg, args [i], i);
				ins = mini_emit_method_call_full (cfg, cmethod, fsig, cfg->llvm_only, args, NULL, NULL, NULL);
				/*
				 * The code in mono-basic-block.c treats the rest of the code as dead, but we
				 * have to emit a normal return since llvm expects it.
				 */
				if (cfg->ret)
					emit_setret (cfg, ins);
				MONO_INST_NEW (cfg, ins, OP_BR);
				ins->inst_target_bb = end_bblock;
				MONO_ADD_INS (cfg->cbb, ins);
				link_bblock (cfg, cfg->cbb, end_bblock);
				break;
			} else {
				/* Handle tailcalls similarly to calls */
				DISABLE_AOT (cfg);

				mini_emit_tailcall_parameters (cfg, fsig);
				MONO_INST_NEW_CALL (cfg, call, OP_TAILCALL);
				call->method = cmethod;
				// FIXME Other initialization of the tailcall field occurs after
				// it is used. So this is the only "real" use and needs more attention.
				call->tailcall = TRUE;
				call->signature = fsig;
				call->args = (MonoInst **)mono_mempool_alloc (cfg->mempool, sizeof (MonoInst*) * nargs);
				call->inst.inst_p0 = cmethod;
				for (int i = 0; i < nargs; ++i)
					EMIT_NEW_ARGLOAD (cfg, call->args [i], i);

				if (mini_type_is_vtype (mini_get_underlying_type (call->signature->ret)))
					call->vret_var = cfg->vret_addr;

				mono_arch_emit_call (cfg, call);
				cfg->param_area = MAX(cfg->param_area, call->stack_usage);
				MONO_ADD_INS (cfg->cbb, (MonoInst*)call);
			}

			start_new_bblock = 1;
			break;
		}
		case MONO_CEE_CALLI: {
			// FIXME tail.calli is problemetic because the this pointer's type
			// is not in the signature, and we cannot check for a byref valuetype.
			MonoInst *addr;
			MonoInst *callee = NULL;

			// Variables shared by CEE_CALLI and CEE_CALL/CEE_CALLVIRT.
			common_call = TRUE; // i.e. skip_ret/push_res/seq_point logic
			cmethod = NULL;

			gboolean const inst_tailcall = G_UNLIKELY (debug_tailcall_try_all
							? (next_ip < end && next_ip [0] == CEE_RET)
							: ((ins_flag & MONO_INST_TAILCALL) != 0));
			ins = NULL;

			//GSHAREDVT_FAILURE (il_op);
			CHECK_STACK (1);
			--sp;
			addr = *sp;
			g_assert (addr);
			/* The WasmDetour convention (MonoMod's WasmDetourFactory): a detour stub is `ldarg* ; ldc.i4 <target ftnptr>
			 * ; [tail.] calli 0xF0F0F0F0 ; ret`, and the magic token means "this method's own signature" -- the interpreter
			 * reads it the same way (transform.c). Without this a detoured DynamicMethod asserted in
			 * mono_method_get_wrapper_data. Already inflated for an inflated method, so no context is applied. */
			if (token == 0xF0F0F0F0)
				fsig = mono_method_signature_internal (method);
			else
				fsig = mini_get_signature (method, token, generic_context, cfg->error);
			CHECK_CFG_ERROR;

			if (cfg->gsharedvt_min && mini_is_gsharedvt_variable_signature (fsig))
				GSHAREDVT_FAILURE (il_op);

#ifdef MONO_ARCH_HAVE_SWIFTCALL
			/*
			 * We need to modify the signature of the swiftcall calli to account for the lowering of Swift structs.
 			 * This is done by replacing struct arguments on stack with a lowered sequence and updating the signature.
			 */
			if (fsig->pinvoke && mono_method_signature_has_ext_callconv (fsig, MONO_EXT_CALLCONV_SWIFTCALL)) {
				g_assert (!fsig->hasthis); // Swift P/Invoke calls shouldn't contain 'this'

				n = fsig->param_count;
				sp -= n;
				// Save the old arguments
				MonoInst **old_params = (MonoInst**) mono_mempool_alloc (cfg->mempool, sizeof (MonoInst*) * n);
				for (int idx_param = 0; idx_param < n; ++idx_param) {
					old_params [idx_param] = sp [idx_param];
				}

				GArray *new_params = g_array_sized_new (FALSE, FALSE, sizeof (MonoType*), n);
				uint32_t new_param_count = 0;
				MonoClass *swift_self = mono_class_try_get_swift_self_class ();
				MonoClass *swift_self_t = mono_class_try_get_swift_self_t_class ();
				MonoClass *swift_error = mono_class_try_get_swift_error_class ();
				MonoClass *swift_indirect_result = mono_class_try_get_swift_indirect_result_class ();
				/*
				 * Go through the lowered arguments, if the argument is a struct,
				 * we need to replace it with a sequence of lowered arguments.
				 * Also record the updated parameters for the new signature.
				 */
				for (int idx_param = 0; idx_param < n; ++idx_param) {
					MonoType *ptype = fsig->params [idx_param];
					MonoClass *klass = mono_class_from_mono_type_internal (ptype);
					MonoGenericClass *gklass = mono_class_try_get_generic_class (klass);

					// SwiftSelf, SwiftError, and SwiftIndirectResult are special cases where we need to preserve the class information for the codegen to handle them correctly.
					if (mono_type_is_struct (ptype) && !(klass == swift_self || klass == swift_error || klass == swift_indirect_result)) {
						SwiftPhysicalLowering lowered_swift_struct = mono_marshal_get_swift_physical_lowering (ptype, FALSE);
						// Create a new local variable to store the base address of the struct
						MonoInst *struct_base_address =  mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
						CHECK_ARG (idx_param);
						NEW_ARGLOADA (cfg, struct_base_address, idx_param);
						MONO_ADD_INS (cfg->cbb, struct_base_address);
						if (!lowered_swift_struct.by_reference) {
							// Load the lowered elements of the struct
							for (uint32_t idx_lowered = 0; idx_lowered < lowered_swift_struct.num_lowered_elements; ++idx_lowered) {
								MonoInst *lowered_arg = mini_emit_memory_load (cfg, lowered_swift_struct.lowered_elements [idx_lowered], struct_base_address, lowered_swift_struct.offsets [idx_lowered], 0);
								*sp++ = lowered_arg;

								g_array_append_val (new_params, lowered_swift_struct.lowered_elements [idx_lowered]);
								++new_param_count;
							}
						} else {
							// For structs that cannot be lowered, we change the argument to a pointer-like argument type.
							// If SwiftSelf<T> can't be lowered, it should be passed in the same manner as SwiftSelf, via the context register.
							if (gklass && (gklass->container_class == swift_self_t)) {
								ptype = mono_class_get_byref_type (swift_self);
								// The ARGLOADA should be a pointer-like type.
								struct_base_address->klass = mono_defaults.int_class;
							} else {
								ptype = mono_class_get_byref_type (klass);
							}

							*sp++ = struct_base_address;

							g_array_append_val (new_params, ptype);
							++new_param_count;
						}
					} else {
						// Copy over non-struct arguments
						*sp++ = old_params [idx_param];

						++new_param_count;
						g_array_append_val (new_params, ptype);
					}
				}

				// Create a new dummy signature with the lowered arguments
				fsig = mono_metadata_signature_dup_new_params (cfg->mempool, NULL, fsig, new_param_count, (MonoType**)new_params->data);

				// Deallocate temp array
				g_array_free (new_params, TRUE);
			}
#endif

			if (method->dynamic && fsig->pinvoke) {
				MonoInst *args [3];

				/*
				 * This is a call through a function pointer using a pinvoke
				 * signature. Have to create a wrapper and call that instead.
				 * FIXME: This is very slow, need to create a wrapper at JIT time
				 * instead based on the signature.
				 */
				EMIT_NEW_IMAGECONST (cfg, args [0], ((MonoDynamicMethod*)method)->assembly->image);
				EMIT_NEW_PCONST (cfg, args [1], WJ_NAMED (cfg, fsig, WJ_SYM_SIGNATURE, fsig));
				args [2] = addr;
				// FIXME tailcall?
				addr = mono_emit_jit_icall (cfg, mono_get_native_calli_wrapper, args);
			}

			if (!method->dynamic && fsig->pinvoke &&
			    !method->wrapper_type) {
				/* MONO_WRAPPER_DYNAMIC_METHOD dynamic method handled above in the
				method->dynamic case; for other wrapper types assume the code knows
				what its doing and added its own GC transitions */

				gboolean skip_gc_trans = mono_method_signature_has_ext_callconv (fsig, MONO_EXT_CALLCONV_SUPPRESS_GC_TRANSITION);
#ifdef HOST_BROWSER
				/* MONO_WASM_JIT_NATIVE_CALLI: call the native pointer directly; the emitter brackets the call_indirect
				 * with the GC-safe transition the wrapper would have made. Emitted HERE, ahead of the generic tail
				 * below, because under the wasm JIT cfg->llvm_only is set and that tail would read the pointer as a
				 * <addr, arg> ftndesc pair. Not inlined into callers: mono refuses to inline any indirect call. */
				if (!skip_gc_trans && COMPILE_WASM (cfg) && mono_wasm_jit_native_calli && !save_last_error &&
				    wj_native_calli_sig_ok (fsig)) {
					INLINE_FAILURE ("native calli");
					n = fsig->param_count;
					CHECK_STACK (n);
					sp -= n;
					tailcall = FALSE;
					ins = (MonoInst*)mini_emit_calli_full (cfg, fsig, sp, addr, NULL, NULL, FALSE);
					((MonoCallInst *) ins)->wasm_native_calli = 1;
					mono_atomic_inc_i32 (&mono_wasm_jit_native_calli_routed);
					goto calli_end;
				}
#endif
				if (!skip_gc_trans) {
#if 0
					fprintf (stderr, "generating wrapper for calli in method %s with wrapper type %s\n", method->name, mono_wrapper_type_to_str (method->wrapper_type));
#endif

					if (cfg->compile_aot)
						cfg->pinvoke_calli_signatures = g_slist_prepend_mempool (cfg->mempool, cfg->pinvoke_calli_signatures, fsig);

					if (fsig->has_type_parameters) {
						cfg->prefer_instances = TRUE;
						GENERIC_SHARING_FAILURE (CEE_CALLI);
					}

					/* Call the wrapper that will do the GC transition instead */
					MonoMethod *wrapper = mono_marshal_get_native_func_wrapper_indirect (method->klass, fsig, cfg->compile_aot);

					fsig = mono_method_signature_internal (wrapper);

					n = fsig->param_count - 1; /* wrapper has extra fnptr param */

					CHECK_STACK (n);

					/* move the args to allow room for 'this' in the first position */
					while (n--) {
						--sp;
						sp [1] = sp [0];
					}

					sp[0] = addr; /* n+1 args, first arg is the address of the indirect method to call */

					g_assert (!fsig->hasthis && !fsig->pinvoke);

					ins = mono_emit_method_call (cfg, wrapper, /*args*/sp, NULL);
					goto calli_end;
				}
			}

			n = fsig->param_count + fsig->hasthis;

			CHECK_STACK (n);

			//g_assert (!virtual_ || fsig->hasthis);

			if (n == 0 && fsig->call_convention == MONO_CALL_THISCALL)
				mono_cfg_set_exception_invalid_program(cfg, "thiscall with 0 arguments");

			sp -= n;

			if (!(cfg->method->wrapper_type && cfg->method->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD) && check_call_signature (cfg, fsig, sp)) {
				if (break_on_unverified ())
					check_call_signature (cfg, fsig, sp); // Again, step through it.
				UNVERIFIED;
			}

			inline_costs += CALL_COST * MIN(10, num_calls++);

			/* THE WasmDetour STUB'S CALLI, LOWERED (plan H7, the JIT half; R402). Its constant is a function pointer -- an
			 * InterpMethod or MonoFtnDesc address -- and the generic path below turned it into a FIXED-INDEX call: constant
			 * propagation folds the register call into an absolute one, and an absolute wasm call target is a table
			 * index, so the stub compiled to `call_indirect 0x06xxxxxx` and trapped on every worker (hookstress, JIT on).
			 * The override record names the method the stub calls (mono_body_set_il read it from the pointer at
			 * install), so call THAT, directly. Anything else carrying the magic token is refused, and the interpreter,
			 * which resolves the pointer at run time, runs it. */
			if (COMPILE_WASM (cfg) && token == 0xF0F0F0F0) {
				gpointer dftn = NULL;
				MonoMethod *dtarget = NULL;
				mono_body_override_info (method, &dftn, &dtarget);
				if (dtarget && addr->opcode == OP_ICONST && (gpointer) (gssize) addr->inst_c0 == dftn &&
				    wasm_detour_target_compatible (method, fsig, dtarget)) {
					NULLIFY_INS (addr);
					ins = mono_emit_method_call (cfg, dtarget, sp, NULL);
					goto calli_end;
				}
				mono_cfg_set_exception_invalid_program (cfg, "a WasmDetour calli the wasm JIT cannot lower");
				goto exception_exit;
			}

			/*
			 * Making generic calls out of gsharedvt methods.
			 * This needs to be used for all generic calls, not just ones with a gsharedvt signature, to avoid
			 * patching gshared method addresses into a gsharedvt method.
			 */
			if (cfg->gsharedvt && mini_is_gsharedvt_signature (fsig)) {
				/*
				 * We pass the address to the gsharedvt trampoline in the rgctx reg
				 */
				callee = addr;
				g_assert (addr); // Doubles as boolean after tailcall check.
			}

			inst_tailcall && is_supported_tailcall (cfg, ip, method, NULL, fsig,
						FALSE/*virtual irrelevant*/, addr != NULL, &tailcall);

			if (save_last_error)
				mono_emit_jit_icall (cfg, mono_marshal_clear_last_error, NULL);

			if (callee) {
				if (method->wrapper_type != MONO_WRAPPER_DELEGATE_INVOKE)
					/* Not tested */
					GSHAREDVT_FAILURE (il_op);

				if (cfg->llvm_only)
					// FIXME:
					GSHAREDVT_FAILURE (il_op);

				addr = emit_get_rgctx_sig (cfg, context_used, fsig, MONO_RGCTX_INFO_SIG_GSHAREDVT_OUT_TRAMPOLINE_CALLI);
				ins = (MonoInst*)mini_emit_calli_full (cfg, fsig, sp, addr, NULL, callee, tailcall);
				goto calli_end;
			}

			/* Prevent inlining of methods with indirect calls */
			INLINE_FAILURE ("indirect call");

			if (addr->opcode == OP_PCONST || addr->opcode == OP_AOTCONST || addr->opcode == OP_GOT_ENTRY) {
				MonoJumpInfoType info_type;
				gpointer info_data;

				/*
				 * Instead of emitting an indirect call, emit a direct call
				 * with the contents of the aotconst as the patch info.
				 */
				if (addr->opcode == OP_PCONST || addr->opcode == OP_AOTCONST) {
					info_type = (MonoJumpInfoType)addr->inst_c1;
					info_data = addr->inst_p0;
				} else {
					info_type = (MonoJumpInfoType)addr->inst_right->inst_c1;
					info_data = addr->inst_right->inst_left;
				}

				if (info_type == MONO_PATCH_INFO_ICALL_ADDR) {
					// non-JIT icall, mostly builtin, but also user-extensible
					tailcall = FALSE;
					ins = (MonoInst*)mini_emit_abs_call (cfg, MONO_PATCH_INFO_ICALL_ADDR_CALL, info_data, fsig, sp);
					NULLIFY_INS (addr);
					goto calli_end;
				} else if (info_type == MONO_PATCH_INFO_JIT_ICALL_ADDR
						|| info_type == MONO_PATCH_INFO_SPECIFIC_TRAMPOLINE_LAZY_FETCH_ADDR) {
					tailcall = FALSE;
					ins = (MonoInst*)mini_emit_abs_call (cfg, info_type, info_data, fsig, sp);
					NULLIFY_INS (addr);
					goto calli_end;
				}
			}
			/* Some wrappers use calli with ftndesc-es */
			if (cfg->llvm_only && !(cfg->method->wrapper_type &&
									cfg->method->wrapper_type != MONO_WRAPPER_DYNAMIC_METHOD &&
									cfg->method->wrapper_type != MONO_WRAPPER_DELEGATE_INVOKE))
				ins = mini_emit_llvmonly_calli (cfg, fsig, sp, addr);
			else
				ins = (MonoInst*)mini_emit_calli_full (cfg, fsig, sp, addr, NULL, NULL, tailcall);
			goto calli_end;
		}
		case MONO_CEE_CALL:
		case MONO_CEE_CALLVIRT: {
			MonoInst *addr; addr = NULL;
			int array_rank; array_rank = 0;
			gboolean virtual_; virtual_ = il_op == MONO_CEE_CALLVIRT;
			gboolean pass_imt_from_rgctx; pass_imt_from_rgctx = FALSE;
			MonoInst *imt_arg; imt_arg = NULL;
			gboolean pass_mrgctx; pass_mrgctx = FALSE;
			MonoInst *vtable_arg; vtable_arg = NULL;
			gboolean check_this; check_this = FALSE;
			gboolean delegate_invoke; delegate_invoke = FALSE;
			gboolean direct_icall; direct_icall = FALSE;
			gboolean tailcall_calli; tailcall_calli = FALSE;
			gboolean noreturn; noreturn = FALSE;
			gboolean wj_cold; wj_cold = FALSE;   /* MONO_WASM_JIT_INLINE_COLD_CALL: this site is in a throw block */
			gboolean gshared_static_virtual; gshared_static_virtual = FALSE;
#ifdef TARGET_WASM
			gboolean needs_LMF; needs_LMF = FALSE;
#endif

			// Variables shared by CEE_CALLI and CEE_CALL/CEE_CALLVIRT.
			common_call = FALSE;

			// variables to help in assertions
			gboolean called_is_supported_tailcall; called_is_supported_tailcall = FALSE;
			MonoMethod *tailcall_method; tailcall_method = NULL;
			MonoMethod *tailcall_cmethod; tailcall_cmethod = NULL;
			MonoMethodSignature *tailcall_fsig; tailcall_fsig = NULL;
			gboolean tailcall_virtual; tailcall_virtual = FALSE;
			gboolean tailcall_extra_arg; tailcall_extra_arg = FALSE;

			gboolean inst_tailcall; inst_tailcall = G_UNLIKELY (debug_tailcall_try_all
							? (next_ip < end && next_ip [0] == CEE_RET)
							: ((ins_flag & MONO_INST_TAILCALL) != 0));

			gboolean make_generic_call_out_of_gsharedvt_method = FALSE;
			gboolean will_have_imt_arg = FALSE;

			ins = NULL;

			/* Used to pass arguments to called functions */
			HandleCallData cdata;
			memset (&cdata, 0, sizeof (HandleCallData));

			// The method to be called may have already been resolved when handling a previous opcode. In that
			// case, we ignore the operand and act as CALL, instead of CALLVIRT.
      		// E.g. https://github.com/dotnet/runtime/issues/32166 (box+callvirt optimization)
			if (cmethod_override) {
				cmethod = cmethod_override;
				cmethod_override = NULL;
				virtual_ = FALSE;
				//il_op = MONO_CEE_CALL;
			} else {
				cmethod = mini_get_method (cfg, method, token, NULL, generic_context);
			}

			CHECK_CFG_ERROR;

			if (cfg->verbose_level > 3)
				printf ("cmethod = %s\n", mono_method_get_full_name (cmethod));

			MonoMethod *cil_method; cil_method = cmethod;
			if (constrained_class) {
				if (m_method_is_static (cil_method) && mini_class_check_context_used (cfg, constrained_class)) {
					/* get_constrained_method () doesn't work on the gparams used by generic sharing */
					gshared_static_virtual = TRUE;
					if (!cfg->gsharedvt)
						/*
						 * We can't resolve these calls at compile time, and they are used in
						 * perf-sensitive code in the BCL, so ask the AOT compiler to try to use specific instances
						 * instead of this gshared method.
						 */
						cfg->prefer_instances = TRUE;
				} else {
					cmethod = get_constrained_method (cfg, image, token, cil_method, constrained_class, generic_context);
					CHECK_CFG_ERROR;

					if (mono_class_has_dim_conflicts (constrained_class) &&
							mono_class_is_method_ambiguous (constrained_class, cil_method))
						mono_emit_jit_icall (cfg, mono_throw_ambiguous_implementation, NULL);

					if (m_class_is_enumtype (constrained_class) && !strcmp (cmethod->name, "GetHashCode")) {
						/* Use the corresponding method from the base type to avoid boxing */
						MonoType *base_type = mono_class_enum_basetype_internal (constrained_class);
						g_assert (base_type);
						constrained_class = mono_class_from_mono_type_internal (base_type);
						cmethod = get_method_nofail (constrained_class, cmethod->name, 0, 0);
						g_assert (cmethod);
					}
				}
			}

			if (!dont_verify && !cfg->skip_visibility) {
				MonoMethod *target_method = cil_method;
				if (method->is_inflated) {
					MonoGenericContainer *container = mono_method_get_generic_container(method_definition);
					MonoGenericContext *context = (container != NULL ? &container->context : NULL);
					target_method = mini_get_method_allow_open (method, token, NULL, context, cfg->error);
					CHECK_CFG_ERROR;
				}
				if (!mono_method_can_access_method (method_definition, target_method) &&
					!mono_method_can_access_method (method, cil_method))
					emit_method_access_failure (cfg, method, cil_method);
			}

			if (cfg->llvm_only && cmethod && method_needs_stack_walk (cfg, cmethod)) {
				if (cfg->interp && !cfg->interp_entry_only) {
					/* Use the interpreter instead */
					cfg->exception_message = g_strdup ("stack walk");
					cfg->disable_llvm = TRUE;
				}
#ifdef TARGET_WASM
				else {
					needs_LMF = TRUE;
				}
#endif
			}
#ifdef TARGET_WASM
			if (cfg->prof_flags & MONO_PROFILER_CALL_INSTRUMENTATION_SAMPLEPOINT) {
				needs_LMF = TRUE;
			}
#endif

			if (!virtual_ && (cmethod->flags & METHOD_ATTRIBUTE_ABSTRACT) && !gshared_static_virtual) {
				if (!mono_class_is_interface (method->klass))
					emit_bad_image_failure (cfg, method, cil_method);
				else
					virtual_ = TRUE;
			}

			if (!m_class_is_inited (cmethod->klass))
				if (!mono_class_init_internal (cmethod->klass))
					TYPE_LOAD_ERROR (cmethod->klass);

			fsig = mono_method_signature_internal (cmethod);
			if (!fsig)
				LOAD_ERROR;
			if (cmethod->iflags & METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL &&
				mini_class_is_system_array (cmethod->klass)) {
				array_rank = m_class_get_rank (cmethod->klass);
			} else if ((cmethod->iflags & METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL) && direct_icalls_enabled (cfg, cmethod)) {
				direct_icall = TRUE;
			} else if (fsig->pinvoke) {
				if (cmethod->flags & METHOD_ATTRIBUTE_PINVOKE_IMPL) {
					/*
					 * Avoid calling mono_marshal_get_native_wrapper () too early, it might call managed
					 * callbacks on netcore.
					 */
					fsig = mono_metadata_signature_dup_mempool (cfg->mempool, fsig);
					fsig->pinvoke = FALSE;
				} else {
					MonoMethod *wrapper = mono_marshal_get_native_wrapper (cmethod, TRUE, cfg->compile_aot);
					fsig = mono_method_signature_internal (wrapper);
				}
			} else if (constrained_class) {
			} else {
				fsig = mono_method_get_signature_checked (cmethod, image, token, generic_context, cfg->error);
				CHECK_CFG_ERROR;
			}

			if (cfg->llvm_only && !cfg->method->wrapper_type && (!cmethod || cmethod->is_inflated))
				cfg->signatures = g_slist_prepend_mempool (cfg->mempool, cfg->signatures, fsig);

			if (cfg->gsharedvt_min && mini_is_gsharedvt_variable_signature (fsig))
				GSHAREDVT_FAILURE (il_op);

			/* See code below */
			if (cmethod->klass == mono_defaults.monitor_class && !strcmp (cmethod->name, "Enter") && mono_method_signature_internal (cmethod)->param_count == 1) {
				MonoBasicBlock *tbb;

				GET_BBLOCK (cfg, tbb, next_ip);
				if (tbb->try_start && MONO_REGION_FLAGS(tbb->region) == MONO_EXCEPTION_CLAUSE_FINALLY) {
					/*
					 * We want to extend the try block to cover the call, but we can't do it if the
					 * call is made directly since its followed by an exception check.
					 */
					direct_icall = FALSE;
				}
			}

			mono_save_token_info (cfg, image, token, cil_method);

			if (!(seq_point_locs && mono_bitset_test_fast (seq_point_locs, next_ip - header->code)))
				need_seq_point = TRUE;

			/* Don't support calls made using type arguments for now */
			/*
			  if (cfg->gsharedvt) {
			  if (mini_is_gsharedvt_signature (fsig))
			  GSHAREDVT_FAILURE (il_op);
			  }
			*/

			if (cmethod->string_ctor && method->wrapper_type != MONO_WRAPPER_RUNTIME_INVOKE)
				g_assert_not_reached ();

			n = fsig->param_count + fsig->hasthis;

			if (!cfg->gshared && mono_class_is_gtd (cmethod->klass))
				UNVERIFIED;

			if (!cfg->gshared)
				g_assertf (!mono_method_check_context_used (cmethod), "cmethod is %s", mono_method_get_full_name (cmethod));

			CHECK_STACK (n);

			//g_assert (!virtual_ || fsig->hasthis);

			sp -= n;

			if (virtual_ && cmethod && sp [0] && sp [0]->opcode == OP_TYPED_OBJREF) {
				error_init_reuse (error);
				MonoMethod *new_cmethod = mono_class_get_virtual_method (sp [0]->klass, cmethod, error);
				if (is_ok (error)) {
					cmethod = new_cmethod;
					virtual_ = FALSE;
				} else {
					mono_error_cleanup (error);
				}
			}

			if (cmethod && method_does_not_return (cmethod)) {
				cfg->cbb->out_of_line = TRUE;
				noreturn = TRUE;
			}

			cdata.method = method;
			cdata.inst_tailcall = inst_tailcall;

			/*
			 * We have the `constrained.' prefix opcode.
			 */
			if (constrained_class) {
				ins = handle_constrained_call (cfg, cmethod, fsig, constrained_class, sp, &cdata, &cmethod, &virtual_, &emit_widen);
				CHECK_CFG_EXCEPTION;
				if (!gshared_static_virtual)
					constrained_class = NULL;
				if (ins)
					goto call_end;
			}

			for (int i = 0; i < fsig->param_count; ++i)
				sp [i + fsig->hasthis] = convert_value (cfg, fsig->params [i], sp [i + fsig->hasthis]);

			if (check_call_signature (cfg, fsig, sp)) {
				if (break_on_unverified ())
					check_call_signature (cfg, fsig, sp); // Again, step through it.
				UNVERIFIED;
			}

			if ((m_class_get_parent (cmethod->klass) == mono_defaults.multicastdelegate_class) && !strcmp (cmethod->name, "Invoke"))
				delegate_invoke = TRUE;

			/*
			 * Implement a workaround for the inherent races involved in locking:
			 * Monitor.Enter ()
			 * try {
			 * } finally {
			 *    Monitor.Exit ()
			 * }
			 * If a thread abort happens between the call to Monitor.Enter () and the start of the
			 * try block, the Exit () won't be executed, see:
			 * http://www.bluebytesoftware.com/blog/2007/01/30/MonitorEnterThreadAbortsAndOrphanedLocks.aspx
			 * To work around this, we extend such try blocks to include the last x bytes
			 * of the Monitor.Enter () call.
			 */
			if (cmethod->klass == mono_defaults.monitor_class && !strcmp (cmethod->name, "Enter") && mono_method_signature_internal (cmethod)->param_count == 1) {
				MonoBasicBlock *tbb;

				GET_BBLOCK (cfg, tbb, next_ip);
				/*
				 * Only extend try blocks with a finally, to avoid catching exceptions thrown
				 * from Monitor.Enter like ArgumentNullException.
				 */
				if (tbb->try_start && MONO_REGION_FLAGS(tbb->region) == MONO_EXCEPTION_CLAUSE_FINALLY) {
					/* Mark this bblock as needing to be extended */
					tbb->extend_try_block = TRUE;
				}
			}

			/* Conversion to a JIT intrinsic */
			gboolean ins_type_initialized;
			if ((ins = mini_emit_inst_for_method (cfg, cmethod, fsig, sp, &ins_type_initialized))) {
				if (!MONO_TYPE_IS_VOID (fsig->ret)) {
					if (!ins_type_initialized)
						mini_type_to_eval_stack_type ((cfg), fsig->ret, ins);
					emit_widen = FALSE;
				}
				// FIXME This is only missed if in fact the intrinsic involves a call.
				if (inst_tailcall) // FIXME
					mono_tailcall_print ("missed tailcall intrins %s -> %s\n", method->name, cmethod->name);
				goto call_end;
			}
			CHECK_CFG_ERROR;

			/*
			 * If the callee is a shared method, then its static cctor
			 * might not get called after the call was patched.
			 */
			if (cfg->gshared && cmethod->klass != method->klass && mono_class_is_ginst (cmethod->klass) && mono_method_is_generic_sharable (cmethod, TRUE) && mono_class_needs_cctor_run (cmethod->klass, method)) {
				emit_class_init (cfg, cmethod->klass, FALSE);
				CHECK_TYPELOAD (cmethod->klass);
			}

#ifdef HOST_BROWSER
			/* MONO_WASM_JIT_INLINE_COLD_CALL: decided once, BEFORE any inline gate -- the gates have side effects (the S2
			 * gate's site state, the census) that a site we will not inline must not leave behind. */
			wj_cold = wj_cold_call_site (cfg, method, cmethod, ip);
			/*
			 * GUARDED DEVIRTUALIZED INLINING (MONO_WASM_JIT_GUARDED_INLINE).
			 *
			 * WHY THIS EXISTS. There is no inliner in this pipeline for virtual calls at all, and both
			 * gates are structural:
			 *
			 *  - V8 can never inline anything the wasm JIT emits. InliningTree candidates come from a
			 *    module's own call sites and an imported function has wire_byte_size_ == 0, so score()
			 *    is 0 (v8 src/wasm/inlining-tree.h:79-85). One method per module => every call is an
			 *    import or an indirect => permanently not inlinable.
			 *  - mono's own inliner refuses every callvirt: the gate just below admits a site only if it
			 *    is non-virtual, the target is non-virtual, or the target is FINAL -- and IKVM emits
			 *    callvirt for every non-final Java method.
			 *
			 * So the only inlining that happens today is the non-virtual remainder, and R118 measured
			 * exactly what that reaches: bodies +4.4%, calls per method +1.0%. It absorbs callees'
			 * bodies INCLUDING their call sites and removes nothing.
			 *
			 * What the missing pass is worth, measured on two other runtimes rather than argued:
			 * HotSpot -XX:-Inline is 1.205x stock, and MaxInlineSize=20 (mono's limit) is 1.132x, so
			 * 13.2 of those 20.5 points need a limit above 20. TeaVM ablated: devirt off +19.3%,
			 * inlining off +13.0%, and with BOTH off its emitted call_indirect count goes 35 -> 791 --
			 * the two passes are mutually redundant, so neither may be measured alone and called "the
			 * value of devirtualization".
			 *
			 * WE ALREADY HAVE THE PREDICTION HALF. Devirt prediction ships, and the predicted arm carries
			 * 39.2% of all executed dispatch with 25.0% of dispatch already a real `call rel32` (R203).
			 * What was missing is that a predicted arm emits a CALL rather than an inlined body.
			 *
			 * SOUNDNESS is the guard, and it is the same guard the emitter's arm already relies on: if
			 * the receiver's vtable is not the predicted one, control falls to an ordinary callvirt.
			 * Nothing depends on the prediction being right, so this needs no CHA, no class-hierarchy
			 * invalidation and no deoptimisation -- which is the whole reason it is buildable here at
			 * all (wasm has no OSR-out and no way to enumerate a frame's locals from outside the module,
			 * so an UNGUARDED devirtualization could never be invalidated for an in-flight activation).
			 *
			 * Baking the vtable pointer as a constant is cache-safe: a MonoVTable is process-wide, and
			 * the emitter's own predicted arm already bakes it. Modules are compiled once and broadcast,
			 * so what must never be baked is PER-THREAD state, which this is not.
			 *
			 * A SEPARATE size limit, not INLINE_LENGTH_LIMIT. R118 closed raising the GLOBAL limit on
			 * mechanism (+3.5-4.4% bodies, calls/method UP 1.0%, saturating by 60), and this reaches a
			 * population that limit could not: virtual sites, which the gate below refuses outright.
			 *
			 * KNOWN LIMIT ON DELIVERY, stated so it is not rediscovered as a surprise: most call-profile
			 * observations arrive AFTER the method is JITted, so a site's first compile often reads
			 * `no_rec` and this arm never fires there. Part of that was not timing at all (R310): a site
			 * from an inlined callee was looked up under the CALLER's record while the interpreter had
			 * filed it under the callee, and a caller's 12-site profile dropped every later callee for
			 * good. wj_gi_predict now asks the callee's record and the profile chains blocks, and a
			 * poly site whose receivers share one method is predicted behind a METHOD-identity guard
			 * (R311). The optional profile-driven re-emission (MONO_WASM_JIT_REEMIT) still ships 0.
			 */
			/*
			 * THE CENSUS RUNS WITH THE KNOB OFF, the emission does not. Everything down to the
			 * signature check is a PURE read -- a profile lookup and two pointer compares -- so
			 * MONO_WASM_JIT_STATS=1 alone sizes the addressable population and its refusal split
			 * without emitting a byte or touching metadata. That is the difference between "measure the
			 * mechanism, then decide" and spending a 9-minute build plus a 12-minute deploy to find out
			 * that `no_rec` refuses 90% of the sites.
			 *
			 * mono_method_check_inlining and the header fetch are deliberately BELOW the knob: both
			 * resolve metadata, and this repo's standing rule is that a metadata operation is never
			 * safe to ADD to a worker-side compile section however innocuous it looks. The inliner two
			 * blocks down already calls check_inlining on this compile path, so running it under the
			 * knob is no new exposure; running it for sites we have decided not to inline would be.
			 */
			if (cfg->compile_wasm && !gi_active && !wj_cold &&
			    (mono_wasm_jit_guarded_inline || G_UNLIKELY (mono_wasm_jit_stats)) &&
			    (cfg->opt & MONO_OPT_INLINE) && !inst_tailcall && !gshared_static_virtual &&
			    virtual_ && cmethod && (cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL) &&
			    !MONO_METHOD_IS_FINAL (cmethod) && fsig->hasthis && !cfg->gshared &&
			    cfg->wasm_jit_caller_imethod && !delegate_invoke) {
				extern int mono_wasm_jit_pred_mid;
				extern int mono_wasm_jit_mid_slot (MonoMethod *base);
				MonoVTable *gi_vt = NULL;
				MonoMethod *gi_target = NULL;
				guint32 gi_samples = 0;
				int gi_why = 0;
				/* R311: the vtable slot a method-identity guard tests, or < 0 for "vtable guard only". */
				int gi_mid_slot = mono_wasm_jit_pred_mid ? mono_wasm_jit_mid_slot (cmethod) : -1;

				/* MONO_WASM_JIT_RECV_CLASS: the receiver's known class, the method it holds for this call, and its slot */
				MonoClass *gi_rk = NULL;
				MonoMethod *gi_st = NULL;
				int gi_st_slot = -1;
				gboolean gi_recv = FALSE;   /* this site's prediction is the static one */
				gboolean gi_widened = FALSE;   /* ... or the profile's, with the static slot guard behind its vtable */
				gboolean gi_idhash = FALSE;   /* ... or System.Object's own method (MONO_WASM_JIT_IDHASH) */
				int gi_profcha_slot = -1;   /* S3 & 16 took this site: the base's vtable slot, for RECV_CLASS & 8's verify */
				cfg->wasm_site_base = NULL;
				if (mono_wasm_jit_recv_class && cfg->wasm_jit_tier >= 2 && (gi_rk = wj_recv_arg_class (cfg, sp [0]))) {
					wj_gi_count (WJC_RECV_SITE);
					gi_st = wj_recv_static_target (gi_rk, cmethod, &gi_st_slot);
					if (!gi_st)
						wj_gi_count (WJC_RECV_UNRESOLVED);
				}

				wj_gi_count (WJC_GI_SITE);
				gboolean gi_pred = wj_gi_predict (cfg, method, cmethod, gi_mid_slot,
				                                  &gi_vt, &gi_target, &gi_samples, &gi_why);
				if (gi_pred && gi_rk && (mono_wasm_jit_recv_class & 4) && gi_target &&
				    !mono_wasm_jit_recv_compatible (gi_rk, gi_target)) {
					/* the record names a receiver this site cannot have (an inlinee's record is every caller's) */
					gi_pred = FALSE;
					gi_why = 3;
					wj_gi_static = FALSE;
					wj_gi_pred_im = NULL;
					wj_gi_count (WJC_RECV_FILTERED);
				}
				/* R411: copied now -- arm 1's inline_method runs nested predictions that overwrite the TLS */
				gpointer gi_pred_im = wj_gi_pred_im;
				gint32 *gi_cha = NULL;   /* plan2x S3: a CHA target's guard word */
				{ extern int mono_wasm_jit_s3;
				  extern gint32 *mono_wasm_jit_cha_final_word (MonoMethod *m, gboolean *candidate);
				  gboolean gi_cand = FALSE;
				  gboolean s3_tier_ok = !(mono_wasm_jit_s3 & 8) || cfg->wasm_jit_tier >= 2;   /* S3 & 8: tier 2 only */
				  if (!gi_pred && (mono_wasm_jit_s3 & 1) && s3_tier_ok) {
					gi_cha = mono_wasm_jit_cha_final_word (cmethod, &gi_cand);
					if (gi_cha) {
						gi_pred = TRUE; gi_target = cmethod; gi_vt = NULL; gi_mid_slot = -1;
						wj_gi_count (WJC_S3_GI_PRED);
					} else if (gi_cand) {
						extern void mono_wasm_jit_cha_rta_site (MonoMethod *m, int kind);
						wj_gi_count (WJC_S3_GI_OVERRIDDEN);
						if (cfg->wasm_jit_tier >= 2)
							mono_wasm_jit_cha_rta_site (cmethod, 0);   /* MONO_WASM_JIT_CHA_RTA, a census */
					}
				  } else if (gi_pred && wj_gi_static && gi_target == cmethod && (mono_wasm_jit_s3 & 1) && s3_tier_ok) {
					/* R329's static prediction names the base behind the method-identity guard (vtable -> klass ->
					 * vtable [slot], three dependent loads); while nothing overrides the base, one load answers it. */
					gi_cha = mono_wasm_jit_cha_final_word (cmethod, &gi_cand);
					if (gi_cha) {
						gi_vt = NULL; gi_mid_slot = -1;
						wj_gi_count (WJC_S3_GI_STATIC);
					}
				  }
				  /* MONO_WASM_JIT_RECV_CLASS & 1. The receiver's class holds gi_st for this call, and (as HotSpot's CHA step
				   * asks) nothing loaded overrides it, so a receiver of that class dispatches there: that beats any record
				   * naming another target, which an inlinee's shared record does. A class-virtual site then needs only the
				   * CHA word (S3's guard, on the class's method instead of the base); an interface site gets the
				   * slot-identity guard, behind the profiled vtable when the record agrees on the target. An overridden
				   * gi_st is left to the profile. Not after S3's own CHA prediction, which is already exact. */
				  if (gi_st && (mono_wasm_jit_recv_class & 1) && !gi_cha) {
					extern gboolean mono_wasm_jit_cha_final (MonoMethod *m, gboolean *candidate);
					gboolean st_cand = FALSE;
					/* ask without taking the guard word: only the class-virtual S3 arm below bakes it (a word taken for a
					 * question flags its record, and its later override rotates a shared shard: review 2026-12-06) */
					if (!mono_wasm_jit_cha_final (gi_st, &st_cand)) {
						extern void mono_wasm_jit_cha_rta_site (MonoMethod *m, int kind);
						wj_gi_count (WJC_RECV_OVERRIDDEN);
						if (st_cand)
							mono_wasm_jit_cha_rta_site (gi_st, 2);   /* MONO_WASM_JIT_CHA_RTA, a census (RECV_CLASS sites are tier 2) */
					} else if (gi_pred && gi_vt && gi_target == gi_st) {
						if (gi_mid_slot < 0) {
							gi_mid_slot = gi_st_slot;
							gi_widened = TRUE;
							wj_gi_count (WJC_RECV_WIDENED);
						}
					} else {
						gi_pred = gi_recv = TRUE;
						gi_target = gi_st;
						gi_vt = NULL;
						gi_pred_im = NULL;
						wj_gi_pred_im = NULL;
						wj_gi_static = FALSE;
						if (!mono_class_is_interface (cmethod->klass) && (mono_wasm_jit_s3 & 1) && s3_tier_ok &&
						    (gi_cha = mono_wasm_jit_cha_final_word (gi_st, &st_cand))) {
							gi_mid_slot = -1;
						} else {
							gi_mid_slot = gi_st_slot;   /* overridden since the question too: the slot-identity guard */
						}
						wj_gi_count (WJC_RECV_GI_PRED);
					}
				  }
				  /* MONO_WASM_JIT_S3 & 16: a PROFILE prediction that names the base itself (a vtable or method-identity guard,
				   * both of which read the receiver's header first) takes the CHA word while nothing overrides the base: one
				   * load of a hot global instead of a load of a possibly cold receiver line (M11). */
				  if (gi_pred && !gi_cha && gi_target == cmethod && (gi_vt || gi_mid_slot >= 0) && (mono_wasm_jit_s3 & 17) == 17 &&
				      s3_tier_ok && !mono_class_is_interface (cmethod->klass)) {
					gboolean pc_cand = FALSE;
					gint32 *pc_word = mono_wasm_jit_cha_final_word (cmethod, &pc_cand);
					if (pc_word) {
						gi_cha = pc_word; gi_vt = NULL; gi_mid_slot = -1; gi_widened = FALSE;
						gi_profcha_slot = mono_wasm_jit_mid_slot (cmethod);
						wj_gi_count (WJC_S3_GI_PROF);
					} else if (pc_cand && cfg->wasm_jit_tier >= 2) {
						extern void mono_wasm_jit_cha_rta_site (MonoMethod *m, int kind);
						mono_wasm_jit_cha_rta_site (cmethod, 1);   /* MONO_WASM_JIT_CHA_RTA, a census */
					}
				  } }
				/* MONO_WASM_JIT_IDHASH (knob comment in mini-wasm.c): a site nothing above predicted that calls
				 * System.Object's GetHashCode (bit 1) or Equals(object) (bit 2) inlines Object's own body behind the
				 * method-identity guard on its slot; a receiver whose class overrides it fails the compare and takes
				 * the callvirt below. */
				if (!gi_pred && mono_wasm_jit_idhash && cfg->wasm_jit_tier >= 2 && cmethod->klass == mono_defaults.object_class &&
				    !cmethod->is_inflated &&
				    (((mono_wasm_jit_idhash & 1) && fsig->param_count == 0 && !strcmp (cmethod->name, "GetHashCode")) ||
				     ((mono_wasm_jit_idhash & 2) && fsig->param_count == 1 && !strcmp (cmethod->name, "Equals")))) {
					extern gint32 mono_wasm_jit_idhash_pred;
					int id_slot = mono_wasm_jit_mid_slot (cmethod);
					if (id_slot >= 0) {
						gi_pred = gi_idhash = TRUE;
						gi_target = cmethod;
						gi_vt = NULL;
						gi_mid_slot = id_slot;
						gi_why = 0;
						gi_pred_im = NULL;
						wj_gi_pred_im = NULL;
						wj_gi_static = FALSE;
						mono_atomic_inc_i32 (&mono_wasm_jit_idhash_pred);
					}
				}
				if (!gi_pred) {
					/* R406: an inlinee site with an InterpMethod files the INLINEE record's verdict ('1' no record, '2' cold,
					 * '3' poly); N/C/P are the root's, for root sites and inlinees without one. */
					wj_site_gi_note (cfg, ip, wj_gi_last_anc ? (wj_gi_last_anc == 22 ? '5' : '6')   /* R407 ancestor: cold / poly */
						: wj_gi_last_inl >= 11 ? (wj_gi_last_inl == 11 ? '1' : wj_gi_last_inl == 12 ? '2' : '3')
						: gi_why == 1 ? 'N' : gi_why == 2 ? 'C' : 'P');
					wj_gi_count (WJC_GI_REFUSED_PROF);
					if (cfg->wasm_jit_tier >= 2) {
						wj_gi_count (WJC_T2_GI_NOPRED);   /* R316c: the same refusal, tier-2 compiles only */
						cfg->wasm_jit_result.t2_nopred++;
						/* R316i: by the caller record's verdict (interp.c WJ_PRED_*: 1 no record, 2 cold, 3/4 poly) */
						wj_gi_count (gi_why == 1 ? WJC_T2_GI_NOREC : gi_why == 2 ? WJC_T2_GI_COLD : WJC_T2_GI_POLY);
						/* R316k: root site, or inlinee site and the inlinee record's verdict */
						wj_gi_count (wj_gi_last_inl < 0 ? WJC_T2_GI_SITE_ROOT : wj_gi_last_inl == 0 ? WJC_T2_GI_INL_NOIM :
						             wj_gi_last_inl == 11 ? WJC_T2_GI_INL_NOREC : wj_gi_last_inl == 12 ? WJC_T2_GI_INL_COLD :
						             WJC_T2_GI_INL_POLY);
						/* R316j: a "no record" whose canonical generation DOES have one is the split-profile case */
						if (gi_why == 1) {
							extern gpointer mono_interp_peek_imethod (MonoMethod *method);
							extern gboolean mono_wasm_jit_prof_has_site (gpointer caller, MonoMethod *base);
							gpointer canon = mono_interp_peek_imethod (cfg->method);
							if (canon && canon != cfg->wasm_jit_caller_imethod && mono_wasm_jit_prof_has_site (canon, cmethod))
								wj_gi_count (WJC_T2_GI_NOREC_CANON);
						}
					}
					if (G_UNLIKELY (mono_wasm_jit_stats))
						wj_gi_prof_census (cfg, method, cmethod, gi_why);
				} else if (gi_target == cfg->method) {
					/* Self-recursion: inline_method would recurse into the method being compiled. */
					wj_site_gi_note (cfg, ip, 'S');
					wj_gi_count (WJC_GI_REFUSED_SELF);
				} else if (m_class_is_valuetype (gi_target->klass)) {
					/* R376: a boxed receiver's valuetype override expects an UNBOXED `this`, and the inlined body
					 * would take the site's object reference instead. Counted as OTHER so the GI parts still sum. */
					wj_site_gi_note (cfg, ip, 'V');
					wj_gi_count (WJC_GI_REFUSED_OTHER);
					wj_gi_count (WJC_DEVIRT_VALUETYPE);
				} else if (cfg->wasm_jit_tier < 2 && wj_gi_refused_before (gi_target)) {
					/* (R316: a tier-2 compile has a bigger budget and lifted call gates, so a tier-1 refusal
					 * says nothing about it; the memo is bypassed there and not written from there.) */
					/* inline_method has already refused this callee at another site. Skip before emitting
					 * a guard we would then have to abandon; counted as OTHER so the parts still sum. */
					wj_site_gi_note (cfg, ip, 'B');
					wj_gi_count (WJC_GI_REFUSED_OTHER);
				} else if (!mono_metadata_signature_equal (mono_method_signature_internal (gi_target), fsig)) {
					/* The inlined body is substituted into THIS call's argument list, so the override's
					 * signature has to be the site's -- full equality, not an arity check: a covariant
					 * return or a differently-lowered parameter would silently mistype the merge var. */
					wj_site_gi_note (cfg, ip, 'G');
					wj_gi_count (WJC_GI_REFUSED_SIG);
				} else if (!mono_wasm_jit_guarded_inline) {
					/* Census only: the population is sized, and nothing below this point runs. */
					wj_site_gi_note (cfg, ip, 'X');
					wj_gi_count (WJC_GI_CANDIDATE);
				} else if ((cfg->wasm_gi_cha_site = (gi_cha != NULL)),
				           !mono_method_check_inlining_limit (cfg, gi_target,
				                                             cfg->wasm_gi_size > 0 ? cfg->wasm_gi_size : mono_wasm_jit_guarded_inline_size)) {
					/* ATTRIBUTE THE REFUSAL, do not lump it. check_inlining says no for at least seven
					 * distinct reasons (EH clauses, NOINLINING, SYNCHRONIZED, gsharedvt, depth, size,
					 * cctor-needs-context), and a single bucket covering all of them is the "a counter
					 * reachable two ways is not a diagnosis" trap this tree has paid for four times. The
					 * two that matter are separable for free -- the header summary is the same one
					 * check_inlining just read, so it is cached.
					 *
					 * CLAUSES is expected to dominate and is the structural ceiling on this whole pass:
					 * Java is EH-dense and mono refuses to inline ANY method carrying a try/catch. SIZE
					 * is the one a knob can move. OTHER is everything else, and it existing at all is
					 * what stops the first two from quietly absorbing a cause nobody named. */
					/* the size the gate above tested: tier 2's cap (T2_GI_SIZE) where set, else GUARDED_INLINE_SIZE */
					int gi_limit = cfg->wasm_gi_size > 0 ? cfg->wasm_gi_size : mono_wasm_jit_guarded_inline_size;
					if (G_UNLIKELY (cfg->verbose_level > 2)) {
						/* for MONO_VERBOSE_METHOD roots: the gate's own reason (WJ_T2R_WHY; NULL = the size test) */
						MonoMethodHeaderSummary gi_vhs;
						printf ("GI REFUSED %s -> %s: %s (IL %d, limit %d)\n", mono_method_full_name (cfg->method, TRUE),
							mono_method_full_name (gi_target, TRUE), cfg->wasm_t2r_why ? cfg->wasm_t2r_why : "size",
							mono_method_get_header_summary (gi_target, &gi_vhs) ? (int) gi_vhs.code_size : -1,
							gi_limit);
					}
					{   /* W3 census: which check_inlining refusal (the header summary is the one it just read) */
						extern int mono_wasm_jit_site_count;
						if (G_UNLIKELY (mono_wasm_jit_site_count)) {
							MonoMethodHeaderSummary gi_hs2;
							wj_site_gi_note (cfg, ip, !mono_method_get_header_summary (gi_target, &gi_hs2) ? 'O'
								: gi_hs2.has_clauses ? 'E' : (int) gi_hs2.code_size >= gi_limit ? 'Z' : 'O');
						}
					}
					if (G_UNLIKELY (mono_wasm_jit_stats)) {
						MonoMethodHeaderSummary gi_hs;
						if (!mono_method_get_header_summary (gi_target, &gi_hs))
							mono_wasm_jit_count (WJC_GI_REFUSED_OTHER);
						else if (gi_hs.has_clauses)
							mono_wasm_jit_count (WJC_GI_REFUSED_CLAUSES);
						else if ((int) gi_hs.code_size >= gi_limit)
							mono_wasm_jit_count (WJC_GI_REFUSED_SIZE);
						else
							mono_wasm_jit_count (WJC_GI_REFUSED_OTHER);
					}
				} else {
					MonoInst *gi_this = sp [0];
					MonoInst *gi_hot;
					MonoInst **gi_sp = (MonoInst **) g_alloca (sizeof (MonoInst *) * (gsize) (n > 0 ? n : 1));
					int gi_vtreg, gi_costs;
					gboolean gi_empty = FALSE;

					/* THE SIZE GATE MOVED INTO mono_method_check_inlining_limit ABOVE, and a post-hoc cap
					 * here was WORTHLESS: that function applies the global INLINE_LENGTH_LIMIT (20)
					 * itself, so every candidate reaching a second cap was already under 20 bytes. It
					 * measured `size` refusals of exactly 0 over 16,110 sites -- a cap that can only ever
					 * make an existing cap smaller is decoration, not a knob. WJC_GI_REFUSED_SIZE is now
					 * folded into REFUSED_CLAUSES's bucket (both are check_inlining saying no); read the
					 * two together as "check_inlining refused". */
					wj_gi_count (WJC_GI_ADMITTED);

					NEW_BBLOCK (cfg, gi_fallback_bb);
					NEW_BBLOCK (cfg, gi_end_bb);
					gi_cm_miss_bb = NULL;
					/* Merge the two arms through a LOCAL, not a raw vreg move: the return may be a
					 * vtype, a long or a float, and a temp store/load handles every one of those the
					 * same way the rest of this file's diamonds do. */
					if (!MONO_TYPE_IS_VOID (fsig->ret))
						gi_ret_var = mono_compile_create_var (cfg, fsig->ret, OP_LOCAL);

					/* `this` is dereferenced here whether or not the guard matches, which is exactly
					 * what the ordinary callvirt does one step later -- so this introduces no new null
					 * deref. MONO_EMIT_NEW_LOAD_MEMBASE_FAULT marks it as the faulting access. */
					gi_vtreg = alloc_preg (cfg);
					if (gi_cha && mono_wasm_jit_cha_novt && !(mono_wasm_jit_recv_class & 8)) {
						/* MONO_WASM_JIT_CHA_NOVT: the CHA guard never reads the vtable (only the verify does, off
						 * here), so null-check without touching the header line */
						MONO_EMIT_NULL_CHECK (cfg, gi_this->dreg, TRUE);   /* an explicit compare whatever explicit_null_checks says */
					} else
					MONO_EMIT_NEW_LOAD_MEMBASE_FAULT (cfg, gi_vtreg, gi_this->dreg,
					                                  MONO_STRUCT_OFFSET (MonoObject, vtable));
					/* COMPARE_IMM against the baked vtable, the same form the non-AOT array-store check
					 * uses -- one fewer register than materialising a PCONST, and this is a runtime JIT
					 * so compile_aot is never set on this path. */
					/* MONO_WASM_JIT_RECV_CLASS & 8, the verify mode: on the path a static-class guard has just let
					 * through, check what the guard assumed -- the receiver's class IS gi_rk or below it, and (with_slot:
					 * a CHA guard tested no receiver at all) its vtable holds gi_target in the slot. A failure counts
					 * into mono_wasm_jit_recv_wrong, which must read 0, and takes the fallback, so a verify run stays
					 * correct whatever it finds. Costs seven loads a guarded dispatch: an instrument, never a default. */
#define WJ_RECV_VERIFY(with_slot) do { \
						extern gint32 mono_wasm_jit_recv_wrong; \
						extern int mono_wasm_jit_class_vtable_off (void); \
						MonoBasicBlock *_wbb, *_okbb; \
						/* bit 16, the verify's negative control: test against a class no receiver here is (tests only) */ \
						MonoClass *_vkc = (mono_wasm_jit_recv_class & 16) ? mono_defaults.exception_class : gi_rk; \
						int _vk = alloc_preg (cfg), _vd = alloc_ireg (cfg), _vs = alloc_preg (cfg), _ve = alloc_preg (cfg); \
						int _va = alloc_preg (cfg), _vc = alloc_ireg (cfg); \
						NEW_BBLOCK (cfg, _wbb); NEW_BBLOCK (cfg, _okbb); \
						MONO_EMIT_NEW_LOAD_MEMBASE (cfg, _vk, gi_vtreg, MONO_STRUCT_OFFSET (MonoVTable, klass)); \
						MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU2_MEMBASE, _vd, _vk, GINTPTR_TO_TMREG (m_class_offsetof_idepth ())); \
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, _vd, m_class_get_idepth (_vkc)); \
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBLT_UN, _wbb); \
						MONO_EMIT_NEW_LOAD_MEMBASE (cfg, _vs, _vk, GINTPTR_TO_TMREG (m_class_offsetof_supertypes ())); \
						MONO_EMIT_NEW_LOAD_MEMBASE (cfg, _ve, _vs, (m_class_get_idepth (_vkc) - 1) * TARGET_SIZEOF_VOID_P); \
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, _ve, (gssize) WJ_NAMED (cfg, _vkc, WJ_SYM_CLASS, _vkc)); \
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, _wbb); \
						if (with_slot) { \
							int _vmv = alloc_preg (cfg), _vm = alloc_preg (cfg); \
							MONO_EMIT_NEW_LOAD_MEMBASE (cfg, _vmv, _vk, mono_wasm_jit_class_vtable_off ()); \
							MONO_EMIT_NEW_LOAD_MEMBASE (cfg, _vm, _vmv, gi_st_slot * TARGET_SIZEOF_VOID_P); \
							MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, _vm, (gssize) WJ_NAMED (cfg, gi_target, WJ_SYM_METHOD, gi_target)); \
							MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, _wbb); \
						} \
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, _okbb); \
						MONO_START_BB (cfg, _wbb); \
						MONO_EMIT_NEW_PCONST (cfg, _va, &mono_wasm_jit_recv_wrong); \
						MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, _vc, _va, 0); \
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IADD_IMM, _vc, _vc, 1); \
						MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI4_MEMBASE_REG, _va, 0, _vc); \
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_fallback_bb); \
						MONO_START_BB (cfg, _okbb); \
					} while (0)
					if (gi_cha) {
						/* plan2x S3: CHA GUARD -- one load of the base's word; the vtable load above stays as the
						 * null check. */
						int gi_areg = alloc_preg (cfg), gi_wreg = alloc_ireg (cfg);
						/* MONO_WASM_JIT_CHA_TRUST (an instrument, mini-wasm.c): 3 is 1 in a body without EH clauses and 0 in one with;
						 * 4 builds 0's IR and has the emitter read each guard word as 0 (cfg->wasm_cha_zero); 5 builds 0's IR and has
						 * the emitter trap in each guard's miss block (cfg->wasm_cha_trap) */
						int gi_trust = mono_wasm_jit_cha_trust == 3 ? (cfg->header->num_clauses ? 0 : 1)
							: mono_wasm_jit_cha_trust >= 4 ? 0 : mono_wasm_jit_cha_trust;
						/* MONO_WASM_JIT_CHA_MISS_MID & 1 (mini-wasm.c): a set word sends the receiver to the method-identity
						 * check below, not straight to the callvirt. Every CHA target here is a class-virtual base's slot
						 * occupant (S3 & 1 and & 16: the base itself; RECV_CLASS & 1: the known class's method, in the
						 * base's slot), so klass->vtable [base slot] == gi_target is exactly "this receiver dispatches to
						 * the inlined body". */
						int gi_cm_slot = ((mono_wasm_jit_cha_miss_mid & 1) && gi_trust == 0) ? mono_wasm_jit_mid_slot (cmethod) : -1;
						/* CHA_MISS_MID & 2: first the guarded method's OWN word (gi_cha is its shard's under CHA_SHARED): 0
						 * means no loaded class overrides it, so a set shard word was another method's flip and the body is
						 * right for every receiver -- one constant-address load instead of the receiver's header chain. The
						 * guard was taken for gi_st under RECV_CLASS (the one place gi_recv and gi_cha are both set), else
						 * for cmethod. With per-method words the guard already read that word. */
						gint32 *gi_cm_own = ((mono_wasm_jit_cha_miss_mid & 2) && gi_trust == 0)
							? mono_class_cha_word (gi_recv ? gi_st : cmethod) : NULL;
						MonoBasicBlock *gi_cm_bb = NULL, *gi_cm_hot = NULL;
						if (gi_cm_own == gi_cha)
							gi_cm_own = NULL;
						if ((gi_cm_slot >= 0 || gi_cm_own) && gi_target) {
							NEW_BBLOCK (cfg, gi_cm_bb);
							NEW_BBLOCK (cfg, gi_cm_hot);
							gi_cm_miss_bb = gi_cm_bb;
						}
						if (gi_trust != 1) {   /* MONO_WASM_JIT_CHA_TRUST: an instrument (mini-wasm.c) */
						MonoBasicBlock *gi_cha_miss = gi_cm_bb ? gi_cm_bb : gi_fallback_bb;
						if (gi_trust == 2) {
							/* 2: the guard stays and a miss falls into the inlined body (OP_NOT_REACHED emits nothing in the wasm
							 * emitter); the fallback callvirt leaves the method */
							MonoBasicBlock *gi_cont;
							NEW_BBLOCK (cfg, gi_cha_miss);
							NEW_BBLOCK (cfg, gi_cont);
							MONO_EMIT_NEW_PCONST (cfg, gi_areg, WJ_NAMED (cfg, gi_cha, WJ_SYM_CHA, gi_target));
							MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, gi_wreg, gi_areg, 0);
							if (G_UNLIKELY (mono_wasm_jit_cha_census))
								cfg->wasm_cha_guards = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_guards, cfg->cbb->last_ins);
							MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, gi_wreg, 0);
							MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBNE_UN, gi_cha_miss);
							MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_cont);
							MONO_START_BB (cfg, gi_cha_miss);
							gi_cha_miss->out_of_line = TRUE;
							MONO_EMIT_NEW_UNALU (cfg, OP_NOT_REACHED, -1, -1);
							MONO_START_BB (cfg, gi_cont);
						} else {
						/* CHA_TRUST=5: a guard with a miss block of its own reads a word nothing ever sets (the check's cost on
						 * one hot line, as the shard words are) and its miss block traps; reading the real word, build86 / 87
						 * trapped at mctick's server-start flip or covered only the compiles after it (5,256 of ~13 k guards,
						 * the world-load tier 2 left out) */
						gboolean gi_trap = G_UNLIKELY (mono_wasm_jit_cha_trust == 5) && gi_cm_bb;
						if (G_UNLIKELY (mono_wasm_jit_cha_trust == 5) && !gi_cm_bb)
							mono_atomic_inc_i32 (&mono_wasm_jit_cha_trap_n [1]);
						/* CHA_DEOPT=4 to 7 (instruments, mini-wasm.c): a guard U would split on reads the never-set word too, so no
						 * activation deopts and G is code only (6, 7: there is no G) */
						gboolean gi_never = G_UNLIKELY (mono_wasm_jit_cha_deopt >= 4) && mono_wasm_jit_cha_trust == 0 && gi_cm_bb &&
							!cfg->header->num_clauses;
						MONO_EMIT_NEW_PCONST (cfg, gi_areg, (gi_trap || gi_never) ? (gpointer) &mono_wasm_jit_cha_never_word : WJ_NAMED (cfg, gi_cha, WJ_SYM_CHA, gi_target));
						WJ_ASSUME (cfg, WJ_ASSUME_CHA, gi_target, (gint64) (gsize) gi_cha);
						MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, gi_wreg, gi_areg, 0);
						MonoInst *gi_wload = cfg->cbb->last_ins;   /* the word load (CHA_DEOPT's positive control) */
						if (G_UNLIKELY (mono_wasm_jit_cha_trust == 4))
							cfg->wasm_cha_zero = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_zero, cfg->cbb->last_ins);
						/* MONO_WASM_JIT_CHA_DEP (mini-wasm.c): a guard on a real word, which the guard-free body U reads as 0 */
						if (G_UNLIKELY (cfg->wasm_cha_dep_word != NULL) && !gi_trap && !gi_never) {
							cfg->wasm_cha_dzero = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_dzero, gi_wload);
							/* the guard's word is gi_target's (or its shard's): a flip of gi_target sets this compile's word */
							mono_class_cha_dep_register (gi_target, cfg->wasm_cha_dep_word);
						}
						if (G_UNLIKELY (mono_wasm_jit_cha_census))
							cfg->wasm_cha_guards = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_guards, cfg->cbb->last_ins);
						if (G_UNLIKELY (mono_wasm_jit_cha_census & 2)) {
							/* the receiver's fact; the own word is the one an entry check would read (CHA_MISS_MID & 2's choice) */
							gpointer *rt = (gpointer *) mono_mempool_alloc (cfg->mempool, 3 * sizeof (gpointer));
							rt [0] = cfg->cbb->last_ins;
							rt [1] = mono_class_cha_word (gi_recv ? gi_st : cmethod);
							rt [2] = GINT_TO_POINTER (wj_vfact_get (cfg, gi_this->dreg));
							cfg->wasm_cha_recv = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_recv, rt);
						}
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, gi_wreg, 0);
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBNE_UN, gi_cha_miss);
						if (gi_trap)
							cfg->wasm_cha_trap = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_trap, gi_cm_bb);
						/* MONO_WASM_JIT_CHA_DEOPT (mini-wasm.c): the miss block becomes U's deopt stub. The emitter decides
						 * whether the body splits (EH, lazy frame); here only what the guard itself needs: a miss block of
						 * its own and a word still 0 (a set one would deopt every activation). The load is recorded for the
						 * positive control (3), which has U read it as set. */
						if (G_UNLIKELY (mono_wasm_jit_cha_deopt) && mono_wasm_jit_cha_trust == 0 && gi_cm_bb &&
						    (gi_never || !*(volatile gint32 *) gi_cha) && !cfg->header->num_clauses) {
							cfg->wasm_cha_deopt = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_deopt, gi_cm_bb);
							cfg->wasm_cha_dload = g_slist_prepend_mempool (cfg->mempool, cfg->wasm_cha_dload, gi_wload);
						}
						}
						} else {
							cfg->wasm_cha_elided++;   /* CHA_TRUST=1 dropped this guard (MONO_WASM_JIT_CHA_DEPCHK's body test) */
							if (mono_wasm_jit_cha_depchk & 4) {
								/* ... & 4: mark the site for the emitter's check placement (wj_dep_plan); emits nothing */
								extern const char mono_wasm_jit_cha_elide_tag [];
								MonoInst *mk;
								MONO_INST_NEW (cfg, mk, OP_DUMMY_USE);
								mk->sreg1 = gi_this->dreg;
								mk->inst_p1 = (gpointer) mono_wasm_jit_cha_elide_tag;
								MONO_ADD_INS (cfg->cbb, mk);
							}
						}
						if (gi_cm_bb) {
							/* the word read 0: straight to the body; set: gi_cm_bb -- the method's own word (& 2), then the slot
							 * check (& 1) -- then the body or the callvirt */
							MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_cm_hot);
							MONO_START_BB (cfg, gi_cm_bb);
							/* MONO_WASM_JIT_CHA_RETIRED (mini-wasm.c): the own word's 0 goes through gi_cm_ret, which asks once
							 * for this body's re-emission (the emitter lowers its marker), then to the body */
							MonoBasicBlock *gi_cm_ret = NULL;
							if (gi_cm_own) {
								int cm_oa = alloc_preg (cfg), cm_ow = alloc_ireg (cfg);
								if (G_UNLIKELY (mono_wasm_jit_cha_retired) && cfg->wasm_jit_caller_imethod) {
									NEW_BBLOCK (cfg, gi_cm_ret);
									gi_cm_ret->wasm_cold = 1;
								}
								MONO_EMIT_NEW_PCONST (cfg, cm_oa, WJ_NAMED (cfg, gi_cm_own, WJ_SYM_CHA_OWN, gi_target));
								MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, cm_ow, cm_oa, 0);
								MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, cm_ow, 0);
								MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBEQ, gi_cm_ret ? gi_cm_ret : gi_cm_hot);
							}
							if (gi_cm_slot < 0) {
								MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_fallback_bb);
							} else {
							int cm_vt = alloc_preg (cfg), cm_k = alloc_preg (cfg), cm_mv = alloc_preg (cfg), cm_m = alloc_preg (cfg);
							/* `this` is null-checked above (CHA_NOVT's compare or the faulting vtable load) */
							MONO_EMIT_NEW_LOAD_MEMBASE (cfg, cm_vt, gi_this->dreg, MONO_STRUCT_OFFSET (MonoObject, vtable));
							{ int moff = 0;
#ifdef HOST_BROWSER
							  extern int mono_wasm_class_record_methods_off (void);
							  moff = mono_wasm_class_record_methods_off ();   /* CLASS_RECORD & 32, as the R311 guard below */
#endif
							  if (moff) {
								MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PADD_IMM, cm_k, cm_vt, moff);
								MONO_EMIT_NEW_LOAD_MEMBASE (cfg, cm_mv, cm_k, 0);
							  } else {
								extern int mono_wasm_jit_class_vtable_off (void);
								MONO_EMIT_NEW_LOAD_MEMBASE (cfg, cm_k, cm_vt, MONO_STRUCT_OFFSET (MonoVTable, klass));
								MONO_EMIT_NEW_LOAD_MEMBASE (cfg, cm_mv, cm_k, mono_wasm_jit_class_vtable_off ());
							  } }
							MONO_EMIT_NEW_LOAD_MEMBASE (cfg, cm_m, cm_mv, gi_cm_slot * TARGET_SIZEOF_VOID_P);
							MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, cm_m, (gssize) WJ_NAMED (cfg, gi_target, WJ_SYM_METHOD, gi_target));
							MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, gi_fallback_bb);
							if (G_UNLIKELY (mono_wasm_jit_stats)) {   /* a receiver the slot check sent to the body */
								extern gint32 mono_wasm_jit_cha_rescued;
								int cm_ca = alloc_preg (cfg), cm_cv = alloc_ireg (cfg);
								MONO_EMIT_NEW_PCONST (cfg, cm_ca, &mono_wasm_jit_cha_rescued);
								MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, cm_cv, cm_ca, 0);
								MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IADD_IMM, cm_cv, cm_cv, 1);
								MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI4_MEMBASE_REG, cm_ca, 0, cm_cv);
							}
							}
							if (gi_cm_ret) {
								extern const char mono_wasm_jit_cha_retired_tag [];
								MonoInst *mk;
								if (gi_cm_slot >= 0)   /* the slot check's pass skips the request */
									MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_cm_hot);
								MONO_START_BB (cfg, gi_cm_ret);
								MONO_INST_NEW (cfg, mk, OP_DUMMY_USE);
								mk->sreg1 = gi_this->dreg;
								mk->inst_p1 = (gpointer) mono_wasm_jit_cha_retired_tag;
								MONO_ADD_INS (cfg->cbb, mk);
							}
							MONO_START_BB (cfg, gi_cm_hot);
							wj_gi_count (WJC_S3_GI_MISSMID);
						}
						if (gi_recv && (mono_wasm_jit_recv_class & 8))
							WJ_RECV_VERIFY (TRUE);
						else if (gi_profcha_slot >= 0 && (mono_wasm_jit_recv_class & 8)) {
							/* S3 & 16's site: the receiver is the base's class or below and its slot holds the base */
							MonoClass *pv_rk = gi_rk; int pv_slot = gi_st_slot;
							gi_rk = cmethod->klass; gi_st_slot = gi_profcha_slot;
							WJ_RECV_VERIFY (TRUE);
							gi_rk = pv_rk; gi_st_slot = pv_slot;
						}
					} else if (gi_mid_slot >= 0) {
						/* R311 METHOD-IDENTITY GUARD. The predicted receiver still pays one compare; any
						 * other receiver whose class holds gi_target in the same vtable slot -- i.e.
						 * inherits it -- takes the inlined body too, instead of the callvirt. Sound under
						 * any later class loading: an override puts a different method in the slot and
						 * falls back. klass->vtable [slot] is exactly what the interpreter's
						 * get_virtual_method dispatches through for a class-virtual, non-generic method. */
						extern int mono_wasm_jit_class_vtable_off (void);
						MonoBasicBlock *gi_hot_bb;
						int gi_kreg = alloc_preg (cfg), gi_mvreg = alloc_preg (cfg), gi_mreg = alloc_preg (cfg);
						NEW_BBLOCK (cfg, gi_hot_bb);
						if (gi_vt) {   /* R329: a static prediction has no receiver vtable to try first */
							MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, gi_vtreg, (gssize) WJ_NAMED (cfg, gi_vt, WJ_SYM_VTABLE, gi_vt));
							MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, gi_hot_bb);
						}
						{ int moff = 0;
#ifdef HOST_BROWSER
						  extern int mono_wasm_class_record_methods_off (void);
						  moff = mono_wasm_class_record_methods_off ();   /* CLASS_RECORD & 32 */
#endif
						  if (moff) {
							MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PADD_IMM, gi_kreg, gi_vtreg, moff);
							MONO_EMIT_NEW_LOAD_MEMBASE (cfg, gi_mvreg, gi_kreg, 0);
						  } else {
							MONO_EMIT_NEW_LOAD_MEMBASE (cfg, gi_kreg, gi_vtreg, MONO_STRUCT_OFFSET (MonoVTable, klass));
							MONO_EMIT_NEW_LOAD_MEMBASE (cfg, gi_mvreg, gi_kreg, mono_wasm_jit_class_vtable_off ());
						  } }
						MONO_EMIT_NEW_LOAD_MEMBASE (cfg, gi_mreg, gi_mvreg, gi_mid_slot * TARGET_SIZEOF_VOID_P);
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, gi_mreg, (gssize) WJ_NAMED (cfg, gi_target, WJ_SYM_METHOD, gi_target));
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, gi_fallback_bb);
						if ((gi_recv || gi_widened) && (mono_wasm_jit_recv_class & 8))
							WJ_RECV_VERIFY (FALSE);   /* the slot guard passed; the profiled vtable's own path skips this */
						MONO_START_BB (cfg, gi_hot_bb);
						wj_gi_count (WJC_MID_GI);
					} else {
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, gi_vtreg, (gssize) WJ_NAMED (cfg, gi_vt, WJ_SYM_VTABLE, gi_vt));
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, gi_fallback_bb);
					}

					{ extern int mono_wasm_jit_s2;
					  extern gint32 *mono_wasm_jit_s2_gi_hot_word (MonoCompile *cfg);
					  /* plan2x S2 & 4: count this tier-1 guarded inline's hot arm (the fallback call is counted by the
					   * emitter), so tier 2's GI gate sees the whole site */
					  gint32 *gi_hw = ((mono_wasm_jit_s2 & 5) == 5 && cfg->wasm_jit_tier < 2) ? mono_wasm_jit_s2_gi_hot_word (cfg) : NULL;
					  if (gi_hw) {
						int gi_har = alloc_preg (cfg), gi_hvr = alloc_ireg (cfg);
						MONO_EMIT_NEW_PCONST (cfg, gi_har, gi_hw);
						MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, gi_hvr, gi_har, 0);
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IADD_IMM, gi_hvr, gi_hvr, 1);
						MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI4_MEMBASE_REG, gi_har, 0, gi_hvr);
					  } }
					/* HOT ARM. inline_method consumes its `sp` and writes the result back through it,
					 * so it gets a COPY -- the fallback below needs the original argument list intact. */
					memcpy (gi_sp, sp, sizeof (MonoInst *) * (gsize) n);
					gi_costs = inline_method (cfg, gi_target, fsig, gi_sp, ip, cfg->real_offset,
					                          FALSE, &gi_empty);
#ifdef HOST_BROWSER
					{ extern int mono_wasm_jit_gi_late_retry;
					  /* S2: refused on COST (not aborted): the inlinee's nested inlines took it over the cap. Retry once
					   * with nesting off, from a fresh copy of the arguments; inline_method restores disable_inline to
					   * what it found, so this restores ours. */
					  if (!gi_costs && wj_inline_last_costs >= 0 && !cfg->disable_inline &&
					      (mono_wasm_jit_gi_late_retry == 2 || (mono_wasm_jit_gi_late_retry == 1 && cfg->wasm_jit_tier >= 2))) {
						memcpy (gi_sp, sp, sizeof (MonoInst *) * (gsize) n);
						cfg->disable_inline = TRUE;
						gi_costs = inline_method (cfg, gi_target, fsig, gi_sp, ip, cfg->real_offset, FALSE, &gi_empty);
						cfg->disable_inline = FALSE;
						wj_gi_count (gi_costs ? WJC_GI_LATE_RETRY_OK : WJC_GI_LATE_RETRY_FAIL);
					  } }
#endif
					if (!gi_costs) {
						/* Refused after the guard was emitted. There is no undo, so make the hot arm an
						 * unconditional branch to the fallback: correct, and mono_optimize_branches
						 * folds the empty block away. Counted, because "admitted" and "emitted" being
						 * different populations is exactly the accounting failure R215 cost a round to. */
						wj_gi_count (WJC_GI_REFUSED_LATE);
						wj_site_gi_note (cfg, ip, wj_inline_last_costs < 0 ? 'A' : 'L');   /* A aborted, L over the cost cap */
						if (cfg->wasm_jit_tier < 2)
							wj_gi_note_refused (gi_target);
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_fallback_bb);
						gi_ret_var = NULL;
						gi_active = TRUE;
						gi_late_refused = TRUE;
					} else {
						cfg->real_offset += 5;
						inline_costs += gi_costs;
						if (gi_ret_var) {
							MonoInst *gi_store;
							gi_hot = *gi_sp;
							EMIT_NEW_TEMPSTORE (cfg, gi_store, gi_ret_var->inst_c0, gi_hot);
						}
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_end_bb);
						gi_active = TRUE;
						/* plan v3 L8: the fallback is what the guard misses. Marked only here, where the inline landed: a
						 * late refusal above makes the fallback the only path. */
						gi_fallback_bb->wasm_cold = 1;
						if (gi_cha)
							gi_fallback_bb->wasm_cha_fb = 1;   /* MONO_WASM_JIT_CHA_FB_SLIM (mini-wasm.c) */
						/* CHA_MISS_MID: the guard's miss now lands in this block, so it carries the hint the fallback did.
						 * Without it every CHA guard loses its unlikely-branch hint: mctick +5.1% cycles on the N100's core
						 * (g22), level with it (g23) */
						if (gi_cm_miss_bb)
							gi_cm_miss_bb->wasm_cold = 1;
						mono_wasm_jit_count (WJC_GI_COLD_MARKED);
						wj_site_gi_note (cfg, ip, 'I');
						wj_gi_count (WJC_GI_EMITTED);
						if (gi_idhash) {
							extern gint32 mono_wasm_jit_idhash_emitted;
							mono_atomic_inc_i32 (&mono_wasm_jit_idhash_emitted);
						}
						if (gi_recv) {
							wj_gi_count (WJC_RECV_GI_EMITTED);
							gi_st = NULL;   /* the fallback's call is what the guard missed: no arm for the same target */
						}
						if (gi_cha)
							wj_gi_count (WJC_S3_GI_EMITTED);
						if (cfg->wasm_jit_tier >= 2) {
							wj_gi_count (WJC_T2_GI_EMITTED);
							cfg->wasm_jit_result.t2_gi++;
							if (wj_gi_static)
								wj_gi_count (WJC_T2_GI_STATIC_EMITTED);   /* R329: the action, not the decision */
						}
						if (G_UNLIKELY (mono_wasm_jit_stats))
							wj_gi_note_inlined (gi_target);
					}
					/* Everything the ordinary call emission does below now lands in the fallback. */
					MONO_START_BB (cfg, gi_fallback_bb);
					/* R411 (MONO_WASM_JIT_T2_GI_BIMORPHIC = the bar, in % of the site's observations; 0 = off): a SECOND
					 * guarded inline at the head of the fallback, for the next most frequent TARGET in the same record
					 * the first prediction came from. Same guard shapes as the first (receiver vtable, or method identity
					 * at a class-virtual site), same merge var, same join; what both guards miss falls to the callvirt.
					 * Tier 2 only; never behind a CHA or static prediction (no profile behind them) or a late refusal. */
					{
						extern int mono_wasm_jit_t2_gi_bimorphic;
						extern gboolean mono_wasm_jit_prof_predict_second (gpointer caller, MonoMethod *base, MonoMethod *skip_target,
							MonoVTable *skip_vt, gboolean by_target, MonoVTable **out_vt, MonoMethod **out_target, guint32 *out_pct);
						MonoVTable *gi2_vt = NULL;
						MonoMethod *gi2_target = NULL;
						guint32 gi2_pct = 0;
						if (mono_wasm_jit_t2_gi_bimorphic > 0 && cfg->wasm_jit_tier >= 2 && !cfg->wasm_no_gi2 && !gi_late_refused && !gi_cha &&
						    gi_vt && gi_pred_im &&
						    mono_wasm_jit_prof_predict_second (gi_pred_im, cmethod, gi_mid_slot >= 0 ? gi_target : NULL,
						                                       gi_mid_slot >= 0 ? NULL : gi_vt, gi_mid_slot >= 0,
						                                       &gi2_vt, &gi2_target, &gi2_pct)) {
							wj_gi_count (WJC_T2_GI2_CANDIDATE);
							if (gi2_pct >= (guint32) mono_wasm_jit_t2_gi_bimorphic && gi2_target != cfg->method &&
							    !m_class_is_valuetype (gi2_target->klass) &&
							    mono_metadata_signature_equal (mono_method_signature_internal (gi2_target), fsig) &&
							    mono_method_check_inlining_limit (cfg, gi2_target,
							        cfg->wasm_gi_size > 0 ? cfg->wasm_gi_size : mono_wasm_jit_guarded_inline_size)) {
								MonoBasicBlock *gi2_fallback_bb, *gi2_hot_bb;
								gboolean gi2_empty = FALSE;
								int gi2_costs;
								NEW_BBLOCK (cfg, gi2_fallback_bb);
								NEW_BBLOCK (cfg, gi2_hot_bb);
								MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, gi_vtreg, (gssize) WJ_NAMED (cfg, gi2_vt, WJ_SYM_VTABLE, gi2_vt));
								if (gi_mid_slot >= 0) {
									extern int mono_wasm_jit_class_vtable_off (void);
									int k2 = alloc_preg (cfg), mv2 = alloc_preg (cfg), m2 = alloc_preg (cfg);
									MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, gi2_hot_bb);
									{ int moff2 = 0;
#ifdef HOST_BROWSER
									  extern int mono_wasm_class_record_methods_off (void);
									  moff2 = mono_wasm_class_record_methods_off ();
#endif
									  if (moff2) {
										MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PADD_IMM, k2, gi_vtreg, moff2);
										MONO_EMIT_NEW_LOAD_MEMBASE (cfg, mv2, k2, 0);
									  } else {
										MONO_EMIT_NEW_LOAD_MEMBASE (cfg, k2, gi_vtreg, MONO_STRUCT_OFFSET (MonoVTable, klass));
										MONO_EMIT_NEW_LOAD_MEMBASE (cfg, mv2, k2, mono_wasm_jit_class_vtable_off ());
									  } }
									MONO_EMIT_NEW_LOAD_MEMBASE (cfg, m2, mv2, gi_mid_slot * TARGET_SIZEOF_VOID_P);
									MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, m2, (gssize) WJ_NAMED (cfg, gi2_target, WJ_SYM_METHOD, gi2_target));
								}
								MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, gi2_fallback_bb);
								MONO_START_BB (cfg, gi2_hot_bb);
								memcpy (gi_sp, sp, sizeof (MonoInst *) * (gsize) n);
								gi2_costs = inline_method (cfg, gi2_target, fsig, gi_sp, ip, cfg->real_offset, FALSE, &gi2_empty);
								if (!gi2_costs) {
									/* refused after the guard: the hot arm becomes a branch to the fallback, as for arm 1 */
									wj_gi_count (WJC_T2_GI2_LATE);
									MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi2_fallback_bb);
								} else {
									cfg->real_offset += 5;
									inline_costs += gi2_costs;
									if (gi_ret_var) {
										MonoInst *gi2_store;
										EMIT_NEW_TEMPSTORE (cfg, gi2_store, gi_ret_var->inst_c0, *gi_sp);
									}
									MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, gi_end_bb);
									gi2_fallback_bb->wasm_cold = 1;   /* plan v3 L8, as for arm 1 */
									mono_wasm_jit_count (WJC_GI_COLD_MARKED);
									wj_gi_count (WJC_T2_GI2_EMITTED);
									cfg->wasm_gi2_n++;
									wj_site_gi_note (cfg, ip, 'J');
								}
								MONO_START_BB (cfg, gi2_fallback_bb);
							}
						}
					}
				}
				/* MONO_WASM_JIT_RECV_CLASS: what the emitter's arm needs at this site's call -- the receiver's class (to
				 * refuse a profile target it cannot have) and, unless the gate inlined it, the static target and its slot.
				 * mini_emit_method_call_full takes them off cfg when it builds the call for this base. */
				if (gi_rk && (mono_wasm_jit_recv_class & 6)) {
					cfg->wasm_site_base = cmethod;
					cfg->wasm_site_class = gi_rk;
					cfg->wasm_site_target = gi_st;
					cfg->wasm_site_slot = gi_st_slot;
				}
			}
#endif /* HOST_BROWSER */

			/* Inlining */
#ifdef HOST_BROWSER
			wj_t2r_last_char = 0;
#endif
			if ((cfg->opt & MONO_OPT_INLINE) && !inst_tailcall && !gshared_static_virtual && !wj_cold &&
				(!virtual_ || !(cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL) || MONO_METHOD_IS_FINAL (cmethod)) &&
			    wj_check_inlining_t2 (cfg, cmethod)) {
				int costs;
				gboolean always = FALSE;
				gboolean is_empty = FALSE;

				if (cmethod->iflags & METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL) {
					/* Prevent inlining of methods that call wrappers */
					INLINE_FAILURE ("wrapper call");
					// FIXME? Does this write to cmethod impact tailcall_supported? Probably not.
					// Neither pinvoke or icall are likely to be tailcalled.
					cmethod = mono_marshal_get_native_wrapper (cmethod, TRUE, FALSE);
					always = TRUE;
				}

				costs = inline_method (cfg, cmethod, fsig, sp, ip, cfg->real_offset, always, &is_empty);
				if (costs) {
					cfg->real_offset += 5;

					if (!MONO_TYPE_IS_VOID (fsig->ret))
						/* *sp is already set by inline_method */
						ins = *sp;

					inline_costs += costs;
					// FIXME This is missed if the inlinee contains tail calls that
					// would work, but not once inlined into caller.
					// This matchingness could be a factor in inlining.
					// i.e. Do not inline if it hurts tailcall, do inline
					// if it helps and/or or is neutral, and helps performance
					// using usual heuristics.
					// Note that inlining will expose multiple tailcall opportunities
					// so the tradeoff is not obvious. If we can tailcall anything
					// like desktop, then this factor mostly falls away, except
					// that inlining can affect tailcall performance due to
					// signature match/mismatch.
					if (inst_tailcall) // FIXME
						mono_tailcall_print ("missed tailcall inline %s -> %s\n", method->name, cmethod->name);
					if (is_empty)
						ins_has_side_effect = FALSE;
					goto call_end;
				}
			}
#ifdef HOST_BROWSER
			/* W3 census (R406): why the ordinary inliner left this call (tier 2; the GI gate notes virtual sites) */
			if (wj_t2r_last_char && !gi_active)
				wj_site_gi_note (cfg, ip, wj_t2r_last_char);
			else if (wj_cold) {
				/* the action: this call stays a call because its block ends in a throw (counted here, where it happens) */
				wj_site_gi_note (cfg, ip, 'T');
				wj_p3_count (cfg->method == method ? WJC_INLINE_COLD_CALL_ROOT : WJC_INLINE_COLD_CALL);
				if (virtual_)
					wj_p3_count (WJC_INLINE_COLD_GI);   /* a callvirt: guarded inlining was not attempted either */
				if (cfg->verbose_level > 2)
					printf ("INLINE COLD %s -> %s\n", mono_method_full_name (cfg->method, TRUE), mono_method_full_name (cmethod, TRUE));
			}
#endif

			pass_mrgctx = need_mrgctx_arg (cfg, cmethod);

			if (cfg->gshared) {
				MonoGenericContext *cmethod_context = mono_method_get_context (cmethod);

				context_used = mini_method_check_context_used (cfg, cmethod);
				if (!context_used && gshared_static_virtual)
					context_used = mini_class_check_context_used (cfg, constrained_class);

				if (context_used && mono_class_is_interface (cmethod->klass) && !m_method_is_static (cmethod)) {
					/* Generic method interface
					   calls are resolved via a
					   helper function and don't
					   need an imt. */
					if (!cmethod_context || !cmethod_context->method_inst)
						pass_imt_from_rgctx = TRUE;
				}

				/*
				 * If a shared method calls another
				 * shared method then the caller must
				 * have a generic sharing context
				 * because the magic trampoline
				 * requires it.  FIXME: We shouldn't
				 * have to force the vtable/mrgctx
				 * variable here.  Instead there
				 * should be a flag in the cfg to
				 * request a generic sharing context.
				 */
				if (context_used &&
				    ((cfg->method->flags & METHOD_ATTRIBUTE_STATIC) || m_class_is_valuetype (cfg->method->klass)))
					mono_get_vtable_var (cfg);
			}

			if (pass_mrgctx) {
				g_assert (!vtable_arg);

				if (!cfg->compile_aot) {
					/*
					 * emit_get_rgctx_method () calls mono_class_vtable () so check
					 * for type load errors before.
					 */
					mono_class_setup_vtable (cmethod->klass);
					CHECK_TYPELOAD (cmethod->klass);
				}

				vtable_arg = emit_get_rgctx_method (cfg, context_used, cmethod, MONO_RGCTX_INFO_METHOD_RGCTX);

				if ((!(cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL) || MONO_METHOD_IS_FINAL (cmethod)) && !delegate_invoke) {
					if (virtual_)
						check_this = TRUE;
					virtual_ = FALSE;
				}
			}

			if (pass_imt_from_rgctx) {
				imt_arg = emit_get_rgctx_method (cfg, context_used,
					cmethod, MONO_RGCTX_INFO_METHOD);
				g_assert (imt_arg);
			}

			if (check_this)
				MONO_EMIT_NEW_CHECK_THIS (cfg, sp [0]->dreg);

			/* Calling virtual generic methods */

			// These temporaries help detangle "pure" computation of
			// inputs to is_supported_tailcall from side effects, so that
			// is_supported_tailcall can be computed just once.
			gboolean virtual_generic; virtual_generic = FALSE;
			gboolean virtual_generic_imt; virtual_generic_imt = FALSE;

			if (virtual_ && (cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL) &&
			    !MONO_METHOD_IS_FINAL (cmethod) &&
			    fsig->generic_param_count &&
				!(cfg->gsharedvt && mini_is_gsharedvt_signature (fsig)) &&
				!cfg->llvm_only) {

				g_assert (fsig->is_inflated);

				virtual_generic = TRUE;

				/* Prevent inlining of methods that contain indirect calls */
				INLINE_FAILURE ("virtual generic call");

				if (cfg->gsharedvt && mini_is_gsharedvt_signature (fsig))
					GSHAREDVT_FAILURE (il_op);

				if (cfg->backend->have_generalized_imt_trampoline && cfg->backend->gshared_supported && cmethod->wrapper_type == MONO_WRAPPER_NONE) {
					virtual_generic_imt = TRUE;
					g_assert (!imt_arg);
					if (!context_used)
						g_assert (cmethod->is_inflated);

					imt_arg = emit_get_rgctx_method (cfg, context_used, cmethod, MONO_RGCTX_INFO_METHOD);
					g_assert (imt_arg);

					virtual_ = TRUE;
					vtable_arg = NULL;
				}
			}

			/*
			 * Making generic calls out of gsharedvt methods.
			 * This needs to be used for all generic calls, not just ones with a gsharedvt signature, to avoid
			 * patching gshared method addresses into a gsharedvt method.
			 */
			if (cfg->gsharedvt && (mini_is_gsharedvt_signature (fsig) || cmethod->is_inflated || mono_class_is_ginst (cmethod->klass)) &&
				!(m_class_get_rank (cmethod->klass) && m_class_get_byval_arg (cmethod->klass)->type != MONO_TYPE_SZARRAY) &&
				(!(cfg->llvm_only && virtual_ && (cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL)))) {

				make_generic_call_out_of_gsharedvt_method = TRUE;

				if (virtual_) {
					if (fsig->generic_param_count) {
						will_have_imt_arg = TRUE;
					} else if (mono_class_is_interface (cmethod->klass) && !imt_arg) {
						will_have_imt_arg = TRUE;
					}
				}
			}

			/* Tail prefix / tailcall optimization */

			/* FIXME: Enabling TAILC breaks some inlining/stack trace/etc tests.
				  Inlining and stack traces are not guaranteed however. */
			/* FIXME: runtime generic context pointer for jumps? */
			/* FIXME: handle this for generic sharing eventually */

			// tailcall means "the backend can and will handle it".
			// inst_tailcall means the tail. prefix is present.
			tailcall_extra_arg = vtable_arg || imt_arg || will_have_imt_arg || mono_class_is_interface (cmethod->klass);
			tailcall = inst_tailcall && is_supported_tailcall (cfg, ip, method, cmethod, fsig,
						virtual_, tailcall_extra_arg, &tailcall_calli);
			// Writes to imt_arg, vtable_arg, virtual_, cmethod, must not occur from here (inputs to is_supported_tailcall).
			// Capture values to later assert they don't change.
			called_is_supported_tailcall = TRUE;
			tailcall_method = method;
			tailcall_cmethod = cmethod;
			tailcall_fsig = fsig;
			tailcall_virtual = virtual_;

			if (virtual_generic) {
				if (virtual_generic_imt) {
					if (tailcall) {
						/* Prevent inlining of methods with tailcalls (the call stack would be altered) */
						INLINE_FAILURE ("tailcall");
					}
					common_call = TRUE;
					goto call_end;
				}

				MonoInst *this_temp, *this_arg_temp, *store;
				MonoInst *iargs [4];

				this_temp = mono_compile_create_var (cfg, type_from_stack_type (sp [0]), OP_LOCAL);
				NEW_TEMPSTORE (cfg, store, this_temp->inst_c0, sp [0]);
				MONO_ADD_INS (cfg->cbb, store);

				/* FIXME: This should be a managed pointer */
				this_arg_temp = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);

				EMIT_NEW_TEMPLOAD (cfg, iargs [0], this_temp->inst_c0);
				iargs [1] = emit_get_rgctx_method (cfg, context_used, cmethod, MONO_RGCTX_INFO_METHOD);

				EMIT_NEW_TEMPLOADA (cfg, iargs [2], this_arg_temp->inst_c0);
				addr = mono_emit_jit_icall (cfg, mono_helper_compile_generic_method, iargs);

				EMIT_NEW_TEMPLOAD (cfg, sp [0], this_arg_temp->inst_c0);

				ins = (MonoInst*)mini_emit_calli (cfg, fsig, sp, addr, NULL, NULL);

				if (inst_tailcall) // FIXME
					mono_tailcall_print ("missed tailcall virtual generic %s -> %s\n", method->name, cmethod->name);
				goto call_end;
			}
			CHECK_CFG_ERROR;

			/* Tail recursion elimination */
			if (((cfg->opt & MONO_OPT_TAILCALL) || inst_tailcall) && il_op == MONO_CEE_CALL && cmethod == method && next_ip < end && next_ip [0] == CEE_RET && !vtable_arg) {
				gboolean has_vtargs = FALSE;
				int i;

				/* Prevent inlining of methods with tailcalls (the call stack would be altered) */
				INLINE_FAILURE ("tailcall");

				/* keep it simple */
				for (i = fsig->param_count - 1; !has_vtargs && i >= 0; i--)
					has_vtargs = MONO_TYPE_ISSTRUCT (mono_method_signature_internal (cmethod)->params [i]);

				if (!has_vtargs) {
					if (need_seq_point) {
						emit_seq_point (cfg, method, ip, FALSE, TRUE);
						need_seq_point = FALSE;
					}
					for (i = 0; i < n; ++i)
						EMIT_NEW_ARGSTORE (cfg, ins, i, sp [i]);

					mini_profiler_emit_tail_call (cfg, cmethod);

					MONO_INST_NEW (cfg, ins, OP_BR);
					MONO_ADD_INS (cfg->cbb, ins);
					tblock = start_bblock->out_bb [0];
					link_bblock (cfg, cfg->cbb, tblock);
					ins->inst_target_bb = tblock;
					start_new_bblock = 1;

					/* skip the CEE_RET, too */
					if (ip_in_bb (cfg, cfg->cbb, next_ip))
						skip_ret = TRUE;
					push_res = FALSE;
					need_seq_point = FALSE;
					goto call_end;
				}
			}

			/* MONO_WASM_JIT_INLINE_COLD_CALL: a call in a throw block runs at most once, on the way to the throw -- a flat
			 * cost, and it does not advance num_calls, so it no longer makes every later hot call dearer. Not zero: a call
			 * left standing is 1-3 KB of x86 (R371), so some size pressure stays. */
			if (wj_cold)
				inline_costs += WJ_COLD_CALL_COST;
			else
				inline_costs += CALL_COST * MIN(10, num_calls++);

			/*
			 * Synchronized wrappers.
			 * Its hard to determine where to replace a method with its synchronized
			 * wrapper without causing an infinite recursion. The current solution is
			 * to add the synchronized wrapper in the trampolines, and to
			 * change the called method to a dummy wrapper, and resolve that wrapper
			 * to the real method in mono_jit_compile_method ().
			 */
			if (cfg->method->wrapper_type == MONO_WRAPPER_SYNCHRONIZED) {
				MonoMethod *orig = mono_marshal_method_from_wrapper (cfg->method);
				if (cmethod == orig || (cmethod->is_inflated && mono_method_get_declaring_generic_method (cmethod) == orig)) {
					// FIXME? Does this write to cmethod impact tailcall_supported? Probably not.
					cmethod = mono_marshal_get_synchronized_inner_wrapper (cmethod);
				}
			}

			/*
			 * Making generic calls out of gsharedvt methods.
			 * This needs to be used for all generic calls, not just ones with a gsharedvt signature, to avoid
			 * patching gshared method addresses into a gsharedvt method.
			 */
			if (make_generic_call_out_of_gsharedvt_method) {
				if (virtual_) {
					//if (mono_class_is_interface (cmethod->klass))
						//GSHAREDVT_FAILURE (il_op);
					// disable for possible remoting calls
					if (fsig->hasthis && method->klass == mono_defaults.object_class)
						GSHAREDVT_FAILURE (il_op);
					if (fsig->generic_param_count) {
						/* virtual generic call */
						g_assert (!imt_arg);
						g_assert (will_have_imt_arg);
						/* Same as the virtual generic case above */
						imt_arg = emit_get_rgctx_method (cfg, context_used,
														 cmethod, MONO_RGCTX_INFO_METHOD);
						g_assert (imt_arg);
					} else if (mono_class_is_interface (cmethod->klass) && !imt_arg) {
						/* This can happen when we call a fully instantiated iface method */
						g_assert (will_have_imt_arg);
						imt_arg = emit_get_rgctx_method (cfg, context_used,
														 cmethod, MONO_RGCTX_INFO_METHOD);
						g_assert (imt_arg);
					}
					/* This is not needed, as the trampoline code will pass one, and it might be passed in the same reg as the imt arg */
					vtable_arg = NULL;
				}

				if ((m_class_get_parent (cmethod->klass) == mono_defaults.multicastdelegate_class) && (!strcmp (cmethod->name, "Invoke")))
					keep_this_alive = sp [0];

				MonoRgctxInfoType info_type;

				if (virtual_ && (cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL))
					info_type = MONO_RGCTX_INFO_METHOD_GSHAREDVT_OUT_TRAMPOLINE_VIRT;
				else
					info_type = MONO_RGCTX_INFO_METHOD_GSHAREDVT_OUT_TRAMPOLINE;
				addr = emit_get_rgctx_gsharedvt_call (cfg, context_used, fsig, cmethod, info_type);

				if (cfg->llvm_only) {
					// FIXME: Avoid initializing vtable_arg
					ins = mini_emit_llvmonly_calli (cfg, fsig, sp, addr);
					if (inst_tailcall) // FIXME
						mono_tailcall_print ("missed tailcall llvmonly gsharedvt %s -> %s\n", method->name, cmethod->name);
				} else {
					tailcall = tailcall_calli;
					ins = (MonoInst*)mini_emit_calli_full (cfg, fsig, sp, addr, imt_arg, vtable_arg, tailcall);
					tailcall_remove_ret |= tailcall;
				}
				goto call_end;
			}

			/* Generic sharing */

			/*
			 * Calls to generic methods from shared code cannot go through the trampoline infrastructure
			 * in some cases, because the called method might end up being different on every call.
			 * Load the called method address from the rgctx and do an indirect call in these cases.
			 * Use this if the callee is gsharedvt sharable too, since
			 * at runtime we might find an instantiation so the call cannot
			 * be patched (the 'no_patch' code path in mini-trampolines.c).
			 */
			gboolean gshared_indirect;
			gshared_indirect = context_used && !imt_arg && !array_rank && !delegate_invoke;
			if (gshared_indirect)
				gshared_indirect = (!mono_method_is_generic_sharable_full (cmethod, TRUE, FALSE, FALSE) ||
									!mono_class_generic_sharing_enabled (cmethod->klass) ||
									gshared_static_virtual);
			if (gshared_indirect)
				gshared_indirect = (!virtual_ || MONO_METHOD_IS_FINAL (cmethod) ||
									!(cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL));
			if (gshared_indirect) {
				INLINE_FAILURE ("gshared");

				g_assert (cfg->gshared && cmethod);
				g_assert (!addr);

				if (fsig->hasthis)
					MONO_EMIT_NEW_CHECK_THIS (cfg, sp [0]->dreg);

				if (cfg->llvm_only) {
					if (cfg->gsharedvt && mini_is_gsharedvt_variable_signature (fsig)) {
						/* Handled in handle_constrained_gsharedvt_call () */
						g_assert (!gshared_static_virtual);
						addr = emit_get_rgctx_method (cfg, context_used, cmethod, MONO_RGCTX_INFO_GSHAREDVT_OUT_WRAPPER);
					} else {
						if (gshared_static_virtual)
							addr = emit_get_rgctx_virt_method (cfg, -1, constrained_class, cmethod, MONO_RGCTX_INFO_VIRT_METHOD_CODE);
						else
							addr = emit_get_rgctx_method (cfg, context_used, cmethod, MONO_RGCTX_INFO_METHOD_FTNDESC);
					}
					// FIXME: Avoid initializing imt_arg/vtable_arg
					ins = mini_emit_llvmonly_calli (cfg, fsig, sp, addr);
					if (inst_tailcall) // FIXME
						mono_tailcall_print ("missed tailcall context_used_llvmonly %s -> %s\n", method->name, cmethod->name);
				} else {
					if (gshared_static_virtual) {
						/*
						 * cmethod is a static interface method, the actual called method at runtime
						 * needs to be computed using constrained_class and cmethod.
						 */
						addr = emit_get_rgctx_virt_method (cfg, -1, constrained_class, cmethod, MONO_RGCTX_INFO_VIRT_METHOD_CODE);
					} else {
						addr = emit_get_rgctx_method (cfg, context_used, cmethod, MONO_RGCTX_INFO_GENERIC_METHOD_CODE);
					}
					if (inst_tailcall)
						mono_tailcall_print ("%s tailcall_calli#2 %s -> %s\n", tailcall_calli ? "making" : "missed", method->name, cmethod->name);
					tailcall = tailcall_calli;
					ins = (MonoInst*)mini_emit_calli_full (cfg, fsig, sp, addr, imt_arg, vtable_arg, tailcall);
					tailcall_remove_ret |= tailcall;
				}
				goto call_end;
			}

			/* Direct calls to icalls */
			if (direct_icall) {
				MonoMethod *wrapper;
				int costs;

				/* Inline the wrapper */
				wrapper = mono_marshal_get_native_wrapper (cmethod, TRUE, cfg->compile_aot);

				costs = inline_method (cfg, wrapper, fsig, sp, ip, cfg->real_offset, TRUE, NULL);
				g_assert (costs > 0);
				cfg->real_offset += 5;

				if (!MONO_TYPE_IS_VOID (fsig->ret))
					/* *sp is already set by inline_method */
					ins = *sp;

				inline_costs += costs;

				if (inst_tailcall) // FIXME
					mono_tailcall_print ("missed tailcall direct_icall %s -> %s\n", method->name, cmethod->name);
				goto call_end;
			}

			/* Array methods */
			if (array_rank) {
				MonoInst *ldelema_addr;

				if (strcmp (cmethod->name, "Set") == 0) { /* array Set */
					MonoInst *val = sp [fsig->param_count];

					if (val->type == STACK_OBJ) {
						MonoInst *iargs [ ] = { sp [0], val };
						mono_emit_jit_icall (cfg, mono_helper_stelem_ref_check, iargs);
					}

					ldelema_addr = mini_emit_ldelema_ins (cfg, cmethod, sp, ip, TRUE);
					if (!mini_debug_options.weak_memory_model && val->type == STACK_OBJ)
						mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
					EMIT_NEW_STORE_MEMBASE_TYPE (cfg, ins, fsig->params [fsig->param_count - 1], ldelema_addr->dreg, 0, val->dreg);
					if (cfg->gen_write_barriers && val->type == STACK_OBJ && !MONO_INS_IS_PCONST_NULL (val))
						mini_emit_write_barrier (cfg, ldelema_addr, val);
					if (cfg->gen_write_barriers && mini_is_gsharedvt_klass (cmethod->klass))
						GSHAREDVT_FAILURE (il_op);
				} else if (strcmp (cmethod->name, "Get") == 0) { /* array Get */
					ldelema_addr = mini_emit_ldelema_ins (cfg, cmethod, sp, ip, FALSE);

					EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, fsig->ret, ldelema_addr->dreg, 0);
				} else if (strcmp (cmethod->name, "Address") == 0) { /* array Address */
					if (!m_class_is_valuetype (m_class_get_element_class (cmethod->klass)) && !readonly)
						mini_emit_check_array_type (cfg, sp [0], cmethod->klass);
					CHECK_TYPELOAD (cmethod->klass);

					readonly = FALSE;
					ldelema_addr = mini_emit_ldelema_ins (cfg, cmethod, sp, ip, FALSE);
					ins = ldelema_addr;
				} else {
					g_assert_not_reached ();
				}

				emit_widen = FALSE;
				if (inst_tailcall) // FIXME
					mono_tailcall_print ("missed tailcall array_rank %s -> %s\n", method->name, cmethod->name);
				goto call_end;
			}

			ins = mini_redirect_call (cfg, cmethod, fsig, sp, virtual_ ? sp [0] : NULL);
			if (ins) {
				if (inst_tailcall) // FIXME
					mono_tailcall_print ("missed tailcall redirect %s -> %s\n", method->name, cmethod->name);
				goto call_end;
			}

			/* Tail prefix / tailcall optimization */

			if (tailcall) {
				/* Prevent inlining of methods with tailcalls (the call stack would be altered) */
				INLINE_FAILURE ("tailcall");
			}

			/*
			 * Virtual calls in llvm-only mode.
			 */
			if (cfg->llvm_only && virtual_ && cmethod && (cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL)) {
				ins = mini_emit_llvmonly_virtual_call (cfg, cmethod, fsig, context_used, sp);
				goto call_end;
			}

			/* Common call */
			if (!(cfg->opt & MONO_OPT_AGGRESSIVE_INLINING) && !wj_aggr_inline (cfg, method) && !wj_aggr_inline (cfg, cmethod) && !method_does_not_return (cmethod)) {
				if (wj_inline_call_allowed (cfg, cmethod))
					;   /* R315: the inlinee keeps this call (MONO_WASM_JIT_INLINE_CALLS) */
				else
					INLINE_FAILURE ("call");
			}
			common_call = TRUE;

#ifdef TARGET_WASM
			/* Push an LMF so these frames can be enumerated during stack walks by mono_arch_unwind_frame () */
			if (needs_LMF && !cfg->deopt) {
				MonoInst *method_ins;
				int lmf_reg;

				emit_push_lmf (cfg);

				EMIT_NEW_VARLOADA (cfg, ins, cfg->lmf_var, NULL);
				lmf_reg = ins->dreg;

				/* The lmf->method field will be used to look up the MonoJitInfo for this method */
				method_ins = emit_get_rgctx_method (cfg, mono_method_check_context_used (cfg->method), cfg->method, MONO_RGCTX_INFO_METHOD);
				EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, lmf_reg, MONO_STRUCT_OFFSET (MonoLMF, method), method_ins->dreg);
			}
#endif

call_end:
			// Check that the decision to tailcall would not have changed.
			g_assert (!called_is_supported_tailcall || tailcall_method == method);
			// FIXME? cmethod does change, weaken the assert if we weren't tailcalling anyway.
			// If this still fails, restructure the code, or call tailcall_supported again and assert no change.
			g_assert (!called_is_supported_tailcall || !tailcall || tailcall_cmethod == cmethod);
			g_assert (!called_is_supported_tailcall || tailcall_fsig == fsig);
			g_assert (!called_is_supported_tailcall || tailcall_virtual == virtual_);
			//g_assert (!called_is_supported_tailcall || tailcall_extra_arg == (vtable_arg || imt_arg || will_have_imt_arg || mono_class_is_interface (cmethod->klass)));

			if (common_call) // FIXME goto call_end && !common_call often skips tailcall processing.
				ins = mini_emit_method_call_full (cfg, cmethod, fsig, tailcall, sp, virtual_ ? sp [0] : NULL,
												  imt_arg, vtable_arg);
			cfg->wasm_site_base = NULL;   /* MONO_WASM_JIT_RECV_CLASS: the site is lowered, whichever way it went */

#ifdef HOST_BROWSER
			/* CLOSE THE GUARDED-INLINE DIAMOND. Everything since MONO_START_BB (gi_fallback_bb) above
			 * emitted the fallback arm -- the ordinary callvirt -- so join it with the inlined hot arm
			 * here and hand the merged value on as `ins`, which is what push_res consumes. */
			if (gi_active) {
				if (gi_ret_var && ins) {
					MonoInst *gi_store;
					EMIT_NEW_TEMPSTORE (cfg, gi_store, gi_ret_var->inst_c0, ins);
				}
				if (G_UNLIKELY (mono_wasm_jit_cha_fb_nogc) && gi_fallback_bb && gi_fallback_bb->wasm_cha_fb) {
					/* MONO_WASM_JIT_CHA_FB_NOGC (AN INSTRUMENT, mini-wasm.c): mark the fallback arm's calls, the blocks from
					 * gi_fallback_bb to here in emission order */
					extern gint32 mono_wasm_jit_cha_fb_nogc_calls;
					MonoBasicBlock *fbb;
					MonoInst *fins;
					for (fbb = gi_fallback_bb; fbb; fbb = fbb == cfg->cbb ? NULL : fbb->next_bb)
						MONO_BB_FOR_EACH_INS (fbb, fins)
							if (MONO_IS_CALL (fins)) {
								((MonoCallInst *) fins)->wasm_cha_fb_call = 1;
								mono_atomic_inc_i32 (&mono_wasm_jit_cha_fb_nogc_calls);
							}
				}
				MONO_START_BB (cfg, gi_end_bb);
				if (gi_ret_var)
					EMIT_NEW_TEMPLOAD (cfg, ins, gi_ret_var->inst_c0);
				/* A late refusal left the hot arm as a bare branch into this same fallback, so there is
				 * nothing to merge and `ins` is already the only value. */
				(void) gi_late_refused;
				gi_active = FALSE;
				gi_late_refused = FALSE;
				gi_ret_var = NULL;
				gi_fallback_bb = NULL;
				gi_end_bb = NULL;
				gi_cm_miss_bb = NULL;
			}
#endif

			/*
			 * Handle devirt of some A.B.C calls by replacing the result of A.B with a OP_TYPED_OBJREF instruction, so the .C
			 * call can be devirtualized above.
			 */
			if (cmethod)
				ins = handle_call_res_devirt (cfg, cmethod, ins);

#ifdef TARGET_WASM
			if (common_call && needs_LMF && !cfg->deopt)
				emit_pop_lmf (cfg);
#endif

			if (noreturn) {
				MONO_INST_NEW (cfg, ins, OP_NOT_REACHED);
				MONO_ADD_INS (cfg->cbb, ins);
			}
calli_end:
			if ((tailcall_remove_ret || (common_call && tailcall)) && !cfg->llvm_only) {
				link_bblock (cfg, cfg->cbb, end_bblock);
				start_new_bblock = 1;

				// FIXME: Eliminate unreachable epilogs

				/*
				 * OP_TAILCALL has no return value, so skip the CEE_RET if it is
				 * only reachable from this call.
				 */
				GET_BBLOCK (cfg, tblock, next_ip);
				if (tblock == cfg->cbb || tblock->in_count == 0)
					skip_ret = TRUE;
				push_res = FALSE;
				need_seq_point = FALSE;
			}

			if (ins_flag & MONO_INST_TAILCALL)
				mini_test_tailcall (cfg, tailcall);

			/* End of call, INS should contain the result of the call, if any */

			if (push_res && !MONO_TYPE_IS_VOID (fsig->ret)) {
				g_assert (ins);
				if (emit_widen)
					*sp++ = mono_emit_widen_call_res (cfg, ins, fsig);
				else
					*sp++ = ins;
			}

			if (save_last_error) {
				save_last_error = FALSE;
#ifdef TARGET_WIN32
				// Making icalls etc could clobber the value so emit inline code
				// to read last error on Windows.
				MONO_INST_NEW (cfg, ins, OP_GET_LAST_ERROR);
				ins->dreg = alloc_dreg (cfg, STACK_I4);
				ins->type = STACK_I4;
				MONO_ADD_INS (cfg->cbb, ins);
				mono_emit_jit_icall (cfg, mono_marshal_set_last_error_windows, &ins);
#else
				mono_emit_jit_icall (cfg, mono_marshal_set_last_error, NULL);
#endif
			}

			if (keep_this_alive) {
				MonoInst *dummy_use;

				/* See mini_emit_method_call_full () */
				EMIT_NEW_DUMMY_USE (cfg, dummy_use, keep_this_alive);
			}

			if (cfg->llvm_only && cmethod && method_needs_stack_walk (cfg, cmethod)) {
				/*
				 * Clang can convert these calls to tailcalls which screw up the stack
				 * walk. This happens even when the -fno-optimize-sibling-calls
				 * option is passed to clang.
				 * Work around this by emitting a dummy call.
				 */
				mono_emit_jit_icall (cfg, mono_dummy_jit_icall, NULL);
			}

			CHECK_CFG_EXCEPTION;

			if (skip_ret) {
				// FIXME When not followed by CEE_RET, correct behavior is to raise an exception.
				g_assert (next_ip [0] == CEE_RET);
				next_ip += 1;
				il_op = MonoOpcodeEnum_Invalid; // Call or ret? Unclear.
			}
			ins_flag = 0;
			constrained_class = NULL;

			if (need_seq_point) {
				// check if it is a nested call and remove the non_empty_stack of the last call, only for non native methods
				if (!(method->flags & METHOD_IMPL_ATTRIBUTE_NATIVE)) {
					if (emitted_funccall_seq_point) {
						if (cfg->last_seq_point)
							cfg->last_seq_point->flags |= MONO_INST_NESTED_CALL;
					}
					else
						emitted_funccall_seq_point = TRUE;
				}
				emit_seq_point (cfg, method, next_ip, FALSE, TRUE);
			}
			break;
		}
		case MONO_CEE_RET:
			if (!detached_before_ret)
				mini_profiler_emit_leave (cfg, sig->ret->type != MONO_TYPE_VOID ? sp [-1] : NULL);

			g_assert (!method_does_not_return (method));

			if (cfg->method != method) {
				/* return from inlined method */
				/*
				 * If in_count == 0, that means the ret is unreachable due to
				 * being preceded by a throw. In that case, inline_method () will
				 * handle setting the return value
				 * (test case: test_0_inline_throw ()).
				 */
				if (return_var && cfg->cbb->in_count) {
					MonoType *ret_type = mono_method_signature_internal (method)->ret;

					MonoInst *store;
					CHECK_STACK (1);
					--sp;
					*sp = convert_value (cfg, ret_type, *sp);

					if ((method->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD || method->wrapper_type == MONO_WRAPPER_NONE) && target_type_is_incompatible (cfg, ret_type, *sp))
						UNVERIFIED;

					//g_assert (returnvar != -1);
					EMIT_NEW_TEMPSTORE (cfg, store, return_var->inst_c0, *sp);
					cfg->ret_var_set = TRUE;
				}
			} else {
				if (cfg->lmf_var && cfg->cbb->in_count && (!cfg->llvm_only || cfg->deopt))
					emit_pop_lmf (cfg);

				if (cfg->ret) {
					MonoType *ret_type = mini_get_underlying_type (mono_method_signature_internal (method)->ret);

					if (seq_points && !sym_seq_points) {
						/*
						 * Place a seq point here too even through the IL stack is not
						 * empty, so a step over on
						 * call <FOO>
						 * ret
						 * will work correctly.
						 */
						NEW_SEQ_POINT (cfg, ins, GPTRDIFF_TO_TMREG (ip - header->code), TRUE);
						MONO_ADD_INS (cfg->cbb, ins);
					}

					g_assert (!return_var);
					CHECK_STACK (1);
					--sp;
					*sp = convert_value (cfg, ret_type, *sp);

					if ((method->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD || method->wrapper_type == MONO_WRAPPER_NONE) && target_type_is_incompatible (cfg, ret_type, *sp))
						UNVERIFIED;

					emit_setret (cfg, *sp);
				}
			}
			if (sp != stack_start)
				UNVERIFIED;
			MONO_INST_NEW (cfg, ins, OP_BR);
			ins->inst_target_bb = end_bblock;
			MONO_ADD_INS (cfg->cbb, ins);
			link_bblock (cfg, cfg->cbb, end_bblock);
			start_new_bblock = 1;
			break;
		case MONO_CEE_BR_S:
			MONO_INST_NEW (cfg, ins, OP_BR);
			GET_BBLOCK (cfg, tblock, target);
			link_bblock (cfg, cfg->cbb, tblock);
			ins->inst_target_bb = tblock;
			if (sp != stack_start) {
				handle_stack_args (cfg, stack_start, GPTRDIFF_TO_INT (sp - stack_start));
				sp = stack_start;
				CHECK_UNVERIFIABLE (cfg);
			}
			MONO_ADD_INS (cfg->cbb, ins);
			start_new_bblock = 1;
			inline_costs += BRANCH_COST;
			break;
		case MONO_CEE_BEQ_S:
		case MONO_CEE_BGE_S:
		case MONO_CEE_BGT_S:
		case MONO_CEE_BLE_S:
		case MONO_CEE_BLT_S:
		case MONO_CEE_BNE_UN_S:
		case MONO_CEE_BGE_UN_S:
		case MONO_CEE_BGT_UN_S:
		case MONO_CEE_BLE_UN_S:
		case MONO_CEE_BLT_UN_S:
			MONO_INST_NEW (cfg, ins, il_op + BIG_BRANCH_OFFSET);

			ADD_BINCOND (NULL);

			sp = stack_start;
			inline_costs += BRANCH_COST;
			break;
		case MONO_CEE_BR:
			MONO_INST_NEW (cfg, ins, OP_BR);

			GET_BBLOCK (cfg, tblock, target);
			link_bblock (cfg, cfg->cbb, tblock);
			ins->inst_target_bb = tblock;
			if (sp != stack_start) {
				handle_stack_args (cfg, stack_start, GPTRDIFF_TO_INT (sp - stack_start));
				sp = stack_start;
				CHECK_UNVERIFIABLE (cfg);
			}

			MONO_ADD_INS (cfg->cbb, ins);

			start_new_bblock = 1;
			inline_costs += BRANCH_COST;
			break;
		case MONO_CEE_BRFALSE_S:
		case MONO_CEE_BRTRUE_S:
		case MONO_CEE_BRFALSE:
		case MONO_CEE_BRTRUE: {
			MonoInst *cmp;
			gboolean is_true = il_op == MONO_CEE_BRTRUE_S || il_op == MONO_CEE_BRTRUE;

			if (sp [-1]->type == STACK_VTYPE || sp [-1]->type == STACK_R8)
				UNVERIFIED;

			sp--;

			GET_BBLOCK (cfg, tblock, target);
			link_bblock (cfg, cfg->cbb, tblock);
			GET_BBLOCK (cfg, tblock, next_ip);
			link_bblock (cfg, cfg->cbb, tblock);

			if (sp != stack_start) {
				handle_stack_args (cfg, stack_start, GPTRDIFF_TO_INT (sp - stack_start));
				CHECK_UNVERIFIABLE (cfg);
			}

			MONO_INST_NEW(cfg, cmp, OP_ICOMPARE_IMM);
			cmp->sreg1 = sp [0]->dreg;
			type_from_op (cfg, cmp, sp [0], NULL);
			CHECK_TYPE (cmp);

#if SIZEOF_REGISTER == 4
			if (cmp->opcode == OP_LCOMPARE_IMM) {
				/* Convert it to OP_LCOMPARE */
				MONO_INST_NEW (cfg, ins, OP_I8CONST);
				ins->type = STACK_I8;
				ins->dreg = alloc_dreg (cfg, STACK_I8);
				ins->inst_l = 0;
				MONO_ADD_INS (cfg->cbb, ins);
				cmp->opcode = OP_LCOMPARE;
				cmp->sreg2 = ins->dreg;
			}
#endif
			MONO_ADD_INS (cfg->cbb, cmp);

			MONO_INST_NEW (cfg, ins, is_true ? CEE_BNE_UN : CEE_BEQ);
			type_from_op (cfg, ins, sp [0], NULL);
			MONO_ADD_INS (cfg->cbb, ins);
			ins->inst_many_bb = (MonoBasicBlock **)mono_mempool_alloc (cfg->mempool, sizeof (gpointer) * 2);
			GET_BBLOCK (cfg, tblock, target);
			ins->inst_true_bb = tblock;
			GET_BBLOCK (cfg, tblock, next_ip);
			ins->inst_false_bb = tblock;
			start_new_bblock = 2;

			sp = stack_start;
			inline_costs += BRANCH_COST;
			break;
		}
		case MONO_CEE_BEQ:
		case MONO_CEE_BGE:
		case MONO_CEE_BGT:
		case MONO_CEE_BLE:
		case MONO_CEE_BLT:
		case MONO_CEE_BNE_UN:
		case MONO_CEE_BGE_UN:
		case MONO_CEE_BGT_UN:
		case MONO_CEE_BLE_UN:
		case MONO_CEE_BLT_UN:
			MONO_INST_NEW (cfg, ins, il_op);

			ADD_BINCOND (NULL);

			sp = stack_start;
			inline_costs += BRANCH_COST;
			break;
		case MONO_CEE_SWITCH: {
			MonoInst *src1;
			MonoBasicBlock **targets;
			MonoBasicBlock *default_bblock;
			MonoJumpInfoBBTable *table;
			int offset_reg = alloc_preg (cfg);
			int target_reg = alloc_preg (cfg);
			int table_reg = alloc_preg (cfg);
			int sum_reg = alloc_preg (cfg);
			gboolean use_op_switch;

			n = read32 (ip + 1);
			--sp;
			src1 = sp [0];
			if ((src1->type != STACK_I4) && (src1->type != STACK_PTR))
				UNVERIFIED;

			ip += 5;

			GET_BBLOCK (cfg, default_bblock, next_ip);
			default_bblock->flags |= BB_INDIRECT_JUMP_TARGET;

			targets = (MonoBasicBlock **)mono_mempool_alloc (cfg->mempool, sizeof (MonoBasicBlock*) * n);
			for (int i = 0; i < n; ++i) {
				GET_BBLOCK (cfg, tblock, next_ip + (gint32)read32 (ip));
				targets [i] = tblock;
				targets [i]->flags |= BB_INDIRECT_JUMP_TARGET;
				ip += 4;
			}

			if (sp != stack_start) {
				/*
				 * Link the current bb with the targets as well, so handle_stack_args
				 * will set their in_stack correctly.
				 */
				link_bblock (cfg, cfg->cbb, default_bblock);
				for (int i = 0; i < n; ++i)
					link_bblock (cfg, cfg->cbb, targets [i]);

				handle_stack_args (cfg, stack_start, GPTRDIFF_TO_INT (sp - stack_start));
				sp = stack_start;
				CHECK_UNVERIFIABLE (cfg);

				/* Undo the links */
				mono_unlink_bblock (cfg, cfg->cbb, default_bblock);
				for (int i = 0; i < n; ++i)
					mono_unlink_bblock (cfg, cfg->cbb, targets [i]);
			}

			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, src1->dreg, n);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBGE_UN, default_bblock);

			for (int i = 0; i < n; ++i)
				link_bblock (cfg, cfg->cbb, targets [i]);

			table = (MonoJumpInfoBBTable *)mono_mempool_alloc (cfg->mempool, sizeof (MonoJumpInfoBBTable));
			table->table = targets;
			table->table_size = n;

			use_op_switch = FALSE;
#ifdef TARGET_ARM
			/* ARM implements SWITCH statements differently */
			/* FIXME: Make it use the generic implementation */
			if (!cfg->compile_aot)
				use_op_switch = TRUE;
#endif

			if (COMPILE_LLVM (cfg))
				use_op_switch = TRUE;
			/* The wasm backend lowers OP_SWITCH directly (br via the bb dispatch); keep it instead of the
			 * OP_JUMP_TABLE + computed-branch form (wasm has no computed goto to a code address). */
			if (COMPILE_WASM (cfg))
				use_op_switch = TRUE;

			cfg->cbb->has_jump_table = 1;

			if (use_op_switch) {
				MONO_INST_NEW (cfg, ins, OP_SWITCH);
				ins->sreg1 = src1->dreg;
				ins->inst_p0 = table;
				ins->inst_many_bb = targets;
				ins->klass = (MonoClass *)GUINT_TO_POINTER (n);
				MONO_ADD_INS (cfg->cbb, ins);
			} else {
				if (TARGET_SIZEOF_VOID_P == 8)
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_SHL_IMM, offset_reg, src1->dreg, 3);
				else
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_SHL_IMM, offset_reg, src1->dreg, 2);

#if SIZEOF_REGISTER == 8
				/* The upper word might not be zero, and we add it to a 64 bit address later */
				MONO_EMIT_NEW_UNALU (cfg, OP_ZEXT_I4, offset_reg, offset_reg);
#endif

				if (cfg->compile_aot) {
					MONO_EMIT_NEW_AOTCONST (cfg, table_reg, table, MONO_PATCH_INFO_SWITCH);
				} else {
					MONO_INST_NEW (cfg, ins, OP_JUMP_TABLE);
					ins->inst_c1 = MONO_PATCH_INFO_SWITCH;
					ins->inst_p0 = table;
					ins->dreg = table_reg;
					MONO_ADD_INS (cfg->cbb, ins);
				}

				/* FIXME: Use load_memindex */
				MONO_EMIT_NEW_BIALU (cfg, OP_PADD, sum_reg, table_reg, offset_reg);
				MONO_EMIT_NEW_LOAD_MEMBASE (cfg, target_reg, sum_reg, 0);
				MONO_EMIT_NEW_UNALU (cfg, OP_BR_REG, -1, target_reg);
			}
			start_new_bblock = 1;
			inline_costs += BRANCH_COST * 2;
			break;
		}
		case MONO_CEE_LDIND_I1:
		case MONO_CEE_LDIND_U1:
		case MONO_CEE_LDIND_I2:
		case MONO_CEE_LDIND_U2:
		case MONO_CEE_LDIND_I4:
		case MONO_CEE_LDIND_U4:
		case MONO_CEE_LDIND_I8:
		case MONO_CEE_LDIND_I:
		case MONO_CEE_LDIND_R4:
		case MONO_CEE_LDIND_R8:
		case MONO_CEE_LDIND_REF:
			--sp;

			if (!(ins_flag & MONO_INST_NONULLCHECK))
				MONO_EMIT_NULL_CHECK (cfg, sp [0]->dreg, FALSE);

			ins = mini_emit_memory_load (cfg, m_class_get_byval_arg (ldind_to_type (il_op)), sp [0], 0, ins_flag);
			*sp++ = ins;
			ins_flag = 0;
			break;
		case MONO_CEE_STIND_REF:
		case MONO_CEE_STIND_I1:
		case MONO_CEE_STIND_I2:
		case MONO_CEE_STIND_I4:
		case MONO_CEE_STIND_I8:
		case MONO_CEE_STIND_R4:
		case MONO_CEE_STIND_R8:
		case MONO_CEE_STIND_I: {
			sp -= 2;
			if (il_op == MONO_CEE_STIND_REF && sp [1]->type != STACK_OBJ) {
				/* stind.ref must only be used with object references. */
				UNVERIFIED;
			}
			if (il_op == MONO_CEE_STIND_R4 && sp [1]->type == STACK_R8)
				sp [1] = convert_value (cfg, m_class_get_byval_arg (mono_defaults.single_class), sp [1]);
			mini_emit_memory_store (cfg, m_class_get_byval_arg (stind_to_type (il_op)), sp [0], sp [1], ins_flag);
			ins_flag = 0;
			inline_costs += 1;
			break;
		}
		case MONO_CEE_MUL: {
			MONO_INST_NEW (cfg, ins, il_op);
			sp -= 2;
			ins->sreg1 = sp [0]->dreg;
			ins->sreg2 = sp [1]->dreg;
			type_from_op (cfg, ins, sp [0], sp [1]);
			CHECK_TYPE (ins);

			if (((sp [0]->type == STACK_R4 && sp [1]->type == STACK_R8) ||
			     (sp [0]->type == STACK_R8 && sp [1]->type == STACK_R4)))
				add_widen_op (cfg, ins, &sp [0], &sp [1]);

			ins->dreg = alloc_dreg ((cfg), (MonoStackType)(ins)->type);

			/* Use the immediate opcodes if possible */
			int imm_opcode; imm_opcode = mono_op_to_op_imm_noemul (ins->opcode);

			if ((sp [1]->opcode == OP_ICONST) && mono_arch_is_inst_imm (ins->opcode, imm_opcode, sp [1]->inst_c0)) {
				if (imm_opcode != -1) {
					ins->opcode = GINT_TO_OPCODE (imm_opcode);
					ins->inst_p1 = (gpointer)(gssize)(sp [1]->inst_c0);
					ins->sreg2 = -1;

					NULLIFY_INS (sp [1]);
				}
			}

			MONO_ADD_INS ((cfg)->cbb, (ins));

			*sp++ = mono_decompose_opcode (cfg, ins);
			break;
		}
		case MONO_CEE_ADD:
		case MONO_CEE_SUB:
		case MONO_CEE_DIV:
		case MONO_CEE_DIV_UN:
		case MONO_CEE_REM:
		case MONO_CEE_REM_UN:
		case MONO_CEE_AND:
		case MONO_CEE_OR:
		case MONO_CEE_XOR:
		case MONO_CEE_SHL:
		case MONO_CEE_SHR:
		case MONO_CEE_SHR_UN: {
			MONO_INST_NEW (cfg, ins, il_op);
			sp -= 2;
			ins->sreg1 = sp [0]->dreg;
			ins->sreg2 = sp [1]->dreg;
			type_from_op (cfg, ins, sp [0], sp [1]);
			CHECK_TYPE (ins);
			add_widen_op (cfg, ins, &sp [0], &sp [1]);
			ins->dreg = alloc_dreg ((cfg), (MonoStackType)(ins)->type);

			/* Use the immediate opcodes if possible */
			int imm_opcode; imm_opcode = mono_op_to_op_imm_noemul (ins->opcode);

			if (((sp [1]->opcode == OP_ICONST) || (sp [1]->opcode == OP_I8CONST)) &&
			    mono_arch_is_inst_imm (ins->opcode, imm_opcode, sp [1]->opcode == OP_ICONST ? sp [1]->inst_c0 : sp [1]->inst_l)) {
				if (imm_opcode != -1) {
					ins->opcode = GINT_TO_OPCODE (imm_opcode);
					if (sp [1]->opcode == OP_I8CONST) {
#if SIZEOF_REGISTER == 8
						ins->inst_imm = sp [1]->inst_l;
#else
						ins->inst_l = sp [1]->inst_l;
#endif
					} else {
						ins->inst_imm = (gssize)(sp [1]->inst_c0);
					}
					ins->sreg2 = -1;

					/* Might be followed by an instruction added by add_widen_op */
					if (sp [1]->next == NULL)
						NULLIFY_INS (sp [1]);
				}
			}
			MONO_ADD_INS ((cfg)->cbb, (ins));

			*sp++ = mono_decompose_opcode (cfg, ins);
			break;
		}
		case MONO_CEE_NEG:
		case MONO_CEE_NOT:
		case MONO_CEE_CONV_I1:
		case MONO_CEE_CONV_I2:
		case MONO_CEE_CONV_I4:
		case MONO_CEE_CONV_R4:
		case MONO_CEE_CONV_R8:
		case MONO_CEE_CONV_U4:
		case MONO_CEE_CONV_I8:
		case MONO_CEE_CONV_U8:
		case MONO_CEE_CONV_OVF_I8:
		case MONO_CEE_CONV_OVF_U8:
		case MONO_CEE_CONV_R_UN:
			/* Special case this earlier so we have long constants in the IR */
			if ((il_op == MONO_CEE_CONV_I8 || il_op == MONO_CEE_CONV_U8) && (sp [-1]->opcode == OP_ICONST)) {
				int data = GTMREG_TO_INT (sp [-1]->inst_c0);
				sp [-1]->opcode = OP_I8CONST;
				sp [-1]->type = STACK_I8;
#if SIZEOF_REGISTER == 8
				if (il_op == MONO_CEE_CONV_U8)
					sp [-1]->inst_c0 = (guint32)data;
				else
					sp [-1]->inst_c0 = data;
#else
				if (il_op == MONO_CEE_CONV_U8)
					sp [-1]->inst_l = (guint32)data;
				else
					sp [-1]->inst_l = data;
#endif
				sp [-1]->dreg = alloc_dreg (cfg, STACK_I8);
			}
			else {
				ADD_UNOP (il_op);
			}
			break;
		case MONO_CEE_CONV_OVF_I4:
		case MONO_CEE_CONV_OVF_I1:
		case MONO_CEE_CONV_OVF_I2:
		case MONO_CEE_CONV_OVF_I:
		case MONO_CEE_CONV_OVF_I1_UN:
		case MONO_CEE_CONV_OVF_I2_UN:
		case MONO_CEE_CONV_OVF_I4_UN:
		case MONO_CEE_CONV_OVF_I8_UN:
		case MONO_CEE_CONV_OVF_I_UN:
			if (sp [-1]->type == STACK_R8 || sp [-1]->type == STACK_R4) {
				/* floats are always signed, _UN has no effect */
				ADD_UNOP (CEE_CONV_OVF_I8);
				if (il_op == MONO_CEE_CONV_OVF_I1_UN)
					ADD_UNOP (MONO_CEE_CONV_OVF_I1);
				else if (il_op == MONO_CEE_CONV_OVF_I2_UN)
					ADD_UNOP (MONO_CEE_CONV_OVF_I2);
				else if (il_op == MONO_CEE_CONV_OVF_I4_UN)
					ADD_UNOP (MONO_CEE_CONV_OVF_I4);
				else if (il_op == MONO_CEE_CONV_OVF_I8_UN)
					;
				else
					ADD_UNOP (il_op);
			} else {
				ADD_UNOP (il_op);
			}
			break;
		case MONO_CEE_CONV_OVF_U1:
		case MONO_CEE_CONV_OVF_U2:
		case MONO_CEE_CONV_OVF_U4:
		case MONO_CEE_CONV_OVF_U:
		case MONO_CEE_CONV_OVF_U1_UN:
		case MONO_CEE_CONV_OVF_U2_UN:
		case MONO_CEE_CONV_OVF_U4_UN:
		case MONO_CEE_CONV_OVF_U8_UN:
		case MONO_CEE_CONV_OVF_U_UN:
			if (sp [-1]->type == STACK_R8 || sp [-1]->type == STACK_R4) {
				/* floats are always signed, _UN has no effect */
				ADD_UNOP (CEE_CONV_OVF_U8);
				if (TARGET_SIZEOF_VOID_P == 8 && il_op == MONO_CEE_CONV_OVF_U)
					sp [-1]->type = STACK_PTR; // no additional conversion needed
				else
					ADD_UNOP (il_op);
			} else {
				ADD_UNOP (il_op);
			}
			break;
		case MONO_CEE_CONV_U2:
		case MONO_CEE_CONV_U1:
		case MONO_CEE_CONV_U:
		case MONO_CEE_CONV_I:
			ADD_UNOP (il_op);
			CHECK_CFG_EXCEPTION;
			break;
		case MONO_CEE_ADD_OVF:
		case MONO_CEE_ADD_OVF_UN:
		case MONO_CEE_MUL_OVF:
		case MONO_CEE_MUL_OVF_UN:
		case MONO_CEE_SUB_OVF:
		case MONO_CEE_SUB_OVF_UN:
			MONO_INST_NEW (cfg, ins, il_op);
			sp -= 2;
			ins->sreg1 = sp [0]->dreg;
			ins->sreg2 = sp [1]->dreg;
			type_from_op (cfg, ins, sp [0], sp [1]);
			CHECK_TYPE (ins);
			if (ovf_exc)
				ins->inst_exc_name = ovf_exc;
			else
				ins->inst_exc_name = "OverflowException";
			/* Have to insert a widening op */
			add_widen_op (cfg, ins, &sp [0], &sp [1]);
			ins->dreg = alloc_dreg (cfg, (MonoStackType)(ins)->type);
			MONO_ADD_INS ((cfg)->cbb, ins);
			/* The opcode might be emulated, so need to special case this */
			if (ovf_exc && mono_find_jit_opcode_emulation (ins->opcode)) {
				switch (ins->opcode) {
				case OP_IMUL_OVF_UN:
					/* This opcode is just a placeholder, it will be emulated also */
					ins->opcode = OP_IMUL_OVF_UN_OOM;
					break;
				case OP_LMUL_OVF_UN:
					/* This opcode is just a placeholder, it will be emulated also */
					ins->opcode = OP_LMUL_OVF_UN_OOM;
					break;
				default:
					g_assert_not_reached ();
				}
			}
			ovf_exc = NULL;
			*sp++ = mono_decompose_opcode (cfg, ins);
			break;
		case MONO_CEE_CPOBJ:
			GSHAREDVT_FAILURE (il_op);
			GSHAREDVT_FAILURE (*ip);
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);
			sp -= 2;
			mini_emit_memory_copy (cfg, sp [0], sp [1], klass, FALSE, ins_flag);
			ins_flag = 0;
			break;
		case MONO_CEE_LDOBJ: {
			int loc_index = -1;
			int stloc_len = 0;

			--sp;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);

			/* Optimize the common ldobj+stloc combination */
			if (next_ip < end) {
				switch (next_ip [0]) {
				case MONO_CEE_STLOC_S:
					CHECK_OPSIZE (7);
					loc_index = next_ip [1];
					stloc_len = 2;
					break;
				case MONO_CEE_STLOC_0:
				case MONO_CEE_STLOC_1:
				case MONO_CEE_STLOC_2:
				case MONO_CEE_STLOC_3:
					loc_index = next_ip [0] - CEE_STLOC_0;
					stloc_len = 1;
					break;
				default:
					break;
				}
			}

			if ((loc_index != -1) && ip_in_bb (cfg, cfg->cbb, next_ip)) {
				CHECK_LOCAL (loc_index);

				EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), sp [0]->dreg, 0);
				ins->dreg = cfg->locals [loc_index]->dreg;
				ins->flags |= ins_flag;
				il_op = (MonoOpcodeEnum)next_ip [0];
				next_ip += stloc_len;
				if (ins_flag & MONO_INST_VOLATILE) {
					/* Volatile loads have acquire semantics, see 12.6.7 in Ecma 335 */
					mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_ACQ);
				}
				ins_flag = 0;
				break;
			}

			/* Optimize the ldobj+stobj combination */
			if (next_ip + 4 < end && next_ip [0] == CEE_STOBJ && ip_in_bb (cfg, cfg->cbb, next_ip) && read32 (next_ip + 1) == token) {
				CHECK_STACK (1);

				sp --;

				mini_emit_memory_copy (cfg, sp [0], sp [1], klass, FALSE, ins_flag);

				il_op = (MonoOpcodeEnum)next_ip [0];
				next_ip += 5;
				ins_flag = 0;
				break;
			}

			if (!(ins_flag & MONO_INST_NONULLCHECK))
				MONO_EMIT_NULL_CHECK (cfg, sp [0]->dreg, FALSE);
			ins = mini_emit_memory_load (cfg, m_class_get_byval_arg (klass), sp [0], 0, ins_flag);
			*sp++ = ins;

			ins_flag = 0;
			inline_costs += 1;
			break;
		}
		case MONO_CEE_LDSTR:
			if (method->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD) {
				EMIT_NEW_PCONST (cfg, ins, WJ_NAMED (cfg, mono_method_get_wrapper_data (method, n), WJ_SYM_WRAPPER, method));
				ins->type = STACK_OBJ;
#ifdef HOST_BROWSER
				/* wasm JIT: the same GC literal-table capture as the ordinary ldstr site below -- the wrapper-data
				 * string is a movable object, and without a slot the emitter bails ("managed pconst not interned") */
				if (cfg->compile_wasm && ins->inst_p0) {
					extern gpointer mono_wasm_jit_intern_literal (MonoObject *o);
					ins->inst_p1 = mono_wasm_jit_intern_literal ((MonoObject *) ins->inst_p0);
					WJ_LIT_NOTE (cfg, ins);
				}
#endif
				*sp = ins;
			}
			else if (method->wrapper_type != MONO_WRAPPER_NONE) {
				MonoInst *iargs [1];
				char *str = (char *)mono_method_get_wrapper_data (method, n);

				if (cfg->compile_aot)
					EMIT_NEW_LDSTRLITCONST (cfg, iargs [0], str);
				else
					EMIT_NEW_PCONST (cfg, iargs [0], WJ_NAMED (cfg, str, WJ_SYM_PATCH + MONO_PATCH_INFO_LDSTR_LIT, str));
				*sp = mono_emit_jit_icall (cfg, mono_string_new_wrapper_internal, iargs);
			} else {
				{
					if (cfg->cbb->out_of_line) {
						MonoInst *iargs [2];

						if (image == mono_defaults.corlib) {
							/*
							 * Avoid relocations in AOT and save some space by using a
							 * version of helper_ldstr specialized to mscorlib.
							 */
							EMIT_NEW_ICONST (cfg, iargs [0], mono_metadata_token_index (n));
							*sp = mono_emit_jit_icall (cfg, mono_helper_ldstr_mscorlib, iargs);
						} else {
							/* Avoid creating the string object */
							EMIT_NEW_IMAGECONST (cfg, iargs [0], image);
							EMIT_NEW_ICONST (cfg, iargs [1], mono_metadata_token_index (n));
							*sp = mono_emit_jit_icall (cfg, mono_helper_ldstr, iargs);
						}
					}
					else
					if (cfg->compile_aot) {
						NEW_LDSTRCONST (cfg, ins, image, n);
						*sp = ins;
						MONO_ADD_INS (cfg->cbb, ins);
					}
					else {
						NEW_PCONST (cfg, ins, NULL);
						ins->type = STACK_OBJ;
						ins->inst_p0 = mono_ldstr_checked (image, mono_metadata_token_index (n), cfg->error);
						CHECK_CFG_ERROR;

						if (!ins->inst_p0)
							OUT_OF_MEMORY_FAILURE;
#ifdef HOST_BROWSER
						/* wasm JIT: the string is a MOVABLE GC object; a backend-baked immediate of it
						 * would dangle after a later GC. Capture it into the GC-tracked literal table NOW,
						 * while the pointer is fresh (no GC since mono_ldstr_checked), and stash the stable
						 * slot in inst_p1 — the wasm emitter bakes that + an i32.load so every read gets the
						 * current address. Done here, not at emit, so we never root a stale pointer. */
						if (cfg->compile_wasm && ins->inst_p0) {
							extern gpointer mono_wasm_jit_intern_literal (MonoObject *o);
							ins->inst_p1 = mono_wasm_jit_intern_literal ((MonoObject *) ins->inst_p0);
							WJ_LIT_NOTE (cfg, ins);
						}
#endif

						*sp = ins;
						MONO_ADD_INS (cfg->cbb, ins);
					}
				}
			}

			sp++;
			break;
		case MONO_CEE_NEWOBJ: {
			MonoInst *iargs [2];
			MonoInst this_ins;
			MonoInst *alloc;
			MonoInst *vtable_arg = NULL;

			cmethod = mini_get_method (cfg, method, token, NULL, generic_context);
			/*
			 * In AOT mode, a type-load failure while resolving the constructor (e.g. an
			 * invalid covariant override on the declaring type) should turn the method
			 * into one that throws TypeLoadException at runtime, matching the JIT
			 * behavior, instead of aborting compilation. Aborting would exclude the
			 * method from the AOT image, and calling it under full-AOT would surface a
			 * confusing 'JIT compile while running in aot-only mode' error instead.
			 */
			if (cfg->compile_aot && !is_ok (cfg->error) && mono_error_get_error_code (cfg->error) == MONO_ERROR_TYPE_LOAD) {
				clear_cfg_error (cfg);
				INLINE_FAILURE ("type load error");
				method_make_alwaysthrow_typeloadfailure (cfg, cmethod ? cmethod->klass : NULL);
				goto all_bbs_done;
			}
			CHECK_CFG_ERROR;

			fsig = mono_method_get_signature_checked (cmethod, image, token, generic_context, cfg->error);
			CHECK_CFG_ERROR;

			mono_save_token_info (cfg, image, token, cmethod);

			if (mono_class_has_failure (cmethod->klass) || !mono_class_init_internal (cmethod->klass)) {
				if (!cfg->compile_aot)
					TYPE_LOAD_ERROR (cmethod->klass);
				/*
				 * In AOT mode, rather than aborting compilation of the whole method
				 * (which would exclude it from the AOT image and make a full-AOT call
				 * site throw a confusing 'JIT compile while running in aot-only mode'
				 * error), turn the method into one that throws the TypeLoadException at
				 * runtime, matching the JIT behavior.
				 */
				INLINE_FAILURE ("type load error");
				method_make_alwaysthrow_typeloadfailure (cfg, cmethod->klass);
				goto all_bbs_done;
			}

			context_used = mini_method_check_context_used (cfg, cmethod);

			if (!dont_verify && !cfg->skip_visibility) {
				MonoMethod *cil_method = cmethod;
				MonoMethod *target_method = cil_method;

				if (method->is_inflated) {
					MonoGenericContainer *container = mono_method_get_generic_container(method_definition);
					MonoGenericContext *context = (container != NULL ? &container->context : NULL);
					target_method = mini_get_method_allow_open (method, token, NULL, context, cfg->error);
					CHECK_CFG_ERROR;
				}

				if (!mono_method_can_access_method (method_definition, target_method) &&
					!mono_method_can_access_method (method, cil_method))
					emit_method_access_failure (cfg, method, cil_method);
			}

			if (cfg->gshared && cmethod && cmethod->klass != method->klass && mono_class_is_ginst (cmethod->klass) && mono_method_is_generic_sharable (cmethod, TRUE) && mono_class_needs_cctor_run (cmethod->klass, method)) {
				emit_class_init (cfg, cmethod->klass, FALSE);
				CHECK_TYPELOAD (cmethod->klass);
			}

			/*
			if (cfg->gsharedvt) {
				if (mini_is_gsharedvt_variable_signature (sig))
					GSHAREDVT_FAILURE (il_op);
			}
			*/

			n = fsig->param_count;
			CHECK_STACK (n);

			if (cfg->gsharedvt_min && mini_is_gsharedvt_variable_signature (fsig))
				GSHAREDVT_FAILURE (il_op);

			/*
			 * Generate smaller code for the common newobj <exception> instruction in
			 * argument checking code.
			 */
			if (cfg->cbb->out_of_line && m_class_get_image (cmethod->klass) == mono_defaults.corlib &&
				is_exception_class (cmethod->klass) && n <= 2 &&
			    ((n < 1) || (!m_type_is_byref (fsig->params [0]) && fsig->params [0]->type == MONO_TYPE_STRING)) &&
			    ((n < 2) || (!m_type_is_byref (fsig->params [1]) && fsig->params [1]->type == MONO_TYPE_STRING))) {
				MonoInst *ex_iargs [3];

				sp -= n;

				EMIT_NEW_ICONST (cfg, ex_iargs [0], m_class_get_type_token (cmethod->klass));
				(void) WJ_NAMED (cfg, GUINT_TO_POINTER (m_class_get_type_token (cmethod->klass)), WJ_SYM_PLAIN, NULL);
				switch (n) {
				case 0:
					*sp ++ = mono_emit_jit_icall (cfg, mono_create_corlib_exception_0, ex_iargs);
					break;
				case 1:
					ex_iargs [1] = sp [0];
					*sp ++ = mono_emit_jit_icall (cfg, mono_create_corlib_exception_1, ex_iargs);
					break;
				case 2:
					ex_iargs [1] = sp [0];
					ex_iargs [2] = sp [1];
					*sp ++ = mono_emit_jit_icall (cfg, mono_create_corlib_exception_2, ex_iargs);
					break;
				default:
					g_assert_not_reached ();
				}

				inline_costs += 5;
				break;
			}

			/* move the args to allow room for 'this' in the first position */
			while (n--) {
				--sp;
				sp [1] = sp [0];
			}

			for (int i = 0; i < fsig->param_count; ++i)
				sp [i + fsig->hasthis] = convert_value (cfg, fsig->params [i], sp [i + fsig->hasthis]);

			/* check_call_signature () requires sp[0] to be set */
			this_ins.type = STACK_OBJ;
			sp [0] = &this_ins;
			if (check_call_signature (cfg, fsig, sp))
				UNVERIFIED;

			iargs [0] = NULL;

			if (mini_class_is_system_array (cmethod->klass)) {
				*sp = emit_get_rgctx_method (cfg, context_used,
											 cmethod, MONO_RGCTX_INFO_METHOD);
				MonoJitICallId function = MONO_JIT_ICALL_ZeroIsReserved;
				int rank = m_class_get_rank (cmethod->klass);
				int param_count = fsig->param_count;
				/* Optimize the common cases, use ctor using length for each rank (no lbound). */
				if (param_count == rank) {
					switch (param_count) {
					case 1: function = MONO_JIT_ICALL_mono_array_new_1;
						break;
					case 2: function = MONO_JIT_ICALL_mono_array_new_2;
						break;
					case 3: function = MONO_JIT_ICALL_mono_array_new_3;
						break;
					case 4: function = MONO_JIT_ICALL_mono_array_new_4;
						break;
					default:
						break;
					}
				}

				/* Regular case, rank > 4 or legnth, lbound specified per rank. */
				if (function == MONO_JIT_ICALL_ZeroIsReserved) {
					// FIXME Maximum value of param_count? Realistically 64. Fits in imm?
					if  (!array_new_localalloc_ins) {
						MONO_INST_NEW (cfg, array_new_localalloc_ins, OP_LOCALLOC_IMM);
						array_new_localalloc_ins->dreg = alloc_preg (cfg);
						cfg->flags |= MONO_CFG_HAS_ALLOCA;
						MONO_ADD_INS (init_localsbb, array_new_localalloc_ins);
					}
					array_new_localalloc_ins->inst_imm = MAX (array_new_localalloc_ins->inst_imm, param_count * GUINT_TO_INT(sizeof (target_mgreg_t)));
					int dreg = array_new_localalloc_ins->dreg;
					if (2 * rank == param_count) {
						/* [lbound, length, lbound, length, ...]
						 * mono_array_new_n_icall expects a non-interleaved list of
						 * lbounds and lengths, so deinterleave here.
						 */
						for (int l = 0; l < 2; ++l) {
							int src = l;
							int dst = l * rank;
							for (int r = 0; r < rank; ++r, src += 2, ++dst) {
								NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, dreg, dst * sizeof (target_mgreg_t), sp [src + 1]->dreg);
								MONO_ADD_INS (cfg->cbb, ins);
							}
						}
					} else {
						/* [length, length, length, ...] */
						for (int i = 0; i < param_count; ++i) {
							NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_REG, dreg, i * sizeof (target_mgreg_t), sp [i + 1]->dreg);
							MONO_ADD_INS (cfg->cbb, ins);
						}
					}
					EMIT_NEW_ICONST (cfg, ins, param_count);
					sp [1] = ins;
					EMIT_NEW_UNALU (cfg, ins, OP_MOVE, alloc_preg (cfg), dreg);
					ins->type = STACK_PTR;
					sp [2] = ins;
					// FIXME Adjust sp by param_count - 3? Attempts failed.
					function = MONO_JIT_ICALL_mono_array_new_n_icall;
				}
				alloc = mono_emit_jit_icall_id (cfg, function, sp);
			} else if (cmethod->string_ctor) {
				g_assert (!context_used);
				g_assert (!vtable_arg);
				/* we simply pass a null pointer */
				EMIT_NEW_PCONST (cfg, *sp, NULL);
				/* now call the string ctor */
				alloc = mini_emit_method_call_full (cfg, cmethod, fsig, FALSE, sp, NULL, NULL, NULL);
			} else {
				if (m_class_is_valuetype (cmethod->klass)) {
					iargs [0] = mono_compile_create_var (cfg, m_class_get_byval_arg (cmethod->klass), OP_LOCAL);
					mini_emit_init_rvar (cfg, iargs [0]->dreg, m_class_get_byval_arg (cmethod->klass));
					EMIT_NEW_TEMPLOADA (cfg, *sp, iargs [0]->inst_c0);

					alloc = NULL;

					/*
					 * The code generated by mini_emit_virtual_call () expects
					 * iargs [0] to be a boxed instance, but luckily the vcall
					 * will be transformed into a normal call there.
					 */
				} else if (context_used) {
					alloc = handle_alloc (cfg, cmethod->klass, FALSE, context_used);
					*sp = alloc;
				} else {
					MonoVTable *vtable = NULL;

					if (!cfg->compile_aot)
						vtable = mono_class_vtable_checked (cmethod->klass, cfg->error);
					CHECK_CFG_ERROR;
					CHECK_TYPELOAD (cmethod->klass);

					/*
					 * TypeInitializationExceptions thrown from the mono_runtime_class_init
					 * call in mono_jit_runtime_invoke () can abort the finalizer thread.
					 * As a workaround, we call class cctors before allocating objects.
					 */
					if (mini_field_access_needs_cctor_run (cfg, method, cmethod->klass, vtable) && !(g_slist_find (class_inits, cmethod->klass))) {
						emit_class_init (cfg, cmethod->klass, TRUE);
						if (cfg->verbose_level > 2)
							printf ("class %s.%s needs init call for ctor\n", m_class_get_name_space (cmethod->klass), m_class_get_name (cmethod->klass));
						class_inits = g_slist_prepend (class_inits, cmethod->klass);
					}

					alloc = handle_alloc (cfg, cmethod->klass, FALSE, 0);
					*sp = alloc;
				}
				CHECK_CFG_EXCEPTION; /*for handle_alloc*/

				if (alloc)
					MONO_EMIT_NEW_UNALU (cfg, OP_NOT_NULL, -1, alloc->dreg);

				/* Now call the actual ctor */
				int ctor_inline_costs = 0;
				handle_ctor_call (cfg, cmethod, fsig, context_used, sp, ip, &ctor_inline_costs);

				// don't contribute to inline_const if ctor has [MethodImpl(MethodImplOptions.AggressiveInlining)]
				if (!COMPILE_LLVM(cfg) || !(cmethod->iflags & METHOD_IMPL_ATTRIBUTE_AGGRESSIVE_INLINING))
					inline_costs += ctor_inline_costs;

				CHECK_CFG_EXCEPTION;
			}

			if (alloc == NULL) {
				/* Valuetype */
				EMIT_NEW_TEMPLOAD (cfg, ins, iargs [0]->inst_c0);
				mini_type_to_eval_stack_type (cfg, m_class_get_byval_arg (ins->klass), ins);
				*sp++= ins;
			} else {
				*sp++ = alloc;
			}

			inline_costs += 5;
			if (!(seq_point_locs && mono_bitset_test_fast (seq_point_locs, next_ip - header->code)))
				emit_seq_point (cfg, method, next_ip, FALSE, TRUE);
			break;
		}
		case MONO_CEE_CASTCLASS:
		case MONO_CEE_ISINST: {
			--sp;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);
			if (sp [0]->type != STACK_OBJ)
				UNVERIFIED;

			MONO_INST_NEW (cfg, ins, (il_op == MONO_CEE_ISINST) ? OP_ISINST : OP_CASTCLASS);
			ins->dreg = alloc_preg (cfg);
			ins->sreg1 = (*sp)->dreg;
			ins->klass = klass;
			ins->type = STACK_OBJ;
			MONO_ADD_INS (cfg->cbb, ins);

			CHECK_CFG_EXCEPTION;
			*sp++ = ins;

			cfg->flags |= MONO_CFG_HAS_TYPE_CHECK;
			break;
		}
		case MONO_CEE_UNBOX_ANY: {
			MonoInst *res, *addr;

			--sp;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);

			mono_save_token_info (cfg, image, token, klass);

			context_used = mini_class_check_context_used (cfg, klass);

			if (cfg->gsharedvt_min && mini_is_gsharedvt_variable_klass (klass))
				GSHAREDVT_FAILURE (il_op);

			if (mini_is_gsharedvt_klass (klass)) {
				res = handle_unbox_gsharedvt (cfg, klass, *sp);
				inline_costs += 2;
			} else if (mini_class_is_reference (klass)) {
				if (MONO_INS_IS_PCONST_NULL (*sp)) {
					EMIT_NEW_PCONST (cfg, res, NULL);
					res->type = STACK_OBJ;
				} else {
					MONO_INST_NEW (cfg, res, OP_CASTCLASS);
					res->dreg = alloc_preg (cfg);
					res->sreg1 = (*sp)->dreg;
					res->klass = klass;
					res->type = STACK_OBJ;
					MONO_ADD_INS (cfg->cbb, res);
					cfg->flags |= MONO_CFG_HAS_TYPE_CHECK;
				}
			} else if (mono_class_is_nullable (klass)) {
				res = handle_unbox_nullable (cfg, *sp, klass, context_used);
			} else {
				addr = mini_handle_unbox (cfg, klass, *sp, context_used);
				/* LDOBJ */
				EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), addr->dreg, 0);
				res = ins;
				inline_costs += 2;
			}

			*sp ++ = res;
			break;
		}
		case MONO_CEE_BOX: {
			MonoInst *val;
			MonoClass *enum_class;
			MonoMethod *has_flag;
			MonoMethodSignature *has_flag_sig;

			--sp;
			val = *sp;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);

			mono_save_token_info (cfg, image, token, klass);

			context_used = mini_class_check_context_used (cfg, klass);

			if (mini_class_is_reference (klass)) {
				*sp++ = val;
				break;
			}

			val = convert_value (cfg, m_class_get_byval_arg (klass), val);

			if (klass == mono_defaults.void_class)
				UNVERIFIED;

			/* frequent check in generic code: box (struct), brtrue */

			/*
			 * Look for:
			 *
			 *   <push int/long ptr>
			 *   <push int/long>
			 *   box MyFlags
			 *   constrained. MyFlags
			 *   callvirt instance bool class [mscorlib] System.Enum::HasFlag (class [mscorlib] System.Enum)
			 *
			 * If we find this sequence and the operand types on box and constrained
			 * are equal, we can emit a specialized instruction sequence instead of
			 * the very slow HasFlag () call.
			 * This code sequence is generated by older mcs/csc, the newer one is handled in
			 * emit_inst_for_method ().
			 */
			guint32 constrained_token;
			guint32 callvirt_token;

			if ((cfg->opt & MONO_OPT_INTRINS) &&
			    //  FIXME ip_in_bb as we go?
			    next_ip < end && ip_in_bb (cfg, cfg->cbb, next_ip) &&
			    (ip = il_read_constrained (next_ip, end, &constrained_token)) &&
			    ip_in_bb (cfg, cfg->cbb, ip) &&
			    (ip = il_read_callvirt (ip, end, &callvirt_token)) &&
			    ip_in_bb (cfg, cfg->cbb, ip) &&
			    m_class_is_enumtype (klass) &&
			    (enum_class = mini_get_class (method, constrained_token, generic_context)) &&
			    (has_flag = mini_get_method (cfg, method, callvirt_token, NULL, generic_context)) &&
			    has_flag->klass == mono_defaults.enum_class &&
			    !strcmp (has_flag->name, "HasFlag") &&
			    (has_flag_sig = mono_method_signature_internal (has_flag)) &&
			    has_flag_sig->hasthis &&
			    has_flag_sig->param_count == 1) {
				CHECK_TYPELOAD (enum_class);

				if (enum_class == klass) {
					MonoInst *enum_this, *enum_flag;

					next_ip = ip;
					il_op = MONO_CEE_CALLVIRT;
					--sp;

					enum_this = sp [0];
					enum_flag = sp [1];

					*sp++ = mini_handle_enum_has_flag (cfg, klass, enum_this, -1, enum_flag);
					break;
				}
			}

			guint32 unbox_any_token;

			/*
			 * Common in generic code:
			 * box T1, unbox.any T2.
			 */
			if ((cfg->opt & MONO_OPT_INTRINS) &&
			    next_ip < end && ip_in_bb (cfg, cfg->cbb, next_ip) &&
			    (ip = il_read_unbox_any (next_ip, end, &unbox_any_token))) {
				MonoClass *unbox_klass = mini_get_class (method, unbox_any_token, generic_context);
				CHECK_TYPELOAD (unbox_klass);

				if (klass == unbox_klass) {
					next_ip = ip;
					*sp++ = val;
					break;
				}
			}

			// Optimize
			//
			//   box
			//   call object::GetType()
			//
			guint32 gettype_token;
			if ((ip = il_read_call(next_ip, end, &gettype_token)) && ip_in_bb (cfg, cfg->cbb, ip)) {
				MonoMethod* gettype_method = mini_get_method (cfg, method, gettype_token, NULL, generic_context);
				if (!strcmp (gettype_method->name, "GetType") && gettype_method->klass == mono_defaults.object_class) {
					mono_class_init_internal(klass);
					if (mono_class_get_checked (m_class_get_image (klass), m_class_get_type_token (klass), error) == klass) {
						if (cfg->compile_aot) {
							EMIT_NEW_TYPE_FROM_HANDLE_CONST (cfg, ins, m_class_get_image (klass), m_class_get_type_token (klass), generic_context);
						} else {
							MonoType *klass_type = m_class_get_byval_arg (klass);
							MonoReflectionType* reflection_type = mono_type_get_object_checked (klass_type, cfg->error);
							EMIT_NEW_PCONST (cfg, ins, reflection_type);
#ifdef HOST_BROWSER
							/* wasm JIT: capture the freshly-resolved movable reflection Type into the GC-tracked
							 * literal table now; the emitter loads it from the stable slot (see the ldstr site). */
							if (cfg->compile_wasm && ins->inst_p0) {
								extern gpointer mono_wasm_jit_intern_literal (MonoObject *o);
								ins->inst_p1 = mono_wasm_jit_intern_literal ((MonoObject *) ins->inst_p0);
								WJ_LIT_NOTE (cfg, ins);
							}
#endif
						}
						ins->type = STACK_OBJ;
						ins->klass = mono_defaults.systemtype_class;
						*sp++ = ins;
						next_ip = ip;
						break;
					}
				}
			}

			// Optimize
			//
			//    box
			//    ldnull
			//    ceq (or cgt.un)
			//
			// to just
			//
			//    ldc.i4.0 (or 1)
			guchar* ldnull_ip;
			if ((ldnull_ip = il_read_op (next_ip, end, CEE_LDNULL, MONO_CEE_LDNULL)) && ip_in_bb (cfg, cfg->cbb, ldnull_ip)) {
				gboolean is_eq = FALSE, is_neq = FALSE;
				if ((ip = il_read_op (ldnull_ip, end, CEE_PREFIX1, MONO_CEE_CEQ)))
					is_eq = TRUE;
				else if ((ip = il_read_op (ldnull_ip, end, CEE_PREFIX1, MONO_CEE_CGT_UN)))
					is_neq = TRUE;

				if ((is_eq || is_neq) && ip_in_bb (cfg, cfg->cbb, ip) &&
					!mono_class_is_nullable (klass) && !mini_is_gsharedvt_klass (klass)) {
					next_ip = ip;
					il_op = (MonoOpcodeEnum) (is_eq ? CEE_LDC_I4_0 : CEE_LDC_I4_1);
					EMIT_NEW_ICONST (cfg, ins, is_eq ? 0 : 1);
					ins->type = STACK_I4;
					*sp++ = ins;
					break;
				}
			}

			guint32 isinst_tk = 0;
			if ((ip = il_read_op_and_token (next_ip, end, CEE_ISINST, MONO_CEE_ISINST, &isinst_tk)) &&
				ip_in_bb (cfg, cfg->cbb, ip)) {
				MonoClass *isinst_class = mini_get_class (method, isinst_tk, generic_context);
				if (!mono_class_is_nullable (klass) && !mono_class_is_nullable (isinst_class) &&
					!mini_is_gsharedvt_variable_klass (klass) && !mini_is_gsharedvt_variable_klass (isinst_class) &&
					!mono_class_is_open_constructed_type (m_class_get_byval_arg (klass)) &&
					!mono_class_is_open_constructed_type (m_class_get_byval_arg (isinst_class))) {

					// Optimize
					//
					//    box
					//    isinst [Type]
					//    brfalse/brtrue
					//
					// to
					//
					//    ldc.i4.0 (or 1)
					//    brfalse/brtrue
					//
					guchar* br_ip = NULL;
					if ((br_ip = il_read_brtrue (ip, end, &target)) || (br_ip = il_read_brtrue_s (ip, end, &target)) ||
						(br_ip = il_read_brfalse (ip, end, &target)) || (br_ip = il_read_brfalse_s (ip, end, &target))) {

						gboolean isinst = mono_class_is_assignable_from_internal (isinst_class, klass);
						next_ip = ip;
						il_op = (MonoOpcodeEnum) (isinst ? CEE_LDC_I4_1 : CEE_LDC_I4_0);
						EMIT_NEW_ICONST (cfg, ins, isinst ? 1 : 0);
						ins->type = STACK_I4;
						*sp++ = ins;
						break;
					}

					// Optimize
					//
					//    box
					//    isinst [Type]
					//    ldnull
					//    ceq/cgt.un
					//
					// to
					//
					//    ldc.i4.0 (or 1)
					//
					ldnull_ip = NULL;
					if ((ldnull_ip = il_read_op (ip, end, CEE_LDNULL, MONO_CEE_LDNULL)) && ip_in_bb (cfg, cfg->cbb, ldnull_ip)) {
						gboolean is_eq = FALSE, is_neq = FALSE;
						if ((ip = il_read_op (ldnull_ip, end, CEE_PREFIX1, MONO_CEE_CEQ)))
							is_eq = TRUE;
						else if ((ip = il_read_op (ldnull_ip, end, CEE_PREFIX1, MONO_CEE_CGT_UN)))
							is_neq = TRUE;

						if ((is_eq || is_neq) && ip_in_bb (cfg, cfg->cbb, ip) &&
							!mono_class_is_nullable (klass) && !mini_is_gsharedvt_klass (klass)) {
							gboolean isinst = mono_class_is_assignable_from_internal (isinst_class, klass);
							next_ip = ip;
							if (is_eq)
								isinst = !isinst;
							il_op = (MonoOpcodeEnum) (isinst ? CEE_LDC_I4_1 : CEE_LDC_I4_0);
							EMIT_NEW_ICONST (cfg, ins, isinst ? 1 : 0);
							ins->type = STACK_I4;
							*sp++ = ins;
							break;
						}
					}

					// Optimize
					//
					//    box
					//    isinst [Type]
					//    unbox.any
					//
					// to
					//
					//    nop
					//
					guchar* unbox_ip = NULL;
					guint32 unbox_token = 0;
					if ((unbox_ip = il_read_unbox_any (ip, end, &unbox_token)) && ip_in_bb (cfg, cfg->cbb, unbox_ip)) {
						MonoClass *unbox_klass = mini_get_class (method, unbox_token, generic_context);
						CHECK_TYPELOAD (unbox_klass);
						if (!mono_class_is_nullable (unbox_klass) &&
							!mini_is_gsharedvt_klass (unbox_klass) &&
							klass == isinst_class &&
							klass == unbox_klass)
						{
							*sp++ = val;
							next_ip = unbox_ip;
							break;
						}
					}
				}
			}

			// ASSUME
			//   interface ISomeIface { void Method(); }
			//   struct SomeStruct : ISomeIface {...}
			// OPTIMIZE
			//   box SomeStruct
			//   callvirt instance ISomeIface::Method()
			// TO
			//   call SomeStruct::Method()
			guint32 callvirt_proc_token;
			if (!((cfg->compile_aot || cfg->compile_llvm) && !mono_class_is_def(klass)) && // we cannot devirtualize in AOT when using generics
				next_ip < end &&
				il_read_callvirt (next_ip, end, &callvirt_proc_token) &&
				ip_in_bb (cfg, cfg->cbb, next_ip) ) {
				MonoMethod* iface_method;
				MonoMethodSignature* iface_method_sig;

				if (val &&
					val->flags != MONO_INST_FAULT && // not null
					!mono_class_is_nullable (klass) &&
					!mini_is_gsharedvt_klass (klass) &&
					(iface_method = mini_get_method (cfg, method, callvirt_proc_token, NULL, generic_context)) &&
					(iface_method_sig = mono_method_signature_internal (iface_method)) && // callee signture is healthy
					iface_method_sig->hasthis &&
					iface_method_sig->param_count == 0 && // the callee has no args (other than this)
					!iface_method_sig->has_type_parameters &&
					iface_method_sig->generic_param_count == 0) { // and no type params, apparently virtual generic methods require special handling

					if (!m_class_is_inited (iface_method->klass)) {
						if (!mono_class_init_internal (iface_method->klass))
							TYPE_LOAD_ERROR (iface_method->klass);
					}

					ERROR_DECL (struct_method_error);
					MonoMethod* struct_method = mono_class_get_virtual_method (klass, iface_method, struct_method_error);

					if (is_ok (struct_method_error)) {
						MonoMethodSignature* struct_method_sig = mono_method_signature_internal (struct_method);

						if (!struct_method ||
							!MONO_METHOD_IS_FINAL (struct_method) ||
							!struct_method_sig ||
							struct_method_sig->has_type_parameters ||
							!mono_method_can_access_method (method, struct_method)) {
							// do not optimize, let full callvirt deal with it
						} else if (val->opcode == OP_TYPED_OBJREF) {
							*sp++ = val;
							cmethod_override = struct_method;
							break;
						} else {
							MonoInst* srcvar = get_vreg_to_inst (cfg, val->dreg);
							if (!srcvar)
								srcvar = mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (klass), OP_LOCAL, val->dreg);
							EMIT_NEW_VARLOADA (cfg, ins, srcvar, m_class_get_byval_arg (klass));
							*sp++= ins;
							cmethod_override = struct_method;
							break;
						}
					} else {
						mono_error_cleanup (struct_method_error);
					}
				}
			}

			gboolean is_true;

			// FIXME: LLVM can't handle the inconsistent bb linking
			if (!mono_class_is_nullable (klass) &&
				!mini_is_gsharedvt_klass (klass) &&
				next_ip < end && ip_in_bb (cfg, cfg->cbb, next_ip) &&
				( (is_true = !!(ip = il_read_brtrue   (next_ip, end, &target))) ||
				  (is_true = !!(ip = il_read_brtrue_s (next_ip, end, &target))) ||
					       (ip = il_read_brfalse  (next_ip, end, &target))  ||
					       (ip = il_read_brfalse_s (next_ip, end, &target)))) {

				int dreg;
				MonoBasicBlock *true_bb, *false_bb;

				il_op = (MonoOpcodeEnum)next_ip [0];
				next_ip = ip;

				if (cfg->verbose_level > 3) {
					printf ("converting (in B%d: stack: %d) %s", cfg->cbb->block_num, GPTRDIFF_TO_INT (sp - stack_start), mono_disasm_code_one (NULL, method, ip, NULL));
					printf ("<box+brtrue opt>\n");
				}

				/*
				 * We need to link both bblocks, since it is needed for handling stack
				 * arguments correctly (See test_0_box_brtrue_opt_regress_81102).
				 * Branching to only one of them would lead to inconsistencies, so
				 * generate an ICONST+BRTRUE, the branch opts will get rid of them.
				 */
				GET_BBLOCK (cfg, true_bb, target);
				GET_BBLOCK (cfg, false_bb, next_ip);

				mono_link_bblock (cfg, cfg->cbb, true_bb);
				mono_link_bblock (cfg, cfg->cbb, false_bb);

				if (sp != stack_start) {
					handle_stack_args (cfg, stack_start, GPTRDIFF_TO_INT (sp - stack_start));
					sp = stack_start;
					CHECK_UNVERIFIABLE (cfg);
				}

				if (COMPILE_LLVM (cfg)) {
					dreg = alloc_ireg (cfg);
					MONO_EMIT_NEW_ICONST (cfg, dreg, 0);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, dreg, is_true ? 0 : 1);

					MONO_EMIT_NEW_BRANCH_BLOCK2 (cfg, OP_IBEQ, true_bb, false_bb);
				} else {
					/* The JIT can't eliminate the iconst+compare */
					MONO_INST_NEW (cfg, ins, OP_BR);
					ins->inst_target_bb = is_true ? true_bb : false_bb;
					MONO_ADD_INS (cfg->cbb, ins);
				}

				start_new_bblock = 1;
				break;
			}

			if (m_class_is_enumtype (klass) && !mini_is_gsharedvt_klass (klass) && !(val->type == STACK_I8 && TARGET_SIZEOF_VOID_P == 4)) {
				/* Can't do this with 64 bit enums on 32 bit since the vtype decomp pass is ran after the long decomp pass */
				if (val->opcode == OP_ICONST) {
					MONO_INST_NEW (cfg, ins, OP_BOX_ICONST);
					ins->type = STACK_OBJ;
					ins->klass = klass;
					ins->inst_c0 = val->inst_c0;
					ins->dreg = alloc_dreg (cfg, (MonoStackType)val->type);
				} else {
					MONO_INST_NEW (cfg, ins, OP_BOX);
					ins->type = STACK_OBJ;
					ins->klass = klass;
					ins->sreg1 = val->dreg;
					ins->dreg = alloc_dreg (cfg, (MonoStackType)val->type);
				}
				MONO_ADD_INS (cfg->cbb, ins);
				*sp++ = ins;
			} else {
				if (target_type_is_incompatible (cfg, m_class_get_byval_arg (klass), val))
					UNVERIFIED;
				*sp++ = mini_emit_box (cfg, val, klass, context_used);
			}
			CHECK_CFG_EXCEPTION;
			inline_costs += 1;
			break;
		}
		case MONO_CEE_UNBOX: {
			--sp;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);

			mono_save_token_info (cfg, image, token, klass);

			context_used = mini_class_check_context_used (cfg, klass);

			if (mono_class_is_nullable (klass)) {
				MonoInst *val;

				val = handle_unbox_nullable (cfg, *sp, klass, context_used);
				EMIT_NEW_VARLOADA (cfg, ins, get_vreg_to_inst (cfg, val->dreg), m_class_get_byval_arg (val->klass));

				*sp++= ins;
			} else {
				ins = mini_handle_unbox (cfg, klass, *sp, context_used);
				*sp++ = ins;
			}
			inline_costs += 2;
			break;
		}
		case MONO_CEE_LDFLD:
		case MONO_CEE_LDFLDA:
		case MONO_CEE_STFLD:
		case MONO_CEE_LDSFLD:
		case MONO_CEE_LDSFLDA:
		case MONO_CEE_STSFLD: {
			MonoClassField *field;
			guint foffset;
			gpointer addr = NULL;
			gboolean is_instance;
			gboolean is_special_static;
			MonoType *ftype;
			MonoInst *store_val = NULL;
			MonoInst *thread_ins;
			ins = NULL;

			is_instance = (il_op == MONO_CEE_LDFLD || il_op == MONO_CEE_LDFLDA || il_op == MONO_CEE_STFLD);
			if (is_instance) {
				if (il_op == MONO_CEE_STFLD) {
					sp -= 2;
					store_val = sp [1];
				} else {
					--sp;
				}
				if (sp [0]->type == STACK_I4 || sp [0]->type == STACK_I8 || sp [0]->type == STACK_R8)
					UNVERIFIED;
				if (il_op != MONO_CEE_LDFLD && sp [0]->type == STACK_VTYPE)
					UNVERIFIED;
			} else {
				if (il_op == MONO_CEE_STSFLD) {
					sp--;
					store_val = sp [0];
				}
			}

			if (method->wrapper_type != MONO_WRAPPER_NONE) {
				field = (MonoClassField *)mono_method_get_wrapper_data (method, token);
				klass = m_field_get_parent (field);
			}
			else {
				klass = NULL;
				field = mono_field_from_token_checked (image, token, &klass, generic_context, cfg->error);
				if (!field || CLASS_HAS_FAILURE (klass)) {
						HANDLE_TYPELOAD_ERROR (cfg, klass);

						/*
						 * Reached only in AOT. After lowering the field resolution failure into a runtime
						 * throw, consume the expected recoverable metadata errors as well. Memberref field
						 * resolution can report MissingField/BadImage directly through cfg->error without
						 * setting cfg->exception_type, and leaving one of those live lets an accepted inline
						 * trip the inline_method () cfg->error assert later on.
						 */
						if (cfg->error->error_code == MONO_ERROR_BAD_IMAGE || cfg->error->error_code == MONO_ERROR_MISSING_FIELD)
							clear_cfg_error (cfg);

						// We need to push a dummy value onto the stack, respecting the intended type.
						if (il_op == MONO_CEE_LDFLDA || il_op == MONO_CEE_LDSFLDA) {
							// Address is expected, push a null pointer.
							EMIT_NEW_PCONST (cfg, *sp, NULL);
							sp++;
						} else if (il_op == MONO_CEE_LDFLD || il_op == MONO_CEE_LDSFLD) {
							// method_make_alwaysthrow_typeloadfailure currently doesn't work with inlining
							INLINE_FAILURE("type load error");
							// An object is expected here. It may be impossible to correctly infer its type,
							// we turn this entire method into a throw.
							method_make_alwaysthrow_typeloadfailure (cfg, klass);
							goto all_bbs_done;
						}

						break;
				}
				CHECK_CFG_ERROR;
			}
			if (!dont_verify && !cfg->skip_visibility && !mono_method_can_access_field (method, field))
				FIELD_ACCESS_FAILURE (method, field);
			mono_class_init_internal (klass);
			mono_class_setup_fields (klass);

			ftype = mono_field_get_type_internal (field);

			/*
			 * LDFLD etc. is usable on static fields as well, so convert those cases to
			 * the static case.
			 */
			if (is_instance && ftype->attrs & FIELD_ATTRIBUTE_STATIC) {
				switch (il_op) {
				case MONO_CEE_LDFLD:
					il_op = MONO_CEE_LDSFLD;
					break;
				case MONO_CEE_STFLD:
					il_op = MONO_CEE_STSFLD;
					break;
				case MONO_CEE_LDFLDA:
					il_op = MONO_CEE_LDSFLDA;
					break;
				default:
					g_assert_not_reached ();
				}
				is_instance = FALSE;
			}


			context_used = mini_class_check_context_used (cfg, klass);

			if (il_op == MONO_CEE_LDSFLD) {
				ins = mini_emit_inst_for_field_load (cfg, field);
				if (ins) {
					*sp++ = ins;
					goto field_access_end;
				}
			}

			/* INSTANCE CASE */

			if (is_instance)
				g_assert (field->offset);
			/* metadata-update: no hot reload in the JIT.  But if it was supported,
			 * field->offset here could be wrong for added (m_field_is_from_update)
			 * fields */
			foffset = m_class_is_valuetype (klass) ? field->offset - MONO_ABI_SIZEOF (MonoObject): field->offset;
			if (il_op == MONO_CEE_STFLD) {
				sp [1] = convert_value (cfg, field->type, sp [1]);
				if (target_type_is_incompatible (cfg, field->type, sp [1]))
					UNVERIFIED;
				{
					MonoInst *store;

					MONO_EMIT_NULL_CHECK (cfg, sp [0]->dreg, foffset > mono_target_pagesize ());

					if (ins_flag & MONO_INST_VOLATILE) {
						/* Volatile stores have release semantics, see 12.6.7 in Ecma 335 */
						mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
					}

					if (mini_is_gsharedvt_klass (klass)) {
						MonoInst *offset_ins;

						context_used = mini_class_check_context_used (cfg, klass);

						offset_ins = emit_get_gsharedvt_info (cfg, field, MONO_RGCTX_INFO_FIELD_OFFSET);
						/* The value is offset by 1 */
						EMIT_NEW_BIALU_IMM (cfg, ins, OP_PSUB_IMM, offset_ins->dreg, offset_ins->dreg, 1);
						int dreg = alloc_ireg_mp (cfg);
						EMIT_NEW_BIALU (cfg, ins, OP_PADD, dreg, sp [0]->dreg, offset_ins->dreg);
						if (cfg->gen_write_barriers && mini_type_to_stind (cfg, field->type) == CEE_STIND_REF && !MONO_INS_IS_PCONST_NULL (sp [1])) {
							store = mini_emit_storing_write_barrier (cfg, ins, sp [1]);
						} else {
							/* The decomposition will call mini_emit_memory_copy () which will emit a wbarrier if needed */
							EMIT_NEW_STORE_MEMBASE_TYPE (cfg, store, field->type, dreg, 0, sp [1]->dreg);
						}
					} else {
						if (cfg->gen_write_barriers && mini_type_to_stind (cfg, field->type) == CEE_STIND_REF && !MONO_INS_IS_PCONST_NULL (sp [1])) {
							/* insert call to write barrier */
							MonoInst *ptr;
							int dreg;

							dreg = alloc_ireg_mp (cfg);
							EMIT_NEW_BIALU_IMM (cfg, ptr, OP_PADD_IMM, dreg, sp [0]->dreg, foffset);
							store = mini_emit_storing_write_barrier (cfg, ptr, sp [1]);
						} else {
							if (MONO_TYPE_ISSTRUCT (field->type))
								/* The decomposition might end up calling a copy/wbarrier function which doesn't do null checks */
								MONO_EMIT_EXPLICIT_NULL_CHECK (cfg, sp [0]->dreg);

							EMIT_NEW_STORE_MEMBASE_TYPE (cfg, store, field->type, sp [0]->dreg, foffset, sp [1]->dreg);
						}
					}

					if (sp [0]->opcode != OP_LDADDR)
						store->flags |= MONO_INST_FAULT;

					store->flags |= ins_flag;
				}
				goto field_access_end;
			}

			if (is_instance) {
				if (sp [0]->type == STACK_VTYPE) {
					MonoInst *var;

					/* Have to compute the address of the variable */

					var = get_vreg_to_inst (cfg, sp [0]->dreg);
					if (!var)
						var = mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (klass), OP_LOCAL, sp [0]->dreg);
					else
						g_assert (var->klass == klass);

					EMIT_NEW_VARLOADA (cfg, ins, var, m_class_get_byval_arg (var->klass));
					sp [0] = ins;
				}

				if (il_op == MONO_CEE_LDFLDA) {
					if (sp [0]->type == STACK_OBJ || sp [0]->type == STACK_PTR) {
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, sp [0]->dreg, 0);
						MONO_EMIT_NEW_COND_EXC (cfg, EQ, "NullReferenceException");
					}

					int dreg = alloc_ireg_mp (cfg);

					if (mini_is_gsharedvt_klass (klass)) {
						MonoInst *offset_ins;

						offset_ins = emit_get_gsharedvt_info (cfg, field, MONO_RGCTX_INFO_FIELD_OFFSET);
						/* The value is offset by 1 */
						EMIT_NEW_BIALU_IMM (cfg, ins, OP_PSUB_IMM, offset_ins->dreg, offset_ins->dreg, 1);
						EMIT_NEW_BIALU (cfg, ins, OP_PADD, dreg, sp [0]->dreg, offset_ins->dreg);
					} else {
						EMIT_NEW_BIALU_IMM (cfg, ins, OP_PADD_IMM, dreg, sp [0]->dreg, foffset);
					}
					ins->klass = mono_class_from_mono_type_internal (field->type);
					ins->type = STACK_MP;
					*sp++ = ins;
				} else {
					MonoInst *load;

					MONO_EMIT_NULL_CHECK (cfg, sp [0]->dreg, foffset > mono_target_pagesize ());

					if (sp [0]->opcode == OP_LDADDR && m_class_is_simd_type (klass) && cfg->opt & MONO_OPT_SIMD) {
						ins = mono_emit_simd_field_load (cfg, field, sp [0]);
						if (ins) {
							*sp++ = ins;
							goto field_access_end;
						}
					}

					MonoInst *field_add_inst = sp [0];
					if (mini_is_gsharedvt_klass (klass)) {
						MonoInst *offset_ins;

						offset_ins = emit_get_gsharedvt_info (cfg, field, MONO_RGCTX_INFO_FIELD_OFFSET);
						/* The value is offset by 1 */
						EMIT_NEW_BIALU_IMM (cfg, ins, OP_PSUB_IMM, offset_ins->dreg, offset_ins->dreg, 1);
						EMIT_NEW_BIALU (cfg, field_add_inst, OP_PADD, alloc_ireg_mp (cfg), sp [0]->dreg, offset_ins->dreg);
						foffset = 0;
					}

					load = mini_emit_memory_load (cfg, field->type, field_add_inst, foffset, ins_flag);

					if (sp [0]->opcode != OP_LDADDR)
						load->flags |= MONO_INST_FAULT;
#ifdef HOST_BROWSER
					if (G_UNLIKELY (cfg->wasm_vfact != NULL) && mini_type_is_reference (field->type)) {
						int bf = wj_vfact_get (cfg, sp [0]->dreg);   /* MONO_WASM_JIT_CHA_CENSUS & 2: a field of a known value */
						if (bf)
							wj_vfact_set (cfg, load->dreg, bf == 1 ? 2 : 3);
					}
#endif
					*sp++ = load;
				}
			}

			if (is_instance)
				goto field_access_end;

			/* STATIC CASE */
			context_used = mini_class_check_context_used (cfg, klass);
			MonoVTable *klass_vtable = NULL;

			if (ftype->attrs & FIELD_ATTRIBUTE_LITERAL) {
				mono_error_set_field_missing (cfg->error, m_field_get_parent (field), field->name, NULL, "Using static instructions with literal field");
				CHECK_CFG_ERROR;
			}

			/* The special_static_fields field is init'd in mono_class_vtable, so it needs
			 * to be called here.
			 */
			if (!context_used) {
				klass_vtable = mono_class_vtable_checked (klass, cfg->error);
				CHECK_CFG_ERROR;
				CHECK_TYPELOAD (klass);
			}

			is_special_static = mono_class_field_is_special_static (field);
			if (is_special_static) {
				addr = mono_special_static_field_get_offset (field, cfg->error);
				CHECK_CFG_ERROR;
				CHECK_TYPELOAD (klass);
			} else {
				addr = NULL;
			}

			if (is_special_static) {
				if (context_used || cfg->compile_aot) {
					if (mono_class_needs_cctor_run (klass, method)) {
						emit_class_init (cfg, klass, TRUE);
						CHECK_TYPELOAD (klass);
					}
				} else if (mini_field_access_needs_cctor_run (cfg, method, klass, klass_vtable)) {
					if (!(g_slist_find (class_inits, klass))) {
						emit_class_init (cfg, klass, TRUE);
						CHECK_TYPELOAD (klass);
						class_inits = g_slist_prepend (class_inits, klass);
					}
				}
			}

			gboolean wj_tls_sd = FALSE;
#ifdef TARGET_WASM
			{
				/* MONO_WASM_JIT_TLS_SD (M9): the static_data array straight from a per-thread cache, not the thread */
				extern int mono_wasm_jit_tls_sd;
				wj_tls_sd = COMPILE_WASM (cfg) && mono_wasm_jit_tls_sd && !cfg->compile_aot && !context_used &&
					is_special_static && ((gsize)addr & 0x80000000) == 0;
			}
#endif
			if (is_special_static && ((gsize)addr & 0x80000000) == 0 && !wj_tls_sd)
				thread_ins = mono_create_tls_get (cfg, TLS_KEY_THREAD);
			else
				thread_ins = NULL;

			/* Generate IR to compute the field address */
			if (is_special_static && ((gsize)addr & 0x80000000) == 0 && (thread_ins || wj_tls_sd) &&
				!(context_used && cfg->gsharedvt && mini_is_gsharedvt_klass (klass))) {
				/*
				 * Fast access to TLS data
				 * Inline version of get_thread_static_data () in
				 * threads.c.
				 */
				guint32 offset;
				int idx, static_data_reg, array_reg, dreg;

				static_data_reg = alloc_ireg (cfg);
#ifdef TARGET_WASM
				if (wj_tls_sd) {
					MonoInst *sd;
					MONO_INST_NEW (cfg, sd, OP_WASM_JIT_TLS_STATIC_DATA);
					sd->dreg = static_data_reg;
					MONO_ADD_INS (cfg->cbb, sd);
				} else
#endif
				MONO_EMIT_NEW_LOAD_MEMBASE (cfg, static_data_reg, thread_ins->dreg, MONO_STRUCT_OFFSET (MonoInternalThread, static_data));

				if (cfg->compile_aot || context_used) {
					int offset_reg, offset2_reg, idx_reg;

					/* For TLS variables, this will return the TLS offset */
					if (context_used) {
						MonoInst *addr_ins = emit_get_rgctx_field (cfg, context_used, field, MONO_RGCTX_INFO_FIELD_OFFSET);
						/* The value is offset by 1 */
						EMIT_NEW_BIALU_IMM (cfg, ins, OP_PSUB_IMM, addr_ins->dreg, addr_ins->dreg, 1);
					} else {
						EMIT_NEW_SFLDACONST (cfg, ins, field);
					}
					offset_reg = ins->dreg;
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IAND_IMM, offset_reg, offset_reg, 0x7fffffff);
					idx_reg = alloc_ireg (cfg);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IAND_IMM, idx_reg, offset_reg, 0x3f);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ISHL_IMM, idx_reg, idx_reg, TARGET_SIZEOF_VOID_P == 8 ? 3 : 2);
					MONO_EMIT_NEW_BIALU (cfg, OP_PADD, static_data_reg, static_data_reg, idx_reg);
					array_reg = alloc_ireg (cfg);
					MONO_EMIT_NEW_LOAD_MEMBASE (cfg, array_reg, static_data_reg, 0);
					offset2_reg = alloc_ireg (cfg);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ISHR_UN_IMM, offset2_reg, offset_reg, 6);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IAND_IMM, offset2_reg, offset2_reg, 0x1ffffff);
					dreg = alloc_ireg (cfg);
					EMIT_NEW_BIALU (cfg, ins, OP_PADD, dreg, array_reg, offset2_reg);
				} else {
					offset = (gsize)addr & 0x7fffffff;
					idx = offset & 0x3f;

					array_reg = alloc_ireg (cfg);
					MONO_EMIT_NEW_LOAD_MEMBASE (cfg, array_reg, static_data_reg, WJ_STAND_IN (cfg, idx * TARGET_SIZEOF_VOID_P, WJ_SYM_TLS_ARRAY, field));
					dreg = alloc_ireg (cfg);
					EMIT_NEW_BIALU_IMM (cfg, ins, OP_ADD_IMM, dreg, array_reg, WJ_STAND_IN (cfg, (offset >> 6) & 0x1ffffff, WJ_SYM_TLS_OFFSET, field));
				}
			} else if ((cfg->compile_aot && is_special_static) ||
					(context_used && is_special_static)) {
				MonoInst *iargs [1];

				g_assert (m_field_get_parent (field));
				if (context_used) {
					iargs [0] = emit_get_rgctx_field (cfg, context_used,
						field, MONO_RGCTX_INFO_CLASS_FIELD);
				} else {
					EMIT_NEW_FIELDCONST (cfg, iargs [0], field);
				}
				ins = mono_emit_jit_icall (cfg, mono_class_static_field_address, iargs);
			} else if (context_used) {
				MonoInst *static_data;

				/*
				g_print ("sharing static field access in %s.%s.%s - depth %d offset %d\n",
					method->klass->name_space, method->klass->name, method->name,
					depth, field->offset);
				*/

				if (mono_class_needs_cctor_run (klass, method))
					emit_class_init (cfg, klass, TRUE);

				/*
				 * The pointer we're computing here is
				 *
				 *   super_info.static_data + field->offset
				 */
				static_data = mini_emit_get_rgctx_klass (cfg, context_used,
					klass, MONO_RGCTX_INFO_STATIC_DATA);

				if (mini_is_gsharedvt_klass (klass)) {
					MonoInst *offset_ins;

					offset_ins = emit_get_rgctx_field (cfg, context_used, field, MONO_RGCTX_INFO_FIELD_OFFSET);
					/* The value is offset by 1 */
					EMIT_NEW_BIALU_IMM (cfg, ins, OP_PSUB_IMM, offset_ins->dreg, offset_ins->dreg, 1);
					int dreg = alloc_ireg_mp (cfg);
					EMIT_NEW_BIALU (cfg, ins, OP_PADD, dreg, static_data->dreg, offset_ins->dreg);
				} else if (field->offset == 0) {
					ins = static_data;
				} else {
					int addr_reg = mono_alloc_preg (cfg);
					EMIT_NEW_BIALU_IMM (cfg, ins, OP_PADD_IMM, addr_reg, static_data->dreg, field->offset);
				}
			} else if (cfg->compile_aot && addr) {
				MonoInst *iargs [1];

				g_assert (m_field_get_parent (field));
				EMIT_NEW_FIELDCONST (cfg, iargs [0], field);
				ins = mono_emit_jit_icall (cfg, mono_class_static_field_address, iargs);
			} else {
				MonoVTable *vtable = NULL;

				if (!cfg->compile_aot)
					vtable = mono_class_vtable_checked (klass, cfg->error);
				CHECK_CFG_ERROR;
				CHECK_TYPELOAD (klass);

				if (!addr) {
					if (mini_field_access_needs_cctor_run (cfg, method, klass, vtable)) {
						if (!(g_slist_find (class_inits, klass))) {
							emit_class_init (cfg, klass, TRUE);
							if (cfg->verbose_level > 2)
								printf ("class %s.%s needs init call for %s\n", m_class_get_name_space (klass), m_class_get_name (klass), mono_field_get_name (field));
							class_inits = g_slist_prepend (class_inits, klass);
						}
					} else {
						if (cfg->run_cctors) {
							/* This makes so that inline cannot trigger */
							/* .cctors: too many apps depend on them */
							/* running with a specific order... */
							g_assert (vtable);
							WJ_ASSUME (cfg, WJ_ASSUME_INIT, vtable->klass, 0);
							if ((!vtable->initialized || WJ_AHEAD (cfg)) && m_class_has_cctor (vtable->klass))
								INLINE_FAILURE ("class init");
							if (!WJ_AHEAD (cfg) && !mono_runtime_class_init_full (vtable, cfg->error)) {
								mono_cfg_set_exception (cfg, MONO_EXCEPTION_MONO_ERROR);
								goto exception_exit;
							}
						}
					}
					if (cfg->compile_aot)
						EMIT_NEW_SFLDACONST (cfg, ins, field);
					else {
						g_assert (vtable);
						addr = mono_static_field_get_addr (vtable, field);
						g_assert (addr);
						EMIT_NEW_PCONST (cfg, ins, WJ_NAMED (cfg, addr, WJ_SYM_SFLDA, field));
					}
				} else {
					MonoInst *iargs [1];
					EMIT_NEW_ICONST (cfg, iargs [0], GPOINTER_TO_UINT (addr));
					WJ_NAME_INS (cfg, iargs [0], GPOINTER_TO_UINT (addr), WJ_SYM_SPECIAL_STATIC, field);
					ins = mono_emit_jit_icall (cfg, mono_get_special_static_data, iargs);
				}
			}

			/* Generate IR to do the actual load/store operation */

			if ((il_op == MONO_CEE_STFLD || il_op == MONO_CEE_STSFLD)) {
				if (ins_flag & MONO_INST_VOLATILE) {
					/* Volatile stores have release semantics, see 12.6.7 in Ecma 335 */
					mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
				} else if (!mini_debug_options.weak_memory_model && mini_type_is_reference (ftype)) {
					mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
				}
			}

			if (il_op == MONO_CEE_LDSFLDA) {
				ins->klass = mono_class_from_mono_type_internal (ftype);
				ins->type = STACK_PTR;
				*sp++ = ins;
			} else if (il_op == MONO_CEE_STSFLD) {
				MonoInst *store;

				if (m_class_get_mem_manager (m_field_get_parent (field))->collectible && (mini_type_is_reference (ftype) || m_class_has_references (mono_class_from_mono_type_internal (ftype)))) {
					/* These are stored on the GC heap, so they need GC barriers. A `volatile.` prefix stays on the store's
					 * flags, as it does on the other path (review 2026-12-06) */
					mini_emit_memory_store (cfg, ftype, ins, store_val, ins_flag & MONO_INST_VOLATILE);
				} else {
					EMIT_NEW_STORE_MEMBASE_TYPE (cfg, store, ftype, ins->dreg, 0, store_val->dreg);
					store->flags |= ins_flag;
				}
			} else {
				gboolean is_const = FALSE;
				MonoVTable *vtable = NULL;

				addr = NULL;
				if (!context_used) {
					vtable = mono_class_vtable_checked (klass, cfg->error);
					CHECK_CFG_ERROR;
					CHECK_TYPELOAD (klass);
				}
				if ((ftype->attrs & FIELD_ATTRIBUTE_INIT_ONLY) && (((addr = mono_aot_readonly_field_override (field)) != NULL) ||
						(!context_used && !cfg->compile_aot && vtable->initialized && !WJ_AHEAD (cfg)))) {
					int ro_type = ftype->type;
					if (!addr)
						addr = mono_static_field_get_addr (vtable, field);
					if (ro_type == MONO_TYPE_VALUETYPE && m_class_is_enumtype (m_type_data_get_klass_unchecked (ftype))) {
						ro_type = mono_class_enum_basetype_internal (m_type_data_get_klass_unchecked (ftype))->type;
					}

					GSHAREDVT_FAILURE (il_op);

					/* printf ("RO-FIELD %s.%s:%s\n", klass->name_space, klass->name, mono_field_get_name (field));*/
					is_const = TRUE;
					WJ_ASSUME (cfg, WJ_ASSUME_INIT, klass, 0);
					if (ro_type >= MONO_TYPE_BOOLEAN && ro_type <= MONO_TYPE_U8)
						(void) WJ_NAMED (cfg, GINT_TO_POINTER ((gint32) wj_ro_field_value (addr, ro_type)), WJ_SYM_PLAIN, NULL);
					switch (ro_type) {
					case MONO_TYPE_BOOLEAN:
					case MONO_TYPE_U1:
						EMIT_NEW_ICONST (cfg, *sp, *((guint8 *)addr));
						sp++;
						break;
					case MONO_TYPE_I1:
						EMIT_NEW_ICONST (cfg, *sp, *((gint8 *)addr));
						sp++;
						break;
					case MONO_TYPE_CHAR:
					case MONO_TYPE_U2:
						EMIT_NEW_ICONST (cfg, *sp, *((guint16 *)addr));
						sp++;
						break;
					case MONO_TYPE_I2:
						EMIT_NEW_ICONST (cfg, *sp, *((gint16 *)addr));
						sp++;
						break;
						break;
					case MONO_TYPE_I4:
						EMIT_NEW_ICONST (cfg, *sp, *((gint32 *)addr));
						sp++;
						break;
					case MONO_TYPE_U4:
						EMIT_NEW_ICONST (cfg, *sp, *((guint32 *)addr));
						sp++;
						break;
					case MONO_TYPE_I:
					case MONO_TYPE_U:
					case MONO_TYPE_PTR:
					case MONO_TYPE_FNPTR:
						EMIT_NEW_PCONST (cfg, *sp, WJ_NAMED (cfg, *((gpointer *)addr), WJ_SYM_PTR, field));
						mini_type_to_eval_stack_type ((cfg), field->type, *sp);
						sp++;
						break;
					case MONO_TYPE_STRING:
					case MONO_TYPE_OBJECT:
					case MONO_TYPE_CLASS:
					case MONO_TYPE_SZARRAY:
					case MONO_TYPE_ARRAY:
						if (!mono_gc_is_moving ()) {
							EMIT_NEW_PCONST (cfg, *sp, *((gpointer *)addr));
							mini_type_to_eval_stack_type ((cfg), field->type, *sp);
							sp++;
						} else {
							is_const = FALSE;
						}
						break;
					case MONO_TYPE_I8:
					case MONO_TYPE_U8:
						EMIT_NEW_I8CONST (cfg, *sp, *((gint64 *)addr));
						sp++;
						break;
					case MONO_TYPE_R4:
					case MONO_TYPE_R8:
					case MONO_TYPE_VALUETYPE:
					default:
						is_const = FALSE;
						break;
					}
					if (is_const)
						WJ_ASSUME (cfg, WJ_ASSUME_FOLD, field, wj_ro_field_value (addr, ro_type));
				}

				if (!is_const) {
					// This can happen in case of type load error.
					if (!ins)
						EMIT_NEW_PCONST (cfg, ins, 0);

					MonoInst *load;
					EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, load, field->type, ins->dreg, 0);
					load->flags |= ins_flag;
					*sp++ = load;
				}
			}

field_access_end:
#ifdef HOST_BROWSER
			{ extern int mono_wasm_jit_cast_census, mono_wasm_jit_cast_elim;
			  extern void mono_wasm_jit_cast_census_note_field (MonoCompile *cfg, MonoInst *val, MonoClassField *field);
			  if (G_UNLIKELY (mono_wasm_jit_cast_census || mono_wasm_jit_cast_elim) && COMPILE_WASM (cfg) && (il_op == MONO_CEE_LDFLD || il_op == MONO_CEE_LDSFLD) &&
			      field && sp > stack_start)
				mono_wasm_jit_cast_census_note_field (cfg, sp [-1], field); }
#endif
			if ((il_op == MONO_CEE_LDFLD || il_op == MONO_CEE_LDSFLD) && (ins_flag & MONO_INST_VOLATILE)) {
				/* Volatile loads have acquire semantics, see 12.6.7 in Ecma 335 */
				mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_ACQ);
			}

			ins_flag = 0;
			break;
		}
		case MONO_CEE_STOBJ:
			sp -= 2;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);

			/* FIXME: should check item at sp [1] is compatible with the type of the store. */
			mini_emit_memory_store (cfg, m_class_get_byval_arg (klass), sp [0], sp [1], ins_flag);
			ins_flag = 0;
			inline_costs += 1;
			break;

			/*
			 * Array opcodes
			 */
		case MONO_CEE_NEWARR: {
			MonoInst *len_ins;
			const char *data_ptr;
			int data_size = 0;
			guint32 field_token;

			--sp;

			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);
			if (m_class_get_byval_arg (klass)->type == MONO_TYPE_VOID)
				UNVERIFIED;

			context_used = mini_class_check_context_used (cfg, klass);

			if (sp [0]->type == STACK_I8 && TARGET_SIZEOF_VOID_P == 4) {
				MONO_INST_NEW (cfg, ins, OP_LCONV_TO_OVF_U4);
				ins->sreg1 = sp [0]->dreg;
				ins->type = STACK_I4;
				ins->dreg = alloc_ireg (cfg);
				MONO_ADD_INS (cfg->cbb, ins);
				*sp = mono_decompose_opcode (cfg, ins);
			}

#if defined(TARGET_S390X) || defined(TARGET_POWERPC64)
			/* The array allocator expects a 64-bit input, and we cannot rely
			   on the high bits of a 32-bit result, so we have to extend.  */
			if (sp [0]->type == STACK_I4 && TARGET_SIZEOF_VOID_P == 8) {
				MONO_INST_NEW (cfg, ins, OP_ICONV_TO_I8);
				ins->sreg1 = sp [0]->dreg;
				ins->type = STACK_I8;
				ins->dreg = alloc_ireg (cfg);
				MONO_ADD_INS (cfg->cbb, ins);
				*sp = mono_decompose_opcode (cfg, ins);
			}
#endif

			if (context_used) {
				MonoInst *args [3];
				MonoClass *array_class = mono_class_create_array (klass, 1);
				/* wasm JIT: skip the managed array allocator wrapper, use ves_icall_array_new_specific. */
				MonoMethod *managed_alloc = COMPILE_WASM (cfg) ? NULL : mono_gc_get_managed_array_allocator (array_class);

				/* FIXME: Use OP_NEWARR and decompose later to help abcrem */

				/* vtable */
				args [0] = mini_emit_get_rgctx_klass (cfg, context_used,
					array_class, MONO_RGCTX_INFO_VTABLE);
				/* array len */
				args [1] = sp [0];

				if (managed_alloc)
					ins = mono_emit_method_call (cfg, managed_alloc, args, NULL);
				else
					ins = mono_emit_jit_icall (cfg, ves_icall_array_new_specific, args);
			} else {
				/* Decompose later since it is needed by abcrem */
				MonoClass *array_type = mono_class_create_array (klass, 1);
				MonoVTable *array_vt = mono_class_vtable_checked (array_type, cfg->error);
				gboolean newarr_inline = FALSE;
				CHECK_CFG_ERROR;
				CHECK_TYPELOAD (array_type);
				(void) array_vt;

#if HOST_BROWSER
				/* C3 (MONO_WASM_JIT_NEWARR_INLINE): the TLAB bump inline, the icall when it yields 0 -- handle_alloc's
				 * shape for objects (R305). ABCREM, the reason OP_NEWARR is decomposed late, is off for the wasm JIT. */
				if (COMPILE_WASM (cfg) && !cfg->after_method_to_ir && array_vt) {
					extern int mono_wasm_jit_newarr_inline;
					extern int mono_gc_wasm_inline_array_max (MonoClass *array_class, int *esize);
					int esize = 0, nmax = mono_wasm_jit_newarr_inline ? mono_gc_wasm_inline_array_max (array_type, &esize) : 0;
					if (nmax > 0 && nmax < (1 << 23)) {
						MonoBasicBlock *slow_bb, *end_bb;
						MonoInst *fast, *iargs [2], *call;
						NEW_BBLOCK (cfg, slow_bb);
						NEW_BBLOCK (cfg, end_bb);
						MONO_INST_NEW (cfg, fast, OP_WASM_JIT_NEWARR_FAST);
						fast->dreg = alloc_ireg_ref (cfg);
						fast->sreg1 = sp [0]->dreg;
						fast->inst_p0 = array_vt;
						fast->inst_c1 = (nmax << 8) | esize;
						fast->type = STACK_OBJ;
						fast->klass = array_type;
						MONO_ADD_INS (cfg->cbb, fast);
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, fast->dreg, 0);
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, slow_bb);
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);
						MONO_START_BB (cfg, slow_bb);
						slow_bb->out_of_line = TRUE;
						EMIT_NEW_VTABLECONST (cfg, iargs [0], array_vt);
						iargs [1] = sp [0];
						call = mono_emit_jit_icall (cfg, ves_icall_array_new_specific, iargs);
						MONO_EMIT_NEW_UNALU (cfg, OP_MOVE, fast->dreg, call->dreg);
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);
						MONO_START_BB (cfg, end_bb);
						mono_wasm_jit_counters [WJC_NEWARR_INLINE_SITES]++;
						ins = fast;
						newarr_inline = TRUE;
					}
				}
#endif
				if (!newarr_inline) {
				MONO_INST_NEW (cfg, ins, OP_NEWARR);
				ins->dreg = alloc_ireg_ref (cfg);
				ins->sreg1 = sp [0]->dreg;
				ins->inst_newa_class = klass;
				ins->type = STACK_OBJ;
				ins->klass = array_type;
				MONO_ADD_INS (cfg->cbb, ins);
				cfg->flags |= MONO_CFG_NEEDS_DECOMPOSE;
				cfg->cbb->needs_decompose = TRUE;

				/* Needed so mono_emit_load_get_addr () gets called */
				mono_get_got_var (cfg);
				}
			}

			len_ins = sp [0];
			ip += 5;
			*sp++ = ins;
			inline_costs += 1;

			/*
			 * we inline/optimize the initialization sequence if possible.
			 * we should also allocate the array as not cleared, since we spend as much time clearing to 0 as initializing
			 * for small sizes open code the memcpy
			 * ensure the rva field is big enough
			 */
			if ((cfg->opt & MONO_OPT_INTRINS) && next_ip < end
					&& ip_in_bb (cfg, cfg->cbb, next_ip)
					&& (len_ins->opcode == OP_ICONST)
					&& (data_ptr = initialize_array_data (cfg, method,
						cfg->compile_aot, next_ip, end, klass,
						GTMREG_TO_UINT32 (len_ins->inst_c0), &data_size, &field_token,
						&il_op, &next_ip))) {
				MonoMethod *memcpy_method = mini_get_memcpy_method ();
				MonoInst *iargs [3];
				int add_reg = alloc_ireg_mp (cfg);

				EMIT_NEW_BIALU_IMM (cfg, iargs [0], OP_PADD_IMM, add_reg, ins->dreg, MONO_STRUCT_OFFSET (MonoArray, vector));
				if (cfg->compile_aot) {
					EMIT_NEW_AOTCONST_TOKEN (cfg, iargs [1], MONO_PATCH_INFO_RVA, m_class_get_image (method->klass), field_token, STACK_PTR, NULL);
				} else {
					EMIT_NEW_PCONST (cfg, iargs [1], WJ_NAMED (cfg, data_ptr, WJ_SYM_RVA, data_ptr));
				}
				EMIT_NEW_ICONST (cfg, iargs [2], data_size);
				mono_emit_method_call (cfg, memcpy_method, iargs, NULL);
			}

			break;
		}
		case MONO_CEE_LDLEN:
			--sp;
			if (sp [0]->type != STACK_OBJ)
				UNVERIFIED;

			MONO_INST_NEW (cfg, ins, OP_LDLEN);
			ins->dreg = alloc_preg (cfg);
			ins->sreg1 = sp [0]->dreg;
			ins->inst_imm = MONO_STRUCT_OFFSET (MonoArray, max_length);
			ins->type = STACK_I4;
			/* This flag will be inherited by the decomposition */
			ins->flags |= MONO_INST_FAULT | MONO_INST_INVARIANT_LOAD;
			MONO_ADD_INS (cfg->cbb, ins);
			cfg->flags |= MONO_CFG_NEEDS_DECOMPOSE;
			cfg->cbb->needs_decompose = TRUE;
			MONO_EMIT_NEW_UNALU (cfg, OP_NOT_NULL, -1, sp [0]->dreg);
			*sp++ = ins;
			break;
		case MONO_CEE_LDELEMA:
			sp -= 2;
			if (sp [0]->type != STACK_OBJ)
				UNVERIFIED;

			cfg->flags |= MONO_CFG_HAS_LDELEMA;

			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);
			/* we need to make sure that this array is exactly the type it needs
			 * to be for correctness. the wrappers are lax with their usage
			 * so we need to ignore them here
			 */
			if (!m_class_is_valuetype (klass) && method->wrapper_type == MONO_WRAPPER_NONE && !readonly) {
				MonoClass *array_class = mono_class_create_array (klass, 1);
				mini_emit_check_array_type (cfg, sp [0], array_class);
				CHECK_TYPELOAD (array_class);
			}

			readonly = FALSE;
			ins = mini_emit_ldelema_1_ins (cfg, klass, sp [0], sp [1], TRUE, FALSE);
			*sp++ = ins;
			break;
		case MONO_CEE_LDELEM:
		case MONO_CEE_LDELEM_I1:
		case MONO_CEE_LDELEM_U1:
		case MONO_CEE_LDELEM_I2:
		case MONO_CEE_LDELEM_U2:
		case MONO_CEE_LDELEM_I4:
		case MONO_CEE_LDELEM_U4:
		case MONO_CEE_LDELEM_I8:
		case MONO_CEE_LDELEM_I:
		case MONO_CEE_LDELEM_R4:
		case MONO_CEE_LDELEM_R8:
		case MONO_CEE_LDELEM_REF: {
			MonoInst *addr;

			sp -= 2;

			if (il_op == MONO_CEE_LDELEM) {
				klass = mini_get_class (method, token, generic_context);
				CHECK_TYPELOAD (klass);
				mono_class_init_internal (klass);
			}
			else
				klass = array_access_to_klass (il_op);

			if (sp [0]->type != STACK_OBJ)
				UNVERIFIED;

			cfg->flags |= MONO_CFG_HAS_LDELEMA;

			if (mini_is_gsharedvt_variable_klass (klass)) {
				// FIXME-VT: OP_ICONST optimization
				addr = mini_emit_ldelema_1_ins (cfg, klass, sp [0], sp [1], TRUE, FALSE);
				EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), addr->dreg, 0);
				ins->opcode = OP_LOADV_MEMBASE;
			} else if (sp [1]->opcode == OP_ICONST) {
				int array_reg = sp [0]->dreg;
				int index_reg = sp [1]->dreg;
				size_t offset = (mono_class_array_element_size (klass) * sp [1]->inst_c0) + MONO_STRUCT_OFFSET (MonoArray, vector);

				if (SIZEOF_REGISTER == 8 && COMPILE_LLVM (cfg) && sp [1]->inst_c0 < 0)
					MONO_EMIT_NEW_UNALU (cfg, OP_ZEXT_I4, index_reg, index_reg);

				MONO_EMIT_BOUNDS_CHECK (cfg, array_reg, MonoArray, max_length, index_reg, FALSE);
				EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), array_reg, (target_mgreg_t)offset);
			} else {
				addr = mini_emit_ldelema_1_ins (cfg, klass, sp [0], sp [1], TRUE, FALSE);
				EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (klass), addr->dreg, 0);
			}
#ifdef HOST_BROWSER
			{ extern int mono_wasm_jit_cast_census, mono_wasm_jit_cast_elim;
			  extern void mono_wasm_jit_cast_census_note_elem (MonoCompile *cfg, MonoInst *load, MonoInst *arr);
			  /* CAST_ELIM bit 64: the element's class is its array's element class (type-checking.c) */
			  if (G_UNLIKELY (mono_wasm_jit_cast_census || mono_wasm_jit_cast_elim) && COMPILE_WASM (cfg) && ins->type == STACK_OBJ &&
			      !mini_is_gsharedvt_variable_klass (klass))
				mono_wasm_jit_cast_census_note_elem (cfg, ins, sp [0]); }
#endif
			*sp++ = ins;
			break;
		}
		case MONO_CEE_STELEM_I:
		case MONO_CEE_STELEM_I1:
		case MONO_CEE_STELEM_I2:
		case MONO_CEE_STELEM_I4:
		case MONO_CEE_STELEM_I8:
		case MONO_CEE_STELEM_R4:
		case MONO_CEE_STELEM_R8:
		case MONO_CEE_STELEM_REF:
		case MONO_CEE_STELEM: {
			sp -= 3;

			cfg->flags |= MONO_CFG_HAS_LDELEMA;

			if (il_op == MONO_CEE_STELEM) {
				klass = mini_get_class (method, token, generic_context);
				CHECK_TYPELOAD (klass);
				mono_class_init_internal (klass);
			}
			else
				klass = array_access_to_klass (il_op);

			if (sp [0]->type != STACK_OBJ)
				UNVERIFIED;

			sp [2] = convert_value (cfg, m_class_get_byval_arg (klass), sp [2]);
			mini_emit_array_store (cfg, klass, sp, TRUE);

			inline_costs += 1;
			break;
		}
		case MONO_CEE_CKFINITE: {
			--sp;

			if (cfg->llvm_only) {
				MonoInst *iargs [1];

				iargs [0] = sp [0];
				*sp++ = mono_emit_jit_icall (cfg, mono_ckfinite, iargs);
			} else  {
				sp [0] = convert_value (cfg, m_class_get_byval_arg (mono_defaults.double_class), sp [0]);
				MONO_INST_NEW (cfg, ins, OP_CKFINITE);
				ins->sreg1 = sp [0]->dreg;
				ins->dreg = alloc_freg (cfg);
				ins->type = STACK_R8;
				MONO_ADD_INS (cfg->cbb, ins);

				*sp++ = mono_decompose_opcode (cfg, ins);
			}

			break;
		}
		case MONO_CEE_REFANYVAL: {
			MonoInst *src_var, *src;

			int klass_reg = alloc_preg (cfg);
			int dreg = alloc_preg (cfg);

			GSHAREDVT_FAILURE (il_op);

			MONO_INST_NEW (cfg, ins, il_op);
			--sp;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);

			context_used = mini_class_check_context_used (cfg, klass);

			// FIXME:
			src_var = get_vreg_to_inst (cfg, sp [0]->dreg);
			if (!src_var)
				src_var = mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (mono_defaults.typed_reference_class), OP_LOCAL, sp [0]->dreg);
			EMIT_NEW_VARLOADA (cfg, src, src_var, src_var->inst_vtype);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, src->dreg, MONO_STRUCT_OFFSET (MonoTypedRef, klass));

			if (context_used) {
				MonoInst *klass_ins;

				klass_ins = mini_emit_get_rgctx_klass (cfg, context_used,
						klass, MONO_RGCTX_INFO_KLASS);

				// FIXME:
				MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, klass_reg, klass_ins->dreg);
				MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");
			} else {
				mini_emit_class_check (cfg, klass_reg, klass);
			}
			EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, dreg, src->dreg, MONO_STRUCT_OFFSET (MonoTypedRef, value));
			ins->type = STACK_MP;
			ins->klass = klass;
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MKREFANY: {
			MonoInst *loc, *addr;

			GSHAREDVT_FAILURE (il_op);

			MONO_INST_NEW (cfg, ins, il_op);
			--sp;
			klass = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (klass);

			context_used = mini_class_check_context_used (cfg, klass);

			loc = mono_compile_create_var (cfg, m_class_get_byval_arg (mono_defaults.typed_reference_class), OP_LOCAL);
			EMIT_NEW_TEMPLOADA (cfg, addr, loc->inst_c0);

			MonoInst *const_ins = mini_emit_get_rgctx_klass (cfg, context_used, klass, MONO_RGCTX_INFO_KLASS);
			int type_reg = alloc_preg (cfg);

			MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREP_MEMBASE_REG, addr->dreg, MONO_STRUCT_OFFSET (MonoTypedRef, klass), const_ins->dreg);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ADD_IMM, type_reg, const_ins->dreg, m_class_offsetof_byval_arg ());
			MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREP_MEMBASE_REG, addr->dreg, MONO_STRUCT_OFFSET (MonoTypedRef, type), type_reg);

			MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREP_MEMBASE_REG, addr->dreg, MONO_STRUCT_OFFSET (MonoTypedRef, value), sp [0]->dreg);

			EMIT_NEW_TEMPLOAD (cfg, ins, loc->inst_c0);
			ins->type = STACK_VTYPE;
			ins->klass = mono_defaults.typed_reference_class;
			*sp++ = ins;
			break;
		}
		case MONO_CEE_LDTOKEN: {
			gpointer handle;
			MonoClass *handle_class;

			if (method->wrapper_type == MONO_WRAPPER_DYNAMIC_METHOD ||
					method->wrapper_type == MONO_WRAPPER_SYNCHRONIZED) {
				handle = mono_method_get_wrapper_data (method, n);
				handle_class = (MonoClass *)mono_method_get_wrapper_data (method, n + 1);
				if (handle_class == mono_defaults.typehandle_class)
					handle = m_class_get_byval_arg ((MonoClass*)handle);
			}
			else {
				handle = mono_ldtoken_checked (image, n, &handle_class, generic_context, cfg->error);
				CHECK_CFG_ERROR;
			}
			if (!handle)
				LOAD_ERROR;
			mono_class_init_internal (handle_class);
			if (cfg->gshared) {
				if (mono_metadata_token_table (n) == MONO_TABLE_TYPEDEF ||
						mono_metadata_token_table (n) == MONO_TABLE_TYPEREF) {
					/* This case handles ldtoken
					   of an open type, like for
					   typeof(Gen<>). */
					context_used = 0;
				} else if (handle_class == mono_defaults.typehandle_class) {
					context_used = mini_class_check_context_used (cfg, mono_class_from_mono_type_internal ((MonoType *)handle));
				} else if (handle_class == mono_defaults.fieldhandle_class)
					context_used = mini_class_check_context_used (cfg, m_field_get_parent (((MonoClassField*)handle)));
				else if (handle_class == mono_defaults.methodhandle_class)
					context_used = mini_method_check_context_used (cfg, (MonoMethod *)handle);
				else
					g_assert_not_reached ();
			}

			{
				if ((next_ip + 4 < end) && ip_in_bb (cfg, cfg->cbb, next_ip) &&
					((next_ip [0] == CEE_CALL) || (next_ip [0] == CEE_CALLVIRT)) &&
					(cmethod = mini_get_method (cfg, method, read32 (next_ip + 1), NULL, generic_context)) &&
					(cmethod->klass == mono_defaults.systemtype_class) &&
					(strcmp (cmethod->name, "GetTypeFromHandle") == 0)) {
					MonoClass *tclass = mono_class_from_mono_type_internal ((MonoType *)handle);

					mono_class_init_internal (tclass);

					// Optimize to true/false if next instruction is `call instance bool Type::get_IsValueType()`
					guchar *is_vt_ip;
					guint32 is_vt_token;
					if ((is_vt_ip = il_read_call (next_ip + 5, end, &is_vt_token)) && ip_in_bb (cfg, cfg->cbb, is_vt_ip)) {
						MonoMethod *is_vt_method = mini_get_method (cfg, method, is_vt_token, NULL, generic_context);
						if (is_vt_method->klass == mono_defaults.systemtype_class &&
							!mini_is_gsharedvt_variable_klass (tclass) &&
							!mono_class_is_open_constructed_type (m_class_get_byval_arg (tclass)) &&
							!strcmp ("get_IsValueType", is_vt_method->name)) {
							next_ip = is_vt_ip;
							EMIT_NEW_ICONST (cfg, ins, m_class_is_valuetype (tclass) ? 1 : 0);
							ins->type = STACK_I4;
							*sp++ = ins;
							break;
						}
					}

					if (context_used) {
						MONO_INST_NEW (cfg, ins, OP_RTTYPE);
						ins->dreg = alloc_ireg_ref (cfg);
						ins->inst_p0 = tclass;
						ins->type = STACK_OBJ;
						MONO_ADD_INS (cfg->cbb, ins);
						cfg->flags |= MONO_CFG_NEEDS_DECOMPOSE;
						cfg->cbb->needs_decompose = TRUE;
					} else if (cfg->compile_aot) {
						if (method->wrapper_type) {
							error_init (error); //got to do it since there are multiple conditionals below
							if (mono_class_get_checked (m_class_get_image (tclass), m_class_get_type_token (tclass), error) == tclass && !generic_context) {
								/* Special case for static synchronized wrappers */
								EMIT_NEW_TYPE_FROM_HANDLE_CONST (cfg, ins, m_class_get_image (tclass), m_class_get_type_token (tclass), generic_context);
							} else {
								mono_error_cleanup (error); /* FIXME don't swallow the error */
								/* FIXME: n is not a normal token */
								DISABLE_AOT (cfg);
								EMIT_NEW_PCONST (cfg, ins, NULL);
							}
						} else {
							EMIT_NEW_TYPE_FROM_HANDLE_CONST (cfg, ins, image, n, generic_context);
						}
					} else {
						MonoReflectionType *rt = mono_type_get_object_checked ((MonoType *)handle, cfg->error);
						CHECK_CFG_ERROR;
						EMIT_NEW_PCONST (cfg, ins, rt);
#ifdef HOST_BROWSER
						/* wasm JIT: capture the freshly-resolved movable reflection Type into the GC-tracked
						 * literal table now; the emitter loads it from the stable slot (see the ldstr site). */
						if (cfg->compile_wasm && ins->inst_p0) {
							extern gpointer mono_wasm_jit_intern_literal (MonoObject *o);
							ins->inst_p1 = mono_wasm_jit_intern_literal ((MonoObject *) ins->inst_p0);
							WJ_LIT_NOTE (cfg, ins);
						}
#endif
					}
					ins->type = STACK_OBJ;
					ins->klass = mono_defaults.runtimetype_class;
					il_op = (MonoOpcodeEnum)next_ip [0];
					next_ip += 5;
				} else {
					MonoInst *addr, *vtvar;

					vtvar = mono_compile_create_var (cfg, m_class_get_byval_arg (handle_class), OP_LOCAL);

					if (context_used) {
						if (handle_class == mono_defaults.typehandle_class) {
							ins = mini_emit_get_rgctx_klass (cfg, context_used,
									mono_class_from_mono_type_internal ((MonoType *)handle),
									MONO_RGCTX_INFO_TYPE);
						} else if (handle_class == mono_defaults.methodhandle_class) {
							ins = emit_get_rgctx_method (cfg, context_used,
									(MonoMethod *)handle, MONO_RGCTX_INFO_METHOD);
						} else if (handle_class == mono_defaults.fieldhandle_class) {
							ins = emit_get_rgctx_field (cfg, context_used,
									(MonoClassField *)handle, MONO_RGCTX_INFO_CLASS_FIELD);
						} else {
							g_assert_not_reached ();
						}
					} else if (cfg->compile_aot) {
						EMIT_NEW_LDTOKENCONST (cfg, ins, image, n, generic_context);
					} else {
						EMIT_NEW_PCONST (cfg, ins, WJ_NAMED (cfg, handle, handle_class == mono_defaults.methodhandle_class ? WJ_SYM_METHOD :
							handle_class == mono_defaults.fieldhandle_class ? WJ_SYM_PATCH + MONO_PATCH_INFO_FIELD : WJ_SYM_HANDLE, handle));
					}

					EMIT_NEW_TEMPLOADA (cfg, addr, vtvar->inst_c0);
					MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, addr->dreg, 0, ins->dreg);
					EMIT_NEW_TEMPLOAD (cfg, ins, vtvar->inst_c0);
					if (handle_class == mono_defaults.fieldhandle_class) {
						ins->opcode = OP_LDTOKEN_FIELD;
						ins->inst_c0 = n;
						ins->inst_p1 = handle;

						cfg->flags |= MONO_CFG_NEEDS_DECOMPOSE;
						cfg->cbb->needs_decompose = TRUE;
					}

				}
			}

			*sp++ = ins;
			break;
		}
		case MONO_CEE_THROW:
			if (sp [-1]->type != STACK_OBJ)
				UNVERIFIED;

			MONO_INST_NEW (cfg, ins, OP_THROW);
			--sp;
			ins->sreg1 = sp [0]->dreg;
			cfg->cbb->out_of_line = TRUE;
			MONO_ADD_INS (cfg->cbb, ins);
			MONO_INST_NEW (cfg, ins, OP_NOT_REACHED);
			MONO_ADD_INS (cfg->cbb, ins);
			sp = stack_start;

			link_bblock (cfg, cfg->cbb, end_bblock);
			start_new_bblock = 1;
			/* This can complicate code generation for llvm since the return value might not be defined */
			if (COMPILE_LLVM (cfg))
				INLINE_FAILURE ("throw");
			break;
		case MONO_CEE_ENDFINALLY: {
			int clause_index = ip_get_finally_clause_index (cfg, GPTRDIFF_TO_INT (ip - header->code));

			if (clause_index < 0)
				UNVERIFIED;
			/* mono_save_seq_point_info () depends on this */
			if (sp != stack_start)
				emit_seq_point (cfg, method, ip, FALSE, FALSE);
			MONO_INST_NEW (cfg, ins, OP_ENDFINALLY);
			MONO_ADD_INS (cfg->cbb, ins);

			if (llvm_clause_endfinally_bbs)
				llvm_clause_endfinally_bbs [clause_index] = g_slist_prepend_mempool (cfg->mempool, llvm_clause_endfinally_bbs [clause_index], cfg->cbb);

			start_new_bblock = 1;
			ins_has_side_effect = FALSE;

			/*
			 * Control will leave the method so empty the stack, otherwise
			 * the next basic block will start with a nonempty stack.
			 */
			while (sp != stack_start) {
				sp--;
			}
			break;
		}
		case MONO_CEE_LEAVE:
		case MONO_CEE_LEAVE_S: {
			GList *handlers;

			/* empty the stack */
			g_assert (sp >= stack_start);
			sp = stack_start;

			/*
			 * If this leave statement is in a catch block, check for a
			 * pending exception, and rethrow it if necessary.
			 * We avoid doing this in runtime invoke wrappers, since those are called
			 * by native code which excepts the wrapper to catch all exceptions.
			 */
			for (unsigned int i = 0; i < header->num_clauses; ++i) {
				MonoExceptionClause *clause = &header->clauses [i];

				/*
				 * Use <= in the final comparison to handle clauses with multiple
				 * leave statements, like in bug #78024.
				 * The ordering of the exception clauses guarantees that we find the
				 * innermost clause.
				 */
				if (MONO_OFFSET_IN_HANDLER (clause, GPTRDIFF_TO_UINT32(ip - header->code)) && (clause->flags == MONO_EXCEPTION_CLAUSE_NONE) && GPTRDIFF_TO_UINT32(ip - header->code + ((il_op == MONO_CEE_LEAVE) ? 5 : 2)) <= (clause->handler_offset + clause->handler_len) && method->wrapper_type != MONO_WRAPPER_RUNTIME_INVOKE) {
					MonoInst *exc_ins;
					MonoBasicBlock *dont_throw;

					/*
					  MonoInst *load;

					  NEW_TEMPLOAD (cfg, load, mono_find_exvar_for_offset (cfg, clause->handler_offset)->inst_c0);
					*/

					exc_ins = mono_emit_jit_icall (cfg, mono_thread_get_undeniable_exception, NULL);

					NEW_BBLOCK (cfg, dont_throw);

					/*
					 * Currently, we always rethrow the abort exception, despite the
					 * fact that this is not correct. See thread6.cs for an example.
					 * But propagating the abort exception is more important than
					 * getting the semantics right.
					 */
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, exc_ins->dreg, 0);
					MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, dont_throw);
					MONO_EMIT_NEW_UNALU (cfg, OP_THROW, -1, exc_ins->dreg);

					MONO_START_BB (cfg, dont_throw);
				}
			}

#ifdef ENABLE_LLVM
			cfg->cbb->try_end = (intptr_t)(ip - header->code);
#endif

			if ((handlers = mono_find_leave_clauses (cfg, ip, target))) {
				GList *tmp;
				/*
				 * For each finally clause that we exit we need to invoke the finally block.
				 * After each invocation we need to add try holes for all the clauses that
				 * we already exited.
				 */
				for (tmp = handlers; tmp; tmp = tmp->next) {
					MonoLeaveClause *leave = (MonoLeaveClause *) tmp->data;
					MonoExceptionClause *clause = leave->clause;

					if (clause->flags != MONO_EXCEPTION_CLAUSE_FINALLY)
						continue;

					MonoInst *abort_exc = (MonoInst *)mono_find_exvar_for_offset (cfg, wj_eh_key (cfg, clause->handler_offset));
					MonoBasicBlock *dont_throw;

					/*
					 * Emit instrumentation code before linking the basic blocks below as this
					 * will alter cfg->cbb.
					 */
					mini_profiler_emit_call_finally (cfg, header, ip, leave->index, clause);

					tblock = cfg->cil_offset_to_bb [clause->handler_offset];
					g_assert (tblock);
					link_bblock (cfg, cfg->cbb, tblock);

					MONO_EMIT_NEW_PCONST (cfg, abort_exc->dreg, 0);

					MONO_INST_NEW (cfg, ins, OP_CALL_HANDLER);
					ins->inst_target_bb = tblock;
					ins->inst_eh_blocks = tmp;
					MONO_ADD_INS (cfg->cbb, ins);
					cfg->cbb->has_call_handler = 1;

					/* The wasm emitter enters the finally by a jump, and leaves it to the target of the branch after the call: one that is
					 * followed by another call needs a block of its own to go on in. */
					if (COMPILE_WASM (cfg)) {
						GList *more = tmp->next;
						while (more && ((MonoLeaveClause *) more->data)->clause->flags != MONO_EXCEPTION_CLAUSE_FINALLY)
							more = more->next;
						if (more) {
							MonoBasicBlock *next;
							NEW_BBLOCK (cfg, next);
							MONO_INST_NEW (cfg, ins, OP_BR);
							ins->inst_target_bb = next;
							link_bblock (cfg, cfg->cbb, next);
							MONO_ADD_INS (cfg->cbb, ins);
							MONO_START_BB (cfg, next);
						}
					}

					/* Throw exception if exvar is set */
					/* FIXME Do we need this for calls from catch/filter ? */
					if (!COMPILE_WASM (cfg)) {
						NEW_BBLOCK (cfg, dont_throw);
						MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, abort_exc->dreg, 0);
						MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, dont_throw);
						mono_emit_jit_icall (cfg, ves_icall_thread_finish_async_abort, NULL);
						cfg->cbb->clause_holes = tmp;

						MONO_START_BB (cfg, dont_throw);
						cfg->cbb->clause_holes = tmp;
					}
					/* COMPILE_WASM: skip the async-abort propagation check — thread abort does not
					 * exist on wasm (no async suspension of managed code; Thread.Abort is PNSE), and
					 * the check breaks the leave into a shape the wasm emitter's OP_CALL_HANDLER
					 * continuation (finally_ind = the following OP_BR's target bb) cannot express —
					 * it was THE dominant "finally: complex call_handler continuation" bail. */

					if (llvm_clause_leave_target_bbs) {
						MonoBasicBlock *target_bb;
						GET_BBLOCK (cfg, target_bb, target);
						llvm_clause_leave_target_bbs [leave->index] = g_slist_prepend_mempool (cfg->mempool, llvm_clause_leave_target_bbs [leave->index], target_bb);
					}
				}
			}

			MONO_INST_NEW (cfg, ins, OP_BR);
			MONO_ADD_INS (cfg->cbb, ins);
			GET_BBLOCK (cfg, tblock, target);
			link_bblock (cfg, cfg->cbb, tblock);
			ins->inst_target_bb = tblock;

			start_new_bblock = 1;
			break;
		}

		/*
		 * Mono specific opcodes
		 */

		case MONO_CEE_MONO_ICALL: {
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			const MonoJitICallId jit_icall_id = (MonoJitICallId)token;
			MonoJitICallInfo * const jit_icall_info = mono_find_jit_icall_info (jit_icall_id);

#ifndef MONO_ARCH_HAVE_SWIFTCALL
			if (mono_method_signature_has_ext_callconv (method->signature, MONO_EXT_CALLCONV_SWIFTCALL)) {
				// Swift calling convention is not supported on this platform.
				emit_not_supported_failure (cfg);
			}
#endif

			CHECK_STACK (jit_icall_info->sig->param_count);
			sp -= jit_icall_info->sig->param_count;

			if (token == MONO_JIT_ICALL_mono_threads_attach_coop) {
				MonoInst *addr;
				MonoBasicBlock *next_bb;

				if (cfg->compile_aot) {
					/*
					 * This is called on unattached threads, so it cannot go through the trampoline
					 * infrastructure. Use an indirect call through a got slot initialized at load time
					 * instead.
					 */
					EMIT_NEW_AOTCONST (cfg, addr, MONO_PATCH_INFO_JIT_ICALL_ADDR_NOCALL, GUINT_TO_POINTER (jit_icall_id));
					ins = mini_emit_calli (cfg, jit_icall_info->sig, sp, addr, NULL, NULL);
				} else {
					ins = mono_emit_jit_icall_id (cfg, jit_icall_id, sp);
				}

				/*
				 * Parts of the initlocals code needs to come after this, since it might call methods like memset.
				 * Also profiling needs to be after attach.
				 */
				init_localsbb2 = cfg->cbb;
				NEW_BBLOCK (cfg, next_bb);
				MONO_START_BB (cfg, next_bb);
			} else {
				if (token == MONO_JIT_ICALL_mono_threads_detach_coop) {
					/* can't emit profiling code after a detach, so emit it now */
					mini_profiler_emit_leave (cfg, NULL);
					detached_before_ret = TRUE;
				}
				ins = mono_emit_jit_icall_id (cfg, jit_icall_id, sp);
			}

			if (!MONO_TYPE_IS_VOID (jit_icall_info->sig->ret))
				*sp++ = ins;

			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;
		}

		MonoJumpInfoType ldptr_type;

		case MONO_CEE_MONO_LDPTR_CARD_TABLE:
			ldptr_type = MONO_PATCH_INFO_GC_CARD_TABLE_ADDR;
			goto mono_ldptr;
		case MONO_CEE_MONO_LDPTR_NURSERY_START:
			ldptr_type = MONO_PATCH_INFO_GC_NURSERY_START;
			goto mono_ldptr;
		case MONO_CEE_MONO_LDPTR_NURSERY_BITS:
			ldptr_type = MONO_PATCH_INFO_GC_NURSERY_BITS;
			goto mono_ldptr;
		case MONO_CEE_MONO_LDPTR_INT_REQ_FLAG:
			ldptr_type = MONO_PATCH_INFO_INTERRUPTION_REQUEST_FLAG;
			goto mono_ldptr;
		case MONO_CEE_MONO_LDPTR_PROFILER_ALLOCATION_COUNT:
			ldptr_type = MONO_PATCH_INFO_PROFILER_ALLOCATION_COUNT;
mono_ldptr:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			ins = mini_emit_runtime_constant (cfg, ldptr_type, NULL);
			*sp++ = ins;
			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;

		case MONO_CEE_MONO_LDPTR: {
			gpointer ptr;

			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			ptr = mono_method_get_wrapper_data (method, token);
			EMIT_NEW_PCONST (cfg, ins, WJ_NAMED (cfg, ptr, WJ_SYM_PTR, ptr));
			*sp++ = ins;
			inline_costs += CALL_COST * MIN(10, num_calls++);
			/* Can't embed random pointers into AOT code */
			DISABLE_AOT (cfg);
			break;
		}
		case MONO_CEE_MONO_JIT_ICALL_ADDR:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			EMIT_NEW_JIT_ICALL_ADDRCONST (cfg, ins, GUINT_TO_POINTER (token));
			*sp++ = ins;
			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;

		case MONO_CEE_MONO_ICALL_ADDR: {
			gpointer ptr;

			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);

			cmethod = (MonoMethod *)mono_method_get_wrapper_data (method, token);

			if (cfg->compile_aot) {
				if (cfg->direct_pinvoke && ip + 6 < end && (ip [6] == CEE_POP)) {
					/*
					 * This is generated by emit_native_wrapper () to resolve the pinvoke address
					 * before the call, its not needed when using direct pinvoke.
					 * This is not an optimization, but its used to avoid looking up pinvokes
					 * on platforms which don't support dlopen ().
					 */
					EMIT_NEW_PCONST (cfg, ins, NULL);
				} else {
					EMIT_NEW_AOTCONST (cfg, ins, MONO_PATCH_INFO_ICALL_ADDR, cmethod);
				}
			} else {
				ptr = mono_lookup_internal_call (cmethod);
				g_assert (ptr);
				EMIT_NEW_PCONST (cfg, ins, ptr);
			}
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MONO_VTADDR: {
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			MonoInst *src_var, *src;

			--sp;

			// FIXME:
			src_var = get_vreg_to_inst (cfg, sp [0]->dreg);
			EMIT_NEW_VARLOADA ((cfg), (src), src_var, src_var->inst_vtype);
			*sp++ = src;
			break;
		}
		case MONO_CEE_MONO_NEWOBJ: {
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			MonoInst *iargs [2];

			klass = (MonoClass *)mono_method_get_wrapper_data (method, token);
			mono_class_init_internal (klass);
			NEW_CLASSCONST (cfg, iargs [0], klass);
			MONO_ADD_INS (cfg->cbb, iargs [0]);
			*sp++ = mono_emit_jit_icall (cfg, ves_icall_object_new, iargs);
			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;
		}
		case MONO_CEE_MONO_OBJADDR:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			--sp;
			MONO_INST_NEW (cfg, ins, OP_MOVE);
			ins->dreg = alloc_ireg_mp (cfg);
			ins->sreg1 = sp [0]->dreg;
			ins->type = STACK_MP;
			MONO_ADD_INS (cfg->cbb, ins);
			*sp++ = ins;
			break;
		case MONO_CEE_MONO_LDNATIVEOBJ:
			/*
			 * Similar to LDOBJ, but instead load the unmanaged
			 * representation of the vtype to the stack.
			 */
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			--sp;
			klass = (MonoClass *)mono_method_get_wrapper_data (method, token);
			g_assert (m_class_is_valuetype (klass));
			mono_class_init_internal (klass);

			{
				MonoInst *src, *dest, *temp;

				src = sp [0];
				temp = mono_compile_create_var (cfg, m_class_get_byval_arg (klass), OP_LOCAL);
				temp->backend.is_pinvoke = 1;
				EMIT_NEW_TEMPLOADA (cfg, dest, temp->inst_c0);
				mini_emit_memory_copy (cfg, dest, src, klass, TRUE, 0);

				EMIT_NEW_TEMPLOAD (cfg, dest, temp->inst_c0);
				dest->type = STACK_VTYPE;
				dest->klass = klass;

				*sp ++ = dest;
			}
			break;
		case MONO_CEE_MONO_RETOBJ: {
			/*
			 * Same as RET, but return the native representation of a vtype
			 * to the caller.
			 */
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			g_assert (cfg->ret);
			g_assert (mono_method_signature_internal (method)->pinvoke);
			--sp;

			klass = (MonoClass *)mono_method_get_wrapper_data (method, token);

			if (!cfg->vret_addr) {
				g_assert (cfg->ret_var_is_local);

				EMIT_NEW_VARLOADA (cfg, ins, cfg->ret, cfg->ret->inst_vtype);
			} else {
				EMIT_NEW_RETLOADA (cfg, ins);
			}
			mini_emit_memory_copy (cfg, ins, sp [0], klass, TRUE, 0);

			if (sp != stack_start)
				UNVERIFIED;

			if (!detached_before_ret)
				mini_profiler_emit_leave (cfg, sp [0]);

			MONO_INST_NEW (cfg, ins, OP_BR);
			ins->inst_target_bb = end_bblock;
			MONO_ADD_INS (cfg->cbb, ins);
			link_bblock (cfg, cfg->cbb, end_bblock);
			start_new_bblock = 1;
			break;
		}
		case MONO_CEE_MONO_SAVE_LMF:
		case MONO_CEE_MONO_RESTORE_LMF:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			break;
		case MONO_CEE_MONO_CLASSCONST:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			EMIT_NEW_CLASSCONST (cfg, ins, mono_method_get_wrapper_data (method, token));
			*sp++ = ins;
			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;
		case MONO_CEE_MONO_METHODCONST:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			EMIT_NEW_METHODCONST (cfg, ins, mono_method_get_wrapper_data (method, token));
			*sp++ = ins;
			break;
		case MONO_CEE_MONO_PINVOKE_ADDR_CACHE: {
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			MonoMethod *pinvoke_method = (MonoMethod*)mono_method_get_wrapper_data (method, token);
			/* This is a memory slot used by the wrapper */
			if (cfg->compile_aot) {
				EMIT_NEW_AOTCONST (cfg, ins, MONO_PATCH_INFO_METHOD_PINVOKE_ADDR_CACHE, pinvoke_method);
			} else {
				gpointer addr = mono_mem_manager_alloc0 (cfg->mem_manager, sizeof (gpointer));
				EMIT_NEW_PCONST (cfg, ins, WJ_NAMED (cfg, addr, WJ_SYM_PATCH + MONO_PATCH_INFO_METHOD_PINVOKE_ADDR_CACHE, pinvoke_method));
			}
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MONO_NOT_TAKEN:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			cfg->cbb->out_of_line = TRUE;
			break;
		case MONO_CEE_MONO_TLS: {
			MonoTlsKey key;

			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			key = (MonoTlsKey)n;
			g_assert (key < TLS_KEY_NUM);

			ins = mono_create_tls_get (cfg, key);
			g_assert (ins);
			ins->type = STACK_PTR;
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MONO_DYN_CALL: {
			MonoCallInst *call;

			/* It would be easier to call a trampoline, but that would put an
			 * extra frame on the stack, confusing exception handling. So
			 * implement it inline using an opcode for now.
			 */

			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			if (!cfg->dyn_call_var) {
				cfg->dyn_call_var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
				/* prevent it from being register allocated */
				cfg->dyn_call_var->flags |= MONO_INST_VOLATILE;
			}

			/* Has to use a call inst since local regalloc expects it */
			MONO_INST_NEW_CALL (cfg, call, OP_DYN_CALL);
			ins = (MonoInst*)call;
			sp -= 2;
			ins->sreg1 = sp [0]->dreg;
			ins->sreg2 = sp [1]->dreg;
			MONO_ADD_INS (cfg->cbb, ins);

			cfg->param_area = MAX (cfg->param_area, GINT_TO_UINT(cfg->backend->dyn_call_param_area));
			/* OP_DYN_CALL might need to allocate a dynamically sized param area */
			cfg->flags |= MONO_CFG_HAS_ALLOCA;

			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;
		}
		case MONO_CEE_MONO_MEMORY_BARRIER: {
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			mini_emit_memory_barrier (cfg, (int)n);
			break;
		}
		case MONO_CEE_MONO_ATOMIC_STORE_I4: {
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			g_assert (mono_arch_opcode_supported (OP_ATOMIC_STORE_I4));

			sp -= 2;

			MONO_INST_NEW (cfg, ins, OP_ATOMIC_STORE_I4);
			ins->dreg = sp [0]->dreg;
			ins->sreg1 = sp [1]->dreg;
			ins->backend.memory_barrier_kind = (int)n;
			MONO_ADD_INS (cfg->cbb, ins);
			break;
		}
		case MONO_CEE_MONO_LD_DELEGATE_METHOD_PTR: {
			CHECK_STACK (1);
			--sp;

			int dreg = alloc_preg (cfg);
			EMIT_NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, dreg, sp [0]->dreg, MONO_STRUCT_OFFSET (MonoDelegate, method_ptr));
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MONO_LDVIRTFTN_DELEGATE: {
			CHECK_STACK (2);
			sp -= 2;

			ins = mono_emit_jit_icall (cfg, mono_get_addr_compiled_method, sp);
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MONO_CALLI_EXTRA_ARG: {
			MonoInst *addr;
			MonoInst *arg;

			/*
			 * This is the same as CEE_CALLI, but passes an additional argument
			 * to the called method in llvmonly mode.
			 * This is only used by delegate invoke wrappers to call the
			 * actual delegate method.
			 */
			g_assert (method->wrapper_type == MONO_WRAPPER_DELEGATE_INVOKE);

			ins = NULL;

			cmethod = NULL;
			CHECK_STACK (1);
			--sp;
			addr = *sp;
			fsig = mini_get_signature (method, token, generic_context, cfg->error);
			CHECK_CFG_ERROR;

			if (cfg->llvm_only)
				cfg->signatures = g_slist_prepend_mempool (cfg->mempool, cfg->signatures, fsig);

			n = fsig->param_count + fsig->hasthis + 1;

			CHECK_STACK (n);

			sp -= n;
			arg = sp [n - 1];

			if (cfg->llvm_only) {
				/*
				 * The lowest bit of 'arg' determines whenever the callee uses the gsharedvt
				 * cconv. This is set by mono_init_delegate ().
				 */
				if (cfg->gsharedvt && mini_is_gsharedvt_variable_signature (fsig)) {
					MonoInst *callee = addr;
					MonoInst *call, *localloc_ins;
					MonoBasicBlock *is_gsharedvt_bb, *end_bb;
					int low_bit_reg = alloc_preg (cfg);

					NEW_BBLOCK (cfg, is_gsharedvt_bb);
					NEW_BBLOCK (cfg, end_bb);

					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PAND_IMM, low_bit_reg, arg->dreg, 1);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, low_bit_reg, 0);
					MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, is_gsharedvt_bb);

					/* Normal case: callee uses a normal cconv, have to add an out wrapper */
					addr = emit_get_rgctx_sig (cfg, context_used,
											   fsig, MONO_RGCTX_INFO_SIG_GSHAREDVT_OUT_TRAMPOLINE_CALLI);
					/*
					 * ADDR points to a gsharedvt-out wrapper, have to pass <callee, arg> as an extra arg.
					 */
					MONO_INST_NEW (cfg, ins, OP_LOCALLOC_IMM);
					ins->dreg = alloc_preg (cfg);
					ins->inst_imm = 2 * TARGET_SIZEOF_VOID_P;
					MONO_ADD_INS (cfg->cbb, ins);
					localloc_ins = ins;
					cfg->flags |= MONO_CFG_HAS_ALLOCA;
					MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, localloc_ins->dreg, 0, callee->dreg);
					MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, localloc_ins->dreg, TARGET_SIZEOF_VOID_P, arg->dreg);

					call = mini_emit_extra_arg_calli (cfg, fsig, sp, localloc_ins->dreg, addr);
					MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

					/* Gsharedvt case: callee uses a gsharedvt cconv, no conversion is needed */
					MONO_START_BB (cfg, is_gsharedvt_bb);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PXOR_IMM, arg->dreg, arg->dreg, 1);
					ins = mini_emit_extra_arg_calli (cfg, fsig, sp, arg->dreg, callee);
					ins->dreg = call->dreg;

					MONO_START_BB (cfg, end_bb);
				} else {
					/* Caller uses a normal calling conv */

					MonoInst *callee = addr;
					MonoInst *call, *localloc_ins;
					MonoBasicBlock *is_gsharedvt_bb, *end_bb;
					int low_bit_reg = alloc_preg (cfg);

					NEW_BBLOCK (cfg, is_gsharedvt_bb);
					NEW_BBLOCK (cfg, end_bb);

					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PAND_IMM, low_bit_reg, arg->dreg, 1);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, low_bit_reg, 0);
					MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, is_gsharedvt_bb);

					/* Normal case: callee uses a normal cconv, no conversion is needed */
					call = mini_emit_extra_arg_calli (cfg, fsig, sp, arg->dreg, callee);
					MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);
					/* Gsharedvt case: callee uses a gsharedvt cconv, have to add an in wrapper */
					MONO_START_BB (cfg, is_gsharedvt_bb);
					MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PXOR_IMM, arg->dreg, arg->dreg, 1);
					NEW_AOTCONST (cfg, addr, MONO_PATCH_INFO_GSHAREDVT_IN_WRAPPER, fsig);
					MONO_ADD_INS (cfg->cbb, addr);
					/*
					 * ADDR points to a gsharedvt-in wrapper, have to pass <callee, arg> as an extra arg.
					 */
					MONO_INST_NEW (cfg, ins, OP_LOCALLOC_IMM);
					ins->dreg = alloc_preg (cfg);
					ins->inst_imm = 2 * TARGET_SIZEOF_VOID_P;
					MONO_ADD_INS (cfg->cbb, ins);
					localloc_ins = ins;
					cfg->flags |= MONO_CFG_HAS_ALLOCA;
					MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, localloc_ins->dreg, 0, callee->dreg);
					MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, localloc_ins->dreg, TARGET_SIZEOF_VOID_P, arg->dreg);

					ins = mini_emit_extra_arg_calli (cfg, fsig, sp, localloc_ins->dreg, addr);
					ins->dreg = call->dreg;
					MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

					MONO_START_BB (cfg, end_bb);
				}
			} else {
				/* Same as CEE_CALLI */
				if (cfg->gsharedvt && mini_is_gsharedvt_signature (fsig)) {
					/*
					 * We pass the address to the gsharedvt trampoline in the rgctx reg
					 */
					MonoInst *callee = addr;

					addr = emit_get_rgctx_sig (cfg, context_used,
											   fsig, MONO_RGCTX_INFO_SIG_GSHAREDVT_OUT_TRAMPOLINE_CALLI);
					ins = (MonoInst*)mini_emit_calli (cfg, fsig, sp, addr, NULL, callee);
				} else {
					ins = (MonoInst*)mini_emit_calli (cfg, fsig, sp, addr, NULL, NULL);
				}
			}

			if (!MONO_TYPE_IS_VOID (fsig->ret))
				*sp++ = mono_emit_widen_call_res (cfg, ins, fsig);

			CHECK_CFG_EXCEPTION;

			ins_flag = 0;
			constrained_class = NULL;
			break;
		}
		case MONO_CEE_MONO_LDDOMAIN: {
			MonoDomain *domain = mono_get_root_domain ();
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			EMIT_NEW_PCONST (cfg, ins, cfg->compile_aot ? NULL : WJ_NAMED (cfg, domain, WJ_SYM_PTR, domain));
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MONO_SAVE_LAST_ERROR:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);

			// Just an IL prefix, setting this flag, picked up by call instructions.
			save_last_error = TRUE;
			break;
		case MONO_CEE_MONO_GET_RGCTX_ARG:
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);

			mono_create_rgctx_var (cfg);

			MONO_INST_NEW (cfg, ins, OP_MOVE);
			ins->dreg = alloc_dreg (cfg, STACK_PTR);
			ins->sreg1 = cfg->rgctx_var->dreg;
			ins->type = STACK_PTR;
			MONO_ADD_INS (cfg->cbb, ins);

			*sp++ = ins;
			break;
		case MONO_CEE_MONO_GET_SP: {
			/* Used by COOP only, so this is good enough */
			MonoInst *var = mono_compile_create_var (cfg, mono_get_int_type (), OP_LOCAL);
			EMIT_NEW_VARLOADA (cfg, ins, var, NULL);
			*sp++ = ins;
			break;
		}
		case MONO_CEE_MONO_REMAP_OVF_EXC:
			/* Remap the exception thrown by the next _OVF opcode */
			g_assert (method->wrapper_type != MONO_WRAPPER_NONE);
			ovf_exc = (const char*)mono_method_get_wrapper_data (method, token);
			break;

		case MONO_CEE_ARGLIST: {
			/* somewhat similar to LDTOKEN */
			MonoInst *addr, *vtvar;
			vtvar = mono_compile_create_var (cfg, m_class_get_byval_arg (mono_defaults.argumenthandle_class), OP_LOCAL);

			EMIT_NEW_TEMPLOADA (cfg, addr, vtvar->inst_c0);
			EMIT_NEW_UNALU (cfg, ins, OP_ARGLIST, -1, addr->dreg);

			EMIT_NEW_TEMPLOAD (cfg, ins, vtvar->inst_c0);
			ins->type = STACK_VTYPE;
			ins->klass = mono_defaults.argumenthandle_class;
			*sp++ = ins;
			break;
		}
		case MONO_CEE_CEQ:
		case MONO_CEE_CGT:
		case MONO_CEE_CGT_UN:
		case MONO_CEE_CLT:
		case MONO_CEE_CLT_UN: {
			MonoInst *cmp, *arg1, *arg2;

			sp -= 2;
			arg1 = sp [0];
			arg2 = sp [1];

			/*
			 * The following transforms:
			 *    CEE_CEQ    into OP_CEQ
			 *    CEE_CGT    into OP_CGT
			 *    CEE_CGT_UN into OP_CGT_UN
			 *    CEE_CLT    into OP_CLT
			 *    CEE_CLT_UN into OP_CLT_UN
			 */
			MONO_INST_NEW (cfg, cmp, (OP_CEQ - CEE_CEQ) + ip [1]);

			MONO_INST_NEW (cfg, ins, cmp->opcode);
			cmp->sreg1 = arg1->dreg;
			cmp->sreg2 = arg2->dreg;
			type_from_op (cfg, cmp, arg1, arg2);
			CHECK_TYPE (cmp);
			add_widen_op (cfg, cmp, &arg1, &arg2);
			if ((arg1->type == STACK_I8) || ((TARGET_SIZEOF_VOID_P == 8) && ((arg1->type == STACK_PTR) || (arg1->type == STACK_OBJ) || (arg1->type == STACK_MP))))
				cmp->opcode = OP_LCOMPARE;
			else if (arg1->type == STACK_R4)
				cmp->opcode = OP_RCOMPARE;
			else if (arg1->type == STACK_R8)
				cmp->opcode = OP_FCOMPARE;
			else
				cmp->opcode = OP_ICOMPARE;
			MONO_ADD_INS (cfg->cbb, cmp);
			ins->type = STACK_I4;
			ins->dreg = alloc_dreg (cfg, (MonoStackType)ins->type);
			type_from_op (cfg, ins, arg1, arg2);

			if (cmp->opcode == OP_FCOMPARE || cmp->opcode == OP_RCOMPARE) {
				/*
				 * The backends expect the fceq opcodes to do the
				 * comparison too.
				 */
				ins->sreg1 = cmp->sreg1;
				ins->sreg2 = cmp->sreg2;
				NULLIFY_INS (cmp);
			}
			MONO_ADD_INS (cfg->cbb, ins);
			*sp++ = ins;
			break;
		}
		case MONO_CEE_LDFTN: {
			MonoInst *argconst;
			MonoMethod *cil_method;
			gboolean gshared_static_virtual = FALSE;

			cil_method = cmethod = mini_get_method (cfg, method, n, NULL, generic_context);
			CHECK_CFG_ERROR;

			if (!dont_verify && !cfg->skip_visibility && !mono_method_can_access_method (method, cmethod))
				emit_method_access_failure (cfg, method, cil_method);

			if (constrained_class) {
				if (m_method_is_static (cmethod) && mini_class_check_context_used (cfg, constrained_class)) {
					gshared_static_virtual = TRUE;
				} else {
					cmethod = get_constrained_method (cfg, image, n, cmethod, constrained_class, generic_context);
					CHECK_CFG_ERROR;
					if (mono_class_has_dim_conflicts (constrained_class) &&
							mono_class_is_method_ambiguous (constrained_class, cil_method))
						mono_emit_jit_icall (cfg, mono_throw_ambiguous_implementation, NULL);
					constrained_class = NULL;
				}
			} else {
				// we can't save token info if we have a constrained_class since
				// n no longer represents the token for cmethod
				mono_save_token_info (cfg, image, n, cmethod);
			}

			mono_class_init_internal (cmethod->klass);

			context_used = mini_method_check_context_used (cfg, cmethod);

			const gboolean has_unmanaged_callers_only =
				cmethod->wrapper_type == MONO_WRAPPER_NONE &&
				mono_method_has_unmanaged_callers_only_attribute (cmethod);

			/*
			 * ldftn of a static virtual (static abstract) interface method resolved through gsharedvt
			 * followed by a delegate creation. The target method is only known at runtime (via the rgctx),
			 * so the generic newobj ctor-call fallback below cannot be used: under llvmonly it would call
			 * the runtime delegate ctor with an extra rgctx argument it does not accept, producing a wasm
			 * signature mismatch. Create the delegate directly and let the runtime initialize it from
			 * del->method instead.
			 */
			if (gshared_static_virtual && cfg->llvm_only && (sp > stack_start) && (next_ip + 4 < end) && ip_in_bb (cfg, cfg->cbb, next_ip) && (next_ip [0] == CEE_NEWOBJ)) {
				MonoMethod *ctor_method = mini_get_method (cfg, method, read32 (next_ip + 1), NULL, generic_context);
				if (ctor_method && (m_class_get_parent (ctor_method->klass) == mono_defaults.multicastdelegate_class)) {
					int dele_context_used = mini_class_check_context_used (cfg, ctor_method->klass);
					MonoInst *target_ins = sp [-1];
					MonoInst *method_ins = emit_get_rgctx_virt_method (cfg, -1, constrained_class, cmethod, MONO_RGCTX_INFO_VIRT_METHOD);
					MonoInst *obj = handle_alloc (cfg, ctor_method->klass, FALSE, dele_context_used);

					if (!obj)
						CHECK_CFG_ERROR;

					if (obj) {
						/* Set the target field (typically null for a static method) */
						if (!MONO_INS_IS_PCONST_NULL (target_ins)) {
							if (!mini_debug_options.weak_memory_model)
								mini_emit_memory_barrier (cfg, MONO_MEMORY_BARRIER_REL);
							MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, target), target_ins->dreg);
							if (cfg->gen_write_barriers) {
								MonoInst *ptr;
								int dreg = alloc_preg (cfg);
								EMIT_NEW_BIALU_IMM (cfg, ptr, OP_PADD_IMM, dreg, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, target));
								mini_emit_write_barrier (cfg, ptr, target_ins);
							}
						}
						/* del->method = runtime-resolved implementation; init_delegate derives the rest */
						MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, obj->dreg, MONO_STRUCT_OFFSET (MonoDelegate, method), method_ins->dreg);

						MonoInst *init_args [2];
						init_args [0] = obj;
						EMIT_NEW_PCONST (cfg, init_args [1], NULL);
						mono_emit_jit_icall (cfg, mini_llvmonly_init_delegate, init_args);

						constrained_class = NULL;
						sp --;
						*sp = obj;
						sp ++;
						next_ip += 5;
						il_op = MONO_CEE_NEWOBJ;
						break;
					}
				}
			}

			/*
			 * Optimize the common case of ldftn+delegate creation
			 */
			if (!gshared_static_virtual && (sp > stack_start) && (next_ip + 4 < end) && ip_in_bb (cfg, cfg->cbb, next_ip) && (next_ip [0] == CEE_NEWOBJ)) {
				MonoMethod *ctor_method = mini_get_method (cfg, method, read32 (next_ip + 1), NULL, generic_context);
				if (ctor_method && (m_class_get_parent (ctor_method->klass) == mono_defaults.multicastdelegate_class)) {
					MonoInst *target_ins, *handle_ins;
					MonoMethod *invoke;
					int invoke_context_used;

					if (G_UNLIKELY (has_unmanaged_callers_only)) {
						mono_error_set_not_supported (cfg->error, "Cannot create delegate from method with UnmanagedCallersOnlyAttribute");
						CHECK_CFG_ERROR;
					}

					invoke = mono_get_delegate_invoke_internal (ctor_method->klass);
					if (!invoke || !mono_method_signature_internal (invoke))
						LOAD_ERROR;

					invoke_context_used = mini_method_check_context_used (cfg, invoke);

					target_ins = sp [-1];

					if (!(cmethod->flags & METHOD_ATTRIBUTE_STATIC)) {
						/*BAD IMPL: We must not add a null check for virtual invoke delegates.*/
						if (mono_method_signature_internal (invoke)->param_count == mono_method_signature_internal (cmethod)->param_count) {
							MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, target_ins->dreg, 0);
							MONO_EMIT_NEW_COND_EXC (cfg, EQ, "ArgumentException");
						}
					}

					if ((invoke_context_used == 0 || !cfg->gsharedvt) || cfg->llvm_only) {
						if (cfg->verbose_level > 3)
							g_print ("converting (in B%d: stack: %d) %s", cfg->cbb->block_num, GPTRDIFF_TO_INT (sp - stack_start), mono_disasm_code_one (NULL, method, ip + 6, NULL));
						if ((handle_ins = handle_delegate_ctor (cfg, ctor_method->klass, target_ins, cmethod, context_used, invoke_context_used, FALSE))) {
							sp --;
							*sp = handle_ins;
							CHECK_CFG_EXCEPTION;
							sp ++;
							next_ip += 5;
							il_op = MONO_CEE_NEWOBJ;
							break;
						} else {
							CHECK_CFG_ERROR;
						}
					}
				}
			}

			/* UnmanagedCallersOnlyAttribute means ldftn should return a method callable from native */
			if (G_UNLIKELY (has_unmanaged_callers_only)) {
				if (G_UNLIKELY (cmethod->flags & METHOD_ATTRIBUTE_PINVOKE_IMPL)) {
					// Follow CoreCLR, disallow [UnmanagedCallersOnly] and [DllImport] to be used
					// together
					emit_not_supported_failure (cfg);
					EMIT_NEW_PCONST (cfg, ins, NULL);
					*sp++ = ins;
					inline_costs += CALL_COST * MIN(10, num_calls++);
					break;
				}
				MonoClass *delegate_klass = NULL;
				MonoGCHandle target_handle = 0;
				ERROR_DECL (wrapper_error);
				MonoMethod *wrapped_cmethod;
				wrapped_cmethod = mono_marshal_get_managed_wrapper (cmethod, delegate_klass, target_handle, wrapper_error);
				if (!is_ok (wrapper_error)) {
					/* if we couldn't create a wrapper because cmethod isn't supposed to have an
					UnmanagedCallersOnly attribute, follow CoreCLR behavior and throw when the
					method with the ldftn is executing, not when it is being compiled. */
					char *err_msg = mono_mem_manager_strdup (cfg->mem_manager, mono_error_get_message (wrapper_error));
					emit_invalid_program_with_msg (cfg, err_msg);
					mono_error_cleanup (wrapper_error);
					EMIT_NEW_PCONST (cfg, ins, NULL);
					*sp++ = ins;

					inline_costs += CALL_COST * MIN(10, num_calls++);
					break;
				} else {
					cmethod = wrapped_cmethod;
				}
			}

			if (gshared_static_virtual) {
				argconst = emit_get_rgctx_virt_method (cfg, -1, constrained_class, cmethod, MONO_RGCTX_INFO_VIRT_METHOD);
				constrained_class = NULL;
			} else {
				argconst = emit_get_rgctx_method (cfg, context_used, cmethod, MONO_RGCTX_INFO_METHOD);
			}
			ins = mono_emit_jit_icall (cfg, mono_ldftn, &argconst);
			*sp++ = ins;

			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;
		}
		case MONO_CEE_LDVIRTFTN: {
			MonoInst *args [2];

			cmethod = mini_get_method (cfg, method, n, NULL, generic_context);
			CHECK_CFG_ERROR;

			mono_class_init_internal (cmethod->klass);

			context_used = mini_method_check_context_used (cfg, cmethod);

			/*
			 * Optimize the common case of ldvirtftn+delegate creation
			 */
			if (previous_il_op == MONO_CEE_DUP && (sp > stack_start) && (next_ip + 4 < end) && ip_in_bb (cfg, cfg->cbb, next_ip) && (next_ip [0] == CEE_NEWOBJ)) {
				MonoMethod *ctor_method = mini_get_method (cfg, method, read32 (next_ip + 1), NULL, generic_context);
				if (ctor_method && (m_class_get_parent (ctor_method->klass) == mono_defaults.multicastdelegate_class)) {
					MonoInst *target_ins, *handle_ins;
					MonoMethod *invoke;
					int invoke_context_used;
					const gboolean is_virtual = (cmethod->flags & METHOD_ATTRIBUTE_VIRTUAL) != 0;

					invoke = mono_get_delegate_invoke_internal (ctor_method->klass);
					if (!invoke || !mono_method_signature_internal (invoke))
						LOAD_ERROR;

					invoke_context_used = mini_method_check_context_used (cfg, invoke);

					target_ins = sp [-1];

					if (invoke_context_used == 0 || !cfg->gsharedvt || cfg->llvm_only) {
						if (cfg->verbose_level > 3)
							g_print ("converting (in B%d: stack: %d) %s", cfg->cbb->block_num, GPTRDIFF_TO_INT (sp - stack_start), mono_disasm_code_one (NULL, method, ip + 6, NULL));
						if ((handle_ins = handle_delegate_ctor (cfg, ctor_method->klass, target_ins, cmethod, context_used, invoke_context_used, is_virtual))) {
							sp -= 2;
							*sp = handle_ins;
							CHECK_CFG_EXCEPTION;
							next_ip += 5;
							previous_il_op = MONO_CEE_NEWOBJ;
							sp ++;
							break;
						} else {
							CHECK_CFG_ERROR;
						}
					}
				}
			}

			--sp;
			args [0] = *sp;

			args [1] = emit_get_rgctx_method (cfg, context_used,
											  cmethod, MONO_RGCTX_INFO_METHOD);

			if (context_used)
				*sp++ = mono_emit_jit_icall (cfg, mono_ldvirtfn_gshared, args);
			else
				*sp++ = mono_emit_jit_icall (cfg, mono_ldvirtfn, args);

			inline_costs += CALL_COST * MIN(10, num_calls++);
			break;
		}
		case MONO_CEE_LOCALLOC: {
			MonoBasicBlock *non_zero_bb, *end_bb;
			int alloc_ptr = alloc_preg (cfg);
			--sp;
			if (sp != stack_start)
				UNVERIFIED;
			if (cfg->method != method)
				/*
				 * Inlining this into a loop in a parent could lead to
				 * stack overflows which is different behavior than the
				 * non-inlined case, thus disable inlining in this case.
				 */
				INLINE_FAILURE("localloc");

			NEW_BBLOCK (cfg, non_zero_bb);
			NEW_BBLOCK (cfg, end_bb);

			/* if size != zero */
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, sp [0]->dreg, 0);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, non_zero_bb);

			//size is zero, so result is NULL
			MONO_EMIT_NEW_PCONST (cfg, alloc_ptr, NULL);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

			MONO_START_BB (cfg, non_zero_bb);
			MONO_INST_NEW (cfg, ins, OP_LOCALLOC);
			ins->dreg = alloc_ptr;
			ins->sreg1 = sp [0]->dreg;
			ins->type = STACK_PTR;
			MONO_ADD_INS (cfg->cbb, ins);

			cfg->flags |= MONO_CFG_HAS_ALLOCA;
			if (header->init_locals)
				ins->flags |= MONO_INST_INIT;

			MONO_START_BB (cfg, end_bb);
			EMIT_NEW_UNALU (cfg, ins, OP_MOVE, alloc_preg (cfg), alloc_ptr);
			ins->type = STACK_PTR;

			*sp++ = ins;
			break;
		}
		case MONO_CEE_ENDFILTER: {
			MonoExceptionClause *clause, *nearest;

			--sp;
			if ((sp != stack_start) || (sp [0]->type != STACK_I4))
				UNVERIFIED;
			MONO_INST_NEW (cfg, ins, OP_ENDFILTER);
			ins->sreg1 = (*sp)->dreg;
			MONO_ADD_INS (cfg->cbb, ins);
			start_new_bblock = 1;

			nearest = NULL;
			for (guint cc = 0; cc < header->num_clauses; ++cc) {
				clause = &header->clauses [cc];
				if ((clause->flags & MONO_EXCEPTION_CLAUSE_FILTER) &&
					(GPTRDIFF_TO_UINT32(next_ip - header->code) > clause->data.filter_offset && GPTRDIFF_TO_UINT32(next_ip - header->code) <= clause->handler_offset) &&
				    (!nearest || (clause->data.filter_offset < nearest->data.filter_offset)))
					nearest = clause;
			}
			g_assert (nearest);
			if ((next_ip - header->code) != nearest->handler_offset)
				UNVERIFIED;

			break;
		}
		case MONO_CEE_UNALIGNED_:
			ins_flag |= MONO_INST_UNALIGNED;
			/* FIXME: record alignment? we can assume 1 for now */
			break;
		case MONO_CEE_VOLATILE_:
			ins_flag |= MONO_INST_VOLATILE;
			break;
		case MONO_CEE_TAIL_:
			ins_flag   |= MONO_INST_TAILCALL;
			cfg->flags |= MONO_CFG_HAS_TAILCALL;
			/* Can't inline tailcalls at this time */
			inline_costs += 100000;
			break;
		case MONO_CEE_INITOBJ:
			klass = mini_get_class (method, token, generic_context);
			--sp;
			if (CLASS_HAS_FAILURE (klass)) {
				HANDLE_TYPELOAD_ERROR (cfg, klass);
				inline_costs += 10;
				break; // reached only in AOT
			}

			if (mini_class_is_reference (klass))
				MONO_EMIT_NEW_STORE_MEMBASE_IMM (cfg, OP_STORE_MEMBASE_IMM, sp [0]->dreg, 0, 0);
			else
				mini_emit_initobj (cfg, *sp, NULL, klass);

			inline_costs += 1;
			break;
		case MONO_CEE_CONSTRAINED_:
			constrained_class = mini_get_class (method, token, generic_context);
			CHECK_TYPELOAD (constrained_class);
			ins_has_side_effect = FALSE;
			break;
		case MONO_CEE_CPBLK:
			sp -= 3;
			mini_emit_memory_copy_bytes (cfg, sp [0], sp [1], sp [2], ins_flag);
			ins_flag = 0;
			inline_costs += 1;
			break;
		case MONO_CEE_INITBLK:
			sp -= 3;
			mini_emit_memory_init_bytes (cfg, sp [0], sp [1], sp [2], ins_flag);
			ins_flag = 0;
			inline_costs += 1;
			break;
		case MONO_CEE_NO_:
			if (ip [2] & CEE_NO_TYPECHECK)
				ins_flag |= MONO_INST_NOTYPECHECK;
			if (ip [2] & CEE_NO_RANGECHECK)
				ins_flag |= MONO_INST_NORANGECHECK;
			if (ip [2] & CEE_NO_NULLCHECK)
				ins_flag |= MONO_INST_NONULLCHECK;
			break;
		case MONO_CEE_RETHROW: {
			MonoInst *load;
			int handler_offset = -1;

			for (unsigned int i = 0; i < header->num_clauses; ++i) {
				MonoExceptionClause *clause = &header->clauses [i];
				if (MONO_OFFSET_IN_HANDLER (clause, GPTRDIFF_TO_UINT32(ip - header->code)) && !(clause->flags & MONO_EXCEPTION_CLAUSE_FINALLY)) {
					handler_offset = clause->handler_offset;
					break;
				}
			}

			cfg->cbb->flags |= BB_EXCEPTION_UNSAFE;

			if (handler_offset == -1)
				UNVERIFIED;

			EMIT_NEW_TEMPLOAD (cfg, load, mono_find_exvar_for_offset (cfg, wj_eh_key (cfg, handler_offset))->inst_c0);
			MONO_INST_NEW (cfg, ins, OP_RETHROW);
			ins->sreg1 = load->dreg;
			MONO_ADD_INS (cfg->cbb, ins);

			MONO_INST_NEW (cfg, ins, OP_NOT_REACHED);
			MONO_ADD_INS (cfg->cbb, ins);

			sp = stack_start;
			link_bblock (cfg, cfg->cbb, end_bblock);
			start_new_bblock = 1;
			break;
		}
		case MONO_CEE_MONO_RETHROW: {
			if (sp [-1]->type != STACK_OBJ)
				UNVERIFIED;

			MONO_INST_NEW (cfg, ins, OP_RETHROW);
			--sp;
			ins->sreg1 = sp [0]->dreg;
			cfg->cbb->out_of_line = TRUE;
			MONO_ADD_INS (cfg->cbb, ins);
			MONO_INST_NEW (cfg, ins, OP_NOT_REACHED);
			MONO_ADD_INS (cfg->cbb, ins);
			sp = stack_start;

			link_bblock (cfg, cfg->cbb, end_bblock);
			start_new_bblock = 1;
			/* This can complicate code generation for llvm since the return value might not be defined */
			if (COMPILE_LLVM (cfg))
				INLINE_FAILURE ("mono_rethrow");
			break;
		}
		case MONO_CEE_SIZEOF: {
			guint32 val;
			int ialign;

			if (mono_metadata_token_table (token) == MONO_TABLE_TYPESPEC && !image_is_dynamic (m_class_get_image (method->klass)) && !generic_context) {
				MonoType *type = mono_type_create_from_typespec_checked (image, token, cfg->error);
				CHECK_CFG_ERROR;

				val = mono_type_size (type, &ialign);
				EMIT_NEW_ICONST (cfg, ins, val);
			} else {
				klass = mini_get_class (method, token, generic_context);
				if (CLASS_HAS_FAILURE (klass)) {
					HANDLE_TYPELOAD_ERROR (cfg, klass);
					EMIT_NEW_ICONST(cfg, ins, 0);
					*sp++ = ins;
					break;
				}

				if (mini_is_gsharedvt_klass (klass)) {
					ins = mini_emit_get_gsharedvt_info_klass (cfg, klass, MONO_RGCTX_INFO_CLASS_SIZEOF);
					ins->type = STACK_I4;
				} else {
					val = mono_type_size (m_class_get_byval_arg (klass), &ialign);
					EMIT_NEW_ICONST (cfg, ins, val);
				}
			}

			*sp++ = ins;
			break;
		}
		case MONO_CEE_REFANYTYPE: {
			MonoInst *src_var, *src;

			GSHAREDVT_FAILURE (il_op);

			--sp;

			// FIXME:
			src_var = get_vreg_to_inst (cfg, sp [0]->dreg);
			if (!src_var)
				src_var = mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (mono_defaults.typed_reference_class), OP_LOCAL, sp [0]->dreg);
			EMIT_NEW_VARLOADA (cfg, src, src_var, src_var->inst_vtype);
			EMIT_NEW_LOAD_MEMBASE_TYPE (cfg, ins, m_class_get_byval_arg (mono_defaults.typehandle_class), src->dreg, MONO_STRUCT_OFFSET (MonoTypedRef, type));
			*sp++ = ins;
			break;
		}
		case MONO_CEE_READONLY_:
			readonly = TRUE;
			break;

		case MONO_CEE_UNUSED56:
		case MONO_CEE_UNUSED57:
		case MONO_CEE_UNUSED70:
		case MONO_CEE_UNUSED:
		case MONO_CEE_UNUSED99:
		case MONO_CEE_UNUSED58:
		case MONO_CEE_UNUSED1:
			UNVERIFIED;

		default:
			g_warning ("opcode 0x%02x not handled", il_op);
			UNVERIFIED;
		}

		if (ins_has_side_effect)
			cfg->cbb->flags |= BB_HAS_SIDE_EFFECTS;
	}
	if (start_new_bblock != 1)
		UNVERIFIED;
all_bbs_done:

	cfg->cbb->cil_length = GPTRDIFF_TO_INT32 (ip - cfg->cbb->cil_code);
	if (cfg->cbb->next_bb) {
		/* This could already be set because of inlining, #693905 */
		MonoBasicBlock *cbb = cfg->cbb;

		while (cbb->next_bb)
			cbb = cbb->next_bb;
		cbb->next_bb = end_bblock;
	} else {
		cfg->cbb->next_bb = end_bblock;
	}

#if defined(TARGET_POWERPC) || defined(TARGET_X86)
	if (cfg->compile_aot)
		/* FIXME: The plt slots require a GOT var even if the method doesn't use it */
		mono_get_got_var (cfg);
#endif

#ifdef TARGET_WASM
	if (cfg->lmf_var && !cfg->deopt) {
		cfg->cbb = init_localsbb;
		EMIT_NEW_VARLOADA (cfg, ins, cfg->lmf_var, NULL);
		int lmf_reg = ins->dreg;

		EMIT_NEW_STORE_MEMBASE (cfg, ins, OP_STORE_MEMBASE_IMM, lmf_reg, MONO_STRUCT_OFFSET (MonoLMF, previous_lmf), 0);
	}
#endif

	if (cfg->method == method && cfg->got_var)
		mono_emit_load_got_addr (cfg);

	if (init_localsbb) {
		cfg->cbb = init_localsbb;
		cfg->ip = NULL;
		for (int i = 0; i < header->num_locals; ++i) {
			/*
			 * Vtype initialization might need to be done after CEE_JIT_ATTACH, since it can make calls to memset (),
			 * which need the trampoline code to work.
			 */
			if (MONO_TYPE_ISSTRUCT (header->locals [i]))
				cfg->cbb = init_localsbb2;
			else
				cfg->cbb = init_localsbb;
			emit_init_local (cfg, i, header->locals [i], init_locals);
		}

		// Patch all locallocs using the cache to allocate the max used size.
		for (int i = 0; i < 2; i++) {
			MonoCachedLocallocInfo *info = &cfg->localloc_cache [i];
			if (info->alloc_size != 0) {
				MONO_EMIT_NEW_PCONST (cfg, info->addr_var->dreg, NULL);
				GSList *p = info->localloc_ins;
				while (p != NULL) {
					MonoInst *localloc_ins = (MonoInst*)p->data;
					localloc_ins->inst_imm = info->alloc_size;
					p = p->next;
				}
				g_slist_free (info->localloc_ins);
				info->localloc_ins = NULL;
			}
		}
	}


	if (cfg->init_ref_vars && cfg->method == method) {
		/* Emit initialization for ref vars */
		// FIXME: Avoid duplication initialization for IL locals.
		for (guint i = 0; i < cfg->num_varinfo; ++i) {
			MonoInst *var_ins = cfg->varinfo [i];

			if (var_ins->opcode == OP_LOCAL && var_ins->type == STACK_OBJ)
				MONO_EMIT_NEW_PCONST (cfg, var_ins->dreg, NULL);
		}
	}

	if (cfg->lmf_var && cfg->method == method && !cfg->llvm_only) {
		cfg->cbb = init_localsbb;
		emit_push_lmf (cfg);
	}

	/* emit profiler enter code after a jit attach if there is one */
	cfg->cbb = init_localsbb2;
	mini_profiler_emit_enter (cfg);
	cfg->cbb = init_localsbb;

	if (seq_points) {
		MonoBasicBlock *cbb;

		/*
		 * Make seq points at backward branch targets interruptible.
		 */
		for (cbb = cfg->bb_entry; cbb; cbb = cbb->next_bb)
			if (cbb->code && cbb->in_count > 1 && cbb->code->opcode == OP_SEQ_POINT)
				cbb->code->flags |= MONO_INST_SINGLE_STEP_LOC;
	}

	/* Add a sequence point for method entry/exit events */
	if (seq_points && cfg->gen_sdb_seq_points) {
		NEW_SEQ_POINT (cfg, ins, METHOD_ENTRY_IL_OFFSET, FALSE);
		MONO_ADD_INS (init_localsbb, ins);
		NEW_SEQ_POINT (cfg, ins, METHOD_EXIT_IL_OFFSET, FALSE);
		MONO_ADD_INS (cfg->bb_exit, ins);
	}

	/*
	 * Add seq points for IL offsets which have line number info, but wasn't generated a seq point during JITting because
	 * the code they refer to was dead (#11880).
	 */
	if (sym_seq_points) {
		for (guint32 i = 0; i < header->code_size; ++i) {
			if (mono_bitset_test_fast (seq_point_locs, i) && !mono_bitset_test_fast (seq_point_set_locs, i)) {
				MonoInst *seq_point_ins;

				NEW_SEQ_POINT (cfg, seq_point_ins, i, FALSE);
				mono_add_seq_point (cfg, NULL, seq_point_ins, SEQ_POINT_NATIVE_OFFSET_DEAD_CODE);
			}
		}
	}

	/*
	 * Link the finally bblock with the target, since it will
	 * conceptually branch there.
	 */
	if (llvm_clause_endfinally_bbs) {
		for (guint i = 0; i < header->num_clauses; ++i) {
			for (GSList *l = llvm_clause_endfinally_bbs [i]; l; l = l->next) {
				for (GSList *l2 = llvm_clause_leave_target_bbs [i]; l2; l2 = l2->next)
					link_bblock (cfg, (MonoBasicBlock*)l->data, (MonoBasicBlock*)l2->data);
			}
		}
	}

#ifdef HOST_BROWSER
	/* MONO_WASM_JIT_OSR: an OSR body enters at its loop header with the leaving frame's IL locals */
	if (cfg->wasm_osr_entry && cfg->method == method && !wj_osr_emit_entry (cfg, header, init_localsbb)) {
		mono_cfg_set_exception (cfg, MONO_EXCEPTION_INVALID_PROGRAM);
		goto exception_exit;
	}
#endif
	cfg->ip = NULL;

	if (wj_cold_on) {   /* E1 bit 32: settle the last instruction, then uncharge the handlers */
		if (wj_cold_prev)
			wj_cold_costs += inline_costs - wj_cold_prev_costs;
		if (wj_cold_costs > 0 && inline_costs >= 0)
			inline_costs = MAX (0, inline_costs - wj_cold_costs);
	}

	if (cfg->method == method) {
		compute_bb_regions (cfg);
		if (cfg->wasm_eh_ninst > 1) {   /* E1 */
			wj_eh_regions (cfg);
#ifdef HOST_BROWSER
			if (cfg->wasm_eh_root_nclauses == 0)
				mono_wasm_jit_count (WJC_EHINL_NEW_EH_ROOT);
#endif
		}
		cfg->wasm_eh_pos = -1;   /* blocks made after the import have no EH position */
	} else {
		MonoBasicBlock *cbb;
		/* get_most_deep_clause () in mini-llvm.c depends on this for inlined bblocks */
		for (cbb = start_bblock; cbb != end_bblock; cbb  = cbb->next_bb) {
			cbb->real_offset = inline_offset;
		}
	}

	if (inline_costs < 0) {
		char *mname;

		/* Method is too large */
		mname = mono_method_full_name (method, TRUE);
		mono_cfg_set_exception_invalid_program (cfg, g_strdup_printf ("Method %s is too complex.", mname));
		g_free (mname);
	}

	if ((cfg->verbose_level > 2) && (cfg->method == method))
		mono_print_code (cfg, "AFTER METHOD-TO-IR");

	goto cleanup;

mono_error_exit:
	if (cfg->verbose_level > 3)
		g_print ("exiting due to error\n");

	g_assert (!is_ok (cfg->error));
	goto cleanup;

 exception_exit:
	if (cfg->verbose_level > 3)
		g_print ("exiting due to exception\n");

	g_assert (cfg->exception_type != MONO_EXCEPTION_NONE);
	goto cleanup;

 unverified:
	if (cfg->verbose_level > 3)
		g_print ("exiting due to invalid il\n");

	set_exception_type_from_invalid_il (cfg, method, ip);
	goto cleanup;

 cleanup:
	g_slist_free (class_inits);
	mono_basic_block_free (original_bb);
	cfg->dont_inline = g_list_remove (cfg->dont_inline, method);
	if (cfg->exception_type)
		return -1;
	else
		return inline_costs;
}

static int
store_membase_reg_to_store_membase_imm (int opcode)
{
	switch (opcode) {
	case OP_STORE_MEMBASE_REG:
		return OP_STORE_MEMBASE_IMM;
	case OP_STOREI1_MEMBASE_REG:
		return OP_STOREI1_MEMBASE_IMM;
	case OP_STOREI2_MEMBASE_REG:
		return OP_STOREI2_MEMBASE_IMM;
	case OP_STOREI4_MEMBASE_REG:
		return OP_STOREI4_MEMBASE_IMM;
	case OP_STOREI8_MEMBASE_REG:
		return OP_STOREI8_MEMBASE_IMM;
	default:
		g_assert_not_reached ();
	}

	return -1;
}

int
mono_op_to_op_imm (int opcode)
{
	switch (opcode) {
	case OP_IADD:
		return OP_IADD_IMM;
	case OP_ISUB:
		return OP_ISUB_IMM;
	case OP_IDIV:
		return OP_IDIV_IMM;
	case OP_IDIV_UN:
		return OP_IDIV_UN_IMM;
	case OP_IREM:
		return OP_IREM_IMM;
	case OP_IREM_UN:
		return OP_IREM_UN_IMM;
	case OP_IMUL:
		return OP_IMUL_IMM;
	case OP_IAND:
		return OP_IAND_IMM;
	case OP_IOR:
		return OP_IOR_IMM;
	case OP_IXOR:
		return OP_IXOR_IMM;
	case OP_ISHL:
		return OP_ISHL_IMM;
	case OP_ISHR:
		return OP_ISHR_IMM;
	case OP_ISHR_UN:
		return OP_ISHR_UN_IMM;

	case OP_LADD:
		return OP_LADD_IMM;
	case OP_LSUB:
		return OP_LSUB_IMM;
	case OP_LAND:
		return OP_LAND_IMM;
	case OP_LOR:
		return OP_LOR_IMM;
	case OP_LXOR:
		return OP_LXOR_IMM;
	case OP_LSHL:
		return OP_LSHL_IMM;
	case OP_LSHR:
		return OP_LSHR_IMM;
	case OP_LSHR_UN:
		return OP_LSHR_UN_IMM;
#if SIZEOF_REGISTER == 8
	case OP_LMUL:
		return OP_LMUL_IMM;
	case OP_LREM:
		return OP_LREM_IMM;
#endif

	case OP_COMPARE:
		return OP_COMPARE_IMM;
	case OP_ICOMPARE:
		return OP_ICOMPARE_IMM;
	case OP_LCOMPARE:
		return OP_LCOMPARE_IMM;

	case OP_STORE_MEMBASE_REG:
		return OP_STORE_MEMBASE_IMM;
	case OP_STOREI1_MEMBASE_REG:
		return OP_STOREI1_MEMBASE_IMM;
	case OP_STOREI2_MEMBASE_REG:
		return OP_STOREI2_MEMBASE_IMM;
	case OP_STOREI4_MEMBASE_REG:
		return OP_STOREI4_MEMBASE_IMM;

#if defined(TARGET_X86) || defined (TARGET_AMD64)
	case OP_X86_PUSH:
		return OP_X86_PUSH_IMM;
	case OP_X86_COMPARE_MEMBASE_REG:
		return OP_X86_COMPARE_MEMBASE_IMM;
#endif
#if defined(TARGET_AMD64)
	case OP_AMD64_ICOMPARE_MEMBASE_REG:
		return OP_AMD64_ICOMPARE_MEMBASE_IMM;
#endif
	case OP_VOIDCALL_REG:
		return OP_VOIDCALL;
	case OP_CALL_REG:
		return OP_CALL;
	case OP_LCALL_REG:
		return OP_LCALL;
	case OP_FCALL_REG:
		return OP_FCALL;
	case OP_LOCALLOC:
		return OP_LOCALLOC_IMM;
	}

	return -1;
}

int
mono_load_membase_to_load_mem (int opcode)
{
	// FIXME: Add a MONO_ARCH_HAVE_LOAD_MEM macro
#if defined(TARGET_X86) || defined(TARGET_AMD64)
	switch (opcode) {
	case OP_LOAD_MEMBASE:
		return OP_LOAD_MEM;
	case OP_LOADU1_MEMBASE:
		return OP_LOADU1_MEM;
	case OP_LOADU2_MEMBASE:
		return OP_LOADU2_MEM;
	case OP_LOADI4_MEMBASE:
		return OP_LOADI4_MEM;
	case OP_LOADU4_MEMBASE:
		return OP_LOADU4_MEM;
#if SIZEOF_REGISTER == 8
	case OP_LOADI8_MEMBASE:
		return OP_LOADI8_MEM;
#endif
	}
#endif

	return -1;
}

static int
op_to_op_dest_membase (int store_opcode, int opcode)
{
#if defined(TARGET_X86)
	if (!((store_opcode == OP_STORE_MEMBASE_REG) || (store_opcode == OP_STOREI4_MEMBASE_REG)))
		return -1;

	switch (opcode) {
	case OP_IADD:
		return OP_X86_ADD_MEMBASE_REG;
	case OP_ISUB:
		return OP_X86_SUB_MEMBASE_REG;
	case OP_IAND:
		return OP_X86_AND_MEMBASE_REG;
	case OP_IOR:
		return OP_X86_OR_MEMBASE_REG;
	case OP_IXOR:
		return OP_X86_XOR_MEMBASE_REG;
	case OP_ADD_IMM:
	case OP_IADD_IMM:
		return OP_X86_ADD_MEMBASE_IMM;
	case OP_SUB_IMM:
	case OP_ISUB_IMM:
		return OP_X86_SUB_MEMBASE_IMM;
	case OP_AND_IMM:
	case OP_IAND_IMM:
		return OP_X86_AND_MEMBASE_IMM;
	case OP_OR_IMM:
	case OP_IOR_IMM:
		return OP_X86_OR_MEMBASE_IMM;
	case OP_XOR_IMM:
	case OP_IXOR_IMM:
		return OP_X86_XOR_MEMBASE_IMM;
	case OP_MOVE:
		return OP_NOP;
	}
#endif

#if defined(TARGET_AMD64)
	if (!((store_opcode == OP_STORE_MEMBASE_REG) || (store_opcode == OP_STOREI4_MEMBASE_REG) || (store_opcode == OP_STOREI8_MEMBASE_REG)))
		return -1;

	switch (opcode) {
	case OP_IADD:
		return OP_X86_ADD_MEMBASE_REG;
	case OP_ISUB:
		return OP_X86_SUB_MEMBASE_REG;
	case OP_IAND:
		return OP_X86_AND_MEMBASE_REG;
	case OP_IOR:
		return OP_X86_OR_MEMBASE_REG;
	case OP_IXOR:
		return OP_X86_XOR_MEMBASE_REG;
	case OP_IADD_IMM:
		return OP_X86_ADD_MEMBASE_IMM;
	case OP_ISUB_IMM:
		return OP_X86_SUB_MEMBASE_IMM;
	case OP_IAND_IMM:
		return OP_X86_AND_MEMBASE_IMM;
	case OP_IOR_IMM:
		return OP_X86_OR_MEMBASE_IMM;
	case OP_IXOR_IMM:
		return OP_X86_XOR_MEMBASE_IMM;
	case OP_LADD:
		return OP_AMD64_ADD_MEMBASE_REG;
	case OP_LSUB:
		return OP_AMD64_SUB_MEMBASE_REG;
	case OP_LAND:
		return OP_AMD64_AND_MEMBASE_REG;
	case OP_LOR:
		return OP_AMD64_OR_MEMBASE_REG;
	case OP_LXOR:
		return OP_AMD64_XOR_MEMBASE_REG;
	case OP_ADD_IMM:
	case OP_LADD_IMM:
		return OP_AMD64_ADD_MEMBASE_IMM;
	case OP_SUB_IMM:
	case OP_LSUB_IMM:
		return OP_AMD64_SUB_MEMBASE_IMM;
	case OP_AND_IMM:
	case OP_LAND_IMM:
		return OP_AMD64_AND_MEMBASE_IMM;
	case OP_OR_IMM:
	case OP_LOR_IMM:
		return OP_AMD64_OR_MEMBASE_IMM;
	case OP_XOR_IMM:
	case OP_LXOR_IMM:
		return OP_AMD64_XOR_MEMBASE_IMM;
	case OP_MOVE:
		return OP_NOP;
	}
#endif

	return -1;
}

static int
op_to_op_store_membase (int store_opcode, int opcode)
{
#if defined(TARGET_X86) || defined(TARGET_AMD64)
	switch (opcode) {
	case OP_ICEQ:
		if (store_opcode == OP_STOREI1_MEMBASE_REG)
			return OP_X86_SETEQ_MEMBASE;
	case OP_CNE:
		if (store_opcode == OP_STOREI1_MEMBASE_REG)
			return OP_X86_SETNE_MEMBASE;
	}
#endif

	return -1;
}

static int
op_to_op_src1_membase (MonoCompile *cfg, int load_opcode, int opcode)
{
#ifdef TARGET_X86
	/* FIXME: This has sign extension issues */
	/*
	if ((opcode == OP_ICOMPARE_IMM) && (load_opcode == OP_LOADU1_MEMBASE))
		return OP_X86_COMPARE_MEMBASE8_IMM;
	*/

	if (!((load_opcode == OP_LOAD_MEMBASE) || (load_opcode == OP_LOADI4_MEMBASE) || (load_opcode == OP_LOADU4_MEMBASE)))
		return -1;

	switch (opcode) {
	case OP_X86_PUSH:
		return OP_X86_PUSH_MEMBASE;
	case OP_COMPARE_IMM:
	case OP_ICOMPARE_IMM:
		return OP_X86_COMPARE_MEMBASE_IMM;
	case OP_COMPARE:
	case OP_ICOMPARE:
		return OP_X86_COMPARE_MEMBASE_REG;
	}
#endif

#ifdef TARGET_AMD64
	/* FIXME: This has sign extension issues */
	/*
	if ((opcode == OP_ICOMPARE_IMM) && (load_opcode == OP_LOADU1_MEMBASE))
		return OP_X86_COMPARE_MEMBASE8_IMM;
	*/

	switch (opcode) {
	case OP_X86_PUSH:
		if ((load_opcode == OP_LOAD_MEMBASE && !cfg->backend->ilp32) || (load_opcode == OP_LOADI8_MEMBASE))
			return OP_X86_PUSH_MEMBASE;
		break;
		/* FIXME: This only works for 32 bit immediates
	case OP_COMPARE_IMM:
	case OP_LCOMPARE_IMM:
		if ((load_opcode == OP_LOAD_MEMBASE) || (load_opcode == OP_LOADI8_MEMBASE))
			return OP_AMD64_COMPARE_MEMBASE_IMM;
		*/
	case OP_ICOMPARE_IMM:
		if ((load_opcode == OP_LOADI4_MEMBASE) || (load_opcode == OP_LOADU4_MEMBASE))
			return OP_AMD64_ICOMPARE_MEMBASE_IMM;
		break;
	case OP_COMPARE:
	case OP_LCOMPARE:
		if (cfg->backend->ilp32 && load_opcode == OP_LOAD_MEMBASE)
			return OP_AMD64_ICOMPARE_MEMBASE_REG;
		if ((load_opcode == OP_LOAD_MEMBASE && !cfg->backend->ilp32) || (load_opcode == OP_LOADI8_MEMBASE))
			return OP_AMD64_COMPARE_MEMBASE_REG;
		break;
	case OP_ICOMPARE:
		if ((load_opcode == OP_LOADI4_MEMBASE) || (load_opcode == OP_LOADU4_MEMBASE))
			return OP_AMD64_ICOMPARE_MEMBASE_REG;
		break;
	}
#endif

	return -1;
}

static int
op_to_op_src2_membase (MonoCompile *cfg, int load_opcode, int opcode)
{
#ifdef TARGET_X86
	if (!((load_opcode == OP_LOAD_MEMBASE) || (load_opcode == OP_LOADI4_MEMBASE) || (load_opcode == OP_LOADU4_MEMBASE)))
		return -1;

	switch (opcode) {
	case OP_COMPARE:
	case OP_ICOMPARE:
		return OP_X86_COMPARE_REG_MEMBASE;
	case OP_IADD:
		return OP_X86_ADD_REG_MEMBASE;
	case OP_ISUB:
		return OP_X86_SUB_REG_MEMBASE;
	case OP_IAND:
		return OP_X86_AND_REG_MEMBASE;
	case OP_IOR:
		return OP_X86_OR_REG_MEMBASE;
	case OP_IXOR:
		return OP_X86_XOR_REG_MEMBASE;
	}
#endif

#ifdef TARGET_AMD64
	if ((load_opcode == OP_LOADI4_MEMBASE) || (load_opcode == OP_LOADU4_MEMBASE) || (load_opcode == OP_LOAD_MEMBASE && cfg->backend->ilp32)) {
		switch (opcode) {
		case OP_ICOMPARE:
			return OP_AMD64_ICOMPARE_REG_MEMBASE;
		case OP_IADD:
			return OP_X86_ADD_REG_MEMBASE;
		case OP_ISUB:
			return OP_X86_SUB_REG_MEMBASE;
		case OP_IAND:
			return OP_X86_AND_REG_MEMBASE;
		case OP_IOR:
			return OP_X86_OR_REG_MEMBASE;
		case OP_IXOR:
			return OP_X86_XOR_REG_MEMBASE;
		}
	} else if ((load_opcode == OP_LOADI8_MEMBASE) || (load_opcode == OP_LOAD_MEMBASE && !cfg->backend->ilp32)) {
		switch (opcode) {
		case OP_COMPARE:
		case OP_LCOMPARE:
			return OP_AMD64_COMPARE_REG_MEMBASE;
		case OP_LADD:
			return OP_AMD64_ADD_REG_MEMBASE;
		case OP_LSUB:
			return OP_AMD64_SUB_REG_MEMBASE;
		case OP_LAND:
			return OP_AMD64_AND_REG_MEMBASE;
		case OP_LOR:
			return OP_AMD64_OR_REG_MEMBASE;
		case OP_LXOR:
			return OP_AMD64_XOR_REG_MEMBASE;
		}
	}
#endif

	return -1;
}

int
mono_op_to_op_imm_noemul (int opcode)
{
MONO_DISABLE_WARNING(4065) // switch with default but no case
	switch (opcode) {
#if SIZEOF_REGISTER == 4 && !defined(MONO_ARCH_NO_EMULATE_LONG_SHIFT_OPS)
	case OP_LSHR:
	case OP_LSHL:
	case OP_LSHR_UN:
		return -1;
#endif
#if defined(MONO_ARCH_EMULATE_MUL_DIV) || defined(MONO_ARCH_EMULATE_DIV)
	case OP_IDIV:
	case OP_IDIV_UN:
	case OP_IREM:
	case OP_IREM_UN:
		return -1;
#endif
#if defined(MONO_ARCH_EMULATE_MUL_DIV)
	case OP_IMUL:
		return -1;
#endif
	default:
		return mono_op_to_op_imm (opcode);
	}
MONO_RESTORE_WARNING
}

gboolean
mono_op_no_side_effects (int opcode)
{
	/* FIXME: Add more instructions */
	/* INEG sets the condition codes, and the OP_LNEG decomposition depends on this on x86 */
	switch (opcode) {
	case OP_MOVE:
	case OP_FMOVE:
	case OP_VMOVE:
	case OP_XMOVE:
	case OP_RMOVE:
	case OP_VZERO:
	case OP_XZERO:
	case OP_XONES:
	case OP_XCONST:
	case OP_ICONST:
	case OP_I8CONST:
	case OP_ADD_IMM:
	case OP_R8CONST:
	case OP_LADD_IMM:
	case OP_ISUB_IMM:
	case OP_IADD_IMM:
	case OP_LNEG:
	case OP_ISUB:
	case OP_CMOV_IGE:
	case OP_ISHL_IMM:
	case OP_ISHR_IMM:
	case OP_ISHR_UN_IMM:
	case OP_IAND_IMM:
	case OP_ICONV_TO_U1:
	case OP_ICONV_TO_I1:
	case OP_SEXT_I4:
	case OP_LCONV_TO_U1:
	case OP_ICONV_TO_U2:
	case OP_ICONV_TO_I2:
	case OP_LCONV_TO_I2:
	case OP_LDADDR:
	case OP_PHI:
	case OP_NOP:
	case OP_ZEXT_I4:
	case OP_NOT_NULL:
	case OP_IL_SEQ_POINT:
	case OP_RTTYPE:
#if defined(TARGET_X86) || defined(TARGET_AMD64) || defined(TARGET_WASM) || defined(TARGET_ARM64)
	case OP_EXTRACT_I1:
	case OP_EXTRACT_I2:
	case OP_EXTRACT_I4:
	case OP_EXTRACT_I8:
	case OP_EXTRACT_R4:
	case OP_EXTRACT_R8:
#endif
		return TRUE;
	default:
		return FALSE;
	}
}

gboolean
mono_ins_no_side_effects (MonoInst *ins)
{
	if (mono_op_no_side_effects (ins->opcode))
		return TRUE;
	if (ins->opcode == OP_AOTCONST) {
		MonoJumpInfoType type = (MonoJumpInfoType)(intptr_t)ins->inst_p1;
		// Some AOTCONSTs have side effects
		switch (type) {
		case MONO_PATCH_INFO_TYPE_FROM_HANDLE:
		case MONO_PATCH_INFO_LDSTR:
		case MONO_PATCH_INFO_VTABLE:
		case MONO_PATCH_INFO_METHOD_RGCTX:
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * mono_handle_global_vregs:
 *
 *   Make vregs used in more than one bblock 'global', i.e. allocate a variable
 * for them.
 */
void
mono_handle_global_vregs (MonoCompile *cfg)
{
	gint32 *vreg_to_bb;
	MonoBasicBlock *bb;

	vreg_to_bb = (gint32 *)mono_mempool_alloc0 (cfg->mempool, sizeof (gint32*) * cfg->next_vreg + 1);

	/* Find local vregs used in more than one bb */
	for (bb = cfg->bb_entry; bb; bb = bb->next_bb) {
		MonoInst *ins = bb->code;
		int block_num = bb->block_num;

		if (cfg->verbose_level > 2)
			printf ("\nHANDLE-GLOBAL-VREGS BLOCK %d:\n", bb->block_num);

		cfg->cbb = bb;
		for (; ins; ins = ins->next) {
			const char *spec = INS_INFO (ins->opcode);
			int regtype = 0, regindex;
			gint32 prev_bb;

			if (G_UNLIKELY (cfg->verbose_level > 2))
				mono_print_ins (ins);

			g_assert (ins->opcode >= MONO_CEE_LAST);

			for (regindex = 0; regindex < 4; regindex ++) {
				int vreg = 0;

				if (regindex == 0) {
					regtype = spec [MONO_INST_DEST];
					if (regtype == ' ')
						continue;
					vreg = ins->dreg;
				} else if (regindex == 1) {
					regtype = spec [MONO_INST_SRC1];
					if (regtype == ' ')
						continue;
					vreg = ins->sreg1;
				} else if (regindex == 2) {
					regtype = spec [MONO_INST_SRC2];
					if (regtype == ' ')
						continue;
					vreg = ins->sreg2;
				} else if (regindex == 3) {
					regtype = spec [MONO_INST_SRC3];
					if (regtype == ' ')
						continue;
					vreg = ins->sreg3;
				}

#if SIZEOF_REGISTER == 4
				/* In the LLVM case, the long opcodes are not decomposed */
				if (regtype == 'l' && !COMPILE_LLVM (cfg)) {
					/*
					 * Since some instructions reference the original long vreg,
					 * and some reference the two component vregs, it is quite hard
					 * to determine when it needs to be global. So be conservative.
					 */
					if (!get_vreg_to_inst (cfg, vreg)) {
						mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (mono_defaults.int64_class), OP_LOCAL, vreg);

						if (cfg->verbose_level > 2)
							printf ("LONG VREG R%d made global.\n", vreg);
					}

					/*
					 * Make the component vregs volatile since the optimizations can
					 * get confused otherwise.
					 */
					get_vreg_to_inst (cfg, MONO_LVREG_LS (vreg))->flags |= MONO_INST_VOLATILE;
					get_vreg_to_inst (cfg, MONO_LVREG_MS (vreg))->flags |= MONO_INST_VOLATILE;
				}
#endif

				g_assert (vreg != -1);

				prev_bb = vreg_to_bb [vreg];
				if (prev_bb == 0) {
					/* 0 is a valid block num */
					vreg_to_bb [vreg] = block_num + 1;
				} else if ((prev_bb != block_num + 1) && (prev_bb != -1)) {
					if (((regtype == 'i' && (vreg < MONO_MAX_IREGS))) || (regtype == 'f' && (vreg < MONO_MAX_FREGS)))
						continue;

					if (!get_vreg_to_inst (cfg, vreg)) {
						if (G_UNLIKELY (cfg->verbose_level > 2))
							printf ("VREG R%d used in BB%d and BB%d made global.\n", vreg, vreg_to_bb [vreg], block_num);

						switch (regtype) {
						case 'i':
							if (vreg_is_ref (cfg, vreg))
								mono_compile_create_var_for_vreg (cfg, mono_get_object_type (), OP_LOCAL, vreg);
							else
								mono_compile_create_var_for_vreg (cfg, mono_get_int_type (), OP_LOCAL, vreg);
							break;
						case 'l':
							mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (mono_defaults.int64_class), OP_LOCAL, vreg);
							break;
						case 'f':
							mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (mono_defaults.double_class), OP_LOCAL, vreg);
							break;
						case 'v':
						case 'x':
							mono_compile_create_var_for_vreg (cfg, m_class_get_byval_arg (ins->klass), OP_LOCAL, vreg);
							break;
						default:
							g_assert_not_reached ();
						}
					}

					/* Flag as having been used in more than one bb */
					vreg_to_bb [vreg] = -1;
				}
			}
		}
	}

	/* If a variable is used in only one bblock, convert it into a local vreg */
	for (guint i = 0; i < cfg->num_varinfo; i++) {
		MonoInst *var = cfg->varinfo [i];
		MonoMethodVar *vmv = MONO_VARINFO (cfg, i);

		switch (var->type) {
		case STACK_I4:
		case STACK_OBJ:
		case STACK_PTR:
		case STACK_MP:
		case STACK_VTYPE:
#if SIZEOF_REGISTER == 8
		case STACK_I8:
#endif
#if !defined(TARGET_X86)
		/* Enabling this screws up the fp stack on x86 */
		case STACK_R8:
#endif
			if (mono_arch_is_soft_float ())
				break;

			/*
			if (var->type == STACK_VTYPE && cfg->gsharedvt && mini_is_gsharedvt_variable_type (var->inst_vtype))
				break;
			*/

			/* Arguments are implicitly global */
			/* Putting R4 vars into registers doesn't work currently */
			/* The gsharedvt vars are implicitly referenced by ldaddr opcodes, but those opcodes are only generated later */
			if ((var->opcode != OP_ARG) && (var != cfg->ret) && !(var->flags & (MONO_INST_VOLATILE|MONO_INST_INDIRECT)) && (vreg_to_bb [var->dreg] != -1) && (m_class_get_byval_arg (var->klass)->type != MONO_TYPE_R4) && !cfg->disable_vreg_to_lvreg && var != cfg->gsharedvt_info_var && var != cfg->gsharedvt_locals_var && var != cfg->lmf_addr_var) {
				/*
				 * Make that the variable's liveness interval doesn't contain a call, since
				 * that would cause the lvreg to be spilled, making the whole optimization
				 * useless.
				 */
				/* This is too slow for JIT compilation */
#if 0
				if (cfg->compile_aot && vreg_to_bb [var->dreg]) {
					MonoInst *ins;
					int def_index, call_index, ins_index;
					gboolean spilled = FALSE;

					def_index = -1;
					call_index = -1;
					ins_index = 0;
					for (ins = vreg_to_bb [var->dreg]->code; ins; ins = ins->next) {
						const char *spec = INS_INFO (ins->opcode);

						if ((spec [MONO_INST_DEST] != ' ') && (ins->dreg == var->dreg))
							def_index = ins_index;

						if (((spec [MONO_INST_SRC1] != ' ') && (ins->sreg1 == var->dreg)) ||
							((spec [MONO_INST_SRC1] != ' ') && (ins->sreg1 == var->dreg))) {
							if (call_index > def_index) {
								spilled = TRUE;
								break;
							}
						}

						if (MONO_IS_CALL (ins))
							call_index = ins_index;

						ins_index ++;
					}

					if (spilled)
						break;
				}
#endif

				if (G_UNLIKELY (cfg->verbose_level > 2))
					printf ("CONVERTED R%d(%d) TO VREG.\n", var->dreg, vmv->idx);
				var->flags |= MONO_INST_IS_DEAD;
				cfg->vreg_to_inst [var->dreg] = NULL;
			}
			break;
		}
	}

	/*
	 * Compress the varinfo and vars tables so the liveness computation is faster and
	 * takes up less space.
	 */
	guint pos = 0;
	for (guint i = 0; i < cfg->num_varinfo; ++i) {
		MonoInst *var = cfg->varinfo [i];
		if (pos < i && cfg->locals_start == i)
			cfg->locals_start = pos;
		if (!(var->flags & MONO_INST_IS_DEAD)) {
			if (pos < i) {
				cfg->varinfo [pos] = cfg->varinfo [i];
				cfg->varinfo [pos]->inst_c0 = pos;
				memcpy (&cfg->vars [pos], &cfg->vars [i], sizeof (MonoMethodVar));
				cfg->vars [pos].idx = pos;
#if SIZEOF_REGISTER == 4
				if (cfg->varinfo [pos]->type == STACK_I8) {
					/* Modify the two component vars too */
					MonoInst *var1;

					var1 = get_vreg_to_inst (cfg, MONO_LVREG_LS (cfg->varinfo [pos]->dreg));
					var1->inst_c0 = pos;
					var1 = get_vreg_to_inst (cfg, MONO_LVREG_MS (cfg->varinfo [pos]->dreg));
					var1->inst_c0 = pos;
				}
#endif
			}
			pos ++;
		}
	}
	cfg->num_varinfo = pos;
	if (cfg->locals_start > cfg->num_varinfo)
		cfg->locals_start = cfg->num_varinfo;
}

/*
 * mono_allocate_gsharedvt_vars:
 *
 *   Allocate variables with gsharedvt types to entries in the MonoGSharedVtMethodRuntimeInfo.entries array.
 * Initialize cfg->gsharedvt_vreg_to_idx with the mapping between vregs and indexes.
 */
void
mono_allocate_gsharedvt_vars (MonoCompile *cfg)
{
	cfg->gsharedvt_vreg_to_idx = (int *)mono_mempool_alloc0 (cfg->mempool, sizeof (int) * cfg->next_vreg);

	for (guint i = 0; i < cfg->num_varinfo; ++i) {
		MonoInst *ins = cfg->varinfo [i];
		int idx;

		if (mini_is_gsharedvt_variable_type (ins->inst_vtype)) {
			if (i >= cfg->locals_start) {
				/* Local */
				idx = get_gsharedvt_info_slot (cfg, ins->inst_vtype, MONO_RGCTX_INFO_LOCAL_OFFSET);
				cfg->gsharedvt_vreg_to_idx [ins->dreg] = idx + 1;
				ins->opcode = OP_GSHAREDVT_LOCAL;
				ins->inst_imm = idx;
			} else {
				/* Arg */
				cfg->gsharedvt_vreg_to_idx [ins->dreg] = -1;
				ins->opcode = OP_GSHAREDVT_ARG_REGOFFSET;
			}
		}
	}
}

/**
 * mono_spill_global_vars:
 *
 *   Generate spill code for variables which are not allocated to registers,
 * and replace vregs with their allocated hregs. *need_local_opts is set to TRUE if
 * code is generated which could be optimized by the local optimization passes.
 */
void
mono_spill_global_vars (MonoCompile *cfg, gboolean *need_local_opts)
{
	MonoBasicBlock *bb;
	char spec2 [16];
	int orig_next_vreg;
	guint32 *vreg_to_lvreg;
	guint32 *lvregs;
	guint32 i, lvregs_len, lvregs_size;
	gboolean dest_has_lvreg = FALSE;
	MonoStackType stacktypes [128];
	MonoInst **live_range_start, **live_range_end;
	MonoBasicBlock **live_range_start_bb, **live_range_end_bb;

	*need_local_opts = FALSE;

	memset (spec2, 0, sizeof (spec2));

	/* FIXME: Move this function to mini.c */
	stacktypes [(int)'i'] = STACK_PTR;
	stacktypes [(int)'l'] = STACK_I8;
	stacktypes [(int)'f'] = STACK_R8;
	stacktypes [(int)'x'] = STACK_VTYPE;

#if SIZEOF_REGISTER == 4
	/* Create MonoInsts for longs */
	for (i = 0; i < cfg->num_varinfo; i++) {
		MonoInst *ins = cfg->varinfo [i];

		if ((ins->opcode != OP_REGVAR) && !(ins->flags & MONO_INST_IS_DEAD)) {
			switch (ins->type) {
			case STACK_R8:
			case STACK_I8: {
				MonoInst *tree;

				if (ins->type == STACK_R8 && !COMPILE_SOFT_FLOAT (cfg))
					break;

				g_assert (ins->opcode == OP_REGOFFSET);

				tree = get_vreg_to_inst (cfg, MONO_LVREG_LS (ins->dreg));
				g_assert (tree);
				tree->opcode = OP_REGOFFSET;
				tree->inst_basereg = ins->inst_basereg;
				tree->inst_offset = ins->inst_offset + MINI_LS_WORD_OFFSET;

				tree = get_vreg_to_inst (cfg, MONO_LVREG_MS (ins->dreg));
				g_assert (tree);
				tree->opcode = OP_REGOFFSET;
				tree->inst_basereg = ins->inst_basereg;
				tree->inst_offset = ins->inst_offset + MINI_MS_WORD_OFFSET;
				break;
			}
			default:
				break;
			}
		}
	}
#endif

	if (cfg->compute_gc_maps) {
		/* registers need liveness info even for !non refs */
		for (i = 0; i < cfg->num_varinfo; i++) {
			MonoInst *ins = cfg->varinfo [i];

			if (ins->opcode == OP_REGVAR)
				ins->flags |= MONO_INST_GC_TRACK;
		}
	}

	/* FIXME: widening and truncation */

	/*
	 * As an optimization, when a variable allocated to the stack is first loaded into
	 * an lvreg, we will remember the lvreg and use it the next time instead of loading
	 * the variable again.
	 */
	orig_next_vreg = cfg->next_vreg;
	vreg_to_lvreg = (guint32 *)mono_mempool_alloc0 (cfg->mempool, sizeof (guint32) * cfg->next_vreg);
	lvregs_size = 1024;
	lvregs = (guint32 *)mono_mempool_alloc (cfg->mempool, sizeof (guint32) * lvregs_size);
	lvregs_len = 0;

	/*
	 * These arrays contain the first and last instructions accessing a given
	 * variable.
	 * Since we emit bblocks in the same order we process them here, and we
	 * don't split live ranges, these will precisely describe the live range of
	 * the variable, i.e. the instruction range where a valid value can be found
	 * in the variables location.
	 * The live range is computed using the liveness info computed by the liveness pass.
	 * We can't use vmv->range, since that is an abstract live range, and we need
	 * one which is instruction precise.
	 * FIXME: Variables used in out-of-line bblocks have a hole in their live range.
	 */
	/* FIXME: Only do this if debugging info is requested */
	live_range_start = g_new0 (MonoInst*, cfg->next_vreg);
	live_range_end = g_new0 (MonoInst*, cfg->next_vreg);
	live_range_start_bb = g_new (MonoBasicBlock*, cfg->next_vreg);
	live_range_end_bb = g_new (MonoBasicBlock*, cfg->next_vreg);

	/* Add spill loads/stores */
	for (bb = cfg->bb_entry; bb; bb = bb->next_bb) {
		MonoInst *ins;

		if (cfg->verbose_level > 2)
			printf ("\nSPILL BLOCK %d:\n", bb->block_num);

		/* Clear vreg_to_lvreg array */
		for (i = 0; i < lvregs_len; i++)
			vreg_to_lvreg [lvregs [i]] = 0;
		lvregs_len = 0;

		cfg->cbb = bb;
		MONO_BB_FOR_EACH_INS (bb, ins) {
			const char *spec = INS_INFO (ins->opcode);
			int regtype, srcindex, sreg, tmp_reg, prev_dreg, num_sregs;
			gboolean store, no_lvreg;
			int sregs [MONO_MAX_SRC_REGS];

			if (G_UNLIKELY (cfg->verbose_level > 2))
				mono_print_ins (ins);

			if (ins->opcode == OP_NOP)
				continue;

			/*
			 * We handle LDADDR here as well, since it can only be decomposed
			 * when variable addresses are known.
			 */
			if (ins->opcode == OP_LDADDR) {
				MonoInst *var = (MonoInst *)ins->inst_p0;

				if (var->opcode == OP_VTARG_ADDR) {
					/* Happens on SPARC/S390 where vtypes are passed by reference */
					MonoInst *vtaddr = var->inst_left;
					if (vtaddr->opcode == OP_REGVAR) {
						ins->opcode = OP_MOVE;
						ins->sreg1 = vtaddr->dreg;
					}
					else if (var->inst_left->opcode == OP_REGOFFSET) {
						ins->opcode = OP_LOAD_MEMBASE;
						ins->inst_basereg = vtaddr->inst_basereg;
						ins->inst_offset = vtaddr->inst_offset;
					} else
						NOT_IMPLEMENTED;
				} else if (cfg->gsharedvt && cfg->gsharedvt_vreg_to_idx [var->dreg] < 0) {
					/* gsharedvt arg passed by ref */
					g_assert (var->opcode == OP_GSHAREDVT_ARG_REGOFFSET);

					ins->opcode = OP_LOAD_MEMBASE;
					ins->inst_basereg = var->inst_basereg;
					ins->inst_offset = var->inst_offset;
				} else if (cfg->gsharedvt && cfg->gsharedvt_vreg_to_idx [var->dreg]) {
					MonoInst *load, *load2, *load3;
					int idx = cfg->gsharedvt_vreg_to_idx [var->dreg] - 1;
					int reg1, reg2, reg3;
					MonoInst *info_var = cfg->gsharedvt_info_var;
					MonoInst *locals_var = cfg->gsharedvt_locals_var;

					/*
					 * gsharedvt local.
					 * Compute the address of the local as gsharedvt_locals_var + gsharedvt_info_var->locals_offsets [idx].
					 */

					g_assert (var->opcode == OP_GSHAREDVT_LOCAL);

					g_assert (info_var);
					g_assert (locals_var);

					/* Mark the instruction used to compute the locals var as used */
					cfg->gsharedvt_locals_var_ins = NULL;

					/* Load the offset */
					if (info_var->opcode == OP_REGOFFSET) {
						reg1 = alloc_ireg (cfg);
						NEW_LOAD_MEMBASE (cfg, load, OP_LOAD_MEMBASE, reg1, info_var->inst_basereg, info_var->inst_offset);
					} else if (info_var->opcode == OP_REGVAR) {
						load = NULL;
						reg1 = info_var->dreg;
					} else {
						g_assert_not_reached ();
					}
					reg2 = alloc_ireg (cfg);
					NEW_LOAD_MEMBASE (cfg, load2, OP_LOADI4_MEMBASE, reg2, reg1, MONO_STRUCT_OFFSET (MonoGSharedVtMethodRuntimeInfo, entries) + (idx * TARGET_SIZEOF_VOID_P));
					/* Load the locals area address */
					reg3 = alloc_ireg (cfg);
					if (locals_var->opcode == OP_REGOFFSET) {
						NEW_LOAD_MEMBASE (cfg, load3, OP_LOAD_MEMBASE, reg3, locals_var->inst_basereg, locals_var->inst_offset);
					} else if (locals_var->opcode == OP_REGVAR) {
						NEW_UNALU (cfg, load3, OP_MOVE, reg3, locals_var->dreg);
					} else {
						g_assert_not_reached ();
					}
					/* Compute the address */
					ins->opcode = OP_PADD;
					ins->sreg1 = reg3;
					ins->sreg2 = reg2;

					mono_bblock_insert_before_ins (bb, ins, load3);
					mono_bblock_insert_before_ins (bb, load3, load2);
					if (load)
						mono_bblock_insert_before_ins (bb, load2, load);
				} else {
					g_assert (var->opcode == OP_REGOFFSET);

					ins->opcode = OP_ADD_IMM;
					ins->sreg1 = var->inst_basereg;
					ins->inst_imm = var->inst_offset;
				}

				*need_local_opts = TRUE;
				spec = INS_INFO (ins->opcode);
			}

			if (ins->opcode < MONO_CEE_LAST) {
				mono_print_ins (ins);
				g_assert_not_reached ();
			}

			/*
			 * Store opcodes have destbasereg in the dreg, but in reality, it is an
			 * src register.
			 * FIXME:
			 */
			if (MONO_IS_STORE_MEMBASE (ins)) {
				tmp_reg = ins->dreg;
				ins->dreg = ins->sreg2;
				ins->sreg2 = tmp_reg;
				store = TRUE;

				spec2 [MONO_INST_DEST] = ' ';
				spec2 [MONO_INST_SRC1] = spec [MONO_INST_SRC1];
				spec2 [MONO_INST_SRC2] = spec [MONO_INST_DEST];
				spec2 [MONO_INST_SRC3] = ' ';
				spec = spec2;
			} else if (MONO_IS_STORE_MEMINDEX (ins))
				g_assert_not_reached ();
			else
				store = FALSE;
			no_lvreg = FALSE;

			if (G_UNLIKELY (cfg->verbose_level > 2)) {
				printf ("\t %.3s %d", spec, ins->dreg);
				num_sregs = mono_inst_get_src_registers (ins, sregs);
				for (srcindex = 0; srcindex < num_sregs; ++srcindex)
					printf (" %d", sregs [srcindex]);
				printf ("\n");
			}

			/***************/
			/*    DREG     */
			/***************/
			regtype = spec [MONO_INST_DEST];
			g_assert (((ins->dreg == -1) && (regtype == ' ')) || ((ins->dreg != -1) && (regtype != ' ')));
			prev_dreg = -1;
			int dreg_using_dest_to_membase_op = -1;

			if ((ins->dreg != -1) && get_vreg_to_inst (cfg, ins->dreg)) {
				MonoInst *var = get_vreg_to_inst (cfg, ins->dreg);
				MonoInst *store_ins;
				int store_opcode;
				MonoInst *def_ins = ins;
				int dreg = ins->dreg; /* The original vreg */

				store_opcode = mono_type_to_store_membase (cfg, var->inst_vtype);

				if (var->opcode == OP_REGVAR) {
					ins->dreg = var->dreg;
				} else if ((ins->dreg == ins->sreg1) && (spec [MONO_INST_DEST] == 'i') && (spec [MONO_INST_SRC1] == 'i') && !vreg_to_lvreg [ins->dreg] && (op_to_op_dest_membase (store_opcode, ins->opcode) != -1)) {
					/*
					 * Instead of emitting a load+store, use a _membase opcode.
					 */
					g_assert (var->opcode == OP_REGOFFSET);
					if (ins->opcode == OP_MOVE) {
						NULLIFY_INS (ins);
						def_ins = NULL;
					} else {
						dreg_using_dest_to_membase_op = ins->dreg;
						ins->opcode = GINT_TO_OPCODE (op_to_op_dest_membase (store_opcode, ins->opcode));
						ins->inst_basereg = var->inst_basereg;
						ins->inst_offset = var->inst_offset;
						ins->dreg = -1;
					}
					spec = INS_INFO (ins->opcode);
				} else {
					guint32 lvreg;

					g_assert (var->opcode == OP_REGOFFSET);

					prev_dreg = ins->dreg;

					/* Invalidate any previous lvreg for this vreg */
					vreg_to_lvreg [ins->dreg] = 0;

					lvreg = 0;

					if (COMPILE_SOFT_FLOAT (cfg) && store_opcode == OP_STORER8_MEMBASE_REG) {
						regtype = 'l';
						store_opcode = OP_STOREI8_MEMBASE_REG;
					}

					ins->dreg = alloc_dreg (cfg, stacktypes [regtype]);

#if SIZEOF_REGISTER != 8
					if (regtype == 'l') {
						NEW_STORE_MEMBASE (cfg, store_ins, OP_STOREI4_MEMBASE_REG, var->inst_basereg, var->inst_offset + MINI_LS_WORD_OFFSET, MONO_LVREG_LS (ins->dreg));
						mono_bblock_insert_after_ins (bb, ins, store_ins);
						NEW_STORE_MEMBASE (cfg, store_ins, OP_STOREI4_MEMBASE_REG, var->inst_basereg, var->inst_offset + MINI_MS_WORD_OFFSET, MONO_LVREG_MS (ins->dreg));
						mono_bblock_insert_after_ins (bb, ins, store_ins);
						def_ins = store_ins;
					}
					else
#endif
					{
						g_assert (store_opcode != OP_STOREV_MEMBASE);

						/* Try to fuse the store into the instruction itself */
						/* FIXME: Add more instructions */
						if (!lvreg && ((ins->opcode == OP_ICONST) || ((ins->opcode == OP_I8CONST) && (ins->inst_c0 == 0)))) {
							ins->opcode = GINT_TO_OPCODE (store_membase_reg_to_store_membase_imm (store_opcode));
							ins->inst_imm = ins->inst_c0;
							ins->inst_destbasereg = var->inst_basereg;
							ins->inst_offset = var->inst_offset;
							spec = INS_INFO (ins->opcode);
						} else if (!lvreg && ((ins->opcode == OP_MOVE) || (ins->opcode == OP_FMOVE) || (ins->opcode == OP_LMOVE) || (ins->opcode == OP_RMOVE))) {
							ins->opcode = GINT_TO_OPCODE (store_opcode);
							ins->inst_destbasereg = var->inst_basereg;
							ins->inst_offset = var->inst_offset;

							no_lvreg = TRUE;

							tmp_reg = ins->dreg;
							ins->dreg = ins->sreg2;
							ins->sreg2 = tmp_reg;
							store = TRUE;

							spec2 [MONO_INST_DEST] = ' ';
							spec2 [MONO_INST_SRC1] = spec [MONO_INST_SRC1];
							spec2 [MONO_INST_SRC2] = spec [MONO_INST_DEST];
							spec2 [MONO_INST_SRC3] = ' ';
							spec = spec2;
						} else if (!lvreg && (op_to_op_store_membase (store_opcode, ins->opcode) != -1)) {
							// FIXME: The backends expect the base reg to be in inst_basereg
							ins->opcode = GINT_TO_OPCODE (op_to_op_store_membase (store_opcode, ins->opcode));
							ins->dreg = -1;
							ins->inst_basereg = var->inst_basereg;
							ins->inst_offset = var->inst_offset;
							spec = INS_INFO (ins->opcode);
						} else {
							/* printf ("INS: "); mono_print_ins (ins); */
							/* Create a store instruction */
							NEW_STORE_MEMBASE (cfg, store_ins, store_opcode, var->inst_basereg, var->inst_offset, ins->dreg);
							if (store_ins->opcode == OP_STOREX_MEMBASE)
								mini_type_to_eval_stack_type (cfg, var->inst_vtype, store_ins);

							/* Insert it after the instruction */
							mono_bblock_insert_after_ins (bb, ins, store_ins);

							def_ins = store_ins;

							/*
							 * We can't assign ins->dreg to var->dreg here, since the
							 * sregs could use it. So set a flag, and do it after
							 * the sregs.
							 */
							if (!((var)->flags & (MONO_INST_VOLATILE|MONO_INST_INDIRECT)))
								dest_has_lvreg = TRUE;
						}
					}
				}

				if (def_ins && !live_range_start [dreg]) {
					live_range_start [dreg] = def_ins;
					live_range_start_bb [dreg] = bb;
				}

				if (cfg->compute_gc_maps && def_ins && (var->flags & MONO_INST_GC_TRACK)) {
					MonoInst *tmp;

					MONO_INST_NEW (cfg, tmp, OP_GC_LIVENESS_DEF);
					tmp->inst_c1 = dreg;
					mono_bblock_insert_after_ins (bb, def_ins, tmp);
				}
			}

			/************/
			/*  SREGS   */
			/************/
			num_sregs = mono_inst_get_src_registers (ins, sregs);
			for (srcindex = 0; srcindex < 3; ++srcindex) {
				regtype = spec [MONO_INST_SRC1 + srcindex];
				sreg = sregs [srcindex];

				g_assert (((sreg == -1) && (regtype == ' ')) || ((sreg != -1) && (regtype != ' ')));
				if ((sreg != -1) && get_vreg_to_inst (cfg, sreg)) {
					MonoInst *var = get_vreg_to_inst (cfg, sreg);
					MonoInst *use_ins = ins;
					MonoInst *load_ins;
					guint32 load_opcode;

					if (var->opcode == OP_REGVAR) {
						sregs [srcindex] = var->dreg;
						//mono_inst_set_src_registers (ins, sregs);
						live_range_end [sreg] = use_ins;
						live_range_end_bb [sreg] = bb;

						if (cfg->compute_gc_maps && var->dreg < orig_next_vreg && (var->flags & MONO_INST_GC_TRACK)) {
							MonoInst *tmp;

							MONO_INST_NEW (cfg, tmp, OP_GC_LIVENESS_USE);
							/* var->dreg is a hreg */
							tmp->inst_c1 = sreg;
							mono_bblock_insert_after_ins (bb, ins, tmp);
						}

						continue;
					}

					g_assert (var->opcode == OP_REGOFFSET);

					load_opcode = mono_type_to_load_membase (cfg, var->inst_vtype);

					g_assert (load_opcode != OP_LOADV_MEMBASE);

					if (vreg_to_lvreg [sreg]) {
						g_assert (vreg_to_lvreg [sreg] != -1);

						/* The variable is already loaded to an lvreg */
						if (G_UNLIKELY (cfg->verbose_level > 2))
							printf ("\t\tUse lvreg R%d for R%d.\n", vreg_to_lvreg [sreg], sreg);
						sregs [srcindex] = vreg_to_lvreg [sreg];
						//mono_inst_set_src_registers (ins, sregs);
						continue;
					}

					/* Try to fuse the load into the instruction */
					if ((srcindex == 0) && (op_to_op_src1_membase (cfg, load_opcode, ins->opcode) != -1)) {
						ins->opcode = GINT_TO_OPCODE (op_to_op_src1_membase (cfg, load_opcode, ins->opcode));
						sregs [0] = var->inst_basereg;
						//mono_inst_set_src_registers (ins, sregs);
						ins->inst_offset = var->inst_offset;
					} else if ((srcindex == 1) && (op_to_op_src2_membase (cfg, load_opcode, ins->opcode) != -1)) {
						ins->opcode = GINT_TO_OPCODE (op_to_op_src2_membase (cfg, load_opcode, ins->opcode));
						sregs [1] = var->inst_basereg;
						//mono_inst_set_src_registers (ins, sregs);
						ins->inst_offset = var->inst_offset;
					} else {
						if (MONO_IS_REAL_MOVE (ins)) {
							ins->opcode = OP_NOP;
							sreg = ins->dreg;
						} else {
							//printf ("%d ", srcindex); mono_print_ins (ins);

							sreg = alloc_dreg (cfg, stacktypes [regtype]);

							if (!((var)->flags & (MONO_INST_VOLATILE|MONO_INST_INDIRECT)) && !no_lvreg) {
								if (var->dreg == prev_dreg) {
									/*
									 * sreg refers to the value loaded by the load
									 * emitted below, but we need to use ins->dreg
									 * since it refers to the store emitted earlier.
									 */
									sreg = ins->dreg;
								}
								g_assert (sreg != -1);
								if (var->dreg == dreg_using_dest_to_membase_op) {
									if (cfg->verbose_level > 2)
										printf ("\tCan't cache R%d because it's part of a dreg dest_membase optimization\n", var->dreg);
								} else {
									vreg_to_lvreg [var->dreg] = sreg;
								}
								if (lvregs_len >= lvregs_size) {
									guint32 *new_lvregs = mono_mempool_alloc0 (cfg->mempool, sizeof (guint32) * lvregs_size * 2);
									memcpy (new_lvregs, lvregs, sizeof (guint32) * lvregs_size);
									lvregs = new_lvregs;
									lvregs_size *= 2;
								}
								lvregs [lvregs_len ++] = var->dreg;
							}
						}

						sregs [srcindex] = sreg;
						//mono_inst_set_src_registers (ins, sregs);

#if SIZEOF_REGISTER != 8
						if (regtype == 'l') {
							NEW_LOAD_MEMBASE (cfg, load_ins, OP_LOADI4_MEMBASE, MONO_LVREG_MS (sreg), var->inst_basereg, var->inst_offset + MINI_MS_WORD_OFFSET);
							mono_bblock_insert_before_ins (bb, ins, load_ins);
							NEW_LOAD_MEMBASE (cfg, load_ins, OP_LOADI4_MEMBASE, MONO_LVREG_LS (sreg), var->inst_basereg, var->inst_offset + MINI_LS_WORD_OFFSET);
							mono_bblock_insert_before_ins (bb, ins, load_ins);
							use_ins = load_ins;
						}
						else
#endif
						{
#if SIZEOF_REGISTER == 4
							g_assert (load_opcode != OP_LOADI8_MEMBASE);
#endif
							NEW_LOAD_MEMBASE (cfg, load_ins, load_opcode, sreg, var->inst_basereg, var->inst_offset);
							if (load_ins->opcode == OP_LOADX_MEMBASE)
								mini_type_to_eval_stack_type (cfg, var->inst_vtype, load_ins);
							mono_bblock_insert_before_ins (bb, ins, load_ins);
							use_ins = load_ins;
						}
						if (cfg->verbose_level > 2)
							mono_print_ins_index (0, use_ins);
					}

					if (var->dreg < orig_next_vreg) {
						live_range_end [var->dreg] = use_ins;
						live_range_end_bb [var->dreg] = bb;
					}

					if (cfg->compute_gc_maps && var->dreg < orig_next_vreg && (var->flags & MONO_INST_GC_TRACK)) {
						MonoInst *tmp;

						MONO_INST_NEW (cfg, tmp, OP_GC_LIVENESS_USE);
						tmp->inst_c1 = var->dreg;
						mono_bblock_insert_after_ins (bb, ins, tmp);
					}
				}
			}
			mono_inst_set_src_registers (ins, sregs);

			if (dest_has_lvreg) {
				g_assert (ins->dreg != -1);
				vreg_to_lvreg [prev_dreg] = ins->dreg;
				if (lvregs_len >= lvregs_size) {
					guint32 *new_lvregs = mono_mempool_alloc0 (cfg->mempool, sizeof (guint32) * lvregs_size * 2);
					memcpy (new_lvregs, lvregs, sizeof (guint32) * lvregs_size);
					lvregs = new_lvregs;
					lvregs_size *= 2;
				}
				lvregs [lvregs_len ++] = prev_dreg;
				dest_has_lvreg = FALSE;
			}

			if (store) {
				tmp_reg = ins->dreg;
				ins->dreg = ins->sreg2;
				ins->sreg2 = tmp_reg;
			}

			if (MONO_IS_CALL (ins)) {
				/* Clear vreg_to_lvreg array */
				for (i = 0; i < lvregs_len; i++)
					vreg_to_lvreg [lvregs [i]] = 0;
				lvregs_len = 0;
			} else if (ins->opcode == OP_NOP) {
				ins->dreg = -1;
				MONO_INST_NULLIFY_SREGS (ins);
			}

			if (cfg->verbose_level > 2)
				mono_print_ins_index (1, ins);
		}

		/* Extend the live range based on the liveness info */
		if (cfg->compute_precise_live_ranges && bb->live_out_set && bb->code) {
			for (i = 0; i < cfg->num_varinfo; i ++) {
				MonoMethodVar *vi = MONO_VARINFO (cfg, i);

				if (vreg_is_volatile (cfg, vi->vreg))
					/* The liveness info is incomplete */
					continue;

				if (mono_bitset_test_fast (bb->live_in_set, i) && !live_range_start [vi->vreg]) {
					/* Live from at least the first ins of this bb */
					live_range_start [vi->vreg] = bb->code;
					live_range_start_bb [vi->vreg] = bb;
				}

				if (mono_bitset_test_fast (bb->live_out_set, i)) {
					/* Live at least until the last ins of this bb */
					live_range_end [vi->vreg] = bb->last_ins;
					live_range_end_bb [vi->vreg] = bb;
				}
			}
		}
	}

	/*
	 * Emit LIVERANGE_START/LIVERANGE_END opcodes, the backend will implement them
	 * by storing the current native offset into MonoMethodVar->live_range_start/end.
	 */
	if (cfg->compute_precise_live_ranges && cfg->comp_done & MONO_COMP_LIVENESS) {
		for (i = 0; i < cfg->num_varinfo; ++i) {
			int vreg = MONO_VARINFO (cfg, i)->vreg;
			MonoInst *ins;

			if (live_range_start [vreg]) {
				MONO_INST_NEW (cfg, ins, OP_LIVERANGE_START);
				ins->inst_c0 = i;
				ins->inst_c1 = vreg;
				mono_bblock_insert_after_ins (live_range_start_bb [vreg], live_range_start [vreg], ins);
			}
			if (live_range_end [vreg]) {
				MONO_INST_NEW (cfg, ins, OP_LIVERANGE_END);
				ins->inst_c0 = i;
				ins->inst_c1 = vreg;
				if (live_range_end [vreg] == live_range_end_bb [vreg]->last_ins)
					mono_add_ins_to_end (live_range_end_bb [vreg], ins);
				else
					mono_bblock_insert_after_ins (live_range_end_bb [vreg], live_range_end [vreg], ins);
			}
		}
	}

	if (cfg->gsharedvt_locals_var_ins) {
		/* Nullify if unused */
		cfg->gsharedvt_locals_var_ins->opcode = OP_PCONST;
		cfg->gsharedvt_locals_var_ins->inst_imm = 0;
	}

	g_free (live_range_start);
	g_free (live_range_end);
	g_free (live_range_start_bb);
	g_free (live_range_end_bb);
}

/**
 * FIXME:
 * - use 'iadd' instead of 'int_add'
 * - handling ovf opcodes: decompose in method_to_ir.
 * - unify iregs/fregs
 *   -> partly done, the missing parts are:
 *   - a more complete unification would involve unifying the hregs as well, so
 *     code wouldn't need if (fp) all over the place. but that would mean the hregs
 *     would no longer map to the machine hregs, so the code generators would need to
 *     be modified. Also, on ia64 for example, niregs + nfregs > 256 -> bitmasks
 *     wouldn't work any more. Duplicating the code in mono_local_regalloc () into
 *     fp/non-fp branches speeds it up by about 15%.
 * - use sext/zext opcodes instead of shifts
 * - add OP_ICALL
 * - get rid of TEMPLOADs if possible and use vregs instead
 * - clean up usage of OP_P/OP_ opcodes
 * - cleanup usage of DUMMY_USE
 * - cleanup the setting of ins->type for MonoInst's which are pushed on the
 *   stack
 * - set the stack type and allocate a dreg in the EMIT_NEW macros
 * - get rid of all the <foo>2 stuff when the new JIT is ready.
 * - make sure handle_stack_args () is called before the branch is emitted
 * - when the new IR is done, get rid of all unused stuff
 * - COMPARE/BEQ as separate instructions or unify them ?
 *   - keeping them separate allows specialized compare instructions like
 *     compare_imm, compare_membase
 *   - most back ends unify fp compare+branch, fp compare+ceq
 * - integrate mono_save_args into inline_method
 * - get rid of the empty bblocks created by MONO_EMIT_NEW_BRACH_BLOCK2
 * - handle long shift opts on 32 bit platforms somehow: they require
 *   3 sregs (2 for arg1 and 1 for arg2)
 * - make byref a 'normal' type.
 * - use vregs for bb->out_stacks if possible, handle_global_vreg will make them a
 *   variable if needed.
 * - do not start a new IL level bblock when cfg->cbb is changed by a function call
 *   like inline_method.
 * - remove inlining restrictions
 * - fix LNEG and enable cfold of INEG
 * - generalize x86 optimizations like ldelema as a peephole optimization
 * - add store_mem_imm for amd64
 * - optimize the loading of the interruption flag in the managed->native wrappers
 * - avoid special handling of OP_NOP in passes
 * - move code inserting instructions into one function/macro.
 * - try a coalescing phase after liveness analysis
 * - add float -> vreg conversion + local optimizations on !x86
 * - figure out how to handle decomposed branches during optimizations, ie.
 *   compare+branch, op_jump_table+op_br etc.
 * - promote RuntimeXHandles to vregs
 * - vtype cleanups:
 *   - add a NEW_VARLOADA_VREG macro
 * - the vtype optimizations are blocked by the LDADDR opcodes generated for
 *   accessing vtype fields.
 * - get rid of I8CONST on 64 bit platforms
 * - dealing with the increase in code size due to branches created during opcode
 *   decomposition:
 *   - use extended basic blocks
 *     - all parts of the JIT
 *     - handle_global_vregs () && local regalloc
 *   - avoid introducing global vregs during decomposition, like 'vtable' in isinst
 * - sources of increase in code size:
 *   - vtypes
 *   - long compares
 *   - isinst and castclass
 *   - lvregs not allocated to global registers even if used multiple times
 * - call cctors outside the JIT, to make -v output more readable and JIT timings more
 *   meaningful.
 * - check for fp stack leakage in other opcodes too. (-> 'exceptions' optimization)
 * - add all micro optimizations from the old JIT
 * - put tree optimizations into the deadce pass
 * - decompose op_start_handler/op_endfilter/op_endfinally earlier using an arch
 *   specific function.
 * - unify the float comparison opcodes with the other comparison opcodes, i.e.
 *   fcompare + branchCC.
 * - create a helper function for allocating a stack slot, taking into account
 *   MONO_CFG_HAS_SPILLUP.
 * - merge r68207.
 * - optimize mono_regstate2_alloc_int/float.
 * - fix the pessimistic handling of variables accessed in exception handler blocks.
 * - need to write a tree optimization pass, but the creation of trees is difficult, i.e.
 *   parts of the tree could be separated by other instructions, killing the tree
 *   arguments, or stores killing loads etc. Also, should we fold loads into other
 *   instructions if the result of the load is used multiple times ?
 * - make the REM_IMM optimization in mini-x86.c arch-independent.
 * - LAST MERGE: 108395.
 * - when returning vtypes in registers, generate IR and append it to the end of the
 *   last bb instead of doing it in the epilog.
 * - change the store opcodes so they use sreg1 instead of dreg to store the base register.
 */

/*

NOTES
-----

- When to decompose opcodes:
  - earlier: this makes some optimizations hard to implement, since the low level IR
  no longer contains the necessary information. But it is easier to do.
  - later: harder to implement, enables more optimizations.
- Branches inside bblocks:
  - created when decomposing complex opcodes.
    - branches to another bblock: harmless, but not tracked by the branch
      optimizations, so need to branch to a label at the start of the bblock.
    - branches to inside the same bblock: very problematic, trips up the local
      reg allocator. Can be fixed by spitting the current bblock, but that is a
      complex operation, since some local vregs can become global vregs etc.
- Local/global vregs:
  - local vregs: temporary vregs used inside one bblock. Assigned to hregs by the
    local register allocator.
  - global vregs: used in more than one bblock. Have an associated MonoMethodVar
    structure, created by mono_create_var (). Assigned to hregs or the stack by
    the global register allocator.
- When to do optimizations like alu->alu_imm:
  - earlier -> saves work later on since the IR will be smaller/simpler
  - later -> can work on more instructions
- Handling of valuetypes:
  - When a vtype is pushed on the stack, a new temporary is created, an
    instruction computing its address (LDADDR) is emitted and pushed on
    the stack. Need to optimize cases when the vtype is used immediately as in
    argument passing, stloc etc.
- Instead of the to_end stuff in the old JIT, simply call the function handling
  the values on the stack before emitting the last instruction of the bb.
*/
#else /* !DISABLE_JIT */

MONO_EMPTY_SOURCE_FILE (method_to_ir);
#endif /* !DISABLE_JIT */
