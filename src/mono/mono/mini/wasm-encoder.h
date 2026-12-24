/*
 * wasm-encoder.h: minimal WebAssembly byte encoder for the runtime wasm JIT backend.
 *
 * The native JIT pipeline is C and Mono IR lives in C, so mono_wasm_emit_method
 * (mini-wasm.c) emits wasm bytes directly via this encoder instead of the
 * TypeScript jiterpreter WasmBuilder. This is the C analog of the
 * BlobBuilder/WasmBuilder in src/mono/browser/runtime/jiterpreter-support.ts.
 *
 * Scope: emit one self-contained module exporting a single function. Imports
 * (memory, the indirect function table, the EH tag) and call_indirect are added
 * in later phases; the first leaf-method cut needs none of them.
 */

#ifndef __MONO_MINI_WASM_ENCODER_H__
#define __MONO_MINI_WASM_ENCODER_H__

#include <glib.h>

/* wasm value types (numtype/reftype encodings) */
typedef enum {
	WASM_VOID    = 0x40,
	WASM_I32     = 0x7f,
	WASM_I64     = 0x7e,
	WASM_F32     = 0x7d,
	WASM_F64     = 0x7c,
	WASM_V128    = 0x7b,
	WASM_FUNCREF = 0x70,
} WasmValtype;

/* wasm opcodes (only those the backend emits; extended per phase) */
typedef enum {
	WASM_OP_UNREACHABLE   = 0x00,
	WASM_OP_NOP           = 0x01,
	WASM_OP_BLOCK         = 0x02,
	WASM_OP_LOOP          = 0x03,
	WASM_OP_IF            = 0x04,
	WASM_OP_ELSE          = 0x05,
	/* exception handling: the standardized (exnref) proposal, which .NET 11 builds dotnet.native.wasm with
	 * (-sWASM_LEGACY_EXCEPTIONS=0) and the jiterpreter emits. V8 rejects a module that mixes legacy and new EH
	 * instructions (function-body-decoder-impl.h, "module uses a mix of legacy and new exception handling"), so
	 * the legacy try/catch/rethrow/catch_all opcodes must not come back. try_table is followed by a blocktype,
	 * then a vec of catch clauses (WasmCatchKind, a tag index for the two tag kinds, a label depth that is
	 * resolved OUTSIDE the try_table). */
	WASM_OP_THROW         = 0x08,   /* tagidx */
	WASM_OP_THROW_REF     = 0x0a,   /* [exnref] -> unreachable */
	WASM_OP_TRY_TABLE     = 0x1f,
	WASM_OP_END           = 0x0b,
	WASM_OP_BR            = 0x0c,
	WASM_OP_BR_IF         = 0x0d,
	WASM_OP_BR_TABLE      = 0x0e,
	WASM_OP_RETURN        = 0x0f,
	WASM_OP_CALL          = 0x10,
	WASM_OP_CALL_INDIRECT = 0x11,
	WASM_OP_RETURN_CALL   = 0x12,   /* tail call to a function index (tail-call proposal) */
	WASM_OP_DROP          = 0x1a,
	WASM_OP_SELECT        = 0x1b,

	WASM_OP_REF_IS_NULL   = 0xd1,   /* funcref -> i32 (1 if null) — reference-types */
	WASM_OP_TABLE_GET     = 0x25,   /* [i32 idx] -> funcref; followed by a tableidx uleb — reference-types */
	WASM_OP_ATOMIC_PREFIX = 0xfe,   /* threads/atomics prefix; i64.atomic.load = 0xfe 0x11 <memarg align=3> (0x01 is wait32!) */

	WASM_OP_LOCAL_GET     = 0x20,
	WASM_OP_LOCAL_SET     = 0x21,
	WASM_OP_LOCAL_TEE     = 0x22,
	WASM_OP_GLOBAL_GET    = 0x23,
	WASM_OP_GLOBAL_SET    = 0x24,

	WASM_OP_I32_LOAD      = 0x28,
	WASM_OP_I64_LOAD      = 0x29,
	WASM_OP_F32_LOAD      = 0x2a,
	WASM_OP_F64_LOAD      = 0x2b,
	WASM_OP_I32_LOAD8_S   = 0x2c,
	WASM_OP_I32_LOAD8_U   = 0x2d,
	WASM_OP_I32_LOAD16_S  = 0x2e,
	WASM_OP_I32_LOAD16_U  = 0x2f,
	WASM_OP_I64_LOAD8_S   = 0x30,
	WASM_OP_I64_LOAD8_U   = 0x31,
	WASM_OP_I64_LOAD16_S  = 0x32,
	WASM_OP_I64_LOAD16_U  = 0x33,
	WASM_OP_I64_LOAD32_S  = 0x34,
	WASM_OP_I64_LOAD32_U  = 0x35,
	WASM_OP_I32_STORE     = 0x36,
	WASM_OP_I64_STORE     = 0x37,
	WASM_OP_F32_STORE     = 0x38,
	WASM_OP_F64_STORE     = 0x39,
	WASM_OP_I32_STORE8    = 0x3a,
	WASM_OP_I32_STORE16   = 0x3b,
	WASM_OP_I64_STORE8    = 0x3c,
	WASM_OP_I64_STORE16   = 0x3d,
	WASM_OP_I64_STORE32   = 0x3e,

	WASM_OP_I32_CONST     = 0x41,
	WASM_OP_I64_CONST     = 0x42,
	WASM_OP_F32_CONST     = 0x43,
	WASM_OP_F64_CONST     = 0x44,

	WASM_OP_I32_EQZ       = 0x45,
	WASM_OP_I32_EQ        = 0x46,
	WASM_OP_I32_NE        = 0x47,
	WASM_OP_I32_LT_S      = 0x48,
	WASM_OP_I32_LT_U      = 0x49,
	WASM_OP_I32_GT_S      = 0x4a,
	WASM_OP_I32_GT_U      = 0x4b,
	WASM_OP_I32_LE_S      = 0x4c,
	WASM_OP_I32_LE_U      = 0x4d,
	WASM_OP_I32_GE_S      = 0x4e,
	WASM_OP_I32_GE_U      = 0x4f,
	WASM_OP_I64_EQZ       = 0x50,
	WASM_OP_I64_EQ        = 0x51,
	WASM_OP_I64_NE        = 0x52,
	WASM_OP_I64_LT_S      = 0x53,
	WASM_OP_I64_LT_U      = 0x54,
	WASM_OP_I64_GT_S      = 0x55,
	WASM_OP_I64_GT_U      = 0x56,
	WASM_OP_I64_LE_S      = 0x57,
	WASM_OP_I64_LE_U      = 0x58,
	WASM_OP_I64_GE_S      = 0x59,
	WASM_OP_I64_GE_U      = 0x5a,
	WASM_OP_F32_EQ        = 0x5b,
	WASM_OP_F32_NE        = 0x5c,
	WASM_OP_F32_LT        = 0x5d,
	WASM_OP_F32_GT        = 0x5e,
	WASM_OP_F32_LE        = 0x5f,
	WASM_OP_F32_GE        = 0x60,
	WASM_OP_F64_EQ        = 0x61,
	WASM_OP_F64_NE        = 0x62,
	WASM_OP_F64_LT        = 0x63,
	WASM_OP_F64_GT        = 0x64,
	WASM_OP_F64_LE        = 0x65,
	WASM_OP_F64_GE        = 0x66,

	WASM_OP_I32_CLZ       = 0x67,
	WASM_OP_I32_CTZ       = 0x68,
	WASM_OP_I32_POPCNT    = 0x69,
	WASM_OP_I32_ADD       = 0x6a,
	WASM_OP_I32_SUB       = 0x6b,
	WASM_OP_I32_MUL       = 0x6c,
	WASM_OP_I32_DIV_S     = 0x6d,
	WASM_OP_I32_DIV_U     = 0x6e,
	WASM_OP_I32_REM_S     = 0x6f,
	WASM_OP_I32_REM_U     = 0x70,
	WASM_OP_I32_AND       = 0x71,
	WASM_OP_I32_OR        = 0x72,
	WASM_OP_I32_XOR       = 0x73,
	WASM_OP_I32_SHL       = 0x74,
	WASM_OP_I32_SHR_S     = 0x75,
	WASM_OP_I32_SHR_U     = 0x76,
	WASM_OP_I32_ROTL      = 0x77,
	WASM_OP_I32_ROTR      = 0x78,

	WASM_OP_I64_ADD       = 0x7c,
	WASM_OP_I64_SUB       = 0x7d,
	WASM_OP_I64_MUL       = 0x7e,
	WASM_OP_I64_DIV_S     = 0x7f,
	WASM_OP_I64_DIV_U     = 0x80,
	WASM_OP_I64_REM_S     = 0x81,
	WASM_OP_I64_REM_U     = 0x82,
	WASM_OP_I64_AND       = 0x83,
	WASM_OP_I64_OR        = 0x84,
	WASM_OP_I64_XOR       = 0x85,
	WASM_OP_I64_SHL       = 0x86,
	WASM_OP_I64_SHR_S     = 0x87,
	WASM_OP_I64_SHR_U     = 0x88,
	WASM_OP_I64_CLZ       = 0x79,
	WASM_OP_I64_CTZ       = 0x7a,
	WASM_OP_I64_POPCNT    = 0x7b,
	WASM_OP_I64_ROTL      = 0x89,
	WASM_OP_I64_ROTR      = 0x8a,

	WASM_OP_F32_ABS       = 0x8b,
	WASM_OP_F32_NEG       = 0x8c,
	WASM_OP_F32_CEIL      = 0x8d,
	WASM_OP_F32_FLOOR     = 0x8e,
	WASM_OP_F32_TRUNC     = 0x8f,
	WASM_OP_F32_NEAREST   = 0x90,
	WASM_OP_F32_SQRT      = 0x91,
	WASM_OP_F32_ADD       = 0x92,
	WASM_OP_F32_SUB       = 0x93,
	WASM_OP_F32_MUL       = 0x94,
	WASM_OP_F32_DIV       = 0x95,
	WASM_OP_F32_MIN       = 0x96,
	WASM_OP_F32_MAX       = 0x97,
	WASM_OP_F32_COPYSIGN  = 0x98,
	WASM_OP_F64_ABS       = 0x99,
	WASM_OP_F64_NEG       = 0x9a,
	WASM_OP_F64_CEIL      = 0x9b,
	WASM_OP_F64_FLOOR     = 0x9c,
	WASM_OP_F64_TRUNC     = 0x9d,
	WASM_OP_F64_NEAREST   = 0x9e,
	WASM_OP_F64_SQRT      = 0x9f,
	WASM_OP_F64_ADD       = 0xa0,
	WASM_OP_F64_SUB       = 0xa1,
	WASM_OP_F64_MUL       = 0xa2,
	WASM_OP_F64_DIV       = 0xa3,
	WASM_OP_F64_MIN       = 0xa4,
	WASM_OP_F64_MAX       = 0xa5,
	WASM_OP_F64_COPYSIGN  = 0xa6,

	WASM_OP_I32_WRAP_I64       = 0xa7,
	WASM_OP_I64_EXTEND_I32_S   = 0xac,
	WASM_OP_I64_EXTEND_I32_U   = 0xad,
	WASM_OP_F32_CONVERT_I32_S  = 0xb2,
	WASM_OP_F32_CONVERT_I32_U  = 0xb3,
	WASM_OP_F32_CONVERT_I64_S  = 0xb4,
	WASM_OP_F64_CONVERT_I32_S  = 0xb7,
	WASM_OP_F64_CONVERT_I32_U  = 0xb8,
	WASM_OP_F64_CONVERT_I64_S  = 0xb9,
	WASM_OP_I32_REINTERPRET_F32 = 0xbc,
	WASM_OP_I64_REINTERPRET_F64 = 0xbd,
	WASM_OP_F32_REINTERPRET_I32 = 0xbe,
	WASM_OP_F64_REINTERPRET_I64 = 0xbf,
	WASM_OP_I32_TRUNC_F64_S    = 0xaa,
	WASM_OP_F32_DEMOTE_F64     = 0xb6,
	WASM_OP_F64_PROMOTE_F32    = 0xbb,

	WASM_OP_I32_EXTEND8_S      = 0xc0,
	WASM_OP_I32_EXTEND16_S     = 0xc1,
} WasmOpcode;

/* try_table catch-clause kinds */
typedef enum {
	WASM_CATCH         = 0x00,   /* tagidx label: push the tag's params, branch */
	WASM_CATCH_REF     = 0x01,   /* tagidx label: params + exnref */
	WASM_CATCH_ALL     = 0x02,   /* label */
	WASM_CATCH_ALL_REF = 0x03,   /* label: exnref */
} WasmCatchKind;

/*
 * Saturating float->int truncation ("non-trapping float-to-int conversions"), 0xFC-prefixed with a
 * ULEB sub-opcode -- emit via wasm_op_sat(), not wasm_op(), since these are two-byte forms.
 *
 * These are the ONLY correct choice here. The plain 0xa8..0xab / 0xae..0xb1 truncations TRAP on
 * out-of-range input or NaN, which would turn a merely-unspecified conversion into a hard abort. The
 * saturating forms clamp to the type's min/max and map NaN to 0, which is exactly Java's (int)float
 * semantics -- and IKVM-translated Java is the workload. It also matches the interpreter, whose
 * MINT_CONV_I4_R4 is a plain C `(gint32) float` cast that clang lowers to trunc_sat on wasm, so a
 * method cannot change behaviour when it tiers from interp to JIT.
 */
typedef enum {
	WASM_SAT_I32_TRUNC_F32_S = 0,
	WASM_SAT_I32_TRUNC_F32_U = 1,
	WASM_SAT_I32_TRUNC_F64_S = 2,
	WASM_SAT_I32_TRUNC_F64_U = 3,
	WASM_SAT_I64_TRUNC_F32_S = 4,
	WASM_SAT_I64_TRUNC_F32_U = 5,
	WASM_SAT_I64_TRUNC_F64_S = 6,
	WASM_SAT_I64_TRUNC_F64_U = 7,
} WasmSatOpcode;

/* growable byte buffer */
typedef struct {
	guint8 *data;
	guint32 len;
	guint32 cap;
	/* Peephole state for `local.set N; local.get N` -> `local.tee N` (wasm_op_local).
	 *
	 * `tee_end` is the buffer length immediately after the last local.set was written, and `tee_off` where
	 * its opcode byte sits. The rewrite fires only when the very next thing emitted is a local.get of the
	 * same index AND nothing else has been appended since — which is exactly the test `tee_end == len`.
	 * That adjacency check is what makes it safe: any intervening instruction, including a block/end that
	 * could make the get reachable without the set, moves `len` and disarms it. */
	guint32 tee_off;
	guint32 tee_end;
	guint32 tee_idx;
	/* Relocations recorded in this buffer, or NULL for a buffer that carries none (every buffer used to
	 * build a SECTION). Only function bodies carry relocs. See WasmRelocs below. */
	struct _WasmRelocs *relocs;
	/* Branch hints (R339): (offset of an `if`/`br_if` opcode in this buffer, 0 = unlikely / 1 = likely), or NULL.
	 * Carried like relocs; the serializer translates them, the module assembler emits them. */
	struct _WasmHints *hints;
	/* Origin map (MONO_WASM_JIT_ORIGIN, the gap ledger): which emitter construct, source method and IL offset
	 * each byte of this body serves, or NULL. Carried like hints; the module assembler emits it as the custom
	 * section "wj.origin". Diagnostic only -- a custom section changes no code. */
	struct _WasmOrigins *origins;
	/* Call sites, for the managed stack walk (R516, exceptions-wasm-stackwalk.inc). `site_il`/`site_inl` is the
	 * emitter's current (IL offset, inline index) -- inline 0 is the method itself, k its k-th inlinee, IL -1
	 * unknown -- copied into every reloc as it is recorded (wasm_site_set). A SERIALIZED body gets `sites`: the
	 * offset of every call opcode written at a hole, with the reloc's tag. Changes no code. */
	gint32 site_il;
	guint16 site_inl;
	struct _WasmSites *sites;
	/* The site KEY tracker (see WasmSites.kd): `op_start` is where the last wasm_op began, `key_src` the start of
	 * the last memory access since the last call or control op (-1: none), `key_pending` the reloc whose call has
	 * not yet been followed by a memory access in its run (-1: none). */
	guint32 op_start;
	gint32 key_src;
	gint32 key_pending;
	/* Local-op log (WasmLocalLog), or NULL. Changes no bytes. */
	struct _WasmLocalLog *llog;
	/* The immediates that differ from one session to the next (WasmConsts), or NULL when no code image is being recorded.
	 * They are written in place like any other: the log says where, so a saved copy can leave them out. */
	struct _WasmConsts *consts;
	/* MONO_WASM_JIT_SP_ARG mode 2 (wj_emit_sp_sync): `ctl_depth` is the block nesting wasm_op has written, and
	 * `sp_synced` is 1 + the nesting at which this buffer last wrote s.p, while that write still dominates what is
	 * appended (0: none). An `end` or `else` of a block that was open at the write clears it. */
	gint32 ctl_depth, sp_synced;
	/* The shape V8's compile memory follows (wj_compile_mem_estimate): control structures (block / loop / if /
	 * try_table), loops and calls wasm_op has written to this buffer. A relocatable body holds only what the
	 * emitter wrote; the serializer writes every call, and a virtual site's blocks, into the module it frames. */
	guint32 n_ctl, n_loop, n_call;
} WasmBuf;

/* Every wasm_op_local call on a buffer whose `llog` is set, in call order, as idx << 2 | WASM_LLOG_*. Logged as CALLED:
 * a get the tee peephole folds into the set before it still reads as set-then-get, which is what it means. The emitter
 * attaches one to a function body for the outlining census (MONO_WASM_JIT_OUTLINE_CENSUS); the array is g_malloc'd and
 * the attacher frees it. */
typedef struct _WasmLocalLog {
	guint32 *v;
	guint32 n, cap;
} WasmLocalLog;
#define WASM_LLOG_GET 0u
#define WASM_LLOG_SET 1u
#define WASM_LLOG_TEE 2u

/* A call site's KEY. V8 gives a call inside a `try` of the same frame no source position (TurboFan generates it
 * at the block's CheckException, which is not in InstructionSelector::IsSourcePositionUsed), so such a frame
 * reports the last positioned instruction before its call: in practice a memory access (R516). The key is the
 * start of the last memory access before the call in its straight-line run, recorded only when the run also has
 * one AFTER the call -- that one bounds the key's reach, so a position equal to the key can only be this call. */
typedef struct _WasmSites {
	guint32 *off;    /* offset of a call / call_indirect opcode in the serialized body, increasing */
	gint32  *il;
	guint16 *inl;
	guint16 *kd;     /* off - key, 0: no key */
	guint32  n, cap;
} WasmSites;

void wasm_sites_free (WasmSites *st);

/* One origin TRANSITION: from `off` on, the bytes serve (tag, meth, il, ilop) until the next transition.
 * `nrel` is how many relocations had been recorded when it was: a hole is zero bytes long, so a transition and
 * a hole can share an offset, and only the recording order says which side of the hole's bytes it lands on. */
typedef struct {
	guint32 off;
	guint32 nrel;
	guint16 tag;    /* < WASM_ORIGIN_OP_BASE: an emitter construct; else WASM_ORIGIN_OP_BASE + mono opcode */
	guint16 meth;   /* 0 = the function's own method, k = its k-th inlinee (WasmOrigins.mnames [k]) */
	gint32  il;     /* IL offset within `meth`, -1 = unknown */
	guint16 ilop;   /* IL opcode byte at `il` (0xFE00 | second byte for a prefixed one), 0xFFFF = unknown */
} WasmOrigin;

#define WASM_ORIGIN_OP_BASE 256

typedef struct _WasmOrigins {
	WasmOrigin *v;
	guint32     n, cap;
	WasmOrigin  cur;        /* the state the next transition is diffed against */
	char      **mnames;     /* [nmeth]; [0] unused (the function's own name is in the name section) */
	guint32     nmeth;
	gboolean    borrowed;   /* a serialized copy: mnames belongs to the source buffer */
} WasmOrigins;

typedef struct _WasmHints {
	guint32 *off;
	guint8  *val;
	guint32  n, cap;
} WasmHints;

void wasm_buf_init  (WasmBuf *b);
/* Release the growth slack of a buffer that is done growing (a stored relocatable body). */
void wasm_buf_shrink (WasmBuf *b);
void wasm_buf_free  (WasmBuf *b);
void wasm_u8        (WasmBuf *b, guint8 v);
void wasm_bytes     (WasmBuf *b, const guint8 *p, guint32 n);
void wasm_uleb      (WasmBuf *b, guint64 v);
void wasm_sleb      (WasmBuf *b, gint64 v);
void wasm_name      (WasmBuf *b, const char *s);
void wasm_f32       (WasmBuf *b, float v);
void wasm_f64       (WasmBuf *b, double v);

/* convenience instruction emitters (append into a function body buffer) */
void wasm_op        (WasmBuf *b, WasmOpcode op);
void wasm_op_sat    (WasmBuf *b, WasmSatOpcode op);   /* 0xFC-prefixed saturating float->int trunc */
void wasm_op_local  (WasmBuf *b, WasmOpcode op, guint32 local_idx);   /* local.get/set/tee */
void wasm_i32_const (WasmBuf *b, gint32 v);
void wasm_i64_const (WasmBuf *b, gint64 v);
void wasm_f32_const (WasmBuf *b, float v);
void wasm_f64_const (WasmBuf *b, double v);
void wasm_memarg    (WasmBuf *b, guint32 align_log2, guint32 offset);

/* An EH method's in-method exception region (exnref EH). mini-wasm-emitter.inc frames the dispatch of a method
 * with clauses as
 *     wasm_eh_region_open:   loop $outer ; block $lp (result i32) ; try_table (catch tag 0 -> $lp)
 *     <dispatch, which never falls through>
 *     wasm_eh_region_catch:  end ; unreachable ; end            -- the caught payload (i32) is now on the stack
 *     <landing pad> ... br 0 ($outer) to re-dispatch, or wasm_eh_throw_payload to propagate
 *     end ($outer) ; unreachable
 * Tag 0 is the imported x.e (the C++ exception tag); its payload is the C++ exception pointer. Kept here so enctest
 * (t14) frames and executes the same bytes the emitter writes. */
void wasm_eh_region_open   (WasmBuf *b);
void wasm_eh_region_catch  (WasmBuf *b);
void wasm_eh_throw_payload (WasmBuf *b, guint32 payload_local);

/*
 * RELOCATIONS -- why a body is not finished when it is emitted.
 *
 * Everything a wasm body encodes inline is either position-independent (there are no byte-offset branches
 * in wasm: `br` takes a label DEPTH, memarg offsets are absolute constants, local indices are function
 * local) or an INDEX into a module-level space. The index spaces are the whole problem: a body's type
 * indices and `call` immediates are only meaningful against the module it was framed into. Bake them and
 * the body can never be re-framed with different neighbours without being compiled again from IL, which is
 * exactly what made module batching cost a full re-JIT per member.
 *
 * So the emitter leaves a HOLE at every such site and records where. A hole is ZERO bytes long: nothing is
 * written, and serialization copies the runs of bytes between holes and encodes each site fresh against the
 * final layout. That is what lets a call change FORM as well as index -- `call_indirect` (~15 x86), an
 * imported `call` (~5) and a module-local `call` (1, and the only one V8 will inline) have different
 * lengths, so patching an immediate in place could not express the choice. (Contrast gex, which pads every
 * relocatable index to a fixed 5-byte LEB and patches in place -- sufficient there because it never changes
 * a call's form, only its index.)
 *
 * Serialization is O(bytes + relocs) either way: a memcpy per run plus a few bytes per site.
 */
typedef enum {
	WASM_RELOC_TYPE_U,    /* a type-index immediate, ULEB-encoded */
	WASM_RELOC_TYPE_S,    /* a type-index immediate, SLEB-encoded (a multi-value block/if blocktype) */
	WASM_RELOC_INDIRECT,  /* `call_indirect <type> 0` with the index already on the stack */
	WASM_RELOC_HELPER,    /* a call to a fixed table index: a C runtime helper in dotnet.native.wasm */
	WASM_RELOC_HELPER_CI, /* a fixed table index the helper-import conversion never covered, so it has
	                       * always been a constant-index call_indirect: the runtime JIT-icall and the
	                       * residual throw continuation */
	WASM_RELOC_AOT,       /* a call to a fixed table index: an AOT method body. All three are encoded
	                       * identically and differ only in which knob gates them at assembly, which
	                       * matters because they are wildly different populations: ~25 distinct helpers,
	                       * hundreds of AOT bodies at ~90k inline-AOT calls per frame, and the
	                       * never-converted remainder, one of whose indices (403815) carries 32.3% of all
	                       * constant-index indirect traffic on its own. */
	WASM_RELOC_CALL,      /* a call to another JITted method, identified by `sym` and its f-slot */
	WASM_RELOC_SELF,      /* a `call` naming the owning member's own method function; always module-local */
	WASM_RELOC_GLOBAL,    /* the index immediate of a global.get / global.set of a MODULE-DEFINED global: `table_index` is
	                       * the member's own global number (0..nglobals-1), written as WASM_IMPORTED_GLOBALS + the
	                       * member's base in the module + that number (the resolver puts it in the fix's `idx`). Not a
	                       * call: it neither ends a call's run nor takes a key, but like every hole it resets key_src */
	WASM_RELOC_IMG_GATE,  /* plan abstract-hatching-stearns G: `i32.const <0|1>`, 1 only in the image module (the fix's idx) */
	WASM_RELOC_IMG_INDIRECT, /* ... `call_indirect <type> <0|1>` with the index on the stack: table 1 (the image's own, its
	                       * members' functions) in the image module, table 0 elsewhere, where IMG_GATE makes it dead code */
	WASM_RELOC_AUX,       /* MONO_WASM_JIT_CHA_DEP: `return_call` of the owning member's guarded twin (WasmAsmMember.g_body),
	                       * which is always module-local: written as that member's G function index (the fix's idx) */
} WasmRelocKind;

/* The s.* globals every module imports (emit_import_section's gnames): module-defined globals are numbered after them. */
#define WASM_IMPORTED_GLOBALS 10

typedef struct {
	guint32  off;          /* insertion point in the code buffer. The hole occupies NO bytes. */
	guint16  kind;         /* WasmRelocKind */
	guint16  tpool;        /* index into the owning member's type block (0 = its own sig, 1 = its thunk's) */
	guint32  table_index;  /* HELPER: the C function pointer. CALL/SELF: the callee's f-slot. */
	gpointer sym;          /* CALL: callee identity (a MonoMethod*), for co-location and the ABI check */
	gint32   site_il;      /* the emitter's site tag when the hole was recorded (WasmBuf.site_il / site_inl) */
	guint16  site_inl;
	guint16  site_kd;      /* a call's key (WasmSites.kd): off - key in the low 15 bits (0: none), WASM_SITE_KD_CLOSED */
	guint32  edge_cnt;     /* MONO_WASM_JIT_B4_EXACT: linear-memory address of this named call's own execution counter
	                        * (a never-freed word, also the weight of its B4 edge); 0 = none */
	guint32  site_rec;     /* MONO_WASM_JIT_SITE_COUNT: linear-memory address of the call site's form counters
	                        * (gint32 [2 * WASM_SF_N]: every thread, then the selected thread); 0 = not counted */
} WasmReloc;

enum { WASM_CONST_PLAIN = 1 };   /* WasmConst.kind of a number of the program that happens to look like an address (WJ_SYM_PLAIN) */
enum { WASM_CONST_I32 /* SLEB */, WASM_CONST_I64 /* SLEB of the zero-extended value */, WASM_CONST_MEMARG /* ULEB */ };

/* A run-specific immediate: an address, or a number the runtime hands out (an f-slot, an interface id). */
typedef struct {
	guint32  off;          /* the LEB's place in the buffer, and its length: the bytes a saved copy leaves out */
	guint8   len;
	guint8   enc;          /* WASM_CONST_* */
	guint16  kind;         /* what `sym` is, by the recorder's numbering; 0: a run-specific value nobody named */
	guint32  val;          /* this session's value, and how far it lies from the start of what `sym` names */
	guint32  delta;
	guint16  op;           /* the IR opcode being emitted, to find who wrote an unnamed one */
	gpointer sym;
} WasmConst;

typedef struct _WasmConsts {
	WasmConst *v;
	guint32    n, cap;
	/* What `val` is: fills c->kind, c->sym and c->delta, or returns FALSE for a value that is the same in every session. Where `val`
	 * only stands for a number, it puts that in c->val, and that is what the code gets. */
	gboolean (*find) (gpointer ctx, WasmConst *c);
	gpointer   ctx;
	WasmConst  next [4];   /* wasm_const_name's, not written yet */
	int        nnext;
	int        lost;       /* names dropped because none of their immediates came: a body with one must not be saved */
	guint16    op;
} WasmConsts;

/* Name the next immediate equal to `val`: for a small number, which `find` could not tell from any other. `delta`: how far
 * it lies from the value `sym` alone would give. A no-op on a buffer that is not being recorded. */
void wasm_const_name (WasmBuf *b, guint16 kind, gpointer sym, guint32 val, guint32 delta);

#define WASM_SITE_KD_CLOSED 0x8000   /* a memory access followed the call in its run: the key may be used */
#define WASM_SITE_KD_MASK   0x7fff

typedef struct _WasmRelocs {
	WasmReloc *r;
	guint32    n, cap;
} WasmRelocs;

/* How one reloc was resolved. `idx` is the function index for IMPORT/LOCAL and unused for INDIRECT. */
/* WASM_FORM_LOCAL_GUARDED (plan2x S1): `call idx` unless the word at linear-memory address `guard` is non-zero, in
 * which case the call goes through the table at the reloc's f-slot (and bumps the i32 at `guard_count` if non-zero).
 * `guard`/`guard_count` are ignored by every other form. */
/* WASM_FORM_INDIRECT_MEM (a code unit's, wjharness/codeunit): through the table at the index the word at `guard` holds. */
typedef enum { WASM_FORM_INDIRECT, WASM_FORM_IMPORT, WASM_FORM_LOCAL, WASM_FORM_LOCAL_GUARDED, WASM_FORM_INDIRECT_MEM } WasmRelocForm;
/* `in_group` is read only under wasm_count_on: the module being framed holds more than one method. */
/* `count_edge` is read only for a reloc that carries `edge_cnt`: write its counter (the module holds one method). */
typedef struct { guint8 form; guint32 idx; guint32 guard, guard_count; guint8 in_group; guint8 count_edge; } WasmRelocFix;

/* MONO_WASM_JIT_SITE_COUNT: which way a counted call ran, decided where the call is WRITTEN (wasm_body_serialize), so a
 * body framed again -- alone, then in a group -- counts under the form each framing gave it.
 *   LOCAL       a JITted callee, module-local `call` (for the guarded form: every execution, SUPERSEDED included)
 *   SUPERSEDED  a guarded module-local call whose group generation was superseded: it went through the table
 *   CALL_SOLO   a JITted callee through its f-slot, from a module holding one method
 *   CALL_GROUP  a JITted callee through its f-slot, from a group module the callee is not a member of
 *   DYNAMIC     a computed table index: an IC hit, vtable / IMT dispatch, a delegate, calli
 *   FIXED       a fixed table index: a C helper or an AOT body */
enum { WASM_SF_LOCAL, WASM_SF_SUPERSEDED, WASM_SF_CALL_SOLO, WASM_SF_CALL_GROUP, WASM_SF_DYNAMIC, WASM_SF_FIXED, WASM_SF_N };
extern int wasm_count_on;            /* set once at startup; without it the serializer writes no counter */
extern guint32 wasm_count_sel_off;   /* offset of the thread-select word from the imported s.b (global 7) */
extern guint32 wasm_count_bytes;     /* bytes of counter code written so far (the tier-2 body cap leaves them out) */
/* MONO_WASM_JIT_ROLES under MONO_WASM_JIT_SITE_COUNT: a third counter set, one per thread role, laid out right after
 * the selected-thread set (gint32 [WJ_ROLES][WASM_SF_N] at sel_addr + 4 * WASM_SF_N). The role word sits at
 * wasm_count_role_off from s.b; a role outside 0..3 would index past the record, so the prologue writes only 1..3. */
extern int wasm_count_roles;
extern guint32 wasm_count_role_off;
/* A stack-neutral `*(i32 *) addr += 1`, then `*(i32 *) sel_addr += <this thread's select word>` (and, with
 * wasm_count_roles, `+= 1` into this thread's role set). Returns the offset in `b` of its last memory access (a
 * call-site key candidate, see WasmSites). */
guint32 wasm_emit_count (WasmBuf *b, guint32 addr, guint32 sel_addr);

/* Attach a reloc list to a body buffer. Must be called before any wasm_reloc on it. */
void wasm_buf_init_relocs (WasmBuf *b);
/* R339: hint the `if`/`br_if` opcode about to be appended (1 = likely taken, 0 = unlikely). */
void wasm_hint (WasmBuf *b, guint8 likely);
/* Origin map (MONO_WASM_JIT_ORIGIN). All of these are no-ops on a buffer without wasm_origins_init. */
void wasm_origins_init (WasmBuf *b);
void wasm_origin_set (WasmBuf *b, guint16 tag, guint16 meth, gint32 il, guint16 ilop);
/* Switch the construct tag, keeping method/IL; returns the previous tag for wasm_origin_pop. */
guint16 wasm_origin_push (WasmBuf *b, guint16 tag);
void wasm_origin_pop (WasmBuf *b, guint16 prev);
/* Hand the inlinee name table to the buffer (takes ownership of the array and the strings). */
void wasm_origins_set_methods (WasmBuf *b, char **mnames, guint32 nmeth);

/*
 * Record a hole at the current end of `b`.
 *
 * Also DISARMS the local.tee peephole, and that is load-bearing rather than tidy: a hole is zero bytes, so
 * without this `tee_end == len` would still hold across it and a `local.set N` / call / `local.get N`
 * sequence would be rewritten into `local.tee N` -- deleting the call's effect on the stack.
 */
void wasm_reloc (WasmBuf *b, WasmRelocKind kind, guint32 tpool, guint32 table_index, gpointer sym);
/* The site tag the next relocs carry (see WasmBuf.site_il). */
void wasm_site_set (WasmBuf *b, guint16 inl, gint32 il);

/*
 * Emit `src` into `out` with every hole filled: `fix[k]` resolves `src->relocs->r[k]`, and a type index
 * `tpool` becomes `ti_base + tpool`. `out` receives instructions only -- no locals declaration, no
 * trailing `end`, exactly like the buffer that goes into a WasmAsmMember body.
 */
void wasm_body_serialize (const WasmBuf *src, const WasmRelocFix *fix, guint32 ti_base, WasmBuf *out);
/* The same where the members share their types: `ti_map [tpool]`, if not NULL, is the type index. */
void wasm_body_serialize_types (const WasmBuf *src, const WasmRelocFix *fix, guint32 ti_base, const guint32 *ti_map, WasmBuf *out);

/* A local-declaration group (count locals of a given type). */
typedef struct {
	WasmValtype type;
	guint32     count;
} WasmLocalGroup;

/* A function type (for callee signatures referenced by call_indirect). */
/* Array capacity of a functype. The limit a compile enforces is mono_wasm_jit_max_params (MONO_WASM_JIT_MAX_PARAMS,
 * default 16): 24 is the most the per-thread scratch holds (24 x 8-byte argument slots end at the result slot, 192). */
#define WASM_FUNCTYPE_MAX_PARAMS 24
extern int mono_wasm_jit_max_params;

/* V8's hard cap on a single function's PARAMS + declared locals, enforced at validation and raised as
 * "local count too large": kV8MaxWasmFunctionLocals, v8/src/wasm/wasm-limits.h:50, checked in
 * function-body-decoder-impl.h:1920. Not a self-imposed budget -- exceeding it is a CompileError from
 * WebAssembly.Module(), so the emitter must refuse the method instead of emitting bytes V8 will reject. */
#define WASM_MAX_FUNCTION_LOCALS 50000
typedef struct {
	WasmValtype params [WASM_FUNCTYPE_MAX_PARAMS];
	guint32     nparams;
	WasmValtype ret;        /* WASM_VOID for no return */
} WasmFuncType;


/*
 * One runtime helper the method body calls DIRECTLY, declared as a wasm function import.
 *
 * Without this a call to a C helper is `i32.const <table index>; call_indirect`, because under wasm a C
 * function pointer IS an indirect-function-table index, so the emitter naturally has an index rather than a
 * name. V8 lowers every call_indirect -- even one whose index is a compile-time constant -- to a bounds check,
 * a signature check, table-index arithmetic and `call *`; it does not fold a constant index into a direct
 * call. Measured: a 54-byte-IL MethodHandle stub emits 21 call_indirect, 12 of them to constant helper
 * indices, and the x86 for it contains exactly 21 `call *`.
 *
 * Declaring the helper as an import turns the site into `call <slot>` with none of that preamble. `name` is
 * the table index in decimal, under module name "h"; the instantiation side resolves it with
 * WebAssembly.Table.prototype.get, so no linker export and no fixed helper registry is needed.
 *
 * `type_idx` is an index into this module's type section -- reuse the same callee functype the call_indirect
 * already referenced.
 */
typedef struct {
	guint32 table_index;    /* C function pointer value == indirect-function-table index */
	guint32 type_idx;       /* functype index (T0=method, T1=entry, 2+k = extra_types [k]) */
	/* TRUE if this is a JITted METHOD's f-slot rather than a C helper or an AOT body, in which case the
	 * import is named "m<index>" instead of "<index>". The distinction is load-bearing, not cosmetic.
	 *
	 * A helper's table index is fixed for the life of the process, so binding it at instantiation is
	 * always correct. A method f-slot is NOT: until the callee's module is instantiated ON THIS WORKER
	 * the slot holds the jiterpreter's prefill, mono_jiterp_placeholder_jit_call -- a REAL, CALLABLE
	 * wasm function of type (i32,i32,i32,i32)->void. So an import of an un-instantiated f-slot does not
	 * fail to resolve; it binds successfully whenever the caller's expected type is that same very common
	 * shape, and every call to the callee then lands in the placeholder, whose body is `*thrown = 999` --
	 * i.e. it writes 999 through the caller's FOURTH ARGUMENT as a pointer and returns.
	 *
	 * That is silent heap corruption with no LinkError, no trap and no wrong-type diagnostic, and it is
	 * what the direct-import boot crash was. The "m" prefix is how the instantiation-side resolver tells
	 * the two cases apart so it can refuse the second. (The call_indirect path had the same hazard and
	 * fixed it separately in jit138 with the mono_wasm_jit_slot_live gate; see mini-wasm.c:1106.) */
	guint8  method;
} WasmFuncImport;


/* Name section for a batched module: methods at func nfimports..nfimports+n-1, thunks after them. */
void
wasm_module_append_name_section_multi (WasmBuf *out, const char *module_name, const char *const *names, guint32 n, guint32 nfimports);
void
wasm_module_append_name_section_twins (WasmBuf *out, const char *module_name, const char *const *names, guint32 n, guint32 nfimports,
                                       const guint8 *has_g);

/*
 * One member of a module framed by wasm_module_assemble.
 *
 * `f_body`/`e_body` arrive ALREADY RELOCATED: the caller has resolved every type index and every call
 * immediate against this module's final layout. That is the whole point -- a member's bytes are produced
 * once, by one compile, and can then be framed into any module with any other members for the cost of a
 * memcpy, instead of being re-compiled from IL because their indices were baked against the old layout.
 *
 * `types` is this member's type block, in the order it occupies the shared type section:
 *   types[0] = the method's own signature      (its funcidx's type)
 *   types[1] = the entry thunk's signature     ((i32,i32)->void)
 *   types[2..] = callee functypes the bodies reference by call_indirect / multi-value blocktype
 * so `ntypes >= 2` always. Member i's block starts at ti_base_i = sum of ntypes over j<i, and the caller
 * must have relocated against that same running sum.
 */
typedef struct {
	const WasmLocalGroup *locals;
	guint32               nlocal_groups;
	const WasmBuf        *f_body;
	const WasmBuf        *e_body;
	const WasmFuncType   *types;
	guint32               ntypes;
	guint32               nglobals;   /* module-defined i32 globals the member's bodies use (mutable, initial 0); numbered
	                                   * in member order after the imported ones (WASM_RELOC_GLOBAL) */
	const WasmBuf        *g_body;     /* MONO_WASM_JIT_CHA_DEP: the member's guarded twin G, or NULL. Same functype (types[0])
	                                   * and locals as f_body; private, after every thunk (see wasm_module_assemble) */
} WasmAsmMember;

/*
 * Frame N members into ONE module -- the only framer there is.
 *
 * Layout:
 *   types:   member blocks back to back, so member i occupies [ti_base_i .. ti_base_i + ntypes_i - 1].
 *   funcs:   the imports first (function imports take indices 0..nfimports-1 whatever the section order),
 *            then the N methods, then the N entry thunks -- so member i's method is nfimports + i -- then one
 *            guarded twin for each member with a g_body, in member order (nfimports + 2N + its rank among them).
 *   exports: the FIRST `nexport` members only -- "f"/"e" at nexport == 1, "f<i>"/"e<i>" above it,
 *            matching the two instantiate paths. Members at index >= nexport are SHADOWS: private
 *            duplicates of a callee's body, present so a caller can reach them with `call <funcidx>`
 *            instead of `call_indirect`. They are defined and callable inside the module and are
 *            deliberately unreachable from outside it, so they own no table slot and nothing can
 *            instantiate over them. Keying the naming on `nexport` rather than on `nmembers` is what
 *            lets a lone method keep its "f"/"e" names while carrying shadows.
 *
 * Nothing is patched afterwards and nothing is asserted about what the caller baked, because the caller
 * bakes nothing: every index a body needs arrived as a relocation.
 */
/* MONO_WASM_JIT_SP_ARG as the runtime read it (mini-wasm.c says what each mode means), for the two stub framers below.
 * Set once at startup, before any stub is framed. Non-zero: the functype handed to a framer ends in the frame-base
 * parameter. */
extern int wasm_sp_arg;

/* A lazy stub bank (MONO_WASM_JIT_LAZY_T1): k stubs of functype ft at table slots f_slots[], see wasm-encoder.c.
 * helper_idx = table indices of bind, scratch, interp, continue_unwind. */
void wasm_module_lazy_bank (const WasmFuncType *ft, const int *f_slots, guint32 k, const guint32 *helper_idx, WasmBuf *out);
/* plan typed-spindle C1: the shared slow path of a compact virtual call site (wasm-encoder-vslow.inc) */
void wasm_module_vslow (const WasmFuncType *ft, int retnorm, int f_slot, const guint32 *helper_idx, WasmBuf *out);

/* R460: the "wj.origin" section bytes the last wasm_module_assemble on this thread wrote (0 = none) */
extern __thread guint32 wasm_last_origin_section_len;

void wasm_module_assemble (
	const WasmAsmMember *members, guint32 nmembers, guint32 nexport,
	gboolean import_table,
	gboolean import_eh_tag, guint32 eh_type_idx,
	const WasmFuncImport *fimports, guint32 nfimports,
	WasmBuf *out);
/* ... and with IMAGE_N > 0 the image module (plan abstract-hatching-stearns G): it also defines table 1, IMAGE_N + 1
 * funcref entries, whose entry 1 + i is member i's method function (an active element segment); entry 0 stays null.
 * Needs IMPORT_TABLE (table 0 is the imported f.f). */
/* FALSE, and an empty OUT: there is no free piece of memory of the module's size. */
gboolean wasm_module_assemble_ex (
	const WasmAsmMember *members, guint32 nmembers, guint32 nexport,
	gboolean import_table,
	gboolean import_eh_tag, guint32 eh_type_idx,
	const WasmFuncImport *fimports, guint32 nfimports,
	guint32 image_n,
	WasmBuf *out);


/*
 * Append a custom "name" section (id 0) to an already-framed module so V8 prints real method
 * names in wasm stack traces instead of anonymous wasm-function[N]. Names func0 = the method
 * (`func0_name`) and func1 = "entry"; sets the module name to `module_name`. Cheap; only emit
 * when symbolication is wanted (gated by MONO_WASM_JIT_NAMES in the emitter).
 */
/* `nfimports` is the module's function-import count: the defined method/entry thunk are named at
 * nfimports+0 and nfimports+1, because imported functions occupy the lower indices. Passing 0 when the
 * module actually imports helpers names the imports and leaves the bodies anonymous to perf. */
void wasm_module_append_name_section (WasmBuf *out, const char *module_name, const char *func0_name, guint32 nfimports);

#endif /* __MONO_MINI_WASM_ENCODER_H__ */
