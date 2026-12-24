/*
 * Runtime WebAssembly JIT backend entry point. Sibling of mono_llvm_emit_method /
 * mono_codegen, selected via COMPILE_WASM(cfg) in mini_method_compile. Consumes
 * pre-regalloc vreg IR and emits a self-contained wasm module for the method.
 *
 * Phase 1 (this cut): straight-line int/long/double leaf methods only. Anything
 * with branches/loops/calls/EH or an unsupported opcode/type bails (cfg->native_code
 * left NULL) so the caller falls back to the interpreter. For bring-up it dumps the
 * emitted module as hex so it can be validated offline.
 */

/* 0 = unknown/unsupported (none of the valtypes are 0) */
static WasmValtype
wasm_valtype_of_type (MonoType *t)
{
	t = mini_get_underlying_type (t);
	if (m_type_is_byref (t))
		return WASM_I32;
	/* MONO_TYPE_GENERICINST covers both closed generic reference types and generic value types.
	 * The switch below intentionally leaves value types to WasmCallInfo's scalar/by-address ABI,
	 * but reference instantiations (MH<object>, IEnumerable<T>, Comparer<T>, ...) are ordinary
	 * wasm32 managed references. Omitting this check caused virtually every hot IKVM __<>MHC caller
	 * to bail "call ret type" when a helper returned an IKVM.Runtime.MH<...> delegate. */
	if (MONO_TYPE_IS_REFERENCE (t))
		return WASM_I32;
	switch (t->type) {
	case MONO_TYPE_VOID:
		return WASM_VOID;
	case MONO_TYPE_BOOLEAN: case MONO_TYPE_CHAR:
	case MONO_TYPE_I1: case MONO_TYPE_U1:
	case MONO_TYPE_I2: case MONO_TYPE_U2:
	case MONO_TYPE_I4: case MONO_TYPE_U4:
	case MONO_TYPE_I: case MONO_TYPE_U:
	case MONO_TYPE_PTR: case MONO_TYPE_FNPTR:
	case MONO_TYPE_OBJECT: case MONO_TYPE_STRING:
	case MONO_TYPE_CLASS: case MONO_TYPE_SZARRAY: case MONO_TYPE_ARRAY:
		return WASM_I32;
	case MONO_TYPE_I8: case MONO_TYPE_U8:
		return WASM_I64;
	case MONO_TYPE_R4:
		return WASM_F32;
	case MONO_TYPE_R8:
		return WASM_F64;
	default:
		return 0;
	}
}

/* result valtype produced into ins->dreg by a supported opcode, or 0 */
static WasmValtype
wasm_valtype_of_opcode (int opcode)
{
	switch (opcode) {
	case OP_ICONST: case OP_MOVE: case OP_AOTCONST:   /* AOTCONST bakes a resolved pointer -> i32 on wasm32 */
	case OP_LDADDR:       /* address of an address-taken local -> i32 (frame base + slot offset) on wasm32 */
	case OP_GET_EX_OBJ:   /* caught exception object -> i32 (ref) on wasm32 */
	case OP_WASM_JIT_ALLOC_FAST:   /* new object or 0 -> i32 (ref) on wasm32 */
	case OP_WASM_JIT_NEWARR_FAST:  /* new array or 0 -> i32 (ref) on wasm32 */
	case OP_WASM_JIT_TLS_STATIC_DATA:   /* the thread's static_data array -> i32 */
	case OP_WASM_JIT_SETCC_BR:   /* MONO_WASM_JIT_SELECT's condition -> i32 (0/1) */
	case OP_IADD: case OP_ISUB: case OP_IMUL:
	case OP_IDIV: case OP_IDIV_UN: case OP_IREM: case OP_IREM_UN:
	case OP_IAND: case OP_IOR: case OP_IXOR:
	case OP_ISHL: case OP_ISHR: case OP_ISHR_UN:
	case OP_IADD_IMM: case OP_ISUB_IMM: case OP_IMUL_IMM:
	case OP_IAND_IMM: case OP_IOR_IMM: case OP_IXOR_IMM:
	case OP_ISHL_IMM: case OP_ISHR_IMM: case OP_ISHR_UN_IMM:
	case OP_IDIV_IMM: case OP_IDIV_UN_IMM: case OP_IREM_IMM: case OP_IREM_UN_IMM:
	case OP_LOAD_MEMBASE: case OP_LOADI4_MEMBASE: case OP_LOADU4_MEMBASE:
	case OP_LOADU1_MEMBASE: case OP_LOADI1_MEMBASE: case OP_LOADU2_MEMBASE: case OP_LOADI2_MEMBASE:
	case OP_ICONV_TO_U1: case OP_ICONV_TO_I1: case OP_ICONV_TO_U2: case OP_ICONV_TO_I2:
	case OP_AND_IMM:
	/* native-int (size_t) IMM ops — i32 on wasm32, lowered identically to the OP_I*_IMM variants */
	case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_OR_IMM: case OP_XOR_IMM:
	case OP_SHL_IMM: case OP_SHR_IMM: case OP_SHR_UN_IMM:
	case OP_INEG: case OP_INOT:
	case OP_LCONV_TO_I4: case OP_LCONV_TO_U4:   /* i64 -> i32 (i32.wrap_i64) */
	case OP_LCONV_TO_OVF_I4: case OP_LCONV_TO_OVF_I4_UN: case OP_LCONV_TO_OVF_I: case OP_LCONV_TO_OVF_I_UN:   /* R323 */
	case OP_LCONV_TO_I: case OP_LCONV_TO_U:     /* i64 -> native int/uint = i32 on wasm32 (wrap) */
	case OP_ICEQ: case OP_ICNEQ: case OP_ICLT: case OP_ICLT_UN: case OP_ICGT: case OP_ICGT_UN:
	case OP_ICLE: case OP_ICLE_UN: case OP_ICGE: case OP_ICGE_UN:
	case OP_LCEQ: case OP_LCGT: case OP_LCGT_UN: case OP_LCLT: case OP_LCLT_UN:  /* i64 setcc -> i32 0/1 */
	case OP_MOVE_F_TO_I4:  /* f32 bits -> i32 (reinterpret) */
	/* float/r4 compare-to-i32 (setcc): standalone, produce a 0/1 i32 result */
	case OP_FCEQ: case OP_FCNEQ: case OP_FCLT: case OP_FCLT_UN: case OP_FCGT: case OP_FCGT_UN: case OP_FCLE: case OP_FCGE:
	case OP_RCEQ: case OP_RCNEQ: case OP_RCLT: case OP_RCLT_UN: case OP_RCGT: case OP_RCGT_UN: case OP_RCLE: case OP_RCGE:
	/* float -> int (saturating trunc; IREG dest per mini-ops.h). _TO_I is native int = i32 on wasm32. */
	case OP_RCONV_TO_I4: case OP_FCONV_TO_I4: case OP_RCONV_TO_U4: case OP_FCONV_TO_U4:
	case OP_RCONV_TO_I:  case OP_FCONV_TO_I:
	case OP_RCONV_TO_I1: case OP_FCONV_TO_I1: case OP_RCONV_TO_U1: case OP_FCONV_TO_U1:
	case OP_RCONV_TO_I2: case OP_FCONV_TO_I2: case OP_RCONV_TO_U2: case OP_FCONV_TO_U2:
	case OP_LZCNT32: case OP_POPCNT32: case OP_CTTZ32:
	/* R360: the lowered atomics (all 32-bit or narrower; a pointer-sized one is i32 on wasm32) */
	case OP_ATOMIC_LOAD_I1: case OP_ATOMIC_LOAD_U1: case OP_ATOMIC_LOAD_I2: case OP_ATOMIC_LOAD_U2:
	case OP_ATOMIC_LOAD_I4: case OP_ATOMIC_LOAD_U4:
	case OP_ATOMIC_ADD_I4: case OP_ATOMIC_EXCHANGE_U1: case OP_ATOMIC_EXCHANGE_U2: case OP_ATOMIC_EXCHANGE_I4:
	case OP_ATOMIC_CAS_U1: case OP_ATOMIC_CAS_U2: case OP_ATOMIC_CAS_I4:
		return WASM_I32;
	case OP_ICONV_TO_I8: case OP_ICONV_TO_U8:
	case OP_LOADI8_MEMBASE:
	case OP_ATOMIC_LOAD_I8: case OP_ATOMIC_LOAD_U8: case OP_ATOMIC_ADD_I8: case OP_ATOMIC_EXCHANGE_I8: case OP_ATOMIC_CAS_I8:   /* J1c */
		return WASM_I64;
	case OP_LOADR8_MEMBASE: case OP_ATOMIC_LOAD_R8:
		return WASM_F64;
	case OP_LOADR4_MEMBASE: case OP_ATOMIC_LOAD_R4:
		return WASM_F32;
	case OP_I8CONST: case OP_LMOVE:
	case OP_LADD: case OP_LSUB: case OP_LMUL:
	case OP_LDIV: case OP_LDIV_UN: case OP_LREM: case OP_LREM_UN:
	case OP_LAND: case OP_LOR: case OP_LXOR:
	case OP_LSHL: case OP_LSHR: case OP_LSHR_UN:
	case OP_LADD_IMM: case OP_LSUB_IMM: case OP_LMUL_IMM:
	case OP_LDIV_IMM: case OP_LDIV_UN_IMM: case OP_LREM_IMM: case OP_LREM_UN_IMM:
	case OP_LAND_IMM: case OP_LOR_IMM: case OP_LXOR_IMM:
	case OP_LSHL_IMM: case OP_LSHR_IMM: case OP_LSHR_UN_IMM:
	case OP_LNOT: case OP_LNEG:
	case OP_MOVE_F_TO_I8:  /* f64 bits -> i64 (reinterpret) */
	case OP_RCONV_TO_I8: case OP_FCONV_TO_I8: case OP_RCONV_TO_U8: case OP_FCONV_TO_U8:  /* float -> i64 */
	case OP_LZCNT64: case OP_POPCNT64: case OP_CTTZ64:
		return WASM_I64;
	case OP_R8CONST: case OP_FMOVE:
	case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG:
	case OP_ICONV_TO_R8: case OP_RCONV_TO_R8:
	case OP_LCONV_TO_R8:   /* i64 -> f64 */
	case OP_MOVE_I8_TO_F:  /* i64 bits -> f64 (reinterpret) */
	/* double math intrinsics (the F-suffixed / R-prefixed forms below are the f32 ones) */
	case OP_ABS: case OP_SQRT: case OP_CEIL: case OP_FLOOR: case OP_TRUNC: case OP_ROUND:
	case OP_FMIN: case OP_FMAX: case OP_FCOPYSIGN:
		return WASM_F64;
	case OP_R4CONST: case OP_RMOVE:
	case OP_FCONV_TO_R4:
	case OP_ICONV_TO_R4: case OP_RCONV_TO_R4:
	case OP_LCONV_TO_R4:   /* i64 -> f32 */
	case OP_MOVE_I4_TO_F:  /* i32 bits -> f32 (reinterpret) */
	case OP_RADD: case OP_RSUB: case OP_RMUL: case OP_RDIV: case OP_RNEG:
	case OP_RREM:   /* only under MONO_WASM_JIT_RREM; otherwise emulated by an fmodf call before the backend */
	/* float32 math intrinsics */
	case OP_ABSF: case OP_SQRTF: case OP_CEILF: case OP_FLOORF: case OP_TRUNCF:
	case OP_RMIN: case OP_RMAX: case OP_RCOPYSIGN:
		return WASM_F32;
	default:
		return 0;
	}
}

/* wasm_valtype_of_opcode for one instruction. BitOperations.LeadingZeroCount / TrailingZeroCount (ulong) return int,
 * and simd-intrinsics.c's wasm path (emit_wasm_zero_count -> emit_simd_ins_for_sig) gives their OP_LZCNT64 / OP_CTTZ64
 * an ireg dreg (ins->type STACK_I4) where mini-ops.h says LREG; LLVM truncates at the use, and the emitter wraps the
 * i64 result (WJ_UN64). Typed i64, `long.LeadingZeroCount` failed validation (`i64.extend_i32_s expected type i32`). */
static WasmValtype
wasm_valtype_of_ins (MonoInst *ins)
{
	switch (ins->opcode) {
	case OP_LZCNT64: case OP_CTTZ64: case OP_POPCNT64:
		if (ins->type == STACK_I4)
			return WASM_I32;
		break;
	default:
		break;
	}
	return wasm_valtype_of_opcode (ins->opcode);
}

static int
wasm_valtype_group (WasmValtype t)
{
	switch (t) {
	case WASM_I32: return 0;
	case WASM_I64: return 1;
	case WASM_F32: return 2;
	case WASM_F64: return 3;
	default: return -1;
	}
}

/* TRUE iff this instruction's result PROVABLY cannot be a managed pointer (so the dreg may stay in a fast
 * wasm local instead of the GC-scanned ref shadow stack). This is an allow-list of value-producing opcodes
 * whose result is, by ECMA-335 semantics, an integer/float scalar: integer arithmetic/logic/shift/compare,
 * width/sign conversions, float-bit reinterprets, integer constants, and the typed-width integer loads (a
 * reference field always lowers to a bare OP_LOAD_MEMBASE, never a typed load). A STACK_OBJ/STACK_MP result
 * is a managed pointer regardless of opcode, so it is rejected up front. Anything NOT proven here is treated
 * as a possible ref (conservative-by-default): over-marking only over-pins on the conservative root, while a
 * missed ref is a silent dangling-pointer bug. OP_MOVE and call results are classified by the caller (they
 * need the source vreg / the call signature, not just the opcode). */
static gboolean
wj_opcode_is_nonref (MonoInst *ins)
{
	if (ins->type == STACK_OBJ || ins->type == STACK_MP)
		return FALSE;
	switch (ins->opcode) {
	/* NOTE: integer add/sub and and-mask (incl. their _IMM forms) are deliberately NOT here:
	 * on wasm32 OP_PADD/OP_PSUB/OP_PAND_IMM alias OP_IADD/OP_ISUB/OP_IAND_IMM, so "add" is how
	 * every interior pointer (ldelema/ldflda/Unsafe.Add) is formed — and the front end doesn't
	 * always type those STACK_MP (EMIT_NEW_BIALU_IMM leaves type 0; Unsafe.* uses STACK_PTR).
	 * The fixpoint loop taint-propagates them instead: add/sub/mask of a proven-scalar source
	 * stays scalar, of a possible-ref source is a possible ref. */
	case OP_ICONST: case OP_I8CONST:
	case OP_WASM_JIT_TLS_STATIC_DATA:   /* a mono_gc_alloc_fixed root array: never moves, needs no pin */
	case OP_WASM_JIT_SETCC_BR:   /* MONO_WASM_JIT_SELECT's condition: 0 or 1 */
	case OP_IMUL:
	case OP_IDIV: case OP_IDIV_UN: case OP_IREM: case OP_IREM_UN:
	case OP_IAND: case OP_IOR: case OP_IXOR:
	case OP_ISHL: case OP_ISHR: case OP_ISHR_UN:
	case OP_INEG: case OP_INOT:
	case OP_IMUL_IMM:
	case OP_IOR_IMM: case OP_IXOR_IMM:
	case OP_ISHL_IMM: case OP_ISHR_IMM: case OP_ISHR_UN_IMM:
	case OP_IDIV_IMM: case OP_IDIV_UN_IMM: case OP_IREM_IMM: case OP_IREM_UN_IMM:
	case OP_MUL_IMM: case OP_OR_IMM: case OP_XOR_IMM:
	case OP_SHL_IMM: case OP_SHR_IMM: case OP_SHR_UN_IMM:
	case OP_ICONV_TO_U1: case OP_ICONV_TO_I1: case OP_ICONV_TO_U2: case OP_ICONV_TO_I2:
	case OP_LCONV_TO_I4: case OP_LCONV_TO_U4:
	case OP_LCONV_TO_OVF_I4: case OP_LCONV_TO_OVF_I4_UN: case OP_LCONV_TO_OVF_I: case OP_LCONV_TO_OVF_I_UN:   /* R323 */
	case OP_LOADI4_MEMBASE: case OP_LOADU4_MEMBASE:
	case OP_LOADU1_MEMBASE: case OP_LOADI1_MEMBASE: case OP_LOADU2_MEMBASE: case OP_LOADI2_MEMBASE:
	/* R360: sub-word atomics and the add can never hold a pointer. The 32-bit load/CAS/exchange are also how
	 * a REFERENCE is read or swapped on wasm32, so they stay unproven like OP_LOAD_MEMBASE. */
	case OP_ATOMIC_LOAD_I1: case OP_ATOMIC_LOAD_U1: case OP_ATOMIC_LOAD_I2: case OP_ATOMIC_LOAD_U2:
	case OP_ATOMIC_EXCHANGE_U1: case OP_ATOMIC_EXCHANGE_U2: case OP_ATOMIC_CAS_U1: case OP_ATOMIC_CAS_U2:
	case OP_ATOMIC_ADD_I4:
	case OP_MOVE_F_TO_I4:
	case OP_ICEQ: case OP_ICNEQ: case OP_ICLT: case OP_ICLT_UN: case OP_ICGT: case OP_ICGT_UN:
	case OP_ICLE: case OP_ICLE_UN: case OP_ICGE: case OP_ICGE_UN:
	case OP_LCEQ: case OP_LCGT: case OP_LCGT_UN: case OP_LCLT: case OP_LCLT_UN:
	case OP_FCEQ: case OP_FCNEQ: case OP_FCLT: case OP_FCLT_UN: case OP_FCGT: case OP_FCGT_UN: case OP_FCLE: case OP_FCGE:
	case OP_RCEQ: case OP_RCNEQ: case OP_RCLT: case OP_RCLT_UN: case OP_RCGT: case OP_RCGT_UN: case OP_RCLE: case OP_RCGE:
		return TRUE;
	default:
		return FALSE;
	}
}

/* TRUE unless this instruction PROVABLY cannot trigger a GC while it executes (MONO_WASM_JIT_SLOTLIVE).
 * DEFAULT-TRUE: anything not on the allow-list below is assumed to be able to reach a safepoint —
 * an under-inclusive "pure" list only costs slot-elision coverage, an over-inclusive one is silent
 * corruption. GC points include every call family (direct, residual, f-slot, icall, vcall IC — the
 * callee can allocate and trigger a moving collection), OP_GC_SAFE_POINT (the cooperative STW poll),
 * OP_THROW/OP_RETHROW and OP_COND_EXC_* (raising enters the runtime, which allocates the exception),
 * integer div/rem (inline DivideByZero/Overflow raise), OP_CALL_HANDLER/OP_ENDFINALLY, and atomics.
 * The allow-list is the emitter's inline-lowered pure population: const/move/arith/logic/shift,
 * conversions (a wasm trunc can TRAP, but a trap is not a GC point), compares + branches, the typed
 * MEMBASE loads/stores (wasm linear memory doesn't fault-signal; mono's null checks are separate
 * explicit COND_EXC instructions), OP_LDADDR (pure address arithmetic), OP_SETRET, and the emitter's
 * known no-op set (seq points, GC liveness annotations, START_HANDLER). */
/* corlib exception id for an OP_COND_EXC_* name, as mono_wasm_jit_raise_corlib expects it; -1 if we
 * don't lower that one. Was an inline if-chain at the COND_EXC site; factored out so the shared-throw
 * prescan classifies exactly the same set the emitter does. */
static int
wj_exc_id_for_name (const char *en)
{
	if (!en) return -1;
	if (!strcmp (en, "OverflowException")) return 0;
	if (!strcmp (en, "DivideByZeroException")) return 1;
	if (!strcmp (en, "IndexOutOfRangeException")) return 2;
	if (!strcmp (en, "InvalidCastException")) return 3;
	if (!strcmp (en, "NullReferenceException")) return 4;
	if (!strcmp (en, "ArithmeticException")) return 5;
	if (!strcmp (en, "ArrayTypeMismatchException")) return 6;
	/* R360: the three names left that refused a whole method (20 of p81's 42 deeper-inlining downgrades): the
	 * delegate-ctor null-target check (method-to-ir.c, ArgumentException), the SIMD element-index checks
	 * (simd-intrinsics.c) and the stack-imbalance check (calls.c) */
	if (!strcmp (en, "ArgumentException")) return 7;
	if (!strcmp (en, "ArgumentOutOfRangeException")) return 8;
	if (!strcmp (en, "ExecutionEngineException")) return 9;
	return -1;
}

#define WJ_EXC_IDS 10

/* The instructions MONO_WASM_JIT_RAISE_NOGC exempts: everything whose only way to reach the collector is
 * by raising, i.e. by allocating an exception and never returning to this frame. Factored out of
 * wj_ins_is_gcpoint so the two classes of consumer can disagree about them -- see the level-1 argument
 * there. OP_CHECK_THIS and OP_[L]DIV/REM are deliberately absent: those are handled elsewhere or raise
 * through paths this set does not describe. */
static gboolean
wj_ins_is_raise (MonoInst *ins)
{
	switch (ins->opcode) {
	case OP_THROW: case OP_RETHROW:
	case OP_COND_EXC_EQ: case OP_COND_EXC_NE_UN: case OP_COND_EXC_LT: case OP_COND_EXC_LT_UN:
	case OP_COND_EXC_GT: case OP_COND_EXC_GT_UN: case OP_COND_EXC_LE: case OP_COND_EXC_LE_UN:
	case OP_COND_EXC_GE: case OP_COND_EXC_GE_UN:
	case OP_COND_EXC_IEQ: case OP_COND_EXC_INE_UN: case OP_COND_EXC_ILT: case OP_COND_EXC_ILT_UN:
	case OP_COND_EXC_IGT: case OP_COND_EXC_IGT_UN: case OP_COND_EXC_ILE: case OP_COND_EXC_ILE_UN:
	case OP_COND_EXC_IGE: case OP_COND_EXC_IGE_UN:
	case OP_COND_EXC_OV: case OP_COND_EXC_NO: case OP_COND_EXC_C: case OP_COND_EXC_NC:
	case OP_COND_EXC_IOV: case OP_COND_EXC_INO: case OP_COND_EXC_IC: case OP_COND_EXC_INC:
		return TRUE;
	default:
		return FALSE;
	}
}

static gboolean
wj_ins_is_gcpoint (MonoInst *ins, gboolean raise_exempt)
{
	/* MONO_WASM_JIT_RAISE_NOGC. A raise is not a GC point in the sense SLOTLIVE cares about.
	 *
	 * SLOTLIVE's question is "can the collector observe this vreg HERE", which only matters for values
	 * that are still needed afterwards. A raising instruction has exactly two outcomes: it falls through
	 * without allocating anything (OP_COND_EXC_* on the common path), or it raises and NEVER RETURNS to
	 * this frame. Nothing in this method reads a vreg after the raise, so nothing has to survive it.
	 *
	 * The catch is a handler in THIS method: with a clause, the catch landing pad resumes into a handler
	 * bb that does read those vregs, so the raise really is a point the collector must see them at.
	 * Hence the clause_free gate -- keyed off cfg->header->num_clauses rather than the emitter's eh_on,
	 * because num_clauses is the property the argument actually rests on.
	 *
	 * Objects reachable only from this frame's unscanned wasm locals can therefore be collected while
	 * the exception is being allocated. That is fine: the frame is being torn down and will never
	 * dereference them again. Anything still reachable from a scanned root (a field, an array, an outer
	 * frame) is unaffected.
	 *
	 * This is the one change in this series where a mistake is silent heap corruption rather than a
	 * crash, so it is default OFF until soaked with REFVERIFY=2 + OBJGUARD=1 + STOREGUARD=1. */
	/* MEASURED UNSOUND: this exemption loses references. Keep MONO_WASM_JIT_RAISE_NOGC=0 (the default).
	 *
	 * With the nursery shrunk to 4m so that collections are frequent enough to expose it, booting
	 * ikvmcraft / MCSR Ranked 1.16.1 gives:
	 *     default (RAISE_NOGC=1)      4/4 boots dead, "unexpected GC filler class" in ~25s
	 *     MONO_WASM_JIT_RAISE_NOGC=0  0/4
	 *     MONO_WASM_JIT_SLOTLIVE=0    0/4      (RAISE_NOGC has no effect except through SLOTLIVE)
	 *     MONO_WASM_JIT_AUTO=0        0/4
	 *     MONO_WASM_JIT_SLOTZERO=0    3/4      negative control: a different elision knob does NOT help
	 * MONO_CLASS_GC_FILLER is what sgen refills reclaimed nursery memory with (class-init.c:4227), so
	 * the receiver really had been collected out from under a live reference.
	 *
	 * The blame is the OP_COND_EXC_* arm, not OP_THROW. Dropping only OP_THROW/OP_RETHROW from this
	 * switch was built and measured and did NOT help (3/4 still dead), which stands to reason: explicit
	 * throws are rare, whereas the implicit null/bounds/overflow checks are everywhere, so they are what
	 * actually drives effective_gcp_count down -- and that count gates lazy ref-frame materialization
	 * (`effective_gcp_count == 1` => lazy_ref_frame) as well as method_nogc. A raise on the taken path
	 * allocates the exception, which can collect before the lazily materialized frame exists, and then
	 * nothing in that frame is scannable.
	 *
	 * Why this workload and not the jbox2d kernel the series was tuned against: it throws constantly.
	 * IKVM's class-loading probes alone raise ~8.8k NPEs per boot inside
	 * sun.misc.URLClassPath.Loader.findResource, each caught by that method's own catch(Exception).
	 *
	 * THE FIX (level 1, plus the taken-arm materialization below). Two independent holes were closed:
	 *
	 *   a. The "never returns to this frame" argument is about THIS FRAME. It says nothing about
	 *      method_nogc / effective_gcp_count / prior_gcps_are_polls / terminal_vcall_handoff, which all
	 *      publish "no collection happens across here" to OTHER code -- the caller that elides a root
	 *      across a direct call, the handoff that gives its roots to a callee. A raise allocates, so a
	 *      raising instruction is a collection point for every one of those consumers. Level 1 keeps the
	 *      exemption only for gc_gen/needs_slot, the one consumer whose question really is frame-local.
	 *   b. Even frame-locally, the exemption drives effective_gcp_count to 1 and so turns on
	 *      lazy_ref_frame; a raise reached BEFORE the one real GC point then allocates with no frame
	 *      materialized, and the slots that do exist are nowhere the collector can see. Every raise site
	 *      now emits ENSURE_REF_FRAME inside its taken arm (WJ_THROW_BR's shared blocks and LDIV_RAISE),
	 *      exactly as the conditional safepoint poll already does. The hot not-taken path is unchanged.
	 *
	 * Level 2 -- the original all-consumers behaviour -- is DELETED. It was measured unsound and the only
	 * reason it survived was to A/B against level 1.
	 *
	 * BOTH LEVELS THEN MEASURED STILL BROKEN (4/4 dead each, 4 MB nursery, against a positive control
	 * that reproduces on demand). So neither hole above was the cause, and the frame-local exemption --
	 * not bumping gc_gen at a raise -- is the unsound part on its own.
	 *
	 * MECHANISM (measured): the exemption removes an accidental pin.
	 * WJ_SL_USE lets a forwarding virtual call's argument skip the used-at-a-GC-point clause (`_fwd`,
	 * wj_ins_is_pinned_vcall_forward) because the callee is supposed to take ownership of the root.
	 * Normally the span clause still fires -- a raise counts as a GC point, bumps gc_gen, and the
	 * argument gets a slot anyway. Exempt the raise and BOTH clauses go quiet: the argument has no slot
	 * anywhere, and the handoff guarantee is all that is left. It does not hold: every failure lands in
	 * mini_llvmonly_init_vtable_slot -> resolve_vcall, the PIC MISS path, at the resolve step, on a
	 * receiver that is already a nursery filler -- before the miss frame has pinned anything.
	 * Disabling the classification (VCALL_INLINE_IC=0 or VCALL_SHARED_MISS=0) makes level 2 clean.
	 * Fixed in WJ_SL_USE by honouring `_fwd` only while no raise has been exempted in the current
	 * generation; see gen_skipped_raises.
	 *
	 * *** AND THE ACTUAL ANSWER IS SIMPLER THAN ANY OF THIS: THE MECHANISM IS ALREADY DISABLED. ***
	 *
	 * Every failure above rides on ONE thing -- wj_ins_is_pinned_vcall_forward, which lets a forwarding
	 * virtual call's argument skip the used-at-a-GC-point clause in WJ_SL_USE. That predicate was gated
	 * on `mono_wasm_jit_vcall_shared_miss_enabled`, and VCALL_SHARED_MISS SHIPS 0, so the predicate has
	 * always evaluated FALSE in the product. The measurement for exactly that configuration is recorded
	 * a few thousand lines below, at the terminal-vcall handoff: "disabling wj_ins_is_pinned_vcall_
	 * forward outright (SHARED_MISS=0) is clean 0/4 against a 4/4 control".
	 *
	 * So raise_nogc=1 is safe in the shipped configuration, it was MEASURED safe, and the product has
	 * been relying on a side effect of an unrelated PERFORMANCE decision to get there -- VCALL_SHARED_MISS
	 * ships 0 because turning it off measured -13.2%% p50 / +19.9%% fps. The two facts sat ~3,800 lines
	 * apart in this file and were never joined, which is the only reason this ever read as "unverified".
	 * The predicate now returns FALSE unconditionally (except under the level-2 control), so the
	 * protection is deliberate rather than accidental and does not depend on a performance knob.
	 *
	 * *** AND IT IS NOW MEASURED, NOT ONLY REASONED. *** scratchpad/mcsr/gcstress.sh, n=4 per arm,
	 * nursery-size=4m, one session, one build, one harness:
	 *
	 *     pos   RAISE_NOGC=2 (predicate re-armed, guard off)   3/4 FAILED
	 *     lvl1  RAISE_NOGC=1 (THE SHIPPED SETTING)             0/4 failed, 4/4 rendered
	 *     neg   RAISE_NOGC=0 (exemption off entirely)          0/4 failed, 4/4 rendered
	 *
	 * The positive control reproduces at 3/4 in the SAME session as the clean arms, which is the whole
	 * point of it: without that, "it stopped failing" is unfalsifiable on an intermittent bug. The
	 * shipped setting is indistinguishable from having the exemption off at all. Note the failure now
	 * surfaces as `Assertion at interp.c:10452, condition code_type == IMETHOD_CODE_*` rather than the
	 * historical "unexpected GC filler class" -- a different assertion downstream of the same
	 * corruption, tripping first. Do not treat the old string as the only signature.
	 *
	 * The paragraphs below are kept because their MECHANISM is still the right description of the
	 * hazard, and because level 2 exists to reproduce it on demand.
	 *
	 * Read the paragraphs above in ORDER, because their verdicts contradict each other and the last one
	 * wins: measured broken -> mechanism identified -> mechanism fixed -> NOT RE-MEASURED. Anyone
	 * skimming this block sees "BOTH LEVELS MEASURED STILL BROKEN" and concludes the knob is known-bad;
	 * anyone reading index.ts sees it shipped and concludes it is known-good. Neither is true, and this
	 * is the one failure class in the emitter where being wrong is silent heap corruption rather than a
	 * crash -- which is also why it is invisible in normal runs: the product ships nursery-size=128m, so
	 * collections are far too rare to reproduce what a 4 MB nursery exposed on demand.
	 *
	 * THE OUTSTANDING MEASUREMENT, and it is cheap: boot ikvmcraft with MONO_GC_PARAMS nursery-size=4m,
	 * 4 runs at raise_nogc=1 against 4 at raise_nogc=0, and look for "unexpected GC filler class"
	 * (MONO_CLASS_GC_FILLER is what sgen refills reclaimed nursery memory with, class-init.c:4227, so a
	 * receiver that reads as one really was collected from under a live reference). The positive control
	 * reproduces on demand, which is what makes this answerable in one sitting. Until it is run, treat
	 * shipping 1 as UNVERIFIED rather than as a decision.
	 *
	 * The issue is a shared rule rather than a single bad method; see scratchpad/mcsr/FINDINGS.md
	 * Finding 18 for the measurement record. */
	if (raise_exempt && wj_ins_is_raise (ins))
		return FALSE;
	{ extern int mono_wasm_jit_gcp_pure;
	  if (G_UNLIKELY (mono_wasm_jit_gcp_pure)) {
		switch (ins->opcode) {
		case OP_ICONV_TO_I8: case OP_ICONV_TO_U8: case OP_MEMORY_BARRIER: case OP_SWITCH:
			return FALSE;
		default:
			break;
		}
	  } }

	switch (ins->opcode) {
	/* constants + moves (incl. STACK_OBJ ICONST: a pure literal-table i32.load) */
	case OP_ICONST: case OP_I8CONST: case OP_R4CONST: case OP_R8CONST:
	case OP_MOVE: case OP_LMOVE: case OP_FMOVE: case OP_RMOVE:
	case OP_MOVE_F_TO_I4: case OP_MOVE_I4_TO_F: case OP_MOVE_F_TO_I8: case OP_MOVE_I8_TO_F:
	/* integer arithmetic/logic/shift — div/rem deliberately ABSENT (they raise) */
	case OP_IADD: case OP_ISUB: case OP_IMUL: case OP_IAND: case OP_IOR: case OP_IXOR:
	case OP_ISHL: case OP_ISHR: case OP_ISHR_UN: case OP_INEG: case OP_INOT:
	case OP_IADD_IMM: case OP_ISUB_IMM: case OP_IMUL_IMM: case OP_IAND_IMM: case OP_IOR_IMM: case OP_IXOR_IMM:
	case OP_ISHL_IMM: case OP_ISHR_IMM: case OP_ISHR_UN_IMM:
	case OP_ADD_IMM: case OP_SUB_IMM: case OP_MUL_IMM: case OP_AND_IMM: case OP_OR_IMM: case OP_XOR_IMM:
	case OP_SHL_IMM: case OP_SHR_IMM: case OP_SHR_UN_IMM:
	case OP_LADD: case OP_LSUB: case OP_LMUL: case OP_LAND: case OP_LOR: case OP_LXOR:
	case OP_LSHL: case OP_LSHR: case OP_LSHR_UN: case OP_LNEG: case OP_LNOT:
	case OP_LADD_IMM: case OP_LSUB_IMM: case OP_LMUL_IMM: case OP_LAND_IMM: case OP_LOR_IMM: case OP_LXOR_IMM:
	case OP_LSHL_IMM: case OP_LSHR_IMM: case OP_LSHR_UN_IMM:
	/* float arithmetic (float div doesn't raise) */
	case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG:
	case OP_RADD: case OP_RSUB: case OP_RMUL: case OP_RDIV: case OP_RNEG:
	case OP_RREM:   /* inline, or fmodf off its range: a C call that cannot reach a GC or write the heap */
	/* conversions */
	case OP_ICONV_TO_I1: case OP_ICONV_TO_U1: case OP_ICONV_TO_I2: case OP_ICONV_TO_U2:
	case OP_ICONV_TO_R4: case OP_ICONV_TO_R8:
	case OP_LCONV_TO_I4: case OP_LCONV_TO_U4: case OP_LCONV_TO_R4: case OP_LCONV_TO_R8:
	case OP_FCONV_TO_R4: case OP_RCONV_TO_R4: case OP_RCONV_TO_R8:
	/* float -> int (saturating trunc): a number, never a managed pointer */
	case OP_RCONV_TO_I4: case OP_FCONV_TO_I4: case OP_RCONV_TO_U4: case OP_FCONV_TO_U4:
	case OP_RCONV_TO_I8: case OP_FCONV_TO_I8: case OP_RCONV_TO_U8: case OP_FCONV_TO_U8:
	case OP_RCONV_TO_I1: case OP_FCONV_TO_I1: case OP_RCONV_TO_U1: case OP_FCONV_TO_U1:
	case OP_RCONV_TO_I2: case OP_FCONV_TO_I2: case OP_RCONV_TO_U2: case OP_FCONV_TO_U2:
	case OP_RCONV_TO_I:  case OP_FCONV_TO_I:
	/* float math + bit intrinsics: likewise pure numbers */
	case OP_ABS: case OP_SQRT: case OP_CEIL: case OP_FLOOR: case OP_TRUNC: case OP_ROUND:
	case OP_ABSF: case OP_SQRTF: case OP_CEILF: case OP_FLOORF: case OP_TRUNCF:
	case OP_FMIN: case OP_FMAX: case OP_RMIN: case OP_RMAX: case OP_FCOPYSIGN: case OP_RCOPYSIGN:
	case OP_LZCNT32: case OP_LZCNT64: case OP_POPCNT32: case OP_POPCNT64: case OP_CTTZ32: case OP_CTTZ64:
	case OP_SEXT_I4: case OP_ZEXT_I4:
	/* compares + setcc + branches (and MONO_WASM_JIT_SELECT's setcc and select: no memory, no allocation) */
	case OP_WASM_JIT_SETCC_BR: case OP_WASM_JIT_SELECT:
	case OP_ICEQ: case OP_ICNEQ: case OP_ICLT: case OP_ICLT_UN: case OP_ICGT: case OP_ICGT_UN:
	case OP_ICLE: case OP_ICLE_UN: case OP_ICGE: case OP_ICGE_UN:
	case OP_LCEQ: case OP_LCGT: case OP_LCGT_UN: case OP_LCLT: case OP_LCLT_UN:
	case OP_FCEQ: case OP_FCNEQ: case OP_FCLT: case OP_FCLT_UN: case OP_FCGT: case OP_FCGT_UN: case OP_FCLE: case OP_FCGE:
	case OP_RCEQ: case OP_RCNEQ: case OP_RCLT: case OP_RCLT_UN: case OP_RCGT: case OP_RCGT_UN: case OP_RCLE: case OP_RCGE:
	case OP_COMPARE: case OP_ICOMPARE: case OP_LCOMPARE: case OP_FCOMPARE: case OP_RCOMPARE:
	case OP_COMPARE_IMM: case OP_ICOMPARE_IMM: case OP_LCOMPARE_IMM:
	case OP_BR:
	case OP_IBEQ: case OP_IBNE_UN: case OP_IBLT: case OP_IBLT_UN: case OP_IBGT: case OP_IBGT_UN:
	case OP_IBLE: case OP_IBLE_UN: case OP_IBGE: case OP_IBGE_UN:
	case OP_LBEQ: case OP_LBNE_UN: case OP_LBLT: case OP_LBLT_UN: case OP_LBGT: case OP_LBGT_UN:
	case OP_LBLE: case OP_LBLE_UN: case OP_LBGE: case OP_LBGE_UN:
	case OP_FBEQ: case OP_FBNE_UN: case OP_FBLT: case OP_FBLT_UN: case OP_FBGT: case OP_FBGT_UN:
	case OP_FBLE: case OP_FBLE_UN: case OP_FBGE: case OP_FBGE_UN:
	case OP_RBEQ: case OP_RBNE_UN: case OP_RBLT: case OP_RBLT_UN: case OP_RBGT: case OP_RBGT_UN:
	case OP_RBLE: case OP_RBLE_UN: case OP_RBGE: case OP_RBGE_UN:
	/* typed memory accesses (null checks are separate explicit COND_EXC instructions) */
	case OP_LOAD_MEMBASE: case OP_LOADI4_MEMBASE: case OP_LOADU4_MEMBASE:
	case OP_LOADI1_MEMBASE: case OP_LOADU1_MEMBASE: case OP_LOADI2_MEMBASE: case OP_LOADU2_MEMBASE:
	case OP_LOADI8_MEMBASE: case OP_LOADR4_MEMBASE: case OP_LOADR8_MEMBASE:
	case OP_STORE_MEMBASE_REG: case OP_STOREI4_MEMBASE_REG: case OP_STOREI1_MEMBASE_REG:
	case OP_STOREI2_MEMBASE_REG: case OP_STOREI8_MEMBASE_REG: case OP_STORER4_MEMBASE_REG: case OP_STORER8_MEMBASE_REG:
	case OP_STORE_MEMBASE_IMM: case OP_STOREI4_MEMBASE_IMM: case OP_STOREI1_MEMBASE_IMM: case OP_STOREI2_MEMBASE_IMM:
	case OP_ATOMIC_STORE_I1: case OP_ATOMIC_STORE_U1:   /* R323b */
	/* R360: the lowered atomics make no call and cannot allocate. wj_ins_clobbers_mem, which otherwise
	 * reuses this list as "does not write memory", tests the loads and RMWs itself first. */
	case OP_ATOMIC_STORE_I2: case OP_ATOMIC_STORE_U2: case OP_ATOMIC_STORE_I4: case OP_ATOMIC_STORE_U4:
	case OP_ATOMIC_STORE_R4: case OP_ATOMIC_STORE_R8:
	case OP_ATOMIC_LOAD_I1: case OP_ATOMIC_LOAD_U1: case OP_ATOMIC_LOAD_I2: case OP_ATOMIC_LOAD_U2:
	case OP_ATOMIC_LOAD_I4: case OP_ATOMIC_LOAD_U4: case OP_ATOMIC_LOAD_R4: case OP_ATOMIC_LOAD_R8:
	case OP_ATOMIC_ADD_I4: case OP_ATOMIC_EXCHANGE_U1: case OP_ATOMIC_EXCHANGE_U2: case OP_ATOMIC_EXCHANGE_I4:
	case OP_ATOMIC_CAS_U1: case OP_ATOMIC_CAS_U2: case OP_ATOMIC_CAS_I4:
	case OP_ATOMIC_STORE_I8: case OP_ATOMIC_STORE_U8:   /* J1c */
	case OP_WASM_JIT_MEMFILL:   /* MONO_WASM_JIT_FILL: a memory.fill, no call (wj_ins_clobbers_mem answers it first) */
	case OP_ATOMIC_LOAD_I8: case OP_ATOMIC_LOAD_U8: case OP_ATOMIC_ADD_I8: case OP_ATOMIC_EXCHANGE_I8: case OP_ATOMIC_CAS_I8:
	case OP_LDADDR:
	case OP_SETRET:
	/* the emitter's no-op set */
	case OP_NOP: case OP_IL_SEQ_POINT: case OP_SEQ_POINT:
	/* OP_NOT_NULL emits nothing (a fact marker, see its emit case), so it can neither reach a GC nor
	 * write memory. It must be listed: this classifier is an inverted whitelist ending in
	 * `default: return TRUE`, and MONO_EMIT_NULL_CHECK now emits an OP_NOT_NULL at every null check.
	 * Left to the default it would make every null check a GC point, forcing a frame slot for every ref
	 * live across one and undoing most of what MONO_WASM_JIT_SLOTLIVE elides. Note OP_CHECK_THIS is
	 * deliberately NOT here -- it really can raise. */
	case OP_NOT_NULL:
	case OP_DUMMY_USE: case OP_NOT_REACHED: case OP_START_HANDLER:
	case OP_GC_LIVENESS_DEF: case OP_GC_LIVENESS_USE:
	case OP_GC_PARAM_SLOT_LIVENESS_DEF: case OP_GC_SPILL_SLOT_LIVENESS_DEF:
		return FALSE;
	default:
		return TRUE;
	}
}

/* Bump a WJC counter only when MONO_WASM_JIT_STATS is on. The counters are atomics, and these sit in
 * the per-instruction emit path where an unconditional atomic is measurable on compile time. */
static void
wj_count (int idx)
{
	if (G_UNLIKELY (mono_wasm_jit_stats))
		mono_wasm_jit_count (idx);
}

/*
 * MONO_WASM_JIT_LCSE — redundant heap-load elimination, scoped to an extended basic block.
 *
 * Two kinds of fact are tracked:
 *   LOAD  : the value of *(base + off), read with a given wasm load opcode, lives in vreg `vreg`.
 *   ALIAS : `from` holds the same value as `to`, so a lookup keyed on `from` can use `to` instead.
 *
 * ALIAS is what makes CHAINED reloads work, and it is the whole reason this is not just a bb-local
 * peephole. For `a.lowerBound.x` reloaded in a ternary arm, eliding the outer load leaves the arm's
 * `.x` load keyed on the elided load's dreg rather than on the cached vreg; without canonicalising
 * through ALIAS the second load misses and only half the redundancy goes away.
 *
 * Deliberately small and linearly scanned: the win is a handful of hot locations per extended block,
 * not a big table, and fixed arrays cost no allocation per bb.
 */
/*
 * LOADs and ALIASes live in SEPARATE arrays, and both evict the OLDEST entry when full rather than
 * refusing the newest. Sharing one 16-entry table let a dense run of scalar moves (mono's call-arg
 * setup and decompose emit them freely) fill it with alias entries before a load could get in, and a
 * full table then dropped adds silently.
 *
 * MEASURED: that was NOT the reason reach was low. With the split in place, WJC_LCSE_EVICT is 0 on the
 * jbox2d bench -- the table is never full -- and reach is 54 hits / 7830 loads = 0.69%. 4633 loads DO
 * get cached, so the entries are being created and then dying before anything matches them. The two
 * structural reasons, both inherent to the EBB scope rather than to any table size:
 *   - the whole table is cleared at every call (wj_ins_is_gcpoint's inverted whitelist is default-TRUE),
 *     and these hot loops are call-dense;
 *   - a merge block has in_count > 1 and therefore starts empty, which is exactly where the reload in
 *     the motivating `a < b ? a : b` shape sits.
 * Fixing reach means a real GVN over the dominator tree with per-field memory dependence (kill only on
 * stores/calls that can write THAT field), not a bigger table. Until then this pass is correct and
 * nearly inert, and the 39-vs-14 heap-load gap against teavm stands unaddressed.
 */
#define WJ_LCSE_LOADS   16
#define WJ_LCSE_ALIASES 16
typedef struct {
	int wop;       /* the EMITTED wasm opcode + alignment, NOT the mono opcode: OP_LOAD_MEMBASE,     */
	int align;     /* OP_LOADI4_MEMBASE and OP_LOADU4_MEMBASE are three keys for one i32.load, so    */
	               /* keying on the mono opcode makes a ref field and an int field at the same       */
	               /* address miss each other. Width and signedness stay distinct because they are   */
	               /* distinct wasm opcodes.                                                          */
	int base;      /* base vreg (already canonical) */
	gint32 off;    /* byte offset */
	int vreg;      /* the vreg that holds the loaded value */
} WjLcseLoad;
typedef struct {
	int from;      /* reads of this vreg may use ... */
	int to;        /* ... this one instead */
} WjLcseAlias;
typedef struct {
	WjLcseLoad ld [WJ_LCSE_LOADS];
	WjLcseAlias al [WJ_LCSE_ALIASES];
	int nld, nal;
} WjLcse;

static int
wj_lcse_canon (WjLcse *t, int v)
{
	int guard;
	if (!t || v < 0)
		return v;
	/* Chains are built by appending and are short; the bound is a hard stop against a cycle, not an
	 * expected depth. */
	for (guard = 0; guard < WJ_LCSE_ALIASES; ++guard) {
		int i, next = -1;
		for (i = 0; i < t->nal; ++i)
			if (t->al [i].from == v) { next = t->al [i].to; break; }
		if (next < 0 || next == v)
			break;
		v = next;
	}
	return v;
}

/*
 * Drop every fact invalidated by a write to V's storage. Called on every def BEFORE the defining
 * instruction is lowered, so the instruction's own sources still resolve against the old state.
 *
 * Invalidation is by STORAGE, not by vreg number. Under MONO_WASM_JIT_COALESCE several vregs share one
 * wasm local, so defining any of them overwrites the cached value of all of them -- and the coalescing
 * liveness cannot have accounted for that, because LCSE's read of a cached vreg is created during
 * EMISSION, after the IR-derived liveness that chose the sharing has already run. Comparing li[] closes
 * that gap exactly, and cannot over-kill: each valtype group owns a disjoint range of local indices, so
 * two vregs share a local only if they really do share storage.
 */
static void
wj_lcse_kill (WjLcse *t, const int *li, int nvreg, int v)
{
	int i, k, lv;
	if (!t || v < 0)
		return;
	lv = (li && v < nvreg) ? li [v] : -1;
#define WJ_LCSE_DEAD(x) ((x) == v || (lv >= 0 && (x) >= 0 && (x) < nvreg && li [(x)] == lv))
	for (i = 0, k = 0; i < t->nld; ++i)
		if (!WJ_LCSE_DEAD (t->ld [i].base) && !WJ_LCSE_DEAD (t->ld [i].vreg))
			t->ld [k++] = t->ld [i];
	t->nld = k;
	for (i = 0, k = 0; i < t->nal; ++i)
		if (!WJ_LCSE_DEAD (t->al [i].from) && !WJ_LCSE_DEAD (t->al [i].to))
			t->al [k++] = t->al [i];
	t->nal = k;
#undef WJ_LCSE_DEAD
}

static void
wj_lcse_add_load (WjLcse *t, int wop, int align, int base, gint32 off, int vreg)
{
	/* base == vreg would be self-referential: `t = load(t, off)` redefines its own base, and caching
	 * (t,off) -> t would then hand out the loaded value as if it were the address. */
	if (!t || base < 0 || vreg < 0 || base == vreg)
		return;
	if (t->nld >= WJ_LCSE_LOADS) {
		memmove (&t->ld [0], &t->ld [1], sizeof (t->ld [0]) * (WJ_LCSE_LOADS - 1));
		t->nld = WJ_LCSE_LOADS - 1;
	}
	t->ld [t->nld].wop = wop;
	t->ld [t->nld].align = align;
	t->ld [t->nld].base = base;
	t->ld [t->nld].off = off;
	t->ld [t->nld].vreg = vreg;
	t->nld++;
}

static void
wj_lcse_add_alias (WjLcse *t, int from, int to)
{
	if (!t || from < 0 || to < 0 || from == to)
		return;
	if (t->nal >= WJ_LCSE_ALIASES) {
		memmove (&t->al [0], &t->al [1], sizeof (t->al [0]) * (WJ_LCSE_ALIASES - 1));
		t->nal = WJ_LCSE_ALIASES - 1;
	}
	t->al [t->nal].from = from;
	t->al [t->nal].to = to;
	t->nal++;
}

static int
wj_lcse_find (WjLcse *t, int wop, int align, int base, gint32 off)
{
	int i;
	if (!t)
		return -1;
	for (i = 0; i < t->nld; ++i)
		if (t->ld [i].wop == wop && t->ld [i].align == align && t->ld [i].base == base && t->ld [i].off == off)
			return t->ld [i].vreg;
	return -1;
}

/* R360: the atomics the emitter lowers, other than stores (MONO_IS_STORE_MEMBASE already covers those) */
static gboolean
wj_ins_is_atomic_rmw_or_load (MonoInst *ins)
{
	switch (ins->opcode) {
	case OP_ATOMIC_LOAD_I1: case OP_ATOMIC_LOAD_U1: case OP_ATOMIC_LOAD_I2: case OP_ATOMIC_LOAD_U2:
	case OP_ATOMIC_LOAD_I4: case OP_ATOMIC_LOAD_U4: case OP_ATOMIC_LOAD_R4: case OP_ATOMIC_LOAD_R8:
	case OP_ATOMIC_ADD_I4: case OP_ATOMIC_EXCHANGE_U1: case OP_ATOMIC_EXCHANGE_U2: case OP_ATOMIC_EXCHANGE_I4:
	case OP_ATOMIC_CAS_U1: case OP_ATOMIC_CAS_U2: case OP_ATOMIC_CAS_I4:
	case OP_ATOMIC_LOAD_I8: case OP_ATOMIC_LOAD_U8: case OP_ATOMIC_ADD_I8: case OP_ATOMIC_EXCHANGE_I8: case OP_ATOMIC_CAS_I8:   /* J1c */
		return TRUE;
	default:
		return FALSE;
	}
}

/* Could this instruction change memory that a cached load already read? */
static gboolean
wj_ins_clobbers_mem (MonoInst *ins)
{
	/* Stores write it; OP_LDADDR hands its address to code we cannot see. */
	if (MONO_IS_STORE_MEMBASE (ins) || ins->opcode == OP_LDADDR)
		return TRUE;
	/* R360: an atomic RMW writes memory, and an atomic LOAD is an acquire that a load cached before it must
	 * not satisfy. Both are in the GC-point classifier's FALSE set (they cannot reach the collector), so they
	 * have to be answered here, before the fallback below. */
	if (wj_ins_is_atomic_rmw_or_load (ins))
		return TRUE;
	/* MONO_WASM_JIT_FILL's memory.fill writes a range: in the GC-point classifier's FALSE set (no call), so answered here */
	if (ins->opcode == OP_WASM_JIT_MEMFILL)
		return TRUE;
	/* A raise never returns, so nothing later in this method observes anything it did. Decided here
	 * rather than by asking wj_ins_is_gcpoint with clause_free=TRUE, because that answer is gated on
	 * MONO_WASM_JIT_RAISE_NOGC — which is about GC visibility, not memory effects — and LCSE's
	 * effectiveness should not depend on an unrelated flag. Null checks are the commonest instruction
	 * between a load and its reload, so getting this wrong costs the entire optimisation. */
	if (MONO_IS_COND_EXC (ins) || ins->opcode == OP_THROW || ins->opcode == OP_RETHROW)
		return FALSE;
	/* A barrier orders accesses: a load cached before it must not satisfy one after it. Answered here so that
	 * MONO_WASM_JIT_GCP_PURE, which takes it out of the GC-point set, does not also take it out of this one. */
	if (ins->opcode == OP_MEMORY_BARRIER)
		return TRUE;
	/* Otherwise reuse the GC-point classifier's inverted whitelist: its FALSE set is exactly the
	 * constants/moves/arithmetic/conversion/compare/branch/load family. Anything it does not recognise —
	 * every call included — clears the table, i.e. an unknown opcode costs optimisation, never
	 * correctness. */
	return wj_ins_is_gcpoint (ins, FALSE);
}

/* Upper bound on distinct direct-call helper imports per module. The emitter has ~25 distinct helper
 * symbols; 32 leaves headroom without making the per-compile context meaningfully bigger. */
/* Was 32, sized for the emitter's ~25 distinct runtime helpers. AOT_IMPORTS makes inline-AOT CALLEES intern
 * into the same array, and a callee set is per-method and unbounded, so 32 would have let a call-heavy method
 * spend every slot on callees and push the real helpers back onto call_indirect (interning is first-use order,
 * so it is the LATE user that loses). Raised, but deliberately not huge: each declared import costs ~10 bytes
 * of module and the median body is ~500 B, so an unbounded cap trades a per-call win for module bloat across
 * ~29k modules. Overflow still degrades to call_indirect rather than failing the compile. */
/* Sized for the batch case, where ALL members share one array: a batch of 8 members each interning ~10
 * distinct (table_index, type_idx) pairs needs far more than one method does on its own. Note the pairs do not
 * collapse across members even for the same helper, because a member's type_idx is relative to its own type
 * block -- correct, but duplicative. Overflow still degrades to call_indirect rather than failing the compile. */
/* Storage cap. The EFFECTIVE cap is the runtime knob below, so the two can be A/B'd in one binary — which
 * matters because this number turned out to be load-bearing rather than a formality: Round 99 (AOT_IMPORTS)
 * started interning inline-AOT CALLEES into the same array, so the old 64 became a binding limit and any method
 * past it silently reverted every further direct call to `i32.const <idx>; call_indirect`. */
#define WJ_MAX_HELPER_IMPORTS 512

/* Per-compile vreg access context: non-reference vregs live in wasm locals (li[]); reference vregs
 * (refslot[vreg] >= 0) live in the GC-scanned ref shadow stack at refbase + slot*4. refbase/rtmp are
 * wasm i32 locals (the frame base address + a scratch for ref stores). refslot is NULL when the ref
 * shadow stack is disabled (offline dump), so refs fall back to locals. */
typedef struct {
	int *li;
	int nvreg;
	int *refslot;
	/* MONO_WASM_JIT_REF_WT: per-vreg write-through flag. When set, the wasm local li[vreg] is the
	 * value HOME (reads are a plain local.get) and the frame slot is only a def-mirrored pin copy
	 * (every wasm_st also stores to the slot). NULL / unset = slot-homed (pre-WT behaviour, and the
	 * addrslot==-2 sentinels whose slot address escapes to callees). */
	guint8 *ref_wt;
	int refbase;   /* wasm local: ref-frame base address */
	int rtmp;      /* wasm local: scratch i32 for ref stores */
	int lazy_frame;       /* 0 eager; 1 absent until the first effective returning GC point; 2 cold-only:
	                       * materialised solely inside raise/poll taken arms (MONO_WASM_JIT_LAZY_COLD) */
	int frame_active;     /* wasm i32 local: lazy frame has been materialized */
	/* MONO_WASM_JIT_PIN_COLD: per-vreg, the slotted write-through refs only COLD GC points observe (their stores
	 * sit before those points, wj_pin_cold_plan); a def stores the local only. NULL = every slotted ref mirrors at
	 * its def. */
	guint8 *pin_cold;
	/* OP_LDADDR support: address-taken SCALAR locals live in the per-thread addressable-locals frame
	 * (linear memory) instead of a wasm local, so their address can be passed to callees. addrslot[vreg]
	 * is the byte offset into that frame (>=0 if the vreg is such a local, else -1); addrbase is the wasm
	 * i32 local holding the frame base; vt[] gives each vreg's wasm valtype (for the load/store width);
	 * addr_tmp[g] is a per-type-group scratch local used to reorder [value]->[addr,value] for the store. */
	int *addrslot;
	/* For an address-taken SUB-WORD local, the declared managed width+signedness so wasm_addr_ld reads it
	 * back correctly after a NARROW callee write (1=load8_s, 2=load8_u, 3=load16_s, 4=load16_u; 0=full). A
	 * callee given &local writes only the managed type's size; the slot's upper bytes keep their stale value
	 * (addr_enter zero, or the JIT's last full store), so a plain i32.load would mis-read a signed sub-word
	 * (e.g. a -1 short reads as 0x0000FFFF). A width-correct narrow load reads only the live low bytes. */
	signed char *addr_ldkind;
	int addrbase;
	WasmValtype *vt;
	int addr_tmp [4];
	/* MONO_WASM_JIT_STOREGUARD debug assert: when storeguard != 0, every ref-shadow-stack / addr-frame
	 * store is preceded by a call_indirect to mono_wasm_jit_check_store(addr, kind) (functype index
	 * check_ti = (i32,i32)->void) that traps if the target is outside this thread's arena. */
	int storeguard;
	int objguard;     /* MONO_WASM_JIT_OBJGUARD: validate the object base of ref-field stores (check_store kind=2) */
	int check_ti;
	/* The helper-import array used to live here, filled during emission. It does not any more: a call to a
	 * fixed table index leaves a relocation and the assembler assigns the slots (wj_asm_intern_import),
	 * because a member cannot know its own module's final import count while it is still being written. */
} WjCtx;

/*
 * GAP-LEDGER ORIGIN TAGS (MONO_WASM_JIT_ORIGIN; see WasmOrigins in wasm-encoder.h).
 *
 * Every byte of a body is attributed to one tag: an emitter construct below WASM_ORIGIN_OP_BASE, or
 * WASM_ORIGIN_OP_BASE + the mono opcode of the instruction being lowered. The emit loop sets the opcode tag
 * at each instruction; a construct pushes its tag and pops back to it. A construct nobody tagged therefore
 * lands under the instruction that triggered it -- still attributable, just coarser. Names are printed once
 * at init (WASM_JIT_ORIGIN_TAG lines), so the reader never hard-codes the numbering.
 */
#define WJO_TAG_LIST(X) \
	X(UNKNOWN) X(PROLOGUE) X(FRAME) X(IC_PROLOGUE) X(EH_PUSH) X(DISPATCH) X(BB_ILOFS) X(SLOTZERO) \
	X(ENSURE_FRAME) X(PIN) X(ADDR_ST) X(ADDR_LD) X(REF_LD) X(EXIT) X(EH_POP) X(THROW_SITES) X(LANDING) \
	X(EPILOGUE) X(RETURN) X(BB_FALL) X(VCALL_PIC) X(AOT_IC) X(HELPER_CALL) X(DYN_CALL) X(METHOD_CALL) X(SP_SYNC)
enum {
#define WJO_X(n) WJO_##n,
	WJO_TAG_LIST (WJO_X)
#undef WJO_X
	WJO_NTAGS
};

/* An accepted inlinee's IL range, recorded by inline_method (method-to-ir.c) under MONO_WASM_JIT_ORIGIN so the
 * emitter can tell which method an instruction's cil_code points into. Mempool-allocated, newest first. */
typedef struct _WjOriginInl {
	struct _WjOriginInl *next;
	const guint8        *code;
	guint32              size;
	char                *name;   /* mempool */
	guint16              idx;    /* meth index in this function's table, assigned by the emitter */
} WjOriginInl;

void
mono_wasm_jit_origin_note_inline (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodHeader *cheader)
{
	WjOriginInl *e, *it;
	char *nm;
	if (!cheader || !cheader->code)
		return;
	for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next)
		if (it->code == cheader->code)
			return;   /* inlined twice: one range, one entry */
	e = (WjOriginInl *) mono_mempool_alloc0 (cfg->mempool, sizeof (WjOriginInl));
	e->code = cheader->code;
	e->size = cheader->code_size;
	/* The signature was parsed to inline it, so naming it resolves nothing new; diagnostic knob only. Under S2
	 * alone the range is all that is needed, and the name stays NULL (every reader takes NULL as "?"). */
	{ extern int mono_wasm_jit_origin;
	  if (mono_wasm_jit_origin) {
		nm = mono_method_get_full_name (cmethod);
		e->name = mono_mempool_strdup (cfg->mempool, nm ? nm : "?");
		g_free (nm);
	  } }
	e->next = (WjOriginInl *) cfg->wasm_origin_inl;
	cfg->wasm_origin_inl = e;
}

/* R516: an accepted inlinee, ALWAYS recorded (mempool, newest first), so the stack walk can report a frame for each
 * method the emitted code is running inside of (exceptions-wasm-stackwalk.inc). `parent_code` is the IL buffer the
 * call site is in (the root's header code, or another inlinee's), `call_il` the call's offset in it. Keyed by IL code
 * pointer like WjOriginInl: a callee inlined twice keeps its FIRST call site, so the caller's line can be the other
 * site's -- the frames themselves are right. */
typedef struct _WjSwInlRec {
	struct _WjSwInlRec *next;
	MonoMethod          *method;
	const guint8        *code;
	guint32              size;
	const guint8        *parent_code;
	gint32               call_il;
} WjSwInlRec;

void
mono_wasm_jit_sw_note_inline (MonoCompile *cfg, MonoMethod *cmethod, MonoMethodHeader *cheader, const guint8 *parent_code,
                              const guint8 *call_ip)
{
	WjSwInlRec *e, *it;
	if (!cheader || !cheader->code)
		return;
	for (it = (WjSwInlRec *) cfg->wasm_sw_inl; it; it = it->next)
		if (it->code == cheader->code)
			return;
	e = (WjSwInlRec *) mono_mempool_alloc0 (cfg->mempool, sizeof (WjSwInlRec));
	e->method = cmethod;
	e->code = cheader->code;
	e->size = cheader->code_size;
	e->parent_code = parent_code;
	e->call_il = (parent_code && call_ip && call_ip >= parent_code) ? (gint32) (call_ip - parent_code) : -1;
	e->next = (WjSwInlRec *) cfg->wasm_sw_inl;
	cfg->wasm_sw_inl = e;
}

/* The emitted form of the list above, kept with the body (WjBody.sw_inl) and handed to the stack walk's module
 * record: entry k (1..n) is site tag inl == k; parent 0 = the method itself. */
typedef MonoWasmSwInl WjSwInl;   /* mini-runtime.h: the stack walk reads it */

/* Per compile: the inlinees sorted by IL start, for the per-instruction tag lookup (a tier-2 body can carry ~1,500). */
typedef struct {
	const guint8 *code;
	guint32       size;
	guint16       idx;
} WjSwRange;

static void
wj_sw_sites_free (WasmSites **sites, int n)
{
	int i;
	if (!sites)
		return;
	for (i = 0; i < n; ++i)
		wasm_sites_free (sites [i]);
	g_free (sites);
}

static int
wj_sw_range_cmp (const void *a, const void *b)
{
	const guint8 *x = ((const WjSwRange *) a)->code, *y = ((const WjSwRange *) b)->code;
	return x < y ? -1 : x > y ? 1 : 0;
}

static WjSwInl *
wj_sw_inl_freeze (MonoCompile *cfg, WjSwRange **out_ranges, int *out_n)
{
	WjSwInlRec *it;
	WjSwInl *t;
	WjSwRange *r;
	int n = 0, k, i;
	for (it = (WjSwInlRec *) cfg->wasm_sw_inl; it; it = it->next)
		n++;
	*out_n = n;
	*out_ranges = NULL;
	if (!n)
		return NULL;
	t = g_new0 (WjSwInl, n + 1);   /* [0] = the method itself, unused */
	r = g_new0 (WjSwRange, n);
	k = n;
	for (it = (WjSwInlRec *) cfg->wasm_sw_inl; it; it = it->next) {
		--k;   /* newest first: number in inlining order, so a parent precedes its children */
		r [k].code = it->code;
		r [k].size = it->size;
		r [k].idx = (guint16) (k + 1);
		t [k + 1].method = it->method;
		t [k + 1].call_il = it->call_il;
	}
	for (i = 0; i < n; ++i) {
		/* the parent: the inlinee whose IL holds the call site, else the method itself */
		WjSwInlRec *rec = NULL;
		int j;
		for (it = (WjSwInlRec *) cfg->wasm_sw_inl; it; it = it->next)
			if (it->code == r [i].code) {
				rec = it;
				break;
			}
		t [i + 1].parent = 0;
		for (j = 0; rec && j < n; ++j)
			if (r [j].code == rec->parent_code && j != i) {
				t [i + 1].parent = r [j].idx;
				break;
			}
	}
	qsort (r, (size_t) n, sizeof (WjSwRange), wj_sw_range_cmp);
	*out_ranges = r;
	return t;
}

/* Base64 of DATA into OUT (4 bytes for every 3, rounded up, and a terminator); returns its length. */
static guint32
wj_base64 (char *out, const guint8 *data, guint32 n)
{
	static const char tab [] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	guint32 i, o = 0;
	for (i = 0; i + 2 < n; i += 3) {
		guint32 v = (data [i] << 16) | (data [i + 1] << 8) | data [i + 2];
		out [o++] = tab [(v >> 18) & 63]; out [o++] = tab [(v >> 12) & 63];
		out [o++] = tab [(v >> 6) & 63];  out [o++] = tab [v & 63];
	}
	if (i < n) {
		guint32 v = data [i] << 16;
		if (i + 1 < n) v |= data [i + 1] << 8;
		out [o++] = tab [(v >> 18) & 63]; out [o++] = tab [(v >> 12) & 63];
		out [o++] = (i + 1 < n) ? tab [(v >> 6) & 63] : '=';
		out [o++] = '=';
	}
	out [o] = 0;
	return o;
}

/* MONO_WASM_JIT_CAPTURE: print one emitted module, base64, in self-describing lines (threads interleave):
 *   WASM_JIT_CAPTURE_BEGIN <id> <kind> <len> <name>   then   WASM_JIT_CAPTURE <id> <seq> <b64>   then   ..._END <id>
 * so the ledger can recompile exactly the bytes this run executed. Tab-separated; the name is last (it has spaces). */
void
mono_wasm_jit_capture_module (const char *kind, const char *name, const guint8 *data, guint32 len)
{
	static gint32 next_id;
	enum { CHUNK = 49152 };   /* input bytes per line -> 64 KiB of base64 */
	char *line = (char *) g_malloc (CHUNK / 3 * 4 + 8);
	gint32 id = mono_atomic_inc_i32 (&next_id);
	guint32 off, seq = 0;
	printf ("WASM_JIT_CAPTURE_BEGIN\t%d\t%s\t%u\t%s\n", id, kind, len, name ? name : "?");
	for (off = 0; off < len; off += CHUNK, ++seq) {
		wj_base64 (line, data + off, MIN ((guint32) CHUNK, len - off));
		printf ("WASM_JIT_CAPTURE\t%d\t%u\t%s\n", id, seq, line);
	}
	printf ("WASM_JIT_CAPTURE_END\t%d\n", id);
	g_free (line);
}

/* Tag the body with `ins`: its opcode, and the method/IL offset/IL opcode its cil_code points into. An
 * instruction with no cil_code keeps the previous method and IL offset (later passes create such). */
static void
wj_origin_ins (WasmBuf *b, MonoCompile *cfg, MonoInst *ins)
{
	WasmOrigins *o = b->origins;
	guint16 meth = o ? o->cur.meth : 0, ilop = o ? o->cur.ilop : 0xFFFF;
	gint32 il = o ? o->cur.il : -1;
	const guint8 *ip;
	if (!o)
		return;
	ip = ins->cil_code;
	if (ip) {
		if (cfg->header && ip >= cfg->header->code && ip < cfg->header->code + cfg->header->code_size) {
			meth = 0; il = (gint32) (ip - cfg->header->code);
		} else {
			WjOriginInl *it;
			meth = 0xFFFF; il = -1;
			for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next)
				if (ip >= it->code && ip < it->code + it->size) { meth = it->idx; il = (gint32) (ip - it->code); break; }
		}
		if (il >= 0)
			ilop = (*ip == 0xFE) ? (guint16) (0xFE00 | ip [1]) : *ip;
		else
			ilop = 0xFFFF;
	}
	wasm_origin_set (b, (guint16) (WASM_ORIGIN_OP_BASE + ins->opcode), meth, il, ilop);
}

/* R516: tag the body with `ins`'s (inline index, IL offset) for the call sites it emits (wasm_site_set). An
 * instruction with no cil_code keeps the previous tag. */
static void
wj_sw_tag_ins (WasmBuf *b, MonoCompile *cfg, MonoInst *ins, const WjSwRange *r, int nr)
{
	const guint8 *ip = ins->cil_code;
	int lo = 0, hi = nr - 1;
	if (!ip)
		return;
	if (cfg->header && ip >= cfg->header->code && ip < cfg->header->code + cfg->header->code_size) {
		wasm_site_set (b, 0, (gint32) (ip - cfg->header->code));
		return;
	}
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (ip < r [mid].code)
			hi = mid - 1;
		else if (ip >= r [mid].code + r [mid].size)
			lo = mid + 1;
		else {
			wasm_site_set (b, r [mid].idx, (gint32) (ip - r [mid].code));
			return;
		}
	}
	wasm_site_set (b, 0, -1);
}

/* Number the inlinees (1..n) and hand their names to the body. Called once, before the emit loop. */
static void
wj_origin_methods (WasmBuf *b, MonoCompile *cfg)
{
	WjOriginInl *it;
	guint32 n = 1, k;
	char **names;
	if (!b->origins)
		return;
	for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next)
		n++;
	names = g_new0 (char *, n);
	k = n;
	for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next) {
		--k;   /* the list is newest first; number in inlining order */
		it->idx = (guint16) k;
		names [k] = g_strdup (it->name ? it->name : "?");
	}
	wasm_origins_set_methods (b, names, n);
}

/* --- MONO_WASM_JIT_S4C: the redundant-load census (plan2x S4, wave 0) ----------------------------------
 *
 * A DRY RUN of an alias-aware load CSE + LICM over the IR the emitter is about to lower. Nothing is changed; each
 * load gets a verdict and the per-(origin method, IL offset, opcode) totals are printed:
 *   WASM_JIT_HGVN <tier> <method> <il> <op> <loads> <removable> <hoistable> <class mask>
 * removable = the same (opcode, base, offset) is already available on every path into it within the extended basic
 *   block (single-predecessor chains, as LCSE), under these kills:
 *     a def of the base or of the cached value;
 *     a store to an OBJECT base kills the same byte range on any object base and every derived-base entry;
 *     a store through anything else (an interior pointer, a byref, a computed address) kills every non-invariant;
 *     a call, an atomic, a barrier, an LDADDR or any other memory effect kills every non-invariant;
 *   INVARIANT entries -- offset 0 of an object (its vtable), anything read off a vtable or the klass it names, an
 *   array's or a string's length -- survive everything but a redefinition of their base.
 * hoistable = in a natural loop (mono's own, MONO_COMP_LOOPS), the base is not defined in the loop, and the loop
 *   holds nothing that could kill the entry under the same rules.
 * class mask: 1 field (object base), 2 invariant, 4 static (constant base), 8 derived base.
 * The census over-counts nothing it cannot prove from the IR, and is still only a bound: a removable load whose
 * value V8 keeps in a register costs only its latency, and the join prices each row by the ledger's cycles. */
static int
wj_s4_size (int op)
{
	switch (op) {
	case OP_LOADI1_MEMBASE: case OP_LOADU1_MEMBASE: return 1;
	case OP_LOADI2_MEMBASE: case OP_LOADU2_MEMBASE: return 2;
	case OP_LOADI8_MEMBASE: case OP_LOADR8_MEMBASE: return 8;
	case OP_LOAD_MEMBASE: case OP_LOADI4_MEMBASE: case OP_LOADU4_MEMBASE: case OP_LOADR4_MEMBASE: return 4;
	case OP_STOREI1_MEMBASE_REG: case OP_STOREI1_MEMBASE_IMM: return 1;
	case OP_STOREI2_MEMBASE_REG: case OP_STOREI2_MEMBASE_IMM: return 2;
	case OP_STOREI8_MEMBASE_REG: case OP_STORER8_MEMBASE_REG: return 8;
	default: return 4;
	}
}
static gboolean
wj_s4_is_load (int op)
{
	switch (op) {
	case OP_LOAD_MEMBASE: case OP_LOADI4_MEMBASE: case OP_LOADU4_MEMBASE: case OP_LOADI1_MEMBASE: case OP_LOADU1_MEMBASE:
	case OP_LOADI2_MEMBASE: case OP_LOADU2_MEMBASE: case OP_LOADI8_MEMBASE: case OP_LOADR4_MEMBASE: case OP_LOADR8_MEMBASE:
		return TRUE;
	default:
		return FALSE;
	}
}
enum { WJ_S4_UNK = 0, WJ_S4_OBJ = 1, WJ_S4_VT = 2, WJ_S4_KLASS = 3, WJ_S4_CONST = 4 };
/* ck: the base is a constant-address vreg keyed by its value cv (S4 & 8), so another vreg holding the same constant
 * matches the entry; set only for a vreg with exactly one def, a PCONST / ICONST, that is not a variable. */
typedef struct { gint32 op, base, off, val; guint8 inv, cls, ck; gssize cv; } WjS4Ent;
#define WJ_S4_ENTS 64
typedef struct { int n; WjS4Ent e [WJ_S4_ENTS]; } WjS4Tab;
/* What a finished block leaves: a table cut off after its entries. A whole one for each of a generated method's 23,000
 * blocks was a 36 MB allocation, which ended a process that had no such hole left. */
static WjS4Tab *
wj_s4_tab_keep (MonoCompile *cfg, const WjS4Tab *t)
{
	static WjS4Tab none;
	gsize bytes = G_STRUCT_OFFSET (WjS4Tab, e) + (gsize) t->n * sizeof (WjS4Ent);
	WjS4Tab *k;
	if (!t->n)
		return &none;
	k = (WjS4Tab *) mono_mempool_alloc (cfg->mempool, (guint) bytes);
	memcpy (k, t, bytes);
	return k;
}
static void
wj_s4_tab_load (WjS4Tab *t, const WjS4Tab *k)
{
	memcpy (t, k, G_STRUCT_OFFSET (WjS4Tab, e) + (gsize) k->n * sizeof (WjS4Ent));
}
typedef struct { const char *meth; gint32 il; gint32 op; gint32 n, rem, hoist; guint8 mask; } WjS4Row;
typedef struct { gint32 base, off, sz; guint8 cls, kind; } WjS4St;
#define WJ_S4_LSTORES 64
typedef struct { guint8 *def; gboolean clob; int nst, nblocks; MonoBasicBlock *h; WjS4St st [WJ_S4_LSTORES]; } WjS4Loop;

static guint8
wj_s4_entcls (const guint8 *cls, int base, gint32 off)
{
	return cls [base] == WJ_S4_OBJ ? 1 : (cls [base] == WJ_S4_VT || cls [base] == WJ_S4_KLASS) ? 2 : cls [base] == WJ_S4_CONST ? 4 : 8;
}
static gboolean
wj_s4_invariant (const guint8 *cls, int base, gint32 off)
{
	if (cls [base] == WJ_S4_VT || cls [base] == WJ_S4_KLASS)
		return TRUE;
	/* Offset 0 only. A string's length and an array's max_length were listed here too, but an OBJ base is not known to
	 * be a string or an array, and on wasm32 those offsets (8, 12) are any object's first instance fields -- which then
	 * survived stores and calls -- unsound, so the census figures in R383 are upper bounds because of it. (R389 blamed
	 * the applying pass's boot fault on this; R393 showed it was not the cause, and R433 found it: S4 ran after local
	 * coalescing.) */
	if (cls [base] == WJ_S4_OBJ && off == MONO_STRUCT_OFFSET (MonoObject, vtable))
		return TRUE;
	return FALSE;
}
/* MONO_WASM_JIT_S4 & 16 (G2, findings M48): the value kind an access moves. A managed object's field has one type, so a store of
 * one kind cannot change a load of another kind from the same object and offset: a float stored to Vec2.x (+0xc) leaves a
 * cached ref load of AABB.lowerBound (+0xc) alone. Refs and 4-byte integers share opcodes on wasm32 and so share a kind;
 * 0 = unknown, aliases everything. Type punning through Unsafe.As on an object base, or an explicit-layout class whose
 * overlapping fields differ in kind, breaks the premise: Java cannot express either, and the caller keeps the rule out of
 * CoreLib methods, where both live. */
static int
wj_s4_kind (int op)
{
	switch (op) {
	case OP_LOADR4_MEMBASE: case OP_STORER4_MEMBASE_REG:
		return 1;
	case OP_LOADR8_MEMBASE: case OP_STORER8_MEMBASE_REG:
		return 2;
	case OP_LOADI8_MEMBASE: case OP_STOREI8_MEMBASE_REG: case OP_STOREI8_MEMBASE_IMM:
		return 3;
	case OP_LOAD_MEMBASE: case OP_LOADI4_MEMBASE: case OP_LOADU4_MEMBASE:
	case OP_STORE_MEMBASE_REG: case OP_STORE_MEMBASE_IMM: case OP_STOREI4_MEMBASE_REG: case OP_STOREI4_MEMBASE_IMM:
		return 4;
	case OP_LOADI1_MEMBASE: case OP_LOADU1_MEMBASE: case OP_LOADI2_MEMBASE: case OP_LOADU2_MEMBASE:
	case OP_STOREI1_MEMBASE_REG: case OP_STOREI1_MEMBASE_IMM: case OP_STOREI2_MEMBASE_REG: case OP_STOREI2_MEMBASE_IMM:
		return 5;
	default:
		return 0;
	}
}
static void
wj_s4_kill_store (WjS4Tab *t, const guint8 *cls, int base, gint32 off, int sz, gboolean keyed, gboolean sck, gssize scv, int skind)
{
	int i, j = 0;
	gboolean objbase = cls [base] == WJ_S4_OBJ, constbase = cls [base] == WJ_S4_CONST;
	for (i = 0; i < t->n; ++i) {
		WjS4Ent *e = &t->e [i];
		gboolean kill;
		if (e->inv)
			kill = FALSE;
		else if (e->cls == 8)
			kill = TRUE;                                   /* a derived-base entry can alias anything */
		else if (!objbase && !constbase)
			kill = TRUE;                                   /* a store through a derived pointer can hit any field */
		else if (objbase)
			kill = e->cls == 1 && e->off < off + sz && off < e->off + wj_s4_size (e->op) &&
				(!skind || !wj_s4_kind (e->op) || skind == wj_s4_kind (e->op));   /* skind: S4 & 16 */
		else if (!keyed)
			kill = e->cls == 4 && e->base == base && e->off < off + sz && off < e->off + wj_s4_size (e->op);
		else if (sck && e->ck)   /* S4 & 8: both addresses are known; kill on overlap of the absolute ranges */
			kill = e->cls == 4 && e->cv + e->off < scv + off + sz && scv + off < e->cv + e->off + wj_s4_size (e->op);
		else
			kill = e->cls == 4;   /* S4 & 8 with an unknown constant on either side: any constant address may alias */
		if (!kill)
			t->e [j++] = *e;
	}
	t->n = j;
}
static void
wj_s4_kill_all (WjS4Tab *t)
{
	int i, j = 0;
	for (i = 0; i < t->n; ++i)
		if (t->e [i].inv)
			t->e [j++] = t->e [i];
	t->n = j;
}
static void
wj_s4_kill_vreg (WjS4Tab *t, int v)
{
	int i, j = 0;
	for (i = 0; i < t->n; ++i)
		if (t->e [i].base != v && t->e [i].val != v)
			t->e [j++] = t->e [i];
	t->n = j;
}
static gboolean
wj_s4_is_call (MonoInst *ins)
{
	return MONO_IS_CALL (ins);
}

/* MONO_WASM_JIT_S4 & 128: cold-edge compensation. A join whose predecessors are hot blocks plus COLD ones (one successor,
 * marked cold: a guarded inline's fallback, whose call killed the table) starts from the entries every hot predecessor holds.
 * One a cold predecessor lacks is PENDING (its val is WJ_S4_PEND (index)) until a later load hits it; the first hit
 * materializes it: a fresh vreg M, `M = move <hot value>` at the end of each hot predecessor and `M = load [base + off]` at
 * the end of each cold one, so M holds the load on every path into the join, and the hit becomes a move from M.
 * The reload is never null-checked and may run where the base was never defined (then its wasm local holds 0 or an earlier
 * value of the same vreg): it is admitted only for an OBJ or CONST base at an offset below 4096, so it reads mapped linear
 * memory whatever the base holds, and a garbage value in a ref vreg is harmless to the conservative shadow-stack scan. A hit
 * reads it only where the hit's own base is that vreg's current value, which is the value the reload used; the hit's null
 * check is a separate instruction and stays. Entries matched through another vreg (S4 & 8's constant keys) are not admitted. */
typedef struct { gint32 op, base, off, hval, m; MonoBasicBlock *j; } WjS4Comp;
#define WJ_S4_PEND(i)      (-(i) - 2)
#define WJ_S4_IS_PEND(v)   ((v) <= -2)
#define WJ_S4_PIDX(v)      (-(v) - 2)
#define WJ_S4_COMP_MAX     2048

static gboolean
wj_s4_cold_pred (MonoBasicBlock *pb, MonoBasicBlock *j)
{
	return pb && pb->out_count == 1 && pb->out_bb [0] == j && (pb->wasm_cold || pb->wasm_cha_fb || pb->wasm_cold_tail) &&
		pb->region == j->region && !(pb->flags & BB_EXCEPTION_HANDLER);
}

static gboolean
wj_s4_comp_ok (const guint8 *cls, const WjS4Ent *e)
{
	if (e->off < 0 || e->off >= 4096 || e->cls == 8 || e->ck)
		return FALSE;
	if (cls [e->base] != WJ_S4_OBJ && cls [e->base] != WJ_S4_CONST)
		return FALSE;
	switch (e->op) {
	case OP_LOAD_MEMBASE: case OP_LOADI4_MEMBASE: case OP_LOADU4_MEMBASE:
	case OP_LOADI1_MEMBASE: case OP_LOADU1_MEMBASE: case OP_LOADI2_MEMBASE: case OP_LOADU2_MEMBASE:
		return TRUE;   /* i32 results: M is an ireg (ref, mp or scalar like the hot value) */
	default:
		return FALSE;
	}
}

/* one link: c's hot value is HV (already a real vreg) */
static void
wj_s4_comp_mat1 (MonoCompile *cfg, WjS4Comp *c, int hv, int ty)
{
	MonoBasicBlock *j = c->j;
	int p, q, m = vreg_is_ref (cfg, hv) ? alloc_ireg_ref (cfg) : vreg_is_mp (cfg, hv) ? alloc_ireg_mp (cfg) : alloc_ireg (cfg);
	for (p = 0; p < j->in_count; ++p) {
		MonoBasicBlock *pb = j->in_bb [p];
		MonoInst *x;
		for (q = 0; q < p; ++q)
			if (j->in_bb [q] == pb)
				break;
		if (q < p)
			continue;   /* a duplicate edge: one copy a block */
		if (wj_s4_cold_pred (pb, j)) {
			MONO_INST_NEW (cfg, x, c->op);
			x->sreg1 = c->base;
			x->inst_offset = c->off;
		} else {
			MONO_INST_NEW (cfg, x, OP_MOVE);
			x->sreg1 = hv;
		}
		x->dreg = m;
		x->type = (guint8) ty;
		mono_add_ins_to_end (pb, x);   /* before the block's branch (and its compare) */
	}
	c->m = m;
	wj_count (WJC_S4_COMP_MAT);
}

/* the vreg holding pending entry IDX's value on every path into its join, materializing it (and any pending hot value it
 * names, oldest first) on first use; -1 past a chain of 16 */
static int
wj_s4_comp_mat (MonoCompile *cfg, WjS4Comp *comps, int idx, int ty)
{
	int chain [16], n = 0;
	while (comps [idx].m < 0 && WJ_S4_IS_PEND (comps [idx].hval)) {
		if (n == 16)
			return -1;
		chain [n++] = idx;
		idx = WJ_S4_PIDX (comps [idx].hval);
	}
	if (comps [idx].m < 0)
		wj_s4_comp_mat1 (cfg, &comps [idx], comps [idx].hval, ty);
	while (n) {
		int i = chain [--n];
		wj_s4_comp_mat1 (cfg, &comps [i], comps [idx].m, ty);
		idx = i;
	}
	return comps [idx].m;
}

static const char *wj_opname (int op);   /* defined below; the cross build sees no earlier prototype */

/* The strict invariant set wj_s4_run uses when it APPLIES (see patch_s4a / MONO_WASM_JIT_S4): fields written once
 * before their object or class is reachable. */
static gboolean
wj_s4_invariant_strict (const guint8 *cls, int base, gint32 off)
{
	extern int mono_wasm_jit_class_vtable_off (void);
	if (cls [base] == WJ_S4_OBJ)   /* offset 0 only: see wj_s4_invariant */
		return off == MONO_STRUCT_OFFSET (MonoObject, vtable);
	if (cls [base] == WJ_S4_VT)
		return off == MONO_STRUCT_OFFSET (MonoVTable, klass);
	if (cls [base] == WJ_S4_KLASS)
		return off == mono_wasm_jit_class_vtable_off ();
	return FALSE;
}

/* MONO_WASM_JIT_SELECT (G1, findings M48): if-conversion. V8 if-converts nothing -- a wasm `select` becomes a
 * conditional select (arm64 fcsel / csel) while the same if/else stays a branch -- so a data-dependent diamond of
 * plain moves pays a mispredict per wrong guess (AABB.combine's four `a < b ? a : b`, TimSort.binarySort's left/right
 * update: a third of jbox2d's mispredicts). A diamond or triangle whose arms are short runs of pure, non-faulting
 * instructions becomes: the arms' instructions hoisted (renamed into temps) ahead of the compare, the condition
 * materialised once (OP_WASM_JIT_SETCC_BR, consuming the compare as the branch did), and one OP_WASM_JIT_SELECT per
 * value the arms assign. Runs at the top of mono_wasm_emit_method, before next_vreg is read, so the temps are ordinary
 * vregs to every later pass. The CFG is edited as mono's own if_conversion does (branch-opts.c): the arm blocks are
 * unlinked, removed from the block list and from every loop's block list (dominator data is not read after this). */
#define WJ_SEL_MAX_ARM_OPS 3   /* non-move instructions an arm may speculate */
#define WJ_SEL_MAX_VALS 4      /* values one diamond may select */
#define WJ_SEL_MAP 8
static gboolean
wj_sel_is_cmp (int op)
{
	switch (op) {
	case OP_ICOMPARE: case OP_COMPARE: case OP_ICOMPARE_IMM: case OP_COMPARE_IMM:
	case OP_LCOMPARE: case OP_LCOMPARE_IMM: case OP_FCOMPARE: case OP_RCOMPARE:
		return TRUE;
	default:
		return FALSE;
	}
}
static gboolean
wj_sel_is_br (int op)
{
	switch (op) {
	case OP_IBEQ: case OP_IBNE_UN: case OP_IBLT: case OP_IBLT_UN: case OP_IBGT: case OP_IBGT_UN:
	case OP_IBLE: case OP_IBLE_UN: case OP_IBGE: case OP_IBGE_UN:
	case OP_LBEQ: case OP_LBNE_UN: case OP_LBLT: case OP_LBLT_UN: case OP_LBGT: case OP_LBGT_UN:
	case OP_LBLE: case OP_LBLE_UN: case OP_LBGE: case OP_LBGE_UN:
	case OP_FBEQ: case OP_FBNE_UN: case OP_FBLT: case OP_FBLT_UN: case OP_FBGT: case OP_FBGT_UN:
	case OP_FBLE: case OP_FBLE_UN: case OP_FBGE: case OP_FBGE_UN:
	case OP_RBEQ: case OP_RBNE_UN: case OP_RBLT: case OP_RBLT_UN: case OP_RBGT: case OP_RBGT_UN:
	case OP_RBLE: case OP_RBLE_UN: case OP_RBGE: case OP_RBGE_UN:
		return TRUE;
	default:
		return FALSE;
	}
}
/* 1 = a move (forwarded, never hoisted), 2 = pure arithmetic that cannot trap (hoisted into a temp), 0 = refused.
 * No load, no division, no conversion (wasm's float->int truncation traps), nothing that allocates or calls. */
static int
wj_sel_arm_kind (MonoInst *ins)
{
	switch (ins->opcode) {
	case OP_MOVE: case OP_LMOVE: case OP_FMOVE: case OP_RMOVE:
		return 1;
	case OP_ICONST: case OP_I8CONST: case OP_R4CONST: case OP_R8CONST:
	case OP_IADD: case OP_ISUB: case OP_IMUL: case OP_IAND: case OP_IOR: case OP_IXOR:
	case OP_ISHL: case OP_ISHR: case OP_ISHR_UN: case OP_INEG: case OP_INOT:
	case OP_IADD_IMM: case OP_ISUB_IMM: case OP_IMUL_IMM: case OP_IAND_IMM: case OP_IOR_IMM: case OP_IXOR_IMM:
	case OP_ISHL_IMM: case OP_ISHR_IMM: case OP_ISHR_UN_IMM:
	case OP_LADD: case OP_LSUB: case OP_LMUL: case OP_LAND: case OP_LOR: case OP_LXOR:
	case OP_LADD_IMM: case OP_LSUB_IMM: case OP_LAND_IMM: case OP_LOR_IMM: case OP_LXOR_IMM:
	case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FNEG:
	case OP_RADD: case OP_RSUB: case OP_RMUL: case OP_RNEG:
		/* a pointer-typed result is an interior pointer: speculating one is harmless, but keep refs to plain moves */
		return (ins->type == STACK_OBJ || ins->type == STACK_MP) ? 0 : 2;
	default:
		return 0;
	}
}
/* Vregs known non-null at the end of a block: null-checked there (a compare with 0 feeding a COND_EXC, mono's
 * MONO_EMIT_NULL_CHECK shape), marked OP_NOT_NULL, or moved from one of those. An arm's re-check of one of them is
 * redundant (S4 turns an arm's reload into a move, and local cprop hands the check the original vreg), so the arm
 * may still be speculated and the check dropped with it. */
#define WJ_SEL_NN 32
#define WJ_SEL_LD 16
/* NN also carries copy aliases (a vreg MOVEd from another) and the loads available since the block's last memory clobber, so an
 * arm's re-read of a field (javac's `c ? a.f.x : b.f.x` re-reads in each arm; S4 turns the `a.f` re-read into a move, and the
 * `.x` load then sits on the copy) counts as a move from the value the branch block already loaded. */
typedef struct {
	int v [WJ_SEL_NN]; int n;
	int al_from [WJ_SEL_NN], al_to [WJ_SEL_NN]; int nal;
	int ld_op [WJ_SEL_LD], ld_base [WJ_SEL_LD], ld_val [WJ_SEL_LD]; gint32 ld_off [WJ_SEL_LD]; int nld;
} WjSelNN;
static int
wj_sel_resolve (const WjSelNN *nn, int v)
{
	int i, guard = 0;
	for (i = nn->nal - 1; i >= 0 && guard < WJ_SEL_NN; --i)
		if (nn->al_from [i] == v) { v = nn->al_to [i]; i = nn->nal; guard++; }
	return v;
}
/* the value vreg of an available load matching INS (same opcode, offset, and base through copies), or -1 */
static int
wj_sel_ld_find (const WjSelNN *nn, MonoInst *ins)
{
	int i, b;
	if (!wj_s4_is_load (ins->opcode) || ins->sreg1 < 0 || (ins->flags & MONO_INST_VOLATILE))
		return -1;
	b = wj_sel_resolve (nn, ins->sreg1);
	for (i = nn->nld - 1; i >= 0; --i)
		if (nn->ld_op [i] == ins->opcode && nn->ld_off [i] == (gint32) ins->inst_offset && nn->ld_base [i] == b)
			return nn->ld_val [i];
	return -1;
}
static gboolean
wj_sel_nn_has (const WjSelNN *nn, int v)
{
	int i;
	for (i = 0; i < nn->n; ++i)
		if (nn->v [i] == v)
			return TRUE;
	return FALSE;
}
static void
wj_sel_nn_add (WjSelNN *nn, int v)
{
	if (v >= 0 && nn->n < WJ_SEL_NN && !wj_sel_nn_has (nn, v))
		nn->v [nn->n++] = v;
}
static void
wj_sel_nn_kill (WjSelNN *nn, int v)
{
	int i;
	for (i = 0; i < nn->n; ++i)
		if (nn->v [i] == v) { nn->v [i] = nn->v [--nn->n]; return; }
}
static gboolean
wj_sel_is_null_check (MonoInst *ins)
{
	return (ins->opcode == OP_COMPARE_IMM || ins->opcode == OP_ICOMPARE_IMM) && ins->inst_imm == 0 && ins->next &&
		(ins->next->opcode == OP_COND_EXC_EQ || ins->next->opcode == OP_COND_EXC_IEQ);
}
/* Update NN across one instruction. */
static void
wj_sel_nn_step (WjSelNN *nn, MonoInst *ins)
{
	int d = ins->dreg, i, j, src = -1;
	if (wj_sel_is_null_check (ins) || ins->opcode == OP_NOT_NULL) {
		wj_sel_nn_add (nn, ins->sreg1);
		return;
	}
	if (MONO_IS_COND_EXC (ins))
		return;
	if (MONO_IS_STORE_MEMBASE (ins) || wj_ins_clobbers_mem (ins)) {
		nn->nld = 0;   /* a store, call, atomic or barrier: no load stays available */
		if (MONO_IS_STORE_MEMBASE (ins))
			return;
	}
	if (d < 0)
		return;
	if (ins->opcode == OP_MOVE || ins->opcode == OP_LMOVE || ins->opcode == OP_FMOVE || ins->opcode == OP_RMOVE)
		src = wj_sel_resolve (nn, ins->sreg1);
	else
		src = wj_sel_ld_find (nn, ins);   /* a load the block already did: the same value */
	/* the def kills what it overwrites */
	wj_sel_nn_kill (nn, d);
	for (i = j = 0; i < nn->nal; ++i)
		if (nn->al_from [i] != d && nn->al_to [i] != d) { nn->al_from [j] = nn->al_from [i]; nn->al_to [j] = nn->al_to [i]; j++; }
	nn->nal = j;
	for (i = j = 0; i < nn->nld; ++i)
		if (nn->ld_base [i] != d && nn->ld_val [i] != d) {
			nn->ld_op [j] = nn->ld_op [i]; nn->ld_base [j] = nn->ld_base [i]; nn->ld_off [j] = nn->ld_off [i]; nn->ld_val [j] = nn->ld_val [i]; j++;
		}
	nn->nld = j;
	if (src >= 0 && src != d) {
		if (nn->nal < WJ_SEL_NN) { nn->al_from [nn->nal] = d; nn->al_to [nn->nal] = src; nn->nal++; }
		if (wj_sel_nn_has (nn, src))
			wj_sel_nn_add (nn, d);
		return;
	}
	if (wj_s4_is_load (ins->opcode) && ins->sreg1 >= 0 && ins->sreg1 != d && !(ins->flags & MONO_INST_VOLATILE)) {
		if (nn->nld == WJ_SEL_LD) {
			memmove (&nn->ld_op [0], &nn->ld_op [1], sizeof (int) * (WJ_SEL_LD - 1)); memmove (&nn->ld_base [0], &nn->ld_base [1], sizeof (int) * (WJ_SEL_LD - 1));
			memmove (&nn->ld_off [0], &nn->ld_off [1], sizeof (gint32) * (WJ_SEL_LD - 1)); memmove (&nn->ld_val [0], &nn->ld_val [1], sizeof (int) * (WJ_SEL_LD - 1));
			nn->nld--;
		}
		nn->ld_op [nn->nld] = ins->opcode; nn->ld_base [nn->nld] = wj_sel_resolve (nn, ins->sreg1);
		nn->ld_off [nn->nld] = (gint32) ins->inst_offset; nn->ld_val [nn->nld] = d; nn->nld++;
	}
}
/* An arm instruction that is a redundant null check against NN (the compare, its COND_EXC, or an OP_NOT_NULL). */
static gboolean
wj_sel_redundant_check (const WjSelNN *nn, MonoInst *ins)
{
	if (ins->opcode == OP_NOT_NULL)
		return wj_sel_nn_has (nn, ins->sreg1);
	if (wj_sel_is_null_check (ins))
		return wj_sel_nn_has (nn, ins->sreg1);
	if ((ins->opcode == OP_COND_EXC_EQ || ins->opcode == OP_COND_EXC_IEQ) && ins->prev && wj_sel_is_null_check (ins->prev))
		return wj_sel_nn_has (nn, ins->prev->sreg1);
	return FALSE;
}

/* The arm's single successor, or NULL when ARM cannot be speculated from A. */
static MonoBasicBlock *
wj_sel_arm_ok (MonoCompile *cfg, MonoBasicBlock *a, MonoBasicBlock *arm, int *nops, const WjSelNN *nn_a)
{
	MonoInst *ins;
	int n = 0;
	WjSelNN nn = *nn_a;
	if (arm == a || arm == cfg->bb_exit || arm == cfg->bb_entry || arm->in_count != 1 || arm->in_bb [0] != a ||
	    arm->out_count != 1 || arm->out_bb [0] == arm || arm->out_bb [0] == a || arm->region != a->region ||
	    arm->out_of_line || arm->wasm_cold || (arm->flags & BB_EXCEPTION_HANDLER))
		return NULL;
	MONO_BB_FOR_EACH_INS (arm, ins) {
		int k;
		if (ins->opcode == OP_NOP || ins->opcode == OP_IL_SEQ_POINT)
			continue;
		if (ins->opcode == OP_BR) {
			if (ins != arm->last_ins || ins->inst_target_bb != arm->out_bb [0])
				return NULL;
			continue;
		}
		if (wj_sel_redundant_check (&nn, ins))
			continue;
		if (ins->flags & MONO_INST_VOLATILE)
			return NULL;
		k = wj_sel_ld_find (&nn, ins) >= 0 ? 1 : wj_sel_arm_kind (ins);
		if (!k || ins->dreg < 0)
			return NULL;
		if (k == 2 && ++n > WJ_SEL_MAX_ARM_OPS)
			return NULL;
		wj_sel_nn_step (&nn, ins);
	}
	*nops = n;
	return arm->out_bb [0];
}
static gboolean
wj_sel_var_ok (MonoCompile *cfg, int v)
{
	MonoInst *var = get_vreg_to_inst (cfg, v);
	if (cfg->ret && v == cfg->ret->dreg)
		return FALSE;   /* mono keeps assignments to the return register at the end of a block (branch-opts.c) */
	return !(var && (var->flags & (MONO_INST_VOLATILE | MONO_INST_INDIRECT)));
}
typedef struct { int orig, val; } WjSelMap;
static int
wj_sel_lookup (const WjSelMap *m, int n, int v)
{
	int i;
	for (i = n - 1; i >= 0; --i)
		if (m [i].orig == v)
			return m [i].val;
	return v;
}
/* Simulate (APPLY = FALSE) or perform (APPLY = TRUE) one arm's renaming: moves forward their source, arithmetic writes a
 * fresh temp and is hoisted before INSERT_BEFORE in A. Returns the map's size, or -1 if it overflows. */
static int
wj_sel_rename_arm (MonoCompile *cfg, MonoBasicBlock *a, MonoInst *insert_before, MonoBasicBlock *arm, WjSelMap *m, gboolean apply, const WjSelNN *nn_a)
{
	MonoInst *ins, *next;
	int n = 0, tmpn = 0;
	WjSelNN nn = *nn_a;
	if (!arm)
		return 0;
	for (ins = arm->code; ins; ins = next) {
		int k, d, v, i;
		next = ins->next;
		if (ins->opcode == OP_NOP || ins->opcode == OP_IL_SEQ_POINT || ins->opcode == OP_BR)
			continue;
		/* the redundant null checks wj_sel_arm_ok admitted leave with the arm */
		if (ins->opcode == OP_NOT_NULL || ins->opcode == OP_COND_EXC_EQ || ins->opcode == OP_COND_EXC_IEQ || wj_sel_is_null_check (ins))
			continue;
		{
			int lv = wj_sel_ld_find (&nn, ins);   /* a load the branch block already did (wj_sel_arm_ok admitted it) */
			k = lv >= 0 ? 3 : wj_sel_arm_kind (ins);
			d = ins->dreg;
			wj_sel_nn_step (&nn, ins);
			if (k == 3) {
				v = lv;   /* the A-end value: the match proves the arm has not redefined it */
				goto mapped;
			}
		}
		if (k == 1) {
			v = wj_sel_lookup (m, n, ins->sreg1);
		} else {
			if (apply) {
				ins->sreg1 = ins->sreg1 >= 0 ? wj_sel_lookup (m, n, ins->sreg1) : ins->sreg1;
				ins->sreg2 = ins->sreg2 >= 0 ? wj_sel_lookup (m, n, ins->sreg2) : ins->sreg2;
				switch (wasm_valtype_of_ins (ins)) {
				case WASM_I64: v = (int) alloc_lreg (cfg); break;
				case WASM_F32: case WASM_F64: v = (int) alloc_freg (cfg); break;
				default: v = (int) alloc_ireg (cfg); break;
				}
				ins->dreg = v;
				MONO_REMOVE_INS (arm, ins);
				mono_bblock_insert_before_ins (a, insert_before, ins);
			} else {
				v = -2 - tmpn++;   /* a placeholder: a temp is never one of the selected variables */
			}
		}
mapped:
		for (i = 0; i < n; ++i)
			if (m [i].orig == d)
				break;
		if (i == n) {
			if (n == WJ_SEL_MAP)
				return -1;
			m [n++].orig = d;
		}
		m [i].val = v;
	}
	return n;
}
/* MONO_WASM_JIT_SELECT_TRACE=<substring of a method name> (diagnostic): every conditional branch in a matching method prints
 * its blocks, its arms' instructions and what wj_select_run decided, as WASM_JIT_SELECT_TRACE lines. */
static void
wj_sel_trace_bb (const char *tag, MonoBasicBlock *x)
{
	MonoInst *ins;
	if (!x) { printf ("WASM_JIT_SELECT_TRACE   %s: -\n", tag); return; }
	printf ("WASM_JIT_SELECT_TRACE   %s: BB%d in=%d out=%d region=%u ool=%d cold=%d flags=%x:", tag, x->block_num, x->in_count, x->out_count,
		x->region, (int) x->out_of_line, (int) x->wasm_cold, (unsigned) x->flags);
	MONO_BB_FOR_EACH_INS (x, ins)
		printf (" %s(%d<-%d,%d)", wj_opname (ins->opcode), ins->dreg, ins->sreg1, ins->sreg2);
	printf ("\n");
}
static int
wj_select_run (MonoCompile *cfg)
{
	extern int mono_wasm_jit_select;
	MonoBasicBlock *a;
	int done = 0;
	/* the knob's shape filters (mini-wasm.c): 4 diamonds only, 8 float compares only, 16 arms of moves only */
	gboolean only_diamonds = (mono_wasm_jit_select & 4) != 0, only_float = (mono_wasm_jit_select & 8) != 0,
		only_moves = (mono_wasm_jit_select & 16) != 0;
	static const char *trace_sub;
	static int trace_init;
	gboolean trace;
	if (!trace_init) { trace_sub = g_getenv ("MONO_WASM_JIT_SELECT_TRACE"); trace_init = 1; }
	trace = trace_sub && *trace_sub && cfg->method && cfg->method->name && strstr (cfg->method->name, trace_sub);
	/* where each vreg is used: one block's number, -1 nowhere, -2 several. An arm's def that is not a variable and is used only
	 * in that arm dies with it and needs no select (mono makes a vreg used in several blocks a variable; this checks it). */
	int nv0 = (int) cfg->next_vreg;
	int *use_bb = (int *) mono_mempool_alloc (cfg->mempool, sizeof (int) * (gsize) (nv0 > 0 ? nv0 : 1));
	{
		MonoBasicBlock *ub; MonoInst *ui;
		int q;
		for (q = 0; q < nv0; ++q)
			use_bb [q] = -1;
		for (ub = cfg->bb_entry; ub; ub = ub->next_bb)
			MONO_BB_FOR_EACH_INS (ub, ui) {
				int srcs [MONO_MAX_SRC_REGS], ns = mono_inst_get_src_registers (ui, srcs), r;
				for (r = 0; r < ns; ++r) {
					int v = srcs [r];
					if (v < 0 || v >= nv0) continue;
					use_bb [v] = use_bb [v] == -1 || use_bb [v] == ub->block_num ? ub->block_num : -2;
				}
				if (MONO_IS_STORE_MEMBASE (ui) && ui->dreg >= 0 && ui->dreg < nv0)   /* a store's dreg is its base, a use */
					use_bb [ui->dreg] = use_bb [ui->dreg] == -1 || use_bb [ui->dreg] == ub->block_num ? ub->block_num : -2;
			}
	}
#define WJ_SEL_TR(why) do { if (G_UNLIKELY (trace)) { \
		printf ("WASM_JIT_SELECT_TRACE %s tier=%d BB%d %s: %s\n", cfg->method->name, cfg->wasm_jit_tier, a->block_num, wj_opname (br->opcode), (why)); \
		wj_sel_trace_bb ("A", a); wj_sel_trace_bb ("T", br->inst_true_bb); wj_sel_trace_bb ("F", br->inst_false_bb); } } while (0)
	for (a = cfg->bb_entry; a; a = a->next_bb) {
		MonoInst *br = a->last_ins, *cmp, *setcc, *ins;
		MonoBasicBlock *t, *f, *j, *jt, *jf, *hb;
		WjSelMap mt [WJ_SEL_MAP], mf [WJ_SEL_MAP];
		int nt, nf, ot = 0, of = 0, nv = 0, i, k, c;
		int vd [WJ_SEL_MAX_VALS], vtv [WJ_SEL_MAX_VALS], vfv [WJ_SEL_MAX_VALS];
		gboolean tri = FALSE;
		WjSelNN nn;
		if (!br || !wj_sel_is_br (br->opcode) || a->out_count != 2)
			continue;
		cmp = br->prev;
		if (!cmp || !wj_sel_is_cmp (cmp->opcode)) {
			WJ_SEL_TR ("no compare before the branch");
			continue;
		}
		if (only_float && cmp->opcode != OP_FCOMPARE && cmp->opcode != OP_RCOMPARE)
			continue;
		t = br->inst_true_bb; f = br->inst_false_bb;
		if (!t || !f || t == f)
			continue;
		nn.n = nn.nal = nn.nld = 0;
		MONO_BB_FOR_EACH_INS (a, ins)
			if (ins != br && ins != cmp)
				wj_sel_nn_step (&nn, ins);
		jt = wj_sel_arm_ok (cfg, a, t, &ot, &nn);
		jf = wj_sel_arm_ok (cfg, a, f, &of, &nn);
		if (jt && jf && jt == jf) {
			j = jt;
		} else if (jt == f) {
			j = f; f = NULL; tri = TRUE;   /* if (c) { arm } -- the false edge is the join */
		} else if (jf == t) {
			j = t; t = NULL; tri = TRUE;
		} else {
			WJ_SEL_TR (jt || jf ? "arms do not join" : "neither arm speculable");
			continue;
		}
		if (j == a || j == cfg->bb_exit || j->region != a->region) {
			WJ_SEL_TR ("join");
			continue;
		}
		if ((only_diamonds && tri) || (only_moves && (ot || of))) {
			WJ_SEL_TR ("filtered by the knob's shape bits");
			continue;
		}
		/* dry run: the values, and the refusals that need them */
		nt = wj_sel_rename_arm (cfg, a, cmp, t, mt, FALSE, &nn);
		nf = wj_sel_rename_arm (cfg, a, cmp, f, mf, FALSE, &nn);
		if (nt < 0 || nf < 0 || nt + nf == 0) {
			WJ_SEL_TR ("no values");
			mono_wasm_jit_counters [WJC_SELECT_REFUSED]++;
			continue;
		}
		for (i = 0; i < nt + nf; ++i) {
			int d = i < nt ? mt [i].orig : mf [i - nt].orig;
			MonoBasicBlock *darm = i < nt ? t : f;
			if (d >= 0 && d < nv0 && !get_vreg_to_inst (cfg, d) && (use_bb [d] == -1 || use_bb [d] == darm->block_num))
				continue;   /* arm-local: dies with the arm */
			for (k = 0; k < nv; ++k)
				if (vd [k] == d)
					break;
			if (k < nv)
				continue;
			if (nv == WJ_SEL_MAX_VALS || !wj_sel_var_ok (cfg, d))
				goto refuse;
			vd [nv++] = d;
		}
		/* A select writes its variable before the next one reads its operands: refuse when an operand is another
		 * selected variable (a swap), or one the compare still reads. */
		for (k = 0; k < nv; ++k) {
			int tv = wj_sel_lookup (mt, nt, vd [k]), fv = wj_sel_lookup (mf, nf, vd [k]);
			for (i = 0; i < nv; ++i)
				if (i != k && (tv == vd [i] || fv == vd [i]))
					goto refuse;
			if (vd [k] == cmp->sreg1 || vd [k] == cmp->sreg2)
				goto refuse;
		}
		/* apply */
		nt = wj_sel_rename_arm (cfg, a, cmp, t, mt, TRUE, &nn);
		nf = wj_sel_rename_arm (cfg, a, cmp, f, mf, TRUE, &nn);
		for (k = 0; k < nv; ++k) {
			vtv [k] = wj_sel_lookup (mt, nt, vd [k]);
			vfv [k] = wj_sel_lookup (mf, nf, vd [k]);
		}
		c = (int) alloc_ireg (cfg);
		MONO_INST_NEW (cfg, setcc, OP_WASM_JIT_SETCC_BR);
		setcc->dreg = c;
		setcc->inst_c0 = br->opcode;
		setcc->type = STACK_I4;
		setcc->cil_code = br->cil_code;
		mono_bblock_insert_after_ins (a, cmp, setcc);
		ins = setcc;
		for (k = 0; k < nv; ++k) {
			MonoInst *s;
			MONO_INST_NEW (cfg, s, OP_WASM_JIT_SELECT);
			s->dreg = vd [k];
			s->sreg1 = vtv [k];
			s->sreg2 = vfv [k];
			s->sreg3 = c;
			s->type = STACK_I4;
			s->cil_code = br->cil_code;
			mono_bblock_insert_after_ins (a, ins, s);
			ins = s;
		}
		WJ_SEL_TR ("converted (arm loads matched through copies)");
		mono_wasm_jit_counters [WJC_SELECT_VALUES] += nv;
		mono_wasm_jit_counters [tri ? WJC_SELECT_TRIANGLES : WJC_SELECT_DIAMONDS]++;
		/* the branch becomes a jump to the join; the arms leave the CFG */
		br->opcode = OP_BR;
		br->inst_target_bb = j;
		{
			MonoBasicBlock *arms [2] = { t, f };
			for (i = 0; i < 2; ++i) {
				MonoBasicBlock *x = arms [i];
				if (!x)
					continue;
				mono_unlink_bblock (cfg, a, x);
				mono_unlink_bblock (cfg, x, j);
				mono_remove_bblock (cfg, x);
				x->code = x->last_ins = NULL;
				for (hb = cfg->bb_entry; hb; hb = hb->next_bb) {
					GList *l;
					for (l = hb->loop_blocks; l; l = l->next) {
						if (l->data != x)
							continue;
						if (l->prev) l->prev->next = l->next; else hb->loop_blocks = l->next;
						if (l->next) l->next->prev = l->prev;
						break;   /* mempool links: unlinked, never freed */
					}
				}
			}
		}
		if (tri)
			mono_unlink_bblock (cfg, a, j);   /* the direct edge; relinked once below */
		mono_link_bblock (cfg, a, j);
		done++;
		continue;
refuse:
		WJ_SEL_TR ("refused: a variable, a swap, a compare operand or too many values");
		mono_wasm_jit_counters [WJC_SELECT_REFUSED]++;
	}
#undef WJ_SEL_TR
	return done;
}

/* MONO_WASM_JIT_SELECT & 32 (branch chains): `if (c1) goto X; B: if (c2) goto X; else Y` -- A's fallthrough B branches to the
 * same X -- becomes one branch on (c1 | c2) in A, with B's work speculated into A and B deleted. AABB.testOverlap's four
 * `d > 0` exits are two such pairs (findings M81: 38% of DynamicTree.query's samples sit on their shared mispredict target).
 * B qualifies when A is its only predecessor and everything in it but its compare and branch is speculable from the end of
 * A: a redundant null check (its base was null-checked in A), a non-volatile load from a base A proved non-null (a field
 * at a small offset: wasm loads do not trap, and a non-null object's field is always in bounds), or pure arithmetic
 * (wj_sel_arm_kind) -- nothing that stores, calls, polls, raises or allocates. Every value B defines must die in B (not a
 * variable, no use outside B), so computing it on the path that took X changes nothing. Both conditions keep their exact
 * meaning (OP_WASM_JIT_SETCC_BR, NaN-exact for the _UN float forms); the branch to X on the false edge is negated with an
 * xor. Bit 64 admits int and long compares as well as float ones (M50: converting predictable branches costs). Repeats
 * on A, so a chain folds to one branch, at most WJ_BCHAIN_MAX links. */
#define WJ_BCHAIN_MAX 4
#define WJ_BCHAIN_OPS 8
static gboolean
wj_bchain_float_cmp (int op)
{
	return op == OP_FCOMPARE || op == OP_RCOMPARE;
}
/* NN through copies: a vreg copied from another before that one was null-checked (`move 171 <- 3`, then 3's check) is
 * non-null too (M82's trace of DynamicTree.query). */
static gboolean
wj_bchain_nn (const WjSelNN *nn, int v)
{
	return v >= 0 && (wj_sel_nn_has (nn, v) || wj_sel_nn_has (nn, wj_sel_resolve (nn, v)));
}
static gboolean
wj_bchain_redundant_check (const WjSelNN *nn, MonoInst *ins)
{
	if (ins->opcode == OP_NOT_NULL)
		return wj_bchain_nn (nn, ins->sreg1);
	if (wj_sel_is_null_check (ins))
		return wj_bchain_nn (nn, ins->sreg1);
	if ((ins->opcode == OP_COND_EXC_EQ || ins->opcode == OP_COND_EXC_IEQ) && ins->prev && wj_sel_is_null_check (ins->prev))
		return wj_bchain_nn (nn, ins->prev->sreg1);
	return FALSE;
}
static int
wj_bchain_run (MonoCompile *cfg)
{
	extern int mono_wasm_jit_select;
	gboolean any_cmp = (mono_wasm_jit_select & 64) != 0;
	MonoBasicBlock *a;
	int done = 0, nv0 = (int) cfg->next_vreg;
	const char *trace_sub = g_getenv ("MONO_WASM_JIT_SELECT_TRACE");
	gboolean trace = trace_sub && *trace_sub && cfg->method && cfg->method->name && strstr (cfg->method->name, trace_sub);
#define WJ_BC_TR(why) do { if (G_UNLIKELY (trace)) printf ("WASM_JIT_BCHAIN_TRACE %s tier=%d BB%d: %s\n", cfg->method->name, cfg->wasm_jit_tier, a->block_num, (why)); } while (0)
	int *use_bb = (int *) mono_mempool_alloc (cfg->mempool, sizeof (int) * (gsize) (nv0 > 0 ? nv0 : 1));
	{
		MonoBasicBlock *ub; MonoInst *ui;
		int q;
		for (q = 0; q < nv0; ++q)
			use_bb [q] = -1;
		for (ub = cfg->bb_entry; ub; ub = ub->next_bb)
			MONO_BB_FOR_EACH_INS (ub, ui) {
				int srcs [MONO_MAX_SRC_REGS], ns = mono_inst_get_src_registers (ui, srcs), r;
				for (r = 0; r < ns; ++r) {
					int v = srcs [r];
					if (v < 0 || v >= nv0) continue;
					use_bb [v] = use_bb [v] == -1 || use_bb [v] == ub->block_num ? ub->block_num : -2;
				}
				if (MONO_IS_STORE_MEMBASE (ui) && ui->dreg >= 0 && ui->dreg < nv0)
					use_bb [ui->dreg] = use_bb [ui->dreg] == -1 || use_bb [ui->dreg] == ub->block_num ? ub->block_num : -2;
			}
	}
	for (a = cfg->bb_entry; a; a = a->next_bb) {
		int links = 0;
		gboolean a_combined = FALSE;   /* A's compare is the (c1 | c2) test this pass wrote */
		while (links < WJ_BCHAIN_MAX) {
			MonoInst *br1 = a->last_ins, *cmp1, *br2, *cmp2, *ins, *next, *setc1, *setc2, *at;
			MonoBasicBlock *b, *x, *y;
			gboolean p1_neg, p2_neg;
			int side, nops, c1, c2, p1, p2, r;
			WjSelNN nn;
			if (!br1 || !wj_sel_is_br (br1->opcode) || a->out_count != 2)
				break;
			cmp1 = br1->prev;
			if (!cmp1 || !wj_sel_is_cmp (cmp1->opcode))
				break;
			if (!a_combined && !any_cmp && !wj_bchain_float_cmp (cmp1->opcode))
				break;
			b = NULL; x = NULL; p1_neg = FALSE;
			if (G_UNLIKELY (trace)) {
				MonoBasicBlock *tq = br1->inst_true_bb, *fq = br1->inst_false_bb;
				printf ("WASM_JIT_BCHAIN_TRACE %s BB%d %s -> T BB%d (in %d out %d last %s) F BB%d (in %d out %d last %s)\n",
					cfg->method->name, a->block_num, wj_opname (br1->opcode),
					tq ? tq->block_num : -1, tq ? tq->in_count : -1, tq ? tq->out_count : -1, tq && tq->last_ins ? wj_opname (tq->last_ins->opcode) : "-",
					fq ? fq->block_num : -1, fq ? fq->in_count : -1, fq ? fq->out_count : -1, fq && fq->last_ins ? wj_opname (fq->last_ins->opcode) : "-");
			}
			for (side = 0; side < 2 && !b; ++side) {
				MonoBasicBlock *cand = side == 0 ? br1->inst_false_bb : br1->inst_true_bb;   /* B: the edge that is not X */
				MonoBasicBlock *other = side == 0 ? br1->inst_true_bb : br1->inst_false_bb;
				MonoInst *cbr;
				if (!cand || !other || cand == other || cand == a || cand == cfg->bb_exit || cand == cfg->bb_entry ||
				    cand->in_count != 1 || cand->in_bb [0] != a || cand->out_count != 2 || cand->region != a->region ||
				    cand->out_of_line || cand->wasm_cold || (cand->flags & BB_EXCEPTION_HANDLER))
					continue;
				cbr = cand->last_ins;
				if (!cbr || !wj_sel_is_br (cbr->opcode) || !cbr->prev || !wj_sel_is_cmp (cbr->prev->opcode))
					continue;
				if (!any_cmp && !wj_bchain_float_cmp (cbr->prev->opcode))
					continue;
				if (cbr->inst_true_bb != other && cbr->inst_false_bb != other)
					continue;
				b = cand; x = other; p1_neg = side == 1;   /* side 1: A reaches X on its false edge */
			}
			if (!b) {
				WJ_BC_TR ("no successor branching to the same target");
				break;
			}
			br2 = b->last_ins; cmp2 = br2->prev;
			p2_neg = br2->inst_false_bb == x;
			y = p2_neg ? br2->inst_true_bb : br2->inst_false_bb;
			if (!y || y == x || y == a || y == b || x == a || x == b) {
				WJ_BC_TR ("targets");
				break;
			}
			/* B's body: speculable from the end of A */
			nn.n = nn.nal = nn.nld = 0;
			MONO_BB_FOR_EACH_INS (a, ins)
				if (ins != br1 && ins != cmp1)
					wj_sel_nn_step (&nn, ins);
			nops = 0;
			for (ins = b->code; ins && ins != cmp2; ins = ins->next) {
				int d = ins->dreg, k;
				if (ins->opcode == OP_NOP || ins->opcode == OP_IL_SEQ_POINT)
					continue;
				if (wj_bchain_redundant_check (&nn, ins))
					continue;
				if (ins->flags & MONO_INST_VOLATILE)
					goto refuse;
				if (wj_s4_is_load (ins->opcode)) {
					if (ins->sreg1 < 0 || !wj_bchain_nn (&nn, ins->sreg1) ||
					    ins->inst_offset < 0 || ins->inst_offset >= 65536)
						goto refuse;
					k = 2;
				} else if (ins->opcode == OP_RCONV_TO_R4 || ins->opcode == OP_RCONV_TO_R8 || ins->opcode == OP_FCONV_TO_R4 ||
				           ins->opcode == OP_FCONV_TO_R8 || ins->opcode == OP_ICONV_TO_R4 || ins->opcode == OP_ICONV_TO_R8) {
					k = 2;   /* to a float: never traps (javac's fcmpl leaves an r4 -> r4 here) */
				} else {
					k = wj_sel_arm_kind (ins);
				}
				if (!k || d < 0 || d >= nv0 || get_vreg_to_inst (cfg, d) || (use_bb [d] != -1 && use_bb [d] != b->block_num))
					goto refuse;
				if (++nops > WJ_BCHAIN_OPS)
					goto refuse;
				wj_sel_nn_step (&nn, ins);
			}
			if (ins != cmp2)
				goto refuse;
			WJ_BC_TR ("folded (copy-aware)");
			/* apply: A = ... cmp1 setcc(c1) [B's body] cmp2 setcc(c2) [xor] or icompare_imm br */
			c1 = (int) alloc_ireg (cfg);
			MONO_INST_NEW (cfg, setc1, OP_WASM_JIT_SETCC_BR);
			setc1->dreg = c1; setc1->inst_c0 = br1->opcode; setc1->type = STACK_I4; setc1->cil_code = br1->cil_code;
			mono_bblock_insert_after_ins (a, cmp1, setc1);
			at = setc1;
			for (ins = b->code; ins; ins = next) {
				next = ins->next;
				if (ins == br2)
					break;
				{
					/* decided before unlinking (the null-check shape reads ins->next): the redundant checks the scan
					 * admitted leave with B */
					gboolean drop = ins->opcode == OP_NOP || ins->opcode == OP_IL_SEQ_POINT || ins->opcode == OP_NOT_NULL ||
						ins->opcode == OP_COND_EXC_EQ || ins->opcode == OP_COND_EXC_IEQ ||
						(ins != cmp2 && wj_sel_is_null_check (ins));
					MONO_REMOVE_INS (b, ins);
					if (drop)
						continue;
				}
				mono_bblock_insert_after_ins (a, at, ins);
				at = ins;
			}
			c2 = (int) alloc_ireg (cfg);
			MONO_INST_NEW (cfg, setc2, OP_WASM_JIT_SETCC_BR);
			setc2->dreg = c2; setc2->inst_c0 = br2->opcode; setc2->type = STACK_I4; setc2->cil_code = br2->cil_code;
			mono_bblock_insert_after_ins (a, at, setc2);
			at = setc2;
			p1 = c1; p2 = c2;
			if (p1_neg) {
				MonoInst *xi;
				MONO_INST_NEW (cfg, xi, OP_IXOR_IMM);
				xi->dreg = p1 = (int) alloc_ireg (cfg); xi->sreg1 = c1; xi->inst_imm = 1; xi->type = STACK_I4;
				mono_bblock_insert_after_ins (a, at, xi); at = xi;
			}
			if (p2_neg) {
				MonoInst *xi;
				MONO_INST_NEW (cfg, xi, OP_IXOR_IMM);
				xi->dreg = p2 = (int) alloc_ireg (cfg); xi->sreg1 = c2; xi->inst_imm = 1; xi->type = STACK_I4;
				mono_bblock_insert_after_ins (a, at, xi); at = xi;
			}
			{
				MonoInst *oi, *ci;
				r = (int) alloc_ireg (cfg);
				MONO_INST_NEW (cfg, oi, OP_IOR);
				oi->dreg = r; oi->sreg1 = p1; oi->sreg2 = p2; oi->type = STACK_I4;
				mono_bblock_insert_after_ins (a, at, oi);
				MONO_INST_NEW (cfg, ci, OP_ICOMPARE_IMM);
				ci->sreg1 = r; ci->inst_imm = 0;
				mono_bblock_insert_after_ins (a, oi, ci);
			}
			br1->opcode = OP_IBNE_UN;
			br1->inst_true_bb = x;
			br1->inst_false_bb = y;
			mono_unlink_bblock (cfg, a, b);
			mono_unlink_bblock (cfg, b, x);
			mono_unlink_bblock (cfg, b, y);
			mono_remove_bblock (cfg, b);
			b->code = b->last_ins = NULL;
			{
				MonoBasicBlock *hb;
				for (hb = cfg->bb_entry; hb; hb = hb->next_bb) {
					GList *l;
					for (l = hb->loop_blocks; l; l = l->next) {
						if (l->data != b)
							continue;
						if (l->prev) l->prev->next = l->next; else hb->loop_blocks = l->next;
						if (l->next) l->next->prev = l->prev;
						break;   /* mempool links: unlinked, never freed */
					}
				}
			}
			mono_link_bblock (cfg, a, y);
			mono_wasm_jit_counters [WJC_SELECT_CHAINS]++;
			done++; links++;
			a_combined = TRUE;
			continue;
refuse:
			if (G_UNLIKELY (trace)) {
				printf ("WASM_JIT_BCHAIN_TRACE %s BB%d: B BB%d refused at %s(%d<-%d,%d)\n", cfg->method->name, a->block_num, b->block_num,
					ins ? wj_opname (ins->opcode) : "-", ins ? ins->dreg : -1, ins ? ins->sreg1 : -1, ins ? ins->sreg2 : -1);
				wj_sel_trace_bb ("B", b);
			}
			break;
		}
	}
#undef WJ_BC_TR
	return done;
}

/* MONO_WASM_JIT_FILL (mini-wasm.c): a loop that stores one loop-invariant value into consecutive elements of an array,
 *     H: compare iv, n; branch to B while iv < n (signed), else to the exit
 *     B: [null check of a] [bounds check of iv] a[iv] = v; iv = iv + 1; br H
 * gets a guard at the end of its preheader P: when the whole range is valid -- a not null, 0 <= iv < n, n no larger
 * than a's length and every other length the body checks iv against, at least MONO_WASM_JIT_FILL bytes, and (for an
 * element wider than a byte) v the same byte repeated -- one memory.fill stores every element and iv becomes n, so
 * H exits at once. Otherwise nothing is written and the loop runs as before: it is the slow path, and it throws where
 * the original would, after the same stores. The guard is branch-free (its length and address are masked to 0), so
 * the CFG is not changed. Any instruction in B outside that shape refuses the loop; so does a value B defines that
 * is used outside B (other than iv, which ends at n either way). javac's `for (int i = s; i < n; i++) a[i] = v;`
 * (java.util.Arrays.fill) and C#'s are this shape after mono's SSA round trip (`t = iv + 1; iv = t`). */
static gboolean
wj_fill_aff (MonoInst **def, int *dpos, int nv, int v, int iv, int before, int depth, int *base, int *has_iv, gint64 *scale, gint64 *cst)
{
	MonoInst *d;
	int b1, b2, h1, h2;
	gint64 s1, s2, c1, c2;
	if (v < 0 || v >= nv || depth > 12)
		return FALSE;
	if (v == iv) {
		*base = -1; *has_iv = 1; *scale = 1; *cst = 0;
		return TRUE;
	}
	d = def [v];
	if (!d) {   /* not defined in the loop: an invariant leaf */
		*base = v; *has_iv = 0; *scale = 0; *cst = 0;
		return TRUE;
	}
	if (d == (MonoInst *) (gsize) 1 || dpos [v] >= before)   /* defined twice, or after its use (a loop-carried value) */
		return FALSE;
	switch (d->opcode) {
	case OP_MOVE: case OP_SEXT_I4: case OP_ZEXT_I4:
		return wj_fill_aff (def, dpos, nv, d->sreg1, iv, dpos [v], depth + 1, base, has_iv, scale, cst);
	case OP_IADD:   /* OP_PADD on wasm32 */
		if (!wj_fill_aff (def, dpos, nv, d->sreg1, iv, dpos [v], depth + 1, &b1, &h1, &s1, &c1) ||
		    !wj_fill_aff (def, dpos, nv, d->sreg2, iv, dpos [v], depth + 1, &b2, &h2, &s2, &c2))
			return FALSE;
		if ((b1 >= 0 && b2 >= 0) || (h1 && h2))
			return FALSE;
		*base = b1 >= 0 ? b1 : b2; *has_iv = h1 | h2; *scale = h1 ? s1 : s2; *cst = c1 + c2;
		return TRUE;
	case OP_IADD_IMM: case OP_ADD_IMM:   /* OP_PADD_IMM is OP_IADD_IMM on wasm32 */
		if (!wj_fill_aff (def, dpos, nv, d->sreg1, iv, dpos [v], depth + 1, base, has_iv, scale, cst))
			return FALSE;
		*cst += d->inst_imm;
		return TRUE;
	case OP_SHL_IMM: case OP_ISHL_IMM: case OP_MUL_IMM: case OP_IMUL_IMM: {
		gint64 k = (d->opcode == OP_SHL_IMM || d->opcode == OP_ISHL_IMM) ? ((d->inst_imm >= 0 && d->inst_imm < 8) ? ((gint64) 1 << d->inst_imm) : 0) : d->inst_imm;
		if (k <= 0 || k > 8 || !wj_fill_aff (def, dpos, nv, d->sreg1, iv, dpos [v], depth + 1, base, has_iv, scale, cst) || *base >= 0)
			return FALSE;
		*scale *= k; *cst *= k;
		return TRUE;
	}
	default:
		return FALSE;
	}
}

/* is V, used at position BEFORE in the body, exactly iv's value there? */
static gboolean
wj_fill_is_iv (MonoInst **def, int *dpos, int nv, int v, int iv, int before)
{
	int b, h; gint64 s, c;
	return wj_fill_aff (def, dpos, nv, v, iv, before, 0, &b, &h, &s, &c) && b < 0 && h && s == 1 && c == 0;
}

/* is V, used at position BEFORE, exactly the invariant A? */
static gboolean
wj_fill_is_base (MonoInst **def, int *dpos, int nv, int v, int a, int iv, int before)
{
	int b, h; gint64 s, c;
	return wj_fill_aff (def, dpos, nv, v, iv, before, 0, &b, &h, &s, &c) && b == a && !h && c == 0;
}

#define WJ_FILL_MAXCHK 4

static void
wj_fill_run (MonoCompile *cfg)
{
	extern int mono_wasm_jit_fill;
	static const char *trace_sub;
	static int trace_init;
	gboolean trace;
	MonoBasicBlock *h;
	int nv0 = (int) cfg->next_vreg;
	int *use_bb, *dpos;
	MonoInst **def;
	if (!trace_init) { trace_sub = g_getenv ("MONO_WASM_JIT_FILL_TRACE"); trace_init = 1; }
	trace = trace_sub && *trace_sub && cfg->method && cfg->method->name && strstr (cfg->method->name, trace_sub);
#define WJ_FILL_TR(why) do { if (G_UNLIKELY (trace)) printf ("[wasm-jit fill] %s.%s BB%d/BB%d: %s\n", \
		m_class_get_name (cfg->method->klass), cfg->method->name, h->block_num, b ? b->block_num : -1, (why)); } while (0)
	/* is there a candidate at all? (a block with two predecessors, one of them a one-block latch) -- the common answer
	 * is no, and it costs one walk of the block list */
	for (h = cfg->bb_entry; h; h = h->next_bb) {
		MonoBasicBlock *x = h->in_count == 2 ? h->in_bb [0] : NULL, *y = h->in_count == 2 ? h->in_bb [1] : NULL;
		if (x && y && ((x->out_count == 1 && x->in_count == 1 && x->in_bb [0] == h) || (y->out_count == 1 && y->in_count == 1 && y->in_bb [0] == h)))
			break;
	}
	if (!h)
		return;
	use_bb = (int *) mono_mempool_alloc (cfg->mempool, sizeof (int) * (gsize) (nv0 > 0 ? nv0 : 1));
	def = (MonoInst **) mono_mempool_alloc0 (cfg->mempool, sizeof (MonoInst *) * (gsize) (nv0 > 0 ? nv0 : 1));
	dpos = (int *) mono_mempool_alloc0 (cfg->mempool, sizeof (int) * (gsize) (nv0 > 0 ? nv0 : 1));
	{
		MonoBasicBlock *ub; MonoInst *ui;
		int q;
		for (q = 0; q < nv0; ++q)
			use_bb [q] = -1;
		for (ub = cfg->bb_entry; ub; ub = ub->next_bb)
			MONO_BB_FOR_EACH_INS (ub, ui) {
				int srcs [MONO_MAX_SRC_REGS], ns = mono_inst_get_src_registers (ui, srcs), r;
				for (r = 0; r < ns; ++r) {
					int v = srcs [r];
					if (v < 0 || v >= nv0) continue;
					use_bb [v] = use_bb [v] == -1 || use_bb [v] == ub->block_num ? ub->block_num : -2;
				}
				if (MONO_IS_STORE_MEMBASE (ui) && ui->dreg >= 0 && ui->dreg < nv0)   /* a store's dreg is its base, a use */
					use_bb [ui->dreg] = use_bb [ui->dreg] == -1 || use_bb [ui->dreg] == ub->block_num ? ub->block_num : -2;
			}
	}
	for (h = cfg->bb_entry; h; h = h->next_bb) {
		MonoBasicBlock *b = NULL, *p = NULL, *exitb;
		MonoInst *br, *cmp, *ins, *st = NULL, *incr = NULL, *pterm;
		int iv, n = -1, a = -1, val = -1, es = 0, k, pos, ivpos = -1, stpos = -1, lastchk = -1;
		gint64 n_imm = 0, val_imm = 0, scale, cst;
		gboolean n_is_imm = FALSE, val_is_imm = FALSE, store_ref = FALSE, a_len_checked = FALSE, a_null_checked = FALSE;
		int chk_len [WJ_FILL_MAXCHK], nchk = 0, has_iv;
		if (h->in_count != 2 || h->out_count != 2 || h == cfg->bb_entry)
			continue;
		for (k = 0; k < 2; ++k) {
			MonoBasicBlock *c = h->in_bb [k];
			if (c != h && c->out_count == 1 && c->out_bb [0] == h && c->in_count == 1 && c->in_bb [0] == h)
				b = c;
		}
		if (!b)
			continue;
		p = h->in_bb [0] == b ? h->in_bb [1] : h->in_bb [0];
		if (p == h || p == b || p->out_count != 1 || p->out_bb [0] != h) { WJ_FILL_TR ("preheader shape"); continue; }
		exitb = h->out_bb [0] == b ? h->out_bb [1] : h->out_bb [0];
		if (exitb == b || exitb == h) { WJ_FILL_TR ("exit shape"); continue; }
		/* H: inert instructions, then the compare and the branch */
		br = h->last_ins;
		cmp = br ? br->prev : NULL;
		if (!br || !cmp || !MONO_IS_COND_BRANCH_OP (br) || (cmp->opcode != OP_ICOMPARE && cmp->opcode != OP_ICOMPARE_IMM)) { WJ_FILL_TR ("header test"); continue; }
		for (ins = h->code; ins && ins != cmp; ins = ins->next) {
			/* the poll's flag address is a constant that dies in H (an OP_PCONST here, an OP_AOTCONST in mono-aot-cross) */
			if ((ins->opcode == OP_ICONST || ins->opcode == OP_PCONST || ins->opcode == OP_AOTCONST) && ins->dreg >= 0 && ins->dreg < nv0 &&
			    use_bb [ins->dreg] == h->block_num)
				continue;
			if (ins->opcode != OP_NOP && ins->opcode != OP_IL_SEQ_POINT && ins->opcode != OP_SEQ_POINT && ins->opcode != OP_GC_SAFE_POINT &&
			    ins->opcode != OP_DUMMY_USE && ins->opcode != OP_GC_LIVENESS_DEF && ins->opcode != OP_GC_LIVENESS_USE)
				break;
		}
		if (ins != cmp) {
			if (G_UNLIKELY (trace))
				for (ins = h->code; ins; ins = ins->next)
					printf ("[wasm-jit fill]   H: %s d=%d s=%d,%d\n", wj_opname (ins->opcode), ins->dreg, ins->sreg1, ins->sreg2);
			WJ_FILL_TR ("header body");
			continue;
		}
		{
			/* the loop runs while (x OP y) holds, OP read with B as the taken or the fall-through side */
			gboolean b_taken = br->inst_true_bb == b;
			int op = br->opcode, x = cmp->sreg1, y = cmp->opcode == OP_ICOMPARE ? cmp->sreg2 : -1;
			if (!b_taken && br->inst_false_bb != b) { WJ_FILL_TR ("header targets"); continue; }
			if ((op == OP_IBLT && b_taken) || (op == OP_IBGE && !b_taken)) {          /* x < y */
				iv = x; n = y;
			} else if ((op == OP_IBGT && b_taken) || (op == OP_IBLE && !b_taken)) {   /* y < x */
				if (y < 0) { WJ_FILL_TR ("header imm on the left"); continue; }
				iv = y; n = x;
			} else { WJ_FILL_TR ("header condition"); continue; }
			if (n < 0) { n_is_imm = TRUE; n_imm = cmp->inst_imm; }
			if (iv < 0 || iv >= nv0 || (n >= nv0)) { WJ_FILL_TR ("header vregs"); continue; }
		}
		/* B: positions and definitions */
		for (k = 0; k < nv0; ++k) { def [k] = NULL; }
		pos = 0;
		{
			gboolean bad = FALSE;
			MONO_BB_FOR_EACH_INS (b, ins) {
				++pos;
				if (ins->dreg >= 0 && ins->dreg < nv0 && !MONO_IS_STORE_MEMBASE (ins) && INS_INFO (ins->opcode) [MONO_INST_DEST] != ' ') {
					def [ins->dreg] = def [ins->dreg] ? (MonoInst *) (gsize) 1 : ins;
					dpos [ins->dreg] = pos;
				}
				if (MONO_IS_STORE_MEMBASE (ins)) {
					if (st) { bad = TRUE; break; }
					st = ins; stpos = pos;
				}
			}
			if (bad || !st) { WJ_FILL_TR (bad ? "two stores" : "no store"); continue; }
		}
		if (n >= 0 && def [n]) { WJ_FILL_TR ("bound defined in the loop"); continue; }
		switch (st->opcode) {
		case OP_STOREI1_MEMBASE_REG: case OP_STOREI1_MEMBASE_IMM: es = 1; break;
		case OP_STOREI2_MEMBASE_REG: case OP_STOREI2_MEMBASE_IMM: es = 2; break;
		case OP_STOREI4_MEMBASE_REG: case OP_STOREI4_MEMBASE_IMM: es = 4; break;
		case OP_STORE_MEMBASE_REG: case OP_STORE_MEMBASE_IMM: es = 4; store_ref = TRUE; break;   /* pointer-size: may be a reference */
		default: es = 0; break;
		}
		if (!es) { WJ_FILL_TR ("store kind"); continue; }
		if (st->opcode == OP_STOREI1_MEMBASE_IMM || st->opcode == OP_STOREI2_MEMBASE_IMM || st->opcode == OP_STOREI4_MEMBASE_IMM || st->opcode == OP_STORE_MEMBASE_IMM) {
			val_is_imm = TRUE; val_imm = st->inst_imm;
		} else {
			val = st->sreg1;
			if (val < 0 || val >= nv0 || def [val] || val == iv) { WJ_FILL_TR ("value not invariant"); continue; }
		}
		/* the address: a + iv * es + vector */
		if (!wj_fill_aff (def, dpos, nv0, st->dreg, iv, stpos, 0, &a, &has_iv, &scale, &cst) || a < 0 || !has_iv || scale != es ||
		    cst + st->inst_offset != MONO_STRUCT_OFFSET (MonoArray, vector)) { WJ_FILL_TR ("address"); continue; }
		if (!vreg_is_ref (cfg, a) || vreg_is_mp (cfg, a)) { WJ_FILL_TR ("base not a reference"); continue; }
		/* the immediate value must be one byte repeated (a reference store: null) */
		if (val_is_imm) {
			guint32 u = (guint32) val_imm, rep = (u & 0xff) * (es == 1 ? 1u : es == 2 ? 0x0101u : 0x01010101u);
			if ((store_ref && u != 0) || (es == 2 && (u & 0xffff) != rep) || (es == 4 && u != rep)) { WJ_FILL_TR ("value not a repeated byte"); continue; }
		}
		/* every other instruction of B */
		{
			gboolean bad = FALSE;
			const char *why = NULL;
			pos = 0;
			MONO_BB_FOR_EACH_INS (b, ins) {
				++pos;
				if (ins == st)
					continue;
				switch (ins->opcode) {
				case OP_NOP: case OP_IL_SEQ_POINT: case OP_SEQ_POINT: case OP_GC_SAFE_POINT: case OP_NOT_NULL: case OP_DUMMY_USE:
				case OP_GC_LIVENESS_DEF: case OP_GC_LIVENESS_USE:
					continue;
				case OP_BR:
					if (ins != b->last_ins || ins->inst_target_bb != h) { bad = TRUE; why = "branch"; }
					continue;
				case OP_COMPARE_IMM: case OP_ICOMPARE_IMM: case OP_COMPARE: case OP_ICOMPARE: {
					MonoInst *ce = ins->next;
					if (!ce || !MONO_IS_COND_EXC (ce)) { bad = TRUE; why = "compare without a check"; break; }
					if ((ins->opcode == OP_COMPARE_IMM || ins->opcode == OP_ICOMPARE_IMM) && ins->inst_imm == 0 &&
					    (ce->opcode == OP_COND_EXC_EQ || ce->opcode == OP_COND_EXC_IEQ) &&
					    wj_fill_is_base (def, dpos, nv0, ins->sreg1, a, iv, pos)) {
						a_null_checked = TRUE;   /* a's null check: the guard's a != null */
					} else if ((ins->opcode == OP_COMPARE || ins->opcode == OP_ICOMPARE) &&
					           (ce->opcode == OP_COND_EXC_LE_UN || ce->opcode == OP_COND_EXC_ILE_UN ||
					            ce->opcode == OP_COND_EXC_GE_UN || ce->opcode == OP_COND_EXC_IGE_UN)) {
						/* a bounds check: (len, idx) LE_UN, or (idx, len) GE_UN, idx exactly iv */
						gboolean le = ce->opcode == OP_COND_EXC_LE_UN || ce->opcode == OP_COND_EXC_ILE_UN;
						int lenv = le ? ins->sreg1 : ins->sreg2, idxv = le ? ins->sreg2 : ins->sreg1;
						MonoInst *ld = (lenv >= 0 && lenv < nv0) ? def [lenv] : NULL;
						if (!wj_fill_is_iv (def, dpos, nv0, idxv, iv, pos)) { bad = TRUE; why = "bounds check index"; break; }
						if (ld && ld != (MonoInst *) (gsize) 1 && ld->opcode == OP_LOADI4_MEMBASE && dpos [lenv] < pos &&
						    ld->inst_offset == MONO_STRUCT_OFFSET (MonoArray, max_length) && wj_fill_is_base (def, dpos, nv0, ld->sreg1, a, iv, dpos [lenv]))
							a_len_checked = TRUE;   /* a's own length: the guard's n <= a.length */
						else if (!ld && lenv >= 0 && lenv < nv0 && nchk < WJ_FILL_MAXCHK)
							chk_len [nchk++] = lenv;   /* an invariant length: the guard checks n against it too */
						else { bad = TRUE; why = "bounds check length"; break; }
					} else { bad = TRUE; why = "check kind"; break; }
					lastchk = pos + 1;
					ins = ce; ++pos;   /* the check is consumed with its compare */
					continue;
				}
				case OP_LOADI4_MEMBASE:
					/* only a's length, for a bounds check (validated there); its value stays in B */
					if (ins->inst_offset != MONO_STRUCT_OFFSET (MonoArray, max_length) || !wj_fill_is_base (def, dpos, nv0, ins->sreg1, a, iv, pos)) { bad = TRUE; why = "load"; }
					break;
				case OP_MOVE: case OP_SEXT_I4: case OP_ZEXT_I4:
				case OP_IADD: case OP_IADD_IMM: case OP_ADD_IMM:
				case OP_SHL_IMM: case OP_ISHL_IMM: case OP_MUL_IMM: case OP_IMUL_IMM: case OP_ICONST:
					break;
				default:
					bad = TRUE; why = "instruction"; break;
				}
				if (bad)
					break;
				/* a definition: iv's increment, or a value that dies in B */
				if (ins->dreg == iv) {
					if (incr) { bad = TRUE; why = "iv defined twice"; break; }
					incr = ins; ivpos = pos;
				} else if (ins->dreg >= 0 && ins->dreg < nv0 && INS_INFO (ins->opcode) [MONO_INST_DEST] != ' ' &&
				           use_bb [ins->dreg] != b->block_num && use_bb [ins->dreg] != -1) {
					bad = TRUE; why = "a value of the body used outside it"; break;
				}
			}
			if (bad) { WJ_FILL_TR (why ? why : "body"); continue; }
		}
		/* the increment: iv = iv + 1, directly or through t = iv + 1; iv = t (t read nowhere else), after the store and the
		 * checks, so every use of iv in B reads this iteration's value */
		if (!incr || ivpos < stpos || ivpos < lastchk) { WJ_FILL_TR ("increment position"); continue; }
		{
			MonoInst *add = incr;
			if (incr->opcode == OP_MOVE) {
				int t = incr->sreg1;
				add = (t >= 0 && t < nv0 && def [t] && def [t] != (MonoInst *) (gsize) 1) ? def [t] : NULL;
				if (add && use_bb [t] != b->block_num)
					add = NULL;   /* t must die in B */
			}
			if (!add || (add->opcode != OP_IADD_IMM && add->opcode != OP_ADD_IMM) || add->inst_imm != 1 || add->sreg1 != iv) { WJ_FILL_TR ("increment"); continue; }
			/* iv read after its redefinition would read the next iteration's value */
			{
				gboolean late = FALSE;
				pos = 0;
				MONO_BB_FOR_EACH_INS (b, ins) {
					int srcs [MONO_MAX_SRC_REGS], ns = mono_inst_get_src_registers (ins, srcs), r;
					++pos;
					if (pos <= ivpos)
						continue;
					for (r = 0; r < ns; ++r)
						if (srcs [r] == iv) late = TRUE;
				}
				if (late) { WJ_FILL_TR ("iv read after the increment"); continue; }
			}
		}
		/* the guard, in P before its jump to H */
		pterm = (p->last_ins && p->last_ins->opcode == OP_BR) ? p->last_ins : NULL;
		if (p->last_ins && !pterm && (MONO_IS_BRANCH_OP (p->last_ins) || MONO_IS_COND_BRANCH_OP (p->last_ins))) { WJ_FILL_TR ("preheader ends in a branch"); continue; }
		if (!pterm && p->next_bb != h) { WJ_FILL_TR ("preheader falls elsewhere"); continue; }
		{
			MonoInst *ni;
			int shift = es == 1 ? 0 : es == 2 ? 1 : 2;
			int vn, vv, ok, t, cnt, nb, m, z, dst, nbm, dstm, cntm, ivn;
#define WJ_FILL_ADD(I) do { if (pterm) mono_bblock_insert_before_ins (p, pterm, (I)); else MONO_ADD_INS (p, (I)); } while (0)
#define WJ_FILL_NEW(OP, D, S1, S2, IMM) do { MONO_INST_NEW (cfg, ni, (OP)); ni->dreg = (D); ni->sreg1 = (S1); ni->sreg2 = (S2); \
		ni->inst_imm = (IMM); ni->type = STACK_I4; ni->cil_code = br->cil_code; WJ_FILL_ADD (ni); } while (0)
#define WJ_FILL_CC(CMPOP, A, B, IMM, SETOP, D) do { WJ_FILL_NEW ((CMPOP), -1, (A), (B), (IMM)); WJ_FILL_NEW ((SETOP), (D), -1, -1, 0); } while (0)
			/* every temporary is defined once; ok accumulates through a fresh vreg per term */
#define WJ_FILL_AND(TERM) do { int _o = (int) alloc_ireg (cfg); WJ_FILL_NEW (OP_IAND, _o, ok, (TERM), 0); ok = _o; } while (0)
			if (n_is_imm) { vn = (int) alloc_ireg (cfg); WJ_FILL_NEW (OP_ICONST, vn, -1, -1, 0); ni->inst_c0 = n_imm; } else vn = n;
			if (val_is_imm) { vv = (int) alloc_ireg (cfg); WJ_FILL_NEW (OP_ICONST, vv, -1, -1, 0); ni->inst_c0 = val_imm; } else vv = val;
			ok = (int) alloc_ireg (cfg);
			WJ_FILL_CC (OP_ICOMPARE, iv, vn, 0, OP_ICLT, ok);                          /* iv < n */
			t = (int) alloc_ireg (cfg);
			WJ_FILL_CC (OP_ICOMPARE_IMM, iv, -1, 0, OP_ICGE, t);                       /* iv >= 0 */
			WJ_FILL_AND (t);
			t = (int) alloc_ireg (cfg);
			WJ_FILL_CC (OP_ICOMPARE_IMM, a, -1, 0, OP_ICNEQ, t);                       /* a != null */
			WJ_FILL_AND (t);
			{
				int len = (int) alloc_ireg (cfg);
				/* read even when a is null: linear memory at 12 is mapped, and ok is already 0 */
				MONO_INST_NEW (cfg, ni, OP_LOADI4_MEMBASE); ni->dreg = len; ni->inst_basereg = a;
				ni->inst_offset = MONO_STRUCT_OFFSET (MonoArray, max_length); ni->type = STACK_I4; ni->cil_code = br->cil_code; WJ_FILL_ADD (ni);
				t = (int) alloc_ireg (cfg);
				WJ_FILL_CC (OP_ICOMPARE, vn, len, 0, OP_ICLE_UN, t);                   /* n <= a.length */
				WJ_FILL_AND (t);
			}
			for (k = 0; k < nchk; ++k) {
				t = (int) alloc_ireg (cfg);
				WJ_FILL_CC (OP_ICOMPARE, vn, chk_len [k], 0, OP_ICLE_UN, t);          /* n <= each length B checks */
				WJ_FILL_AND (t);
			}
			cnt = (int) alloc_ireg (cfg);
			WJ_FILL_NEW (OP_ISUB, cnt, vn, iv, 0);
			nb = (int) alloc_ireg (cfg);
			if (shift) WJ_FILL_NEW (OP_ISHL_IMM, nb, cnt, -1, shift); else WJ_FILL_NEW (OP_MOVE, nb, cnt, -1, 0);
			t = (int) alloc_ireg (cfg);
			WJ_FILL_CC (OP_ICOMPARE_IMM, nb, -1, mono_wasm_jit_fill, OP_ICGE_UN, t);  /* worth a memory.fill */
			WJ_FILL_AND (t);
			if (!val_is_imm && (es > 1 || store_ref)) {
				/* v must be one byte repeated (a reference: null) */
				int cmpv = vv;
				t = (int) alloc_ireg (cfg);
				if (store_ref) {
					WJ_FILL_CC (OP_ICOMPARE_IMM, vv, -1, 0, OP_ICEQ, t);
				} else {
					int lo = (int) alloc_ireg (cfg), rep = (int) alloc_ireg (cfg);
					WJ_FILL_NEW (OP_IAND_IMM, lo, vv, -1, 0xff);
					WJ_FILL_NEW (OP_IMUL_IMM, rep, lo, -1, es == 2 ? 0x0101 : 0x01010101);
					if (es == 2) { cmpv = (int) alloc_ireg (cfg); WJ_FILL_NEW (OP_IAND_IMM, cmpv, vv, -1, 0xffff); }
					WJ_FILL_CC (OP_ICOMPARE, cmpv, rep, 0, OP_ICEQ, t);
				}
				WJ_FILL_AND (t);
			}
			/* m = -ok: all ones when the fill runs, else 0, which masks its length and address to 0 (memory.fill traps on
			 * an address past the memory even at length 0) */
			z = (int) alloc_ireg (cfg);
			WJ_FILL_NEW (OP_ICONST, z, -1, -1, 0); ni->inst_c0 = 0;
			m = (int) alloc_ireg (cfg);
			WJ_FILL_NEW (OP_ISUB, m, z, ok, 0);
			nbm = (int) alloc_ireg (cfg);
			WJ_FILL_NEW (OP_IAND, nbm, nb, m, 0);
			{
				int d0 = (int) alloc_ireg (cfg), d1 = (int) alloc_ireg (cfg);
				dst = (int) alloc_ireg (cfg);
				if (shift) WJ_FILL_NEW (OP_ISHL_IMM, d0, iv, -1, shift); else WJ_FILL_NEW (OP_MOVE, d0, iv, -1, 0);
				WJ_FILL_NEW (OP_IADD, d1, d0, a, 0);
				WJ_FILL_NEW (OP_IADD_IMM, dst, d1, -1, MONO_STRUCT_OFFSET (MonoArray, vector));
			}
			dstm = (int) alloc_ireg (cfg);
			WJ_FILL_NEW (OP_IAND, dstm, dst, m, 0);
			MONO_INST_NEW (cfg, ni, OP_WASM_JIT_MEMFILL);
			ni->dreg = -1; ni->sreg1 = dstm; ni->sreg2 = vv; ni->sreg3 = nbm; ni->cil_code = br->cil_code;
			WJ_FILL_ADD (ni);
			/* iv += (n - iv) & m: n when the fill ran, so H exits at once */
			cntm = (int) alloc_ireg (cfg);
			WJ_FILL_NEW (OP_IAND, cntm, cnt, m, 0);
			ivn = (int) alloc_ireg (cfg);
			WJ_FILL_NEW (OP_IADD, ivn, iv, cntm, 0);
			WJ_FILL_NEW (OP_MOVE, iv, ivn, -1, 0);
#undef WJ_FILL_AND
#undef WJ_FILL_CC
#undef WJ_FILL_NEW
#undef WJ_FILL_ADD
		}
		mono_wasm_jit_counters [WJC_FILL_LOOPS]++;
		WJ_FILL_TR (a_len_checked ? "versioned (the body checked a's length)" : a_null_checked ? "versioned (the body checked a for null)" : "versioned");
	}
#undef WJ_FILL_TR
}

/* APPLY = FALSE: the census (MONO_WASM_JIT_S4C), which prints. APPLY = TRUE: every load found available is rewritten
 * into a typed move from the vreg holding it, under the strict invariant set; nothing is printed. */
static int
wj_s4_run (MonoCompile *cfg, const char *mname, int nvreg, gboolean apply, gboolean calls_kill, gboolean may_alloc)
{
	MonoBasicBlock *bb;
	MonoInst *ins;
	guint8 *cls, *bad;
	int i, this_dreg, nbb = 0, nrows = 0, caprows = 256;
	WjS4Tab **exits, *cur;   /* exits [b]: set once block b is done, and read only then */
	int *order;
	WjS4Row *rows;
	gint64 tl = 0, tr = 0, th = 0;
	extern int mono_wasm_jit_s4;
	gboolean s4_meet = (mono_wasm_jit_s4 & 4) != 0, s4_ckey = (mono_wasm_jit_s4 & 8) != 0;
	/* S4 & 16: value-kind aliasing (wj_s4_kind); not in CoreLib, where explicit layouts and Unsafe.As punning live */
	gboolean s4_kind = (mono_wasm_jit_s4 & 16) != 0 && cfg->method && m_class_get_image (cfg->method->klass) != mono_defaults.corlib;
	/* S4 & 32 (G3, findings M49): a load the loop summary proves invariant moves to the loop's preheader (applying only) */
	gboolean s4_hoist = apply && (mono_wasm_jit_s4 & 32) != 0;
	/* S4 & 128: cold-edge compensation (wj_s4_cold_pred). Applying, it allocates vregs, so only a caller that has not sized
	 * its per-vreg arrays yet may ask for it (the emitter's early call); the census counts a pending entry's hits as removable */
	gboolean s4_comp = (mono_wasm_jit_s4 & 128) != 0 && (!apply || may_alloc);
	WjS4Comp *comps = NULL;
	int ncomp = 0, capcomp = 0;
	guint8 *ndef = NULL;
	MonoInst **hz_ins = NULL; MonoBasicBlock **hz_from = NULL, **hz_to = NULL;
	int nhz = 0, caphz = 0;
	guint8 *kc = NULL;   /* S4 & 8: kc [v] = v is a constant base keyed by its value kv [v] */
	gssize *kv = NULL;
	if (nvreg <= 0 || !cfg->header)
		return 0;
	cls = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
	bad = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
	this_dreg = (mono_method_signature_internal (cfg->method)->hasthis && cfg->args [0] && !m_class_is_valuetype (cfg->method->klass)) ? cfg->args [0]->dreg : -1;
	/* base classes: OBJ is mono's structural mark (or a reference type's `this`); VT / KLASS / CONST need EVERY def to
	 * be that shape, iterated to a fixed point because a VT is defined from an OBJ and a KLASS from a VT */
	for (i = 0; i < nvreg; ++i)
		if ((vreg_is_ref (cfg, i) && !vreg_is_mp (cfg, i)) || i == this_dreg)
			cls [i] = WJ_S4_OBJ;
	{
		int pass, changed = 1;
		guint8 *tent = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
		for (pass = 0; changed && pass < 4; ++pass) {
			changed = 0;
			memset (tent, 0, (gsize) nvreg); memset (bad, 0, (gsize) nvreg);
			for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
				MONO_BB_FOR_EACH_INS (bb, ins) {
					int d = ins->dreg, b = ins->sreg1, want;
					if (d < 0 || d >= nvreg || cls [d] == WJ_S4_OBJ)
						continue;
					if (ins->opcode == OP_LOAD_MEMBASE && ins->inst_offset == 0 && b >= 0 && b < nvreg && cls [b] == WJ_S4_OBJ)
						want = WJ_S4_VT;
					else if (ins->opcode == OP_LOAD_MEMBASE && ins->inst_offset == MONO_STRUCT_OFFSET (MonoVTable, klass) && b >= 0 && b < nvreg && cls [b] == WJ_S4_VT)
						want = WJ_S4_KLASS;
					else if (ins->opcode == OP_ICONST || ins->opcode == OP_PCONST)
						want = WJ_S4_CONST;
					else
						want = -1;
					if (want < 0 || (tent [d] && tent [d] != want))
						bad [d] = 1;
					else
						tent [d] = (guint8) want;
				}
			for (i = 0; i < nvreg; ++i)
				if (cls [i] != WJ_S4_OBJ) {
					guint8 nv = (!bad [i] && tent [i]) ? tent [i] : WJ_S4_UNK;
					if (nv != cls [i]) { cls [i] = nv; changed = 1; }
				}
		}
	}
	/* S4 & 64 (findings M53): a load's base is matched through copies. A vreg with exactly one def, an OP_MOVE from another
	 * single-def vreg, neither a variable, holds that vreg's value for its whole life, so `v2 = MOVE v1; load [v2 + off]` finds
	 * the entry of `load [v1 + off]` (javac's re-read of a field in each arm of `c ? a.f.x : b.f.x` reaches S4 that way). */
	int *canon = NULL;
	if (mono_wasm_jit_s4 & 64) {
		guint8 *nd1 = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
		int pass, chg = 1;
		canon = (int *) mono_mempool_alloc (cfg->mempool, sizeof (int) * (gsize) nvreg);
		for (i = 0; i < nvreg; ++i)
			canon [i] = i;
		for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
			MONO_BB_FOR_EACH_INS (bb, ins)
				if (ins->dreg >= 0 && ins->dreg < nvreg && !MONO_IS_STORE_MEMBASE (ins) && nd1 [ins->dreg] < 2)
					nd1 [ins->dreg]++;
		for (pass = 0; chg && pass < 8; ++pass) {
			chg = 0;
			for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
				MONO_BB_FOR_EACH_INS (bb, ins) {
					int d = ins->dreg, sv = ins->sreg1;
					if (ins->opcode != OP_MOVE || d < 0 || d >= nvreg || sv < 0 || sv >= nvreg || nd1 [d] != 1 || nd1 [sv] != 1 ||
					    cls [d] != cls [sv] || get_vreg_to_inst (cfg, d) || get_vreg_to_inst (cfg, sv) || canon [d] == canon [sv])
						continue;
					canon [d] = canon [sv];
					chg = 1;
				}
		}
	}
	if (s4_ckey) {
		/* exactly one def, a PCONST / ICONST, and not a variable (whose value may also come from an argument or an
		 * address taken elsewhere): every use then sees that one value */
		guint8 *nd = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
		kc = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
		kv = (gssize *) mono_mempool_alloc0 (cfg->mempool, sizeof (gssize) * (gsize) nvreg);
		for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
			MONO_BB_FOR_EACH_INS (bb, ins) {
				int d = ins->dreg;
				if (d < 0 || d >= nvreg || MONO_IS_STORE_MEMBASE (ins))
					continue;
				if (nd [d] < 2) nd [d]++;
				if (ins->opcode == OP_ICONST || ins->opcode == OP_PCONST)
					kv [d] = (gssize) ins->inst_c0;
				else
					nd [d] = 2;
			}
		for (i = 0; i < nvreg; ++i)
			kc [i] = cls [i] == WJ_S4_CONST && nd [i] == 1 && !get_vreg_to_inst (cfg, i);
	}
	for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
		nbb = MAX (nbb, bb->block_num + 1);
	exits = (WjS4Tab **) mono_mempool_alloc0 (cfg->mempool, sizeof (WjS4Tab *) * (gsize) (nbb ? nbb : 1));
	order = (int *) mono_mempool_alloc0 (cfg->mempool, sizeof (int) * (gsize) (nbb ? nbb : 1));
	for (i = 0; i < nbb; ++i) order [i] = -1;
	cur = (WjS4Tab *) mono_mempool_alloc0 (cfg->mempool, sizeof (WjS4Tab));
	rows = (WjS4Row *) g_malloc0 (sizeof (WjS4Row) * (gsize) caprows);
	{
		int ord = 0;
		for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
			order [bb->block_num] = ord++;
	}
	/* loops: a load is hoistable when nothing in its loop can kill it (same rules). One summary per natural loop
	 * (mono's loop_blocks, on the header), and each block's INNERMOST loop = the containing one with fewest blocks.
	 * Stale loop info (a listed block no longer in the CFG) drops the loop. */
	WjS4Loop *loops = NULL;
	int *inner = NULL, nloops = 0;
	if (cfg->comp_done & MONO_COMP_LOOPS) {
		MonoBasicBlock *h;
		for (h = cfg->bb_entry; h; h = h->next_bb)
			if (h->loop_blocks) nloops++;
		if ((guint64) nloops * (guint64) nvreg > (8u << 20))
			nloops = 0;   /* a byte per vreg and loop: a method this size does without the hoists */
		if (nloops) {
			int li_ = 0;
			loops = (WjS4Loop *) mono_mempool_alloc0 (cfg->mempool, sizeof (WjS4Loop) * (gsize) nloops);
			inner = (int *) mono_mempool_alloc0 (cfg->mempool, sizeof (int) * (gsize) (nbb ? nbb : 1));
			for (i = 0; i < nbb; ++i) inner [i] = -1;
			for (h = cfg->bb_entry; h; h = h->next_bb) {
				WjS4Loop *L;
				GList *l;
				gboolean stale = FALSE;
				if (!h->loop_blocks)
					continue;
				L = &loops [li_];
				L->def = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
				L->h = h;
				for (l = h->loop_blocks; l; l = l->next) {
					MonoBasicBlock *lb = (MonoBasicBlock *) l->data;
					MonoInst *li;
					if (!lb || lb->block_num >= nbb || order [lb->block_num] < 0) { stale = TRUE; break; }
					L->nblocks++;
					MONO_BB_FOR_EACH_INS (lb, li) {
						if (MONO_IS_STORE_MEMBASE (li)) {
							int sb = li->dreg;
							if (L->nst == WJ_S4_LSTORES || sb < 0 || sb >= nvreg) L->clob = TRUE;
							else { WjS4St *st = &L->st [L->nst++]; st->base = sb; st->off = (gint32) li->inst_offset; st->sz = wj_s4_size (li->opcode); st->cls = cls [sb]; st->kind = s4_kind ? (guint8) wj_s4_kind (li->opcode) : 0; }
							continue;
						}
						/* S4 & 32: a loop's safepoint poll runs no managed code, and what the shadow frame holds is pinned, so a
						 * field value read before it is still the field's value after it (the poll stays a GC point) */
						if (s4_hoist && li->opcode == OP_GC_SAFE_POINT)
							continue;
						if ((li->flags & MONO_INST_VOLATILE) || (wj_s4_is_call (li) ? calls_kill : wj_ins_clobbers_mem (li)))
							L->clob = TRUE;
						if (li->dreg >= 0 && li->dreg < nvreg)
							L->def [li->dreg] = 1;
					}
				}
				if (stale)
					continue;   /* li_ not advanced: the slot is reused */
				for (l = h->loop_blocks; l; l = l->next) {
					MonoBasicBlock *lb = (MonoBasicBlock *) l->data;
					int cur_ = inner [lb->block_num];
					if (cur_ < 0 || loops [cur_].nblocks > L->nblocks)
						inner [lb->block_num] = li_;
				}
				li_++;
			}
			nloops = li_;
		}
	}
	for (bb = cfg->bb_entry; bb; bb = bb->next_bb) {
		gboolean inherit = bb->in_count == 1 && bb->in_bb [0] && !(bb->flags & BB_EXCEPTION_HANDLER) &&
			bb->in_bb [0]->block_num < nbb && order [bb->in_bb [0]->block_num] >= 0 &&
			order [bb->in_bb [0]->block_num] < order [bb->block_num];
		if (inherit)
			wj_s4_tab_load (cur, exits [bb->in_bb [0]->block_num]);
		else
			cur->n = 0;
		/* S4 & 4: a join whose predecessors are all done starts from what EVERY one of them holds, under the same
		 * entry (base, offset, opcode, and the same value vreg): on each incoming path that vreg holds the load. */
		if (!inherit && (s4_meet || s4_comp) && bb->in_count >= 2 && !(bb->flags & BB_EXCEPTION_HANDLER)) {
			int p, ok = 1, ncold = 0, h0 = -1;
			for (p = 0; p < bb->in_count && ok; ++p) {
				MonoBasicBlock *pb = bb->in_bb [p];
				ok = pb && pb->block_num < nbb && order [pb->block_num] >= 0 && order [pb->block_num] < order [bb->block_num];
			}
			if (ok && s4_comp)
				for (p = 0; p < bb->in_count; ++p) {
					if (wj_s4_cold_pred (bb->in_bb [p], bb))
						ncold++;
					else if (h0 < 0)
						h0 = p;
				}
			if (ok && ncold && h0 >= 0) {
				/* S4 & 128: the meet of the hot predecessors (each in this join's region: the moves go there) */
				int q, r, j;
				wj_s4_tab_load (cur, exits [bb->in_bb [h0]->block_num]);
				for (p = 0; p < bb->in_count && cur->n; ++p) {
					MonoBasicBlock *pb = bb->in_bb [p];
					const WjS4Tab *o;
					if (wj_s4_cold_pred (pb, bb))
						continue;
					if (pb->region != bb->region) {
						cur->n = 0;
						break;
					}
					if (p == h0)
						continue;
					o = exits [pb->block_num];
					for (q = 0, j = 0; q < cur->n; ++q) {
						WjS4Ent *e = &cur->e [q];
						for (r = 0; r < o->n; ++r)
							if (o->e [r].op == e->op && o->e [r].base == e->base && o->e [r].off == e->off && o->e [r].val == e->val)
								break;
						if (r < o->n) {
							e->inv = e->inv && o->e [r].inv;
							cur->e [j++] = *e;
						}
					}
					cur->n = j;
				}
				/* an entry every cold predecessor holds too stays as it is; any other is pending, if its reload is admitted */
				for (q = 0, j = 0; q < cur->n; ++q) {
					WjS4Ent *e = &cur->e [q];
					gboolean all = TRUE;
					for (p = 0; p < bb->in_count && all; ++p) {
						const WjS4Tab *o;
						if (!wj_s4_cold_pred (bb->in_bb [p], bb))
							continue;
						o = exits [bb->in_bb [p]->block_num];
						for (r = 0; r < o->n; ++r)
							if (o->e [r].op == e->op && o->e [r].base == e->base && o->e [r].off == e->off && o->e [r].val == e->val)
								break;
						all = r < o->n;
					}
					if (!all) {
						if (ncomp == WJ_S4_COMP_MAX || !wj_s4_comp_ok (cls, e))
							continue;
						if (ncomp == capcomp) {
							capcomp = capcomp ? capcomp * 2 : 16;
							comps = (WjS4Comp *) g_realloc (comps, sizeof (WjS4Comp) * (gsize) capcomp);
						}
						comps [ncomp].op = e->op; comps [ncomp].base = e->base; comps [ncomp].off = e->off;
						comps [ncomp].hval = e->val; comps [ncomp].m = -1; comps [ncomp].j = bb;
						e->val = WJ_S4_PEND (ncomp);   /* inv kept: an invariant reloads to the same value */
						ncomp++;
						if (apply)
							wj_count (WJC_S4_COMP_PENDING);
					}
					cur->e [j++] = *e;
				}
				cur->n = j;
			} else if (ok && s4_meet) {
				wj_s4_tab_load (cur, exits [bb->in_bb [0]->block_num]);
				for (p = 1; p < bb->in_count && cur->n; ++p) {
					const WjS4Tab *o = exits [bb->in_bb [p]->block_num];
					int q, r, j = 0;
					for (q = 0; q < cur->n; ++q) {
						WjS4Ent *e = &cur->e [q];
						for (r = 0; r < o->n; ++r) {
							const WjS4Ent *f = &o->e [r];
							if (f->op == e->op && f->base == e->base && f->off == e->off && f->val == e->val)
								break;
						}
						if (r < o->n) {
							e->inv = e->inv && o->e [r].inv;
							cur->e [j++] = *e;
						}
					}
					cur->n = j;
				}
				if (apply && cur->n)
					wj_count (WJC_S4_MEET);
			}
		}
		MONO_BB_FOR_EACH_INS (bb, ins) {
			int hit = 0, hoist = 0;
			if (wj_s4_is_load (ins->opcode) && ins->sreg1 >= 0 && ins->sreg1 < nvreg && !(ins->flags & MONO_INST_VOLATILE)) {
				int b0 = ins->sreg1, b = canon ? canon [b0] : b0, k;
				guint8 ec = wj_s4_entcls (cls, b, (gint32) ins->inst_offset);
				gboolean lck = kc && kc [b];
				gssize lcv = lck ? kv [b] : 0;
				for (k = 0; k < cur->n; ++k)
					if (cur->e [k].op == ins->opcode && cur->e [k].off == (gint32) ins->inst_offset &&
					    (cur->e [k].base == b || (lck && cur->e [k].ck && cur->e [k].cv == lcv))) { hit = 1; break; }
				/* S4 & 128: a pending entry's value lives in the vreg its first hit materializes */
				int hit_val = hit ? cur->e [k].val : -1;
				if (hit && apply && WJ_S4_IS_PEND (hit_val)) {
					hit_val = wj_s4_comp_mat (cfg, comps, WJ_S4_PIDX (hit_val), ins->type);
					if (hit_val < 0) {   /* a chain past 16 links: drop the entry, and this load stays a load */
						memmove (&cur->e [k], &cur->e [k + 1], sizeof (WjS4Ent) * (gsize) (cur->n - k - 1));
						cur->n--;
						hit = 0;
					} else
						wj_count (WJC_S4_COMP_HITS);
				}
				/* LICM: against the precomputed summary of bb's innermost natural loop */
				if (!hit && inner && bb->block_num < nbb && inner [bb->block_num] >= 0) {
					WjS4Loop *L = &loops [inner [bb->block_num]];
					if (!L->def [b] && !L->def [b0]) {   /* b0: the instruction's own base register, which a hoist reads */
						if (wj_s4_invariant (cls, b, (gint32) ins->inst_offset))
							hoist = 1;
						else if (!L->clob && ec != 8) {
							int q, ok = 1;
							for (q = 0; q < L->nst && ok; ++q) {
								WjS4St *st = &L->st [q];
								gint32 lo = (gint32) ins->inst_offset, hi = lo + wj_s4_size (ins->opcode);
								if (st->cls != WJ_S4_OBJ && st->cls != WJ_S4_CONST) ok = 0;
								else if (st->cls == WJ_S4_OBJ && ec == 1 && st->off < hi && lo < st->off + st->sz &&
									 (!st->kind || !wj_s4_kind (ins->opcode) || st->kind == wj_s4_kind (ins->opcode))) ok = 0;
								else if (st->cls == WJ_S4_CONST && ec == 4 && st->base == b && st->off < hi && lo < st->off + st->sz) ok = 0;
							}
							hoist = ok;
						}
					}
				}
				/* record the verdict at the load's origin (as wj_origin_ins names it) */
				{
					const char *meth = mname;
					gint32 il = -1;
					const guint8 *ip = ins->cil_code;
					int r;
					if (ip && ip >= cfg->header->code && ip < cfg->header->code + cfg->header->code_size)
						il = (gint32) (ip - cfg->header->code);
					else if (ip) {
						WjOriginInl *it;
						meth = "?inl";
						for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next)
							if (ip >= it->code && ip < it->code + it->size) { meth = it->name; il = (gint32) (ip - it->code); break; }
					}
					for (r = 0; r < nrows; ++r)
						if (rows [r].il == il && rows [r].op == ins->opcode && rows [r].meth == meth) break;
					if (r == nrows) {
						if (nrows == caprows) { caprows *= 2; rows = (WjS4Row *) g_realloc (rows, sizeof (WjS4Row) * (gsize) caprows); }
						memset (&rows [r], 0, sizeof (WjS4Row)); rows [r].meth = meth; rows [r].il = il; rows [r].op = ins->opcode; nrows++;
					}
					rows [r].n++; tl++;
					if (hit) { rows [r].rem++; tr++; rows [r].mask |= ec; }
					else if (hoist) { rows [r].hoist++; th++; rows [r].mask |= ec; }
				}
				if (apply) {
					wj_count (WJC_S4_SEEN);
					if (hit) {
						/* the value is in hit_val on every path into here: the load becomes a move */
						int mv = ins->opcode == OP_LOADR8_MEMBASE ? OP_FMOVE :
						         ins->opcode == OP_LOADR4_MEMBASE ? (cfg->r4fp ? OP_RMOVE : OP_FMOVE) :
						         ins->opcode == OP_LOADI8_MEMBASE ? OP_LMOVE : OP_MOVE;
						ins->opcode = mv;
						ins->sreg1 = hit_val;
						ins->inst_offset = 0;
						ins->flags &= ~MONO_INST_FAULT;   /* the first load of this base already null-checked it */
						wj_count (WJC_S4_REWRITTEN);
						if (cur->e [k].base != b)
							wj_count (WJC_S4_CKEY);
					}
				}
				if (s4_hoist && hoist && !hit && ins->dreg >= 0 && ins->dreg < nvreg) {
					/* the loop's preheader: the header's one predecessor outside the loop, flowing only into the header */
					WjS4Loop *L = &loops [inner [bb->block_num]];
					MonoBasicBlock *h = L->h, *pre = NULL;
					int p, npre = 0;
					if (!ndef) {
						MonoBasicBlock *db; MonoInst *di;
						ndef = (guint8 *) mono_mempool_alloc0 (cfg->mempool, (gsize) nvreg);
						for (db = cfg->bb_entry; db; db = db->next_bb)
							MONO_BB_FOR_EACH_INS (db, di)
								if (di->dreg >= 0 && di->dreg < nvreg && !MONO_IS_STORE_MEMBASE (di) && ndef [di->dreg] < 2)
									ndef [di->dreg]++;
					}
					for (p = 0; h && p < h->in_count; ++p) {
						MonoBasicBlock *pb = h->in_bb [p];
						GList *l;
						gboolean inloop = FALSE;
						for (l = h->loop_blocks; l && !inloop; l = l->next)
							inloop = l->data == pb;
						if (!inloop) { pre = pb; npre++; }
					}
					if (npre == 1 && pre->out_count == 1 && pre->region == bb->region && !(pre->flags & BB_EXCEPTION_HANDLER) &&
					    ndef [ins->dreg] == 1 && !get_vreg_to_inst (cfg, ins->dreg) && !(ins->flags & MONO_INST_VOLATILE)) {
						if (nhz == caphz) {
							caphz = caphz ? caphz * 2 : 16;
							hz_ins = (MonoInst **) g_realloc (hz_ins, sizeof (gpointer) * (gsize) caphz);
							hz_from = (MonoBasicBlock **) g_realloc (hz_from, sizeof (gpointer) * (gsize) caphz);
							hz_to = (MonoBasicBlock **) g_realloc (hz_to, sizeof (gpointer) * (gsize) caphz);
						}
						hz_ins [nhz] = ins; hz_from [nhz] = bb; hz_to [nhz] = pre; nhz++;
					}
				}
				/* the def kills, then the load becomes available */
				wj_s4_kill_vreg (cur, ins->dreg);
				if (!hit && ins->dreg >= 0 && ins->dreg != b) {
					WjS4Ent *e;
					if (cur->n == WJ_S4_ENTS) { memmove (&cur->e [0], &cur->e [1], sizeof (WjS4Ent) * (WJ_S4_ENTS - 1)); cur->n--; }
					e = &cur->e [cur->n++];
					e->op = ins->opcode; e->base = b; e->off = (gint32) ins->inst_offset; e->val = ins->dreg;
					e->ck = lck; e->cv = lcv;
					e->inv = apply ? wj_s4_invariant_strict (cls, b, (gint32) ins->inst_offset) : wj_s4_invariant (cls, b, (gint32) ins->inst_offset);
					e->cls = ec;
				}
				continue;
			}
			if (MONO_IS_STORE_MEMBASE (ins)) {
				int sb = ins->dreg;
				if (sb >= 0 && sb < nvreg)
					wj_s4_kill_store (cur, cls, sb, (gint32) ins->inst_offset, wj_s4_size (ins->opcode), s4_ckey, kc && kc [sb], kc ? kv [sb] : 0,
						s4_kind ? wj_s4_kind (ins->opcode) : 0);
				else
					wj_s4_kill_all (cur);
				continue;   /* a store's dreg is its base, not a def */
			}
			/* the oracle must bypass wj_ins_clobbers_mem for calls too: its GC-point fallback clears the table on every
			 * call, which made the first S4C=2 build print byte-identical HGVN and HGVN_NC rows (R417) */
			if ((ins->flags & MONO_INST_VOLATILE) || (wj_s4_is_call (ins) ? calls_kill : wj_ins_clobbers_mem (ins)))
				wj_s4_kill_all (cur);
			if (ins->dreg >= 0)
				wj_s4_kill_vreg (cur, ins->dreg);
		}
		if (bb->block_num < nbb)
			exits [bb->block_num] = wj_s4_tab_keep (cfg, cur);
	}
	if (!apply) {
		/* calls_kill = FALSE is the R417 ORACLE (MONO_WASM_JIT_S4C=2): a call kills nothing but what stores, atomics,
		 * barriers and volatile accesses kill -- i.e. every callee summarised perfectly as writing no field the caller
		 * cached. An UPPER BOUND for call-effect summaries (plan lever B10), never a transformation: tagged _NC2 (the
		 * first build's _NC rows were the plain census, see the kill test above). */
		const char *tag = calls_kill ? "WASM_JIT_HGVN" : "WASM_JIT_HGVN_NC2";
		for (i = 0; i < nrows; ++i)
			if (rows [i].rem + rows [i].hoist > 0)
				printf ("%s\t%d\t%s\t%d\t%s\t%d\t%d\t%d\t%u\n", tag, cfg->wasm_jit_tier, rows [i].meth ? rows [i].meth : "?",
					rows [i].il, wj_opname (rows [i].op), rows [i].n, rows [i].rem, rows [i].hoist, (unsigned) rows [i].mask);
		printf ("%s_M\t%d\t%s\t%lld\t%lld\t%lld\n", tag, cfg->wasm_jit_tier, mname ? mname : "?", (long long) tl, (long long) tr, (long long) th);
	}
	/* S4 & 32: move the recorded loads, after the walk (moving one mid-walk would carry the iteration into the preheader). A load
	 * from a base that may be null reads low linear memory in wasm rather than trapping, so speculating it is safe; the null
	 * check stays where it was. */
	for (i = 0; i < nhz; ++i) {
		MonoInst *last = hz_to [i]->last_ins;
		MONO_REMOVE_INS (hz_from [i], hz_ins [i]);
		hz_ins [i]->next = hz_ins [i]->prev = NULL;
		if (last && last->opcode == OP_BR)
			mono_bblock_insert_before_ins (hz_to [i], last, hz_ins [i]);
		else
			mono_add_ins_to_end (hz_to [i], hz_ins [i]);
		wj_count (WJC_S4_HOISTED);
	}
	g_free (hz_ins); g_free (hz_from); g_free (hz_to);
	g_free (comps);
	g_free (rows);
	return apply ? (int) tr : 0;   /* applying: the loads rewritten */
}

static void
wj_s4_census (MonoCompile *cfg, const char *mname, int nvreg)
{
	extern int mono_wasm_jit_s4c;
	wj_s4_run (cfg, mname, nvreg, FALSE, TRUE, FALSE);
	if (mono_wasm_jit_s4c >= 2)
		wj_s4_run (cfg, mname, nvreg, FALSE, FALSE, FALSE);   /* the call-summary oracle, printed as WASM_JIT_HGVN_NC */
}

/* --- MONO_WASM_JIT_SITE_COUNT: the call-site census --------------------------------------------------
 *
 * One record per emitted IR call instruction, never freed (its counter's address is baked into a module that may
 * outlive any owner). The emitted increment is a plain load/add/store, so two threads racing on one counter lose
 * counts; only the server and client threads are hot and they do not share call sites, which is good enough for a
 * census. Names are interned, under a mutex taken only at emit time, so ~450 k records stay ~15 MB. The dump reads
 * ints and our own strings only -- no MonoMethod dereference -- so it is safe from the main thread. */
typedef struct {
	gint32 count, last;   /* the emitted code bumps count; the dump prints count - last and advances last */
	gint32 il;            /* IL offset in the root, or in the inlinee when inl != NULL; -1 = unknown */
	guint8 tier, kind, ready;
	char gi;              /* W3: the guarded-inline verdict at this IL site (method-to-ir wj_site_gi_note), 0 = none */
	gint8 arm;            /* W3: the emitter's devirt arm outcome for a virtual site (ic_tag), -1 = not a virtual site */
	gpointer caller_m, callee_m;   /* identities only, NEVER dereferenced after record time */
	const char *caller, *inl, *callee;
	/* How the calls lowered from this instruction ran, counted where each is written (wasm-encoder.h WASM_SF_*): every
	 * thread, then the selected thread (MONO_WASM_JIT_SITE_THREAD). The layout is the serializer's contract. */
	gint32 form [(2 + WJ_ROLES) * WASM_SF_N], form_last [(2 + WJ_ROLES) * WASM_SF_N];   /* + MONO_WASM_JIT_ROLES' sets */
	gint32 fslot;         /* the f-slot the instruction's last WASM_RELOC_CALL names (0: none) */
	/* A virtual site's prediction: who predicted (0 none, 1 receiver profile, 2 one-method profile, 3 CHA, 4 cold
	 * record), the predicted vtable and target (identities), the profile record, and its receiver set at emit time. */
	guint8 pred_src;
	gpointer pred_vt, pred_target, prof;
	const char *prof0;
} WjSiteRec;
/* The record of the call instruction being lowered, so the lowering can file its arm outcome. Per thread: compiles
 * on different workers do not share it, and the emitter loop clears it for every instruction. */
static __thread WjSiteRec *wj_site_cur;

#define WJ_SITE_CHUNK 8192
#define WJ_SITE_MAXCHUNKS 4096
static WjSiteRec *wj_site_chunks [WJ_SITE_MAXCHUNKS];
static gint32 wj_site_n, wj_site_dumps;
static mono_mutex_t wj_site_mx;
static GHashTable *wj_site_names;

void mono_wasm_jit_site_init (void);
void
mono_wasm_jit_site_init (void)
{
	mono_os_mutex_init (&wj_site_mx);
	wj_site_names = g_hash_table_new (g_str_hash, g_str_equal);
}

/* Under wj_site_mx. */
static const char *
wj_site_intern (const char *s)
{
	char *v;
	if (!s)
		s = "?";
	v = (char *) g_hash_table_lookup (wj_site_names, s);
	if (!v) {
		v = g_strdup (s);
		g_hash_table_insert (wj_site_names, v, v);
	}
	return v;
}

static gboolean
wj_site_is_call (int op)
{
	switch (op) {
	case OP_CALL: case OP_VOIDCALL: case OP_FCALL: case OP_LCALL: case OP_RCALL: case OP_VCALL2:
	case OP_CALL_REG: case OP_VOIDCALL_REG: case OP_FCALL_REG: case OP_LCALL_REG: case OP_RCALL_REG: case OP_VCALL2_REG:
	case OP_CALL_MEMBASE: case OP_VOIDCALL_MEMBASE: case OP_FCALL_MEMBASE: case OP_LCALL_MEMBASE: case OP_RCALL_MEMBASE:
	case OP_VCALL2_MEMBASE:
		return TRUE;
	default:
		return FALSE;
	}
}

/* Allocate this call instruction's record and emit its stack-neutral increment. Called before the call is
 * lowered; an instruction that then fails the compile just leaves an unreachable record behind. */
static void
wj_site_count_ins (WasmBuf *b, MonoCompile *cfg, MonoInst *ins, const char *mname)
{
	MonoCallInst *call = (MonoCallInst *) ins;
	WjSiteRec *r;
	const guint8 *ip = ins->cil_code;
	char *cn = NULL;
	gint32 i, ck;
	guint32 addr;

	i = mono_atomic_inc_i32 (&wj_site_n) - 1;
	ck = i / WJ_SITE_CHUNK;
	if (ck >= WJ_SITE_MAXCHUNKS)
		return;   /* census full: the site is simply not counted */
	if (!wj_site_chunks [ck]) {
		WjSiteRec *c = g_new0 (WjSiteRec, WJ_SITE_CHUNK);
		if (mono_atomic_cas_ptr ((gpointer *) &wj_site_chunks [ck], c, NULL) != NULL)
			g_free (c);
	}
	r = &wj_site_chunks [ck][i % WJ_SITE_CHUNK];
	r->tier = (guint8) cfg->wasm_jit_tier;
	r->arm = -1;
	r->gi = (cfg->wasm_site_gi && ip) ? (char) GPOINTER_TO_INT (g_hash_table_lookup (cfg->wasm_site_gi, ip)) : 0;
	r->kind = (ins->opcode == OP_CALL_MEMBASE || ins->opcode == OP_VOIDCALL_MEMBASE || ins->opcode == OP_FCALL_MEMBASE ||
	           ins->opcode == OP_LCALL_MEMBASE || ins->opcode == OP_RCALL_MEMBASE || ins->opcode == OP_VCALL2_MEMBASE) ? 'v'
	        : (ins->opcode == OP_CALL_REG || ins->opcode == OP_VOIDCALL_REG || ins->opcode == OP_FCALL_REG ||
	           ins->opcode == OP_LCALL_REG || ins->opcode == OP_RCALL_REG || ins->opcode == OP_VCALL2_REG) ? 'r' : 'd';
	/* W3: 'i' = a virtual call to an INTERFACE method (IMT dispatch), split out of 'v' -- a flags read on the loaded
	 * class, like the name reads below. */
	if (r->kind == 'v' && call->method && call->method->klass && MONO_CLASS_IS_INTERFACE_INTERNAL (call->method->klass))
		r->kind = 'i';
	r->il = -1;
	/* NOT mono_method_get_full_name. A callee's full name walks its signature, and resolving names in a compile-time
	 * table on a worker is R199's `memory access out of bounds` (~33% of runs; R205 has the history). Namespace,
	 * class and method name are direct field reads on loaded metadata. The full name a reader needs comes from the
	 * callee's OWN records, joined on callee_m == caller_m: a JITted method's name is computed at its own emit. */
	r->caller_m = cfg->method;
	r->callee_m = call->method;
	if (call->method && call->method->klass)
		cn = g_strdup_printf ("%s%s%s:%s", m_class_get_name_space (call->method->klass),
			*m_class_get_name_space (call->method->klass) ? "." : "", m_class_get_name (call->method->klass),
			call->method->name);
	mono_os_mutex_lock (&wj_site_mx);
	if (ip && cfg->header && ip >= cfg->header->code && ip < cfg->header->code + cfg->header->code_size) {
		r->il = (gint32) (ip - cfg->header->code);
	} else if (ip) {
		WjOriginInl *it;
		for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next)
			if (ip >= it->code && ip < it->code + it->size) {
				r->il = (gint32) (ip - it->code); r->inl = wj_site_intern (it->name); break;
			}
	}
	r->caller = wj_site_intern (mname);
	if (!cn && call->jit_icall_id) {   /* R406: a JIT icall names itself (a static table read) */
		MonoJitICallInfo *ji = mono_find_jit_icall_info (call->jit_icall_id);
		if (ji && ji->name)
			cn = g_strdup_printf ("icall:%s", ji->name);
	}
	r->callee = wj_site_intern (cn ? cn : (call->fptr ? (call->fptr_is_patch ? "?patch" : "?fptr") : "?"));
	mono_os_mutex_unlock (&wj_site_mx);
	g_free (cn);
	mono_memory_barrier ();
	r->ready = 1;
	wj_site_cur = r;

	{ extern int mono_wasm_jit_site_count;
	  if (mono_wasm_jit_site_count >= 2)
		return;   /* form counters only: the stored body is byte-identical to an uncounted one (holes are zero bytes) */
	}
	addr = (guint32) (gsize) &r->count;
	wasm_i32_const (b, 0);
	wasm_i32_const (b, 0);
	wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, addr);
	wasm_i32_const (b, 1);
	wasm_op (b, WASM_OP_I32_ADD);
	wasm_op (b, WASM_OP_I32_STORE); wasm_memarg (b, 2, addr);
}

#ifdef HOST_BROWSER
/* File a virtual site's prediction in its census record (the dump prints it beside the record's state then). */
static void
wj_site_note_pred (WjSiteRec *r, gpointer prof_im, MonoMethod *base, gpointer pred_vt, gpointer pred_target, int src)
{
	extern gpointer mono_wasm_jit_prof_site_peek (gpointer caller_ptr, MonoMethod *base);
	extern int mono_wasm_jit_prof_site_format (gpointer site, char *buf, int len);
	char buf [512];
	r->pred_src = (guint8) src; r->pred_vt = pred_vt; r->pred_target = pred_target;
	r->prof = mono_wasm_jit_prof_site_peek (prof_im, base);
	if (r->prof) {
		mono_wasm_jit_prof_site_format (r->prof, buf, sizeof (buf));
		r->prof0 = g_strdup (buf);   /* never freed, like the record */
	}
}
#endif

/* MONO_WASM_JIT_ROLES: static (emit-time) counters for the lever census, printed by mono_wasm_jit_levers_dump. */
enum { WJL_PIN_STORES, WJL_GAP_I2L, WJL_GAP_BARRIER, WJL_GAP_SWITCH, WJL_FENCE, WJL_ENTRY_POLL_DROPPED, WJL_N };
gint64 wj_lev_static [WJL_N];
const int wj_lev_static_n = WJL_N;
const char *const wj_lev_static_names [WJL_N] = { "pin_stores", "gap_i2l", "gap_barrier", "gap_switch", "fence",
	"entry_poll_dropped" };

/* Does `mname` contain one of MONO_WASM_JIT_SITE_THREAD's comma-separated substrings? */
static gboolean
wj_site_thread_match (const char *mname)
{
	extern const char *mono_wasm_jit_site_thread;
	const char *p = mono_wasm_jit_site_thread;
	while (p && *p) {
		const char *e = strchr (p, ',');
		gsize n = e ? (gsize) (e - p) : strlen (p);
		char buf [200];
		if (n > 0 && n < sizeof (buf)) {
			memcpy (buf, p, n); buf [n] = 0;
			if (strstr (mname, buf))
				return TRUE;
		}
		p = e ? e + 1 : NULL;
	}
	return FALSE;
}

/* MONO_WASM_JIT_ROLES: which role, if any, a method's prologue tags its thread with. The spec is
 * `<role>=<substring>,<substring>;<role>=...` (roles 1..3), matched against the method's full name like
 * MONO_WASM_JIT_SITE_THREAD. 0 = none. */
int
mono_wasm_jit_role_match (const char *mname)
{
	extern const char *mono_wasm_jit_roles;
	const char *p = mono_wasm_jit_roles;
	if (!mono_wasm_jit_roles_on || !p || !mname)
		return 0;
	while (*p) {
		int role = 0;
		const char *end = strchr (p, ';');
		gsize len = end ? (gsize) (end - p) : strlen (p);
		if (len >= 2 && p [0] >= '1' && p [0] <= '3' && p [1] == '=') {
			const char *q = p + 2, *qe = p + len;
			role = p [0] - '0';
			while (q < qe) {
				const char *c = memchr (q, ',', (gsize) (qe - q));
				gsize n = c ? (gsize) (c - q) : (gsize) (qe - q);
				char buf [200];
				if (n > 0 && n < sizeof (buf)) {
					memcpy (buf, q, n); buf [n] = 0;
					if (strstr (mname, buf))
						return role;
				}
				q = c ? c + 1 : qe;
			}
		}
		if (!end)
			break;
		p = end + 1;
	}
	return 0;
}

/* The reloc just recorded belongs to the call instruction being lowered: the serializer counts it by form. */
static void
wj_site_link_reloc (WasmBuf *b, int fslot)
{
	WjSiteRec *r = wj_site_cur;
	if (G_LIKELY (!r) || !b->relocs || !b->relocs->n)
		return;
	b->relocs->r [b->relocs->n - 1].site_rec = (guint32) (gsize) &r->form [0];
	if (fslot > 0)
		r->fslot = fslot;
}

#ifdef HOST_BROWSER
static void wj_site_dump_registry (int seq);   /* below the registry's accessors */
#endif
/* Print every site whose count moved since the previous dump. With --dumps the harness dumps at both edges of the
 * in-game window, so the second dump's lines are the window's call graph. Also the deploy marker. */
void mono_wasm_jit_dump_sites (void);
void
mono_wasm_jit_dump_sites (void)
{
	extern int mono_wasm_jit_site_count;
	gint32 n = wj_site_n, i, lines = 0, seq;
	gint64 total = 0, ftotal = 0, stotal = 0;
	if (!mono_wasm_jit_site_count)
		return;
	seq = ++wj_site_dumps;
	if (n > WJ_SITE_MAXCHUNKS * WJ_SITE_CHUNK)
		n = WJ_SITE_MAXCHUNKS * WJ_SITE_CHUNK;
	mono_memory_barrier ();
	for (i = 0; i < n; ++i) {
		WjSiteRec *c = wj_site_chunks [i / WJ_SITE_CHUNK], *r;
		gint32 now, d;
		if (!c)
			continue;
		r = &c [i % WJ_SITE_CHUNK];
		if (!r->ready)
			continue;
		gint32 fd [(2 + WJ_ROLES) * WASM_SF_N], k, moved = 0;
		now = r->count; d = now - r->last; r->last = now;
		for (k = 0; k < (2 + WJ_ROLES) * WASM_SF_N; ++k) {
			gint32 fnow = r->form [k];
			fd [k] = fnow - r->form_last [k]; r->form_last [k] = fnow;
			if (fd [k] > 0 && k < 2 * WASM_SF_N) { moved = 1; if (k < WASM_SF_N) ftotal += fd [k]; else stotal += fd [k]; }
		}
		if (d <= 0 && !moved)
			continue;
		if (d < 0) d = 0;
		total += d; lines++;
		/* fields 13-15: the form counters of every thread, of the selected thread, and the callee f-slot */
		/* field 17 (MONO_WASM_JIT_ROLES only): the form counters of roles 0..3 (untagged, server, render, worldgen
		 * worker), WASM_SF_N each, comma-separated */
		{
			char rb [WJ_ROLES * WASM_SF_N * 12 + 4];
			int o = 0;
			rb [0] = 0;
			if (wasm_count_roles)
				for (k = 0; k < WJ_ROLES * WASM_SF_N && o < (int) sizeof (rb) - 16; ++k)
					o += snprintf (rb + o, sizeof (rb) - o, k ? ",%d" : "\t%d", fd [2 * WASM_SF_N + k]);
			printf ("WASM_JIT_SITE\t%d\t%d\t%u\t%c\t%d\t%p\t%p\t%s\t%s\t%s\t%c\t%d\t%d,%d,%d,%d,%d,%d\t%d,%d,%d,%d,%d,%d\t%d\t%d%s\n",
				seq, d, r->tier, r->kind, r->il,
				r->caller_m, r->callee_m, r->caller, r->inl ? r->inl : "-", r->callee, r->gi ? r->gi : '-', r->arm,
				fd [0], fd [1], fd [2], fd [3], fd [4], fd [5], fd [6], fd [7], fd [8], fd [9], fd [10], fd [11], r->fslot, i, rb);
		}
#ifdef HOST_BROWSER
		if (r->prof) {   /* field 16 above is the record's index; this line is its prediction, then and now */
			extern int mono_wasm_jit_prof_site_format (gpointer site, char *buf, int len);
			char pb [512];
			mono_wasm_jit_prof_site_format (r->prof, pb, sizeof (pb));
			printf ("WASM_JIT_SITE\tP\t%d\t%d\t%d\t%p\t%p\t%s\t%s\n", seq, i, (int) r->pred_src, r->pred_vt, r->pred_target,
				r->prof0 ? r->prof0 : "-", pb);
		}
#endif
	}
	printf ("[wasm-jit sites] dump=%d records=%d moved=%d calls=%lld fields=gi+arm+forms form_calls=%lld selected_thread=%lld "
		"(SITE_COUNT=%d; forms local,superseded,call_solo,call_group,dynamic,fixed)\n", seq, n, lines, (long long) total,
		(long long) ftotal, (long long) stotal, mono_wasm_jit_site_count);
#ifdef HOST_BROWSER
	wj_site_dump_registry (seq);
#endif
	fflush (stdout);
}

/* --- MONO_WASM_JIT_S2: tier-1 counts for tier 2's inliner (plan2x S2) ----------------------------------------
 *
 * A record is keyed (root method, IL buffer the site's IL is in, IL offset); il -1 is the root's entry count and il
 * -2 (code NULL) marks "this method has a tier-1 body". All three keys are IDENTITIES -- hashed and compared, never
 * dereferenced -- so a lookup is safe on a worker in the middle of a compile (the retained-MonoMethod rule). An IKVM
 * body swap installs a new IL buffer, so the old generation's counts stop matching rather than mis-attributing.
 * Records are never freed: a counter's address is baked into modules that may outlive anything. Inserts take
 * wj_s2_mx and publish the record before the bucket head; lookups take no lock. Counts are plain load/add/store
 * from emitted code, so racing threads lose counts; a ratio tolerates that. Read them unsigned. */
typedef struct _WjS2Rec {
	gint32 count;
	gint32 il;
	gconstpointer root, code;
	struct _WjS2Rec *volatile next;
} WjS2Rec;

#define WJ_S2_BUCKETS 65536
#define WJ_S2_CHUNK 4096
#define WJ_S2_MAXREC (1 << 20)
static WjS2Rec *volatile wj_s2_tab [WJ_S2_BUCKETS];
static mono_mutex_t wj_s2_mx;
static gint32 wj_s2_nrec;

void mono_wasm_jit_s2_init (void);
void
mono_wasm_jit_s2_init (void)
{
	mono_os_mutex_init (&wj_s2_mx);
}

static inline guint32
wj_s2_hash (gconstpointer root, gconstpointer code, gint32 il)
{
	guint32 h = (guint32) (gsize) root * 0x9E3779B1u;
	h ^= ((guint32) (gsize) code + 0x7F4A7C15u) * 0x85EBCA77u;
	h ^= (guint32) il * 0xC2B2AE3Du;
	h ^= h >> 15;
	return h & (WJ_S2_BUCKETS - 1);
}

static WjS2Rec *
wj_s2_find (gconstpointer root, gconstpointer code, gint32 il)
{
	WjS2Rec *r;
	for (r = wj_s2_tab [wj_s2_hash (root, code, il)]; r; r = r->next)
		if (r->root == root && r->code == code && r->il == il)
			return r;
	return NULL;
}

/* The record, created if absent; NULL once the table is full (counted, must stay 0). */
static WjS2Rec *
wj_s2_get (gconstpointer root, gconstpointer code, gint32 il)
{
	static WjS2Rec *chunk;
	static int used = WJ_S2_CHUNK;
	WjS2Rec *r = wj_s2_find (root, code, il);
	guint32 h;
	if (r)
		return r;
	mono_os_mutex_lock (&wj_s2_mx);
	r = wj_s2_find (root, code, il);
	if (!r && wj_s2_nrec < WJ_S2_MAXREC) {
		if (used == WJ_S2_CHUNK) {
			chunk = g_new0 (WjS2Rec, WJ_S2_CHUNK);
			used = 0;
		}
		r = &chunk [used++];
		r->root = root; r->code = code; r->il = il;
		h = wj_s2_hash (root, code, il);
		r->next = wj_s2_tab [h];
		mono_memory_barrier ();
		wj_s2_tab [h] = r;
		wj_s2_nrec++;
	}
	mono_os_mutex_unlock (&wj_s2_mx);
	if (!r)
		wj_count (WJC_S2_FULL);
	return r;
}

/* The IL buffer and offset of an instruction's cil_code: the root's own IL or an accepted inlinee's (the
 * wasm_origin_inl list, which S2 bit 1 populates without names). */
static gboolean
wj_s2_site_of (MonoCompile *cfg, const guint8 *ip, gconstpointer *code, gint32 *il)
{
	WjOriginInl *it;
	if (!ip)
		return FALSE;
	if (cfg->header && ip >= cfg->header->code && ip < cfg->header->code + cfg->header->code_size) {
		*code = cfg->header->code; *il = (gint32) (ip - cfg->header->code);
		return TRUE;
	}
	for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next)
		if (ip >= it->code && ip < it->code + it->size) {
			*code = it->code; *il = (gint32) (ip - it->code);
			return TRUE;
		}
	return FALSE;
}

/* A tier-1 call instruction's counter: emits a stack-neutral increment of the site's record. */
static void
wj_s2_count_ins (WasmBuf *b, MonoCompile *cfg, MonoInst *ins)
{
	gconstpointer code;
	gint32 il;
	WjS2Rec *r;
	guint32 addr;
	if (!((MonoCallInst *) ins)->method || !wj_s2_site_of (cfg, ins->cil_code, &code, &il))
		return;
	r = wj_s2_get (cfg->method, code, il);
	if (!r)
		return;
	(void) WJ_NAMED (cfg, &r->count, WJ_SYM_S2_COUNT, r);
	addr = (guint32) (gsize) &r->count;
	wasm_i32_const (b, 0);
	wasm_i32_const (b, 0);
	wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, addr);
	wasm_i32_const (b, 1);
	wasm_op (b, WASM_OP_I32_ADD);
	wasm_op (b, WASM_OP_I32_STORE); wasm_memarg (b, 2, addr);
	wj_count (WJC_S2_SITES);
}

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_S2_BB: a tier-1 block's has-run flag (see the knob). Keyed by the IL alone, so a tier-2 block reads as never
 * run only if NO tier-1 body holding its IL ever ran it -- the conservative direction for a cold claim. */
#define WJ_S2_BB 0x20000000

static void
wj_s2_bb_flag (WasmBuf *b, MonoCompile *cfg, MonoBasicBlock *bb)
{
	gconstpointer code;
	gint32 il;
	WjS2Rec *r;
	guint32 addr;
	if (!wj_s2_site_of (cfg, bb->cil_code, &code, &il) || !(r = wj_s2_get (NULL, code, il | WJ_S2_BB)))
		return;
	(void) WJ_NAMED (cfg, &r->count, WJ_SYM_S2_COUNT, r);
	addr = (guint32) (gsize) &r->count;
	wasm_i32_const (b, 0);
	wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, addr);
	wasm_op (b, WASM_OP_I32_EQZ);
	wasm_op (b, WASM_OP_IF); wasm_u8 (b, 0x40);
	wasm_i32_const (b, 0);
	wasm_i32_const (b, 1);
	wasm_op (b, WASM_OP_I32_STORE); wasm_memarg (b, 2, addr);
	wasm_op (b, WASM_OP_END);
	wj_s2_bb_emitted++;
}

/* A block's tier-1 flag: 0 never ran, 1 ran -- read at the block's own IL start, or, for a block mono made mid-IL (an
 * inlined call's continuation, a type check's arm) or one whose start no tier-1 body flagged, through the tier-1 IL block
 * that CONTAINS it: the nearest flagged start at or before the IL of its first instruction, in the same IL buffer
 * (*contained set). An IL block that never started ran nothing inside it, so "never" stays sound; "ran" may be wrong in
 * the hot direction only. -2 no IL at all, -1 no flagged start within WJ_S2_BB_SCAN bytes before it. */
#define WJ_S2_BB_SCAN 512
static int
wj_s2_bb_state (MonoCompile *cfg, MonoBasicBlock *bb, gboolean *contained)
{
	gconstpointer code;
	gint32 il, k;
	WjS2Rec *r;
	MonoInst *ins;
	*contained = FALSE;
	if (wj_s2_site_of (cfg, bb->cil_code, &code, &il)) {
		if ((r = wj_s2_find (NULL, code, il | WJ_S2_BB)))
			return r->count != 0;
	} else {
		const guint8 *ip = NULL;
		MONO_BB_FOR_EACH_INS (bb, ins)
			if (ins->cil_code) { ip = ins->cil_code; break; }
		if (!wj_s2_site_of (cfg, ip, &code, &il))
			return -2;
	}
	*contained = TRUE;
	for (k = il; k >= 0 && k > il - WJ_S2_BB_SCAN; --k)
		if ((r = wj_s2_find (NULL, code, k | WJ_S2_BB)))
			return r->count != 0;
	return -1;
}
#endif

/* The entry counter of a tier-1 body (NULL if the table is full), and the "has a tier-1 body" mark. */
static gint32 *
wj_s2_entry_word (MonoCompile *cfg)
{
	WjS2Rec *r;
	if (!cfg->header || !cfg->header->code)
		return NULL;
	r = wj_s2_get (cfg->method, cfg->header->code, -1);
	if (r)
		wj_count (WJC_S2_ENTRIES);
	return r ? (gint32 *) WJ_NAMED (cfg, &r->count, WJ_SYM_S2_COUNT, r) : NULL;
}

void mono_wasm_jit_s2_note_body (MonoCompile *cfg);
void
mono_wasm_jit_s2_note_body (MonoCompile *cfg)
{
	(void) wj_s2_get (cfg->method, NULL, -2);
}

gboolean mono_wasm_jit_s2_has_body (MonoMethod *m);
gboolean
mono_wasm_jit_s2_has_body (MonoMethod *m)
{
	return wj_s2_find (m, NULL, -2) != NULL;
}

/* The frequency, in calls per ROOT entry, of the call site cfg is IR-building (cfg->ip in the IL that starts at
 * cfg->cil_start, inside cfg->current_method), or -1 when the counts do not say. Two routes:
 *   1. the root's own tier-1 body counted this site (it is in the root's IL, or in an inlinee the tier-1 body also
 *      inlined): count / root entries -- context-sensitive;
 *   2. otherwise, inside an inlinee that has its own tier-1 body: the inline context's frequency times the site's
 *      share of the inlinee's own entries -- context-insensitive, as C2's.
 * A site tier 1 inlined has no call instruction and so no record: that reads "unknown", never "cold". */
/* plan2x S3: M's CHA word if M is a candidate (a class-virtual, non-abstract, non-generic method of a non-generic,
 * non-valuetype class whose vtable is built) and no loaded class overrides it now; else NULL. *candidate says
 * whether M was a candidate at all, so the overridden share can be counted. Field reads on a method the IR builder
 * is using right now -- not a retained pointer. */
static gboolean
wj_cha_candidate (MonoMethod *m)
{
	/* No wrappers: the array store check (virt_stelemref_*) is a per-array-class wrapper in a vtable slot whose
	 * "override" comes from array COVARIANCE (Foo[]'s parent is System.Array, not object[]), so no parent/child slot
	 * comparison ever sees it -- it was every one of the ~30 M verify mismatches in b5/b6 (R388). */
	if (!m || m->wrapper_type != MONO_WRAPPER_NONE || !(m->flags & METHOD_ATTRIBUTE_VIRTUAL) || (m->flags & METHOD_ATTRIBUTE_ABSTRACT) ||
	    m->is_inflated || m->is_generic || m->slot < 0 || !m->klass)
		return FALSE;
	if (mono_class_is_interface (m->klass) || mono_class_is_ginst (m->klass) || mono_class_is_gtd (m->klass) ||
	    m_class_is_valuetype (m->klass) || !m_class_get_vtable (m->klass))
		return FALSE;
	return TRUE;
}

gint32 *mono_wasm_jit_cha_final_word (MonoMethod *m, gboolean *candidate);
gint32 *
mono_wasm_jit_cha_final_word (MonoMethod *m, gboolean *candidate)
{
	gint32 *w;
	*candidate = wj_cha_candidate (m);
	if (!*candidate)
		return NULL;
	w = mono_class_cha_word_for_guard (m);
	return (w && *w == 0) ? w : NULL;
}

/* The same question for a site that bakes no word (its arm is guarded some other way): takes no guard, so the record is
 * not flagged `guarded`, and its later override does not rotate a MONO_WASM_JIT_CHA_SHARED shard that guards which DO
 * read it share (review 2026-12-06: RECV_CLASS's gates flagged every method they asked about). */
gboolean mono_wasm_jit_cha_final (MonoMethod *m, gboolean *candidate);
gboolean
mono_wasm_jit_cha_final (MonoMethod *m, gboolean *candidate)
{
	gint32 *w;
	*candidate = wj_cha_candidate (m);
	if (!*candidate)
		return FALSE;
	w = mono_class_cha_word (m);
	return w && *w == 0;
}

/* MONO_WASM_JIT_CHA_RTA (a census; class-setup-vtable.c has the marks): a tier-2 site whose CHA candidate's word is set. Kind 0: no
 * prediction (refused, an IC call); 1: a profile prediction naming the base, left behind its header-reading guard; 2: RECV_CLASS's
 * known class's method. [kind][0] such sites, [kind][1] of them, words only vtable setups set (`rta` clear): the sites a CHA set at
 * runtime-vtable creation would guard by the word instead. Per method in a small insert-only table, with the class that set it. */
gint32 mono_wasm_jit_cha_rta_sites [3][2];
/* `what` is the method's and the setter's names, copied when the entry is claimed (the method is being compiled, so live):
 * the dump runs at any later time and must not dereference retained pointers, which IKVM's dynamic types can outlive
 * (CLAUDE.md "Retained raw MonoMethod *"; review 2026-12-06). `m` stays only as the key. */
typedef struct { MonoMethod *volatile m; volatile gint32 ready; char what [160]; volatile gint32 n [3]; } WjChaRtaSite;
#define WJ_CHA_RTA_N 96
static WjChaRtaSite wj_cha_rta_tab [WJ_CHA_RTA_N];
void mono_wasm_jit_cha_rta_site (MonoMethod *m, int kind);
void
mono_wasm_jit_cha_rta_site (MonoMethod *m, int kind)
{
	MonoClass *by = NULL;
	int st, i;
	if (G_LIKELY (!mono_class_cha_rta_on ()) || kind < 0 || kind > 2)
		return;
	st = mono_class_cha_rta_state (m, &by);
	if (st < 0)
		return;
	mono_atomic_inc_i32 (&mono_wasm_jit_cha_rta_sites [kind][0]);
	if (st != 0)
		return;
	mono_atomic_inc_i32 (&mono_wasm_jit_cha_rta_sites [kind][1]);
	for (i = 0; i < WJ_CHA_RTA_N - 1; ++i) {
		WjChaRtaSite *e = &wj_cha_rta_tab [i];
		if (e->m == m) { mono_atomic_inc_i32 (&e->n [kind]); return; }
		if (!e->m && mono_atomic_cas_ptr ((gpointer *) &e->m, m, NULL) == NULL) {
			g_snprintf (e->what, sizeof (e->what), "%s.%s::%s set by %s.%s", m_class_get_name_space (m->klass),
				m_class_get_name (m->klass), m->name, by ? m_class_get_name_space (by) : "", by ? m_class_get_name (by) : "?");
			mono_memory_barrier ();
			e->ready = 1;
			mono_atomic_inc_i32 (&e->n [kind]);
			return;
		}
	}
	mono_atomic_inc_i32 (&wj_cha_rta_tab [WJ_CHA_RTA_N - 1].n [kind]);
}
void mono_wasm_jit_cha_rta_dump (void);
void
mono_wasm_jit_cha_rta_dump (void)
{
	gint32 cl, mk, sk, set, srta, sg, sgc;
	int i;
	if (!mono_class_cha_rta_on ())
		return;
	mono_class_cha_rta_census (&cl, &mk, &sk, &set, &srta, &sg, &sgc);
	printf ("[wasm-jit cha-rta] classes=%d skipped_abstract=%d marks=%d | words set=%d of them rta=%d | asked by a JIT site=%d of them vtable-setup only=%d | tier-2 sites with a set word, vtable-setup only: nopred %d/%d prof %d/%d recv %d/%d\n",
		cl, sk, mk, set, srta, sg, sgc,
		mono_wasm_jit_cha_rta_sites [0][1], mono_wasm_jit_cha_rta_sites [0][0], mono_wasm_jit_cha_rta_sites [1][1], mono_wasm_jit_cha_rta_sites [1][0],
		mono_wasm_jit_cha_rta_sites [2][1], mono_wasm_jit_cha_rta_sites [2][0]);
	for (i = 0; i < WJ_CHA_RTA_N; ++i) {
		WjChaRtaSite *e = &wj_cha_rta_tab [i];
		if (!e->m && i < WJ_CHA_RTA_N - 1)
			break;
		printf ("[wasm-jit cha-rta]   %s | sites nopred %d prof %d recv %d\n",
			i == WJ_CHA_RTA_N - 1 ? "(overflow)" : e->ready ? e->what : "(being filled)", e->n [0], e->n [1], e->n [2]);
	}
}

/* plan2x S3 verify mismatches, by (base method, receiver class). Insert-only, lock-free (CAS on the base word, then the
 * class); a full table counts into the last row. Identities are retained for the dump, which reads names off them --
 * the receiver's class is live (an instance just used it) and the base is the method a JIT body names. */
typedef struct { MonoMethod *volatile base; MonoClass *volatile klass; volatile gint32 n; } WjChaWrong;
#define WJ_CHA_WRONG_N 64
static WjChaWrong wj_cha_wrong_tab [WJ_CHA_WRONG_N];
void mono_wasm_jit_cha_wrong_note (MonoMethod *base, MonoVTable *vt);
void
mono_wasm_jit_cha_wrong_note (MonoMethod *base, MonoVTable *vt)
{
	MonoClass *k = vt ? vt->klass : NULL;
	int i;
	for (i = 0; i < WJ_CHA_WRONG_N - 1; ++i) {
		WjChaWrong *e = &wj_cha_wrong_tab [i];
		if (e->base == base && e->klass == k) { mono_atomic_inc_i32 (&e->n); return; }
		if (!e->base && mono_atomic_cas_ptr ((gpointer *) &e->base, base, NULL) == NULL) {
			e->klass = k;
			mono_memory_barrier ();
			mono_atomic_inc_i32 (&e->n);
			return;
		}
	}
	mono_atomic_inc_i32 (&wj_cha_wrong_tab [WJ_CHA_WRONG_N - 1].n);
}
void mono_wasm_jit_cha_wrong_dump (void);
void
mono_wasm_jit_cha_wrong_dump (void)
{
	int i;
	for (i = 0; i < WJ_CHA_WRONG_N; ++i) {
		WjChaWrong *e = &wj_cha_wrong_tab [i];
		MonoMethod *b = e->base, *s = NULL;
		MonoClass *k = e->klass;
		if (!e->n || !b)
			continue;
		if (k && m_class_get_vtable (k) && b->slot >= 0 && b->slot < m_class_get_vtable_size (k))
			s = m_class_get_vtable (k) [b->slot];
		printf ("[wasm-jit s3 wrong] %d  base %s%s%s:%s slot %d | receiver %s%s%s sub=%d | slot holds %s%s%s:%s\n", e->n,
			m_class_get_name_space (b->klass), *m_class_get_name_space (b->klass) ? "." : "", m_class_get_name (b->klass), b->name,
			b->slot, k ? m_class_get_name_space (k) : "?", k && *m_class_get_name_space (k) ? "." : "", k ? m_class_get_name (k) : "?",
			k ? (int) mono_class_has_parent (k, b->klass) : -1,
			s ? m_class_get_name_space (s->klass) : "-", s && *m_class_get_name_space (s->klass) ? "." : "", s ? m_class_get_name (s->klass) : "-",
			s ? s->name : "-");
	}
}

/* plan2x S0b's two counters, for mini.c (which does not see the WJC enum). FALSE = a strict retry began, TRUE = it
 * produced a tier-2 body. Ungated. */
void mono_wasm_jit_note_t2_strict (gboolean ok);
void
mono_wasm_jit_note_t2_strict (gboolean ok)
{
	mono_wasm_jit_counters [ok ? WJC_T2_STRICT_OK : WJC_T2_STRICT_TRY]++;
}

/* plan2x S2 & 4: the hot arm of a tier-1 guarded inline is counted under il | WJ_S2_GI_HOT (IL offsets are far below). */
#define WJ_S2_GI_HOT 0x40000000
gint32 *mono_wasm_jit_s2_gi_hot_word (MonoCompile *cfg);
gint32 *
mono_wasm_jit_s2_gi_hot_word (MonoCompile *cfg)
{
	WjS2Rec *r;
	if (!cfg->cil_start || !cfg->ip || cfg->ip < (const guint8 *) cfg->cil_start)
		return NULL;
	r = wj_s2_get (cfg->method, cfg->cil_start, (gint32) (cfg->ip - (const guint8 *) cfg->cil_start) | WJ_S2_GI_HOT);
	if (r)
		wj_count (WJC_S2_GI_HOT_SITES);
	return r ? (gint32 *) WJ_NAMED (cfg, &r->count, WJ_SYM_S2_COUNT, r) : NULL;
}

/* The count of a GI site's executions under one root: fallback record + hot-arm record; -1 if neither exists. */
static gint64
wj_s2_gi_count (gconstpointer root, gconstpointer code, gint32 il)
{
	WjS2Rec *s = wj_s2_find (root, code, il), *h = wj_s2_find (root, code, il | WJ_S2_GI_HOT);
	if (!s && !h)
		return -1;
	return (gint64) (s ? (guint32) s->count : 0) + (gint64) (h ? (guint32) h->count : 0);
}

/* As mono_wasm_jit_s2_site_freq, for a guarded-inline site: hot arm + fallback. */
double mono_wasm_jit_s2_gi_site_freq (MonoCompile *cfg);
double
mono_wasm_jit_s2_gi_site_freq (MonoCompile *cfg)
{
	extern int mono_wasm_jit_s2_min;
	gconstpointer code = cfg->cil_start;
	const guint8 *ip = cfg->ip;
	WjS2Rec *e;
	gint64 n;
	gint32 il;
	if (!code || !ip || ip < (const guint8 *) code || !cfg->header)
		return -1;
	il = (gint32) (ip - (const guint8 *) code);
	e = wj_s2_find (cfg->method, cfg->header->code, -1);
	if (e && (guint32) e->count >= (guint32) mono_wasm_jit_s2_min && (n = wj_s2_gi_count (cfg->method, code, il)) >= 0)
		return (double) n / (double) (guint32) e->count;
	if (cfg->inline_depth > 0 && cfg->wasm_s2_ctx >= 0 && cfg->current_method) {
		e = wj_s2_find (cfg->current_method, code, -1);
		if (e && (guint32) e->count >= (guint32) mono_wasm_jit_s2_min && (n = wj_s2_gi_count (cfg->current_method, code, il)) >= 0)
			return cfg->wasm_s2_ctx * (double) n / (double) (guint32) e->count;
	}
	return -1;
}

/* MONO_WASM_JIT_EH_INLINE bits 128 / 256: as mono_wasm_jit_s2_site_freq, but the site's count is hot arm + fallback (a
 * direct site has only the latter) and a nested site scales by cfg->wasm_eh_ctx, which inline_method sets at guarded
 * inlines too -- so a site inside a GI-inlined callee has a frequency. Read only by the EH decisions. */
double mono_wasm_jit_s2_eh_site_freq (MonoCompile *cfg);
double
mono_wasm_jit_s2_eh_site_freq (MonoCompile *cfg)
{
	extern int mono_wasm_jit_s2_min;
	gconstpointer code = cfg->cil_start;
	const guint8 *ip = cfg->ip;
	WjS2Rec *e;
	gint64 n;
	gint32 il;
	if (!code || !ip || ip < (const guint8 *) code || !cfg->header)
		return -1;
	il = (gint32) (ip - (const guint8 *) code);
	e = wj_s2_find (cfg->method, cfg->header->code, -1);
	if (e && (guint32) e->count >= (guint32) mono_wasm_jit_s2_min && (n = wj_s2_gi_count (cfg->method, code, il)) >= 0)
		return (double) n / (double) (guint32) e->count;
	if (cfg->inline_depth > 0 && cfg->wasm_eh_ctx >= 0 && cfg->current_method) {
		e = wj_s2_find (cfg->current_method, code, -1);
		if (e && (guint32) e->count >= (guint32) mono_wasm_jit_s2_min && (n = wj_s2_gi_count (cfg->current_method, code, il)) >= 0)
			return cfg->wasm_eh_ctx * (double) n / (double) (guint32) e->count;
	}
	return -1;
}

double mono_wasm_jit_s2_site_freq (MonoCompile *cfg);
double
mono_wasm_jit_s2_site_freq (MonoCompile *cfg)
{
	extern int mono_wasm_jit_s2_min;
	gconstpointer code = cfg->cil_start;
	const guint8 *ip = cfg->ip;
	WjS2Rec *e, *s;
	gint32 il;
	if (!code || !ip || ip < (const guint8 *) code || !cfg->header)
		return -1;
	il = (gint32) (ip - (const guint8 *) code);
	e = wj_s2_find (cfg->method, cfg->header->code, -1);
	if (e && (guint32) e->count >= (guint32) mono_wasm_jit_s2_min && (s = wj_s2_find (cfg->method, code, il)))
		return (double) (guint32) s->count / (double) (guint32) e->count;
	if (cfg->inline_depth > 0 && cfg->wasm_s2_ctx >= 0 && cfg->current_method) {
		e = wj_s2_find (cfg->current_method, code, -1);
		if (e && (guint32) e->count >= (guint32) mono_wasm_jit_s2_min && (s = wj_s2_find (cfg->current_method, code, il)))
			return cfg->wasm_s2_ctx * (double) (guint32) s->count / (double) (guint32) e->count;
	}
	return -1;
}



/* --- MONO_WASM_JIT_SP_ARG (mini-wasm.c states the modes) -------------------------------------------
 *
 * The body being lowered on this thread: the local its JIT callees' frame-base argument is read from (-1: mode 0, or
 * no body), whether a call that leaves JIT-emitted code must be preceded by a write of s.p from that local (mode 2,
 * outside a landing pad), how many such writes the body got, and whether a call wanted the local before the body had
 * named it (the compile fails). mono_wasm_emit_method sets them for the span of one body and restores them. */
static __thread int wj_sp_out_local = -1;
static __thread gboolean wj_sp_sync_on;
static __thread guint32 wj_sp_sync_n;
static __thread gboolean wj_sp_unset;
/* MONO_WASM_JIT_SP_ELIDE: may this body drop a write of s.p that an earlier one dominates? Only where the local the
 * writes read never changes value after its first use: an eager frame's refbase or a frameless method's parameter.
 * A lazy frame's method re-bases mid-body, and a loop can carry a write made before the frame existed to a native
 * call made after it. */
static __thread gboolean wj_sp_elide_ok;
static __thread guint32 wj_sp_elided_n;

/* Give a JIT `f` functype its trailing frame-base parameter. For every type that names an `f` -- a method's own, a
 * direct call's, a devirt arm's or a delegate target's, a pool's -- BEFORE it is interned, hashed or compared, and for
 * nothing else: mono_wasm_get_call_info's ftype is also what the AOT body types are built from, and an AOT body has no
 * such parameter. FALSE: it does not fit WASM_FUNCTYPE_MAX_PARAMS, so no `f` of this type can exist. */
static gboolean
wj_ftype_add_sp (WasmFuncType *ft)
{
	if (!mono_wasm_jit_sp_arg)
		return TRUE;
	if (ft->nparams + 1 > mono_wasm_jit_max_params)
		return FALSE;
	ft->params [ft->nparams++] = WASM_I32;
	return TRUE;
}

/* The frame-base argument of a JIT->JIT call: the last one. A site that computes its table index pushes this BEFORE
 * the index. */
static void
wj_emit_sp_push (WasmBuf *b)
{
	if (!mono_wasm_jit_sp_arg)
		return;
	if (wj_sp_out_local < 0) {
		wj_sp_unset = TRUE;
		return;
	}
	wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) wj_sp_out_local);
}

/* Mode 2: s.p = this body's frame base, immediately before a call that leaves JIT-emitted code. Stack-neutral, so it
 * goes between the call's last operand and the call. */
static void
wj_emit_sp_sync (WasmBuf *b)
{
	if (!wj_sp_sync_on)
		return;
	if (wj_sp_out_local < 0) {
		wj_sp_unset = TRUE;
		return;
	}
	/* A write this buffer made earlier, in a block still open, dominates this point, and nothing since can have
	 * RAISED s.p: a native callee returns it as it found it, a JIT callee writes only values below this frame, and
	 * `e` and the interp-entry trampoline restore what they found. So s.p is at or below this frame already. */
	if (wj_sp_elide_ok && b->sp_synced > 0) {
		wj_sp_elided_n++;
		return;
	}
	{ guint16 _o = wasm_origin_push (b, WJO_SP_SYNC);   /* the ledger's row for the writes cross-block elision could drop */
	  wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) wj_sp_out_local);
	  wasm_op (b, WASM_OP_GLOBAL_SET); wasm_uleb (b, 0);
	  wasm_origin_pop (b, _o); }
	wj_sp_sync_n++;
	b->sp_synced = b->ctl_depth + 1;
}

/* --- the four call forms the emitter can leave behind --------------------------------------------
 *
 * None of these writes a call. Each records a zero-length HOLE (see wasm-encoder.h) saying what is being
 * called and with what signature; the form -- `call_indirect` through the table, `call` to an import, or
 * `call` to a module-local function -- is chosen when the member is framed, and re-chosen every time it is
 * re-framed. That is what makes retargeting free, and it is why no FORM here consults a knob.
 * (MONO_WASM_JIT_SP_ARG's frame-base argument and its write of s.p are bytes emitted ahead of the hole, not a form.)
 *
 * `type_idx` is an index into THIS member's type block (0 = the method's own signature, 1 = its entry
 * thunk's, 2.. = the callee types interned during emission), not a module type index. */

/* A runtime helper, or any other target at a fixed function-table index: a C function in
 * dotnet.native.wasm, or an AOT method body. Under wasm a C function pointer IS an indirect-function-table
 * index, which is why an address is all this needs. Args are already on the stack. */
static void
wj_emit_helper_call (WasmBuf *b, gpointer addr, guint32 type_idx)
{
	guint16 _o = wasm_origin_push (b, WJO_HELPER_CALL);
	wj_emit_sp_sync (b);
	wasm_reloc (b, WASM_RELOC_HELPER, type_idx, (guint32) (intptr_t) addr, NULL);
	wj_site_link_reloc (b, 0);
	wasm_origin_pop (b, _o);
}

/* A shared virtual slow-path stub (mini-wasm-vslow.inc), at its fixed table index like a helper. It is JIT-emitted
 * code, not native: under MONO_WASM_JIT_SP_ARG it takes the frame base as an argument and writes s.p itself, so the
 * site does not. */
static void
wj_emit_stub_call (WasmBuf *b, gpointer addr, guint32 type_idx)
{
	guint16 _o = wasm_origin_push (b, WJO_HELPER_CALL);
	wasm_reloc (b, WASM_RELOC_HELPER, type_idx, (guint32) (intptr_t) addr, NULL);
	wj_site_link_reloc (b, 0);
	wasm_origin_pop (b, _o);
}

/* plan B4 (MONO_WASM_JIT_B4, R442): a tier-2 body's direct-call edges, each weighted by its call site's tier-1 S2
 * count, for the hot-set partitioner (mono_wasm_jit_b4_plan). Recorded while the body is lowered and attached to its
 * WjBody. wj_edge_on is set per compile by the emitter; the buffer is reused across this thread's compiles. */
/* R448: an edge holds a POINTER to its S2 counter, read when the planner runs: a tier-1 body's own call sites keep
 * counting, so its edges weigh what runs NOW; a tier-2 body's point at the tier-1-era record of the same site. est = the
 * site had no record and the counter is the root's entry count. */
/* `base`: MONO_WASM_JIT_B4_SEED bit 2 -- what the same (caller, callee) pair had counted in the body this one replaced,
 * when the replacement registered; 0 otherwise. Read every weight through wj_edge_weight. */
/* `share`: MONO_WASM_JIT_B4_IC -- an IC site's edge to one of its profiled targets counts the whole site (wptr), so it
 * weighs that target's share of the site's observations, in 1/256 (0 = the whole count: a named call). */
typedef struct { gpointer callee; gint32 fslot; gint32 *wptr; guint32 est; guint32 base; guint32 share; } WjEdge;
static inline guint32
wj_edge_weight (const WjEdge *ed)
{
	guint64 w = (guint64) (ed->wptr ? ((guint32) *ed->wptr & 0x7fffffffu) : 0u);
	if (ed->share)
		w = w * ed->share / 256;
	w += ed->base;
	return w > 0x7fffffffu ? 0x7fffffffu : (guint32) w;
}
static __thread GArray *wj_edge_buf;
static __thread gboolean wj_edge_on;
static __thread gint32 *wj_edge_wptr;   /* the S2 counter of the call instruction being lowered (NULL: none) */
static __thread guint32 wj_edge_est;

static gint32 *wj_word_alloc (void);
extern int mono_wasm_jit_b4_exact;
/* Another wasm-JITted method, named by identity as well as by f-slot: the identity is what lets the
 * assembler notice the callee is co-located (making this a one-instruction `call <funcidx>` that V8 can
 * inline through) and what it checks the callee's registered ABI against before daring to import it. */
static void
wj_emit_method_call (WasmBuf *b, MonoMethod *callee, int fslot, guint32 type_idx)
{
	guint16 _o = wasm_origin_push (b, WJO_METHOD_CALL);
	wj_emit_sp_push (b);   /* MONO_WASM_JIT_SP_ARG: the last argument; the assembler adds a table index after it if it needs one */
	wasm_reloc (b, WASM_RELOC_CALL, type_idx, (guint32) fslot, callee);
	wj_site_link_reloc (b, fslot);
	wasm_origin_pop (b, _o);
	if (G_UNLIKELY (wj_edge_on) && fslot > 0 && (wj_edge_wptr || mono_wasm_jit_b4_exact)) {
		WjEdge e = { callee, fslot, wj_edge_wptr, wj_edge_est };
		if (mono_wasm_jit_b4_exact) {
			/* The edge weighs what THIS call ran: its own word, bumped by the serializer while the body is framed
			 * alone (WasmReloc.edge_cnt), in place of a tier-1 site count that stopped at promotion or the root's
			 * entry count. Never freed: its address is in modules that outlive the body. */
			gint32 *cnt = wj_word_alloc ();
			if (cnt && b->relocs && b->relocs->n) {
				b->relocs->r [b->relocs->n - 1].edge_cnt = (guint32) (gsize) cnt;
				e.wptr = cnt; e.est = 0;
			}
		}
		if (e.wptr)
			g_array_append_val (wj_edge_buf, e);
	}
}

/* A call whose target index is computed at run time -- a virtual dispatch, an IC hit, a calli. This one
 * can never become a direct call; only its functype is relocated.
 *
 * `target` says what the index names, which MONO_WASM_JIT_SP_ARG has to know at every site: WJ_DYN_F, a JIT `f` -- its
 * functype went through wj_ftype_add_sp and the site pushed wj_emit_sp_push before the index; WJ_DYN_NATIVE, anything
 * else (an AOT body, a C helper, a native function pointer) -- no such argument, and in mode 2 s.p is written here. */
enum { WJ_DYN_F, WJ_DYN_NATIVE };
static void
wj_emit_dynamic_call (WasmBuf *b, guint32 type_idx, int target)
{
	guint16 _o = wasm_origin_push (b, WJO_DYN_CALL);
	if (target == WJ_DYN_NATIVE)
		wj_emit_sp_sync (b);
	wasm_reloc (b, WASM_RELOC_INDIRECT, type_idx, 0, NULL);
	wj_site_link_reloc (b, 0);
	wasm_origin_pop (b, _o);
}

/* A fixed table index that the helper-import conversion never covered.
 *
 * Mechanically identical to a helper -- a C function in dotnet.native.wasm, at a table index fixed for the
 * process -- and split out for one reason: Round 121 converted a NAMED SET of helper sites to imports after
 * measuring them (leave_island, threads_state_poll, raise_corlib, check_store), and these two were not in
 * it. They are the runtime JIT-icall and the residual throw continuation, and they have always been
 * `i32.const <fptr>; call_indirect`.
 *
 * Folding them in with the helpers converted them silently, which the tier-shape gate caught: 14,583 of
 * 22,547 common methods changed structure in a refactor that was supposed to change none. Converting them
 * is very likely a win -- an import is ~5 x86 against ~15, and R129 measured index 403815 alone at 32.3% of
 * all constant-index indirect traffic -- but it is a change with an outcome, so it waits behind its own
 * knob and its own measurement rather than riding along inside a refactor. */
static void
wj_emit_helper_call_ci (WasmBuf *b, gpointer addr, guint32 type_idx)
{
	guint16 _o = wasm_origin_push (b, WJO_HELPER_CALL);
	wj_emit_sp_sync (b);
	wasm_reloc (b, WASM_RELOC_HELPER_CI, type_idx, (guint32) (intptr_t) addr, NULL);
	wj_site_link_reloc (b, 0);
	wasm_origin_pop (b, _o);
}

/* An AOT method body. Identical mechanically to a helper -- a fixed function-table index with a known
 * functype -- and separate only so MONO_WASM_JIT_AOT_IMPORTS and MONO_WASM_JIT_HELPER_IMPORTS remain two
 * knobs at assembly time rather than one. */
static void
wj_emit_aot_call (WasmBuf *b, gpointer addr, guint32 type_idx)
{
	wj_emit_sp_sync (b);
	wasm_reloc (b, WASM_RELOC_AOT, type_idx, (guint32) (intptr_t) addr, NULL);
	wj_site_link_reloc (b, 0);
}

/* INLINE f-SLOT LIVENESS PROBE. Pushes i32 1 if THIS worker installed a function at `fslot_idx`, else 0.
 *
 * PER-WORKER INSTALLATION. The recipe's f-slot number is process-wide; whether this worker put a function
 * there is not, and `table[fslot] != null` is NOT the test -- the jiterpreter PREFILLS the range with a
 * callable placeholder whose (i32,i32,i32,i32)->void body writes 999 through its fourth argument. This
 * probes the per-thread bitmap instead; it is monotone, so no seqlock and no atomics.
 *
 * Extracted because it was emitted IDENTICALLY at two sites (the delegate devirt arm and the delegate PIC
 * arm) and because it is one of the highest-frequency emitted sequences in the tier (repeats.py, R240
 * addendum 3). Naming it is the precondition for ever emitting it differently -- per module, or not at all
 * once a callee is known co-located. */
static void
wj_emit_slot_live_probe (WasmBuf *b, int fslot_idx, int cap_idx, int ptr_idx)
{
	wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) fslot_idx);
	wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) cap_idx);
	wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, 0);
	wasm_op (b, WASM_OP_I32_LT_U);
	wasm_op (b, WASM_OP_IF); wasm_u8 (b, (guint8) WASM_I32);
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) ptr_idx);
		wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, 0);
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) fslot_idx);
		wasm_i32_const (b, 3); wasm_op (b, WASM_OP_I32_SHR_U);
		wasm_op (b, WASM_OP_I32_ADD);
		wasm_op (b, WASM_OP_I32_LOAD8_U); wasm_memarg (b, 0, 0);
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) fslot_idx);
		wasm_i32_const (b, 7); wasm_op (b, WASM_OP_I32_AND);
		wasm_op (b, WASM_OP_I32_SHR_U);
		wasm_i32_const (b, 1); wasm_op (b, WASM_OP_I32_AND);
	wasm_op (b, WASM_OP_ELSE);
		wasm_i32_const (b, 0);
	wasm_op (b, WASM_OP_END);
}

/* A multi-value block type, which is a type index too and moves for exactly the same reason. */
static void
wj_emit_blocktype (WasmBuf *b, guint32 type_idx)
{
	wasm_reloc (b, WASM_RELOC_TYPE_S, type_idx, 0, NULL);
}

/* A scalar register-to-register copy. These carry no type information of their own — see the
 * valtype unification pass in mono_wasm_emit_method. OP_VMOVE/OP_XMOVE are NOT moves for this
 * purpose: they copy value types, which have no wasm valtype at all. */
static gboolean
wj_ins_is_move (int opcode)
{
	return opcode == OP_MOVE || opcode == OP_LMOVE || opcode == OP_FMOVE || opcode == OP_RMOVE;
}

/* Emit a memory load/store of an addressable local (addrslot[vreg] >= 0), at addrbase + offset, using the
 * vreg's wasm valtype for the width. Returns FALSE on an unsupported width. */
static gboolean
wasm_addr_ld (WasmBuf *b, WjCtx *c, int vreg)
{
	guint32 off = (guint32) c->addrslot [vreg];
#ifdef HOST_BROWSER
	/* STOREGUARD, LOAD SIDE -- the addr-frame counterpart of the kind-0 guard added to wasm_ld's refslot
	 * branch. kind 1 was emitted only by wasm_addr_st, so an addr-frame READ through a bad addrbase was
	 * unchecked. Direct emission, not wasm_guard_memaddr: that helper calls wasm_ld. */
	if (G_UNLIKELY (c->storeguard && c->check_ti >= 0)) {
		extern void mono_wasm_jit_check_store (guint8 *addr, int kind);
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
		wasm_i32_const (b, (gint32) off);
		wasm_op (b, WASM_OP_I32_ADD);
		wasm_i32_const (b, 1);
		wj_emit_helper_call (b, (gpointer) mono_wasm_jit_check_store, (guint32) c->check_ti);
	}
#endif
	wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
	if (c->vt [vreg] == WASM_I32 && c->addr_ldkind && c->addr_ldkind [vreg]) {
		/* sub-word local: read back only the live low byte(s) with the declared signedness, so a narrow
		 * callee write (which left the upper bytes stale) is interpreted correctly. */
		switch (c->addr_ldkind [vreg]) {
		case 1: wasm_op (b, WASM_OP_I32_LOAD8_S);  wasm_memarg (b, 0, off); return TRUE;
		case 2: wasm_op (b, WASM_OP_I32_LOAD8_U);  wasm_memarg (b, 0, off); return TRUE;
		case 3: wasm_op (b, WASM_OP_I32_LOAD16_S); wasm_memarg (b, 1, off); return TRUE;
		case 4: wasm_op (b, WASM_OP_I32_LOAD16_U); wasm_memarg (b, 1, off); return TRUE;
		default: break;
		}
	}
	switch (c->vt [vreg]) {
	case WASM_I32: wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, off); return TRUE;
	case WASM_I64: wasm_op (b, WASM_OP_I64_LOAD); wasm_memarg (b, 3, off); return TRUE;
	case WASM_F32: wasm_op (b, WASM_OP_F32_LOAD); wasm_memarg (b, 2, off); return TRUE;
	case WASM_F64: wasm_op (b, WASM_OP_F64_LOAD); wasm_memarg (b, 3, off); return TRUE;
	default: return FALSE;
	}
}

static gboolean
wasm_addr_st (WasmBuf *b, WjCtx *c, int vreg)
{
	guint32 off = (guint32) c->addrslot [vreg];
	int g = wasm_valtype_group (c->vt [vreg]);
	WasmOpcode sop; int al;
	if (g < 0) return FALSE;
	/* value is on the wasm stack; i32.store wants [addr, value], so stash value -> per-type scratch,
	 * push addr (addrbase), re-push value, then store. */
	switch (c->vt [vreg]) {
	case WASM_I32: sop = WASM_OP_I32_STORE; al = 2; break;
	case WASM_I64: sop = WASM_OP_I64_STORE; al = 3; break;
	case WASM_F32: sop = WASM_OP_F32_STORE; al = 2; break;
	case WASM_F64: sop = WASM_OP_F64_STORE; al = 3; break;
	default: return FALSE;
	}
	wasm_op_local (b, WASM_OP_LOCAL_SET, (guint32) c->addr_tmp [g]);
#ifdef HOST_BROWSER
	if (G_UNLIKELY (c->storeguard)) {
		/* check_store(addrbase + off, 1) before the store (STOREGUARD; arenas+helper are HOST_BROWSER) */
		extern void mono_wasm_jit_check_store (guint8 *addr, int kind);
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
		wasm_i32_const (b, (gint32) off);
		wasm_op (b, WASM_OP_I32_ADD);
		wasm_i32_const (b, 1);
		wj_emit_helper_call (b, (gpointer) mono_wasm_jit_check_store, (guint32) c->check_ti);
	}
#endif
	wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
	wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->addr_tmp [g]);
	wasm_op (b, sop); wasm_memarg (b, (guint32) al, off);
	return TRUE;
}

/* Normalize a sub-word integer return value (already on the wasm stack) to the full i32 the IR consumer
 * expects. A raw llvmonly AOT body returns bool/i1/u1/i2/u2 with UNDEFINED upper bits (LLVM legalizes `ret
 * i8/i16` with no zeroext/signext), so a JITted caller that consumes the dreg in an i32 compare/branch/
 * index would read garbage. Mirrors the residual interp_entry normalization. */
static void
wasm_emit_subword_ret_norm (WasmBuf *b, MonoType *ret)
{
	/* A BYREF return is a POINTER and must NOT be masked/extended as its pointee type: `ref sbyte` would
	 * get i32.extend8_s applied to the pointer. This is load-bearing and currently INVISIBLE at the call
	 * site — the ct.ret == WASM_I32 guards around every caller DO fire for a byref; what saves us is that
	 * mini_get_underlying_type erases byref to MONO_TYPE_I (mini_type_get_underlying_type's first line),
	 * so the switch falls to `default`. Made explicit here so a future "simplification" to
	 * `ret->type` cannot silently corrupt byref-of-primitive returns. */
	if (m_type_is_byref (ret))
		return;
	switch (mini_get_underlying_type (ret)->type) {
	case MONO_TYPE_BOOLEAN: case MONO_TYPE_U1: wasm_i32_const (b, 0xff); wasm_op (b, WASM_OP_I32_AND); break;
	case MONO_TYPE_I1: wasm_op (b, WASM_OP_I32_EXTEND8_S); break;
	case MONO_TYPE_CHAR: case MONO_TYPE_U2: wasm_i32_const (b, 0xffff); wasm_op (b, WASM_OP_I32_AND); break;
	case MONO_TYPE_I2: wasm_op (b, WASM_OP_I32_EXTEND16_S); break;
	default: break;
	}
}

static gboolean
wasm_ld (WasmBuf *b, WjCtx *c, int vreg)
{
	if (vreg < 0 || vreg >= c->nvreg)
		return FALSE;
	if (c->addrslot && c->addrslot [vreg] >= 0) {   /* address-taken local: read from the addr frame */
		guint16 _o = wasm_origin_push (b, WJO_ADDR_LD);
		gboolean _r = wasm_addr_ld (b, c, vreg);
		wasm_origin_pop (b, _o);
		return _r;
	}
	if (c->refslot && c->refslot [vreg] >= 0) {
		guint16 _o;
		if (c->ref_wt && c->ref_wt [vreg]) {
			/* write-through ref: the wasm local is the value home; the slot copy (stored at every
			 * def) pins the referent so this cached value can't be moved out from under us. */
			wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->li [vreg]);
			return TRUE;
		}
		/* reference vreg: load from the GC-scanned ref shadow stack */
		_o = wasm_origin_push (b, WJO_REF_LD);
#ifdef HOST_BROWSER
		/* STOREGUARD, LOAD SIDE. kinds 0/1 were store-only, so a frame LOAD through a bad refbase was
		 * the one piece of emitter memory traffic no guard covered -- and after R269 excluded a wild
		 * membase base (OBJGUARD kind 2/3), a bad membase EFFECTIVE address (kind 4, which adds the
		 * offset), a garbage receiver (kind 5) and a misclassified ref (MISSEDREF), it is what the
		 * surviving OOB hypothesis rests on.
		 *
		 * Emitted INLINE rather than through wasm_guard_memaddr on purpose: that helper calls wasm_ld
		 * to push its base, so guarding wasm_ld with it would recurse at EMIT time. wasm_st's kind-0
		 * guard three hundred lines below already uses this same direct shape for the same reason. */
		if (G_UNLIKELY (c->storeguard && c->check_ti >= 0)) {
			extern void mono_wasm_jit_check_store (guint8 *addr, int kind);
			wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->refbase);
			wasm_i32_const (b, (gint32) (c->refslot [vreg] * 4));
			wasm_op (b, WASM_OP_I32_ADD);
			wasm_i32_const (b, 0);
			wj_emit_helper_call (b, (gpointer) mono_wasm_jit_check_store, (guint32) c->check_ti);
		}
#endif
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->refbase);
		wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, (guint32) (c->refslot [vreg] * 4));
		wasm_origin_pop (b, _o);
		return TRUE;
	}
	if (c->li [vreg] < 0)
		return FALSE;
	wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->li [vreg]);
	return TRUE;
}

/* MONO_WASM_JIT_CMP_SINK (mini-wasm.c): for a branch `ins` whose compare is the instruction before it, the compared vreg
 * when the instruction before the compare loaded it -- a 32-bit-or-narrower non-atomic load whose base is not a constant
 * the instruction before it made (MEM_MIN's case), into a vreg whose home is a plain wasm local, so `local.get` reads the
 * very value the compare read -- else -1. Shape only: a miss costs one doubled load, a wrong hit a cold-edge store. */
static int
wj_cmp_sink_vreg (WjCtx *c, MonoInst *ins, int cmp_a, int cmp_b, gboolean imm_mode)
{
	MonoInst *cmp = ins->prev, *ld = cmp ? cmp->prev : NULL;
	int v;
	if (!ld)
		return -1;
	if (cmp->opcode != OP_ICOMPARE && cmp->opcode != OP_ICOMPARE_IMM && cmp->opcode != OP_COMPARE && cmp->opcode != OP_COMPARE_IMM)
		return -1;
	if (ld->opcode < OP_LOAD_MEMBASE || ld->opcode > OP_LOADU4_MEMBASE)
		return -1;
	if (ld->prev && ld->prev->dreg == ld->inst_basereg &&
	    (ld->prev->opcode == OP_PCONST || ld->prev->opcode == OP_ICONST))
		return -1;
	v = ld->dreg;
	if (v < 0 || v >= c->nvreg || (v != cmp_a && (imm_mode || v != cmp_b)))
		return -1;
	if (c->li [v] < 0 || (c->addrslot && c->addrslot [v] >= 0))
		return -1;
	if (c->refslot && c->refslot [v] >= 0 && !(c->ref_wt && c->ref_wt [v]))
		return -1;
	return v;
}

/* R405 follow-up: a move whose vreg has no home (no wasm local, ref slot or addr slot) bails the compile -- seen once
 * per run on selectTicks' tier-2 body with MONO_WASM_JIT_T2_COLD_PRED on. Name the instruction, both vregs' homes, the
 * variable behind each and its definitions, so the bail can be attributed to the IR that produced it. Rare (bail path
 * only); reads the compile's own IR, no metadata. */
static void
wj_move_fail_diag (MonoCompile *cfg, WjCtx *c, MonoInst *bad, const char *mname)
{
	MonoBasicBlock *bb;
	MonoInst *ins;
	int regs [2], k;
	const char *inl = "-";
	gint32 il = -1;
	if (bad->cil_code && cfg->header && bad->cil_code >= cfg->header->code && bad->cil_code < cfg->header->code + cfg->header->code_size) {
		il = (gint32) (bad->cil_code - cfg->header->code);
	} else if (bad->cil_code) {
		WjOriginInl *it;
		for (it = (WjOriginInl *) cfg->wasm_origin_inl; it; it = it->next)
			if (bad->cil_code >= it->code && bad->cil_code < it->code + it->size) {
				il = (gint32) (bad->cil_code - it->code); inl = it->name; break;
			}
	}
	printf ("[wasm-jit move-fail] %s op=%d type=%d il=0x%x inl=%s nvreg=%d tier=%d\n", mname, bad->opcode, bad->type, il,
		inl ? inl : "?", c->nvreg, cfg->wasm_jit_tier);
	regs [0] = bad->sreg1; regs [1] = bad->dreg;
	for (k = 0; k < 2; ++k) {
		int v = regs [k], ndef = 0, nuse = 0;
		MonoInst *var = v >= 0 ? get_vreg_to_inst (cfg, v) : NULL;
		gboolean in = v >= 0 && v < c->nvreg;
		printf ("    %s r%d: li=%d ref=%d addr=%d var=%s vop=%d vtype=%d vflags=0x%x klass=%s\n", k ? "dreg" : "sreg1", v,
			in ? c->li [v] : -9, in && c->refslot ? c->refslot [v] : -9, in && c->addrslot ? c->addrslot [v] : -9,
			var ? "yes" : "no", var ? var->opcode : -1, var ? var->type : -1, var ? var->flags : 0,
			var && var->klass ? m_class_get_name (var->klass) : "-");
		for (bb = cfg->bb_entry; bb; bb = bb->next_bb)
			MONO_BB_FOR_EACH_INS (bb, ins) {
				if (ins->dreg == v) {
					if (ndef++ < 4)
						printf ("      def bb%d op=%d type=%d sreg1=%d sreg2=%d\n", bb->block_num, ins->opcode, ins->type, ins->sreg1, ins->sreg2);
				} else if (ins->sreg1 == v || ins->sreg2 == v || ins->sreg3 == v) {
					if (nuse++ < 4)
						printf ("      use bb%d op=%d type=%d dreg=%d\n", bb->block_num, ins->opcode, ins->type, ins->dreg);
				}
			}
		printf ("      defs=%d uses=%d\n", ndef, nuse);
	}
	fflush (stdout);
}

static gboolean
wasm_guard_memaddr (WasmBuf *b, WjCtx *c, int base_vreg, gint32 offset)
{
#ifdef HOST_BROWSER
	if (G_UNLIKELY (c->objguard && c->check_ti >= 0)) {
		extern void mono_wasm_jit_check_store (guint8 *addr, int kind);
		if (!wasm_ld (b, c, base_vreg))
			return FALSE;
		if (offset) {
			wasm_i32_const (b, offset);
			wasm_op (b, WASM_OP_I32_ADD);
		}
		wasm_i32_const (b, 4);   /* generic membase access address */
		wj_emit_helper_call (b, (gpointer) mono_wasm_jit_check_store, (guint32) c->check_ti);
	}
#endif
	return TRUE;
}

static gboolean
wasm_st (WasmBuf *b, WjCtx *c, int vreg)
{
	if (vreg < 0 || vreg >= c->nvreg)
		return FALSE;
	if (c->addrslot && c->addrslot [vreg] >= 0) {   /* address-taken local: write to the addr frame */
		guint16 _o = wasm_origin_push (b, WJO_ADDR_ST);
		gboolean _r = wasm_addr_st (b, c, vreg);
		wasm_origin_pop (b, _o);
		return _r;
	}
	if (c->refslot && c->refslot [vreg] >= 0) {
		guint16 _o = wasm_origin_push (b, WJO_PIN);
		/* reference vreg: store the value (already on the wasm stack) to the ref shadow stack.
		 * i32.store wants [addr, val] but val is on top, so stash it via a local then push addr+val.
		 * Write-through mode stashes into the vreg's OWN local (which becomes the value home);
		 * slot-homed mode uses the shared rtmp scratch. Either way the slot is written at every def
		 * — adjacent to the def, with no GC point in between — so the pin copy is always current. */
		int stash = (c->ref_wt && c->ref_wt [vreg]) ? c->li [vreg] : c->rtmp;
		wasm_op_local (b, WASM_OP_LOCAL_SET, (guint32) stash);
		/* lazy_frame 2 (MONO_WASM_JIT_LAZY_COLD): the frame is only ever live inside a raise or poll taken
		 * arm, never at a def, and the gate required every slotted ref to be write-through -- the local
		 * just set IS the value home, and ENSURE_REF_FRAME copies it into the slot when a GC can happen. */
		if (c->lazy_frame == 2 || (c->pin_cold && c->pin_cold [vreg])) {
			wasm_origin_pop (b, _o);
			return TRUE;
		}
		if (c->lazy_frame) {
			/* Before materialization the wasm local is the sole value home and there is no valid
			 * refbase to mirror into. Once active, retain ordinary write-through semantics. */
			wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->frame_active);
			wasm_op (b, WASM_OP_IF); wasm_u8 (b, 0x40);
		}
#ifdef HOST_BROWSER
		if (G_UNLIKELY (c->storeguard)) {
			/* check_store(refbase + slot*4, 0) before the store (STOREGUARD; arenas+helper are HOST_BROWSER) */
			extern void mono_wasm_jit_check_store (guint8 *addr, int kind);
			wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->refbase);
			wasm_i32_const (b, (gint32) (c->refslot [vreg] * 4));
			wasm_op (b, WASM_OP_I32_ADD);
			wasm_i32_const (b, 0);
			wj_emit_helper_call (b, (gpointer) mono_wasm_jit_check_store, (guint32) c->check_ti);
		}
#endif
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) c->refbase);
		wasm_op_local (b, WASM_OP_LOCAL_GET, (guint32) stash);
		wasm_op (b, WASM_OP_I32_STORE); wasm_memarg (b, 2, (guint32) (c->refslot [vreg] * 4));
		if (G_UNLIKELY (mono_wasm_jit_roles_on))
			mono_atomic_inc_i64 (&wj_lev_static [WJL_PIN_STORES]);   /* GC_PURE's sizing: pin stores emitted */
		if (c->lazy_frame)
			wasm_op (b, WASM_OP_END);
		wasm_origin_pop (b, _o);
		return TRUE;
	}
	if (c->li [vreg] < 0)
		return FALSE;
	wasm_op_local (b, WASM_OP_LOCAL_SET, (guint32) c->li [vreg]);
	return TRUE;
}

static gboolean
functype_eq (const WasmFuncType *a, const WasmFuncType *b)
{
	guint32 i;
	if (a->nparams != b->nparams || a->ret != b->ret)
		return FALSE;
	for (i = 0; i < a->nparams; ++i)
		if (a->params [i] != b->params [i])
			return FALSE;
	return TRUE;
}

/* MONO_WASM_JIT_NATIVE_CALLI: one half of the GC-safe bracket around a native call this tier emits itself
 * (mono_wasm_jit_native_enter / _exit, mini-wasm.c). Both are ()->void, so they leave the call's arguments and its
 * result on the operand stack untouched. FALSE when the member's callee-type block is full. */
static gboolean
wj_emit_native_transition (WasmBuf *b, WasmFuncType *extra_types, int *nextra, int cap, int ti_base, gboolean enter)
{
	WasmFuncType vt;
	int k, ti = -1;
	memset (&vt, 0, sizeof (vt));
	vt.ret = WASM_VOID;
	for (k = 0; k < *nextra; ++k) if (functype_eq (&extra_types [k], &vt)) { ti = ti_base + k; break; }
	if (ti < 0) {
		if (*nextra >= cap)
			return FALSE;
		extra_types [*nextra] = vt;
		ti = ti_base + (*nextra)++;
	}
#ifdef HOST_BROWSER
	{
		extern void mono_wasm_jit_native_enter (void), mono_wasm_jit_native_exit (void);
		wj_emit_helper_call (b, enter ? (gpointer) mono_wasm_jit_native_enter : (gpointer) mono_wasm_jit_native_exit, (guint32) ti);
	}
#else
	wj_emit_helper_call (b, (gpointer) (intptr_t) (enter ? 0x7ffc : 0x7ffb), (guint32) ti);   /* offline dump: placeholder slots */
#endif
	return TRUE;
}

/* The native result as the managed signature reads it: a C function returning a sub-word integer leaves an i32 whose
 * upper bits the managed side must not trust, and a BOOLEAN is the 4-byte BOOL, any non-zero value true. */
static void
wj_native_ret_norm (WasmBuf *b, const WasmFuncType *ct, MonoMethodSignature *sig)
{
	MonoType *rt;
	if (ct->ret != WASM_I32 || m_type_is_byref (sig->ret))
		return;
	rt = mini_get_underlying_type (sig->ret);
	switch (rt->type) {
	case MONO_TYPE_BOOLEAN:
		wasm_i32_const (b, 0); wasm_op (b, WASM_OP_I32_NE); break;
	case MONO_TYPE_U1:
		wasm_i32_const (b, 0xff); wasm_op (b, WASM_OP_I32_AND); break;
	case MONO_TYPE_I1:
		wasm_op (b, WASM_OP_I32_EXTEND8_S); break;
	case MONO_TYPE_U2: case MONO_TYPE_CHAR:
		wasm_i32_const (b, 0xffff); wasm_op (b, WASM_OP_I32_AND); break;
	case MONO_TYPE_I2:
		wasm_op (b, WASM_OP_I32_EXTEND16_S); break;
	default:
		break;
	}
}

static guint32
wj_functype_hash (const WasmFuncType *t)
{
	guint32 h = 2166136261u, i;
	h = (h ^ t->nparams) * 16777619u;
	for (i = 0; i < t->nparams; ++i)
		h = (h ^ (guint32)t->params [i]) * 16777619u;
	return (h ^ (guint32)t->ret) * 16777619u;
}

/* Opcode -> name, for the ref-safety IR dump (MONO_WASM_JIT_REFDIAG) and the bail message. mono_inst_name
 * is compiled out under DISABLE_LOGGING, so re-include mini-ops.h with our own MINI_OP to build a private
 * name table. (Defined unconditionally — also used by the WASM_JIT_BAIL print, incl. the offline dump.) */
static const char *
wj_opname (int op)
{
	switch (op) {
#undef MINI_OP
#undef MINI_OP3
#define MINI_OP(a,b,dest,src1,src2) case a: return b;
#define MINI_OP3(a,b,dest,src1,src2,src3) case a: return b;
#include "mini-ops.h"
#undef MINI_OP
#undef MINI_OP3
	default: return "?";
	}
}

/* MONO_WASM_JIT_ORIGIN: the tag-name table, once per process, for the ledger reader. */
void
mono_wasm_jit_origin_print_tags (void)
{
	static const char *const names [] = {
#define WJO_X(n) #n,
		WJO_TAG_LIST (WJO_X)
#undef WJO_X
	};
	int t;
	for (t = 0; t < WJO_NTAGS; ++t)
		printf ("WASM_JIT_ORIGIN_TAG %d %s\n", t, names [t]);
	for (t = 0; t < OP_LAST; ++t) {
		const char *nm = wj_opname (t);
		if (nm && strcmp (nm, "?"))
			printf ("WASM_JIT_ORIGIN_TAG %d op:%s\n", WASM_ORIGIN_OP_BASE + t, nm);
	}
}

/* wasm float comparison op for width (is_f32 ? f32 : f64) and kind: 0=EQ 1=NE 2=LT 3=GT 4=LE 5=GE.
 * wasm float compares are ORDERED except NE (which is unordered: true on NaN). _UN ordered-relation
 * variants (lt_un etc.) are emitted by the caller as the complementary ordered op + i32.eqz. */
static WasmOpcode
wj_fcmp_op (gboolean is_f32, int kind)
{
	switch (kind) {
	case 0:  return is_f32 ? WASM_OP_F32_EQ : WASM_OP_F64_EQ;
	case 1:  return is_f32 ? WASM_OP_F32_NE : WASM_OP_F64_NE;
	case 2:  return is_f32 ? WASM_OP_F32_LT : WASM_OP_F64_LT;
	case 3:  return is_f32 ? WASM_OP_F32_GT : WASM_OP_F64_GT;
	case 4:  return is_f32 ? WASM_OP_F32_LE : WASM_OP_F64_LE;
	default: return is_f32 ? WASM_OP_F32_GE : WASM_OP_F64_GE;
	}
}

#ifdef HOST_BROWSER
/* The synchronized-INNER wrapper (the dummy a MONO_WRAPPER_SYNCHRONIZED wrapper calls to reach the real
 * body — see method-to-ir.c) is created FRESH on every IR build (mono_marshal_get_synchronized_inner_wrapper
 * is uncached), so its MonoMethod — and thus its InterpMethod and wasm f-slot — changes on every compile.
 * Under the f-slot model a synchronized wrapper could then NEVER observe its inner as JITted: it re-bails
 * "callee not jitted" and the island re-compiles a fresh inner each pass (a table-slot leak + render
 * hitches). Canonicalize it: map the wrapped method -> the FIRST inner-wrapper instance we see and always
 * use THAT one for the f-slot lookup / island blocker / compile, so the slot is stable. Every inner wrapper
 * for a given method is the same stub (resolved to the same body), so substituting the canonical one is
 * sound. Other callees pass through unchanged. */
static GHashTable *wj_sync_inner_canon;   /* wrapped MonoMethod* -> canonical synchronized-inner-wrapper MonoMethod* */
static MonoMethod *
wj_canonical_callee (MonoMethod *m)
{
	WrapperInfo *info;
	MonoMethod *wrapped, *canon;
	if (!m || m->wrapper_type != MONO_WRAPPER_OTHER)
		return m;
	info = mono_marshal_get_wrapper_info (m);
	if (!info || info->subtype != WRAPPER_SUBTYPE_SYNCHRONIZED_INNER)
		return m;
	wrapped = info->d.synchronized_inner.method;
	if (!wrapped)
		return m;
	mono_loader_lock ();
	if (!wj_sync_inner_canon)
		wj_sync_inner_canon = g_hash_table_new (g_direct_hash, g_direct_equal);
	canon = (MonoMethod *) g_hash_table_lookup (wj_sync_inner_canon, wrapped);
	if (!canon) { canon = m; g_hash_table_insert (wj_sync_inner_canon, wrapped, m); }
	mono_loader_unlock ();
	/* This table NEVER removes an entry and its values were captured on some earlier compile, so it is
	 * the largest retention window in the backend (DANGLING-MONOMETHOD.md ranks it first). Validate the
	 * value at the point of USE and fall back to the caller's own method, which is live by construction
	 * -- losing canonicalisation costs f-slot stability, not correctness. */
	if (canon != m && G_UNLIKELY (!mono_wasm_jit_method_usable (canon, WJ_BADMETH_SITE_CANON))) {
		/* Replace the dead value with this compile's live one, so the next lookup finds a usable entry
		 * instead of re-detecting the same corpse. `wrapped` came from m's own wrapper info, i.e. is live. */
		mono_loader_lock ();
		if (g_hash_table_lookup (wj_sync_inner_canon, wrapped) == canon)
			g_hash_table_insert (wj_sync_inner_canon, wrapped, m);
		mono_loader_unlock ();
		return m;
	}
	/*
	 * THE DISCRIMINATING MEASUREMENT (DANGLING-MONOMETHOD.md). Fixing the emit-time predicate stops it
	 * dereferencing a retained pointer, but it does NOT retire this table -- and the doc is explicit that
	 * the cheap thing to do first is find out whether the crashing pointer came from here or from the
	 * IR's own call->method, because that decides whether the expensive fix (purging retained pointers on
	 * mono_mem_manager_free, which needs a reverse index and must be safe against lock-free readers) is
	 * justified at all.
	 *
	 * This counter is that measurement: how many emit-time callees were SUBSTITUTED out of a table that
	 * never removes an entry and whose values were captured on some earlier compile. A large number means
	 * the exposure is broad and survives today's fix; a small one means the table is a narrow special
	 * case and the IR's own pointer is the thing to chase.
	 */
	if (canon != m)
		mono_wasm_jit_counters [WJC_CANON_SUBSTITUTED]++;
	return canon;
}

/* Published method effect used by the caller's GC-liveness pass. Direct callees are island-built and
 * registered before their callers, so looking through the immutable f-slot descriptor gives us a
 * naturally transitive bottom-up no-GC classification without a separate whole-program pass. */
static gboolean
wj_fslot_is_nogc (int fslot)
{
	int ci, desc_id;
	WjRegEntry *re;
	if (fslot <= 0)
		return FALSE;
	/* H4: a hook can replace any JIT callee with a body that collects, under frames already running. */
	{ extern int mono_wasm_jit_hookable;
	  if (mono_wasm_jit_hookable) {
		mono_wasm_jit_counters [WJC_HOOK_CREDIT_REFUSED]++;
		return FALSE;
	  } }
	/* Phase 5, invariant 3: a pool slot may still be a stub on the worker that runs this call, and a stub's bind
	 * can collect. "Registered before their callers", the premise above, does not hold for it -- unless the callee
	 * IS registered there, no-GC, and admission installs it for real before any caller goes live
	 * (wj_lazy_dep_needs_real, MONO_WASM_JIT_LAZY_NOGC), which is what makes crediting it sound. */
	if (wj_lazy_is_pool_slot (fslot) && !wj_lazy_dep_needs_real (fslot)) {
		mono_wasm_jit_counters [WJC_LAZY_NOGC_REFUSED]++;
		return FALSE;
	}
	ci = fslot / WJ_SLOT_CHUNK;
	if (ci < 0 || ci >= WJ_SLOT_NCHUNKS || !wj_fslot_desc_chunks [ci])
		return FALSE;
	mono_memory_barrier ();
	desc_id = wj_fslot_desc_chunks [ci][fslot % WJ_SLOT_CHUNK];
	if (desc_id <= 0 || desc_id > wj_reg_n)
		return FALSE;
	re = wj_reg_at (desc_id - 1);
	if (!(re && re->f == fslot && re->no_gc))
		return FALSE;
	re->nogc_credited = 1;   /* a caller is about to rely on it (see WjRegEntry.nogc_credited) */
	return TRUE;
}

/* The descriptor whose f-slot (kind 0) or e-slot (kind 1) is `idx`, or 0 if `idx` is not a JIT slot at all
 * -- e.g. a C helper's or an AOT body's table index, which is what a fixed-index reloc is supposed to name.
 * Reads only the slot->descriptor map and the registry entry; nothing the index points AT. (R291) */
static int
wj_fixed_index_jit_desc (int idx, int *out_kind)
{
	int probe, k;
	for (k = 0; k < 2; ++k) {
		int ci, desc_id;
		WjRegEntry *re;
		probe = k == 0 ? idx : idx + 1;     /* an e-slot is allocated immediately before its f-slot */
		if (probe <= 0)
			continue;
		ci = probe / WJ_SLOT_CHUNK;
		if (ci < 0 || ci >= WJ_SLOT_NCHUNKS || !wj_fslot_desc_chunks [ci])
			continue;
		mono_memory_barrier ();
		desc_id = wj_fslot_desc_chunks [ci][probe % WJ_SLOT_CHUNK];
		if (desc_id <= 0 || desc_id > wj_reg_n)
			continue;
		re = wj_reg_at (desc_id - 1);
		if (re && (k == 0 ? re->f == idx : re->e == idx)) {
			*out_kind = k;
			return desc_id;
		}
	}
	return 0;
}

/* Return the admitted direct managed callee's f-slot, or zero for every shape whose dispatch can enter
 * the runtime (rgctx, icall, virtual/residual, unresolved, or recursion). Keep the synchronized-wrapper
 * normalization identical to the actual OP_CALL lowering. */
static int
wj_direct_admitted_fslot (MonoCompile *cfg, MonoInst *ins)
{
	MonoCallInst *call;
	MonoMethod *m;
	extern int mono_wasm_jit_get_callee_fslot (MonoMethod *m);
	extern MonoMethod *mono_marshal_get_synchronized_wrapper (MonoMethod *enter_method);
	switch (ins->opcode) {
	case OP_CALL: case OP_VOIDCALL: case OP_FCALL: case OP_LCALL: case OP_RCALL: case OP_VCALL2:
		break;
	default:
		return 0;
	}
	call = (MonoCallInst *) ins;
	m = call->method;
	if (!m || call->rgctx_reg || m == cfg->method)
		return 0;
	if (m->iflags & METHOD_IMPL_ATTRIBUTE_SYNCHRONIZED)
		m = mono_marshal_get_synchronized_wrapper (m);
	m = wj_canonical_callee (m);
	if (!m || m == cfg->method)
		return 0;
	return mono_wasm_jit_get_callee_fslot (m);
}

/* GC-point classifier after resolving direct method effects. Calls outside this narrow admitted-direct
 * set remain conservative. A no-GC callee may itself call earlier no-GC callees, making this transitive. */
static gboolean
wj_ins_is_effective_gcpoint (MonoCompile *cfg, MonoInst *ins)
{
	extern int mono_wasm_jit_cha_fb_nogc;
	if (!wj_ins_is_gcpoint (ins, wj_method_raise_exempt (cfg)))
		return FALSE;
	if (G_UNLIKELY (mono_wasm_jit_cha_fb_nogc) && MONO_IS_CALL (ins) && ((MonoCallInst *) ins)->wasm_cha_fb_call)
		return FALSE;   /* MONO_WASM_JIT_CHA_FB_NOGC: AN INSTRUMENT (mini-wasm.c) */
	if (!wj_fslot_is_nogc (wj_direct_admitted_fslot (cfg, ins)))
		return TRUE;
	WJ_ASSUME (cfg, WJ_ASSUME_NOGC, ((MonoCallInst *) ins)->method, 0);
	return FALSE;
}

/* The same classification as seen by the consumers that PUBLISH a no-collection claim outside this
 * frame -- method_nogc (read by every caller's direct-call admission), effective_gcp_count (gates the
 * lazy frame), prior_gcps_are_polls and the terminal-vcall handoff. Under RAISE_NOGC a raise counts
 * here even though it does not count for this method's own def/use generations, because the raise really
 * does allocate; only the "nothing in THIS frame reads a vreg afterwards" half of the argument survives.
 * Identical to wj_ins_is_effective_gcpoint with the knob off. */
static gboolean
wj_ins_is_published_gcpoint (MonoCompile *cfg, MonoInst *ins)
{
	if (mono_wasm_jit_raise_nogc && wj_ins_is_raise (ins))
		return TRUE;   /* no raise opcode is a call, so the direct-callee resolution cannot apply */
	return wj_ins_is_effective_gcpoint (cfg, ins);
}

/*
 * A virtual forwarding call can take ownership of its reference roots at the call boundary:
 *
 *  - a compact-PIC hit has no managed safepoint between loading the caller's wasm locals and entering
 *    the already-admitted target;
 *  - a miss first acquires a worker-local conservative root frame (native allocation/root-table work,
 *    no managed allocation), copies every argument into it, and only then resolves or invokes code
 *    which may collect.
 *
 * Keep this tied to the exact machinery providing that guarantee. The legacy residual scratch is not
 * a GC root and must continue to make the caller retain its slots.
 */
static gboolean
wj_ins_is_pinned_vcall_forward (MonoInst *ins)
{
	MonoCallInst *call;

	switch (ins->opcode) {
	case OP_CALL_MEMBASE: case OP_VOIDCALL_MEMBASE: case OP_FCALL_MEMBASE:
	case OP_LCALL_MEMBASE: case OP_RCALL_MEMBASE:
		break;
	default:
		return FALSE;
	}
	call = (MonoCallInst *) ins;
	/* ALWAYS FALSE IN THE SHIPPED CONFIGURATION, AND THAT IS LOAD-BEARING RATHER THAN VESTIGIAL.
	 *
	 * This used to read `mono_wasm_jit_vcall_inline_ic && mono_wasm_jit_vcall_shared_miss_enabled && ...`.
	 * INLINE_IC ships 1, so dropping that conjunct is right -- but VCALL_SHARED_MISS ships **0**, so the
	 * whole expression has always evaluated FALSE in the product, and dropping THAT conjunct silently
	 * turns the classification back ON. It is not a no-op: when baking a knob to its shipped value,
	 * substitute the VALUE, never delete the conjunct. For a knob that ships 0 the guarded code goes
	 * away -- the guard does not.
	 *
	 * WHY IT MUST STAY OFF. This predicate is what lets a forwarding virtual call's argument SKIP the
	 * used-at-a-GC-point clause in WJ_SL_USE, on the theory that the callee takes ownership of the root.
	 * That promise does not hold on the PIC MISS path: every observed failure landed in
	 * mini_llvmonly_init_vtable_slot -> resolve_vcall on a receiver sgen had already turned into a
	 * nursery filler. It is the mechanism behind the whole MONO_WASM_JIT_RAISE_NOGC saga, and the
	 * measurement is unambiguous: "disabling wj_ins_is_pinned_vcall_forward outright (SHARED_MISS=0) is
	 * clean 0/4 against a 4/4 control; gating only the `_fwd` skip in WJ_SL_USE changed nothing (3/4 vs
	 * 2/4)".
	 *
	 * So the product has been safe by a side effect of a PERFORMANCE decision -- VCALL_SHARED_MISS ships
	 * 0 because turning it off measured -13.2%% p50 / +19.9%% fps, which has nothing to do with the GC.
	 * Those two facts sat ~3,800 lines apart in this file and were never joined up, which is why
	 * raise_nogc=1 read as "unverified" for so long. Returning FALSE makes the protection DELIBERATE
	 * instead of accidental.
	 *
	 * BE PRECISE ABOUT WHAT THIS DOES AND DOES NOT DISABLE. `_fwd` in WJ_SL_USE has TWO sources:
	 *     forward_call = gcp && (wj_direct_admitted_fslot (cfg, insl) > 0 || pinned_vforward)
	 * Only the second is this predicate. The first -- a DIRECT call to an already-admitted f-slot --
	 * stays live and is sound: that callee really does take ownership of the root, with no PIC miss in
	 * between. The measurement separates them explicitly: "gating only the `_fwd` skip in WJ_SL_USE
	 * changed nothing (3/4 vs 2/4), which is what pins it to THIS consumer". So the claim here is the
	 * narrow one -- the UNSOUND consumer is off -- not "no argument ever skips its pin".
	 *
	 * RAISE_NOGC=2 RE-ARMS IT, and that is the whole point of level 2: it is a POSITIVE CONTROL, not a
	 * shipping mode. Gating the control HERE rather than only on the gen_skipped_raises term is what
	 * makes it a control at all -- with this predicate FALSE, that term is never read, so levels 1 and 2
	 * would be the same codegen and a clean level-2 run would prove nothing. Level 2 restores the exact
	 * pre-fix shape: the classification on, and the guard off. */
	{
		extern int mono_wasm_jit_raise_nogc;
		if (mono_wasm_jit_raise_nogc != 2)
			return FALSE;
	}
	return call->method && (call->method->flags & METHOD_ATTRIBUTE_VIRTUAL) &&
		call->signature && call->signature->hasthis && call->call_info;
}

static void
wj_result_add_direct_dep (MonoWasmJitResult *res, int fslot, guint32 sig_id, MonoMethod *callee)
{
	int i;
	if (fslot <= 0)
		return;
	for (i = 0; i < res->ndirect_deps; ++i)
		if (res->direct_deps [i] == fslot) {
			if (res->direct_dep_sig [i] != sig_id)
				res->direct_deps_truncated = 1; /* same slot observed with two ABIs: reject emission */
			return;
		}
	if (res->ndirect_deps < MIN (mono_wasm_jit_direct_deps, MONO_WASM_JIT_MAX_DIRECT_DEPS)) {
		res->direct_deps [res->ndirect_deps] = fslot;
		res->direct_dep_method [res->ndirect_deps] = callee;
		res->direct_dep_sig [res->ndirect_deps++] = sig_id;
	}
	else
		res->direct_deps_truncated = 1;
}

#endif

/* Scalar-vtype call ABI (MONO_WASM_JIT_VTYPE_SCALAR / _REF). A struct mini_wasm_is_scalar_vtype accepts
 * (<=8 bytes, exactly one field) is passed in the wasm ABI BY ITS SINGLE FIELD's scalar, not by address
 * (get_storage -> ArgVtypeAsScalar -> LLVMArgWasmVtypeAsScalar). wj_scalar_vtype_valtype returns that
 * scalar's wasm valtype (sets *out, returns TRUE), else FALSE. A ref-free struct is gated on
 * VTYPE_SCALAR (its ByVal value lives in an addr-frame slot); a ref-etype one (single object field,
 * e.g. RuntimeTypeHandle{RuntimeType}) on VTYPE_SCALAR_REF — its single ref lives in a GC-scanned
 * ref-shadow slot (ldaddr pre-pass sentinel addrslot=-2) so it is tracked as a pinning root.
 * Cross-available (used by the emit below in both builds). */
static gboolean
wj_scalar_vtype_valtype (MonoType *t, WasmValtype *out)
{
	MonoType *ut, *etype = NULL;
	MonoClass *k;
	WasmValtype ev;
	if (!t || m_type_is_byref (t))
		return FALSE;
	ut = mini_get_underlying_type (t);
	if (ut->type != MONO_TYPE_VALUETYPE && ut->type != MONO_TYPE_GENERICINST)
		return FALSE;
	if (mini_is_gsharedvt_variable_type (ut))
		return FALSE;
	if (!mini_wasm_is_scalar_vtype (ut, &etype) || !etype)
		return FALSE;
	k = mono_class_from_mono_type_internal (ut);
	if (!k)
		return FALSE;
	/* MONO_WASM_JIT_VTYPE_SCALAR and _SCALAR_REF gated these two arms and both shipped 1. The ref-etype
	 * arm is the GC-critical one: the single reference lives in a GC-SCANNED ref-shadow slot, so
	 * OP_LDADDR yields refbase+slot*4 and the field store/load track it as a pinning root, and the
	 * store's inline card barrier marks a HARMLESS card (wasm32 has no overlapping cards -- the 8 MB
	 * table covers the whole 32-bit space, so a non-heap mark is in-bounds and never scanned). Both
	 * arms are now unconditional; validate any change here with STOREGUARD/OBJGUARD, not with fps. */
	if (m_class_has_references (k) || m_class_has_ref_fields (k)) {
		if (!mini_type_is_reference (etype))
			return FALSE;   /* a ref-BEARING vtype is scalar only when its single field IS the ref */
	}
	ev = wasm_valtype_of_type (etype);
	if (ev == 0 || ev == WASM_VOID)
		return FALSE;
	*out = ev;
	return TRUE;
}

/*
 * WasmCallInfo: the single declarative wasm ABI descriptor for a MonoMethodSignature, shared by every
 * call-emit path (method self-sig, JIT->JIT, inline-AOT, interp residual, vcall ICs). It replaces the
 * ~8 sites that each re-derived a WasmFuncType from the signature by hand (the reviewer's "several bugs
 * come from paths independently reconstructing the same ABI"). mono_wasm_get_call_info builds the
 * CANONICAL callee functype -- [this i32] + params -> ret, with NO trailing rgctx/extra arg (that is a
 * per-call-site concern, layered on top where needed) -- using exactly the rules the direct-call path
 * used: this -> i32, each param via wasm_valtype_of_type with a ref-free/ref scalar-vtype fallback
 * (LLVMArgWasmVtypeAsScalar), ret via wasm_valtype_of_type. Unrepresentable shapes leave valid=FALSE
 * with a fail_reason the consumer bails on (preserving today's bail accounting). Hidden vret
 * (ArgValuetypeAddrInIReg) sets vret_byaddr and, until the vret lowering lands, still bails.
 */
typedef enum {
	WJ_ARG_SCALAR,          /* one wasm scalar (incl. managed byref/ptr/obj as i32, i8 as i64, ...) */
	WJ_ARG_VTYPE_SCALAR,    /* ArgVtypeAsScalar: struct passed as its single-field etype scalar */
	WJ_ARG_VTYPE_BYADDR,    /* ArgValuetypeAddrOnStack: i32 pointer to a caller-owned copy (MONO_WASM_JIT_VTYPE_BYADDR) */
	WJ_ARG_GSHAREDVT,       /* ArgGsharedVTOnStack: unsupported here */
	WJ_ARG_INVALID,
} WjArgKind;

typedef struct {
	WjArgKind kind;
	WasmValtype wtype;      /* wasm valtype (this -> WASM_I32; WASM_VOID only for a void ret) */
	MonoType *type;         /* the managed arg/ret type (NULL for the synthetic this) */
	MonoType *etype;        /* scalar-vtype single-field etype, else NULL */
	gint32 vsize, valign;   /* WJ_ARG_VTYPE_BYADDR (and byaddr ret): mono_class_value_size of the struct, else 0 */
} WjArgInfo;

typedef struct {
	guint8 valid;           /* FALSE -> the consumer bails with fail_reason */
	const char *fail_reason;
	gint16 fail_arg;         /* invalid ABI: -1 return, >=0 explicit parameter, -2 non-type failure */
	guint8 hasthis;
	guint8 vret_byaddr;     /* ret is a by-address vtype (hidden vret). Valid under MONO_WASM_JIT_VRET: the
	                         * internal convention appends a TRAILING i32 vret-pointer param to ftype and the
	                         * wasm ret becomes void (managed-arg -> wasm-param index mapping stays identity;
	                         * the native AOT ABI is vret-FIRST — the inline-AOT call path reorders). With the
	                         * flag off it implies !valid, as before. */
	int nargs;              /* hasthis + param_count (NOT counting the vret param; ftype.nparams does) */
	WjArgInfo ret;
	WjArgInfo args [WASM_FUNCTYPE_MAX_PARAMS];
	WasmFuncType ftype;     /* canonical callee functype: [this i32] + params [+ vret i32] -> ret */
	guint32 f_sig_id;       /* wj_functype_hash (&ftype); the persisted per-method ABI fingerprint */
} WasmCallInfo;

/*
 * TRUE iff T is a plain by-address-able value type — the ArgValuetypeAddrOnStack /
 * ArgValuetypeAddrInIReg class of get_storage above, and ONLY that class: scalar-vtypes are
 * excluded so WJ_ARG_VTYPE_BYADDR <=> the native AOT ABI also passes a pointer (the inline-AOT
 * path then never has an internal-vs-native kind mismatch). SIMD is excluded (16-byte interp
 * alignment + v128 ABI, neither wired up); gsharedvt-variable is not a concrete layout; the size
 * cap matches the ldaddr-vtype addr-frame cap.
 */
static gboolean
wj_byaddr_vtype (MonoType *t, gint32 *vsize, gint32 *valign)
{
	MonoType *ut;
	MonoClass *k;
	guint32 al = 0;
	if (m_type_is_byref (t))
		return FALSE;
	ut = mini_get_underlying_type (t);
	if (!MONO_TYPE_ISSTRUCT (ut))
		return FALSE;
	if (mini_is_gsharedvt_variable_type (ut))
		return FALSE;
	{
		MonoType *setype = NULL;
		if (mini_wasm_is_scalar_vtype (ut, &setype))
			return FALSE;
	}
	k = mono_class_from_mono_type_internal (ut);
	if (!k || m_class_is_simd_type (k))
		return FALSE;
	*vsize = (gint32) mono_class_value_size (k, &al);
	*valign = (gint32) al;
	if (*vsize <= 0 || *vsize > 4096)
		return FALSE;
	return TRUE;
}

/* Can a delegate target be reached by the EMITTED delegate PIC -- i.e. does its signature lower to a
 * functype the emitted call site can express?
 *
 * THIS IS A DIFFERENT QUESTION FROM `scalar`, AND CONFLATING THEM IS WHY 100% OF DELEGATE SLOW-PATH
 * DISPATCHES ARE BY-VALUE VTYPE ARGS (9,354,181 per window, measured).
 *
 * `scalar` -- `mono_mint_type (t) != MINT_TYPE_VT` per param -- is about the INTERPRETER'S STACKVAL
 * LAYOUT. It exists because the `e` entry thunk reads its arguments at interp offsets with vtypes
 * stored INLINE, while the JIT scratch is a flat 8-byte grid holding a vtype's copy ADDRESS; the two
 * coincide only when every argument is a plain scalar. That is a real constraint ON `e`.
 *
 * The EMITTED PIC never touches the interp layout. It calls the target's `f` directly through the call
 * site's OWN lowered functype (`ftd`/`dftd`, built from mono_wasm_get_call_info over the Invoke
 * signature), and that lowering already ADMITS WJ_ARG_VTYPE_BYADDR -- a by-value vtype becomes an i32
 * pointer on both sides, which is exactly what the JIT caller spilled. So the PIC could always have
 * dispatched these targets; it was refused by a flag describing a constraint it does not have.
 *
 * The condition here is therefore the one the CALL actually needs: every argument lowers to one of the
 * three kinds the emitted site accepts, and the return is not by-address (a site with a by-addr vtype
 * return fails emission outright -- "vcall ret type" -- which is why the VTRET bucket measured 0).
 *
 * Called only when a recipe is CREATED, from wasm_jit_prepare_delegate_call, which is the documented
 * pre-spill point: the caller's arguments are still live in its GC-scanned shadow frame, so resolving a
 * signature here is safe in a way it is NOT at the dispatch site. */
static void mono_wasm_get_call_info (MonoMethodSignature *sig, WasmCallInfo *ci);

gboolean
mono_wasm_jit_delegate_abi_ok (MonoMethod *target)
{
	MonoMethodSignature *sig;
	WasmCallInfo ci;
	int i;

	if (!target)
		return FALSE;
	sig = mono_method_signature_internal (target);
	if (!sig)
		return FALSE;
	mono_wasm_get_call_info (sig, &ci);
	if (!ci.valid || ci.vret_byaddr)
		return FALSE;
	for (i = 0; i < ci.nargs; ++i) {
		if (ci.args [i].kind != WJ_ARG_SCALAR && ci.args [i].kind != WJ_ARG_VTYPE_SCALAR &&
		    ci.args [i].kind != WJ_ARG_VTYPE_BYADDR)
			return FALSE;
	}
	return TRUE;
}

/* C-side twins of the by-addr classification, for the residual marshal (interp.c): call_interp /
 * aot_call_lean must deref EXACTLY the scratch slots the emitter spilled as copy ADDRESSES (a by-addr
 * vtype arg) and write VT returns through the caller pointer at WJ_SCRATCH_VRET_OFF — nothing else.
 * Includes the flag gates so classification is identical on both sides of the boundary. */
gboolean
mono_wasm_jit_arg_is_byaddr (MonoType *t)
{
	gint32 sz, al;
	return wj_byaddr_vtype (t, &sz, &al);
}

gboolean
mono_wasm_jit_ret_is_byaddr (MonoType *t)
{
	gint32 sz, al;
	return wj_byaddr_vtype (t, &sz, &al);
}


static void
mono_wasm_get_call_info (MonoMethodSignature *sig, WasmCallInfo *ci)
{
	int i;
	memset (ci, 0, sizeof (*ci));
	ci->fail_arg = -2;
	ci->valid = TRUE;
	ci->hasthis = sig->hasthis ? 1 : 0;
	ci->nargs = sig->hasthis + sig->param_count;
	if (ci->nargs > mono_wasm_jit_max_params) { ci->valid = FALSE; ci->fail_reason = "call nargs"; return; }

	if (sig->hasthis) {
		ci->args [0].kind = WJ_ARG_SCALAR;
		ci->args [0].wtype = WASM_I32;
		ci->ftype.params [ci->ftype.nparams++] = WASM_I32;
	}
	for (i = 0; i < (int) sig->param_count; ++i) {
		WjArgInfo *a = &ci->args [i + sig->hasthis];
		WasmValtype pv = wasm_valtype_of_type (sig->params [i]);
		a->type = sig->params [i];
		if (pv == 0 || pv == WASM_VOID) {
			/* BYVAL scalar-vtype arg: declare the param as its single-field etype scalar (the AOT
			 * callee's LLVMArgWasmVtypeAsScalar ABI). Multi-field/large vtype: i32 pointer to a
			 * caller-owned copy (ArgValuetypeAddrOnStack). Anything else is unrepresentable -> bail. */
			WasmValtype sv;
			if (wj_scalar_vtype_valtype (sig->params [i], &sv)) {
				a->kind = WJ_ARG_VTYPE_SCALAR;
				a->etype = sig->params [i];
				pv = sv;
			} else if (wj_byaddr_vtype (sig->params [i], &a->vsize, &a->valign)) {
				a->kind = WJ_ARG_VTYPE_BYADDR;
				pv = WASM_I32;
			} else {
				ci->valid = FALSE;
				ci->fail_arg = (gint16) i;
				ci->fail_reason = mini_is_gsharedvt_variable_type (mini_get_underlying_type (sig->params [i]))
					? "call arg gsharedvt" : "call arg type";
				return;
			}
		} else {
			a->kind = WJ_ARG_SCALAR;
		}
		a->wtype = pv;
		ci->ftype.params [ci->ftype.nparams++] = pv;
	}

	ci->ret.type = sig->ret;
	if (sig->ret->type == MONO_TYPE_VOID) {
		ci->ret.kind = WJ_ARG_SCALAR;
		ci->ret.wtype = WASM_VOID;
		ci->ftype.ret = WASM_VOID;
	} else {
		WasmValtype rv = wasm_valtype_of_type (sig->ret);
		if (rv == 0 || rv == WASM_VOID) {
			WasmValtype sv;
			if (wj_scalar_vtype_valtype (sig->ret, &sv)) {
				/* ArgVtypeAsScalar: return the struct's single field directly, matching LLVM's
				 * native wasm ABI. */
				ci->ret.kind = WJ_ARG_VTYPE_SCALAR;
				ci->ret.etype = sig->ret;
				ci->ret.wtype = sv;
				ci->ftype.ret = sv;
			} else {
				/* Multi-field vtype return via a trailing hidden by-address pointer. */
				ci->vret_byaddr = 1;
				if (!wj_byaddr_vtype (sig->ret, &ci->ret.vsize, &ci->ret.valign)) {
					ci->valid = FALSE;
					ci->fail_arg = -1;
					ci->fail_reason = mini_is_gsharedvt_variable_type (mini_get_underlying_type (sig->ret))
						? "call ret gsharedvt" : "call ret type";
					return;
				}
				if (ci->ftype.nparams + 1 > mono_wasm_jit_max_params) { ci->valid = FALSE; ci->fail_reason = "call nargs"; return; }
				ci->ret.kind = WJ_ARG_VTYPE_BYADDR;
				ci->ret.wtype = WASM_VOID;
				ci->ftype.params [ci->ftype.nparams++] = WASM_I32;
				ci->ftype.ret = WASM_VOID;
			}
		} else {
			ci->ret.kind = WJ_ARG_SCALAR;
			ci->ret.wtype = rv;
			ci->ftype.ret = rv;
		}
	}
	ci->f_sig_id = wj_functype_hash (&ci->ftype);
}

/*
 * Describe a JITted method's `f` signature for the jiterpreter's native->interp entry trampoline, which
 * forwards to it directly with call_indirect.
 *
 * The trampoline is handed each argument as a POINTER to the value (the gsharedvt-in convention), while
 * `f` takes values, so per argument it needs both how to LOAD it and what wasm type results. Both come
 * from mono_wasm_get_call_info here rather than being re-derived in TypeScript: it is the same
 * classification the emitter used to build `f`, and wasm checks call_indirect signatures exactly, so any
 * divergence would be a trap at the first call rather than a bail. (jiterpreter's own
 * mono_jiterp_type_get_raw_value_size cannot serve: it reports 4 for both i32 and r4, which is why the
 * existing marshaller has "FIXME: 4 and 8-byte floats" and routes them to a helper call.)
 *
 * kinds[i]  : WJ_ENTRY_LD_* below — the load to perform on argument i's pointer.
 * vtypes[i] : the wasm valtype of argument i; vtypes[nargs] is the RETURN valtype (WASM_VOID if none).
 *
 * Returns the argument count (including `this`), or -1 if this method is not eligible.
 */
#define WJ_ENTRY_LD_I32      0
#define WJ_ENTRY_LD_I64      1
#define WJ_ENTRY_LD_F32      2
#define WJ_ENTRY_LD_F64      3
#define WJ_ENTRY_LD_I8_S     4
#define WJ_ENTRY_LD_U8       5
#define WJ_ENTRY_LD_I16_S    6
#define WJ_ENTRY_LD_U16      7
#define WJ_ENTRY_LD_ASIS     8   /* the local already holds the value (this-reference, byref, pointer) */

#ifdef HOST_BROWSER
EMSCRIPTEN_KEEPALIVE int
mono_wasm_jit_entry_sig (MonoMethod *method, guint8 *kinds, guint8 *vtypes, int max)
{
	WasmCallInfo ci;
	MonoMethodSignature *sig;
	int i, nargs, nparams;

	if (!method || !kinds || !vtypes)
		return -1;
	mono_wasm_jit_auto_init ();   /* the knob below must have been read: the trampoline bakes this answer */
	sig = mono_method_signature_internal (method);
	if (!sig)
		return -1;
	nparams = (int) sig->param_count;
	nargs = nparams + (sig->hasthis ? 1 : 0);
	if (nargs + 1 > max)
		return -1;

	mono_wasm_get_call_info (sig, &ci);
	if (!ci.valid || ci.vret_byaddr || ci.nargs != nargs)
		return -1;
	for (i = 0; i < nargs; ++i) {
		MonoType *t;
		if (ci.args [i].kind != WJ_ARG_SCALAR)
			return -1;
		vtypes [i] = (guint8) ci.args [i].wtype;

		if (sig->hasthis && i == 0) {
			kinds [i] = WJ_ENTRY_LD_ASIS;   /* the trampoline's this_arg local is the object pointer */
			continue;
		}
		t = sig->params [i - (sig->hasthis ? 1 : 0)];
		if (m_type_is_byref (t)) {
			kinds [i] = WJ_ENTRY_LD_ASIS;   /* byref: the pointer IS the value */
			continue;
		}
		switch (mini_get_underlying_type (t)->type) {
		case MONO_TYPE_BOOLEAN: case MONO_TYPE_U1: kinds [i] = WJ_ENTRY_LD_U8; break;
		case MONO_TYPE_I1:                         kinds [i] = WJ_ENTRY_LD_I8_S; break;
		case MONO_TYPE_CHAR: case MONO_TYPE_U2:    kinds [i] = WJ_ENTRY_LD_U16; break;
		case MONO_TYPE_I2:                         kinds [i] = WJ_ENTRY_LD_I16_S; break;
		case MONO_TYPE_I4: case MONO_TYPE_U4:      kinds [i] = WJ_ENTRY_LD_I32; break;
		case MONO_TYPE_I8: case MONO_TYPE_U8:      kinds [i] = WJ_ENTRY_LD_I64; break;
		case MONO_TYPE_R4:                         kinds [i] = WJ_ENTRY_LD_F32; break;
		case MONO_TYPE_R8:                         kinds [i] = WJ_ENTRY_LD_F64; break;
		case MONO_TYPE_I: case MONO_TYPE_U:
		case MONO_TYPE_PTR: case MONO_TYPE_FNPTR:
		case MONO_TYPE_OBJECT: case MONO_TYPE_STRING: case MONO_TYPE_CLASS:
		case MONO_TYPE_SZARRAY: case MONO_TYPE_ARRAY:
			kinds [i] = WJ_ENTRY_LD_I32; break;
		default:
			return -1;   /* value types, generic instances, anything unclassified */
		}
		/* The load must produce exactly the type the callee declares, or the call_indirect traps. */
		if ((kinds [i] == WJ_ENTRY_LD_I64 && vtypes [i] != WASM_I64) ||
		    (kinds [i] == WJ_ENTRY_LD_F32 && vtypes [i] != WASM_F32) ||
		    (kinds [i] == WJ_ENTRY_LD_F64 && vtypes [i] != WASM_F64) ||
		    (kinds [i] <= WJ_ENTRY_LD_I32 && kinds [i] != WJ_ENTRY_LD_I64 && vtypes [i] != WASM_I32) ||
		    (kinds [i] >= WJ_ENTRY_LD_I8_S && kinds [i] <= WJ_ENTRY_LD_U16 && vtypes [i] != WASM_I32))
			return -1;
	}
	vtypes [nargs] = (guint8) ci.ret.wtype;   /* WASM_VOID for void */
	/* MONO_WASM_JIT_SP_ARG: `f` takes a trailing frame base. The trampoline passes s.p, which is exact there -- it is
	 * entered from native code -- through the global its builder imports (mono_wasm_jit_sp_arg_mode tells it to).
	 * Counted: the direct forwards that carry one. */
	if (mono_wasm_jit_sp_arg)
		mono_atomic_inc_i32 (&mono_wasm_jit_sp_arg_entry_sig);
	return nargs;
}

/* MONO_WASM_JIT_SP_ARG, for jiterpreter-interp-entry.ts: non-zero = the `f` type its direct forward call_indirects
 * ends in an i32 frame base, for which it passes the imported s.p; 2 = and it puts s.p back after `f` returns, as the
 * entry thunk `e` does (a JIT body leaves the global wherever its last native call put it). */
EMSCRIPTEN_KEEPALIVE int
mono_wasm_jit_sp_arg_mode (void)
{
	mono_wasm_jit_auto_init ();
	return mono_wasm_jit_sp_arg;
}
#endif


/*
 * MONO_WASM_JIT_AOT_ENTRY — hand AOT/native callers a direct call into our JITted body.
 *
 * interp_create_method_pointer_llvmonly hands AOT code a ftndesc whose target eventually reaches
 * mono_jiterp_interp_entry. That path ALREADY redirects to us (interp.c: if wasm_jit_slot > 0 it calls
 * mono_wasm_jit_invoke_caught -> the e-thunk -> our body), so for a method we have compiled every step
 * around the call is pure boundary overhead: InterpFrame setup, get_arg_offset_fast, stack-pointer
 * juggling, GC-unsafe transition, LMF push/pop, and stackval marshalling in and out. Measured at 7.6% of
 * steady-state time (mono_jiterp_interp_entry 5.99 + _prologue 1.16 + stackval_from_data 0.46).
 *
 * This builds a one-function adapter module forwarding (args..., extra) to the method's f-slot, and
 * returns its table slot. Callers install it as the ftndesc target.
 *
 * Restricted on purpose (see the gate below): the adapter's parameter list has to agree EXACTLY with how
 * mono lowered the same signature for AOT, or the call_indirect signature check traps.
 */


/* Verbose-only detail for signature bails. Keep this out of the aggregate counters: it deliberately
 * performs name/layout queries and is intended for short MONO_WASM_JIT_VERBOSE=2 diagnosis runs.
 * `arg` is -1 for the return, >=0 for an explicit parameter, and -2 when only the overall arity is
 * known. Printing both the raw wasm classification and each feature gate makes a "call ret type"
 * actionable without another instrumentation build. */
static void
wj_print_bail_sig (const char *site, MonoMethod *callee, MonoMethodSignature *sig, int arg)
{
	char *cn = callee ? mono_method_get_full_name (callee) : NULL;

	if (!sig) {
		printf (" [sig site=%s callee=%s signature=null]", site ? site : "?", cn ? cn : "<indirect>");
		g_free (cn);
		return;
	}
	if (arg < -1 || arg >= (int) sig->param_count) {
		{ extern int mono_wasm_jit_max_params;
		  /* the limit the bail hit: wasm params are this + args + the frame-base argument (MONO_WASM_JIT_MAX_PARAMS) */
		  printf (" [sig site=%s callee=%s part=arity hasthis=%d params=%d, arity limit %d]", site ? site : "?",
			cn ? cn : "<indirect>", sig->hasthis ? 1 : 0, (int) sig->param_count, mono_wasm_jit_max_params); }
		g_free (cn);
		return;
	}

	{
		MonoType *type = arg < 0 ? sig->ret : sig->params [arg];
		MonoType *ut = mini_get_underlying_type (type);
		MonoType *scalar_etype = NULL;
		MonoClass *klass = MONO_TYPE_ISSTRUCT (ut) ? mono_class_from_mono_type_internal (ut) : NULL;
		char *tn = mono_type_full_name (type);
		char *sen = NULL;
		gint32 byaddr_size = 0, byaddr_align = 0;
		guint32 layout_align = 0;
		int layout_size = klass ? mono_class_value_size (klass, &layout_align) : -1;
		gboolean scalar_candidate = mini_wasm_is_scalar_vtype (ut, &scalar_etype);
		gboolean byaddr_candidate = wj_byaddr_vtype (type, &byaddr_size, &byaddr_align);
		WasmValtype raw = wasm_valtype_of_type (type);
		WasmValtype scalar_wasm = scalar_etype ? wasm_valtype_of_type (scalar_etype) : 0;
		if (scalar_etype)
			sen = mono_type_full_name (scalar_etype);

		printf (" [sig site=%s callee=%s part=%s index=%d type=%s mono=%d underlying=%d raw_wasm=%d"
			" struct=%d gsharedvt=%d simd=%d refs=%d scalar_candidate=%d scalar_type=%s scalar_wasm=%d byaddr_candidate=%d"
			" size=%d align=%u byaddr_size=%d byaddr_align=%d]",
			site ? site : "?", cn ? cn : "<indirect>", arg < 0 ? "ret" : "arg", arg,
			tn ? tn : "?", (int) type->type, (int) ut->type, (int) raw,
			klass ? 1 : 0, mini_is_gsharedvt_variable_type (ut) ? 1 : 0,
			klass && m_class_is_simd_type (klass) ? 1 : 0,
			klass && (m_class_has_references (klass) || m_class_has_ref_fields (klass)) ? 1 : 0,
			scalar_candidate ? 1 : 0, sen ? sen : "-", (int) scalar_wasm, byaddr_candidate ? 1 : 0,
			layout_size, (unsigned) layout_align, (int) byaddr_size, (int) byaddr_align);
		g_free (sen);
		g_free (tn);
	}
	g_free (cn);
}

/* Emit a BYVAL ref-free scalar-vtype call arg onto the wasm stack. The ByVal value is addr-frame-backed
 * (LDADDR_VTYPE gave the source vtype temp a slot, and LOWER-VTYPE-OPTS lowered its vzero/field-store/
 * vmove to plain stores into that slot), so load the single field (offset 0) as the etype scalar — what
 * the AOT callee's LLVMArgWasmVtypeAsScalar param expects. Returns FALSE (the caller then bails the whole
 * method — safe) if the arg isn't a ref-free scalar vtype or the ByVal value has no addr-frame slot. */
static gboolean
wj_emit_scalar_vtype_arg (WasmBuf *body, WjCtx *c, MonoType *pt, int argvreg)
{
	WasmValtype ev;
	guint32 off;
	if (!wj_scalar_vtype_valtype (pt, &ev))
		return FALSE;
	if (!c->addrslot || argvreg < 0 || argvreg >= c->nvreg)
		return FALSE;
	if (c->addrslot [argvreg] == -2) {
		/* ref-etype scalar vtype: the single ref lives in a GC-scanned ref-shadow slot; load it (i32). */
		if (ev != WASM_I32 || !c->refslot || c->refslot [argvreg] < 0)
			return FALSE;
		wasm_op_local (body, WASM_OP_LOCAL_GET, (guint32) c->refbase);
		if (c->refslot [argvreg] != 0) { wasm_i32_const (body, c->refslot [argvreg] * 4); wasm_op (body, WASM_OP_I32_ADD); }
		wasm_op (body, WASM_OP_I32_LOAD); wasm_memarg (body, 2, 0);
		return TRUE;
	}
	if (c->addrslot [argvreg] < 0)
		return FALSE;
	off = (guint32) c->addrslot [argvreg];
	wasm_op_local (body, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
	switch (ev) {
	case WASM_I32: wasm_op (body, WASM_OP_I32_LOAD); wasm_memarg (body, 2, off); return TRUE;
	case WASM_I64: wasm_op (body, WASM_OP_I64_LOAD); wasm_memarg (body, 3, off); return TRUE;
	case WASM_F32: wasm_op (body, WASM_OP_F32_LOAD); wasm_memarg (body, 2, off); return TRUE;
	case WASM_F64: wasm_op (body, WASM_OP_F64_LOAD); wasm_memarg (body, 3, off); return TRUE;
	default: return FALSE;
	}
}

/* Store an ArgVtypeAsScalar call result (currently on the wasm stack) through the return-temp
 * address captured at WjCallArgs position n. MINI represents every vtype call result as an addressable temp and
 * emits OP_VCALL2 with no scalar dreg, even when the native wasm ABI returns the single field directly. */
static gboolean
wj_store_scalar_vtype_result (WasmBuf *body, WjCtx *c, WasmValtype vt, int addr_vreg)
{
	int g = wasm_valtype_group (vt);
	int tmp;
	WasmOpcode sop;
	guint32 al;
	if (g < 0)
		return FALSE;
	/* i32 always has the ref-store scratch; wider groups have addr-frame scratch because the
	 * addressable vtype result temp itself requires an addr frame. */
	tmp = vt == WASM_I32 ? c->rtmp : c->addr_tmp [g];
	if (tmp < 0)
		return FALSE;
	switch (vt) {
	case WASM_I32: sop = WASM_OP_I32_STORE; al = 2; break;
	case WASM_I64: sop = WASM_OP_I64_STORE; al = 3; break;
	case WASM_F32: sop = WASM_OP_F32_STORE; al = 2; break;
	case WASM_F64: sop = WASM_OP_F64_STORE; al = 3; break;
	default: return FALSE;
	}
	wasm_op_local (body, WASM_OP_LOCAL_SET, (guint32) tmp);
	if (!wasm_ld (body, c, addr_vreg))
		return FALSE;
	wasm_op_local (body, WASM_OP_LOCAL_GET, (guint32) tmp);
	wasm_op (body, sop); wasm_memarg (body, al, 0);
	return TRUE;
}

/*
 * WjCallArgs — the wasm JIT's per-call-site argument descriptor, hung off the (otherwise unused for
 * wasm) call->call_info. Built by mono_wasm_emit_call at method-to-ir time.
 *
 * The emitter reads call arguments POSITIONALLY rather than from the call instruction's sregs: an
 * instruction has MONO_MAX_SRC_REGS of those and a managed signature has arbitrarily many arguments.
 * What each position stores is the DEFINING INSTRUCTION, and the vreg is read back out of it through
 * wj_arg_vreg at the moment of use.
 *
 * That indirection is the whole point of the struct. mono_wasm_emit_call runs long before codegen,
 * and the optimization pipeline in between rewrites vreg NUMBERS -- SSA renaming above all. A cached
 * number silently becomes some other value's vreg, which is a wrong ARGUMENT rather than a bail.
 * A MonoInst* is mempool-allocated and stable for the whole compile, and every pass that renumbers a
 * vreg does it by rewriting exactly the dreg field this reads, so the answer is always current and
 * nothing has to be resynchronized after the pipeline. (capvreg is a narrow, individually justified
 * fallback for one instruction-retiring transform -- see wj_arg_vreg -- not a second general record.)
 */
typedef struct {
	int nargs;             /* managed args including `this`; carrier[]/capvreg[] have nargs+1 entries */
	MonoInst **carrier;    /* [0..nargs-1] arg source; [nargs] the hidden-vret address, or NULL */
	int *capvreg;          /* the vreg each carrier defined AT CAPTURE TIME — see wj_arg_vreg */
	gint32 *copyoff;       /* [0..nargs-1] by-addr copy-region byte offset in the addr frame, -1 = none.
	                        * Filled by the emit-time pre-pass. Not a vreg, so it needs no indirection. */
} WjCallArgs;

/*
 * Current vreg of managed argument AI (AI == nargs is the hidden-vret address), or -1 if there is none.
 * Callers turn -1 into a clean bail rather than emitting an access to local -1.
 *
 * Normally this is just carrier->dreg, read live so that any pass which renumbers the vreg is followed
 * automatically. The capture-time number is the fallback for exactly one situation: mono_local_cprop's
 * reverse copy propagation rewrites `B <- FOO; A <- B` into `A <- FOO` by pointing FOO's dreg at A and
 * MONO_DELETE_INS-ing the carrier -- which NULLIFY_INSes it, leaving dreg == -1. The argument still
 * lands in A, because A is precisely the dreg the producer was retargeted to; only the instruction that
 * used to name it is gone. So falling back to the captured number is not a guess, it is the same value
 * by construction.
 *
 * Nothing else can retire a carrier: mono_local_deadce marks out_ireg_args vregs used, and both
 * mono_ssa_deadce and ssa_cprop's folding only touch defs of cfg->varinfo entries, which a carrier dreg
 * (fresh, singly-defined, non-variable) is not. If a future pass does retire one for another reason,
 * the fallback stops being sound -- so it is deliberately narrow rather than a general "trust the
 * snapshot" rule.
 */
static int
wj_arg_vreg (MonoCallInst *call, int ai)
{
	WjCallArgs *w = (WjCallArgs *) call->call_info;
	MonoInst *c;

	if (!w || ai < 0 || ai > w->nargs)
		return -1;
	c = w->carrier [ai];
	if (!c)
		return -1;
	return c->dreg >= 0 ? c->dreg : w->capvreg [ai];
}

/* The result store of a virtual call (J1e). An OP_VCALL2_MEMBASE site has no scalar dreg: its single-field value-type
 * result, on the wasm stack, goes through the result temp's address at WjCallArgs position nargs. A hidden-vret site
 * never gets here (its wasm ret is void). */
static gboolean
wj_vc_store_result (WasmBuf *body, WjCtx *c, MonoInst *ins, gboolean is_vcall2, const WasmCallInfo *ci, WasmValtype rv)
{
	if (is_vcall2)
		return ci->ret.kind == WJ_ARG_VTYPE_SCALAR &&
			wj_store_scalar_vtype_result (body, c, rv, wj_arg_vreg ((MonoCallInst *) ins, ci->nargs));
	return wasm_st (body, c, ins->dreg);
}

/* Emit one managed-call arg (index ai over the managed args, incl. `this` at 0 when hasthis).
 * A BYVAL ref-free scalar-vtype param (MONO_WASM_JIT_VTYPE_SCALAR) is loaded as its single-field etype
 * scalar from the ByVal value's addr-frame slot. A by-addr vtype param (WJ_ARG_VTYPE_BYADDR) is
 * memory.copied from its source — the vtype's addr-frame slot, or the caller's own incoming by-addr
 * pointer param (sentinel -3) — into this call site's dedicated copy region, and the REGION's address
 * is the arg: the callee owns that copy (byval mutation safe), and re-emitting the copy inline before
 * every call makes loops re-copy per iteration. Everything else is a normal wasm_ld of the arg vreg.
 * Shared by the direct-JIT, inline-AOT and interp-residual arg loops so all three agree on the ABI
 * (the residual spills the pushed value — scalar or copy address — into its scratch slot; the interp
 * side derefs by-addr slots per mono_wasm_jit_arg_is_byaddr). */
static gboolean
wj_emit_one_call_arg (WasmBuf *body, WjCtx *c, const WasmCallInfo *ci, MonoMethodSignature *csig, MonoCallInst *call, int ai)
{
	int pidx = ai - (csig->hasthis ? 1 : 0);
	if (ci && ai >= 0 && ai < ci->nargs && ci->args [ai].kind == WJ_ARG_VTYPE_BYADDR) {
		WjCallArgs *w = (WjCallArgs *) call->call_info;
		int srcvreg = wj_arg_vreg (call, ai);
		gint32 copyoff = (w && ai < w->nargs) ? w->copyoff [ai] : -1;
		if (copyoff < 0 || srcvreg < 0 || srcvreg >= c->nvreg || !c->addrslot)
			return FALSE;
		/* dest: this call site's copy region */
		wasm_op_local (body, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
		wasm_i32_const (body, copyoff);
		wasm_op (body, WASM_OP_I32_ADD);
		/* src: the vtype value's address */
		if (c->addrslot [srcvreg] >= 0) {
			wasm_op_local (body, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
			if (c->addrslot [srcvreg]) { wasm_i32_const (body, c->addrslot [srcvreg]); wasm_op (body, WASM_OP_I32_ADD); }
		} else if (c->addrslot [srcvreg] == -3) {
			if (!wasm_ld (body, c, srcvreg))   /* our own incoming by-addr param holds the address */
				return FALSE;
		} else {
			return FALSE;   /* "vtype arg no addr slot": source vreg lost its addressable backing */
		}
		wasm_i32_const (body, ci->args [ai].vsize);
		wasm_u8 (body, 0xFC); wasm_uleb (body, 10); wasm_u8 (body, 0x00); wasm_u8 (body, 0x00);   /* memory.copy mem0<-mem0 (bulk memory) */
		/* the arg value = the copy's address */
		wasm_op_local (body, WASM_OP_LOCAL_GET, (guint32) c->addrbase);
		wasm_i32_const (body, copyoff);
		wasm_op (body, WASM_OP_I32_ADD);
		return TRUE;
	}
	if (pidx >= 0 && pidx < (int) csig->param_count) {
		WasmValtype sv;
		if (wj_scalar_vtype_valtype (csig->params [pidx], &sv))
			return wj_emit_scalar_vtype_arg (body, c, csig->params [pidx], wj_arg_vreg (call, ai));
	}
	return wasm_ld (body, c, wj_arg_vreg (call, ai));
}

/* IC probe load: i64.atomic.load = 0xfe 0x11 (align 3). Shared by the inline vcall and AOT-vcall cache
 * probes, which read a (vtab-tag, payload) pair packed into one i64 and rely on the load being atomic —
 * a torn read could match the tag while carrying another receiver type's payload. */
static void
wj_emit_ic_load64 (WasmBuf *b, guint32 off)
{
	wasm_op (b, WASM_OP_ATOMIC_PREFIX); wasm_u8 (b, 0x11); wasm_memarg (b, 3, off);
}

/* Fast-path volume profiling (MONO_WASM_JIT_PROFILE_FAST): emit an inline atomic increment of
 * mono_wasm_jit_counters[idx] into the JITted body. &counters[idx] is a link-time-constant address in the
 * runtime's linear memory (the emitter runs in the same process, same memory — just like the embedded C
 * function-pointer constants). i64.atomic.rmw.add (0xfe 0x26, align 3) keeps the count correct when worker
 * threads share the site; the returned old value is dropped. No-op unless profile_fast is set at emit time,
 * so normal STATS runs pay nothing. Only called from HOST_BROWSER fast-path sites; G_GNUC_UNUSED for the
 * cross-compiler build (which never reaches those sites). */

static G_GNUC_UNUSED void
wj_emit_fast_count (WasmBuf *body, int idx)
{
	extern int mono_wasm_jit_profile_fast;
	extern gint64 mono_wasm_jit_counters [];
	if (!mono_wasm_jit_profile_fast)
		return;
	wasm_i32_const (body, (gint32) (intptr_t) &mono_wasm_jit_counters [idx]);
	wasm_i64_const (body, 1);
	wasm_op (body, WASM_OP_ATOMIC_PREFIX); wasm_u8 (body, 0x1f); wasm_memarg (body, 3, 0);   /* i64.atomic.rmw.add (0xfe 0x1f; 0x26 is rmw.SUB!) */
	wasm_op (body, WASM_OP_DROP);
}

/* R311: push `((MonoVTable *) vt_local)->klass->vtable [slot]` -- the method the receiver's class holds in a
 * class-virtual call's vtable slot, which is what the interpreter's get_virtual_method dispatches to. Every
 * load is in bounds for a receiver the call is well-typed for: a subclass's vtable extends its parent's, so
 * slot < vtable_size. MonoVTable.klass is offset 0 on every target, stated rather than assumed. */
static G_GNUC_UNUSED void
wj_emit_class_slot_method (WasmBuf *body, int vt_local, int class_vtable_off, int slot)
{
	int moff = 0;
#ifdef HOST_BROWSER   /* this file also links into mono-aot-cross, which has no class records */
	extern int mono_wasm_class_record_methods_off (void);
	moff = mono_wasm_class_record_methods_off ();   /* CLASS_RECORD & 32: the record's klass->vtable copy */
#endif
	wasm_op_local (body, WASM_OP_LOCAL_GET, (guint32) vt_local);
	if (moff) {
		wasm_i32_const (body, moff);   /* negative: the record is below the vtable, and a memarg offset is unsigned */
		wasm_op (body, WASM_OP_I32_ADD);
		wasm_op (body, WASM_OP_I32_LOAD); wasm_memarg (body, 2, 0);
	} else {
		wasm_op (body, WASM_OP_I32_LOAD); wasm_memarg (body, 2, (guint32) MONO_STRUCT_OFFSET (MonoVTable, klass));
		wasm_op (body, WASM_OP_I32_LOAD); wasm_memarg (body, 2, (guint32) class_vtable_off);
	}
	wasm_op (body, WASM_OP_I32_LOAD); wasm_memarg (body, 2, (guint32) (slot * 4));
}

/* plan2x F4 (MONO_WASM_JIT_F4 & 2): the vreg mono's IR already loaded `this->vtable` into for this call, or -1. A
 * CALL_MEMBASE dispatches through [sreg1 + offset] with sreg1 = vtable_reg = load [this_reg + 0] (calls.c), so when
 * that load is the reaching def in this block and reads the call's own receiver (or the vreg it was copied from), the
 * IC can take the vreg instead of loading [this] a second time -- a load V8 would execute (R378). Scans back
 * within the block only; anything else, including a receiver redefined in between, keeps the reload. */
static G_GNUC_UNUSED int
wj_ir_vtable_vreg (MonoInst *call_ins, int this_vr)
{
	MonoInst *p;
	int v = call_ins->sreg1, alias = -1;
	gboolean alias_redef = FALSE;
	if (v < 0 || this_vr < 0)
		return -1;
	/* this_vr is the call's CARRIER, a copy of the receiver made when the call's arguments were set up
	 * (mono_arch_emit_call), which on the callvirt path is BEFORE the IR's vtable load off the original receiver.
	 * b2 g1 (2026-10-01) read vt_reuse=0 for 96 k unpinned vtable vregs because only the opposite order matched. */
	for (p = call_ins->prev; p; p = p->prev) {
		if (p->dreg == v) {
			int b;
			if (p->opcode != OP_LOAD_MEMBASE || p->inst_offset != MONO_STRUCT_OFFSET (MonoObject, vtable))
				return -1;
			b = p->sreg1;
			if (alias >= 0)   /* the copy came after the load: the load's base must be the copy's source, unchanged */
				return (b == alias && !alias_redef) ? v : -1;
			if (b == this_vr)
				return v;
			/* the copy came before the load: it must copy b, and b must not change in between */
			for (p = p->prev; p; p = p->prev) {
				if (p->dreg == this_vr)
					return (p->opcode == OP_MOVE && p->sreg1 == b) ? v : -1;
				if (p->dreg == b)
					return -1;
			}
			return -1;
		}
		if (p->dreg == this_vr) {
			if (p->opcode != OP_MOVE || alias >= 0)
				return -1;
			alias = p->sreg1;   /* the receiver is a copy: the vtable may have been loaded off the original */
		} else if (alias >= 0 && p->dreg == alias) {
			alias_redef = TRUE;   /* the original changed between the load and the copy */
		}
	}
	return -1;
}

/* plan2x F9: the megamorphic cache's index. MUST match interp.c's wj_mcache_put. The base half is a constant per
 * site, so the emitted probe is two shifts, two xors and an and. */
#define WJ_MCACHE_N 512
static G_GNUC_UNUSED guint32
wj_mcache_bhash (gconstpointer base)
{
	guint32 b = (guint32) (gsize) base;
	return (b >> 3) ^ (b >> 13);
}

/* plan2x F4 (& 8): process-wide words, never freed -- their addresses are baked into modules. */
#define WJ_WORD_CHUNK 8192
static gint32 *wj_word_chunks [1024];
static gint32 wj_word_n;
static G_GNUC_UNUSED gint32 *
wj_word_alloc (void)
{
	gint32 i = mono_atomic_inc_i32 (&wj_word_n) - 1, ck = i / WJ_WORD_CHUNK;
	if (ck >= 1024)
		return NULL;
	if (!wj_word_chunks [ck]) {
		gint32 *c = g_new0 (gint32, WJ_WORD_CHUNK);
		if (mono_atomic_cas_ptr ((gpointer *) &wj_word_chunks [ck], c, NULL) != NULL)
			g_free (c);
	}
	return &wj_word_chunks [ck][i % WJ_WORD_CHUNK];
}
/* type-checking.c (MONO_WASM_JIT_CAST_IC): a site's cache word, from the same process-wide arena */
gint32 *mono_wasm_jit_word_alloc (void);
gint32 *
mono_wasm_jit_word_alloc (void)
{
	return wj_word_alloc ();
}

/* Max distinct call_indirect callee functypes per JITted method (T0/T1 are the 2 base types; these are
 * the extras). Raised 32->128: big hot methods (class_1309:method_6091 LivingEntity, class_922:method_4054
 * entity render) have >32 distinct call signatures and were bailing "too many callee types". wasm allows
 * arbitrarily many functypes, so this is just the on-stack array size (~128*sizeof(WasmFuncType)). */
#define WJ_EXTRA_TYPES_MAX 128

/* --- assembly: relocated member bodies -> one WebAssembly module ---------------------------------
 *
 * This is where every call in every body gets its FORM, and that is the entire point of the relocation
 * machinery: the decision is made here, from the module's own membership, and remade from scratch every
 * time the same bodies are framed again with different neighbours. Producing a batched body used to mean
 * running mini_method_compile once per member; it now means a memcpy pass.
 *
 * Cost, from scratchpad/wj/bytecost.mjs: 29.4 us fixed per module + 15.4 ns per wire byte. Co-location
 * therefore REDUCES total instantiate cost -- every batching regression ever measured here (-26.6% R61b,
 * -35.7% R96, -13.0% R105) was deferral, members running interpreted while their batch formed, not module
 * overhead.
 *
 * The three forms, and what V8 makes of each (R128, read out of turboshaft-graph-interface.cc:2697-2727):
 *   i32.const <fslot>; call_indirect   table bounds check, canonical-type check, index->code-pointer
 *                                      arithmetic, validity check, `call *`     ~15 x86, never inlined
 *   call <import>                      three loads from WasmDispatchTableForImports + `call *`
 *                                                                                ~5 x86, never inlined
 *   call <local funcidx>               `call rel32`                              1 x86, and the ONLY
 *                                                                                form V8 will inline
 */
/*
 * Everything one method contributes to a module, with nothing about the module baked in. This is the unit
 * that gets stored (WjRegEntry.body) and re-framed.
 */
typedef struct _WjBody {
	MonoMethod    *method;
	/* FULL NAME, RESOLVED AT EMIT TIME AND OWNED HERE. Not derived later from `method`, and that is a
	 * correctness requirement rather than a cache.
	 *
	 * `mono_method_get_full_name` is a METADATA operation: it walks the signature through
	 * mono_signature_get_desc -> mono_type_get_desc and lazily resolves parameter types, which wants the
	 * loader lock and a coop-safe thread state. Calling it during ASSEMBLY -- on a worker, inside the
	 * compile section, for members other threads compiled -- faults, and the captured trace is exactly
	 * those frames under wj_assemble (R199, intermittent `memory access out of bounds` at ~33% of runs;
	 * co-location merging surfaces it by raising the number of names resolved per assembly).
	 *
	 * This is the THIRD subsystem to hit it and the two that got it right did the same thing: see
	 * `wj_block_name` ("resolved at record time on a coop thread") and `wj_entry_edges` ("caches full
	 * method names at record time so the main-thread JS dump can read it without taking a lock").
	 * Resolve on the thread that compiled the method, where the metadata is necessarily live -- the
	 * emitter already does exactly that for its own diagnostics (`mname`, and the comment there notes
	 * metadata is stable for the compile lifetime).
	 *
	 * Keeping the FULL name rather than a cheap `Klass:name` label is also deliberate: hotinsn.py's
	 * kind_of() classifies a symbol as OURS only when it looks like a mono full name (a single colon AND
	 * a space), so a shortened label would silently reclassify the whole tier as `aot`. */
	char          *name;
	WasmValtype    param_types [WASM_FUNCTYPE_MAX_PARAMS];
	guint32        nparams;
	WasmValtype    ret_type;
	WasmLocalGroup groups [4];
	WasmBuf        f_body;        /* instruction bytes + relocations; owned */
	WasmBuf        e_body;
	const WasmFuncType **extra_types;   /* nextra entries: the array is owned, the types are everybody's (wj_functype_intern) */
	guint32        nextra;
	guint8         uses_calls;
	guint8         uses_eh_tag;
	int            eh_tpool;
	WjEdge        *edges;         /* plan B4: owned, nedges entries; NULL unless recorded (tier 2, MONO_WASM_JIT_B4) */
	guint32        nedges;
	guint8         t1down;        /* R451: a downgrade recompile's body (MonoCompile.wasm_jit_t1_down), for B4's census */
	gpointer       body_imethod;  /* R516: the InterpMethod this body was compiled against (MonoCompile.wasm_jit_caller_imethod), for the stack walk's module records */
	WjSwInl       *sw_inl;        /* R516: its inlinees (owned; [1..sw_ninl]), for the stack walk's module records */
	int            sw_ninl;
	guint32        nglobals;      /* module-defined globals its body uses (WASM_RELOC_GLOBAL 0..nglobals-1); re-framed with it */
	WasmBuf        g_body;        /* MONO_WASM_JIT_CHA_DEP: the guarded twin G (same functype and locals), owned; empty = none.
	                               * Framed into every module this body is (WasmAsmMember.g_body), reached only by f_body's
	                               * WASM_RELOC_AUX holes */
	struct _WjCold *cold;         /* wj_body_cool: the code and relocations of the three buffers, which then have only their lengths */
} WjBody;

static int
wj_body_nparams (struct _WjBody *b)
{
	return b ? (int) b->nparams : -1;
}

/* The heap a stored body holds (R531's census of retired bodies): code and relocations, the side tables. */
static int
wj_body_bytes (struct _WjBody *b)
{
	if (!b)
		return 0;
	gsize n = sizeof (WjBody) + b->f_body.cap + b->e_body.cap + b->g_body.cap + sizeof (WasmFuncType) * (gsize) b->nextra + sizeof (WjEdge) * (gsize) b->nedges;
	if (b->f_body.relocs)
		n += sizeof (WasmReloc) * (gsize) b->f_body.relocs->cap;
	if (b->g_body.relocs)
		n += sizeof (WasmReloc) * (gsize) b->g_body.relocs->cap;
	if (b->e_body.relocs)
		n += sizeof (WasmReloc) * (gsize) b->e_body.relocs->cap;
	return (int) MIN (n, (gsize) G_MAXINT32);
}

/* MONO_WASM_JIT_B4_SEED bit 2: `nb` replaces `ob` on one descriptor (a re-emission, an IKVM relink, a tier change). A
 * replacement's own counters start at 0, and one framed into a group never counts (WasmRelocFix.count_edge), so its
 * edges would weigh nothing: give the first edge of each callee the old body's summed weight for that callee (the
 * planner sums a pair's edges under B4_EXACT). Called before `nb` is published, on the compiling thread. */
static gint64 wj_b4_inherited_edges;
static inline void
wj_edge_inherit (WjBody *nb, const WjBody *ob)
{
	guint32 i, j;
	if (!nb || !ob || !nb->edges || !ob->edges || (guint64) nb->nedges * (nb->nedges + ob->nedges) > (1u << 22))
		return;
	for (i = 0; i < nb->nedges; ++i) {
		guint64 w = 0;
		for (j = 0; j < i && nb->edges [j].fslot != nb->edges [i].fslot; ++j)
			;
		if (j < i)
			continue;
		for (j = 0; j < ob->nedges; ++j)
			if (ob->edges [j].fslot == nb->edges [i].fslot)
				w += wj_edge_weight (&ob->edges [j]);
		if (w) {
			nb->edges [i].base = w > 0x7fffffffu ? 0x7fffffffu : (guint32) w;
			wj_b4_inherited_edges++;
		}
	}
}

#ifdef HOST_BROWSER
/* MONO_WASM_JIT_SITE_COUNT: the live registry beside the sites, so a reader can say why a counted call was not
 * module-local. `D`: one line per descriptor that owns its f-slot -- descriptor, f-slot, body_tier, its group (the
 * WjBatchDesc as an identity, and its member count), body bytes, B4 edge count, body/logical method identities, name.
 * `E`: one per recorded B4 edge -- caller descriptor, callee f-slot, its weight now, entry-estimated or not. Reads
 * what the planner's dry run reads, under the same bracket. Each line has fewer than 13 tab fields, so sitewhy.py,
 * which takes site lines by that count, skips them. */
static void
wj_site_dump_registry (int seq)
{
	int n, i, k, nd = 0, ne = 0;
	wj_reg_read_enter ();
	n = wj_reg_n;
	for (i = 0; i < n; ++i) {
		WjRegEntry *re = wj_reg_at (i);
		WjBody *rb;
		WjBatchDesc *bt;
		if (!re || re->e <= 0 || re->f <= 0 || wj_desc_for_fslot (re->f) != i + 1)
			continue;
		rb = wj_entry_body (re);
		bt = re->batch;
		printf ("WASM_JIT_SITE\tD\t%d\t%d\t%d\t%d\t%p\t%d\t%d\t%d\t%p/%p\t%s\n", seq, i + 1, re->f, (int) re->body_tier,
			(void *) bt, bt ? bt->n : 0, rb ? (int) rb->f_body.len : -1, rb ? (int) rb->nedges : -1,
			(void *) re->body_method, (void *) re->logical_method, (rb && rb->name) ? rb->name : "?");
		nd++;
		for (k = 0; rb && k < (int) rb->nedges; ++k) {
			WjEdge *ed = &rb->edges [k];
			printf ("WASM_JIT_SITE\tE\t%d\t%d\t%d\t%u\t%d\n", seq, i + 1, ed->fslot,
				wj_edge_weight (ed), ed->est ? 1 : 0);
			ne++;
		}
	}
	wj_reg_read_leave ();
	printf ("[wasm-jit sites] registry dump=%d descriptors=%d edges=%d\n", seq, nd, ne);
}
#endif

#ifdef HOST_BROWSER
/* A body is read again only when a group is framed with it (wj_member_from_body), so once it is published its code and
 * relocations go to the cold store (mini-wasm-cold.inc) as one block: each buffer's relocations, then each one's code.
 * Without room there it stays as it is. Before the store that publishes it: a reader never sees it change. */
static void
wj_body_cool (WjBody *b)
{
	WasmBuf *bufs [3];
	gsize total = 0, off = 0;
	guint8 *pack;
	int i;
	if (!b || b->cold)
		return;
	bufs [0] = &b->f_body; bufs [1] = &b->e_body; bufs [2] = &b->g_body;
	for (i = 0; i < 3; ++i)
		total += bufs [i]->len + (bufs [i]->relocs ? sizeof (WasmReloc) * (gsize) bufs [i]->relocs->n : 0);
	if (!total || !(b->cold = wj_cold_alloc ((guint32) total)))
		return;
	pack = (guint8 *) g_malloc (total);
	for (i = 0; i < 3; ++i) {
		WasmRelocs *rl = bufs [i]->relocs;
		if (rl && rl->n) {
			memcpy (pack + off, rl->r, sizeof (WasmReloc) * (gsize) rl->n);
			off += sizeof (WasmReloc) * (gsize) rl->n;
		}
	}
	for (i = 0; i < 3; ++i) {
		if (bufs [i]->len)
			memcpy (pack + off, bufs [i]->data, bufs [i]->len);
		off += bufs [i]->len;
	}
	wj_cold_write (b->cold, 0, pack, (guint32) total);
	g_free (pack);
	for (i = 0; i < 3; ++i) {
		g_free (bufs [i]->data);
		bufs [i]->data = NULL;
		bufs [i]->cap = 0;
		if (bufs [i]->relocs) {
			g_free (bufs [i]->relocs->r);
			bufs [i]->relocs->r = NULL;
			bufs [i]->relocs->cap = 0;
		}
	}
}
#endif

static void
wj_body_free (WjBody *b)
{
	if (!b)
		return;
#ifdef HOST_BROWSER
	if (b->cold)
		wj_cold_free (b->cold);
#endif
	wasm_buf_free (&b->f_body);
	wasm_buf_free (&b->e_body);
	wasm_buf_free (&b->g_body);
	g_free (b->extra_types);
	g_free (b->name);
	g_free (b->edges);
	g_free (b->sw_inl);
	g_free (b);
}

/* The one copy of T that is kept: a program's methods call through a few hundred distinct functypes, and every stored body
 * names several. The chains only grow, so a lookup takes no lock; two threads adding one type at once make two of it. */
typedef struct _WjFuncTypeNode {
	WasmFuncType t;
	struct _WjFuncTypeNode *next;
} WjFuncTypeNode;
static WjFuncTypeNode *volatile wj_functype_chains [256];

static const WasmFuncType *
wj_functype_intern (const WasmFuncType *t)
{
	guint32 h = t->nparams * 31 + (guint32) t->ret, i;
	WjFuncTypeNode *head, *n;
	for (i = 0; i < t->nparams; ++i)
		h = h * 31 + (guint32) t->params [i];
	h = (h ^ (h >> 8) ^ (h >> 16)) & 255;
	head = (WjFuncTypeNode *) mono_atomic_load_ptr ((volatile gpointer *) &wj_functype_chains [h]);
	for (n = head; n; n = n->next)
		if (functype_eq (&n->t, t))
			return &n->t;
	n = g_new0 (WjFuncTypeNode, 1);
	n->t.nparams = t->nparams;
	n->t.ret = t->ret;
	memcpy (n->t.params, t->params, sizeof (WasmValtype) * t->nparams);
	for (;;) {
		WjFuncTypeNode *seen;
		n->next = head;
		seen = (WjFuncTypeNode *) mono_atomic_cas_ptr ((volatile gpointer *) &wj_functype_chains [h], n, head);
		if (seen == head)
			return &n->t;
		head = seen;
	}
}

/* Take ownership of the two body buffers (the caller's are left zeroed) and copy the small side tables. */
static WjBody *
wj_body_take (MonoMethod *method, const char *name, WasmBuf *f, WasmBuf *e,
              const WasmValtype *params, guint32 nparams, WasmValtype ret,
              const WasmLocalGroup *groups, const WasmFuncType *extras, guint32 nextra,
              gboolean uses_calls, gboolean uses_eh_tag, int eh_tpool)
{
	WjBody *b = g_new0 (WjBody, 1);
	g_assert (nparams <= WASM_FUNCTYPE_MAX_PARAMS);
	b->method = method;
	/* Copied, not borrowed: the caller's string is a compile-scoped local. */
	b->name = name ? g_strdup (name) : NULL;
	memcpy (b->param_types, params, sizeof (WasmValtype) * nparams);
	b->nparams = nparams;
	b->ret_type = ret;
	memcpy (b->groups, groups, sizeof (WasmLocalGroup) * 4);
	b->f_body = *f; memset (f, 0, sizeof (*f));
	b->e_body = *e; memset (e, 0, sizeof (*e));
	/* kept until re-framed or retired: without its doubling slack (R531) */
	wasm_buf_shrink (&b->f_body);
	wasm_buf_shrink (&b->e_body);
	if (nextra) {
		guint32 k;
		b->extra_types = g_new (const WasmFuncType *, nextra);
		for (k = 0; k < nextra; ++k)
			b->extra_types [k] = wj_functype_intern (&extras [k]);
	}
	b->nextra = nextra;
	b->uses_calls = uses_calls ? 1 : 0;
	b->uses_eh_tag = uses_eh_tag ? 1 : 0;
	b->eh_tpool = eh_tpool;
	if (wj_edge_on && wj_edge_buf && wj_edge_buf->len) {
		extern volatile gint32 mono_wasm_jit_b4_bodies;
		b->nedges = wj_edge_buf->len;
		b->edges = (WjEdge *) g_memdup (wj_edge_buf->data, (guint) (sizeof (WjEdge) * wj_edge_buf->len));
		mono_atomic_inc_i32 (&mono_wasm_jit_b4_bodies);
	}
	return b;
}

typedef struct {
	MonoMethod           *method;         /* for co-location matching (identity only -- never dereferenced here) */
	/* The member's full name, resolved by whoever COMPILED it and owned by its WjBody. wj_assemble must
	 * not derive this from `method`: see WjBody.name for why that faults. NULL is tolerated and yields
	 * the "wasmjit" placeholder. */
	const char           *name;
	int                   f_slot;         /* this member's own f-slot: the target of the cycle test */
	WasmBuf              *f_body;         /* code with holes; not modified */
	WasmBuf              *e_body;
	/* The member's type block is (its own signature, its thunk's signature, its callee types). The first
	 * two are given as their parts rather than as WasmFuncTypes because that is how the emitter already
	 * has them; wj_assemble materialises the contiguous block. */
	const WasmValtype    *param_types;
	guint32               nparams;
	WasmValtype           ret_type;
	const WasmFuncType   *extra_types;    /* the emitter's own array, or ... */
	const WasmFuncType  **extra_typep;    /* ... a stored body's (WjBody.extra_types) */
	guint32               nextra;
	const WasmLocalGroup *groups;
	guint32               nlocal_groups;
	guint8                uses_calls;
	guint8                uses_eh_tag;
	int                   eh_tpool;       /* pool index of the tag's (i32)->void type, or -1 */
	gpointer              body_imethod;   /* R516: WjBody.body_imethod, for the stack walk's module record */
	const WjSwInl        *sw_inl;         /* R516: WjBody.sw_inl / sw_ninl */
	int                   sw_ninl;
	guint32               nglobals;       /* WjBody.nglobals */
	WasmBuf              *g_body;         /* WjBody.g_body when it holds a twin, else NULL */
	/* a body from the cold store, for as long as this member is framed (wj_member_done): the memory its three buffers
	 * lie in, and what f_body, e_body and g_body point to then */
	guint8               *warm;
	WasmBuf               warm_buf [3];
	WasmRelocs            warm_rl [3];
} WjAsmMember;

typedef struct {
	/* MONO_WASM_JIT_DIRECT_IMPORT: a JITted callee may become an import. Soundness is decided PER EDGE by
	 * wj_asm_method_importable, not by this flag -- see wj_asm_reaches for the cycle argument. */
	guint8 local_calls;      /* resolve a co-located callee to `call <funcidx>` */
	guint8 names;            /* MONO_WASM_JIT_NAMES: append the name section */
	int    max_fimports;         /* WJ_HELPER_IMPORT_CAP */
	guint32 guard_addr;          /* plan2x S1: non-zero = guard every member-to-member call on this word */
	guint32 guard_count_addr;    /* ... and count the taken arm here */
	int    nexport;              /* B4 leaf copies (R452): members from this index on are private copies; 0 = all exported */
	int    image;                /* plan abstract-hatching-stearns G: this module is the image (table 1, IMG_* relocations live) */
} WjAsmPolicy;

/* Per-member census of what the forms came out as; feeds the WJC_ counters and the tier dumps. */
typedef struct { int nlocal, nimport, nindirect, nimport_method; } WjAsmStats;

/* The f-slots one member still reaches by CALL_INDIRECT or by IMPORT after framing -- i.e. its real
 * dependency set for THIS module, as opposed to the emit-time set on the registry entry.
 *
 * This exists because mono_wasm_jit_rebatch has no capture phase. mono_wasm_jit_batch_bind republishes
 * re->imports unconditionally but copies re->deps only inside `if (bm)`, and `bm` is NULL on every rebatch,
 * so a co-located member kept demanding admission of exactly the callees co-location had just turned into
 * module-local `call <funcidx>` -- calls that need no admission at all, because they are bytes in the same
 * module. MEASURED consequence, one in-world run 2026-08-29: BATCH_ADMIT_FAIL 1966, ADMIT_DEFER_GIVEUP 1540
 * against 3 deferrals in the control, and ~1540 methods permanently denied the JIT tier.
 *
 * A LOCAL call contributes nothing here. That is the whole point, and it is a strict reduction of the
 * admission closure with no soundness cost.
 *
 * The signature hash is carried because wj_admit_dependencies checks `dep->f_sig_id != re->dep_sig[i]`, and
 * the MonoMethod because WjRegEntry.dep_method feeds the diagnostics. */
typedef struct { int *slot; guint32 *sig; MonoMethod **method; int n, cap; } WjAsmDeps;

static void
wj_asm_deps_add (WjAsmDeps *dp, int fslot, guint32 sig, MonoMethod *m)
{
	int i;
	if (!dp || fslot <= 0)
		return;
	for (i = 0; i < dp->n; ++i)
		if (dp->slot [i] == fslot)
			return;   /* deduped on slot, like wj_result_add_direct_dep */
	if (dp->n == dp->cap) {
		dp->cap = dp->cap ? dp->cap * 2 : 8;
		dp->slot = (int *) g_realloc (dp->slot, sizeof (int) * (gsize) dp->cap);
		dp->sig = (guint32 *) g_realloc (dp->sig, sizeof (guint32) * (gsize) dp->cap);
		dp->method = (MonoMethod **) g_realloc (dp->method, sizeof (MonoMethod *) * (gsize) dp->cap);
	}
	dp->slot [dp->n] = fslot;
	dp->sig [dp->n] = sig;
	dp->method [dp->n] = m;
	dp->n++;
}

static void
wj_asm_deps_free (WjAsmDeps *dp)
{
	if (!dp)
		return;
	g_free (dp->slot); g_free (dp->sig); g_free (dp->method);
	memset (dp, 0, sizeof (*dp));
}

/* Intern one function import. Slot i IS function index i -- function imports are the only kind-0x00
 * imports -- which is what lets a body name a slot long before the final count is known.
 *
 * The dedup key is (table index, MODULE type index), not (table index, functype): two members calling the
 * same helper with the same signature still get two imports, because each member's type block holds its
 * own copy of that functype and a wasm import names one specific type index. Duplicative but correct, and
 * removing it means deduping the type section, which is a separate change with its own byte-identity cost. */
static int
wj_asm_intern_import (WasmFuncImport *himp, int *nhimp, int cap, guint32 table_index, guint32 ti,
                      gboolean is_method)
{
	int i;
	for (i = 0; i < *nhimp; ++i)
		if (himp [i].table_index == table_index && himp [i].type_idx == ti)
			return i;
	if (*nhimp >= cap || *nhimp >= WJ_MAX_HELPER_IMPORTS)
		return -1;      /* cap reached: the site stays a call_indirect, exactly as before */
	himp [*nhimp].table_index = table_index;
	himp [*nhimp].type_idx = ti;
	/* Not part of the dedup key: a table index is either a JIT f-slot or a C function pointer, never
	 * both, so it is a function OF the key rather than a component of it. */
	himp [*nhimp].method = is_method ? 1 : 0;
	return (*nhimp)++;
}

/* --- a BEST-EFFORT filter on import edges, not the guarantee ---------------------------------------
 *
 * READ THIS FIRST: what makes imports safe is the admission-time check in wj_admit_dependencies, not this.
 * The first version of this work put the whole guarantee here and it does not work, because the question
 * "will the callee be instantiated before me" cannot be answered when the module is EMITTED. The answer has
 * to hold at ADMISSION, which happens later and separately on every worker, and by then the graph has
 * grown: a re-emit registers a new descriptor into the same f-slot with a new dependency list, so the
 * callee behind an imported slot can gain an edge back to its importer after the import was already baked
 * in. Measured: with only this check in place, direct_import still produced LinkErrors with the Round 139
 * fingerprint intact -- one callee failing for four separate importers.
 *
 * It is kept because it is cheap and it is RIGHT about the cycles that are already visible, which is most
 * of them (SCC members are co-registered, so they see each other), and every edge it refuses is a method
 * that does not have to be deferred and retried at run time. It is a filter. Do not add to it in the
 * belief that enough of it would make admission's check unnecessary.
 *
 * An import binds wasmTable.get(fslot) at INSTANTIATION, so the callee's module has to be instantiated on
 * this worker before the caller's is. mono_wasm_jit_admit guarantees that by admitting a descriptor's
 * direct-dependency closure first -- but it is a DFS, and on a CYCLE it must stop somewhere: whichever
 * member it reaches while an ancestor is still `visiting` returns without instantiating, so the ancestor
 * instantiates FIRST. If that ancestor imported it, the import resolves against a slot still holding the
 * guarded interp-entry trampoline, a real function of a different type -- which is exactly why Round 139
 * saw "imported function does not match the expected type" rather than "is not a function", 14 LinkErrors
 * over 9 slots and a crash before titleReady in 2/2 arms.
 *
 * The rule that fixes it, per EDGE rather than per module:
 *
 *     A -> B may be an import IFF B cannot reach A.
 *
 * Why that is sufficient, against the admission DFS as written: when the DFS is about to instantiate u it
 * has already called mono_wasm_jit_admit on every dep of u. For an IMPORT dep v that call either returned
 * with v instantiated, or returned early on `wj_desc_state [v] == 1` -- v is an ancestor still on the DFS
 * stack, which means a path v -> ... -> u exists, which means v reaches u, which the rule forbids. So the
 * early return cannot happen on an import edge and v is always installed before u needs it. An edge inside
 * a cycle simply stays a call_indirect, which is immune because the table is patched after publication
 * instead of bound at instantiation.
 *
 * Note that the DFS can be ENTERED at either end of a cycle, so "which one loses the race" is not fixed --
 * which is why the test has to be on mutual reachability and not on anything about ordering.
 *
 * Note what this does NOT need: co-location. R139 concluded the fix was "emit an entire cycle into a single
 * module", which is true but needs the whole batching machinery; refusing the cycle edges is sound on its
 * own and costs only those edges.
 *
 * The graph walked here is the same one admission walks -- WjRegEntry.deps, f-slots -- so the two agree by
 * construction. A dep whose callee is not registered cannot be imported anyway (the ABI check below
 * rejects it), so an unresolvable f-slot ends the walk rather than widening it.
 *
 * The TARGET is identified by f-slot rather than by descriptor, because at the moment a lone method is
 * framed it HAS an f-slot (reserved before emission, which is what lets its callees bake it) but is not
 * registered yet and so has no descriptor at all. Matching on the slot is also what the admission walk
 * itself matches on.
 */
#define WJ_REACH_MAX 512   /* descriptors visited before giving up; giving up means REACHABLE, i.e. no import */

#ifdef HOST_BROWSER

static __thread guint32 *wj_reach_stamp;   /* per registry index; == wj_reach_gen means "seen this walk" */
static __thread int     *wj_reach_stack;
static __thread int      wj_reach_cap;
static __thread guint32  wj_reach_gen;

/* Can `from_desc` reach the method occupying `target_fslot`? Conservative: TRUE on any doubt. */
static gboolean
wj_asm_reaches (int from_desc, int target_fslot)
{
	int sp = 0, visited = 0, n = wj_reg_n;

	if (from_desc <= 0)
		return TRUE;      /* the callee is not registered; nothing to walk, so assume the worst */
	if (target_fslot <= 0) {
		/* The caller has no f-slot yet: it is a first emit whose pair is allocated after framing. A slot
		 * that does not exist cannot appear in any registry entry's dependency list, so nothing can reach
		 * it and it cannot be in a cycle. (A method that DOES already own or have reserved a slot -- a
		 * re-emit, a self-recursion reservation, an SCC batch reservation, or a pair parked by an aborted
		 * batch -- passes that slot in, precisely because those can have in-edges.) */
		return FALSE;
	}
	if (n > wj_reach_cap) {
		int ncap = wj_reach_cap ? wj_reach_cap : 1024;
		while (ncap < n) ncap *= 2;
		wj_reach_stamp = (guint32 *) g_realloc (wj_reach_stamp, sizeof (guint32) * (gsize) ncap);
		memset (wj_reach_stamp + wj_reach_cap, 0, sizeof (guint32) * (gsize) (ncap - wj_reach_cap));
		wj_reach_stack = (int *) g_realloc (wj_reach_stack, sizeof (int) * (gsize) ncap);
		wj_reach_cap = ncap;
		wj_thread_state_note ();   /* R484 */
	}
	/* Stamped rather than cleared: clearing a 24k-entry array per call site would cost more than the walk. */
	if (++wj_reach_gen == 0) {
		memset (wj_reach_stamp, 0, sizeof (guint32) * (gsize) wj_reach_cap);
		wj_reach_gen = 1;
	}
	wj_reach_stack [sp++] = from_desc;
	wj_reach_stamp [from_desc - 1] = wj_reach_gen;
	while (sp > 0) {
		WjRegEntry *re = wj_reg_at (wj_reach_stack [--sp] - 1);
		int i;
		if (!re)
			continue;
		if (++visited > WJ_REACH_MAX)
			return TRUE;   /* too big to settle: assume the worst and leave the edge indirect */
		WjDepSet *ds = re->depset;
		for (i = 0; ds && i < ds->n; ++i) {
			int d;
			if (ds->slot [i] == target_fslot)
				return TRUE;
			d = wj_desc_for_fslot (ds->slot [i]);
			if (d <= 0 || d > wj_reg_n)
				continue;
			/* wj_reg_n is live and the stamp array was sized from its value at entry: a descriptor registered by
			 * another thread during this walk can lie past the end. Unknown means reachable (R489). */
			if (G_UNLIKELY (d > wj_reach_cap)) {
				mono_wasm_jit_counters [WJC_REACH_OOB]++;
				return TRUE;
			}
			if (wj_reach_stamp [d - 1] == wj_reach_gen)
				continue;
			wj_reach_stamp [d - 1] = wj_reach_gen;
			if (sp < wj_reach_cap)
				wj_reach_stack [sp++] = d;
			else
				return TRUE;
		}
	}
	return FALSE;
}
#else
/* The offline cross-compiler has no registry to walk and imports nothing anyway. */
static gboolean
wj_asm_reaches (int from_desc, int target_fslot)
{
	(void) from_desc; (void) target_fslot;
	return TRUE;
}
#endif

/* Which member, if any, holds `callee`? -1 when it is not co-located. Linear because a module holds tens
 * of members, not thousands, and this runs once per call site at framing time. */
/* R206: may this candidate be dispatched through the call site's functype?
 *
 * Both guarded arms and the IC tail share ONE functype index and ONE argument-marshalling sequence, so a
 * candidate whose lowered signature differs is not substitutable: call_indirect's canonical-type check
 * turns that into a trap at whatever frame reaches it first, not a missed optimisation. Mirrors the test
 * the first arm already applies to its own predicted target. */
static gboolean
wj_arm_abi_ok (MonoMethod *target, const WasmFuncType *want)
{
	MonoMethodSignature *sig;
	WasmCallInfo ci;

	if (!target || !want)
		return FALSE;
	/* A valuetype override takes an UNBOXED `this`; the arm passes the site's boxed receiver (R376). */
	if (m_class_is_valuetype (target->klass)) {
		wj_count (WJC_DEVIRT_VALUETYPE);
		return FALSE;
	}
	sig = mono_method_signature_internal (target);
	if (!sig)
		return FALSE;
	mono_wasm_get_call_info (sig, &ci);
	if (!ci.valid) {
		wj_count (WJC_ARM_ABI_INVALID);
		return FALSE;
	}
	if (ci.vret_byaddr) {
		wj_count (WJC_ARM_ABI_BYADDR);
		return FALSE;
	}
	/* `want` is a JIT `f` type, so the candidate's fresh one must be too (MONO_WASM_JIT_SP_ARG) */
	if (!wj_ftype_add_sp (&ci.ftype) || !functype_eq (&ci.ftype, want)) {
		wj_count (WJC_ARM_ABI_SHAPE);
		return FALSE;
	}
	return TRUE;
}

/* A1 (plan abstract-hatching-stearns): pass 1 asks for the member of every CALL relocation, and a scan was O(relocs x n)
 * for an image of thousands of members. wj_assemble indexes a large member list for the duration of pass 1 only:
 * open addressing over the MonoMethod pointer (never dereferenced), member index + 1, the first index for a method
 * winning as the scan's did. */
static __thread const WjAsmMember *wj_asm_mi_mem;   /* the list indexed, or NULL: valid only inside pass 1 */
static __thread int  wj_asm_mi_n, wj_asm_mi_cap, wj_asm_mi_mask;
static __thread int *wj_asm_mi;

static inline guint32
wj_asm_mi_hash (MonoMethod *m)
{
	return (guint32) ((gsize) m >> 3) * 2654435761u;
}

static void
wj_asm_mi_build (const WjAsmMember *mem, int n)
{
	int i, cap = 128;
	wj_asm_mi_mem = NULL;
	if (n < 64)
		return;
	while (cap < 2 * n)
		cap *= 2;
	if (cap > wj_asm_mi_cap) {
		wj_asm_mi = (int *) g_realloc (wj_asm_mi, sizeof (int) * (gsize) cap);
		wj_asm_mi_cap = cap;
		wj_thread_state_note ();
	}
	memset (wj_asm_mi, 0, sizeof (int) * (gsize) cap);
	wj_asm_mi_mask = cap - 1;
	for (i = 0; i < n; ++i) {
		guint32 h;
		if (!mem [i].method)
			continue;
		for (h = wj_asm_mi_hash (mem [i].method) & (guint32) wj_asm_mi_mask; wj_asm_mi [h];
		     h = (h + 1) & (guint32) wj_asm_mi_mask)
			if (mem [wj_asm_mi [h] - 1].method == mem [i].method)
				break;
		if (!wj_asm_mi [h])
			wj_asm_mi [h] = i + 1;
	}
	wj_asm_mi_mem = mem;
	wj_asm_mi_n = n;
}

static int
wj_asm_member_of (const WjAsmMember *m, int n, MonoMethod *callee)
{
	int i;
	if (!callee)
		return -1;
	if (m == wj_asm_mi_mem && n == wj_asm_mi_n) {
		guint32 h;
		for (h = wj_asm_mi_hash (callee) & (guint32) wj_asm_mi_mask; wj_asm_mi [h]; h = (h + 1) & (guint32) wj_asm_mi_mask)
			if (m [wj_asm_mi [h] - 1].method == callee)
				return wj_asm_mi [h] - 1;
		return -1;
	}
	for (i = 0; i < n; ++i)
		if (m [i].method == callee)
			return i;
	return -1;
}

/* Fill one WjAsmMember from a stored relocatable body. The re-framing path and the shadow path build
 * members from exactly the same fields, and they drifted apart once already. */
static void
wj_member_from_body (WjAsmMember *m, WjBody *b, int f_slot)
{
	memset (m, 0, sizeof (*m));
	m->method        = b->method;
	m->name          = b->name;   /* borrowed; resolved at that body's emit time (see WjBody.name) */
	m->f_slot        = f_slot;
	m->f_body        = &b->f_body;
	m->e_body        = &b->e_body;
	m->param_types   = b->param_types;
	m->nparams       = b->nparams;
	m->ret_type      = b->ret_type;
	m->extra_typep   = b->extra_types;
	m->nextra        = b->nextra;
	m->groups        = b->groups;
	m->nlocal_groups = 4;
	m->uses_calls    = b->uses_calls;
	m->uses_eh_tag   = b->uses_eh_tag;
	m->eh_tpool      = b->eh_tpool;
	m->body_imethod  = b->body_imethod;
	m->sw_inl        = b->sw_inl;
	m->sw_ninl       = b->sw_ninl;
	m->nglobals      = b->nglobals;
	m->g_body        = b->g_body.len ? &b->g_body : NULL;
#ifdef HOST_BROWSER
	if (b->cold) {
		const WasmBuf *bufs [3] = { &b->f_body, &b->e_body, &b->g_body };
		gsize off = 0;
		int i;
		m->warm = (guint8 *) g_malloc (b->cold->len);
		wj_cold_read (b->cold, 0, m->warm, b->cold->len);
		for (i = 0; i < 3; ++i) {
			m->warm_buf [i] = *bufs [i];
			if (bufs [i]->relocs) {
				m->warm_rl [i] = *bufs [i]->relocs;
				m->warm_buf [i].relocs = &m->warm_rl [i];
				if (m->warm_rl [i].n)
					m->warm_rl [i].r = (WasmReloc *) (m->warm + off);
				off += sizeof (WasmReloc) * (gsize) m->warm_rl [i].n;
			}
		}
		for (i = 0; i < 3; ++i) {
			if (bufs [i]->len)
				m->warm_buf [i].data = m->warm + off;
			off += bufs [i]->len;
		}
		m->f_body = &m->warm_buf [0];
		m->e_body = &m->warm_buf [1];
		if (m->g_body)
			m->g_body = &m->warm_buf [2];
	}
#endif
}

/* Done with a member wj_member_from_body filled. */
static void
wj_member_done (WjAsmMember *m)
{
	g_free (m->warm);
	m->warm = NULL;
}

/* wj_shadow_candidate, WjShadowCand and wj_collect_shadows lived here -- the eligibility test, the
 * sites/bytes ranking pass (R201: a shadow costs its body once per module and repays once per SITE, so
 * ranking beat encounter order at 63.7% vs 62.2% arm-local with 2.8% FEWER bodies) and the per-module
 * byte budget. Deleted with the feature; see the note at the knobs for the +30.5% wire bytes / +62.1%
 * functions it cost and for the fact that its benefit was never once timed in ~35 rounds.
 *
 * wj_verify_module_exports went with them. It scanned the assembled module's export section to prove a
 * shadowed module really carried the exports the instantiate path asks for, and re-framed plain if it
 * did not -- a floor added after R167 shipped shadows without one and a single malformed module retried
 * instantiation 959,405 times (Table.set of an undefined export), hanging the run at 0.02 fps. Shadows
 * were the only producer of `nexport < nmembers`, so nothing reaches that layout now. If per-class
 * grouping reintroduces unexported members, bring this check back WITH them: "an optimisation whose
 * failure is catastrophic rather than merely absent needs a floor under it" is the durable part. */

/* Resolve one body's holes. Called twice per member (method body, then entry thunk) in exactly the order
 * the emitter produced them, because import slots are assigned on first use and that order is what makes a
 * single-member module byte-identical to what the pre-relocation emitter emitted. */
/* Of the three FIXED-INDEX reloc kinds, which may become a declared import rather than a constant-index
 * `call_indirect`? This is the ONLY behavioural difference between them; everything else about the three
 * is population labelling (a C runtime helper, an AOT body, or the never-converted remainder -- the
 * runtime JIT-icall and the residual throw continuation). Stated once, here, so the resolve switch does
 * not carry three near-identical arms that invite exactly the silent merge R121 got caught doing. */
static gboolean
wj_reloc_fixed_importable (WasmRelocKind k)
{
	return k == WASM_RELOC_HELPER || k == WASM_RELOC_AOT;
}

/* R451: a co-member is matched to a call site by MonoMethod (wj_asm_member_of), but the site baked an f-slot and a
 * functype of its own. One run of B4_DOWN framed a group in which a member's call to a co-member passed two more
 * arguments than that member's function takes -- `call <funcidx>` then left them on the stack and V8 rejected the
 * module (CompileError, contained: WASM_JIT_REBATCH_FAIL, never published). A call becomes module-local only when the
 * member's function type IS the site's functype; otherwise it stays `call_indirect` through the slot the site baked,
 * exactly as the standalone body ran. Counted: a type mismatch (now kept indirect), and a match through a different
 * slot than the member's own (types equal, so still local -- the diagnostic for how a site reaches a co-member). */
static volatile gint64 wj_asm_member_type_mismatch, wj_asm_member_other_slot;

static gboolean
wj_asm_member_type_eq (const WjAsmMember *m, const WasmFuncType *t)
{
	guint32 i;
	if (m->nparams != t->nparams || m->ret_type != t->ret)
		return FALSE;
	for (i = 0; i < t->nparams; ++i)
		if (m->param_types [i] != t->params [i])
			return FALSE;
	return TRUE;
}

static void
wj_asm_resolve_body (const WasmBuf *b, WasmRelocFix *fix, guint32 ti_base, int self_index,
                     const WjAsmMember *mem, int n, const WasmFuncType *self_types,
                     const WjAsmPolicy *pol, WasmFuncImport *himp, int *nhimp, WjAsmStats *st,
                     WjAsmDeps *dp)
{
	const WasmRelocs *rl = b->relocs;
	guint32 k;

	for (k = 0; rl && k < rl->n; ++k) {
		const WasmReloc *r = &rl->r [k];
		guint32 ti = ti_base + r->tpool;
		int slot = -1, member;

		fix [k].form = WASM_FORM_INDIRECT;
		fix [k].idx = 0;
		fix [k].guard = fix [k].guard_count = 0;
		fix [k].in_group = n > 1;   /* MONO_WASM_JIT_SITE_COUNT: an indirect call from a group module counts apart */
		{ extern int mono_wasm_jit_b4_final;   /* MONO_WASM_JIT_B4_EXACT: edge counters only while the method is framed alone, */
		  fix [k].count_edge = n == 1 && !mono_wasm_jit_b4_final; }   /* and not once B4_ONCE's plan is consumed */
		switch ((WasmRelocKind) r->kind) {
		case WASM_RELOC_TYPE_U:
		case WASM_RELOC_TYPE_S:
		case WASM_RELOC_INDIRECT:
			continue;   /* a type index only; there is no form to choose */
		case WASM_RELOC_IMG_GATE:
		case WASM_RELOC_IMG_INDIRECT:
			/* G: the gate's constant and the table index; INDIRECT form, so pass 2 leaves idx alone */
			fix [k].idx = pol->image ? 1 : 0;
			continue;
		case WASM_RELOC_GLOBAL: {
			/* a module-defined global: numbered after the imported s.* ones, members' blocks in member order. The
			 * form stays INDIRECT so pass 2's function-index rebase leaves `idx` alone. */
			guint32 gb = WASM_IMPORTED_GLOBALS;
			int j;
			for (j = 0; j < self_index; ++j)
				gb += mem [j].nglobals;
			g_assert (self_index >= 0 && r->table_index < mem [self_index].nglobals);
			fix [k].idx = gb + r->table_index;
			continue;
		}
		case WASM_RELOC_AUX: {
			/* MONO_WASM_JIT_CHA_DEP: the body's own twin, framed with it: after all 2n methods and thunks, in member
			 * order among the members that have one. A member index space like LOCAL's, so pass 2 adds the imports. */
			int j, rank = 0;
			g_assert (self_index >= 0 && mem [self_index].g_body);
			for (j = 0; j < self_index; ++j)
				rank += mem [j].g_body ? 1 : 0;
			fix [k].form = WASM_FORM_LOCAL;
			fix [k].idx = (guint32) (2 * n + rank);
			continue;
		}
		case WASM_RELOC_SELF:
			/* The entry thunk calling its own method. They are framed together by construction, so this
			 * is always module-local. The member index is turned into a function index below.
			 *
			 * NOT counted in the census: there is exactly one per member no matter what, so counting it
			 * would add a constant ~24k to the LOCAL column and drown the thing the census exists to
			 * show, which is what the CALL SITES IN METHOD BODIES resolved to. */
			fix [k].form = WASM_FORM_LOCAL;
			fix [k].idx = (guint32) self_index;
			continue;
		case WASM_RELOC_HELPER:
		case WASM_RELOC_AOT:
		case WASM_RELOC_HELPER_CI:
			/* ONE FIXED FUNCTION-TABLE INDEX. All three encode identically; they differ in exactly one
			 * bit -- whether the site may become a declared import -- which wj_reloc_fixed_importable
			 * answers, plus which population they belong to for the census.
			 *
			 * MONO_WASM_JIT_HELPER_IMPORTS and MONO_WASM_JIT_AOT_IMPORTS gated the importable two and
			 * both shipped 1. The losing arm kept those calls as `i32.const <table index>;
			 * call_indirect`, which pays a table bounds check, a canonical-type check and index
			 * arithmetic a declared import does not -- V8 does NOT fold a constant call_indirect index
			 * into a direct call. Both forms still end in an indirect branch (R158), so this is worth a
			 * few instructions per call, not a call-form change. Settled.
			 *
			 * DO NOT COLLAPSE THE KINDS THEMSELVES. R121 folded HELPER_CI in with HELPER and silently
			 * converted it; the tier-shape gate caught 14,583 of 22,547 common methods changing
			 * structure in a refactor that was supposed to change none. The kinds are the population
			 * labels and the predicate is the behaviour -- keeping them separate is what makes this
			 * arm's unification provably inert. */
#ifdef HOST_BROWSER
			/* A FIXED INDEX THAT IS A JIT SLOT (R291). These kinds are supposed to name C helpers and AOT
			 * bodies, which need no admission -- so nothing declares them, and if the index is in fact a
			 * JITted method's f-slot, admission can never install it and the first worker that reaches the
			 * site without it calls the prefilled placeholder. That is R285's trap exactly (`i32.const
			 * 467053; call_indirect`, owned by a batched descriptor and declared by nobody, and R287
			 * measured the emit-time recorder complete). Declare it here, whatever produced it, and keep
			 * it indirect: an import would bind the slot's CURRENT function by value at instantiation and
			 * go stale the moment the descriptor is republished. The census names the population. */
			{
				int jkind = -1, jdesc = wj_fixed_index_jit_desc ((int) r->table_index, &jkind);
				if (G_UNLIKELY (jdesc > 0)) {
					WjRegEntry *jre = wj_reg_at (jdesc - 1);
					if (jkind == 0) {
						wj_asm_deps_add (dp, (int) r->table_index, wj_functype_hash (&self_types [r->tpool]),
						                 jre ? jre->logical_method : NULL);
						mono_wasm_jit_counters [WJC_FIXED_JIT_DEP]++;
					} else {
						mono_wasm_jit_counters [WJC_FIXED_JIT_ESLOT]++;   /* not expressible as a dep: counted */
					}
					if (mono_wasm_jit_verbose)
						printf ("WASM_JIT_FIXED_JIT_SLOT kind=%d reloc=%d index=%d desc=%d\n",
							jkind, (int) r->kind, (int) r->table_index, jdesc);
					st->nindirect++;
					continue;
				}
			}
#endif
			if (wj_reloc_fixed_importable ((WasmRelocKind) r->kind))
				slot = wj_asm_intern_import (himp, nhimp, pol->max_fimports, r->table_index, ti, FALSE);
			break;
		case WASM_RELOC_CALL:
			/* A JITted callee is either CO-LOCATED -- a module-local `call <funcidx>`, one x86
			 * instruction, no indirect branch, and the only form V8 will inline through -- or it is
			 * `call_indirect`. There is no third form any more.
			 *
			 * METHOD IMPORTS ARE GONE, and the measurements say they cost nothing to lose. R157: the
			 * conversion reached 100% of devirt predicted arms (6,892/6,909). R158: it does not matter,
			 * because V8 lowers `call <import>` through BuildImportedFunctionTargetAndImplicitArg into
			 * BuildWasmCall(..., kWasmIndirectFunction) -- the same path call_indirect takes -- so it
			 * still ends in an indirect `call *`; what it saves is a bounds check and a canonical-type
			 * check, perfectly predicted scalar work. R159, clean interleaved A/B: +0.7% fps at +-8.7%.
			 *
			 * What they cost was the whole admission-ordering problem. An import binds at INSTANTIATION
			 * and so must be ordered; call_indirect reads the table when it runs and need not be. The
			 * strict import list was the only source of the deferral path, and the deferral path was the
			 * only way a method could be permanently denied the JIT tier (R160-R162). */
			member = pol->local_calls ? wj_asm_member_of (mem, n, (MonoMethod *) r->sym) : -1;
			if (member >= 0 && !wj_asm_member_type_eq (&mem [member], &self_types [r->tpool])) {
				if (wj_asm_member_type_mismatch++ < 10)
					printf ("WASM_JIT_MEMBER_TYPE_MISMATCH caller=%s callee=%s site_slot=%d member_slot=%d site_params=%u member_params=%u\n",
						(self_index >= 0 && mem [self_index].name) ? mem [self_index].name : "?",
						mem [member].name ? mem [member].name : "?", (int) r->table_index, mem [member].f_slot,
						self_types [r->tpool].nparams, mem [member].nparams);
				member = -1;   /* the site's own slot and functype, i.e. call_indirect */
			} else if (member >= 0 && mem [member].f_slot != (int) r->table_index) {
				wj_asm_member_other_slot++;
			}
			/* Self-recursion keeps the form it has always had unless co-location explicitly asked for
			 * module-local calls. */
			if (member == self_index && !pol->local_calls)
				member = -1;
			if (member >= 0) {
				fix [k].form = WASM_FORM_LOCAL;
				fix [k].idx = (guint32) member;
				if (pol->guard_addr) {
					/* plan2x S1: still a module-local call, unless this group generation is superseded. The
					 * f-slot fallback needs no dependency entry: the member IS installed wherever this module is. */
					fix [k].form = WASM_FORM_LOCAL_GUARDED;
					fix [k].guard = pol->guard_addr;
					fix [k].guard_count = pol->guard_count_addr;
					mono_wasm_jit_counters [WJC_S1_GUARDED]++;
				}
				st->nlocal++;
				/* ...EXCEPT where the guarded fallback calls a slot this module does not install: a call into a private
				 * copy (B4 leaf copies, R452), and a site that baked ANOTHER slot than the member's own -- a tier-1 caller
				 * compiled before its callee had an f-slot bakes a lazy pool slot (mini-wasm-lazy.inc), and a T1_UNIT
				 * unit then frames both. The fallback is `i32.const <the site's slot>; call_indirect`, so that slot is
				 * admitted like any other dependency, or it lands on the placeholder: T1_UNIT=16 with local calls trapped
				 * `function signature mismatch` at mctick boot in UnixFileDispatcherImpl.pread -> pread0, 4 of 4
				 * (2026-12-07, runs/2026-12-07-t1). */
				if ((pol->nexport > 0 && member >= pol->nexport) || mem [member].f_slot != (int) r->table_index)
					wj_asm_deps_add (dp, (int) r->table_index, wj_functype_hash (&self_types [r->tpool]),
					                 (MonoMethod *) r->sym);
				continue;   /* module-local: no dependency, nothing to admit */
			}
			wj_asm_deps_add (dp, (int) r->table_index, wj_functype_hash (&self_types [r->tpool]),
			                 (MonoMethod *) r->sym);
			st->nindirect++;
			continue;
		}
		if (slot >= 0) {
			fix [k].form = WASM_FORM_IMPORT;
			fix [k].idx = (guint32) slot;
			st->nimport++;
		} else {
			st->nindirect++;
		}
	}
}

/*
 * The knob set, read once per assembly.
 *
 * `local_calls` says a co-located callee may become `call <funcidx>`; it is off for a lone method so that
 * a self-recursive call keeps the shape it has always had, and on for a real batch, which is where
 * co-location is the entire point. Whether a JITted callee may be IMPORTED is not a policy question at all
 * -- it is decided per edge by wj_asm_method_importable, because soundness depends on that specific
 * caller/callee pair and not on the module.
 *
 * Under the offline cross-compiler there is no function table and no instantiation, so nothing may become
 * an import: the dump has to be a self-contained module the encoder can be validated against.
 */
static void
wj_asm_policy_init (WjAsmPolicy *pol, gboolean local_calls)
{
	extern int mono_wasm_jit_names;

	memset (pol, 0, sizeof (*pol));
	pol->max_fimports = WJ_HELPER_IMPORT_CAP;
	pol->names = mono_wasm_jit_names ? 1 : 0;
	pol->local_calls = local_calls ? 1 : 0;
#ifdef HOST_BROWSER
#endif
}

/*
 * Frame `n` members into one module.
 *
 * `out` receives the module bytes. Returns FALSE, with `out` empty and OUT_DEPS still the caller's to free, on an internal
 * inconsistency and when memory has no free piece of the module's size; running out of import
 * slots is not a failure, it just leaves those sites as call_indirect.
 */
static gboolean
wj_assemble (const WjAsmMember *mem, int n, int nexport, const WjAsmPolicy *pol, WasmBuf *out,
             WjAsmStats *out_st, WjAsmDeps *out_deps, WasmSites **out_sites)
{
	static const WasmValtype entry_params [2] = { WASM_I32, WASM_I32 };
	WasmFuncImport *himp;
	WasmAsmMember *am;
	WasmFuncType **types;
	WasmBuf *bodies;
	WasmRelocFix **fixes;
	WjAsmStats st;
	guint32 *ti_base;
	gboolean import_table = FALSE, import_eh_tag = FALSE;
	guint32 eh_type_idx = 0;
	gboolean ok;
	int nhimp = 0, i;

	if (n <= 0 || nexport <= 0 || nexport > n)
		return FALSE;
	memset (&st, 0, sizeof (st));
	himp = g_new0 (WasmFuncImport, WJ_MAX_HELPER_IMPORTS);
	ti_base = g_new0 (guint32, n);
	/* [2i] member i's method, [2i + 1] its thunk, [2n + i] its twin (MONO_WASM_JIT_CHA_DEP; empty without one) */
	fixes = g_new0 (WasmRelocFix *, 3 * n);
	bodies = g_new0 (WasmBuf, 3 * n);
	types = g_new0 (WasmFuncType *, n);
	am = g_new0 (WasmAsmMember, n);

	for (i = 0; i < n; ++i) {
		guint32 j, nt = 2 + mem [i].nextra;
		g_assert (mem [i].nparams <= WASM_FUNCTYPE_MAX_PARAMS);
		ti_base [i] = i ? ti_base [i - 1] + 2 + mem [i - 1].nextra : 0;
		types [i] = g_new0 (WasmFuncType, nt);
		types [i][0].nparams = mem [i].nparams;
		for (j = 0; j < mem [i].nparams; ++j)
			types [i][0].params [j] = mem [i].param_types [j];
		types [i][0].ret = mem [i].ret_type;
		types [i][1].nparams = 2;
		types [i][1].params [0] = entry_params [0];
		types [i][1].params [1] = entry_params [1];
		types [i][1].ret = WASM_VOID;
		for (j = 0; j < mem [i].nextra; ++j)
			types [i][2 + j] = mem [i].extra_typep ? *mem [i].extra_typep [j] : mem [i].extra_types [j];
		if (mem [i].uses_calls)
			import_table = TRUE;
		if (mem [i].uses_eh_tag && !import_eh_tag) {
			import_eh_tag = TRUE;
			/* The tag's functype is a module type index like any other, so it moves with the member's
			 * block. First EH-using member wins; every other one's (i32)->void is structurally identical.
			 * A member that wants the tag without having interned the type is not expected, but falling
			 * back to its block's first entry keeps the module well-formed instead of aborting a compile
			 * -- which is what the pre-relocation framer did with its `eh_type_idx < 0 ? 0` guard. */
			eh_type_idx = ti_base [i] + (mem [i].eh_tpool >= 0 ? (guint32) mem [i].eh_tpool : 0);
		}
	}

	/* Pass 1 -- decide every form, assigning import slots in first-use order. LOCAL results hold a MEMBER
	 * index at this point, because the function index they need is nfimports + member and nfimports is not
	 * final until the last hole has been looked at. */
	wj_asm_mi_build (mem, n);
	for (i = 0; i < n; ++i) {
		const WasmRelocs *fr = mem [i].f_body->relocs, *er = mem [i].e_body->relocs;
		fixes [2 * i] = g_new0 (WasmRelocFix, fr && fr->n ? fr->n : 1);
		fixes [2 * i + 1] = g_new0 (WasmRelocFix, er && er->n ? er->n : 1);
		wj_asm_resolve_body (mem [i].f_body, fixes [2 * i], ti_base [i], i, mem, n, types [i], pol, himp, &nhimp, &st,
		                     out_deps ? &out_deps [i] : NULL);
		wj_asm_resolve_body (mem [i].e_body, fixes [2 * i + 1], ti_base [i], i, mem, n, types [i], pol, himp, &nhimp, &st,
		                     out_deps ? &out_deps [i] : NULL);
		if (mem [i].g_body) {
			/* resolved as its member: same type block, globals, and dependency set (admission installs what G calls
			 * before U may go live, since U reaches G with no check) */
			const WasmRelocs *gr = mem [i].g_body->relocs;
			fixes [2 * n + i] = g_new0 (WasmRelocFix, gr && gr->n ? gr->n : 1);
			wj_asm_resolve_body (mem [i].g_body, fixes [2 * n + i], ti_base [i], i, mem, n, types [i], pol, himp, &nhimp, &st,
			                     out_deps ? &out_deps [i] : NULL);
		}
	}
	wj_asm_mi_mem = NULL;   /* the next list may reuse this address */

	/* Pass 2 -- imports are counted, so a member index becomes a function index, and the bodies can be
	 * written out. Defined functions start at nhimp and the methods precede the thunks. */
	for (i = 0; i < 2 * n; ++i) {
		const WasmBuf *src = (i & 1) ? mem [i / 2].e_body : mem [i / 2].f_body;
		const WasmRelocs *rl = src->relocs;
		guint32 k;
		for (k = 0; rl && k < rl->n; ++k)
			if (fixes [i][k].form == WASM_FORM_LOCAL || fixes [i][k].form == WASM_FORM_LOCAL_GUARDED)
				fixes [i][k].idx += (guint32) nhimp;
		wasm_buf_init (&bodies [i]);
		wasm_body_serialize (src, fixes [i], ti_base [i / 2], &bodies [i]);
	}
	for (i = 0; i < n; ++i) {
		const WasmRelocs *rl;
		guint32 k;
		wasm_buf_init (&bodies [2 * n + i]);
		if (!mem [i].g_body)
			continue;
		rl = mem [i].g_body->relocs;
		for (k = 0; rl && k < rl->n; ++k)
			if (fixes [2 * n + i][k].form == WASM_FORM_LOCAL || fixes [2 * n + i][k].form == WASM_FORM_LOCAL_GUARDED)
				fixes [2 * n + i][k].idx += (guint32) nhimp;
		wasm_body_serialize (mem [i].g_body, fixes [2 * n + i], ti_base [i], &bodies [2 * n + i]);
	}

	for (i = 0; i < n; ++i) {
		am [i].locals = mem [i].groups;
		am [i].nlocal_groups = mem [i].nlocal_groups;
		am [i].f_body = &bodies [2 * i];
		am [i].e_body = &bodies [2 * i + 1];
		am [i].types = types [i];
		am [i].ntypes = 2 + mem [i].nextra;
		am [i].nglobals = mem [i].nglobals;
		am [i].g_body = mem [i].g_body ? &bodies [2 * n + i] : NULL;
	}
	ok = wasm_module_assemble_ex (am, (guint32) n, (guint32) nexport, import_table || pol->image, import_eh_tag, eh_type_idx,
	                              himp, (guint32) nhimp, pol->image ? (guint32) nexport : 0, out);
	if (G_UNLIKELY (mono_wasm_jit_stats)) {
		mono_wasm_jit_add (WJC_CALL_LOCAL, st.nlocal);
		mono_wasm_jit_add (WJC_CALL_IMPORT, st.nimport);
		mono_wasm_jit_add (WJC_CALL_INDIRECT, st.nindirect);
	}

	/* Symbolise. Without this every member is wasm-function[N] to V8, so perf attributes all JITted time to
	 * one anonymous bucket -- which once moved ~45% of in-game samples into 4,250 unnamed symbols and made
	 * whole method families read as 0% of the profile. */
	if (ok && pol->names) {
		char **names = g_new0 (char *, n);
		char modname [256];
		guint8 *has_g = NULL;
		for (i = 0; i < n; ++i)
			if (mem [i].g_body) {
				if (!has_g)
					has_g = g_new0 (guint8, n);
				has_g [i] = 1;
			}
		/* USE THE CACHED NAME. Calling mono_method_get_full_name here is what faults (R199): it walks
		 * the signature and lazily resolves parameter types, on a worker, inside the compile section,
		 * for members other threads compiled. The name was resolved by whoever compiled each member --
		 * WjBody.name -- and is borrowed, not owned, so nothing is freed below. */
		for (i = 0; i < n; ++i) {
			names [i] = (char *) mem [i].name;
			/* A NULL name is not a fault -- the fallbacks below keep the module valid -- but it costs this
			 * method its perf symbol, so it must never happen silently. */
			if (G_UNLIKELY (!names [i] && mono_wasm_jit_stats))
				mono_wasm_jit_count (WJC_ASM_NONAME);
		}
		if (has_g)
			/* MONO_WASM_JIT_CHA_DEP: "<name> [G]" for each twin. A lone method keeps its own name as the module's. */
			wasm_module_append_name_section_twins (out, n == 1 ? (names [0] ? names [0] : "wasmjit") : "wasmjit-batch",
			                                       (const char *const *) names, (guint32) n, (guint32) nhimp, has_g);
		else if (nexport == 1 && n == 1)
			wasm_module_append_name_section (out, names [0] ? names [0] : "wasmjit",
			                                 names [0] ? names [0] : "method", (guint32) nhimp);
		else {
			g_snprintf (modname, sizeof (modname), "wasmjit-batch[%d]", n);
			wasm_module_append_name_section_multi (out, modname, (const char *const *) names,
			                                       (guint32) n, (guint32) nhimp);
		}
		/* names[] entries are BORROWED from each member's WjBody; only the vector is ours. */
		g_free (names);
		g_free (has_g);
	}

	/* R516: each member's call sites (its f body's), for the stack walk's module record; the caller owns them. Room for
	 * 2n: [n + i] is member i's twin's (MONO_WASM_JIT_CHA_DEP), NULL without one. */
	if (ok && out_sites)
		for (i = 0; i < n; ++i) {
			out_sites [i] = bodies [2 * i].sites;
			bodies [2 * i].sites = NULL;
			out_sites [n + i] = bodies [2 * n + i].sites;
			bodies [2 * n + i].sites = NULL;
		}
	for (i = 0; i < 3 * n; ++i) {
		wasm_buf_free (&bodies [i]);
		g_free (fixes [i]);
	}
	for (i = 0; i < n; ++i)
		g_free (types [i]);
	g_free (types); g_free (bodies); g_free (fixes); g_free (am); g_free (ti_base); g_free (himp);
	if (out_st)
		*out_st = st;
	return ok;
}


