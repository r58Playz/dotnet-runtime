/**
 * \file
 */

#include <config.h>
#include <mono/utils/mono-compiler.h>

#ifndef DISABLE_JIT

#include "mini.h"
#include "ir-emit.h"
#include <mono/metadata/abi-details.h>
#include <mono/metadata/class-abi-details.h>
#include <mono/utils/mono-time.h>


#define is_complex_isinst(klass) (mono_class_is_interface (klass) || m_class_get_rank (klass) || mono_class_is_nullable (klass) || mono_class_is_sealed (klass) || m_class_get_byval_arg (klass)->type == MONO_TYPE_VAR || m_class_get_byval_arg (klass)->type == MONO_TYPE_MVAR)

static int
get_castclass_cache_idx (MonoCompile *cfg)
{
	/* Each CASTCLASS_CACHE patch needs a unique index which identifies the call site */
	cfg->castclass_cache_index ++;
	return (cfg->method_index << 16) | cfg->castclass_cache_index;
}

static void
emit_cached_check_args (MonoCompile *cfg, MonoInst *obj, MonoClass *klass, int context_used, MonoInst *args[3])
{
	args [0] = obj;

	if (context_used) {
		MonoInst *cache_ins;

		cache_ins = mini_emit_get_rgctx_klass (cfg, context_used, klass, MONO_RGCTX_INFO_CAST_CACHE);

		/* klass - it's the second element of the cache entry*/
		EMIT_NEW_LOAD_MEMBASE (cfg, args [1], OP_LOAD_MEMBASE, alloc_preg (cfg), cache_ins->dreg, TARGET_SIZEOF_VOID_P);

		args [2] = cache_ins; /* cache */
	} else {
		int idx;

		g_assert (klass);
		EMIT_NEW_CLASSCONST (cfg, args [1], klass); /* klass */

		idx = get_castclass_cache_idx (cfg); /* inline cache*/
		args [2] = mini_emit_runtime_constant (cfg, MONO_PATCH_INFO_CASTCLASS_CACHE, GINT_TO_POINTER (idx));
	}
}

static MonoInst*
emit_isinst_with_cache (MonoCompile *cfg, MonoInst *obj, MonoClass *klass, int context_used)
{
	MonoInst *args [3];
	MonoMethod *mono_isinst = mono_marshal_get_isinst_with_cache ();

	emit_cached_check_args (cfg, obj, klass, context_used, args);
	return mono_emit_method_call (cfg, mono_isinst, args, NULL);
}

static MonoInst*
emit_castclass_with_cache_no_details (MonoCompile *cfg, MonoInst *obj, MonoClass *klass, int context_used)
{
	MonoInst *args [3];
	MonoMethod *mono_castclass = mono_marshal_get_castclass_with_cache ();
	MonoInst *res;

	emit_cached_check_args (cfg, obj, klass, context_used, args);

	res = mono_emit_method_call (cfg, mono_castclass, args, NULL);

	return res;
}

static MonoInst*
emit_castclass_with_cache (MonoCompile *cfg, MonoInst *obj, MonoClass *klass, int context_used)
{
	MonoInst *args [3];
	MonoMethod *mono_castclass = mono_marshal_get_castclass_with_cache ();
	MonoInst *res;

	emit_cached_check_args (cfg, obj, klass, context_used, args);

	mini_save_cast_details (cfg, klass, args [0]->dreg, TRUE);
	res = mono_emit_method_call (cfg, mono_castclass, args, NULL);
	mini_reset_cast_details (cfg);

	return res;
}

static void
mini_emit_class_check_inst (MonoCompile *cfg, int klass_reg, MonoClass *klass, MonoInst *klass_inst)
{
	if (klass_inst) {
		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, klass_reg, klass_inst->dreg);
	} else {
		MonoInst *ins = mini_emit_runtime_constant (cfg, MONO_PATCH_INFO_CLASS, klass);
		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, klass_reg, ins->dreg);
	}
	MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");
}


#ifdef HOST_BROWSER
/* MONO_WASM_JIT_CLASS_RECORD (metadata/object.c, plan abstract-hatching-stearns B2). */
extern int mono_wasm_class_record_bits (void);
extern int mono_wasm_class_record_offset (void);
extern gboolean mono_wasm_class_record_had_provisional_vtable (MonoClass *klass);
static gboolean wj_cast_target_unfinished (MonoClass *klass);

/* Bit 1: can the object's display decide a check against KLASS? A class of depth 1..8 (not an interface or array),
 * with no generic context, not an unfinished TypeBuilder (CAST_UNFINISHED's case), once the first record exists. */
static gboolean
wj_display_ok (MonoCompile *cfg, MonoClass *klass, MonoInst *klass_inst)
{
	if (!COMPILE_WASM (cfg) || klass_inst || !(mono_wasm_class_record_bits () & 1) || !mono_wasm_class_record_offset ())
		return FALSE;
	if (mono_class_is_interface (klass) || m_class_get_rank (klass) || wj_cast_target_unfinished (klass))
		return FALSE;
	mono_class_setup_supertypes (klass);
	return m_class_get_idepth (klass) >= 1 && m_class_get_idepth (klass) <= 8;
}

/* compare (display [idepth - 1] of the object whose vtable is VTABLE_REG, KLASS): the record is below the vtable, so the
 * negative part of the offset is an add (the wasm memarg offset is unsigned) */
extern gint32 mono_wasm_jit_classrec_bad;
static void
wj_emit_display_compare (MonoCompile *cfg, int vtable_reg, MonoClass *klass)
{
	int rec = alloc_preg (cfg), disp = alloc_preg (cfg), d = m_class_get_idepth (klass);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_PADD_IMM, rec, vtable_reg, mono_wasm_class_record_offset ());
	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, disp, rec, (d - 1) * TARGET_SIZEOF_VOID_P);
	if (mono_wasm_class_record_bits () & 16) {
		/* verify: the old answer -- vt->klass->idepth >= d && vt->klass->supertypes [d - 1] == klass -- against the
		 * display's, branch-free (a supertypes read past the class's own table is masked by the depth test), every
		 * disagreement added to mono_wasm_jit_classrec_bad (`[wasm-jit classrec] ... verify_bad=`, must read 0) */
		int kr = alloc_preg (cfg), idep = alloc_ireg (cfg), st = alloc_preg (cfg), sty = alloc_preg (cfg);
		int lt = alloc_ireg (cfg), deep = alloc_ireg (cfg), same = alloc_ireg (cfg), old_ok = alloc_ireg (cfg);
		int dok = alloc_ireg (cfg), bad = alloc_ireg (cfg), a = alloc_preg (cfg), v = alloc_ireg (cfg);
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, kr, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
		MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU2_MEMBASE, idep, kr, GINTPTR_TO_TMREG (m_class_offsetof_idepth ()));
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, st, kr, GINTPTR_TO_TMREG (m_class_offsetof_supertypes ()));
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, sty, st, (d - 1) * TARGET_SIZEOF_VOID_P);
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, idep, d);
		MONO_EMIT_NEW_UNALU (cfg, OP_ICLT_UN, lt, -1);
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IXOR_IMM, deep, lt, 1);
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, sty, (gsize) WJ_NAMED (cfg, klass, WJ_SYM_CLASS, klass));
		MONO_EMIT_NEW_UNALU (cfg, OP_ICEQ, same, -1);
		MONO_EMIT_NEW_BIALU (cfg, OP_IAND, old_ok, deep, same);
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, disp, (gsize) WJ_NAMED (cfg, klass, WJ_SYM_CLASS, klass));
		MONO_EMIT_NEW_UNALU (cfg, OP_ICEQ, dok, -1);
		MONO_EMIT_NEW_BIALU (cfg, OP_IXOR, bad, old_ok, dok);
		MONO_EMIT_NEW_PCONST (cfg, a, (gpointer) &mono_wasm_jit_classrec_bad);
		MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, v, a, 0);
		MONO_EMIT_NEW_BIALU (cfg, OP_IADD, v, v, bad);
		MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI4_MEMBASE_REG, a, 0, v);
	}
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, disp, (gsize) WJ_NAMED (cfg, klass, WJ_SYM_CLASS, klass));
	mono_wasm_jit_counters [WJC_CLASSREC_DISPLAY_SITES]++;
}

/* Bit 2: KLASS's runtime vtable, when a sealed check may compare the object's vtable with it */
static MonoVTable *
wj_sealed_vtable (MonoCompile *cfg, MonoClass *klass)
{
	MonoVTable *vt;
	if (!COMPILE_WASM (cfg) || !(mono_wasm_class_record_bits () & 2) || m_class_get_rank (klass) || wj_cast_target_unfinished (klass))
		return NULL;
	if (mono_wasm_class_record_had_provisional_vtable (klass))
		return NULL;   /* it may have two live vtables (metadata/object.c) */
	vt = mono_class_try_get_vtable (klass);
	if (vt)
		mono_wasm_jit_counters [WJC_CLASSREC_SEALED_SITES]++;
	return vt;
}

/* Bit 4: KLASS's runtime vtable when KLASS is a vector (rank 1, SZARRAY): a castclass compares the object's vtable with
 * it first and succeeds on a match, before the general array check (vt -> klass -> rank, cast_class -> supertypes, and
 * the bounds word: ~5 dependent loads). IKVM's erased signatures (R527) cast every load of an array-typed field (M11). */
static MonoVTable *
wj_array_exact_vtable (MonoCompile *cfg, MonoClass *klass)
{
	MonoVTable *vt;
	if (!COMPILE_WASM (cfg) || !(mono_wasm_class_record_bits () & 4) || m_class_get_rank (klass) != 1 ||
	    m_class_get_byval_arg (klass)->type != MONO_TYPE_SZARRAY || wj_cast_target_unfinished (klass))
		return NULL;
	if (mono_wasm_class_record_had_provisional_vtable (klass) || mono_wasm_class_record_had_provisional_vtable (m_class_get_element_class (klass)))
		return NULL;
	vt = mono_class_try_get_vtable (klass);
	if (vt)
		mono_wasm_jit_counters [WJC_CLASSREC_ARRAY_SITES]++;
	return vt;
}
#endif

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_CAST_IC (mini-wasm.c has the knob): a tier-2 interface check's cache word, or NULL. BIT is the check's kind
 * (1 castclass, 2 isinst). */
extern int mono_wasm_jit_cast_ic;
extern gint32 *mono_wasm_jit_word_alloc (void);
gint32 mono_wasm_jit_cast_ic_sites;   /* `[wasm-jit cast-elim] ... cast_ic sites=` */
static gint32 *
wj_cast_ic_word (MonoCompile *cfg, int bit)
{
	gint32 *w;
	if (!COMPILE_WASM (cfg) || cfg->compile_aot || !(mono_wasm_jit_cast_ic & bit) || cfg->wasm_jit_tier < 2)
		return NULL;
	if ((w = mono_wasm_jit_word_alloc ()))
		mono_atomic_inc_i32 (&mono_wasm_jit_cast_ic_sites);
	return w;
}

/* compare the object's vtable (VTABLE_REG) with the site's word W, the last vtable that passed: equal goes to HIT; else
 * the new current block, cold, runs the full check. WA gets the word's address for the store after a pass. A word only
 * ever holds a vtable that passed this check, and a vtable's answer never changes, so a racing reader is sound. */
static void
wj_cast_ic_probe (MonoCompile *cfg, gint32 *w, int vtable_reg, MonoBasicBlock *hit, int *wa)
{
	MonoBasicBlock *miss_bb;
	int cw = alloc_preg (cfg);
	*wa = alloc_preg (cfg);
	NEW_BBLOCK (cfg, miss_bb);
	MONO_EMIT_NEW_PCONST (cfg, *wa, w);
	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, cw, *wa, 0);
	MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, vtable_reg, cw);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, miss_bb);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, hit);
	MONO_START_BB (cfg, miss_bb);
	miss_bb->wasm_cold = 1;   /* the probe's branch carries the unlikely hint, as a guarded inline's fallback does */
}
#endif

static void
mini_emit_isninst_cast_inst (MonoCompile *cfg, int klass_reg, MonoClass *klass, MonoInst *klass_ins, MonoBasicBlock *false_target, MonoBasicBlock *true_target)
{
	int idepth_reg = alloc_preg (cfg);
	int stypes_reg = alloc_preg (cfg);
	int stype = alloc_preg (cfg);

	mono_class_setup_supertypes (klass);

	if (m_class_get_idepth (klass) > MONO_DEFAULT_SUPERTABLE_SIZE) {
		MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU2_MEMBASE, idepth_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_idepth ()));
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, idepth_reg, m_class_get_idepth (klass));
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBLT_UN, false_target);
	}
	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, stypes_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_supertypes ()));
	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, stype, stypes_reg, ((m_class_get_idepth (klass) - 1) * TARGET_SIZEOF_VOID_P));
	if (klass_ins) {
		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, stype, klass_ins->dreg);
	} else if (cfg->compile_aot) {
		int const_reg = alloc_preg (cfg);
		MONO_EMIT_NEW_CLASSCONST (cfg, const_reg, klass);
		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, stype, const_reg);
	} else {
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, stype, (gsize) WJ_NAMED (cfg, klass, WJ_SYM_CLASS, klass));
	}
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, true_target);
}


static void
mini_emit_interface_bitmap_check (MonoCompile *cfg, int intf_bit_reg, int base_reg, intptr_t offset, MonoClass *klass)
{
	int ibitmap_reg = alloc_preg (cfg);

	if (mono_opt_compressed_interface_bitmap) {
		MonoInst *args [2];
		MonoInst *res, *ins;
		NEW_LOAD_MEMBASE (cfg, ins, OP_LOAD_MEMBASE, ibitmap_reg, base_reg, (target_mgreg_t)offset);
		MONO_ADD_INS (cfg->cbb, ins);
		args [0] = ins;
		args [1] = mini_emit_runtime_constant (cfg, MONO_PATCH_INFO_IID, klass);
		res = mono_emit_jit_icall (cfg, mono_class_interface_match_compressed, args);
		MONO_EMIT_NEW_UNALU (cfg, OP_MOVE, intf_bit_reg, res->dreg);
	} else {
		int ibitmap_byte_reg = alloc_preg (cfg);

		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, ibitmap_reg, base_reg, GINTPTR_TO_TMREG (offset));

		if (cfg->compile_aot) {
			int iid_reg = alloc_preg (cfg);
			int shifted_iid_reg = alloc_preg (cfg);
			int ibitmap_byte_address_reg = alloc_preg (cfg);
			int masked_iid_reg = alloc_preg (cfg);
			int iid_one_bit_reg = alloc_preg (cfg);
			int iid_bit_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_AOTCONST (cfg, iid_reg, klass, MONO_PATCH_INFO_IID);
#ifdef MONO_PAGED_INTERFACE_BITMAP
			int page_reg = alloc_preg (cfg), page_offset_reg = alloc_preg (cfg), page_address_reg = alloc_preg (cfg), byte_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_SHR_UN_IMM, page_reg, iid_reg, MONO_IBITMAP_PAGE_SHIFT);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_SHL_IMM, page_offset_reg, page_reg, TARGET_SIZEOF_VOID_P == 8 ? 3 : 2);
			MONO_EMIT_NEW_BIALU (cfg, OP_PADD, page_address_reg, ibitmap_reg, page_offset_reg);
			ibitmap_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, ibitmap_reg, page_address_reg, 0);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_SHR_UN_IMM, byte_reg, iid_reg, 3);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_AND_IMM, shifted_iid_reg, byte_reg, MONO_IBITMAP_PAGE_BYTES - 1);
#else
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_SHR_IMM, shifted_iid_reg, iid_reg, 3);
#endif
			MONO_EMIT_NEW_BIALU (cfg, OP_PADD, ibitmap_byte_address_reg, ibitmap_reg, shifted_iid_reg);
			MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, ibitmap_byte_reg, ibitmap_byte_address_reg, 0);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IAND_IMM, masked_iid_reg, iid_reg, 7);
			MONO_EMIT_NEW_ICONST (cfg, iid_one_bit_reg, 1);
			MONO_EMIT_NEW_BIALU (cfg, OP_ISHL, iid_bit_reg, iid_one_bit_reg, masked_iid_reg);
			MONO_EMIT_NEW_BIALU (cfg, OP_IAND, intf_bit_reg, ibitmap_byte_reg, iid_bit_reg);
		} else {
			guint32 iid_byte = m_class_get_interface_id (klass) >> 3;
#ifdef MONO_PAGED_INTERFACE_BITMAP
			guint32 iid_page = (m_class_get_interface_id (klass) >> MONO_IBITMAP_PAGE_SHIFT) * TARGET_SIZEOF_VOID_P;
			int page_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, page_reg, ibitmap_reg, iid_page);
			WJ_NAME_INS (cfg, cfg->cbb->last_ins, iid_page, WJ_SYM_IID_PAGE, klass);
			ibitmap_reg = page_reg;
			iid_byte &= MONO_IBITMAP_PAGE_BYTES - 1;
#endif
			MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI1_MEMBASE, ibitmap_byte_reg, ibitmap_reg, iid_byte);
			WJ_NAME_INS (cfg, cfg->cbb->last_ins, iid_byte, WJ_SYM_IID_BYTE, klass);
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_AND_IMM, intf_bit_reg, ibitmap_byte_reg, ((target_mgreg_t)1) << (m_class_get_interface_id (klass) & 7));
			WJ_NAME_INS (cfg, cfg->cbb->last_ins, 1u << (m_class_get_interface_id (klass) & 7), WJ_SYM_IID_BIT, klass);
	    }
	}
}

/*
 * Emit code which loads into "intf_bit_reg" a nonzero value if the MonoClass
 * stored in "klass_reg" implements the interface "klass".
 */
static void
mini_emit_load_intf_bit_reg_class (MonoCompile *cfg, int intf_bit_reg, int klass_reg, MonoClass *klass)
{
	mini_emit_interface_bitmap_check (cfg, intf_bit_reg, klass_reg, m_class_offsetof_interface_bitmap (), klass);
}

/*
 * Emit code which loads into "intf_bit_reg" a nonzero value if the MonoVTable
 * stored in "vtable_reg" implements the interface "klass".
 */
static void
mini_emit_load_intf_bit_reg_vtable (MonoCompile *cfg, int intf_bit_reg, int vtable_reg, MonoClass *klass)
{
	mini_emit_interface_bitmap_check (cfg, intf_bit_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, interface_bitmap), klass);
}

/*
 * Emit code which checks whenever the interface id of @klass is smaller than
 * than the value given by max_iid_reg.
*/
static void
mini_emit_max_iid_check (MonoCompile *cfg, int max_iid_reg, MonoClass *klass,
						 MonoBasicBlock *false_target)
{
	if (cfg->compile_aot) {
		int iid_reg = alloc_preg (cfg);
		MONO_EMIT_NEW_AOTCONST (cfg, iid_reg, klass, MONO_PATCH_INFO_IID);
		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, max_iid_reg, iid_reg);
	}
	else {
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, max_iid_reg, m_class_get_interface_id (klass));
		WJ_NAME_INS (cfg, cfg->cbb->last_ins, m_class_get_interface_id (klass), WJ_SYM_IID, klass);
	}
	if (false_target)
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBLT_UN, false_target);
	else
		MONO_EMIT_NEW_COND_EXC (cfg, LT_UN, "InvalidCastException");
}

/* Same as above, but obtains max_iid from a vtable */
static void
mini_emit_max_iid_check_vtable (MonoCompile *cfg, int vtable_reg, MonoClass *klass,
								 MonoBasicBlock *false_target)
{
	int max_iid_reg = alloc_preg (cfg);

	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU4_MEMBASE, max_iid_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, max_interface_id));
	mini_emit_max_iid_check (cfg, max_iid_reg, klass, false_target);
}

/* Same as above, but obtains max_iid from a klass */
static void
mini_emit_max_iid_check_class (MonoCompile *cfg, int klass_reg, MonoClass *klass,
								 MonoBasicBlock *false_target)
{
	int max_iid_reg = alloc_preg (cfg);

	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU4_MEMBASE, max_iid_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_max_interface_id ()));
	mini_emit_max_iid_check (cfg, max_iid_reg, klass, false_target);
}

static void
mini_emit_class_check_branch (MonoCompile *cfg, int klass_reg, MonoClass *klass, int branch_op, MonoBasicBlock *target)
{
	if (cfg->compile_aot) {
		int const_reg = alloc_preg (cfg);
		MONO_EMIT_NEW_CLASSCONST (cfg, const_reg, klass);
		MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, klass_reg, const_reg);
	} else {
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, klass_reg, (gsize) WJ_NAMED (cfg, klass, WJ_SYM_CLASS, klass));
	}
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, branch_op, target);
}


static void
mini_emit_isninst_cast (MonoCompile *cfg, int klass_reg, MonoClass *klass, MonoBasicBlock *false_target, MonoBasicBlock *true_target)
{
	mini_emit_isninst_cast_inst (cfg, klass_reg, klass, NULL, false_target, true_target);
}

static void
mini_emit_iface_cast (MonoCompile *cfg, int vtable_reg, MonoClass *klass, MonoBasicBlock *false_target, MonoBasicBlock *true_target)
{
	int intf_reg = alloc_preg (cfg);

	mini_emit_max_iid_check_vtable (cfg, vtable_reg, klass, false_target);
	mini_emit_load_intf_bit_reg_vtable (cfg, intf_reg, vtable_reg, klass);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, intf_reg, 0);
	if (true_target)
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, true_target);
	else
		MONO_EMIT_NEW_COND_EXC (cfg, EQ, "InvalidCastException");
}

/*
 * Variant of the above that takes a register to the class, not the vtable.
 */
static void
mini_emit_iface_class_cast (MonoCompile *cfg, int klass_reg, MonoClass *klass, MonoBasicBlock *false_target, MonoBasicBlock *true_target)
{
	int intf_bit_reg = alloc_preg (cfg);

	mini_emit_max_iid_check_class (cfg, klass_reg, klass, false_target);
	mini_emit_load_intf_bit_reg_class (cfg, intf_bit_reg, klass_reg, klass);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, intf_bit_reg, 0);
	if (true_target)
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, true_target);
	else
		MONO_EMIT_NEW_COND_EXC (cfg, EQ, "InvalidCastException");
}


static void
mini_emit_castclass (MonoCompile *cfg, int obj_reg, int klass_reg, MonoClass *klass, MonoBasicBlock *object_is_null);

static void
mini_emit_castclass_inst (MonoCompile *cfg, int obj_reg, int klass_reg, MonoClass *klass, MonoInst *klass_inst, MonoBasicBlock *object_is_null)
{
	if (m_class_get_rank (klass)) {
		int rank_reg = alloc_preg (cfg);
		int eclass_reg = alloc_preg (cfg);

		g_assert (!klass_inst);

		MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, rank_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_rank ()));
		MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, rank_reg, m_class_get_rank (klass));
		MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");

		//		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, eclass_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_cast_class ()));
		if (m_class_is_array_special_interface (m_class_get_cast_class (klass))) {
			MonoInst *src;

			MONO_INST_NEW (cfg, src, OP_LOCAL);
			src->dreg = obj_reg;
			emit_castclass_with_cache_no_details (cfg, src, klass, 0);
		} else if (m_class_get_cast_class (klass) == mono_defaults.object_class) {
			int parent_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, parent_reg, eclass_reg, GINTPTR_TO_TMREG (m_class_offsetof_parent ()));
			mini_emit_class_check_branch (cfg, parent_reg, m_class_get_parent (mono_defaults.enum_class), OP_PBNE_UN, object_is_null);
			mini_emit_class_check (cfg, eclass_reg, mono_defaults.enum_class);
		} else if (m_class_get_cast_class (klass) == m_class_get_parent (mono_defaults.enum_class)) {
			mini_emit_class_check_branch (cfg, eclass_reg, m_class_get_parent (mono_defaults.enum_class), OP_PBEQ, object_is_null);
			mini_emit_class_check (cfg, eclass_reg, mono_defaults.enum_class);
		} else if (m_class_get_cast_class (klass) == mono_defaults.enum_class) {
			mini_emit_class_check (cfg, eclass_reg, mono_defaults.enum_class);
		} else if (mono_class_is_interface (m_class_get_cast_class (klass))) {
			mini_emit_iface_class_cast (cfg, eclass_reg, m_class_get_cast_class (klass), NULL, NULL);
		} else {
			// Pass -1 as obj_reg to skip the check below for arrays of arrays
			mini_emit_castclass (cfg, -1, eclass_reg, m_class_get_cast_class (klass), object_is_null);
		}

		if ((m_class_get_rank (klass) == 1) && (m_class_get_byval_arg (klass)->type == MONO_TYPE_SZARRAY) && (obj_reg != -1)) {
			/* Check that the object is a vector too */
			int bounds_reg = alloc_preg (cfg);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, bounds_reg, obj_reg, MONO_STRUCT_OFFSET (MonoArray, bounds));
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, bounds_reg, 0);
			MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");
		}
	} else {
		int idepth_reg = alloc_preg (cfg);
		int stypes_reg = alloc_preg (cfg);
		int stype = alloc_preg (cfg);

		mono_class_setup_supertypes (klass);

		if (m_class_get_idepth (klass) > MONO_DEFAULT_SUPERTABLE_SIZE) {
			MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU2_MEMBASE, idepth_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_idepth ()));
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, idepth_reg, m_class_get_idepth (klass));
			MONO_EMIT_NEW_COND_EXC (cfg, LT_UN, "InvalidCastException");
		}
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, stypes_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_supertypes ()));
		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, stype, stypes_reg, ((m_class_get_idepth (klass) - 1) * TARGET_SIZEOF_VOID_P));
		mini_emit_class_check_inst (cfg, stype, klass, klass_inst);
	}
}

static void
mini_emit_castclass (MonoCompile *cfg, int obj_reg, int klass_reg, MonoClass *klass, MonoBasicBlock *object_is_null)
{
	mini_emit_castclass_inst (cfg, obj_reg, klass_reg, klass, NULL, object_is_null);
}

static void
emit_special_array_iface_check (MonoCompile *cfg, MonoInst *src, MonoClass* klass, int vtable_reg, MonoBasicBlock *not_an_array, MonoBasicBlock *true_bb, int context_used)
{
	int rank_reg;

	if (!m_class_is_array_special_interface (klass))
		return;

	rank_reg = alloc_ireg (cfg);

	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, rank_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, rank));
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, rank_reg, 1);
	if (not_an_array)
		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBNE_UN, not_an_array);
	else
		MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");

	emit_castclass_with_cache_no_details (cfg, src, klass, context_used);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, true_bb);
}

/*
 * Returns NULL and set the cfg exception on error.
 */
static MonoInst*
handle_castclass (MonoCompile *cfg, MonoClass *klass, MonoInst *src, int context_used)
{
	MonoBasicBlock *is_null_bb;
	int obj_reg = src->dreg;
	MonoInst *klass_inst = NULL;

	if (MONO_INS_IS_PCONST_NULL (src))
		return src;

	if (context_used) {

		if (is_complex_isinst (klass))
			return emit_castclass_with_cache (cfg, src, klass, context_used);

		klass_inst = mini_emit_get_rgctx_klass (cfg, context_used, klass, MONO_RGCTX_INFO_KLASS);
	}

	NEW_BBLOCK (cfg, is_null_bb);

	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, obj_reg, 0);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, is_null_bb);

	mini_save_cast_details (cfg, klass, obj_reg, FALSE);

	if (mono_class_is_interface (klass)) {
		int tmp_reg = alloc_preg (cfg);
		MonoBasicBlock *interface_fail_bb = NULL;

		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, tmp_reg, obj_reg, MONO_STRUCT_OFFSET (MonoObject, vtable));

		if (m_class_is_array_special_interface (klass)) {
			NEW_BBLOCK (cfg, interface_fail_bb);
			mini_emit_iface_cast (cfg, tmp_reg, klass, interface_fail_bb, is_null_bb);
			// iface bitmap check failed
			MONO_START_BB (cfg, interface_fail_bb);

			//Check if it's a rank zero array and emit fallback casting
			emit_special_array_iface_check (cfg, src, klass, tmp_reg, NULL, is_null_bb, context_used);
		} else {
#ifdef HOST_BROWSER
			gint32 *icw = context_used ? NULL : wj_cast_ic_word (cfg, 1);
			if (icw) {
				int wa;
				wj_cast_ic_probe (cfg, icw, tmp_reg, is_null_bb, &wa);
				mini_emit_iface_cast (cfg, tmp_reg, klass, NULL, NULL);   /* throws on a failure */
				MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, wa, 0, tmp_reg);
			} else
#endif
			mini_emit_iface_cast (cfg, tmp_reg, klass, NULL, NULL);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, is_null_bb);
		}
	} else {
		int vtable_reg = alloc_preg (cfg);
		int klass_reg = alloc_preg (cfg);

		MONO_EMIT_NEW_LOAD_MEMBASE (cfg, vtable_reg, obj_reg, MONO_STRUCT_OFFSET (MonoObject, vtable));

		if (!m_class_get_rank (klass) && mono_class_is_sealed (klass)) {
#ifdef HOST_BROWSER
			MonoVTable *svt = cfg->compile_aot ? NULL : wj_sealed_vtable (cfg, klass);
#else
			MonoVTable *svt = NULL;
#endif
			if (cfg->compile_aot) {
				MonoInst *vtable_ins;
				EMIT_NEW_AOTCONST (cfg, vtable_ins, MONO_PATCH_INFO_VTABLE, klass);
				MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, vtable_reg, vtable_ins->dreg);
			} else if (svt) {
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, vtable_reg, (gsize) WJ_NAMED (cfg, svt, WJ_SYM_VTABLE, svt));   /* B2 bit 2 */
			} else {
				MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, klass_reg, (gsize) WJ_NAMED (cfg, klass, WJ_SYM_CLASS, klass));
			}
			MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");
		}
#ifdef HOST_BROWSER
		else if (wj_display_ok (cfg, klass, klass_inst)) {
			wj_emit_display_compare (cfg, vtable_reg, klass);   /* B2 bit 1 */
			MONO_EMIT_NEW_COND_EXC (cfg, NE_UN, "InvalidCastException");
		}
#endif
		else {
#ifdef HOST_BROWSER
			MonoVTable *avt = (cfg->compile_aot || klass_inst) ? NULL : wj_array_exact_vtable (cfg, klass);
			if (avt) {   /* B2 bit 4: the exact vector type passes on one compare */
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, vtable_reg, (gsize) WJ_NAMED (cfg, avt, WJ_SYM_VTABLE, avt));
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, is_null_bb);
			}
#endif
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
			mini_emit_castclass_inst (cfg, obj_reg, klass_reg, klass, klass_inst, is_null_bb);
		}
	}

	MONO_START_BB (cfg, is_null_bb);

	mini_reset_cast_details (cfg);

	return src;
}

/*
 * Returns NULL and set the cfg exception on error.
 */
static MonoInst*
handle_isinst (MonoCompile *cfg, MonoClass *klass, MonoInst *src, int context_used)
{
	MonoInst *ins;
	MonoBasicBlock *is_null_bb, *false_bb, *end_bb;
	int obj_reg = src->dreg;
	int vtable_reg = alloc_preg (cfg);
	int res_reg = alloc_ireg_ref (cfg);
	MonoInst *klass_inst = NULL;

	if (context_used) {
		if(is_complex_isinst (klass))
			return emit_isinst_with_cache (cfg, src, klass, context_used);

		klass_inst = mini_emit_get_rgctx_klass (cfg, context_used, klass, MONO_RGCTX_INFO_KLASS);
	}

	NEW_BBLOCK (cfg, is_null_bb);
	NEW_BBLOCK (cfg, false_bb);
	NEW_BBLOCK (cfg, end_bb);

	/* Do the assignment at the beginning, so the other assignment can be if converted */
	EMIT_NEW_UNALU (cfg, ins, OP_MOVE, res_reg, obj_reg);
	ins->type = STACK_OBJ;
	ins->klass = klass;

	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, obj_reg, 0);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBEQ, is_null_bb);

	MONO_EMIT_NEW_LOAD_MEMBASE (cfg, vtable_reg, obj_reg, MONO_STRUCT_OFFSET (MonoObject, vtable));

	if (mono_class_is_interface (klass)) {
		MonoBasicBlock *interface_fail_bb;

		NEW_BBLOCK (cfg, interface_fail_bb);

#ifdef HOST_BROWSER
		gint32 *icw = context_used ? NULL : wj_cast_ic_word (cfg, 2);
		if (icw) {
			MonoBasicBlock *pass_bb;
			int wa;
			NEW_BBLOCK (cfg, pass_bb);
			wj_cast_ic_probe (cfg, icw, vtable_reg, is_null_bb, &wa);
			mini_emit_iface_cast (cfg, vtable_reg, klass, interface_fail_bb, pass_bb);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, interface_fail_bb);
			MONO_START_BB (cfg, pass_bb);
			MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STORE_MEMBASE_REG, wa, 0, vtable_reg);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, is_null_bb);
		} else
#endif
		mini_emit_iface_cast (cfg, vtable_reg, klass, interface_fail_bb, is_null_bb);
		MONO_START_BB (cfg, interface_fail_bb);

		if (m_class_is_array_special_interface (klass)) {
			MonoBasicBlock *not_an_array;
			MonoInst *move;
			int rank_reg = alloc_ireg (cfg);

			NEW_BBLOCK (cfg, not_an_array);
			MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, rank_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, rank));
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, rank_reg, 1);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_IBNE_UN, not_an_array);

			MonoInst *res_inst = emit_isinst_with_cache (cfg, src, klass, context_used);
			EMIT_NEW_UNALU (cfg, move, OP_MOVE, res_reg, res_inst->dreg);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

			MONO_START_BB (cfg, not_an_array);
		}

		MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, false_bb);
	} else {
		int klass_reg = alloc_preg (cfg);

		if (m_class_get_rank (klass)) {
			int rank_reg = alloc_preg (cfg);
			int eclass_reg = alloc_preg (cfg);

			if ((m_class_get_rank (klass) == 1) && (m_class_get_byval_arg (klass)->type == MONO_TYPE_SZARRAY)) {
				/* Check that the object is a vector too */
				int bounds_reg = alloc_preg (cfg);
				MONO_EMIT_NEW_LOAD_MEMBASE (cfg, bounds_reg, obj_reg, MONO_STRUCT_OFFSET (MonoArray, bounds));
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, bounds_reg, 0);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, false_bb);
			}

			g_assert (!context_used);
			MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, rank_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, rank));
			MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, rank_reg, m_class_get_rank (klass));
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, false_bb);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, eclass_reg, klass_reg, GINTPTR_TO_TMREG (m_class_offsetof_cast_class ()));
			if (m_class_is_array_special_interface (m_class_get_cast_class (klass))) {
				MonoInst *move, *res_inst;

				res_inst = emit_isinst_with_cache (cfg, src, klass, context_used);
				EMIT_NEW_UNALU (cfg, move, OP_MOVE, res_reg, res_inst->dreg);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);
			} else if (m_class_get_cast_class (klass) == mono_defaults.object_class) {
				int parent_reg, class_kind_reg;
				MonoBasicBlock *pointer_check_bb;

				NEW_BBLOCK (cfg, pointer_check_bb);

				parent_reg = alloc_preg (cfg);
				class_kind_reg = alloc_preg (cfg);
				MONO_EMIT_NEW_LOAD_MEMBASE (cfg, parent_reg, eclass_reg, GINTPTR_TO_TMREG (m_class_offsetof_parent ()));
				MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADU1_MEMBASE, class_kind_reg, eclass_reg, GINTPTR_TO_TMREG (m_class_offsetof_class_kind ()));

				// Check if the parent class of the element is not System.ValueType
				mini_emit_class_check_branch (cfg, parent_reg, m_class_get_parent (mono_defaults.enum_class), OP_PBNE_UN, pointer_check_bb);
				mini_emit_class_check_branch (cfg, eclass_reg, mono_defaults.enum_class, OP_PBEQ, is_null_bb);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, false_bb);

				MONO_START_BB (cfg, pointer_check_bb);
				// Check if the parent class of the element is non-null, else manually check the type
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, parent_reg, 0);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, is_null_bb);
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, class_kind_reg, MONO_CLASS_POINTER);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, false_bb);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, is_null_bb);
			} else if (m_class_get_cast_class (klass) == m_class_get_parent (mono_defaults.enum_class)) {
				mini_emit_class_check_branch (cfg, eclass_reg, m_class_get_parent (mono_defaults.enum_class), OP_PBEQ, is_null_bb);
				mini_emit_class_check_branch (cfg, eclass_reg, mono_defaults.enum_class, OP_PBEQ, is_null_bb);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, false_bb);
			} else if (m_class_get_cast_class (klass) == mono_defaults.enum_class) {
				mini_emit_class_check_branch (cfg, eclass_reg, mono_defaults.enum_class, OP_PBEQ, is_null_bb);
				MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, false_bb);
			} else if (mono_class_is_interface (m_class_get_cast_class (klass))) {
				mini_emit_iface_class_cast (cfg, eclass_reg, m_class_get_cast_class (klass), false_bb, is_null_bb);
			} else {
				/* the is_null_bb target simply copies the input register to the output */
				mini_emit_isninst_cast (cfg, eclass_reg, m_class_get_cast_class (klass), false_bb, is_null_bb);
			}
		} else if (mono_class_is_nullable (klass)) {
			g_assert (!context_used);
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
			/* the is_null_bb target simply copies the input register to the output */
			mini_emit_isninst_cast (cfg, klass_reg, m_class_get_cast_class (klass), false_bb, is_null_bb);
		} else if (mono_class_is_sealed (klass)) {
#ifdef HOST_BROWSER
			MonoVTable *svt = cfg->compile_aot ? NULL : wj_sealed_vtable (cfg, klass);
#else
			MonoVTable *svt = NULL;
#endif
			g_assert (!context_used);
			if (cfg->compile_aot) {
				MonoInst *vtable_ins;
				EMIT_NEW_AOTCONST (cfg, vtable_ins, MONO_PATCH_INFO_VTABLE, klass);
				MONO_EMIT_NEW_BIALU (cfg, OP_COMPARE, -1, vtable_reg, vtable_ins->dreg);
			} else if (svt) {
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, vtable_reg, (gsize) WJ_NAMED (cfg, svt, WJ_SYM_VTABLE, svt));   /* B2 bit 2 */
			} else {
				MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
				MONO_EMIT_NEW_BIALU_IMM (cfg, OP_COMPARE_IMM, -1, klass_reg, (gsize) WJ_NAMED (cfg, klass, WJ_SYM_CLASS, klass));
			}
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBNE_UN, false_bb);
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, is_null_bb);
		}
#ifdef HOST_BROWSER
		else if (wj_display_ok (cfg, klass, klass_inst)) {
			wj_emit_display_compare (cfg, vtable_reg, klass);   /* B2 bit 1; the is_null_bb target copies the input */
			MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_PBEQ, is_null_bb);
		}
#endif
		else {
			MONO_EMIT_NEW_LOAD_MEMBASE (cfg, klass_reg, vtable_reg, MONO_STRUCT_OFFSET (MonoVTable, klass));
			/* the is_null_bb target simply copies the input register to the output */
			mini_emit_isninst_cast_inst (cfg, klass_reg, klass, klass_inst, false_bb, is_null_bb);
		}
	}

	MONO_START_BB (cfg, false_bb);

	MONO_EMIT_NEW_PCONST (cfg, res_reg, NULL);
	MONO_EMIT_NEW_BRANCH_BLOCK (cfg, OP_BR, end_bb);

	MONO_START_BB (cfg, is_null_bb);

	MONO_START_BB (cfg, end_bb);

	return ins;
}

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_CAST_DIAG (mini-wasm.c): mark every InvalidCastException check the castclass decomposed into with a
 * tagged OP_DUMMY_USE of the object, placed ahead of the check's compare so that only the compare (no dreg) lies
 * between the mark and the OP_COND_EXC. The wasm emitter reads the mark from the OP_COND_EXC and raises with the
 * object and KLASS. The mark is a real use: the passes that run after this one keep the object's vreg live to it. */
extern int mono_wasm_jit_cast_diag;
extern const char mono_wasm_jit_cast_note_tag [];

static void
wj_cast_note_checks (MonoCompile *cfg, MonoBasicBlock *first_bb, MonoBasicBlock *last_bb, int obj_reg, MonoClass *klass)
{
	MonoBasicBlock *b;
	MonoInst *c, *note, *at;

	for (b = first_bb; b; b = b->next_bb) {
		for (c = b->code; c; c = c->next) {
			if (!MONO_IS_COND_EXC (c) || !c->inst_p1 || strcmp ((const char *) c->inst_p1, "InvalidCastException"))
				continue;
			at = c;
			if (c->prev && (c->prev->opcode == OP_COMPARE || c->prev->opcode == OP_COMPARE_IMM ||
			                c->prev->opcode == OP_ICOMPARE || c->prev->opcode == OP_ICOMPARE_IMM))
				at = c->prev;
			MONO_INST_NEW (cfg, note, OP_DUMMY_USE);
			note->sreg1 = obj_reg;
			note->klass = klass;
			note->inst_p1 = (gpointer) mono_wasm_jit_cast_note_tag;
			mono_bblock_insert_before_ins (b, at, note);
		}
		if (b == last_bb)
			break;
	}
}

/* MONO_WASM_JIT_CAST_UNFINISHED (mini-wasm.c): is KLASS -- or the element class an array of it is checked against, or
 * its generic definition -- a TypeBuilder's class that CreateType has not completed? Its parent, and so the depth the
 * inline check would bake, is not final until then; wastypebuilder is set under the loader lock after both are. */
extern int mono_wasm_jit_cast_unfinished;
void mono_wasm_jit_note_cast_unfinished (MonoMethod *method, int tier, MonoClass *klass, gboolean isinst, gboolean checked_at_run_time);

static gboolean
wj_cast_target_unfinished (MonoClass *klass)
{
	while (klass && m_class_get_rank (klass))
		klass = m_class_get_element_class (klass);
	if (klass && mono_class_is_ginst (klass))
		klass = mono_class_get_generic_class (klass)->container_class;
	return klass && image_is_dynamic (m_class_get_image (klass)) && !m_class_was_typebuilder (klass);
}

/* MONO_WASM_JIT_CAST_CENSUS (mini-wasm.c). A site is one castclass / isinst of one compile (tier 1 and 2, inlinees'
 * included); records are never freed, the counter word is baked into the emitted code. */
extern int mono_wasm_jit_cast_census;
enum { WJ_CC_OPEN, WJ_CC_STATIC, WJ_CC_DOMINATED, WJ_CC_RELOAD, WJ_CC_FINAL, WJ_CC_MULTI, WJ_CC_SINK, WJ_CC_SUNK };
enum { WJ_CO_OTHER, WJ_CO_ARG, WJ_CO_CALL, WJ_CO_LOAD, WJ_CO_CAST, WJ_CO_MULTIDEF };
typedef struct WjCastSite {
	struct WjCastSite *next;
	char *cls, *meth, *target;
	gint32 il;                 /* IL offset in the compiled method, -1 inside an inlinee */
	guint8 tier, isinst, why, origin, erased, iface, sealed_, array;
	guint8 md, md_n, md_p, md_c;   /* a multidef source (wj_md_vreg): its class + 1 (0: not multidef), and its own
	                                * definitions: all, those that prove the target, those in cold blocks */
	guint8 sink_why, sink_cat;     /* a SINK check bit 32 left: wj_md_sink's reason + 1, and the blocking instruction's kind */
	guint16 sink_op;               /* ... and its opcode */
	gint16 md_fail;                /* an open multidef: its first failing definition's opcode, -2 the incoming argument, -1 none */
	guint16 depth;
	volatile gint32 count;
} WjCastSite;
static WjCastSite *volatile wj_cc_sites;
static __thread MonoCompile *wj_cc_cfg;
static __thread MonoMethod *wj_cc_method;
static __thread GHashTable *wj_cc_erased;   /* MonoInst * pushed by an ldfld / ldsfld -> its MonoClassField, this compile */
static __thread GHashTable *wj_cc_site;     /* OP_CASTCLASS / OP_ISINST -> WjCastSite, this compile */
static __thread GHashTable *wj_cc_why;      /* OP_CASTCLASS / OP_ISINST -> its category + 1, this compile (census or L0) */
static __thread GHashTable *wj_cc_elem;     /* bit 64: an ldelem's load of a reference -> its array's vreg + 1, this compile */
static __thread GHashTable *wj_cc_as;       /* bit 64: an Unsafe.As<T> move -> T, this compile */
/* bit 64's liveness (`[wasm-jit cast-elim] ... elem_as`): element loads and Unsafe.As moves recorded, and the times
 * wj_md_def_class gave a class from each (a lookup, not a removed check: the static / multi / sunk counts are those) */
gint32 mono_wasm_jit_cast_elem_noted, mono_wasm_jit_cast_as_noted, mono_wasm_jit_cast_elem_used, mono_wasm_jit_cast_as_used;
extern int mono_wasm_jit_cast_elim;
extern gint32 mono_wasm_jit_cast_elim_bad;

/* IKVM's erasure marker is a modopt (`object modopt(__<Unloadable>...)`); Java volatile is a modreq. Reads the
 * modifier list only: resolving the modifier's type in a compile section could load classes. */
static gboolean
wj_cc_type_erased (MonoType *t)
{
	MonoCustomModContainer *c;
	int i;
	if (!t || !t->has_cmods || ((MonoTypeWithModifiers *) t)->is_aggregate)
		return FALSE;
	c = mono_type_get_cmods (t);
	for (i = 0; c && i < c->count; ++i)
		if (!c->modifiers [i].required)
			return TRUE;
	return FALSE;
}

static void
wj_cc_reset (MonoCompile *cfg)
{
	/* the key alone cannot tell two compiles apart -- a compile restarted at once (the gshared-failure restart, the
	 * downgrade retries in mono_wasm_force_compile) gets a fresh cfg very likely at the freed one's address, for the same
	 * method, and would read the old compile's instruction-keyed entries; mono_wasm_jit_cast_elim_begin clears per compile */
	if (wj_cc_cfg == cfg && wj_cc_method == cfg->method)
		return;
	wj_cc_cfg = cfg;
	wj_cc_method = cfg->method;
	if (wj_cc_erased) g_hash_table_remove_all (wj_cc_erased); else wj_cc_erased = g_hash_table_new (NULL, NULL);
	if (wj_cc_site) g_hash_table_remove_all (wj_cc_site); else wj_cc_site = g_hash_table_new (NULL, NULL);
	if (wj_cc_why) g_hash_table_remove_all (wj_cc_why); else wj_cc_why = g_hash_table_new (NULL, NULL);
	if (wj_cc_elem) g_hash_table_remove_all (wj_cc_elem); else wj_cc_elem = g_hash_table_new (NULL, NULL);
	if (wj_cc_as) g_hash_table_remove_all (wj_cc_as); else wj_cc_as = g_hash_table_new (NULL, NULL);
}

/* mini.c, the start of every wasm compile: forget the previous compile's tables (review 2026-12-06: entries keyed by
 * MonoInst * outlived a compile whose cfg the next one reused, and could hand a new instruction an old class) */
void mono_wasm_jit_cast_elim_begin (MonoCompile *cfg);
void
mono_wasm_jit_cast_elim_begin (MonoCompile *cfg)
{
	wj_cc_cfg = NULL;
	wj_cc_method = NULL;
	wj_cc_reset (cfg);
}

/* method-to-ir.c, field_access_end: VAL is what an ldfld / ldsfld of a field of type FTYPE pushed. MonoInst.klass is
 * not initialised for every instruction (MONO_INST_NEW does not clear it), so the census takes a source's static class
 * only from here, a call's signature, a cast's own class, or the method signature. */
void mono_wasm_jit_cast_census_note_field (MonoCompile *cfg, MonoInst *val, MonoClassField *field);
void
mono_wasm_jit_cast_census_note_field (MonoCompile *cfg, MonoInst *val, MonoClassField *field)
{
	if (!val || !field || !field->type)
		return;
	wj_cc_reset (cfg);
	g_hash_table_insert (wj_cc_erased, val, field);
}

/* method-to-ir.c, an ldelem of a reference: LOAD is the element's load, ARR the array on the IL stack. CAST_ELIM bit 64
 * gives the element its array's element class: every store into an array is checked (stelem.ref, Java's aastore), and a
 * value whose static class is T[] holds a T[] or an S[] with S below T, so its element is null or a T. */
void mono_wasm_jit_cast_census_note_elem (MonoCompile *cfg, MonoInst *load, MonoInst *arr);
void
mono_wasm_jit_cast_census_note_elem (MonoCompile *cfg, MonoInst *load, MonoInst *arr)
{
	if (!load || !arr || arr->dreg < 0)
		return;
	wj_cc_reset (cfg);
	g_hash_table_insert (wj_cc_elem, load, GINT_TO_POINTER (arr->dreg + 1));
	mono_atomic_inc_i32 (&mono_wasm_jit_cast_elem_noted);
}

/* intrinsics.c, Unsafe.As<T>(object): MOV is the move mono emits for it (typed T: mono's own intrinsic sets its klass).
 * The API's contract is that the result is a T: Unsafe.As<T>(o) is defined only where (T)o would have succeeded, so o is
 * null or a T, and CAST_ELIM bit 64 takes T as the move's class where the walk would otherwise pass through it to the
 * source's static class. Any compiler may lean on it; IKVM does for IKVM_LAZY_VERIFY_STORES's read of an erased field
 * (`object` in the field's signature), every store into which it proved or checked against T (IKVM's compiler.cs
 * EmitRetypedFieldCast). wj_cc_proves trusts parent chains only, so an interface or array T proves nothing here. */
void mono_wasm_jit_cast_census_note_as (MonoCompile *cfg, MonoInst *mov, MonoClass *k);
void
mono_wasm_jit_cast_census_note_as (MonoCompile *cfg, MonoInst *mov, MonoClass *k)
{
	if (!mov || !k)
		return;
	wj_cc_reset (cfg);
	g_hash_table_insert (wj_cc_as, mov, k);
	mono_atomic_inc_i32 (&mono_wasm_jit_cast_as_noted);
}

static MonoClass *
wj_cc_as_class (MonoInst *ins)
{
	return ((mono_wasm_jit_cast_elim & 64) && wj_cc_as && ins) ? (MonoClass *) g_hash_table_lookup (wj_cc_as, ins) : NULL;
}

typedef struct { MonoInst *ins; MonoBasicBlock *bb; int pos; int root; } WjCcCast;

/* Does a value known to be HAVE pass a cast to TARGET? Parent chains only (supertypes of loaded classes, no loading
 * in a compile section); interface and array targets count on identity alone, so those categories are lower bounds. */
static gboolean
wj_cc_proves (MonoClass *target, MonoClass *have)
{
	if (!target || !have)
		return FALSE;
	if (target == have)
		return TRUE;
	if (mono_class_is_interface (target) || m_class_get_rank (target) || mono_class_is_interface (have) || m_class_get_rank (have))
		return FALSE;
	return mono_class_has_parent (have, target);
}

static int
wj_cc_root (int v, guint8 *ndef, MonoInst **def, int nv)
{
	int k;
	for (k = 0; k < 16 && v >= 0 && v < nv && ndef [v] == 1 && def [v] && def [v]->opcode == OP_MOVE && def [v]->sreg1 >= 0 &&
	            !wj_cc_as_class (def [v]); ++k)   /* bit 64: an Unsafe.As move is a definition with a class of its own */
		v = def [v]->sreg1;
	return v;
}

static int
wj_cc_arg_index (MonoCompile *cfg, int v)
{
	int i, n = mono_method_signature_internal (cfg->method)->param_count + (mono_method_signature_internal (cfg->method)->hasthis ? 1 : 0);
	for (i = 0; cfg->args && i < n; ++i)
		if (cfg->args [i] && cfg->args [i]->dreg == v)
			return i;
	return -1;
}

static MonoType *
wj_cc_arg_type (MonoCompile *cfg, int i)
{
	MonoMethodSignature *sig = mono_method_signature_internal (cfg->method);
	if (sig->hasthis) {
		if (i == 0)
			return m_class_get_byval_arg (cfg->method->klass);
		i--;
	}
	return (i >= 0 && i < sig->param_count) ? sig->params [i] : NULL;
}

/* A cast whose source has several definitions -- typically a guarded inline's merge of its inlined arm and its fallback
 * call, or a Java local that IKVM's generation-2 code casts at every use -- classified over every definition that reaches
 * it (MONO_WASM_JIT_CAST_ELIM bits 8 / 16 and the census's md field):
 *   WJ_MD_ALL   every definition proves the target: its static class (a cast's, a call's return, a field's, as for
 *               STATIC), a null constant, or a value whose definitions all prove it in turn;
 *   WJ_MD_SINK  only definitions in cold blocks (bb->wasm_cold: a guarded inline's fallback) fail to;
 *   WJ_MD_OPEN  otherwise, and whenever a value on the way is written where the lists cannot see it (address-taken,
 *               volatile, an exception variable) or the walk runs out of budget.
 * Definitions are the instructions whose spec has a destination and that are not stores (liveness.c's rule; a store's
 * dreg is its base address), plus an argument's incoming value. A walk that comes back to a value it is still proving
 * counts it as proving -- the greatest fixpoint, sound because every value entering the cycle from outside was proved.
 * A lower bound: an allocation's class is not seen. */
enum { WJ_MD_OPEN, WJ_MD_SINK, WJ_MD_ALL };
typedef struct {
	MonoCompile *cfg;
	int nv;
	int *off;                  /* the definitions of vreg v: dins / dbb [off [v]] .. [off [v + 1]] */
	MonoInst **dins;
	MonoBasicBlock **dbb;
	guint8 *mark;              /* 1 on the walk's stack, 2 excluded (written where the lists cannot see it) */
	int budget;                /* vregs a walk may still visit */
	/* bit 128's dominated moves (wj_md_move_checked): the compile's casts with their roots, the dominator sets, and the
	 * single-definition tables wj_cc_root walks; NULL until the classification has them */
	GArray *casts;
	guint64 *dom;
	int words;
	guint8 *ndef;
	MonoInst **def;
	int *cast_head, *cast_next;   /* castclass sites by root: head [root] -> first index in casts, next [i] the following */
	gint64 reach_work;            /* instructions wj_md_reaches may still visit in this compile */
} WjCcMd;

static gboolean
wj_md_defines (MonoInst *ins, int nv)
{
	/* an opcode outside the spec table counts as a definition: an extra one only makes the walk more conservative */
	if (ins->dreg < 0 || ins->dreg >= nv || ins->opcode == OP_NOP || MONO_IS_STORE_MEMBASE (ins))
		return FALSE;
	return ins->opcode < OP_LOAD || ins->opcode >= OP_LAST || ins_get_spec (ins->opcode) [MONO_INST_DEST] != ' ';
}

static void
wj_md_init (WjCcMd *m, MonoCompile *cfg, int nv)
{
	MonoBasicBlock *bb;
	MonoInst *ins;
	int v, *fill;
	memset (m, 0, sizeof (*m));
	m->cfg = cfg;
	m->nv = nv;
	m->off = g_new0 (int, nv + 1);
	m->mark = g_new0 (guint8, nv);
	for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
		MONO_BB_FOR_EACH_INS (bb, ins)
			if (wj_md_defines (ins, nv))
				m->off [ins->dreg + 1]++;
	for (v = 0; v < nv; ++v)
		m->off [v + 1] += m->off [v];
	m->dins = g_new (MonoInst *, m->off [nv] + 1);
	m->dbb = g_new (MonoBasicBlock *, m->off [nv] + 1);
	fill = g_new (int, nv);
	memcpy (fill, m->off, nv * sizeof (int));
	for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
		MONO_BB_FOR_EACH_INS (bb, ins)
			if (wj_md_defines (ins, nv)) {
				int i = fill [ins->dreg]++;
				m->dins [i] = ins;
				m->dbb [i] = bb;
			}
	g_free (fill);
	for (v = 0; v < nv; ++v) {
		MonoInst *var = get_vreg_to_inst (cfg, v);
		if (var && var != (MonoInst *) -1 && (var->flags & (MONO_INST_INDIRECT | MONO_INST_VOLATILE)))
			m->mark [v] |= 2;
	}
	if (cfg->exvars) {   /* the runtime writes an exception variable at handler entry, with no instruction */
		GHashTableIter it;
		gpointer key, val;
		g_hash_table_iter_init (&it, cfg->exvars);
		while (g_hash_table_iter_next (&it, &key, &val)) {
			MonoInst *ev = (MonoInst *) val;
			if (ev && ev->dreg >= 0 && ev->dreg < nv)
				m->mark [ev->dreg] |= 2;
		}
	}
}

static void
wj_md_free (WjCcMd *m)
{
	g_free (m->off); g_free (m->dins); g_free (m->dbb); g_free (m->mark);
	g_free (m->cast_head); g_free (m->cast_next);
	memset (m, 0, sizeof (*m));
}

static int
wj_md_proves (MonoClass *klass, MonoClass *src)
{
	return (src && src != mono_defaults.object_class && wj_cc_proves (klass, src)) ? WJ_MD_ALL : WJ_MD_OPEN;
}

static int wj_md_vreg (WjCcMd *m, MonoClass *klass, int v, int depth, int *nd, int *np, int *nc);
static MonoClass *wj_md_vclass (WjCcMd *m, int v, int depth);
static gboolean wj_md_move_checked (WjCcMd *m, MonoClass *klass, MonoInst *k, MonoBasicBlock *kb);

/* bit 64: the static class one definition K gives its value -- a cast's, a call's return, a recorded field's, an
 * Unsafe.As's, or (an ldelem's element) the element class of its array's static class; a move gives its source's. NULL
 * when none is known. */
static MonoClass *
wj_md_def_class (WjCcMd *m, MonoInst *k, int depth)
{
	MonoClass *c;
	gpointer arr;
	if ((c = wj_cc_as_class (k))) {
		mono_atomic_inc_i32 (&mono_wasm_jit_cast_as_used);
		return c;
	}
	if (k->opcode == OP_MOVE)
		return wj_md_vclass (m, k->sreg1, depth + 1);
	if (k->opcode == OP_CASTCLASS || k->opcode == OP_ISINST)
		return k->klass;
	if (MONO_IS_CALL (k)) {
		MonoMethodSignature *cs = ((MonoCallInst *) k)->signature;
		return (cs && cs->ret && MONO_TYPE_IS_REFERENCE (cs->ret)) ? mono_class_from_mono_type_internal (cs->ret) : NULL;
	}
	{
		MonoClassField *fl = (MonoClassField *) g_hash_table_lookup (wj_cc_erased, k);
		if (fl)
			return MONO_TYPE_IS_REFERENCE (fl->type) ? mono_class_from_mono_type_internal (fl->type) : NULL;
	}
	if ((mono_wasm_jit_cast_elim & 64) && wj_cc_elem && (arr = g_hash_table_lookup (wj_cc_elem, k))) {
		MonoClass *ac = wj_md_vclass (m, GPOINTER_TO_INT (arr) - 1, depth + 1), *ec;
		if (!ac || m_class_get_rank (ac) != 1)
			return NULL;
		ec = m_class_get_element_class (ac);
		if (!ec || m_class_is_valuetype (ec))
			return NULL;
		mono_atomic_inc_i32 (&mono_wasm_jit_cast_elem_used);
		return ec;
	}
	return NULL;
}

/* bit 64: the static class of V when every definition reaching it (an argument's incoming value included) gives the
 * same one; NULL otherwise, for a value written where the lists cannot see it, on the walk's own stack, or past the
 * budget. */
static MonoClass *
wj_md_vclass (WjCcMd *m, int v, int depth)
{
	MonoClass *res = NULL;
	int i, argi;
	gboolean fail = FALSE;
	if (v < 0 || v >= m->nv || depth > 16 || --m->budget < 0 || (m->mark [v] & 3))
		return NULL;
	m->mark [v] |= 1;
	argi = wj_cc_arg_index (m->cfg, v);
	if (argi >= 0) {
		MonoType *at = wj_cc_arg_type (m->cfg, argi);
		if (at && MONO_TYPE_IS_REFERENCE (at))
			res = mono_class_from_mono_type_internal (at);
		else
			fail = TRUE;
	}
	for (i = m->off [v]; !fail && i < m->off [v + 1]; ++i) {
		MonoClass *c = wj_md_def_class (m, m->dins [i], depth);
		if (!c || (res && c != res))
			fail = TRUE;
		res = c;
	}
	m->mark [v] &= ~1;
	return fail ? NULL : res;
}

/* one definition K (in block KB, NULL if unknown): what it proves about KLASS */
static int
wj_md_def (WjCcMd *m, MonoClass *klass, MonoInst *k, MonoBasicBlock *kb, int depth)
{
	MonoClass *ac;
	if ((ac = wj_cc_as_class (k))) {
		mono_atomic_inc_i32 (&mono_wasm_jit_cast_as_used);
		return wj_md_proves (klass, ac);
	}
	if (k->opcode == OP_MOVE) {
		int r = wj_md_vreg (m, klass, k->sreg1, depth + 1, NULL, NULL, NULL);
		if (r != WJ_MD_ALL && kb && m->budget > 0 && (mono_wasm_jit_cast_elim & 128) && wj_md_move_checked (m, klass, k, kb))
			return WJ_MD_ALL;
		return r;
	}
	if (k->opcode == OP_PCONST && !k->inst_p0)
		return WJ_MD_ALL;   /* null passes either check */
	if (k->opcode == OP_CASTCLASS || k->opcode == OP_ISINST)
		return wj_md_proves (klass, k->klass);
	if (MONO_IS_CALL (k)) {
		MonoMethodSignature *cs = ((MonoCallInst *) k)->signature;
		return (cs && cs->ret && MONO_TYPE_IS_REFERENCE (cs->ret)) ? wj_md_proves (klass, mono_class_from_mono_type_internal (cs->ret)) : WJ_MD_OPEN;
	}
	{
		MonoClassField *fl = (MonoClassField *) g_hash_table_lookup (wj_cc_erased, k);
		if (fl || !(mono_wasm_jit_cast_elim & 64))
			return (fl && MONO_TYPE_IS_REFERENCE (fl->type)) ? wj_md_proves (klass, mono_class_from_mono_type_internal (fl->type)) : WJ_MD_OPEN;
	}
	return wj_md_proves (klass, wj_md_def_class (m, k, depth));   /* bit 64: an array element */
}

/* every definition of V; ND / NP / NC (the census's, top level only) count them, those proving, those in cold blocks */
static int
wj_md_vreg (WjCcMd *m, MonoClass *klass, int v, int depth, int *nd, int *np, int *nc)
{
	int i, n = 0, argi, res = WJ_MD_ALL;
	if (!klass || v < 0 || v >= m->nv || depth > 16 || --m->budget < 0 || (m->mark [v] & 2))
		return WJ_MD_OPEN;
	if (m->mark [v] & 1)
		return WJ_MD_ALL;
	m->mark [v] |= 1;
	argi = wj_cc_arg_index (m->cfg, v);
	if (argi >= 0) {
		MonoType *at = wj_cc_arg_type (m->cfg, argi);
		int c = (at && MONO_TYPE_IS_REFERENCE (at)) ? wj_md_proves (klass, mono_class_from_mono_type_internal (at)) : WJ_MD_OPEN;
		n++;
		if (nd) { (*nd)++; if (c == WJ_MD_ALL) (*np)++; }
		if (c != WJ_MD_ALL)
			res = WJ_MD_OPEN;
	}
	for (i = m->off [v]; i < m->off [v + 1]; ++i) {
		int c = wj_md_def (m, klass, m->dins [i], m->dbb [i], depth);
		gboolean cold = m->dbb [i]->wasm_cold;
		n++;
		if (nd) {
			if (*nd < 255) (*nd)++;
			if (c == WJ_MD_ALL && *np < 255) (*np)++;
			if (cold && *nc < 255) (*nc)++;
		}
		if (c == WJ_MD_ALL)
			continue;
		if (cold || c == WJ_MD_SINK) {
			if (res == WJ_MD_ALL)
				res = WJ_MD_SINK;
			continue;
		}
		res = WJ_MD_OPEN;
		if (!nd)
			break;   /* below the top level nothing counts the rest: OPEN is final (a local with thousands of definitions) */
	}
	m->mark [v] &= ~1;
	return n ? res : WJ_MD_OPEN;
}

/* An instruction that neither has a side effect nor can throw, and emits nothing that records state (the emitter drops
 * IL_SEQ_POINT, DUMMY_USE and NOT_NULL): what may sit between a sunk check's old and new place */
static gboolean
wj_md_pure (MonoInst *k)
{
	switch (k->opcode) {
	case OP_MOVE: case OP_ICONST: case OP_I8CONST: case OP_NOP: case OP_IL_SEQ_POINT: case OP_DUMMY_USE: case OP_NOT_NULL:
		return TRUE;
	default:
		return FALSE;
	}
}

/* Why wj_md_sink left a SINK check where it was, by reason (the cast-elim stats line; the census's sinkno field): 0 not a
 * plain castclass, 1 generic / cache / unfinished class, 2 an impure instruction on the way from a failing definition to
 * the check, 3 the definition's value no longer held when the check reads its source, 4 (unused), 5 a failing definition
 * outside a cold block, 6 (unused), 7 the way crosses an EH region, 8 the way forks or runs past 8 blocks, 9 (unused),
 * 10 none, or over 8 failing definitions. With MONO_WASM_JIT_STATS the first refusals are named. */
gint32 mono_wasm_jit_cast_sink_refused [11];
extern int mono_wasm_jit_stats;

/* what kind of instruction blocked a sink: 1 call, 2 store, 3 load, 4 branch, 5 a cast, 6 other */
static int
wj_md_kind (MonoInst *k)
{
	if (!k) return 0;
	if (MONO_IS_CALL (k)) return 1;
	if (MONO_IS_STORE_MEMBASE (k)) return 2;
	if (MONO_IS_LOAD_MEMBASE (k)) return 3;
	if (MONO_IS_BRANCH_OP (k)) return 4;
	if (k->opcode == OP_CASTCLASS || k->opcode == OP_ISINST) return 5;
	return 6;
}

static __thread int wj_md_last_why, wj_md_last_cat, wj_md_last_op;   /* this compile's, read right after wj_md_sink */

static gboolean
wj_md_sink_refuse (WjCcMd *m, WjCcCast *c, int why, MonoInst *at, MonoBasicBlock *bb)
{
	static gint32 named;
	wj_md_last_why = why + 1; wj_md_last_cat = wj_md_kind (at); wj_md_last_op = at ? at->opcode : 0;
	mono_atomic_inc_i32 (&mono_wasm_jit_cast_sink_refused [why]);
	if (mono_wasm_jit_stats && mono_atomic_inc_i32 (&named) <= 24)
		printf ("[wasm-jit cast-sink] refused %d in %s:%s (cast to %s, bb %d): kind %d opcode %d out_count=%d\n", why,
			m_class_get_name (m->cfg->method->klass), m->cfg->method->name, c->ins->klass ? m_class_get_name (c->ins->klass) : "?",
			c->bb->block_num, wj_md_kind (at), at ? at->opcode : -1, bb ? bb->out_count : -1);
	return FALSE;
}

/* The way from definition D (in B) to cast C: block after block, each its predecessor's only successor (at most 8), in
 * C's EH region, every instruction pure, and the value D wrote still in some vreg (moves copy it, any other write to that
 * vreg drops it) when C reads its source. 0, or the refusal reason with *AT the blocking instruction. */
static int
wj_md_sink_path (WjCcMd *m, WjCcCast *c, MonoInst *d, MonoBasicBlock *b, MonoInst **at)
{
	int held [16], nh = 1, hops = 0, i;
	MonoBasicBlock *bb = b;
	MonoInst *k = d->next;
	held [0] = d->dreg;
	for (;;) {
		for (; k; k = k->next) {
			if (k == c->ins) {
				for (i = 0; i < nh; ++i)
					if (held [i] == k->sreg1)
						return 0;
				return 3;
			}
			if (!wj_md_pure (k) && k->opcode != OP_BR) {
				*at = k;
				return 2;
			}
			if (wj_md_defines (k, m->nv)) {
				gboolean copy = FALSE;
				for (i = 0; i < nh; ++i)
					if (k->opcode == OP_MOVE && held [i] == k->sreg1)
						copy = TRUE;
				for (i = 0; i < nh; ++i)
					if (held [i] == k->dreg)
						held [i] = held [--nh];
				if (copy) {
					if (nh == 16)
						return 3;
					held [nh++] = k->dreg;
				}
				if (!nh)
					return 3;
			}
		}
		if (bb->out_count != 1 || ++hops > 8)
			return 8;
		bb = bb->out_bb [0];
		if (bb->region != c->bb->region)
			return 7;
		k = bb->code;
	}
}

/* MONO_WASM_JIT_CAST_ELIM bit 32: sink castclass C (class KLASS, source V, classified SINK) into the cold blocks. Every
 * definition of V that does not prove KLASS must sit in a cold block B, and the way from it to C must pass
 * wj_md_sink_path: then nothing observable happens between that definition and C, so a check right after it throws
 * exactly where C would have on that way (Java's exception order), and C becomes a move. The cold blocks are a guarded
 * inline's, made at its call site, so the check keeps the call site's EH protection (the emitter gives such a block the
 * call site's IL offset). Inserts the checks and returns TRUE, or changes nothing and returns FALSE. Plain class checks
 * only (no generic context, no cast cache, not an unfinished TypeBuilder); the inserted checks carry C's IL offset and no
 * census counter. */
static gboolean
wj_md_sink (WjCcMd *m, WjCcCast *c, int v, MonoClass *klass)
{
	MonoCompile *cfg = m->cfg;
	MonoInst *fail [8];
	MonoBasicBlock *fbb [8];
	int i, nf = 0;
	if (c->ins->opcode != OP_CASTCLASS || !klass || v < 0 || v >= m->nv || (m->mark [v] & 2) || wj_cc_arg_index (cfg, v) >= 0)
		return wj_md_sink_refuse (m, c, 0, NULL, NULL);
	if (mini_class_check_context_used (cfg, klass) || mini_class_has_reference_variant_generic_argument (cfg, klass, 0) ||
	    wj_cast_target_unfinished (klass))
		return wj_md_sink_refuse (m, c, 1, NULL, NULL);
	for (i = m->off [v]; i < m->off [v + 1]; ++i) {
		MonoInst *d = m->dins [i], *at = NULL;
		MonoBasicBlock *b = m->dbb [i];
		int why;
		m->budget = 256;
		if (wj_md_def (m, klass, d, b, 0) == WJ_MD_ALL)
			continue;
		if (!b->wasm_cold || b == c->bb)
			return wj_md_sink_refuse (m, c, 5, d, b);
		if (nf == 8)
			return wj_md_sink_refuse (m, c, 10, NULL, NULL);
		if ((why = wj_md_sink_path (m, c, d, b, &at)))
			return wj_md_sink_refuse (m, c, why, at, b);
		fail [nf] = d;
		fbb [nf++] = b;
	}
	if (!nf)
		return wj_md_sink_refuse (m, c, 10, NULL, NULL);
	for (i = 0; i < nf; ++i) {
		MonoInst *chk;
		MONO_INST_NEW (cfg, chk, OP_CASTCLASS);
		chk->dreg = alloc_preg (cfg);
		chk->sreg1 = fail [i]->dreg;
		chk->klass = klass;
		chk->type = STACK_OBJ;
		chk->cil_code = c->ins->cil_code;
		mono_bblock_insert_after_ins (fbb [i], fail [i], chk);
		mono_wasm_jit_counters [WJC_CAST_SINK_CHECKS]++;
	}
	return TRUE;
}

/* CAST_ELIM bit 128: a move K (in KB) of a value that a dominating castclass already checked against a class proving KLASS.
 * The moved value's root (through single-definition moves) must be written once, or be an argument written nowhere, so
 * the value the castclass checked is the one moved. IKVM's generation 2 checks an erased parameter once at entry
 * (`ldarg; castclass T; pop`), copies the raw argument into an object-typed Java local, and casts that local at every use;
 * the local's other definition is its zero init (jbox2d's DynamicTree.balance). */
gint32 mono_wasm_jit_cast_movechk_proved;
static gboolean
wj_md_move_checked (WjCcMd *m, MonoClass *klass, MonoInst *k, MonoBasicBlock *kb)
{
	int u, i;
	MonoInst *x;
	if (!m->casts || !m->ndef || !m->def || k->sreg1 < 0 || k->sreg1 >= m->nv)
		return FALSE;
	u = wj_cc_root (k->sreg1, m->ndef, m->def, m->nv);
	if (u < 0 || u >= m->nv || (m->mark [u] & 2))
		return FALSE;
	if (!((m->ndef [u] == 1 && m->def [u]) || (m->ndef [u] == 0 && wj_cc_arg_index (m->cfg, u) >= 0)))
		return FALSE;
	for (i = m->cast_head ? m->cast_head [u] : -1; i >= 0; i = m->cast_next [i]) {
		WjCcCast *p = &g_array_index (m->casts, WjCcCast, i);
		gboolean dom;
		if (p->ins->opcode != OP_CASTCLASS || p->root != u || !p->ins->klass || !wj_cc_proves (klass, p->ins->klass))
			continue;
		if (p->bb == kb) {
			/* the block's order NOW, not p->pos: that was counted before wj_md_sink inserted checks into this block, and
			 * a cast after K could read as before it (review 2026-12-06) */
			dom = FALSE;
			MONO_BB_FOR_EACH_INS (kb, x) {
				if (x == p->ins) { dom = TRUE; break; }
				if (x == k) break;
			}
		} else {
			dom = m->dom && ((m->dom [(gsize) kb->block_num * m->words + p->bb->block_num / 64] >> (p->bb->block_num % 64)) & 1);
		}
		if (dom) {
			mono_atomic_inc_i32 (&mono_wasm_jit_cast_movechk_proved);
			return TRUE;
		}
	}
	return FALSE;
}

/* compile-time budget outs (the stats line's `reach budget out`): a walk that ran out answered "reaches" */
gint32 mono_wasm_jit_cast_reach_budget_out;

/* CAST_ELIM bit 128: does the value V hold at instruction R (in block RB) come from definition E (in block EB), or from
 * V's incoming argument value when E is NULL? A forward walk from just after E (from the entry block's start for the
 * argument) along successors that stops at every definition of V; TRUE when R is reached first, or when unsure (the
 * budget, a method with clauses: a handler entry has no explicit edge). */
static gboolean
wj_md_reaches (WjCcMd *m, int v, MonoInst *e, MonoBasicBlock *eb, MonoInst *r, MonoBasicBlock *rb)
{
	MonoCompile *cfg = m->cfg;
	MonoBasicBlock **work, *bb;
	guint8 *seen;
	int nb = cfg->num_bblocks, n = 0, steps = 0, i;
	gboolean res = FALSE;
	MonoInst *ins;
	if ((cfg->header && cfg->header->num_clauses) || nb <= 0 || nb > 4096 || !rb || (e && !eb))
		return TRUE;
	/* the rest of E's own block */
	bb = e ? eb : cfg->bb_entry;
	ins = e ? e->next : bb->code;
	for (; ins; ins = ins->next) {
		if (--m->reach_work < 0) {
			mono_atomic_inc_i32 (&mono_wasm_jit_cast_reach_budget_out);
			return TRUE;
		}
		if (ins == r)
			return TRUE;
		if (wj_md_defines (ins, m->nv) && ins->dreg == v)
			return FALSE;
	}
	work = g_new (MonoBasicBlock *, nb + 1);
	seen = g_new0 (guint8, nb);
	for (i = 0; i < bb->out_count; ++i)
		if (bb->out_bb [i]->block_num < nb && !seen [bb->out_bb [i]->block_num]) {
			seen [bb->out_bb [i]->block_num] = 1;
			work [n++] = bb->out_bb [i];
		}
	while (n > 0) {
		gboolean killed = FALSE;
		bb = work [--n];
		if (++steps > 4096) { res = TRUE; break; }
		MONO_BB_FOR_EACH_INS (bb, ins) {
			if (--m->reach_work < 0) { mono_atomic_inc_i32 (&mono_wasm_jit_cast_reach_budget_out); res = TRUE; break; }
			if (ins == r) { res = TRUE; break; }
			if (wj_md_defines (ins, m->nv) && ins->dreg == v) { killed = TRUE; break; }
		}
		if (res)
			break;
		if (killed)
			continue;
		for (i = 0; i < bb->out_count; ++i) {
			MonoBasicBlock *s2 = bb->out_bb [i];
			if (s2->block_num >= nb) { res = TRUE; break; }
			if (!seen [s2->block_num]) { seen [s2->block_num] = 1; work [n++] = s2; }
		}
		if (res)
			break;
	}
	g_free (work); g_free (seen);
	return res;
}

/* bit 128: a cast of V (read by R in RB) whose every definition that does not prove KLASS -- the incoming argument value
 * included -- cannot reach R: the definitions that do reach it all prove it. The multi-definition walk is
 * flow-insensitive; IKVM's generation 2 casts an erased parameter at entry and stores it back, then casts it again at
 * each use (jbox2d's DynamicTree.balance), so the argument's incoming value is a definition that never reaches a use.
 * *FAILOP gets the first failing definition's opcode (-2: the incoming argument) for the census. */
gint32 mono_wasm_jit_cast_reach_proved;
static gboolean
wj_md_reach_proves (WjCcMd *m, MonoClass *klass, int v, MonoInst *r, MonoBasicBlock *rb, gint16 *failop)
{
	int i, argi;
	gboolean all = TRUE;
	if (!klass || v < 0 || v >= m->nv || (m->mark [v] & 2))
		return FALSE;
	if (m->off [v + 1] - m->off [v] > 64)
		return FALSE;   /* per cast and per definition: bounded (LayerDefinitions.createRoots, findings e75) */
	argi = wj_cc_arg_index (m->cfg, v);
	if (argi >= 0) {
		MonoType *at = wj_cc_arg_type (m->cfg, argi);
		if (!(at && MONO_TYPE_IS_REFERENCE (at) && wj_md_proves (klass, mono_class_from_mono_type_internal (at)) == WJ_MD_ALL)) {
			if (failop && *failop == -1) *failop = -2;
			if (!(mono_wasm_jit_cast_elim & 128) || wj_md_reaches (m, v, NULL, NULL, r, rb))
				all = FALSE;
		}
	}
	for (i = m->off [v]; i < m->off [v + 1]; ++i) {
		m->budget = 256;
		if (wj_md_def (m, klass, m->dins [i], m->dbb [i], 0) == WJ_MD_ALL)
			continue;
		if (failop && *failop == -1) *failop = (gint16) m->dins [i]->opcode;
		if (!(mono_wasm_jit_cast_elim & 128) || wj_md_reaches (m, v, m->dins [i], m->dbb [i], r, rb))
			all = FALSE;
	}
	return all && (mono_wasm_jit_cast_elim & 128);
}

/* Classify every castclass / isinst of the compile into wj_cc_why; with CENSUS, also a site record (and its counter
 * address) per cast. */
static void
wj_cast_census_classify (MonoCompile *cfg, gboolean census)
{
	int nv = cfg->next_vreg, nb = cfg->num_bblocks, i, j, words, changed, iter;
	guint8 *ndef;
	MonoInst **def;
	GArray *casts;
	guint64 *dom = NULL, *tmp = NULL;
	MonoBasicBlock *bb;
	MonoInst *ins;
	MonoClass *object_class = mono_defaults.object_class;
	const char *mcls = m_class_get_name (cfg->method->klass), *mns = m_class_get_name_space (cfg->method->klass);
	WjCcMd md;
	gboolean want_md = census || (mono_wasm_jit_cast_elim & (8 | 16 | 32 | 64));

	memset (&md, 0, sizeof (md));
	wj_cc_reset (cfg);
	casts = g_array_new (FALSE, FALSE, sizeof (WjCcCast));
	ndef = g_new0 (guint8, nv);
	def = g_new0 (MonoInst *, nv);
	for (bb = cfg->bb_entry; bb; bb = bb->next_bb) {
		int pos = 0;
		MONO_BB_FOR_EACH_INS (bb, ins) {
			if (ins->opcode == OP_CASTCLASS || ins->opcode == OP_ISINST) {
				WjCcCast c = { ins, bb, pos, -1 };
				g_array_append_val (casts, c);
			}
			if (ins->dreg >= 0 && ins->dreg < nv && ins->opcode != OP_NOP) {
				if (ndef [ins->dreg] < 255) ndef [ins->dreg]++;
				def [ins->dreg] = ins;
			}
			pos++;
		}
	}
	if (!casts->len)
		goto out;
	{
		/* An argument of the compiled method also holds its incoming value, which no instruction defines: one starg must
		 * not make it single-definition, or wj_cc_root follows the store and a cast of the INCOMING value is proved by
		 * the stored one's class (STATIC / DOMINATED dropped a check that could fail). */
		MonoMethodSignature *msig = mono_method_signature_internal (cfg->method);
		int na = msig->param_count + (msig->hasthis ? 1 : 0);
		for (i = 0; cfg->args && i < na; ++i) {
			int a = cfg->args [i] ? cfg->args [i]->dreg : -1;
			if (a >= 0 && a < nv && ndef [a] > 0 && ndef [a] < 255)
				ndef [a]++;
		}
	}
	if (want_md)
		wj_md_init (&md, cfg, nv);
	/* dominators over block_num (< num_bblocks before mono_bb_ordering), iterated to a fixed point; capped */
	words = (nb + 63) / 64;
	if (nb > 0 && nb <= 4096) {
		dom = g_new (guint64, (gsize) nb * words);
		tmp = g_new (guint64, words);
		for (bb = cfg->bb_entry; bb; bb = bb->next_bb) {
			guint64 *d = dom + (gsize) bb->block_num * words;
			if (bb == cfg->bb_entry) {
				memset (d, 0, words * 8);
				d [bb->block_num / 64] |= 1ull << (bb->block_num % 64);
			} else {
				memset (d, 0xff, words * 8);
			}
		}
		for (iter = 0, changed = 1; changed && iter < 64; ++iter) {
			changed = 0;
			for (bb = cfg->bb_entry; bb; bb = bb->next_bb) {
				guint64 *d = dom + (gsize) bb->block_num * words;
				if (bb == cfg->bb_entry)
					continue;
				if (bb->in_count == 0) {
					memset (tmp, 0, words * 8);
				} else {
					memset (tmp, 0xff, words * 8);
					for (i = 0; i < bb->in_count; ++i) {
						guint64 *p = dom + (gsize) bb->in_bb [i]->block_num * words;
						for (j = 0; j < words; ++j) tmp [j] &= p [j];
					}
				}
				tmp [bb->block_num / 64] |= 1ull << (bb->block_num % 64);
				if (memcmp (tmp, d, words * 8)) { memcpy (d, tmp, words * 8); changed = 1; }
			}
		}
		if (changed) { g_free (dom); dom = NULL; }   /* did not settle: no dominance claims */
	}
	for (i = 0; i < (int) casts->len; ++i) {
		WjCcCast *c = &g_array_index (casts, WjCcCast, i);
		c->root = wj_cc_root (c->ins->sreg1, ndef, def, nv);
	}
	if (want_md) {
		md.casts = casts; md.dom = dom; md.words = words; md.ndef = ndef; md.def = def;
		/* bit 128's work is per cast and per definition: index the castclass sites by root, and bound the reaching walks
		 * per compile (a compile runs GC-unsafe: a quadratic one held a GC stop-the-world past mono's 20 s limit at 262u
		 * boot, findings e74) */
		md.cast_head = g_new (int, nv);
		md.cast_next = g_new (int, casts->len + 1);
		for (i = 0; i < nv; ++i)
			md.cast_head [i] = -1;
		for (i = (int) casts->len - 1; i >= 0; --i) {
			WjCcCast *c = &g_array_index (casts, WjCcCast, i);
			md.cast_next [i] = -1;
			if (c->ins->opcode == OP_CASTCLASS && c->root >= 0 && c->root < nv) {
				md.cast_next [i] = md.cast_head [c->root];
				md.cast_head [c->root] = i;
			}
		}
		md.reach_work = 4000000;
	}

	for (i = 0; i < (int) casts->len; ++i) {
		WjCcCast *c = &g_array_index (casts, WjCcCast, i);
		MonoClass *klass = c->ins->klass;
		int v = c->root, argi = (v >= 0 && v < nv && ndef [v] == 0) ? wj_cc_arg_index (cfg, v) : -1;
		MonoInst *d = (v >= 0 && v < nv && ndef [v] == 1) ? def [v] : NULL;
		MonoInst *vvar = (v >= 0 && v < nv) ? get_vreg_to_inst (cfg, v) : NULL;
		/* a variable written through its address (ldloca / ldarga) or volatile (live into a handler) has writes ndef does
		 * not see: never single-definition for DOMINATED (its static type still holds for STATIC) */
		gboolean indirect = vvar && vvar != (MonoInst *) -1 && (vvar->flags & (MONO_INST_INDIRECT | MONO_INST_VOLATILE));
		gboolean single = (d != NULL || argi >= 0) && !indirect;
		MonoClass *src = NULL;
		WjCastSite site_tmp, *s = &site_tmp;
		MonoType *at = argi >= 0 ? wj_cc_arg_type (cfg, argi) : NULL;

		memset (&site_tmp, 0, sizeof (site_tmp));
		site_tmp.md_fail = -1;

		if (d && (d->opcode == OP_CASTCLASS || d->opcode == OP_ISINST)) {
			src = d->klass;
		} else if (d && MONO_IS_CALL (d)) {
			MonoMethodSignature *cs = ((MonoCallInst *) d)->signature;
			if (cs && cs->ret && MONO_TYPE_IS_REFERENCE (cs->ret))
				src = mono_class_from_mono_type_internal (cs->ret);
		} else if (d) {
			MonoClassField *fl = (MonoClassField *) g_hash_table_lookup (wj_cc_erased, d);
			if (fl && MONO_TYPE_IS_REFERENCE (fl->type))
				src = mono_class_from_mono_type_internal (fl->type);
			else if (!fl && (mono_wasm_jit_cast_elim & 64) && !indirect) {
				md.budget = 256;   /* bit 64: an Unsafe.As move, or an array element */
				src = wj_md_def_class (&md, d, 0);
			}
		} else if (at && MONO_TYPE_IS_REFERENCE (at)) {
			src = mono_class_from_mono_type_internal (at);
		}
		s->why = WJ_CC_OPEN;
		if (klass && src && src != object_class && wj_cc_proves (klass, src))
			s->why = WJ_CC_STATIC;
		if (s->why == WJ_CC_OPEN && single && klass) {
			for (j = 0; j < (int) casts->len; ++j) {
				WjCcCast *p = &g_array_index (casts, WjCcCast, j);
				gboolean dominates;
				if (j == i || p->ins->opcode != OP_CASTCLASS || p->root != v || !p->ins->klass)
					continue;
				if (!wj_cc_proves (klass, p->ins->klass))
					continue;
				if (p->bb == c->bb)
					dominates = p->pos < c->pos;
				else
					dominates = dom && (dom [(gsize) c->bb->block_num * words + p->bb->block_num / 64] >> (p->bb->block_num % 64)) & 1;
				if (dominates) { s->why = WJ_CC_DOMINATED; break; }
			}
		}
		if (s->why == WJ_CC_OPEN && klass && d && MONO_IS_LOAD_MEMBASE (d) && d->sreg1 >= 0 && d->sreg1 < nv) {
			/* an earlier castclass in this block whose source is a load of the same base + offset, nothing that
			 * could store or call between the two loads */
			for (j = 0; j < (int) casts->len; ++j) {
				WjCcCast *p = &g_array_index (casts, WjCcCast, j);
				MonoInst *pd, *k;
				gboolean clean = TRUE, seen = FALSE;
				if (j == i || p->bb != c->bb || p->pos >= c->pos || p->ins->opcode != OP_CASTCLASS || !p->ins->klass)
					continue;
				pd = (p->root >= 0 && p->root < nv && ndef [p->root] == 1) ? def [p->root] : NULL;
				if (!pd || !MONO_IS_LOAD_MEMBASE (pd) || pd->sreg1 != d->sreg1 || pd->inst_offset != d->inst_offset)
					continue;
				if (!wj_cc_proves (klass, p->ins->klass))
					continue;
				MONO_BB_FOR_EACH_INS (c->bb, k) {
					if (k == pd) { seen = TRUE; continue; }
					if (k == d) break;
					if (seen && (MONO_IS_STORE_MEMBASE (k) || MONO_IS_CALL (k) || k->dreg == d->sreg1)) { clean = FALSE; break; }
				}
				if (seen && clean) { s->why = WJ_CC_RELOAD; break; }
			}
		}
		if (s->why == WJ_CC_OPEN && klass && d && MONO_IS_LOAD_MEMBASE (d)) {
			/* a read of an initonly (Java final) field whose same field on the same single-definition base (or the same
			 * static field) was read and castclass'd at a dominating position: the same value, checked once */
			MonoClassField *fl = (MonoClassField *) g_hash_table_lookup (wj_cc_erased, d);
			if (fl && (fl->type->attrs & FIELD_ATTRIBUTE_INIT_ONLY)) {
				gboolean stat = (fl->type->attrs & FIELD_ATTRIBUTE_STATIC) != 0;
				int b = stat ? -1 : wj_cc_root (d->sreg1, ndef, def, nv);
				gboolean bsingle = stat || (b >= 0 && b < nv && (ndef [b] == 1 || (ndef [b] == 0 && wj_cc_arg_index (cfg, b) >= 0)));
				for (j = 0; bsingle && j < (int) casts->len; ++j) {
					WjCcCast *p = &g_array_index (casts, WjCcCast, j);
					MonoInst *pd;
					gboolean dominates;
					if (j == i || p->ins->opcode != OP_CASTCLASS || !p->ins->klass || !wj_cc_proves (klass, p->ins->klass))
						continue;
					pd = (p->root >= 0 && p->root < nv && ndef [p->root] == 1) ? def [p->root] : NULL;
					if (!pd || !MONO_IS_LOAD_MEMBASE (pd) || g_hash_table_lookup (wj_cc_erased, pd) != fl)
						continue;
					if (!stat && wj_cc_root (pd->sreg1, ndef, def, nv) != b)
						continue;
					if (p->bb == c->bb)
						dominates = p->pos < c->pos;
					else
						dominates = dom && (dom [(gsize) c->bb->block_num * words + p->bb->block_num / 64] >> (p->bb->block_num % 64)) & 1;
					if (dominates) { s->why = WJ_CC_FINAL; break; }
				}
			}
		}
		if (argi >= 0) {
			s->origin = WJ_CO_ARG;
			s->erased = at && wj_cc_type_erased (at);
		} else if (!d) {
			s->origin = WJ_CO_MULTIDEF;
			if (want_md && s->why == WJ_CC_OPEN && klass && !indirect && v >= 0 && v < nv && ndef [v] > 1) {
				int nd = 0, np = 0, nc = 0, mc;
				md.budget = 256;
				mc = wj_md_vreg (&md, klass, v, 0, &nd, &np, &nc);
				s->md = (guint8) (mc + 1);
				s->md_n = (guint8) nd; s->md_p = (guint8) np; s->md_c = (guint8) nc;
				s->md_fail = -1;
				if (mc == WJ_MD_OPEN) {
					/* the read of V: the cast itself, or the first move of its single-definition chain */
					MonoInst *r = c->ins;
					MonoBasicBlock *rb = c->bb;
					int u = c->ins->sreg1, k2, bi;
					for (k2 = 0; k2 < 16 && u != v && u >= 0 && u < nv && ndef [u] == 1 && def [u]; ++k2) {
						r = def [u];
						u = def [u]->sreg1;
					}
					if (r != c->ins) {   /* the move's block: from the definition lists */
						rb = NULL;
						for (bi = md.off [r->dreg]; bi < md.off [r->dreg + 1]; ++bi)
							if (md.dins [bi] == r) { rb = md.dbb [bi]; break; }
					}
					if (u == v && rb && wj_md_reach_proves (&md, klass, v, r, rb, &s->md_fail)) {
						mc = WJ_MD_ALL;
						mono_atomic_inc_i32 (&mono_wasm_jit_cast_reach_proved);
					}
				}
				if (mc == WJ_MD_ALL)
					s->why = WJ_CC_MULTI;
				else if (mc == WJ_MD_SINK)
				{
					wj_md_last_why = wj_md_last_cat = wj_md_last_op = 0;
					s->why = (mono_wasm_jit_cast_elim & 32) && wj_md_sink (&md, c, v, klass) ? WJ_CC_SUNK : WJ_CC_SINK;
					s->sink_why = (guint8) wj_md_last_why; s->sink_cat = (guint8) wj_md_last_cat; s->sink_op = (guint16) wj_md_last_op;
				}
			}
		} else if (MONO_IS_CALL (d)) {
			s->origin = WJ_CO_CALL;
			s->erased = ((MonoCallInst *) d)->signature && wj_cc_type_erased (((MonoCallInst *) d)->signature->ret);
		} else if (d->opcode == OP_CASTCLASS || d->opcode == OP_ISINST) {
			s->origin = WJ_CO_CAST;
		} else if (MONO_IS_LOAD_MEMBASE (d)) {
			s->origin = WJ_CO_LOAD;
			{ MonoClassField *fl = (MonoClassField *) g_hash_table_lookup (wj_cc_erased, d); s->erased = fl && wj_cc_type_erased (fl->type); }
		} else {
			s->origin = WJ_CO_OTHER;
		}
		if (!s->erased && c->ins->sreg1 != v && c->ins->sreg1 >= 0 && c->ins->sreg1 < nv && ndef [c->ins->sreg1] == 1)
			{ MonoClassField *fl = (MonoClassField *) g_hash_table_lookup (wj_cc_erased, def [c->ins->sreg1]); s->erased = fl && wj_cc_type_erased (fl->type); }
		g_hash_table_insert (wj_cc_why, c->ins, GINT_TO_POINTER (s->why + 1));
		if (!census)
			continue;
		s = g_new (WjCastSite, 1);
		*s = site_tmp;
		s->tier = (guint8) cfg->wasm_jit_tier;
		s->isinst = c->ins->opcode == OP_ISINST;
		s->iface = klass && mono_class_is_interface (klass);
		s->sealed_ = klass && mono_class_is_sealed (klass);
		s->array = klass && m_class_get_rank (klass) > 0;
		s->depth = klass ? m_class_get_idepth (klass) : 0;
		s->il = (c->ins->cil_code && cfg->header && c->ins->cil_code >= cfg->header->code &&
		         c->ins->cil_code < cfg->header->code + cfg->header->code_size) ? (gint32) (c->ins->cil_code - cfg->header->code) : -1;
		s->cls = g_strdup_printf ("%s%s%s", mns && *mns ? mns : "", mns && *mns ? "." : "", mcls);
		s->meth = g_strdup (cfg->method->name);
		if (klass) {
			const char *tn = m_class_get_name (klass), *tns = m_class_get_name_space (klass);
			s->target = g_strdup_printf ("%s%s%s", tns && *tns ? tns : "", tns && *tns ? "." : "", tn);
		} else {
			s->target = g_strdup ("?");
		}
		g_hash_table_insert (wj_cc_site, c->ins, s);
		{
			WjCastSite *h;
			do { h = wj_cc_sites; s->next = h; } while (mono_atomic_cas_ptr ((gpointer *) &wj_cc_sites, s, h) != h);
		}
	}
out:
	wj_md_free (&md);
	g_hash_table_remove_all (wj_cc_erased);   /* consumed: a later compile at a reused address must not see them */
	g_hash_table_remove_all (wj_cc_elem);
	g_hash_table_remove_all (wj_cc_as);
	g_free (dom); g_free (tmp); g_free (ndef); g_free (def);
	g_array_free (casts, TRUE);
}

/* The site's counter, ahead of the check (cfg->cbb is the cast's first block). */
static void
wj_cast_census_count (MonoCompile *cfg, MonoInst *cast)
{
	WjCastSite *s;
	int a, v;
	if (wj_cc_cfg != cfg || wj_cc_method != cfg->method || !wj_cc_site || !(s = (WjCastSite *) g_hash_table_lookup (wj_cc_site, cast)))
		return;
	a = alloc_preg (cfg);
	v = alloc_ireg (cfg);
	MONO_EMIT_NEW_PCONST (cfg, a, (gpointer) &s->count);
	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, v, a, 0);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_IADD_IMM, v, v, 1);
	MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI4_MEMBASE_REG, a, 0, v);
}

/* Every site that ran since the previous dump, then its count is cleared (the harness dumps at both edges of the
 * window, so the second dump's lines are the window). Not synchronized with running code: a census. */
void mono_wasm_jit_cast_census_dump (void);
void
mono_wasm_jit_cast_census_dump (void)
{
	static int seq;
	static const char *whyn [] = { "open", "static", "dominated", "reload", "final", "multi", "sink", "sunk" };
	static const char *orgn [] = { "other", "arg", "call", "load", "cast", "multidef" };
	static const char *mdn [] = { "-", "open", "sink", "all" };
	WjCastSite *s;
	gint64 tot = 0, by [8][2], md [4];
	int lines = 0;
	memset (by, 0, sizeof (by));
	memset (md, 0, sizeof (md));
	++seq;
	for (s = wj_cc_sites; s; s = s->next) {
		gint32 n = s->count;
		if (n <= 0)
			continue;
		s->count = 0;
		tot += n; by [s->why][s->erased ? 1 : 0] += n;
		if (s->why == WJ_CC_OPEN && s->md < 4)
			md [s->md] += n;
		lines++;
		/* the last fields are v4's: md=<class>:<definitions>/<proving>/<cold> (multidef sources only), then for a SINK check
		 * bit 32 left, sinkno=<wj_md_sink reason>:<blocking kind>:<opcode> */
		printf ("WASM_JIT_CAST\t%d\t%d\t%s\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\t%s:%s\tmd=%s:%d/%d/%d\tsinkno=%d:%d:%d\tmdfail=%d\n", seq, n, whyn [s->why], orgn [s->origin],
			s->erased, s->isinst, s->iface, s->sealed_, s->array, s->depth, s->tier, s->il, s->target, s->cls, s->meth,
			mdn [s->md < 4 ? s->md : 0], s->md_n, s->md_p, s->md_c, s->sink_why ? s->sink_why - 1 : -1, s->sink_cat, s->sink_op, (int) s->md_fail);
	}
	printf ("[wasm-jit cast-census v4] dump %d: %d sites ran, %lld checks; static %lld (erased %lld), dominated %lld (%lld), reload %lld (%lld), final %lld (%lld), multi %lld, sink %lld, open %lld (%lld); open multidef: every definition proves %lld, only cold definitions fail %lld, open %lld\n",
		seq, lines, (long long) tot, (long long) (by [1][0] + by [1][1]), (long long) by [1][1], (long long) (by [2][0] + by [2][1]),
		(long long) by [2][1], (long long) (by [3][0] + by [3][1]), (long long) by [3][1], (long long) (by [4][0] + by [4][1]), (long long) by [4][1],
		(long long) (by [5][0] + by [5][1]), (long long) (by [6][0] + by [6][1]),
		(long long) (by [0][0] + by [0][1]), (long long) by [0][1], (long long) md [3], (long long) md [2], (long long) md [1]);
}
#endif

#ifdef HOST_BROWSER
/* L0 verify (MONO_WASM_JIT_CAST_ELIM bit 4): ahead of a check L0 would have removed, add (isinst (source) == null) -
 * (source == null) -- 1 exactly when a non-null value fails -- to mono_wasm_jit_cast_elim_bad. Branch-free; the check
 * itself follows unchanged. */
static void
wj_cast_elim_verify (MonoCompile *cfg, MonoClass *klass, MonoInst *source)
{
	MonoInst *r = handle_isinst (cfg, klass, source, 0);
	int a = alloc_preg (cfg), v = alloc_ireg (cfg), rz = alloc_ireg (cfg), sz = alloc_ireg (cfg), bad = alloc_ireg (cfg);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, r->dreg, 0);
	MONO_EMIT_NEW_UNALU (cfg, OP_ICEQ, rz, -1);
	MONO_EMIT_NEW_BIALU_IMM (cfg, OP_ICOMPARE_IMM, -1, source->dreg, 0);
	MONO_EMIT_NEW_UNALU (cfg, OP_ICEQ, sz, -1);
	MONO_EMIT_NEW_BIALU (cfg, OP_ISUB, bad, rz, sz);
	MONO_EMIT_NEW_PCONST (cfg, a, (gpointer) &mono_wasm_jit_cast_elim_bad);
	MONO_EMIT_NEW_LOAD_MEMBASE_OP (cfg, OP_LOADI4_MEMBASE, v, a, 0);
	MONO_EMIT_NEW_BIALU (cfg, OP_IADD, v, v, bad);
	MONO_EMIT_NEW_STORE_MEMBASE (cfg, OP_STOREI4_MEMBASE_REG, a, 0, v);
}
#endif

static void
mono_decompose_typecheck (MonoCompile *cfg, MonoBasicBlock *bb, MonoInst *ins, gboolean verify_elim)
{
	MonoInst *ret, *move, *source;
	MonoClass *klass = ins->klass;
	int context_used = mini_class_check_context_used (cfg, klass);
	int is_isinst = ins->opcode == OP_ISINST;
	g_assert (is_isinst || ins->opcode == OP_CASTCLASS);
	source = get_vreg_to_inst (cfg, ins->sreg1);
	if (!source || source == (MonoInst *) -1)
		source = mono_compile_create_var_for_vreg (cfg, mono_get_object_type (), OP_LOCAL, ins->sreg1);
	g_assert (source && source != (MonoInst *) -1);

	MonoBasicBlock *first_bb;
	NEW_BBLOCK (cfg, first_bb);
	cfg->cbb = first_bb;
#ifdef HOST_BROWSER
	if (G_UNLIKELY (mono_wasm_jit_cast_census) && COMPILE_WASM (cfg))
		wj_cast_census_count (cfg, ins);
#endif

	gboolean with_cache = mini_class_has_reference_variant_generic_argument (cfg, klass, context_used);
#ifdef HOST_BROWSER
	if (!with_cache && !context_used && COMPILE_WASM (cfg) && wj_cast_target_unfinished (klass)) {
		with_cache = mono_wasm_jit_cast_unfinished != 0;
		mono_wasm_jit_note_cast_unfinished (cfg->method, cfg->wasm_jit_tier, klass, is_isinst, with_cache);
	}
#endif
#ifdef HOST_BROWSER
	if (verify_elim && !with_cache && !context_used)
		wj_cast_elim_verify (cfg, klass, source);
#endif
	if (with_cache) {
		if (is_isinst)
			ret = emit_isinst_with_cache (cfg, source, klass, context_used);
		else
			ret = emit_castclass_with_cache (cfg, source, klass, context_used);

	} else {
		if (is_isinst)
			ret = handle_isinst (cfg, klass, source, context_used);
		else
			ret = handle_castclass (cfg, klass, source, context_used);
#ifdef HOST_BROWSER
		if (!is_isinst && !context_used && COMPILE_WASM (cfg) && mono_wasm_jit_cast_diag)
			wj_cast_note_checks (cfg, first_bb, cfg->cbb, source->dreg, klass);
#endif
	}
	EMIT_NEW_UNALU (cfg, move, OP_MOVE, ins->dreg, ret->dreg);

	g_assert (cfg->cbb->code || first_bb->code);
	MonoInst *prev = ins->prev;
	mono_replace_ins (cfg, bb, ins, &prev, first_bb, cfg->cbb);
}

void
mono_decompose_typechecks (MonoCompile *cfg)
{
	gboolean found_typetest = FALSE;
	int elim = 0;
	(void) elim;
#ifdef HOST_BROWSER
	if (G_UNLIKELY (mono_wasm_jit_cast_census || mono_wasm_jit_cast_elim) && COMPILE_WASM (cfg)) {
		gint64 t0 = mono_100ns_ticks (), dt;
		wj_cast_census_classify (cfg, mono_wasm_jit_cast_census != 0);
		elim = mono_wasm_jit_cast_elim;
		/* a compile runs GC-unsafe, so a slow classification holds up a stop-the-world (findings e74): ungated, rare */
		dt = (mono_100ns_ticks () - t0) / 10;   /* us */
		if (G_UNLIKELY (dt > 1000000))
			printf ("[wasm-jit cast-elim] slow classification: %lld ms for %s.%s (%d blocks, %d vregs, knob %d)\n", (long long) (dt / 1000),
				m_class_get_name (cfg->method->klass), cfg->method->name, cfg->num_bblocks, cfg->next_vreg, mono_wasm_jit_cast_elim);
	}
#endif
	for (MonoBasicBlock *bb = cfg->bb_entry; bb; bb = bb->next_bb) {
		MonoInst *ins;
		MONO_BB_FOR_EACH_INS (bb, ins) {
			switch (ins->opcode) {
			case OP_ISINST:
			case OP_CASTCLASS: {
				gboolean verify_elim = FALSE;
				found_typetest = TRUE;
#ifdef HOST_BROWSER
				/* L0: a check the classification proves always passes is a move (bits 1 / 2 / 8), or is verified (bit 4);
				 * bit 16, an instrument, drops SINK checks too */
				if (elim && wj_cc_why && wj_cc_cfg == cfg) {
					int why = GPOINTER_TO_INT (g_hash_table_lookup (wj_cc_why, ins)) - 1;
					if ((why == WJ_CC_STATIC && (elim & 1)) || (why == WJ_CC_DOMINATED && (elim & 2)) ||
					    (why == WJ_CC_MULTI && (elim & 8)) || (why == WJ_CC_SINK && (elim & 16)) || why == WJ_CC_SUNK) {
						mono_wasm_jit_counters [why == WJ_CC_STATIC ? WJC_CAST_ELIM_STATIC : why == WJ_CC_DOMINATED ? WJC_CAST_ELIM_DOMINATED :
						                        why == WJ_CC_MULTI ? WJC_CAST_ELIM_MULTI : why == WJ_CC_SINK ? WJC_CAST_ELIM_SINK :
						                        WJC_CAST_SINK_MOVED]++;
						if (elim & 4) {
							verify_elim = TRUE;
						} else {
							ins->opcode = OP_MOVE;   /* dreg <- sreg1: the value, unchanged; null stays null */
							break;
						}
					}
				}
#endif
				mono_decompose_typecheck (cfg, bb, ins, verify_elim);
				break;
			}
			}
		}
	}
#ifdef HOST_BROWSER
	if (G_UNLIKELY (mono_wasm_jit_cast_census || mono_wasm_jit_cast_elim) && COMPILE_WASM (cfg) && wj_cc_cfg == cfg) {
		if (wj_cc_site)
			g_hash_table_remove_all (wj_cc_site);
		if (wj_cc_why)
			g_hash_table_remove_all (wj_cc_why);
		wj_cc_cfg = NULL; wj_cc_method = NULL;
	}
#endif
	if ((cfg->verbose_level > 2) && found_typetest)
		mono_print_code (cfg, "AFTER DECOMPOSE TYPE_CHECKS");

}


//API used by method-to-ir.c
void
mini_emit_class_check (MonoCompile *cfg, int klass_reg, MonoClass *klass)
{
	mini_emit_class_check_inst (cfg, klass_reg, klass, NULL);
}

#else

MONO_EMPTY_SOURCE_FILE (type_checking);
#endif
