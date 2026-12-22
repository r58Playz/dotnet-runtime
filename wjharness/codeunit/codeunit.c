/*
 * codeunit CODE.bin OUT.wasm OUT.bin WORDS_CAP [NAMES] -- frames the saved bodies of a code image into one module.
 *
 * CODE.bin is what `codeimage.py pack` writes (mini-wasm-codeimage.inc: WjCiHdr, WjCiEnt, then one saved body each). Each of
 * those becomes a module of its own in every start, with this start's addresses written into it, so V8 compiles all of it
 * again. Here the bodies share one module, and a value that differs from one start to the next is LOADED, from a word of the
 * runtime's own (wj_cu_word: its address, which CODE.bin's header has, is fixed at link time) that binding a body fills. So the module's bytes
 * never change, and a browser that caches compiled wasm (Chromium: a compileStreaming () of a plain network response) has the
 * optimized code of the last start.
 *
 * A body has its words in a row: one for each of its symbols, in their order, then one for each hole that names a JITted
 * method or a slow-path stub: the table slot the call goes through. Calls keep going through the table, so a method can be
 * compiled again, replaced or left unbound like any other, and V8 still inlines across them (its speculative call_indirect
 * inlining asks only that the target is of the same instance).
 *
 * OUT.bin is CODE.bin with what the module holds taken out of each body that is in it, and what the runtime needs to bind,
 * install and symbolize it put in (wj_cu_use reads it). A body the tool cannot rewrite stays as it was.
 *
 * It is built with the runtime's encoder (codeunit.py), so holes, hints, call sites and their keys go through the same code
 * as in the JIT.
 */
#include "../enctest/shim.h"
#include "wasm-encoder.c"
#include <setjmp.h>

enum { CALL_VSLOW = 0x7f, MAX_TIER = 1 /* tier-2 bodies are regrouped as they run: they stay modules of their own */ };
typedef struct { const guint8 *p, *end; } R;
typedef struct { guint32 off, sym, delta; guint8 len, enc; } Hole;
typedef struct { guint32 off, index, inl; gint32 il; guint16 kind, tpool; const guint8 *callee; guint32 callee_len; WasmFuncType vft; guint32 retnorm; guint32 word; } Call;
typedef struct { guint32 len, nh, nr, nhint; guint8 *code; Hole *h; Call *r; guint32 *hint_off; guint8 *hint_val; } Src;
typedef struct {
	const guint8 *blob, *flags, *after_prefix, *after_bufs;   /* the saved body; its flags byte; where its assumptions end; what follows its code */
	guint32 bloblen, nsym, nparams, nextra, nglobals, word0, nwords, global0;
	int tier, eh_tpool, uses_eh;
	guint32 *types;
	WasmLocalGroup loc [8];   /* its four, then the tool's own temporaries */
	guint32 tmp [4], ntmp;    /* of i32, i64, f32, f64: 1 + the local, 0 for none yet */
	guint32 tmp2;
	Src s [3];                /* f, e, g */
	WasmBuf b [3], out [3];
	guint32 code_off [3], body_start [3];
	const char *no;
} Body;

static jmp_buf bad;
static const char *why;
static void fail (const char *w) { why = w; longjmp (bad, 1); }
static guint32 r8 (R *r) { if (r->p >= r->end) fail ("truncated"); return *r->p++; }
static guint32 rn (R *r) { guint32 v = 0, c; int s = 0; do { c = r8 (r); v |= (c & 0x7f) << s; s += 7; } while ((c & 0x80) && s < 35); return v; }
static gint32 rs (R *r) { guint32 v = rn (r); return (gint32) (v >> 1) ^ -(gint32) (v & 1); }
static const guint8 *rb (R *r, guint32 n) { const guint8 *p = r->p; if (n > (gsize) (r->end - p)) fail ("truncated"); r->p += n; return p; }
static void wn (WasmBuf *b, guint32 v) { wasm_uleb (b, v); }
static void ws (WasmBuf *b, gint32 v) { wasm_uleb (b, ((guint32) v << 1) ^ (guint32) (v >> 31)); }

/* References, skipped (cw_type, cw_ginst, cw_method). */
static void skip_type (R *r);
static void skip_ginst (R *r) { guint32 n = rn (r); while (n--) skip_type (r); }
static void
skip_type (R *r)
{
	guint32 t = r8 (r);
	if (t == 0x10) t = r8 (r);                                    /* byref */
	switch (t) {
	case 0x11: case 0x12: rn (r); rn (r); break;                  /* valuetype, class: image, token */
	case 0x15: rn (r); rn (r); skip_ginst (r); break;             /* generic instance */
	case 0x1d: case 0x0f: skip_type (r); break;                   /* szarray, pointer */
	default: break;
	}
}
static void
skip_method (R *r)
{
	switch (r8 (r)) {
	case 'S': skip_method (r); break;
	case 'I': skip_method (r); skip_ginst (r); skip_ginst (r); break;
	case 'M': rn (r); rn (r); break;
	default: fail ("method code");
	}
}

/* Function types, each once in the module. */
static WasmFuncType *types;
static guint32 ntypes, ctypes, *type_hash;
enum { TYPE_HASH = 1 << 16 };
static guint32
type_of (const WasmFuncType *t)
{
	guint32 h = 2166136261u, k;
	if (!type_hash) type_hash = calloc (TYPE_HASH, 4);
	for (k = 0; k < t->nparams; ++k) h = (h ^ (guint8) t->params [k]) * 16777619u;
	h = ((h ^ (guint8) t->ret) * 16777619u) & (TYPE_HASH - 1);
	for (; type_hash [h]; h = (h + 1) & (TYPE_HASH - 1)) {
		const WasmFuncType *o = &types [type_hash [h] - 1];
		if (o->nparams == t->nparams && o->ret == t->ret && !memcmp (o->params, t->params, sizeof (t->params [0]) * t->nparams))
			return type_hash [h] - 1;
	}
	if (ntypes == ctypes) types = realloc (types, sizeof (*types) * (ctypes = ctypes ? ctypes * 2 : 256));
	types [ntypes] = *t;
	return (type_hash [h] = ++ntypes) - 1;
}
static void
read_type (R *r, WasmFuncType *t)
{
	guint32 k;
	memset (t, 0, sizeof (*t));
	if ((t->nparams = rn (r)) > WASM_FUNCTYPE_MAX_PARAMS) fail ("function type");
	for (k = 0; k < t->nparams; ++k) t->params [k] = (WasmValtype) r8 (r);
	t->ret = (WasmValtype) r8 (r);
}

/* Imported functions: C and AOT bodies by table index, which is the same in every session of a build. */
static WasmFuncImport *imp;
static guint32 nimp, cimp, *imp_hash;
enum { IMP_HASH = 1 << 18 };
static guint32
import_of (guint32 table_index, guint32 type)
{
	guint32 h = (table_index * 2654435761u ^ type * 40503u) & (IMP_HASH - 1);
	if (!imp_hash) imp_hash = calloc (IMP_HASH, 4);
	for (; imp_hash [h]; h = (h + 1) & (IMP_HASH - 1))
		if (imp [imp_hash [h] - 1].table_index == table_index && imp [imp_hash [h] - 1].type_idx == type)
			return imp_hash [h] - 1;
	if (nimp == cimp) imp = realloc (imp, sizeof (*imp) * (cimp = cimp ? cimp * 2 : 1024));
	memset (&imp [nimp], 0, sizeof (*imp));
	imp [nimp].table_index = table_index;
	imp [nimp].type_idx = type;
	return (imp_hash [h] = ++nimp) - 1;
}

/* A saved buffer (cw_buf), with a padded zero where each session-specific number was: offsets are the recording's. */
static void
read_src (R *r, Src *s)
{
	guint32 k, at = 0, ncs, codelen;
	const guint8 *c;
	memset (s, 0, sizeof (*s));
	if (!(s->len = rn (r))) return;
	rn (r); rn (r); rn (r);
	ncs = rn (r);
	if (ncs > s->len || s->len > 1u << 26) fail ("buffer size");
	s->h = calloc (ncs + 1, sizeof (Hole)); s->nh = ncs;
	codelen = s->len;
	for (k = 0; k < ncs; ++k) {
		Hole *h = &s->h [k];
		h->off = at + rn (r); h->len = (guint8) r8 (r); h->enc = (guint8) r8 (r); h->sym = rn (r); h->delta = rn (r);
		at = h->off + h->len;
		if (at > s->len || !h->len) fail ("immediate");
		codelen -= h->len;
	}
	c = rb (r, codelen);
	s->code = malloc (s->len + 1);
	for (k = 0, at = 0; k <= ncs; ++k) {
		guint32 end = k < ncs ? s->h [k].off : s->len;
		memcpy (s->code + at, c, end - at); c += end - at; at = end;
		if (k < ncs) {
			memset (s->code + at, 0x80, s->h [k].len); at += s->h [k].len; s->code [at - 1] = 0;
		}
	}
	s->nr = rn (r);
	if (s->nr > s->len) fail ("holes");
	s->r = calloc (s->nr + 1, sizeof (Call));
	for (k = 0, at = 0; k < s->nr; ++k) {
		Call *e = &s->r [k];
		at += rn (r);
		e->off = at; e->kind = (guint16) rn (r); e->tpool = (guint16) rn (r); e->il = rs (r); e->inl = rn (r);
		rn (r); r8 (r);   /* the key, which is taken anew, and whether it counted itself */
		if (e->kind == WASM_RELOC_CALL) {
			const guint8 *p = r->p;
			guint32 n = rn (r);
			if (n) rb (r, n - 1);
			e->callee = p; e->callee_len = (guint32) (r->p - p);
		} else if (e->kind == CALL_VSLOW) {
			read_type (r, &e->vft); e->retnorm = rn (r);
		} else if (e->kind != WASM_RELOC_SELF)
			e->index = rn (r);
	}
	s->nhint = rn (r);
	if (s->nhint > s->len) fail ("hints");
	s->hint_off = calloc (s->nhint + 1, 4); s->hint_val = calloc (s->nhint + 1, 1);
	for (k = 0, at = 0; k < s->nhint; ++k) { at += rn (r); s->hint_off [k] = at; s->hint_val [k] = (guint8) r8 (r); }
}

static guint32 words_addr;
static guint32 word_addr (const Body *m, guint32 w) { return words_addr + 4 * (m->word0 + w); }

/* A temporary of type T (0-3: i32, i64, f32, f64), in a group of its own after the body's four. */
static guint32
temp (Body *m, int t, gboolean second)
{
	static const WasmValtype vt [4] = { WASM_I32, WASM_I64, WASM_F32, WASM_F64 };
	guint32 *slot = second ? &m->tmp2 : &m->tmp [t], idx = m->nparams, k;
	if (second && t) fail ("two temporaries");
	if (*slot) return *slot - 1;
	for (k = 0; k < 4 + m->ntmp; ++k) idx += m->loc [k].count;
	if (m->ntmp == 4) fail ("temporaries");
	m->loc [4 + m->ntmp].type = vt [t]; m->loc [4 + m->ntmp].count = 1; m->ntmp++;
	*slot = idx + 1;
	return idx;
}

/* A load of the word that has the number H stands for, on top of the stack. */
static void
load_word (WasmBuf *o, const Body *m, const Hole *h)
{
	if (h->sym >= m->nsym) fail ("symbol index");
	wasm_i32_const (o, 0);
	if (h->enc == WASM_CONST_I64) { wasm_op (o, WASM_OP_I64_LOAD32_U); wasm_memarg (o, 2, word_addr (m, h->sym)); }
	else { wasm_op (o, WASM_OP_I32_LOAD); wasm_memarg (o, 2, word_addr (m, h->sym)); }
	if (h->delta) {
		if (h->enc == WASM_CONST_I64) { wasm_i64_const (o, h->delta); wasm_op (o, WASM_OP_I64_ADD); }
		else { wasm_i32_const (o, (gint32) h->delta); wasm_op (o, WASM_OP_I32_ADD); }
	}
}

static void raw (WasmBuf *o, const guint8 *p, guint32 n) { wasm_bytes (o, p, n); }

/* S written again into O instruction by instruction, through the encoder: numbers become loads, holes stay holes. */
static void
rewrite (Body *m, const Src *s, WasmBuf *o)
{
	const guint8 *c = s->code, *end = c + s->len;
	guint32 ri = 0, hi = 0, ni = 0;
	R r = { c, end };
	wasm_buf_init_relocs (o);
#define AT ((guint32) (r.p - c))
#define HOLE_HERE(KIND_OK) (ri < s->nr && s->r [ri].off == AT && (KIND_OK))
#define TYPE_HOLE (s->r [ri].kind == WASM_RELOC_TYPE_U || s->r [ri].kind == WASM_RELOC_TYPE_S)
#define PUT_HOLE() do { const Call *q = &s->r [ri++]; wasm_site_set (o, (guint16) q->inl, q->il); \
	wasm_reloc (o, (WasmRelocKind) (q->kind == CALL_VSLOW ? WASM_RELOC_HELPER : q->kind), q->tpool, q->index, NULL); } while (0)
#define COPY_LEB() do { const guint8 *q_ = r.p; while (r8 (&r) & 0x80) ; raw (o, q_, (guint32) (r.p - q_)); } while (0)
#define NUMBER_HERE (ni < s->nh && s->h [ni].off == AT)
#define BLOCKTYPE() do { if (HOLE_HERE (TYPE_HOLE)) PUT_HOLE (); else COPY_LEB (); } while (0)
	while (r.p < end) {
		guint32 op;
		while (HOLE_HERE (!TYPE_HOLE && s->r [ri].kind != WASM_RELOC_GLOBAL))
			PUT_HOLE ();
		if (hi < s->nhint && s->hint_off [hi] == AT) {
			if (!o->hints) o->hints = g_new0 (WasmHints, 1);
			wasm_hint_at (o->hints, o->len, s->hint_val [hi++]);
		}
		op = r8 (&r);
		if (op >= 0x28 && op <= 0x3e) {                        /* a load or store */
			guint32 al = rn (&r);
			if (NUMBER_HERE) {
				const Hole *h = &s->h [ni++];
				guint32 delta = h->delta;
				Hole base = *h;
				static const signed char vt [] = { 0, 1, 2, 3, 0, 0, 1, 1, 1 };   /* 0x36.. : what the store takes */
				if (h->enc != WASM_CONST_MEMARG || rn (&r) != 0) fail ("access offset");
				base.enc = WASM_CONST_I32; base.delta = 0;
				if (op >= 0x36) {
					guint32 t = temp (m, vt [op - 0x36], FALSE);
					wasm_op (o, WASM_OP_LOCAL_SET); wasm_uleb (o, t);
					load_word (o, m, &base); wasm_op (o, WASM_OP_I32_ADD);
					wasm_op (o, WASM_OP_LOCAL_GET); wasm_uleb (o, t);
				} else {
					load_word (o, m, &base); wasm_op (o, WASM_OP_I32_ADD);
				}
				wasm_op (o, (WasmOpcode) op); wasm_memarg (o, al, delta);
			} else {
				guint32 off = rn (&r);
				wasm_op (o, (WasmOpcode) op); wasm_memarg (o, al, off);
			}
			continue;
		}
		if (op == 0xfe) {                                      /* atomics */
			guint32 sub = rn (&r), al, off;
			if (sub == 3) { wasm_op (o, (WasmOpcode) op); wasm_uleb (o, sub); wasm_u8 (o, (guint8) r8 (&r)); continue; }
			al = rn (&r);
			if (NUMBER_HERE) {
				Hole base = s->h [ni++];
				guint32 delta = base.delta, t = 0, t2 = 0;
				gboolean wide = sub == 0x02 || (sub >= 0x10 && ((sub - 0x10) % 7 == 1 || (sub - 0x10) % 7 >= 4));
				if (base.enc != WASM_CONST_MEMARG || rn (&r) != 0) fail ("access offset");
				base.enc = WASM_CONST_I32; base.delta = 0;
				if (sub < 0x10) fail ("atomic wait at a named address");
				if (sub >= 0x48) {                                 /* compare-exchange: two values above the address */
					if (wide) fail ("wide compare-exchange at a named address");
					t2 = temp (m, 0, TRUE); wasm_op (o, WASM_OP_LOCAL_SET); wasm_uleb (o, t2);
				}
				if (sub >= 0x17) { t = temp (m, wide ? 1 : 0, FALSE); wasm_op (o, WASM_OP_LOCAL_SET); wasm_uleb (o, t); }
				load_word (o, m, &base); wasm_op (o, WASM_OP_I32_ADD);
				if (sub >= 0x17) { wasm_op (o, WASM_OP_LOCAL_GET); wasm_uleb (o, t); }
				if (sub >= 0x48) { wasm_op (o, WASM_OP_LOCAL_GET); wasm_uleb (o, t2); }
				off = delta;
			} else
				off = rn (&r);
			wasm_op (o, (WasmOpcode) op); wasm_uleb (o, sub); wasm_memarg (o, al, off);
			continue;
		}
		if ((op == 0x41 || op == 0x42) && NUMBER_HERE) {       /* a constant */
			const Hole *h = &s->h [ni++];
			if (h->enc != (op == 0x41 ? WASM_CONST_I32 : WASM_CONST_I64)) fail ("constant's encoding");
			rb (&r, h->len);
			load_word (o, m, h);
			continue;
		}
		wasm_op (o, (WasmOpcode) op);
		switch (op) {
		case 0x00: case 0x01: case 0x05: case 0x0a: case 0x0b: case 0x0f: case 0x1a: case 0x1b: case 0xd1: break;
		case 0x02: case 0x03: case 0x04: BLOCKTYPE (); break;
		case 0x1f: {                                           /* try_table */
			guint32 n;
			BLOCKTYPE ();
			n = rn (&r); wasm_uleb (o, n);
			while (n--) { guint32 k = r8 (&r); wasm_u8 (o, (guint8) k); if (k < 2) COPY_LEB (); COPY_LEB (); }
			break;
		}
		case 0x0e: { guint32 n = rn (&r); wasm_uleb (o, n); for (n++; n--;) COPY_LEB (); break; }
		case 0x23: case 0x24: if (HOLE_HERE (s->r [ri].kind == WASM_RELOC_GLOBAL)) { PUT_HOLE (); break; } COPY_LEB (); break;
		case 0x08: case 0x0c: case 0x0d: case 0x20: case 0x21: case 0x22: case 0x3f: case 0x40: case 0x41: case 0x42: case 0xd0: case 0xd2:
			COPY_LEB (); break;
		case 0x1c: { guint32 n = rn (&r); wasm_uleb (o, n); while (n--) COPY_LEB (); break; }
		case 0x43: raw (o, rb (&r, 4), 4); break;
		case 0x44: raw (o, rb (&r, 8), 8); break;
		case 0xfc: {
			guint32 sub = rn (&r); wasm_uleb (o, sub);
			if (sub >= 8) { if (sub == 10) COPY_LEB (); else if (sub != 11) fail ("0xfc operator"); COPY_LEB (); }
			break;
		}
		default:
			if (op < 0x45 || op > 0xc4) fail ("operator");
		}
	}
	while (ri < s->nr) { if (s->r [ri].off != s->len) fail ("hole inside an instruction"); PUT_HOLE (); }
	if (ni != s->nh) fail ("number inside an instruction");
	if (hi != s->nhint) fail ("hint inside an instruction");
}

static void
read_body (Body *m, const guint8 *blob, guint32 len)
{
	R r = { blob, blob + len };
	guint32 k, n;
	WasmFuncType t;
	memset (m, 0, sizeof (*m));
	m->blob = blob; m->bloblen = len;
	if (memcmp (rb (&r, 4), "WIB2", 4)) fail ("format");
	for (n = rn (&r); n--;) { rb (&r, rn (&r)); rb (&r, 17); }
	m->nsym = rn (&r); rb (&r, rn (&r));
	skip_method (&r);
	m->tier = (int) r8 (&r);
	m->flags = r.p; k = r8 (&r); m->uses_eh = (k >> 1) & 1;
	memset (&t, 0, sizeof (t));
	if ((t.nparams = m->nparams = rn (&r)) > WASM_FUNCTYPE_MAX_PARAMS) fail ("parameters");
	for (k = 0; k < t.nparams; ++k) t.params [k] = (WasmValtype) r8 (&r);
	t.ret = (WasmValtype) r8 (&r);
	for (k = 0; k < 4; ++k) { m->loc [k].count = rn (&r); m->loc [k].type = (WasmValtype) r8 (&r); }
	m->nextra = rn (&r);
	if (m->nextra > 4096) fail ("types");
	m->types = calloc (m->nextra + 2, 4);
	m->types [0] = type_of (&t);
	memset (&t, 0, sizeof (t)); t.nparams = 2; t.params [0] = t.params [1] = WASM_I32; t.ret = WASM_VOID;
	m->types [1] = type_of (&t);
	for (k = 0; k < m->nextra; ++k) { read_type (&r, &t); m->types [2 + k] = type_of (&t); }
	m->eh_tpool = rs (&r);
	m->nglobals = rn (&r);
	rb (&r, rn (&r));
	m->after_prefix = r.p;
	for (k = 0; k < 3; ++k) read_src (&r, &m->s [k]);
	m->after_bufs = r.p;
	for (n = m->nsym, k = 0; k < 3; ++k)
		for (guint32 j = 0; j < m->s [k].nr; ++j) {
			Call *c = &m->s [k].r [j];
			if (c->tpool >= 2 + m->nextra) fail ("hole's type");
			if (c->kind == WASM_RELOC_CALL || c->kind == CALL_VSLOW) c->word = n++;
		}
	m->nwords = n;
}

static void
serialize (Body *m, guint32 member, guint32 nmembers, guint32 twin)
{
	int i;
	for (i = 0; i < 3; ++i) {
		const Src *s = &m->s [i];
		WasmRelocFix *fix = calloc (s->nr + 1, sizeof (WasmRelocFix));
		guint32 k;
		wasm_buf_init (&m->out [i]);
		if (s->nr != (m->b [i].relocs ? m->b [i].relocs->n : 0)) abort ();
		for (k = 0; k < s->nr; ++k) {
			const Call *c = &s->r [k];
			switch (c->kind) {
			case WASM_RELOC_HELPER: case WASM_RELOC_HELPER_CI: case WASM_RELOC_AOT:
				fix [k].form = WASM_FORM_IMPORT; fix [k].idx = import_of (c->index, m->types [c->tpool]); break;
			case WASM_RELOC_CALL: case CALL_VSLOW:
				fix [k].form = WASM_FORM_INDIRECT_MEM; fix [k].guard = word_addr (m, c->word); break;
			case WASM_RELOC_SELF: fix [k].form = WASM_FORM_LOCAL; fix [k].idx = nimp + member; break;
			case WASM_RELOC_AUX: fix [k].form = WASM_FORM_LOCAL; fix [k].idx = nimp + 2 * nmembers + twin; break;
			case WASM_RELOC_GLOBAL: fix [k].idx = WASM_IMPORTED_GLOBALS + m->global0 + c->index; break;
			default: break;   /* types; a computed index; the image's gate, which is 0 */
			}
		}
		if (s->len) wasm_body_serialize_types (&m->b [i], fix, 0, m->types, &m->out [i]);
		free (fix);
	}
}

static guint32 leb_len (guint32 v) { guint32 n = 1; while (v >>= 7) n++; return n; }
static void put_section (WasmBuf *out, guint8 id, WasmBuf *sec) { emit_section (out, id, sec); wasm_buf_free (sec); }

static void
write_sites (WasmBuf *o, const WasmSites *st)
{
	guint32 k, at = 0;
	wn (o, st ? st->n : 0);
	for (k = 0; st && k < st->n; ++k) { wn (o, st->off [k] - at); at = st->off [k]; ws (o, st->il [k]); wn (o, st->inl [k]); wn (o, st->kd [k]); }
}

static void *slurp (const char *p, gsize *n) { FILE *f = fopen (p, "rb"); char *b; long l; if (!f) { perror (p); exit (1); } fseek (f, 0, SEEK_END); l = ftell (f); rewind (f); b = malloc ((gsize) l + 1); if (fread (b, 1, (gsize) l, f) != (gsize) l) exit (1); b [l] = 0; fclose (f); *n = (gsize) l; return b; }
static void spill (const char *p, const void *d, gsize n) { FILE *f = fopen (p, "wb"); if (!f || fwrite (d, 1, n, f) != n || fclose (f)) { perror (p); exit (1); } }

typedef struct { guint64 key; guint32 off, len; } Ent;                              /* WjCiEnt */
typedef struct { char magic [8]; guint64 session; guint32 n, words; } Hdr;          /* WjCiHdr */

int
main (int argc, char **argv)
{
	gsize inlen, namelen = 0;
	guint8 *in;
	char *names = NULL, **name;
	Hdr *h;
	Ent *e;
	Body *b, **m;
	guint32 i, j, k, n = 0, g = 0, words = 0, cap, globals = 0, eh_type = 0, inst_type, nh = 0, chunk = 64;
	gboolean eh = FALSE;
	struct { const char *w; guint32 n; } refused [64] = { { 0 } };
	WasmBuf mod, sec;
	gsize nsites = 0;
	if (argc < 5) { fprintf (stderr, "codeunit CODE.bin OUT.wasm OUT.bin WORDS_CAP [NAMES]\n"); return 2; }
	in = slurp (argv [1], &inlen);
	cap = (guint32) strtoul (argv [4], NULL, 0);
	h = (Hdr *) in; e = (Ent *) (h + 1);
	if (inlen < sizeof (Hdr) || memcmp (h->magic, "WJCI0002", 8)) { fprintf (stderr, "%s: not a code image\n", argv [1]); return 1; }
	if (!(words_addr = h->words)) { fprintf (stderr, "%s: recorded by a build without room for a code unit's words\n", argv [1]); return 1; }
	b = calloc (h->n + 1, sizeof (Body)); m = calloc (h->n + 1, sizeof (Body *)); name = calloc (h->n + 1, sizeof (char *));
	if (argc > 5) { char *p = names = slurp (argv [5], &namelen); for (i = 0; i < h->n && *p; ++i) { name [i] = p; if (!(p = strchr (p, '\n'))) break; *p++ = 0; } }

	for (i = 0; i < h->n; ++i) {
		Body *x = &b [i];
		if (setjmp (bad)) { x->no = why; }
		else {
			read_body (x, in + e [i].off, e [i].len);
			if (x->tier > MAX_TIER) fail ("tier 2");
			if (x->nwords > cap || words > cap - x->nwords) fail ("no words left");
			x->word0 = words;
			for (k = 0; k < 3; ++k) { wasm_buf_init (&x->b [k]); rewrite (x, &x->s [k], &x->b [k]); }
			words += x->nwords; x->global0 = globals; globals += x->nglobals;
			m [n++] = x;
			if (x->uses_eh && !eh) { eh = TRUE; eh_type = x->types [x->eh_tpool >= 0 ? x->eh_tpool : 0]; }
		}
		if (x->no) { for (k = 0; refused [k].w && strcmp (refused [k].w, x->no); ++k) ; refused [k].w = x->no; refused [k].n++; }
	}
	if (!n) { fprintf (stderr, "nothing to frame\n"); return 1; }
	/* the imports first: their number is part of every function's */
	for (i = 0; i < n; ++i) for (k = 0; k < 3; ++k) for (j = 0; j < m [i]->s [k].nr; ++j) {
		const Call *c = &m [i]->s [k].r [j];
		if (c->kind == WASM_RELOC_HELPER || c->kind == WASM_RELOC_HELPER_CI || c->kind == WASM_RELOC_AOT) import_of (c->index, m [i]->types [c->tpool]);
	}
	{ WasmFuncType t = { { WASM_I32, WASM_I32, WASM_I32 }, 3, WASM_VOID }; inst_type = type_of (&t); }
	for (i = 0; i < n; ++i) serialize (m [i], i, n, m [i]->s [2].len ? g++ : 0);

	wasm_buf_init (&mod);
	wasm_bytes (&mod, (const guint8 *) "\0asm\1\0\0\0", 8);
	wasm_buf_init (&sec); wn (&sec, ntypes);
	for (i = 0; i < ntypes; ++i) emit_functype (&sec, types [i].params, types [i].nparams, types [i].ret);
	put_section (&mod, 1, &sec);
	emit_import_section (&mod, TRUE, eh, eh_type, imp, nimp);
	wasm_buf_init (&sec); wn (&sec, 2 * n + g + 1);
	for (i = 0; i < n; ++i) wn (&sec, m [i]->types [0]);
	for (i = 0; i < n; ++i) wn (&sec, m [i]->types [1]);
	for (i = 0; i < n; ++i) if (m [i]->s [2].len) wn (&sec, m [i]->types [0]);
	wn (&sec, inst_type);
	put_section (&mod, 3, &sec);
	if (globals) {
		wasm_buf_init (&sec); wn (&sec, globals);
		for (i = 0; i < globals; ++i) { wasm_u8 (&sec, WASM_I32); wasm_u8 (&sec, 1); wasm_i32_const (&sec, 0); wasm_op (&sec, WASM_OP_END); }
		put_section (&mod, 6, &sec);
	}
	/* `i` (k, e, f): member k's functions into table slots e and f of the thread that asks. The functions are not exported one by
	 * one: an instance would make a JS function of each, on every thread. */
	wasm_buf_init (&sec); wn (&sec, 1); wasm_name (&sec, "i"); wasm_u8 (&sec, 0); wn (&sec, nimp + 2 * n + g); put_section (&mod, 7, &sec);
	wasm_buf_init (&sec); wn (&sec, (n + chunk - 1) / chunk);
	for (i = 0; i < n; i += chunk) {   /* passive segments: f, e, f, e ... */
		guint32 c = n - i < chunk ? n - i : chunk;
		wn (&sec, 1); wasm_u8 (&sec, 0); wn (&sec, 2 * c);
		for (j = i; j < i + c; ++j) { wn (&sec, nimp + j); wn (&sec, nimp + n + j); }
	}
	put_section (&mod, 9, &sec);
	/* branch hints: offsets from the start of a function's locals; functions in increasing order */
	wasm_buf_init (&sec); wasm_name (&sec, "metadata.code.branch_hint");
	for (k = 0; k < 3; k += 2) for (i = 0; i < n; ++i) nh += m [i]->out [k].hints && m [i]->out [k].hints->n;
	wn (&sec, nh);
	for (k = 0; k < 3; k += 2) for (i = 0, j = 0; i < n; ++i) {
		const WasmHints *x = m [i]->out [k].hints;
		guint32 ld = 0, q, ng = 0;
		if (k && !m [i]->s [2].len) continue;
		for (q = 0; q < 8; ++q) if (m [i]->loc [q].count) { ng++; ld += leb_len (m [i]->loc [q].count) + 1; }
		ld += leb_len (ng);
		if (x && x->n) {
			wn (&sec, nimp + (k ? 2 * n + j : i)); wn (&sec, x->n);
			for (q = 0; q < x->n; ++q) { wn (&sec, ld + x->off [q]); wn (&sec, 1); wasm_u8 (&sec, x->val [q]); }
		}
		j++;
	}
	if (nh) put_section (&mod, 0, &sec); else wasm_buf_free (&sec);
	/* code: every f, every e, every twin, then `i` */
	{
		static const int order [3] = { 0, 1, 2 };
		static const WasmLocalGroup none [1] = { { WASM_I32, 0 } };
		WasmBuf code, in_;
		guint32 base, nchunk = (n + chunk - 1) / chunk;
		wasm_buf_init (&code); wn (&code, 2 * n + g + 1);
		for (k = 0; k < 3; ++k) for (i = 0; i < n; ++i) {
			const WasmBuf *x = &m [i]->out [order [k]];
			guint32 q, ng = 0, ld = 0, at;
			if (k == 2 && !m [i]->s [2].len) continue;
			if (k != 1) for (q = 0; q < 8; ++q) if (m [i]->loc [q].count) { ng++; ld += leb_len (m [i]->loc [q].count) + 1; }
			ld += leb_len (ng);
			at = code.len;
			emit_code_entry (&code, k == 1 ? none : m [i]->loc, k == 1 ? 1 : 8, x);
			m [i]->code_off [k] = at + leb_len (ld + x->len + 1);
			m [i]->body_start [k] = m [i]->code_off [k] + ld;
		}
		wasm_buf_init (&in_);
		for (i = 0; i < nchunk + 1; ++i) { wasm_op (&in_, WASM_OP_BLOCK); wasm_u8 (&in_, 0x40); }
		wasm_op (&in_, WASM_OP_LOCAL_GET); wn (&in_, 0); wasm_i32_const (&in_, 6); wasm_op (&in_, WASM_OP_I32_SHR_U);
		wasm_op (&in_, WASM_OP_BR_TABLE); wn (&in_, nchunk); for (i = 0; i <= nchunk; ++i) wn (&in_, i);
		for (i = 0; i < nchunk; ++i) {
			wasm_op (&in_, WASM_OP_END);
			for (j = 0; j < 2; ++j) {   /* f, then e: the entry is what a caller finds first */
				wasm_op (&in_, WASM_OP_LOCAL_GET); wn (&in_, j ? 1 : 2);
				wasm_op (&in_, WASM_OP_LOCAL_GET); wn (&in_, 0); wasm_i32_const (&in_, 63); wasm_op (&in_, WASM_OP_I32_AND); wasm_i32_const (&in_, 1); wasm_op (&in_, WASM_OP_I32_SHL);
				if (j) { wasm_i32_const (&in_, 1); wasm_op (&in_, WASM_OP_I32_OR); }
				wasm_i32_const (&in_, 1); wasm_u8 (&in_, 0xfc); wn (&in_, 12); wn (&in_, i); wn (&in_, 0);
			}
			wasm_op (&in_, WASM_OP_RETURN);
		}
		wasm_op (&in_, WASM_OP_END); wasm_op (&in_, WASM_OP_UNREACHABLE);
		emit_code_entry (&code, none, 1, &in_);
		base = mod.len + 1 + leb_len (code.len);
		for (i = 0; i < n; ++i) for (k = 0; k < 3; ++k) { m [i]->code_off [k] += base; m [i]->body_start [k] += base; }
		put_section (&mod, 10, &code);
	}
	if (names) {
		WasmBuf fn;
		char nm [600];
		wasm_buf_init (&fn); wn (&fn, 2 * n + g);
		for (k = 0; k < 3; ++k) for (i = 0, j = 0; i < n; ++i) {
			if (k == 2 && !m [i]->s [2].len) continue;
			snprintf (nm, sizeof (nm), k == 1 ? "(entry) %.500s" : k == 2 ? "%.500s [G]" : "%.500s", name [m [i] - b] ? name [m [i] - b] : "?");
			wn (&fn, nimp + (k == 0 ? i : k == 1 ? n + i : 2 * n + j)); wasm_name (&fn, nm); j++;
		}
		wasm_buf_init (&sec); wasm_name (&sec, "name"); wasm_u8 (&sec, 0); { WasmBuf q; wasm_buf_init (&q); wasm_name (&q, "wasmjit-unit"); wn (&sec, q.len); wasm_bytes (&sec, q.data, q.len); wasm_buf_free (&q); }
		wasm_u8 (&sec, 1); wn (&sec, fn.len); wasm_bytes (&sec, fn.data, fn.len); wasm_buf_free (&fn);
		put_section (&mod, 0, &sec);
	}
	/* the index: the file's bodies, those in the module without their code */
	{
		WasmBuf o;
		Ent *ne = calloc (h->n + 1, sizeof (Ent));
		Hdr nhdr = *h;
		guint32 hd [6] = { words_addr, words, n, g, mod.len, 0 }, hash = 2166136261u;   /* WjCuHdr */
		for (k = 0; k < mod.len; ++k) hash = (hash ^ mod.data [k]) * 16777619u;
		hd [5] = hash;
		/* what the runtime tells the module by: the page fetches it apart from this file */
		wasm_buf_init (&sec); wasm_name (&sec, "wjcu"); wasm_bytes (&sec, (guint8 *) &hash, 4); put_section (&mod, 0, &sec);
		spill (argv [2], mod.data, mod.len);
		memcpy (nhdr.magic, "WJCU0001", 8);
		wasm_buf_init (&o);
		wasm_bytes (&o, (guint8 *) &nhdr, sizeof (nhdr));
		wasm_bytes (&o, (guint8 *) ne, sizeof (Ent) * h->n);
		wasm_bytes (&o, (guint8 *) hd, sizeof (hd));
		for (i = 0; i < n; ++i) {   /* WjCuMember */
			const Body *x = m [i];
			gboolean tw = x->s [2].len != 0;
			guint32 v [5] = { x->word0, x->code_off [0], x->body_start [0], tw ? x->code_off [2] : 0, tw ? x->body_start [2] : 0 };
			wasm_bytes (&o, (guint8 *) v, sizeof (v));
		}
		for (i = 0, k = 0; i < h->n; ++i) {
			Body *x = &b [i];
			guint32 at = o.len, q;
			ne [i].key = e [i].key; ne [i].off = at;
			if (x->no) wasm_bytes (&o, in + e [i].off, e [i].len);
			else {
				guint32 ncall = 0;
				wasm_bytes (&o, x->blob, (guint32) (x->after_prefix - x->blob));
				o.data [at + (guint32) (x->flags - x->blob)] |= 0x80;
				wn (&o, k);
				for (j = 0; j < 3; ++j) for (q = 0; q < x->s [j].nr; ++q) ncall += x->s [j].r [q].kind == WASM_RELOC_CALL || x->s [j].r [q].kind == CALL_VSLOW;
				wn (&o, ncall);
				for (j = 0; j < 3; ++j) for (q = 0; q < x->s [j].nr; ++q) {
					const Call *c = &x->s [j].r [q];
					if (c->kind == WASM_RELOC_CALL) { wn (&o, 1 + c->tpool); wasm_bytes (&o, c->callee, c->callee_len); }
					else if (c->kind == CALL_VSLOW) { guint32 z; wn (&o, 0); wn (&o, c->vft.nparams); for (z = 0; z < c->vft.nparams; ++z) wasm_u8 (&o, (guint8) c->vft.params [z]); wasm_u8 (&o, (guint8) c->vft.ret); wn (&o, c->retnorm); }
				}
				write_sites (&o, x->out [0].sites); write_sites (&o, x->s [2].len ? x->out [2].sites : NULL);
				nsites += x->out [0].sites ? x->out [0].sites->n : 0;
				wasm_bytes (&o, x->after_bufs, (guint32) (x->blob + x->bloblen - x->after_bufs));   /* inlinees; the edges, unread */
				k++;
			}
			ne [i].len = o.len - at;
		}
		memcpy (o.data + sizeof (nhdr), ne, sizeof (Ent) * h->n);
		spill (argv [3], o.data, o.len);
		printf ("%s: %u bodies, %u twins, %u types, %u imports, %u globals, %u hinted functions, %zu call sites, %u of %u words, %.2f MB; %s: %.2f MB\n",
			argv [2], n, g, ntypes, nimp, globals, nh, nsites, words, cap, mod.len / 1e6, argv [3], o.len / 1e6);
	}
	for (k = 0; refused [k].w; ++k) printf ("  left out: %s %u\n", refused [k].w, refused [k].n);
	return 0;
}
