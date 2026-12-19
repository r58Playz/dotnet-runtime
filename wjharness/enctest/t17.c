/* t17: guarded twins (MONO_WASM_JIT_CHA_DEP, WasmAsmMember.g_body, WASM_RELOC_AUX). Frames three members -- a twin with
 * one module-defined global, none, a twin with an (i64, f64) -> f64 signature -- into t17.wasm, with the AUX holes resolved
 * the way wj_asm_resolve_body does (nfimports + 2N + the twin's rank) and the twins' names appended. t17.mjs validates
 * and EXECUTES it: each body hands its activation to its own twin by `return_call` with its arguments, a twin shares its
 * member's globals, no twin is exported, the name section names each twin "<name> [G]" at its index, and the branch
 * hint section lists functions in increasing index order with the twin's hints at the twin's index. */
#include "shim.h"
#include "wasm-encoder.h"
#include <stdio.h>
#include <string.h>

static void
gop (WasmBuf *b, guint8 op, guint32 g)
{
	wasm_op (b, op);
	wasm_reloc (b, WASM_RELOC_GLOBAL, 0, g, NULL);
}

static void
resolve (const WasmBuf *b, WasmRelocFix *fix, guint32 gbase, guint32 gfunc)
{
	guint32 k;
	for (k = 0; b->relocs && k < b->relocs->n; ++k) {
		memset (&fix [k], 0, sizeof (fix [k]));
		if (b->relocs->r [k].kind == WASM_RELOC_GLOBAL)
			fix [k].idx = WASM_IMPORTED_GLOBALS + gbase + b->relocs->r [k].table_index;
		else if (b->relocs->r [k].kind == WASM_RELOC_AUX) {
			fix [k].form = WASM_FORM_LOCAL;
			fix [k].idx = gfunc;
		}
	}
}

int main (void) {
	WasmFuncType t0 [2], t2 [2];
	WasmLocalGroup groups [4];
	WasmBuf src [3], gsrc [3], ser [3], gser [3], e [3], out;
	WasmAsmMember m [3];
	WasmRelocFix fix [16];
	const guint32 ng [3] = { 1, 0, 0 };
	const guint8 has_g [3] = { 1, 0, 1 };
	const char *names [3] = { "m0", "m1", "m2" };
	guint32 gbase = 0, rank = 0;
	FILE *f;
	int i, j;
	memset (t0, 0, sizeof (t0)); memset (t2, 0, sizeof (t2)); memset (groups, 0, sizeof (groups)); memset (m, 0, sizeof (m));
	for (j = 0; j < 4; ++j) { groups [j].type = WASM_I32; groups [j].count = 0; }
	t0 [0].nparams = 1; t0 [0].params [0] = WASM_I32; t0 [0].ret = WASM_I32;
	t0 [1].nparams = 2; t0 [1].params [0] = WASM_I32; t0 [1].params [1] = WASM_I32; t0 [1].ret = WASM_VOID;
	t2 [0].nparams = 2; t2 [0].params [0] = WASM_I64; t2 [0].params [1] = WASM_F64; t2 [0].ret = WASM_F64;
	t2 [1] = t0 [1];

	for (i = 0; i < 3; ++i) {
		wasm_buf_init (&src [i]); wasm_buf_init_relocs (&src [i]);
		wasm_buf_init (&gsrc [i]); wasm_buf_init_relocs (&gsrc [i]);
	}
	/* 0, U: if (x >= 100) [hinted unlikely] return_call G (x); g0 += x; return g0 */
	wasm_op_local (&src [0], WASM_OP_LOCAL_GET, 0); wasm_i32_const (&src [0], 100); wasm_op (&src [0], WASM_OP_I32_GE_S);
	wasm_hint (&src [0], 0);
	wasm_op (&src [0], WASM_OP_IF); wasm_u8 (&src [0], 0x40);
		wasm_op_local (&src [0], WASM_OP_LOCAL_GET, 0);
		wasm_reloc (&src [0], WASM_RELOC_AUX, 0, 0, NULL);
	wasm_op (&src [0], WASM_OP_END);
	gop (&src [0], WASM_OP_GLOBAL_GET, 0); wasm_op_local (&src [0], WASM_OP_LOCAL_GET, 0); wasm_op (&src [0], WASM_OP_I32_ADD);
	gop (&src [0], WASM_OP_GLOBAL_SET, 0);
	gop (&src [0], WASM_OP_GLOBAL_GET, 0);
	/* 0, G: block { br_if 0 (x == 0) [hinted likely] }; g0 += 1000; return g0 + x */
	wasm_op (&gsrc [0], WASM_OP_BLOCK); wasm_u8 (&gsrc [0], 0x40);
		wasm_op_local (&gsrc [0], WASM_OP_LOCAL_GET, 0); wasm_u8 (&gsrc [0], 0x45); /* i32.eqz */
		wasm_hint (&gsrc [0], 1);
		wasm_op (&gsrc [0], WASM_OP_BR_IF); wasm_uleb (&gsrc [0], 0);
	wasm_op (&gsrc [0], WASM_OP_END);
	gop (&gsrc [0], WASM_OP_GLOBAL_GET, 0); wasm_i32_const (&gsrc [0], 1000); wasm_op (&gsrc [0], WASM_OP_I32_ADD);
	gop (&gsrc [0], WASM_OP_GLOBAL_SET, 0);
	gop (&gsrc [0], WASM_OP_GLOBAL_GET, 0); wasm_op_local (&gsrc [0], WASM_OP_LOCAL_GET, 0); wasm_op (&gsrc [0], WASM_OP_I32_ADD);
	/* 1: no twin: x * 2 */
	wasm_op_local (&src [1], WASM_OP_LOCAL_GET, 0); wasm_i32_const (&src [1], 2); wasm_u8 (&src [1], 0x6c);
	/* 2, U: if (x > 0) return_call G (x, y); return f64 (x) + y */
	wasm_op_local (&src [2], WASM_OP_LOCAL_GET, 0); wasm_op (&src [2], WASM_OP_I64_CONST); wasm_sleb (&src [2], 0);
	wasm_op (&src [2], WASM_OP_I64_GT_S);
	wasm_op (&src [2], WASM_OP_IF); wasm_u8 (&src [2], 0x40);
		wasm_op_local (&src [2], WASM_OP_LOCAL_GET, 0); wasm_op_local (&src [2], WASM_OP_LOCAL_GET, 1);
		wasm_reloc (&src [2], WASM_RELOC_AUX, 0, 0, NULL);
	wasm_op (&src [2], WASM_OP_END);
	wasm_op_local (&src [2], WASM_OP_LOCAL_GET, 0); wasm_u8 (&src [2], 0xB9); /* f64.convert_i64_s */
	wasm_op_local (&src [2], WASM_OP_LOCAL_GET, 1); wasm_u8 (&src [2], 0xA0); /* f64.add */
	/* 2, G: return y - f64 (x) */
	wasm_op_local (&gsrc [2], WASM_OP_LOCAL_GET, 1);
	wasm_op_local (&gsrc [2], WASM_OP_LOCAL_GET, 0); wasm_u8 (&gsrc [2], 0xB9);
	wasm_u8 (&gsrc [2], 0xA1); /* f64.sub */

	for (i = 0; i < 3; ++i) {
		guint32 gfunc = 3 * 2 + rank;
		resolve (&src [i], fix, gbase, gfunc);
		wasm_buf_init (&ser [i]);
		wasm_body_serialize (&src [i], fix, 0, &ser [i]);
		resolve (&gsrc [i], fix, gbase, gfunc);
		wasm_buf_init (&gser [i]);
		wasm_body_serialize (&gsrc [i], fix, 0, &gser [i]);
		gbase += ng [i];
		rank += has_g [i];
		wasm_buf_init (&e [i]); wasm_op (&e [i], WASM_OP_NOP);
		m [i].locals = groups; m [i].nlocal_groups = 4; m [i].f_body = &ser [i]; m [i].e_body = &e [i];
		m [i].types = i == 2 ? t2 : t0; m [i].ntypes = 2; m [i].nglobals = ng [i];
		m [i].g_body = has_g [i] ? &gser [i] : NULL;
	}
	wasm_buf_init (&out);
	wasm_module_assemble (m, 3, 3, FALSE, FALSE, 0, NULL, 0, &out);
	wasm_module_append_name_section_twins (&out, "t17", names, 3, 0, has_g);
	f = fopen ("t17.wasm", "wb"); fwrite (out.data, 1, out.len, f); fclose (f);
	wasm_buf_free (&out);
	for (i = 0; i < 3; ++i) {
		wasm_buf_free (&src [i]); wasm_buf_free (&ser [i]); wasm_buf_free (&gsrc [i]); wasm_buf_free (&gser [i]);
		wasm_buf_free (&e [i]);
	}
	printf ("t17: guarded twins framed (3 members, twins for 0 and 2)\n");
	return 0;
}
