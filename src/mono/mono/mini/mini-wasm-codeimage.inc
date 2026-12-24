/*
 * mini-wasm-codeimage.inc: which of a compiled body's immediates belong to this session (MONO_WASM_JIT_CODE_IMAGE).
 *
 * A stored body (WjBody) is instruction bytes with holes for calls and types. Everything else is written into the bytes,
 * and part of it is true in this session only: addresses of classes, vtables, methods, static fields, literals and
 * per-site cells, and the ids the runtime hands out. To save a body, each of those needs a name that can be looked up again.
 *
 * The front end and the emitter name them while they compile (WJ_SYM, WJ_SYM_INS, wj_sym below) and the encoder logs
 * every immediate that has a name (WasmConsts). Naming changes no code. An immediate that lies in the heap and was not
 * named is logged too, as kind 0: a body with one must not be saved. A small id nobody named cannot be told from an
 * ordinary number here; comparing the bytes of two sessions is what finds those.
 *
 * MONO_WASM_JIT_CODE_IMAGE & 1 prints a record per body of a shipped assembly (wj_ci_record) for that comparison, & 2 of every
 * method; & 4 prints the saved body, which wjharness/ledger/codeimage.py packs into a file. & 8 says that this process is a build's and
 * runs no game (WJ_AHEAD, interp-prebuild.inc). MONO_WASM_JIT_CODE_IMAGE_FILE names such a file, whose bodies are used in place of a compile (mono_wasm_jit_ci_bind).
 */
#ifdef HOST_BROWSER
#include <mono/metadata/tokentype.h>
#include <mono/metadata/reflection-internals.h>
extern unsigned char __heap_base;
extern size_t emscripten_get_heap_size (void);
extern gint32 *mono_wasm_jit_word_alloc (void);

int mono_wasm_jit_code_image;                /* MONO_WASM_JIT_CODE_IMAGE: see the top of this file */
static gint32 wj_ci_bodies, wj_ci_unnamed_bodies, wj_ci_lost, wj_ci_saved;
extern gpointer mono_wasm_jit_scratch (void);
extern int mono_wasm_jit_first_table_slot (void);
extern guint32 mono_wasm_jit_vcall_pic_site_id (gpointer ic);
extern int mono_wasm_jit_vcall_pic_stride (void);
extern int mono_wasm_jit_delegate_pic_stride (void);
gboolean mono_wasm_jit_ci_bind (MonoMethod *method, MonoWasmJitResult *out, gboolean only);

typedef struct { guint32 base, size; guint16 kind; gconstpointer sym; } WjSym;
typedef struct { gpointer ins; guint32 val; guint16 kind; gconstpointer sym; } WjSymIns;
typedef struct { guint8 kind; gconstpointer sym; gint64 val; } WjAssume;
typedef struct {
	MonoCompile *cfg;
	WjSym     *v;
	guint32    n, cap;
	WjSymIns  *in;       /* instructions with a small run-specific immediate (an interface id) */
	guint32    nin, cin;
	WjSymIns  *st;       /* stand-ins (mono_wasm_jit_stand_in) */
	guint32    nst, cst;
	WjAssume  *as;
	guint32    nas, cas;
} WjSymTab;

/* The k-th stand-in of a compile is this + k * the step; what a pass adds to it (a field's place in a struct) stays below the step. */
#define WJ_STAND_IN_BASE 0x7c5a2000u
#define WJ_STAND_IN_STEP 0x2000u
#define WJ_STAND_IN_MAX  1024

static const char *
wj_sym_kind_name (int k)
{
	static const char * const nm [] = { "UNNAMED", "plain", "imethod", "statics", "literal", "signature", "word", "ic-virtual",
		"ic-aot", "ic-delegate", "eh-table", "vslow", "site-id", "site-vpic", "site-dpic", "fslot", "iid-byte", "iid-bit", "iid",
		"rgctx", "method-hash", "s2-count", "handle", "osr", "ptr", "cha", "wrapper",
		"cha-own", "dep-word", "retired", "thread-static", "tls-array", "tls-offset" };
	static char other [32];
	if (k >= 0 && k < (int) G_N_ELEMENTS (nm))
		return nm [k];
	g_snprintf (other, sizeof (other), "patch-%d", k - WJ_SYM_PATCH);
	return other;
}

void
mono_wasm_jit_syms_begin (MonoCompile *cfg)
{
	WjSymTab *t;
	if (G_LIKELY (!mono_wasm_jit_code_image))
		return;
	if (emscripten_get_heap_size () > WJ_STAND_IN_BASE)   /* a stand-in would look like an address: this body is not recorded */
		return;
	t = (WjSymTab *) mono_mempool_alloc0 (cfg->mempool, sizeof (WjSymTab));
	t->cfg = cfg;
	cfg->wasm_jit_syms = t;
}

/* [p, p + size) is `sym`, of kind `kind` (WjSymKind). */
void
mono_wasm_jit_sym (MonoCompile *cfg, gconstpointer p, guint32 size, int kind, gconstpointer sym)
{
	WjSymTab *t = (WjSymTab *) cfg->wasm_jit_syms;
	guint32 b = (guint32) (gsize) p, k;
	if (!t || !p)
		return;
	for (k = t->n; k-- > 0;)
		if (t->v [k].base == b && t->v [k].size == size && t->v [k].kind == kind)
			return;
	if (t->n == t->cap) {
		guint32 cap = t->cap ? t->cap * 2 : 32;
		WjSym *v = (WjSym *) mono_mempool_alloc (cfg->mempool, sizeof (WjSym) * cap);
		if (t->n)
			memcpy (v, t->v, sizeof (WjSym) * t->n);
		t->v = v;
		t->cap = cap;
	}
	t->v [t->n].base = b;
	t->v [t->n].size = size ? size : 1;
	t->v [t->n].kind = (guint16) kind;
	t->v [t->n].sym = sym;
	t->n++;
}

void
mono_wasm_jit_assume (MonoCompile *cfg, int kind, gconstpointer sym, gint64 val)
{
	WjSymTab *t = (WjSymTab *) cfg->wasm_jit_syms;
	guint32 k;
	if (!t || !sym)
		return;
	if (kind == WJ_ASSUME_INIT) {   /* only a class that was still to be initialized can be found otherwise */
		if (WJ_AHEAD (cfg))
			return;
		MonoVTable *vt = m_class_get_runtime_vtable ((MonoClass *) sym);
		if (!m_class_has_cctor ((MonoClass *) sym) || !vt || !vt->initialized)
			return;
	}
	for (k = 0; k < t->nas; ++k)
		if (t->as [k].sym == sym && t->as [k].kind == kind)
			return;
	if (t->nas == t->cas) {
		guint32 cap = t->cas ? t->cas * 2 : 16;
		WjAssume *v = (WjAssume *) mono_mempool_alloc (cfg->mempool, sizeof (WjAssume) * cap);
		if (t->nas)
			memcpy (v, t->as, sizeof (WjAssume) * t->nas);
		t->as = v;
		t->cas = cap;
	}
	t->as [t->nas].kind = (guint8) kind;
	t->as [t->nas].sym = sym;
	t->as [t->nas++].val = val;
}

/* INS writes the run-specific small number VAL. */
void
mono_wasm_jit_sym_ins (MonoCompile *cfg, MonoInst *ins, guint32 val, int kind, gconstpointer sym)
{
	WjSymTab *t = (WjSymTab *) cfg->wasm_jit_syms;
	if (!t)
		return;
	if (t->nin == t->cin) {
		guint32 cap = t->cin ? t->cin * 2 : 16;
		WjSymIns *v = (WjSymIns *) mono_mempool_alloc (cfg->mempool, sizeof (WjSymIns) * cap);
		if (t->nin)
			memcpy (v, t->in, sizeof (WjSymIns) * t->nin);
		t->in = v;
		t->cin = cap;
	}
	t->in [t->nin].ins = ins;
	t->in [t->nin].val = val;
	t->in [t->nin].kind = (guint16) kind;
	t->in [t->nin].sym = sym;
	t->nin++;
}

/* A number that no address and hardly an integer of the program is, to be compiled in place of VAL: whatever becomes of it (added to a load's
 * offset, copied with it), the encoder finds it in the immediate it ends in and writes VAL there (wj_sym_find). */
guint32
mono_wasm_jit_stand_in (MonoCompile *cfg, guint32 val, int kind, gconstpointer sym)
{
	WjSymTab *t = (WjSymTab *) cfg->wasm_jit_syms;
	guint32 k;
	for (k = 0; k < t->nst; ++k)
		if (t->st [k].sym == sym && t->st [k].kind == kind)
			return WJ_STAND_IN_BASE + k * WJ_STAND_IN_STEP;
	g_assert (t->nst < WJ_STAND_IN_MAX);   /* of thread-static fields in one method */
	if (t->nst == t->cst) {
		guint32 cap = t->cst ? t->cst * 2 : 16;
		WjSymIns *v = (WjSymIns *) mono_mempool_alloc0 (cfg->mempool, sizeof (WjSymIns) * cap);
		if (t->nst)
			memcpy (v, t->st, sizeof (WjSymIns) * t->nst);
		t->st = v;
		t->cst = cap;
	}
	t->st [t->nst].val = val;
	t->st [t->nst].kind = (guint16) kind;
	t->st [t->nst].sym = sym;
	return WJ_STAND_IN_BASE + t->nst++ * WJ_STAND_IN_STEP;
}

/* The emitter is about to write INS. */
static void
wj_sym_at_ins (WasmBuf *b, MonoCompile *cfg, MonoInst *ins)
{
	WjSymTab *t = (WjSymTab *) cfg->wasm_jit_syms;
	guint32 k;
	b->consts->op = (guint16) ins->opcode;
	for (k = 0; k < t->nin; ++k)
		if (t->in [k].ins == ins)
			wasm_const_name (b, t->in [k].kind, (gpointer) t->in [k].sym, t->in [k].val, 0);
}

/* WasmConsts.find: a named range, else a process-wide word, else -- in the heap -- unnamed. */
static gboolean
wj_sym_find (gpointer ctx, WasmConst *c)
{
	WjSymTab *t = (WjSymTab *) ctx;
	WjLitNote *ln;
	guint32 v = c->val, k;
	const WjSym *hit = NULL, *origin = NULL;
	int ck;

	if (v - WJ_STAND_IN_BASE < t->nst * WJ_STAND_IN_STEP) {
		const WjSymIns *s = &t->st [(v - WJ_STAND_IN_BASE) / WJ_STAND_IN_STEP];
		c->kind = s->kind;
		c->sym = (gpointer) s->sym;
		c->delta = (v - WJ_STAND_IN_BASE) % WJ_STAND_IN_STEP;
		c->val = s->val + c->delta;
		return TRUE;
	}
	if (v < (guint32) (gsize) &__heap_base || v >= (guint32) emscripten_get_heap_size ())
		return FALSE;
	for (k = t->n; k-- > 0;) {
		const WjSym *s = &t->v [k];
		if (v - s->base >= s->size)
			continue;
		if (s->kind == WJ_SYM_NONE) {
			origin = s;
			continue;
		}
		if (hit && (hit->kind == WJ_SYM_PLAIN) != (s->kind == WJ_SYM_PLAIN)) {
			hit = NULL;   /* an integer of the program equals an address: neither reading is safe */
			goto unnamed;
		}
		if (!hit || s->size < hit->size)
			hit = s;
	}
	if (hit) {
		if (hit->kind == WJ_SYM_PLAIN)
			return FALSE;
		c->kind = hit->kind;
		c->sym = (gpointer) hit->sym;
		c->delta = v - hit->base;
		return TRUE;
	}
	for (ln = (WjLitNote *) t->cfg->wasm_jit_literals; ln; ln = ln->next)
		if ((guint32) (gsize) ln->slot == v) {
			c->kind = WJ_SYM_LITERAL;
			c->sym = ln->slot;
			return TRUE;
		}
	for (ck = 0; ck < (int) G_N_ELEMENTS (wj_word_chunks) && wj_word_chunks [ck]; ++ck)
		if (v - (guint32) (gsize) wj_word_chunks [ck] < WJ_WORD_CHUNK * sizeof (gint32)) {
			c->kind = WJ_SYM_WORD;
			c->sym = (gpointer) (gsize) v;
			return TRUE;
		}
unnamed:
	c->kind = WJ_SYM_NONE;
	c->sym = (gpointer) (origin ? origin->sym : NULL);
	c->delta = (guint32) wj_emit_line;
	return TRUE;
}

static void
wj_syms_attach (WasmBuf *b, MonoCompile *cfg)
{
	if (G_LIKELY (!cfg->wasm_jit_syms))
		return;
	b->consts = g_new0 (WasmConsts, 1);
	b->consts->find = wj_sym_find;
	b->consts->ctx = cfg->wasm_jit_syms;
	if (cfg->wasm_jit_caller_imethod)
		mono_wasm_jit_sym (cfg, cfg->wasm_jit_caller_imethod, 4, WJ_SYM_IMETHOD, cfg->method);   /* 4: polls pass it with flag bits */
	mono_wasm_jit_sym (cfg, cfg->method, 1, WJ_SYM_METHOD, cfg->method);
}

/* What a symbol is, in words that mean the same in another session. */
static char *
wj_sym_describe (const WasmConst *c)
{
	switch (c->kind) {
	case WJ_SYM_NONE:
		return c->sym ? g_strdup ((const char *) c->sym) : g_strdup_printf ("emitter:%u", c->delta);
	case WJ_SYM_IMETHOD: case WJ_SYM_PATCH + MONO_PATCH_INFO_METHOD: case WJ_SYM_PATCH + MONO_PATCH_INFO_METHODCONST:
	case WJ_SYM_METHOD_HASH: case WJ_SYM_IC_VIRTUAL: case WJ_SYM_CHA: case WJ_SYM_CHA_OWN: case WJ_SYM_WRAPPER: case WJ_SYM_PATCH + MONO_PATCH_INFO_METHOD_RGCTX:
		return c->sym ? mono_method_get_full_name ((MonoMethod *) c->sym) : NULL;
	case WJ_SYM_PATCH + MONO_PATCH_INFO_VTABLE:
		return mono_type_get_full_name (((MonoVTable *) c->sym)->klass);
	case WJ_SYM_PATCH + MONO_PATCH_INFO_CLASS: case WJ_SYM_STATICS: case WJ_SYM_IID: case WJ_SYM_IID_BYTE: case WJ_SYM_IID_BIT:
		return mono_type_get_full_name ((MonoClass *) c->sym);
	case WJ_SYM_SPECIAL_STATIC: case WJ_SYM_TLS_ARRAY: case WJ_SYM_TLS_OFFSET:
	case WJ_SYM_PATCH + MONO_PATCH_INFO_FIELD: case WJ_SYM_PATCH + MONO_PATCH_INFO_SFLDA:
		return mono_field_full_name ((MonoClassField *) c->sym);
	default:
		return NULL;
	}
}

static void
wj_ci_print_buf (GString *s, const char *what, const WasmBuf *b)
{
	const WasmConsts *cs = b->consts;
	gchar *b64;
	guint32 k;
	if (!b->len)
		return;
	b64 = (gchar *) g_malloc (b->len / 3 * 4 + 8);
	wj_base64 (b64, b->data, b->len);
	g_string_append_printf (s, "\t%s\t%s\t", what, b64);
	g_free (b64);
	for (k = 0; cs && k < cs->n; ++k) {
		const WasmConst *c = &cs->v [k];
		char *d = wj_sym_describe (c), *p;
		for (p = d; p && *p; ++p)
			if (*p == '\t' || *p == ';' || *p == '\n')
				*p = '_';
		g_string_append_printf (s, "%u,%u,%u,%s,%u,%u,%s,%s;", c->off, c->len, c->enc, wj_sym_kind_name (c->kind), c->val, c->delta,
			c->op ? wj_opname (c->op) : "-", d ? d : "");
		g_free (d);
	}
	g_string_append_c (s, '\t');
	for (k = 0; b->relocs && k < b->relocs->n; ++k) {
		const WasmReloc *r = &b->relocs->r [k];
		g_string_append_printf (s, "%u,%u,%u,%u;", r->off, r->kind, r->tpool, r->table_index);
	}
}

/* ---- saving a body ----
 *
 * A saved body is the code with its run-specific immediates left out, and what to put there: a table of symbols, each a
 * reference that another session can resolve (an assembly's MVID and a token), or a thing that session makes anew (an inline
 * cache, a counter). wjharness/ledger/codeimage.py packs a session's bodies into a file; wj_ci_bind below reads it.
 *
 * Numbers are LEB128. References to an image are indices into the body's own table of images. */
typedef struct { guint16 kind; guint32 base; gconstpointer sym; } WjCiSym;
typedef struct {
	GByteArray  *b;
	MonoCompile *cfg;
	MonoImage   *img [48];
	int          nimg;
	int          nself;    /* how many of them the method itself is named with */
	const char  *no;      /* why this body cannot be saved */
	gboolean     dyn;     /* a reference to a class defined at run time was asked for */
	WjCiSym     *sym;
	guint32      nsym, csym;
	GByteArray  *symb;
	int          ndead;
} WjCiw;

enum { WJ_CI_MAGIC = 0x32424957 /* "WIB2" */, WJ_CI_RELOC_VSLOW = 0x7f };

static void
cw_u8 (WjCiw *w, int v)
{
	guint8 c = (guint8) v;
	g_byte_array_append (w->b, &c, 1);
}

static void
cw_num (WjCiw *w, guint32 v)
{
	for (; v >= 0x80; v >>= 7)
		cw_u8 (w, (int) (v & 0x7f) | 0x80);
	cw_u8 (w, (int) v);
}

static void
cw_snum (WjCiw *w, gint32 v)
{
	cw_num (w, ((guint32) v << 1) ^ (guint32) (v >> 31));
}

static void
cw_bytes (WjCiw *w, gconstpointer p, guint32 n)
{
	if (n)
		g_byte_array_append (w->b, (const guint8 *) p, (int) n);
}

static void
cw_image (WjCiw *w, MonoImage *img)
{
	int k;
	if (image_is_dynamic (img)) {
		w->dyn = TRUE;
		return;
	}
	for (k = 0; k < w->nimg && w->img [k] != img; ++k)
		;
	if (k == w->nimg) {
		if (w->nimg == (int) G_N_ELEMENTS (w->img)) {
			w->no = "images";
			return;
		}
		w->img [w->nimg++] = img;
	}
	cw_num (w, (guint32) k);
}

static void cw_type (WjCiw *w, MonoType *t);

static void
cw_ginst (WjCiw *w, MonoGenericInst *gi)
{
	guint k;
	cw_num (w, gi ? gi->type_argc : 0);
	for (k = 0; gi && k < gi->type_argc; ++k)
		cw_type (w, gi->type_argv [k]);
}

static void
cw_token_class (WjCiw *w, MonoClass *k)
{
	cw_image (w, m_class_get_image (k));
	cw_num (w, mono_metadata_token_index (m_class_get_type_token (k)));
}

static void
cw_type (WjCiw *w, MonoType *t)
{
	if (m_type_is_byref (t))
		cw_u8 (w, MONO_TYPE_BYREF);
	cw_u8 (w, (int) t->type);
	switch (t->type) {
	case MONO_TYPE_VALUETYPE:
	case MONO_TYPE_CLASS:
		cw_token_class (w, m_type_data_get_klass_unchecked (t));
		break;
	case MONO_TYPE_GENERICINST: {
		MonoGenericClass *g = m_type_data_get_generic_class_unchecked (t);
		cw_token_class (w, g->container_class);
		cw_ginst (w, g->context.class_inst);
		break;
	}
	case MONO_TYPE_SZARRAY:
		cw_type (w, m_class_get_byval_arg (m_type_data_get_klass_unchecked (t)));
		break;
	case MONO_TYPE_PTR:
		cw_type (w, m_type_data_get_type_unchecked (t));
		break;
	case MONO_TYPE_ARRAY:
	case MONO_TYPE_VAR:
	case MONO_TYPE_MVAR:
	case MONO_TYPE_FNPTR:
		w->no = "type";
		break;
	default:
		break;
	}
}

static void
cw_class (WjCiw *w, MonoClass *k)
{
	cw_type (w, m_class_get_byval_arg (k));
}

static void
cw_method (WjCiw *w, MonoMethod *m)
{
	if (!m || m->dynamic) {
		w->dyn = TRUE;
		return;
	}
	if (m->wrapper_type != MONO_WRAPPER_NONE) {
		WrapperInfo *info;
		switch (m->wrapper_type) {
		case MONO_WRAPPER_SYNCHRONIZED:
			cw_u8 (w, 'S');
			cw_method (w, mono_marshal_method_from_wrapper (m));
			break;
		case MONO_WRAPPER_STELEMREF:   /* what stores into an array call */
			info = mono_marshal_get_wrapper_info (m);
			cw_u8 (w, 'E');
			cw_num (w, info->subtype == WRAPPER_SUBTYPE_VIRTUAL_STELEMREF ? 1 + (guint32) info->d.virtual_stelemref.kind : 0);
			break;
		default:
			w->no = mono_wrapper_type_to_str (m->wrapper_type);
			break;
		}
	} else if (m->is_inflated) {
		MonoMethodInflated *im = (MonoMethodInflated *) m;
		cw_u8 (w, 'I');
		cw_method (w, im->declaring);
		cw_ginst (w, im->context.class_inst);
		cw_ginst (w, im->context.method_inst);
	} else if (m_class_get_rank (m->klass) || !m->token) {
		w->no = "array method";
	} else {
		cw_u8 (w, 'M');
		cw_image (w, m_class_get_image (m->klass));
		cw_num (w, mono_metadata_token_index (m->token));
	}
}

static void
cw_field (WjCiw *w, MonoClassField *f)
{
	MonoClass *k = m_field_get_parent (f);
	cw_class (w, k);
	cw_num (w, (guint32) (f - m_class_get_fields (k)));
}

static guint32 cw_sym (WjCiw *w, int kind, gconstpointer sym, guint32 base);

/* A length, then what F writes: a reader can skip an entry that names something it does not have. An entry that names
 * something defined at run time is empty; returns whether it was. */
#define CW_ENTRY(w,dyn_out,stmt) do { \
	GByteArray *_out = (w)->b, *_in = g_byte_array_new (); \
	gboolean _dyn = (w)->dyn; \
	(w)->b = _in; (w)->dyn = FALSE; \
	stmt; \
	(w)->b = _out; \
	(dyn_out) = (w)->dyn; (w)->dyn = _dyn; \
	cw_num ((w), (dyn_out) ? 0 : _in->len + 1); \
	if (!(dyn_out)) cw_bytes ((w), _in->data, _in->len); \
	g_byte_array_free (_in, TRUE); \
} while (0)

/* The method whose IL starts at CODE: the one being compiled, or an inlinee. */
static MonoMethod *
cw_method_of_il (MonoCompile *cfg, gconstpointer code)
{
	WjSwInlRec *it;
	if (cfg->header && cfg->header->code == code)
		return cfg->method;
	for (it = (WjSwInlRec *) cfg->wasm_sw_inl; it; it = it->next)
		if (it->code == code)
			return it->method;
	return NULL;
}

/* What another session needs to make the value BASE, which this one has for SYM. */
static void
cw_sym_payload (WjCiw *w, int kind, gconstpointer sym, guint32 base)
{
	gconstpointer p = (gconstpointer) (gsize) base;
	switch (kind) {
	case WJ_SYM_CLASS: case WJ_SYM_IID: case WJ_SYM_IID_BYTE: case WJ_SYM_IID_BIT:
		cw_class (w, (MonoClass *) (kind == WJ_SYM_CLASS ? p : sym));
		break;
	case WJ_SYM_VTABLE:
		cw_class (w, ((MonoVTable *) p)->klass);
		break;
	case WJ_SYM_METHOD:
		cw_method (w, (MonoMethod *) p);
		break;
	case WJ_SYM_HANDLE:
		cw_type (w, (MonoType *) p);
		break;
	case WJ_SYM_PATCH + MONO_PATCH_INFO_IMAGE:
		cw_image (w, (MonoImage *) p);
		break;
	case WJ_SYM_IMETHOD: case WJ_SYM_METHOD_HASH: case WJ_SYM_RGCTX: case WJ_SYM_CHA_OWN: case WJ_SYM_FSLOT:
	case WJ_SYM_PATCH + MONO_PATCH_INFO_METHOD_RGCTX:
		cw_method (w, (MonoMethod *) sym);
		break;
	case WJ_SYM_PATCH + MONO_PATCH_INFO_FIELD:
		cw_field (w, (MonoClassField *) p);
		break;
	case WJ_SYM_SFLDA: case WJ_SYM_SPECIAL_STATIC: case WJ_SYM_TLS_ARRAY: case WJ_SYM_TLS_OFFSET:
		cw_field (w, (MonoClassField *) sym);
		break;
	case WJ_SYM_LITERAL: {
		MonoObject *o = *(MonoObject **) p;
		if (o && o->vtable->klass == mono_defaults.string_class) {
			cw_u8 (w, 'S');
			cw_num (w, (guint32) mono_string_length_internal ((MonoString *) o));
			cw_bytes (w, mono_string_chars_internal ((MonoString *) o), (guint32) mono_string_length_internal ((MonoString *) o) * 2);
		} else if (o && o->vtable->klass == mono_defaults.runtimetype_class) {
			cw_u8 (w, 'T');
			cw_type (w, ((MonoReflectionType *) o)->type);
		} else {
			w->no = "object constant";
		}
		break;
	}
	case WJ_SYM_IC_VIRTUAL: {
		extern MonoMethod *mono_wasm_jit_ic_base (gpointer ic);
		cw_method (w, mono_wasm_jit_ic_base ((gpointer) p));
		break;
	}
	case WJ_SYM_SITE_ID: case WJ_SYM_SITE_VPIC: case WJ_SYM_SITE_DPIC:
		cw_num (w, cw_sym (w, WJ_SYM_IC_VIRTUAL, NULL, (guint32) (gsize) sym));
		break;
	case WJ_SYM_VSLOW: {
		const WjVslowDesc *d = (const WjVslowDesc *) p;
		cw_num (w, cw_sym (w, WJ_SYM_IC_VIRTUAL, NULL, (guint32) (gsize) d->vic));
		cw_num (w, d->aic ? 1 + cw_sym (w, WJ_SYM_IC_AOT, NULL, (guint32) (gsize) d->aic) : 0);
		cw_method (w, d->base);
		cw_num (w, (guint32) d->ways);
		cw_snum (w, d->mid_slot);
		break;
	}
	case WJ_SYM_S2_COUNT: {
		const WjS2Rec *r = (const WjS2Rec *) sym;
		MonoMethod *owner = cw_method_of_il (w->cfg, r->code);
		if (!owner || (r->root && r->root != (gconstpointer) w->cfg->method)) {
			w->no = "counter";
			break;
		}
		cw_u8 (w, r->root != NULL);
		cw_method (w, owner);
		cw_snum (w, r->il);
		break;
	}
	case WJ_SYM_OSR: {
		extern int mono_wasm_jit_osr_entry_il (gpointer entry);
		cw_num (w, base - (guint32) (gsize) sym);
		cw_num (w, (guint32) mono_wasm_jit_osr_entry_il ((gpointer) sym));
		break;
	}
	case WJ_SYM_EH_TABLE: {
		const WasmEhTable *t = (const WasmEhTable *) p;
		int k;
		cw_num (w, (guint32) t->nbbs);
		cw_num (w, (guint32) t->nclauses);
		cw_num (w, (guint32) t->root_size);
		cw_num (w, (guint32) t->ninst);
		for (k = 0; k < t->nbbs; ++k)
			cw_snum (w, t->il_offsets [k]);
		for (k = 0; k < t->ninst * 3; ++k)
			cw_snum (w, t->inst [k]);
		for (k = 0; k < t->nclauses && !w->no; ++k) {
			const WasmEhClause *c = &t->clauses [k];
			cw_num (w, (guint32) c->flags);
			cw_snum (w, c->try_start);
			cw_snum (w, c->try_len);
			cw_snum (w, c->handler_bbidx);
			cw_u8 (w, c->catch_class != NULL);
			if (c->catch_class)
				cw_class (w, (MonoClass *) c->catch_class);
		}
		break;
	}
	case WJ_SYM_PATCH + MONO_PATCH_INFO_DELEGATE_INFO: {
		const MonoDelegateTrampInfo *d = (const MonoDelegateTrampInfo *) p;
		cw_class (w, d->klass);
		cw_u8 (w, d->is_virtual);
		cw_u8 (w, d->method != NULL);
		if (d->method)
			cw_method (w, d->method);
		break;
	}
	case WJ_SYM_CHA: {   /* the assumptions that share this word say which methods it is about */
		const WjSymTab *t = (const WjSymTab *) w->cfg->wasm_jit_syms;
		guint32 k, n = 0;
		for (k = 0; k < t->nas; ++k)
			n += t->as [k].kind == WJ_ASSUME_CHA && (guint32) t->as [k].val == base;
		if (!n) {
			w->no = "override word";
			break;
		}
		cw_num (w, n);
		for (k = 0; k < t->nas; ++k)
			if (t->as [k].kind == WJ_ASSUME_CHA && (guint32) t->as [k].val == base)
				cw_method (w, (MonoMethod *) t->as [k].sym);
		break;
	}
	case WJ_SYM_PATCH + MONO_PATCH_INFO_CASTCLASS_CACHE:
	case WJ_SYM_WORD: case WJ_SYM_IC_AOT: case WJ_SYM_DEP_WORD: case WJ_SYM_RETIRED:
	case WJ_SYM_PATCH + MONO_PATCH_INFO_GC_CARD_TABLE_ADDR:
		break;
	default:
		w->no = wj_sym_kind_name (kind);
		break;
	}
}

/* Kinds whose value is a small number: two of them can be equal and mean different things. */
static gboolean
wj_ci_kind_is_number (int kind)
{
	switch (kind) {
	case WJ_SYM_IID: case WJ_SYM_IID_BYTE: case WJ_SYM_IID_BIT: case WJ_SYM_METHOD_HASH: case WJ_SYM_FSLOT:
	case WJ_SYM_SITE_ID: case WJ_SYM_SITE_VPIC: case WJ_SYM_SITE_DPIC: case WJ_SYM_SPECIAL_STATIC:
	case WJ_SYM_TLS_ARRAY: case WJ_SYM_TLS_OFFSET:
		return TRUE;
	default:
		return FALSE;
	}
}

/* Kinds that may name a class defined at run time. Such a value is only ever behind a guard the profile chose: the
 * method's own IL names shipped classes alone. The guard compares with something no object has in another session, so what
 * is behind it never runs. */
static gboolean
wj_ci_kind_may_be_dead (int kind)
{
	switch (kind) {
	case WJ_SYM_CLASS: case WJ_SYM_VTABLE: case WJ_SYM_METHOD: case WJ_SYM_IMETHOD: case WJ_SYM_SFLDA: case WJ_SYM_RGCTX:
	case WJ_SYM_LITERAL: case WJ_SYM_CHA: case WJ_SYM_CHA_OWN: case WJ_SYM_FSLOT: case WJ_SYM_METHOD_HASH: case WJ_SYM_IC_VIRTUAL:
	case WJ_SYM_VSLOW: case WJ_SYM_S2_COUNT:
	case WJ_SYM_PATCH + MONO_PATCH_INFO_FIELD: case WJ_SYM_PATCH + MONO_PATCH_INFO_METHOD_RGCTX:
		return TRUE;
	default:
		return FALSE;
	}
}

/* The index of a symbol in the table, added if it is new. */
static guint32
cw_sym (WjCiw *w, int kind, gconstpointer sym, guint32 base)
{
	GByteArray *out = w->b;
	gboolean dyn, number = wj_ci_kind_is_number (kind);
	guint32 k;
	for (k = 0; k < w->nsym; ++k)
		if (w->sym [k].kind == kind && w->sym [k].base == base && (!number || w->sym [k].sym == sym))
			return k;
	w->b = g_byte_array_new ();
	CW_ENTRY (w, dyn, cw_sym_payload (w, kind, sym, base));   /* adds the symbols it refers to, before this one */
	if (dyn) {
		w->ndead++;
		if (!wj_ci_kind_may_be_dead (kind))
			w->no = "run-time class in a value";
	}
	if (w->nsym == w->csym) {
		w->csym = w->csym ? w->csym * 2 : 64;
		w->sym = (WjCiSym *) g_realloc (w->sym, sizeof (WjCiSym) * w->csym);
	}
	k = w->nsym++;
	w->sym [k].kind = (guint16) kind;
	w->sym [k].base = base;
	w->sym [k].sym = sym;
	{
		GByteArray *entry = w->b;
		w->b = w->symb;
		cw_num (w, (guint32) kind);
		cw_bytes (w, entry->data, entry->len);
		g_byte_array_free (entry, TRUE);
	}
	w->b = out;
	return k;
}

/* A method, or an empty entry for one defined at run time. */
static void
cw_method_or_none (WjCiw *w, MonoMethod *m)
{
	gboolean dyn;
	CW_ENTRY (w, dyn, cw_method (w, m));
	(void) dyn;
}

static void
cw_functype (WjCiw *w, const WasmFuncType *ft)
{
	guint32 k;
	cw_num (w, ft->nparams);
	for (k = 0; k < ft->nparams; ++k)
		cw_u8 (w, ft->params [k]);
	cw_u8 (w, ft->ret);
}

/* The calls whose counters the grouping plan weighs its edges by, with what they had counted. */
static void
cw_edges (WjCiw *w, const WjBody *body)
{
	const WasmBuf *bufs [2] = { &body->f_body, &body->g_body };
	guint32 k, j, n = 0;
	int pass, i;
	for (pass = 0; pass < 2; ++pass) {
		if (pass)
			cw_num (w, n);
		for (k = 0; k < body->nedges; ++k) {
			const WjEdge *ed = &body->edges [k];
			if (!ed->wptr || ed->share)
				continue;
			for (i = 0; i < 2; ++i)
				for (j = 0; bufs [i]->relocs && j < bufs [i]->relocs->n; ++j)
					if (bufs [i]->relocs->r [j].edge_cnt == (guint32) (gsize) ed->wptr) {
						if (!pass)
							n++;
						else {
							cw_u8 (w, i);
							cw_num (w, j);
							cw_num (w, wj_edge_weight (ed));
						}
					}
		}
	}
}

/* A buffer: its bytes without the run-specific immediates, those, its holes and its branch hints. Offsets are the
 * recording's, which the reader maps: an immediate can take more or fewer bytes there. */
static void
cw_buf (WjCiw *w, const WasmBuf *b)
{
	const WasmConsts *cs = b->consts;
	guint32 k, at = 0, ncs = cs ? cs->n : 0, nr = b->relocs ? b->relocs->n : 0, nh = b->hints ? b->hints->n : 0;
	const WjVslowStub *stub;
	int i;
	cw_num (w, b->len);
	if (!b->len)
		return;
	if (cs && (cs->nnext || cs->lost))
		w->no = "lost name";
	cw_num (w, b->n_ctl);
	cw_num (w, b->n_loop);
	cw_num (w, b->n_call);
	cw_num (w, ncs);
	for (k = 0; k < ncs && !w->no; ++k) {
		const WasmConst *c = &cs->v [k];
		int kind = c->kind;
		gconstpointer sym = c->sym;
		guint32 base = c->val - c->delta;
		if (kind == WJ_SYM_NONE) {
			w->no = "unnamed";
			return;
		}
		if (c->off < at) {
			w->no = "immediate order";
			return;
		}
		if (kind == WJ_SYM_IC_DELEGATE) {   /* a place in the site's cache */
			kind = WJ_SYM_IC_VIRTUAL;
			base = (guint32) (gsize) sym;
		}
		cw_num (w, c->off - at);
		cw_u8 (w, c->len);
		cw_u8 (w, c->enc);
		cw_num (w, cw_sym (w, kind, sym, base));
		cw_num (w, c->val - base);
		at = c->off + c->len;
	}
	at = 0;
	for (k = 0; k < ncs; ++k) {
		cw_bytes (w, b->data + at, cs->v [k].off - at);
		at = cs->v [k].off + cs->v [k].len;
	}
	cw_bytes (w, b->data + at, b->len - at);
	cw_num (w, nr);
	for (k = 0, at = 0; k < nr && !w->no; ++k) {
		const WasmReloc *r = &b->relocs->r [k];
		cw_num (w, r->off - at);
		at = r->off;
		stub = NULL;
		for (i = 0; r->kind == WASM_RELOC_HELPER && i < wj_vslow_n; ++i)
			if (wj_vslow_stubs [i]->slot == (int) r->table_index)
				stub = wj_vslow_stubs [i];
		if (!stub && (r->kind == WASM_RELOC_HELPER || r->kind == WASM_RELOC_HELPER_CI || r->kind == WASM_RELOC_AOT) &&
		    r->table_index >= (guint32) mono_wasm_jit_first_table_slot ())   /* below: the main module's own functions */
			w->no = "call to a run-time slot";
		cw_num (w, stub ? WJ_CI_RELOC_VSLOW : r->kind);
		cw_num (w, r->tpool);
		cw_snum (w, r->site_il);
		cw_num (w, r->site_inl);
		cw_num (w, r->site_kd);
		cw_u8 (w, r->edge_cnt != 0);
		if (r->site_rec)
			w->no = "site counters";
		if (r->kind == WASM_RELOC_CALL)
			cw_method_or_none (w, (MonoMethod *) r->sym);
		else if (stub) {
			cw_functype (w, &stub->ft);
			cw_num (w, (guint32) stub->retnorm);
		} else if (r->kind != WASM_RELOC_SELF)
			cw_num (w, r->table_index);
	}
	cw_num (w, nh);
	for (k = 0, at = 0; k < nh; ++k) {
		cw_num (w, b->hints->off [k] - at);
		at = b->hints->off [k];
		cw_u8 (w, b->hints->val [k]);
	}
}

static const guint8 *
wj_ci_guid (MonoImage *img)
{
	return (const guint8 *) mono_metadata_guid_heap (img, mono_metadata_decode_row_col (&img->tables [MONO_TABLE_MODULE], 0, MONO_MODULE_MVID));
}

static guint64
wj_ci_fnv (guint64 h, gconstpointer p, gsize n)
{
	const guint8 *b = (const guint8 *) p;
	for (; n; --n)
		h = (h ^ *b++) * 1099511628211ull;
	return h;
}

/* M's name in a file of saved bodies: the same in every session. 0: it has none. */
static guint64
wj_ci_key (MonoMethod *m)
{
	WjCiw w;
	guint64 h = 14695981039346656037ull;
	int k;
	memset (&w, 0, sizeof (w));
	w.b = g_byte_array_new ();
	cw_method (&w, m);
	h = wj_ci_fnv (h, w.b->data, w.b->len);
	g_byte_array_free (w.b, TRUE);
	if (w.no || w.dyn)
		return 0;
	for (k = 0; k < w.nimg; ++k)
		h = wj_ci_fnv (h, wj_ci_guid (w.img [k]), 16);
	return h ? h : 1;
}

/* What the code of a session depends on besides the methods: the build (where its functions and data lie) and the MONO_*
 * settings, but for those of the log and the two that are not in it (see T2_COUNT). A file recorded under another is refused. */
static guint64
wj_ci_session (void)
{
	extern char **environ;
	static guint64 v;
	const guint32 at [] = { (guint32) (gsize) &mono_wasm_jit_scratch, (guint32) (gsize) &mono_wasm_jit_ci_bind, (guint32) (gsize) &__heap_base,
		(guint32) (gsize) mono_wasm_jit_counters, (guint32) (gsize) &mono_wasm_jit_code_image, (guint32) (gsize) &mono_defaults };
	guint64 h = 0;
	char **e;
	if (v)
		return v;
	for (e = environ; e && *e; ++e)   /* in no order */
		if (!strncmp (*e, "MONO_", 5) && strncmp (*e, "MONO_LOG_", 9) && strncmp (*e, "MONO_WASM_JIT_CODE_IMAGE", 24) &&
				strncmp (*e, "MONO_WASM_JIT_T2_COUNT=", 23) && strncmp (*e, "MONO_WASM_JIT_T2_MAX=", 21))
			h += wj_ci_fnv (14695981039346656037ull, *e, strlen (*e));
	h += mono_wasm_jit_t2_period ();
	h = wj_ci_fnv (h ^ 14695981039346656037ull, at, sizeof (at));
	h = wj_ci_fnv (h, __DATE__ __TIME__, sizeof (__DATE__ __TIME__));
	return v = h ? h : 1;
}

/* Whether the assemblies the method is named with refer to IMG's, directly or through others. Its IL, and that of what is
 * inlined into it without a guard, can name what is in IMG only then; otherwise a guard on a class the profile saw is in front
 * of whatever does. */
static gboolean
wj_ci_is_referenced (const WjCiw *w, const MonoImage *img)
{
	MonoImage *seen [512];
	int n = 0, i, j, k;
	for (i = 0; i < w->nself; ++i)
		seen [n++] = w->img [i];
	for (i = 0; i < n; ++i) {
		MonoImage *at = seen [i];
		if (at == img)
			return TRUE;
		for (j = 0; at->references && j < at->nreferences; ++j) {
			MonoAssembly *a = at->references [j];
			if (!a || a == REFERENCE_MISSING)
				continue;
			for (k = 0; k < n && seen [k] != a->image; ++k)
				;
			if (k < n)
				continue;
			if (n == (int) G_N_ELEMENTS (seen))
				return TRUE;
			seen [n++] = a->image;
		}
	}
	return FALSE;
}

#define WJ_CU_WORDS (1 << 19)   /* codeimage.py WORDS */
static guint32 wj_cu_word [WJ_CU_WORDS];   /* see WjCuHdr */

/* BODY as a blob, or NULL with the reason in *NO. */
static GByteArray *
wj_ci_save (MonoCompile *cfg, const WjBody *body, gboolean nogc, const char **no, int *ndead)
{
	const WjSymTab *t = (const WjSymTab *) cfg->wasm_jit_syms;
	WjCiw w;
	GByteArray *main, *head, *as;
	guint32 k;
	memset (&w, 0, sizeof (w));
	w.cfg = cfg;
	w.symb = g_byte_array_new ();
	w.b = main = g_byte_array_new ();
	cw_method (&w, body->method);
	w.nself = w.nimg;
	if (cfg->wasm_osr_entry)
		w.no = "osr";
	if (cfg->gshared || cfg->gsharedvt)
		w.no = "shared generic code";
	if (w.dyn)
		w.no = "defined at run time";
	cw_u8 (&w, (int) cfg->wasm_jit_tier);
	cw_u8 (&w, (body->uses_calls ? 1 : 0) | (body->uses_eh_tag ? 2 : 0) | (nogc ? 4 : 0) | (body->t1down ? 8 : 0));
	cw_num (&w, body->nparams);
	for (k = 0; k < body->nparams; ++k)
		cw_u8 (&w, body->param_types [k]);
	cw_u8 (&w, body->ret_type);
	for (k = 0; k < 4; ++k) {
		cw_num (&w, body->groups [k].count);
		cw_u8 (&w, body->groups [k].type);
	}
	cw_num (&w, body->nextra);
	for (k = 0; k < body->nextra; ++k)
		cw_functype (&w, &body->extra_types [k]);
	cw_snum (&w, body->eh_tpool);
	cw_num (&w, body->nglobals);
	{
		GByteArray *rest = w.b;
		w.b = g_byte_array_new ();
		/* what has to hold; one about something defined at run time is only about code that never runs (wj_ci_kind_may_be_dead) */
		cw_num (&w, t->nas);
		for (k = 0; !w.no && k < t->nas; ++k) {
			const WjAssume *a = &t->as [k];
			gboolean dyn;
			cw_u8 (&w, a->kind);
			CW_ENTRY (&w, dyn, {
				if (a->kind == WJ_ASSUME_INIT)
					cw_class (&w, (MonoClass *) a->sym);
				else if (a->kind == WJ_ASSUME_FOLD) {
					cw_num (&w, (guint32) a->val);
					cw_num (&w, (guint32) ((guint64) a->val >> 32));
					cw_field (&w, (MonoClassField *) a->sym);
				} else
					cw_method (&w, (MonoMethod *) a->sym);
			});
			(void) dyn;
		}
		as = w.b;
		w.b = rest;
		cw_num (&w, as->len);
		cw_bytes (&w, as->data, as->len);
		g_byte_array_free (as, TRUE);
	}
	if (!w.no)
		cw_buf (&w, &body->f_body);
	if (!w.no)
		cw_buf (&w, &body->e_body);
	if (!w.no)
		cw_buf (&w, &body->g_body);
	cw_num (&w, (guint32) body->sw_ninl);
	for (k = 1; !w.no && k <= (guint32) body->sw_ninl; ++k) {
		cw_method_or_none (&w, body->sw_inl [k].method);
		cw_num (&w, body->sw_inl [k].parent);
		cw_snum (&w, body->sw_inl [k].call_il);
	}
	cw_edges (&w, body);
	for (k = 1; !w.no && k < (guint32) w.nimg; ++k)   /* two copies of an assembly: a reference could not say which it means */
		for (guint32 j = 0; j < k; ++j)
			if (!memcmp (wj_ci_guid (w.img [j]), wj_ci_guid (w.img [k]), 16))
				w.no = "two copies";
	*no = w.no;
	*ndead = w.ndead;
	/* in front: the images and the symbols, which the rest refers to */
	w.b = head = g_byte_array_new ();
	if (!w.no) {
		guint32 magic = WJ_CI_MAGIC;
		cw_bytes (&w, &magic, 4);
		cw_num (&w, (guint32) w.nimg);
		for (k = 0; k < (guint32) w.nimg; ++k) {
			const char *nm = w.img [k]->assembly->aname.name;
			cw_num (&w, (guint32) strlen (nm));
			cw_bytes (&w, nm, (guint32) strlen (nm));
			cw_bytes (&w, wj_ci_guid (w.img [k]), 16);
			cw_u8 (&w, wj_ci_is_referenced (&w, w.img [k]));
		}
		cw_num (&w, w.nsym);
		cw_num (&w, w.symb->len);
		cw_bytes (&w, w.symb->data, w.symb->len);
		cw_bytes (&w, main->data, main->len);
	}
	g_byte_array_free (main, TRUE);
	g_byte_array_free (w.symb, TRUE);
	g_free (w.sym);
	if (*no) {
		g_byte_array_free (head, TRUE);
		return NULL;
	}
	return head;
}

/* One line per stored body, for wjharness/ledger/codeimage.py: under MONO_WASM_JIT_CODE_IMAGE & 3 its name, tier, then for
 * each buffer its bytes (base64), its run-specific immediates and its holes, which it compares between two sessions; under
 * & 4 the saved body, which it packs into a file. In pieces, since threads interleave and a long line is cut: a tag, an id,
 * the piece's number, how many there are, text. */
static void
wj_ci_print (const char *tag, const char *text, gsize len)
{
	static gint32 next_id;
	gint32 id = mono_atomic_inc_i32 (&next_id);
	guint32 at, piece = 0, npieces = (guint32) ((len + 59999) / 60000);
	for (at = 0; at < len; at += 60000)
		printf ("%s\t%d\t%u\t%u\t%.60000s\n", tag, id, piece++, npieces, text + at);
}

static void
wj_ci_record (MonoCompile *cfg, const WjBody *b, gboolean nogc)
{
	GString *s;
	guint32 k;
	const WasmBuf *bufs [3] = { &b->f_body, &b->g_body, &b->e_body };
	int i, un = 0;
	if (G_LIKELY (!cfg->wasm_jit_syms))
		return;
	if (!(mono_wasm_jit_code_image & 2) && image_is_dynamic (m_class_get_image (cfg->method->klass)))
		return;
	for (i = 0; i < 3; ++i) {
		const WasmConsts *cs = bufs [i]->consts;
		if (!cs)
			continue;
		for (k = 0; k < cs->n; ++k)
			un += cs->v [k].kind == WJ_SYM_NONE;
		if (cs->nnext || cs->lost)
			mono_atomic_inc_i32 (&wj_ci_lost);
	}
	mono_atomic_inc_i32 (&wj_ci_bodies);
	if (un)
		mono_atomic_inc_i32 (&wj_ci_unnamed_bodies);
	s = g_string_new (NULL);
	if (mono_wasm_jit_code_image & 4) {
		const char *no = NULL;
		int dead = 0;
		GByteArray *blob = wj_ci_save (cfg, b, nogc, &no, &dead);
		static gint32 said;
		if (mono_atomic_inc_i32 (&said) == 1)
			printf ("WASM_JIT_CIH\t%016llx\t%x\n", (unsigned long long) wj_ci_session (), (unsigned) (gsize) wj_cu_word);
		g_string_append_printf (s, "%s\t%d\t%016llx\t%d\t%s\t", b->name ? b->name : "?", (int) cfg->wasm_jit_tier,
			(unsigned long long) wj_ci_key (cfg->method), dead, no ? no : "ok");
		if (blob) {
			gchar *b64 = (gchar *) g_malloc (blob->len / 3 * 4 + 8);
			wj_base64 (b64, blob->data, blob->len);
			g_string_append (s, b64);
			g_free (b64);
			g_byte_array_free (blob, TRUE);
			mono_atomic_inc_i32 (&wj_ci_saved);
			{
				extern void mono_wasm_jit_prebuild_print (MonoMethod *method);
				mono_wasm_jit_prebuild_print (cfg->method);   /* for a build to make it (interp-prebuild.inc) */
			}
		}
		wj_ci_print ("WASM_JIT_CIB", s->str, s->len);
		g_string_truncate (s, 0);
	}
	if (mono_wasm_jit_code_image & 3) {
		g_string_append_printf (s, "%s\t%d\t%d", b->name ? b->name : "?", (int) cfg->wasm_jit_tier, un);
		wj_ci_print_buf (s, "f", &b->f_body);
		wj_ci_print_buf (s, "g", &b->g_body);
		wj_ci_print_buf (s, "e", &b->e_body);
		g_string_append (s, "\tassume\t");
		for (k = 0; k < ((WjSymTab *) cfg->wasm_jit_syms)->nas; ++k) {
			static const char * const kn [] = { "init", "fold", "cha", "nogc" };
			const WjAssume *a = &((WjSymTab *) cfg->wasm_jit_syms)->as [k];
			char *d = a->kind == WJ_ASSUME_INIT ? mono_type_get_full_name ((MonoClass *) a->sym) :
				a->kind == WJ_ASSUME_FOLD ? mono_field_full_name ((MonoClassField *) a->sym) : mono_method_get_full_name ((MonoMethod *) a->sym);
			for (char *p = d; p && *p; ++p)
				if (*p == '\t' || *p == ';' || *p == '\n')
					*p = '_';
			g_string_append_printf (s, "%s,%lld,%s;", kn [a->kind], (long long) a->val, d);
			g_free (d);
		}
		wj_ci_print ("WASM_JIT_CI", s->str, s->len);
	}
	g_string_free (s, TRUE);
}

/* ---- using a saved body ----
 *
 * MONO_WASM_JIT_CODE_IMAGE_FILE: a file of saved bodies, one per method, sorted by key. A method's first compile looks
 * there: if what the body assumes holds now, its symbols are resolved, its immediates written and the result framed,
 * instantiated and registered like a body the emitter just finished. Anything else compiles as usual. */
typedef struct { guint64 key; guint32 off, len; } WjCiEnt;
typedef struct { char magic [8]; guint64 session; guint32 n, words; } WjCiHdr;   /* words: &wj_cu_word, for the packer; then n WjCiEnt, then the bodies */

static guint8 *wj_ci_file;
static guint32 wj_ci_file_len;
static guint8 *wj_ci_tried;     /* one byte per entry */
static int wj_ci_bound_early, wj_ci_put_off, wj_ci_asked;
static int wj_ci_file_state;    /* 0: not there yet, 1: in use, -1: refused */
static gint32 wj_ci_bound, wj_ci_overridden, wj_ci_dead_used, wj_ci_wait_init;
static gint64 wj_ci_bind_us;
static struct { const char *why; gint32 n; } wj_ci_refused [32];

/* Stands for a class, a method or a field that this session does not have: compared with, never found. Not zero, so an
 * override word among them reads as overridden. */
static gint32 wj_ci_nobody [64];

/* The code unit (wjharness/codeunit has the other half and the why): the file is then of bodies whose code is in a module that
 * the page compiled, and has for each what binding needs. The code loads what is this session's own from wj_cu_word, which
 * binding a body fills: a word per symbol, then the table slot of each call. */
typedef struct { guint32 words_addr, words, n, twins, module_len, id; } WjCuHdr;
typedef struct { guint32 word0, f_off, f_start, g_off, g_start; } WjCuMember;
static const WjCuHdr *wj_cu;            /* NULL: none, or not the module this thread has */
static const WjCuMember *wj_cu_member;
static gint32 wj_cu_bound;

typedef struct {
	const guint8 *p, *end;
	const char   *no;       /* why the body is not used */
	gboolean      absent;   /* what was asked for was defined at run time, or is in an assembly that is not loaded */
	MonoImage    *img [48];
	guint8        img_referenced [48];   /* wj_ci_is_referenced */
	guint32       nimg;
	MonoMethod   *self;
	gpointer      self_im;
	int           self_f;
	MonoWasmJitResult *res;
	WjBody       *body;
} WjCir;

static guint32
cr_u8 (WjCir *r)
{
	if (r->p >= r->end) {
		r->no = "truncated";
		return 0;
	}
	return *r->p++;
}

static guint32
cr_num (WjCir *r)
{
	guint32 v = 0, c;
	int sh = 0;
	do {
		c = cr_u8 (r);
		v |= (c & 0x7f) << sh;
		sh += 7;
	} while ((c & 0x80) && sh < 35);
	return v;
}

static gint32
cr_snum (WjCir *r)
{
	guint32 v = cr_num (r);
	return (gint32) (v >> 1) ^ -(gint32) (v & 1);
}

static const guint8 *
cr_bytes (WjCir *r, guint32 n)
{
	const guint8 *p = r->p;
	if (n > (guint32) (r->end - r->p)) {
		r->no = "truncated";
		r->p = r->end;
		return NULL;
	}
	r->p += n;
	return p;
}

/* Reads one CW_ENTRY with STMT, whatever STMT read; an empty one leaves `absent` set. */
#define CR_ENTRY(r,stmt) do { \
	guint32 _n = cr_num (r); \
	const guint8 *_e = (r)->end, *_q = _n ? cr_bytes ((r), _n - 1) : NULL; \
	(r)->absent = FALSE; \
	if (!_n) (r)->absent = TRUE; \
	else if (_q) { \
		const guint8 *_after = (r)->p; \
		(r)->p = _q; (r)->end = _q + _n - 1; \
		stmt; \
		(r)->p = _after; (r)->end = _e; \
	} \
} while (0)

/*
 * The loaded image with this MVID that code of HOME's assembly means, or NULL. An assembly can be loaded once per load
 * context, and its copies share the MVID and every token: a body may only name the copies its own assembly is linked to.
 * *ALC is the one context besides the default whose assemblies this body uses; NULL until one is known, for a body of the
 * default context's.
 */
static MonoImage *
wj_ci_image (const guint8 *guid, MonoImage *home, MonoAssemblyLoadContext **alc)
{
	static MonoImage *known [256];   /* of the default context: that is every body's copy */
	static int nknown;
	MonoAssemblyLoadContext *def = mono_alc_get_default ();
	MonoImage *own = NULL, *shared = NULL, *other = NULL;
	GPtrArray *all;
	int k, nother = 0;
	if (!memcmp (wj_ci_guid (home), guid, 16))
		return home;
	for (k = 0; k < nknown; ++k)
		if (!memcmp (wj_ci_guid (known [k]), guid, 16))
			return known [k];
	all = mono_alc_get_all_loaded_assemblies ();
	for (k = 0; k < (int) all->len; ++k) {
		MonoImage *img = ((MonoAssembly *) all->pdata [k])->image;
		MonoAssemblyLoadContext *of;
		if (image_is_dynamic (img) || memcmp (wj_ci_guid (img), guid, 16))
			continue;
		of = mono_image_get_alc (img);
		if (of == def)
			shared = img;
		else if (of == *alc)
			own = img;
		else {
			other = img;
			nother++;
		}
	}
	g_ptr_array_free (all, TRUE);
	if (own)
		return own;
	if (shared) {
		if (!nother && nknown < (int) G_N_ELEMENTS (known))
			known [nknown++] = shared;   /* the compile section serializes this */
		return shared;
	}
	if (nother != 1)
		return NULL;   /* none, or which one is meant cannot be told */
	if (!*alc) {
		*alc = mono_image_get_alc (other);
		return other;
	}
	/* another context's, if the body's assembly is linked to exactly that copy */
	for (k = 0; k < home->nreferences; ++k)
		if (home->references && home->references [k] == other->assembly)
			return other;
	return NULL;
}

static MonoImage *
cr_image (WjCir *r)
{
	guint32 k = cr_num (r);
	if (k >= r->nimg) {
		r->no = "image index";
		return NULL;
	}
	if (!r->img [k]) {
		r->absent = TRUE;
		if (r->img_referenced [k])   /* then code that runs may name it */
			r->no = "assembly not loaded";
	}
	return r->img [k];
}

static gboolean
cr_failed (WjCir *r, MonoError *error)
{
	if (is_ok (error))
		return FALSE;
	mono_error_cleanup (error);
	r->no = "metadata error";
	return TRUE;
}

static MonoClass *
cr_token_class (WjCir *r)
{
	ERROR_DECL (error);
	MonoImage *img = cr_image (r);
	guint32 idx = cr_num (r);
	MonoClass *k;
	if (!img || r->no)
		return NULL;
	k = mono_class_get_checked (img, MONO_TOKEN_TYPE_DEF | idx, error);
	return cr_failed (r, error) ? NULL : k;
}

static MonoType *cr_type (WjCir *r);

static MonoGenericInst *
cr_ginst (WjCir *r)
{
	guint32 n = cr_num (r), k;
	MonoType *args [64];
	if (!n)
		return NULL;
	if (n > G_N_ELEMENTS (args)) {
		r->no = "type arguments";
		return NULL;
	}
	for (k = 0; k < n; ++k)
		args [k] = cr_type (r);
	return r->no || r->absent ? NULL : mono_metadata_get_generic_inst ((int) n, args);
}

static MonoClass *
cr_class_of (WjCir *r, int t)
{
	ERROR_DECL (error);
	MonoClass *k;
	switch (t) {
	case MONO_TYPE_VOID: return mono_defaults.void_class;
	case MONO_TYPE_BOOLEAN: return mono_defaults.boolean_class;
	case MONO_TYPE_CHAR: return mono_defaults.char_class;
	case MONO_TYPE_I1: return mono_defaults.sbyte_class;
	case MONO_TYPE_U1: return mono_defaults.byte_class;
	case MONO_TYPE_I2: return mono_defaults.int16_class;
	case MONO_TYPE_U2: return mono_defaults.uint16_class;
	case MONO_TYPE_I4: return mono_defaults.int32_class;
	case MONO_TYPE_U4: return mono_defaults.uint32_class;
	case MONO_TYPE_I8: return mono_defaults.int64_class;
	case MONO_TYPE_U8: return mono_defaults.uint64_class;
	case MONO_TYPE_R4: return mono_defaults.single_class;
	case MONO_TYPE_R8: return mono_defaults.double_class;
	case MONO_TYPE_I: return mono_defaults.int_class;
	case MONO_TYPE_U: return mono_defaults.uint_class;
	case MONO_TYPE_STRING: return mono_defaults.string_class;
	case MONO_TYPE_OBJECT: return mono_defaults.object_class;
	case MONO_TYPE_TYPEDBYREF: return mono_defaults.typed_reference_class;
	case MONO_TYPE_VALUETYPE:
	case MONO_TYPE_CLASS:
		return cr_token_class (r);
	case MONO_TYPE_GENERICINST: {
		MonoGenericContext ctx;
		memset (&ctx, 0, sizeof (ctx));
		k = cr_token_class (r);
		ctx.class_inst = cr_ginst (r);
		if (!k || !ctx.class_inst || r->no || r->absent)
			return NULL;
		k = mono_class_inflate_generic_class_checked (k, &ctx, error);
		return cr_failed (r, error) ? NULL : k;
	}
	case MONO_TYPE_SZARRAY: {
		MonoType *e = cr_type (r);
		return e ? mono_class_create_array (mono_class_from_mono_type_internal (e), 1) : NULL;
	}
	case MONO_TYPE_PTR: {
		MonoType *e = cr_type (r);
		return e ? mono_class_create_ptr (e) : NULL;
	}
	default:
		r->no = "type code";
		return NULL;
	}
}

static MonoType *
cr_type (WjCir *r)
{
	int t = (int) cr_u8 (r);
	gboolean byref = t == MONO_TYPE_BYREF;
	MonoClass *k = cr_class_of (r, byref ? (int) cr_u8 (r) : t);
	if (!k || r->no || r->absent)
		return NULL;
	return byref ? mono_class_get_byref_type (k) : m_class_get_byval_arg (k);
}

static MonoClass *
cr_class (WjCir *r)
{
	MonoType *t = cr_type (r);
	return t ? mono_class_from_mono_type_internal (t) : NULL;
}

static MonoMethod *
cr_method (WjCir *r)
{
	ERROR_DECL (error);
	MonoMethod *m = NULL;
	switch (cr_u8 (r)) {
	case 'M': {
		MonoImage *img = cr_image (r);
		guint32 idx = cr_num (r);
		if (img && !r->no)
			m = mono_get_method_checked (img, MONO_TOKEN_METHOD_DEF | idx, NULL, NULL, error);
		break;
	}
	case 'I': {
		MonoGenericContext ctx;
		MonoMethod *d = cr_method (r);
		ctx.class_inst = cr_ginst (r);
		ctx.method_inst = cr_ginst (r);
		if (d && !r->no && !r->absent)
			m = mono_class_inflate_generic_method_checked (d, &ctx, error);
		break;
	}
	case 'S': {
		MonoMethod *d = cr_method (r);
		if (d && !r->no && !r->absent)
			m = mono_marshal_get_synchronized_wrapper (d);
		break;
	}
	case 'E': {
		guint32 kind = cr_num (r);
		if (r->no)
			return NULL;
		if (kind > STELEMREF_KIND_COUNT) {
			r->no = "method code";
			return NULL;
		}
		m = kind ? mono_marshal_get_virtual_stelemref_wrapper ((MonoStelemrefKind) (kind - 1)) : mono_marshal_get_stelemref ();
		break;
	}
	default:
		r->no = "method code";
		return NULL;
	}
	if (cr_failed (r, error))
		return NULL;
	if (m && !r->no && !r->absent)
		mono_method_signature_internal (m);
	return m;
}

static MonoClassField *
cr_field (WjCir *r)
{
	MonoClass *k = cr_class (r);
	guint32 idx = cr_num (r);
	if (!k)
		return NULL;
	mono_class_setup_fields (k);
	if (idx >= mono_class_get_field_count (k)) {
		r->no = "field index";
		return NULL;
	}
	return &m_class_get_fields (k) [idx];
}

static void
cr_functype (WjCir *r, WasmFuncType *ft)
{
	guint32 k;
	memset (ft, 0, sizeof (*ft));
	ft->nparams = cr_num (r);
	if (ft->nparams > WASM_FUNCTYPE_MAX_PARAMS) {
		r->no = "function type";
		ft->nparams = 0;
	}
	for (k = 0; k < ft->nparams; ++k)
		ft->params [k] = (WasmValtype) cr_u8 (r);
	ft->ret = (WasmValtype) cr_u8 (r);
}

/* The table slot a direct call to M goes through, whose type is CT: its own, or one reserved for when it is compiled. */
static int
cr_fslot (WjCir *r, MonoMethod *m, const WasmFuncType *ct)
{
	int f, d;
	WjRegEntry *re;
	if (m == r->self)
		return r->self_f;
	f = mono_wasm_jit_get_callee_fslot (m);
	if (f <= 0)
		f = wj_lazy_reserve (m, mono_method_signature_internal (m), FALSE, ct);
	if (f <= 0) {
		r->no = "callee without a slot";
		return 0;
	}
	d = wj_desc_for_fslot (f);
	re = d > 0 ? wj_reg_at (d - 1) : NULL;
	if (re && re->f_sig_id != wj_functype_hash (ct)) {
		r->no = "callee's type";
		return 0;
	}
	return f;
}

static MonoVTable *
cr_vtable (WjCir *r, MonoClass *k)
{
	ERROR_DECL (error);
	MonoVTable *vt = k && !r->no && !r->absent ? mono_class_vtable_checked (k, error) : NULL;
	return cr_failed (r, error) ? NULL : vt;
}

/* The string every ldstr of S's text loads. */
static MonoString *
wj_ci_intern (MonoString *s, MonoError *error)
{
	HANDLE_FUNCTION_ENTER ();
	MonoStringHandle h = mono_string_intern_checked (MONO_HANDLE_NEW (MonoString, s), error);
	HANDLE_FUNCTION_RETURN_OBJ (h);
}

/* This session's value of a symbol; VAL holds those before it, which it can refer to. */
static guint32
cr_sym_value (WjCir *r, int kind, const guint32 *val, guint32 nval)
{
	ERROR_DECL (error);
#define WJ_PRIOR(out) do { guint32 _i = cr_num (r); if (_i >= nval) { r->no = "symbol index"; return 0; } (out) = (gpointer) (gsize) val [_i]; } while (0)
	switch (kind) {
	case WJ_SYM_CLASS:
		return (guint32) (gsize) cr_class (r);
	case WJ_SYM_IID: case WJ_SYM_IID_BYTE: case WJ_SYM_IID_BIT: {
		MonoClass *k = cr_class (r);
		guint32 iid;
		if (!k)
			return 0;
		mono_class_init_internal (k);
		iid = m_class_get_interface_id (k);
		return kind == WJ_SYM_IID ? iid : kind == WJ_SYM_IID_BYTE ? iid >> 3 : 1u << (iid & 7);
	}
	case WJ_SYM_VTABLE:
		return (guint32) (gsize) cr_vtable (r, cr_class (r));
	case WJ_SYM_METHOD:
		return (guint32) (gsize) cr_method (r);
	case WJ_SYM_HANDLE:
		return (guint32) (gsize) cr_type (r);
	case WJ_SYM_PATCH + MONO_PATCH_INFO_IMAGE:
		return (guint32) (gsize) cr_image (r);
	case WJ_SYM_IMETHOD: {
		MonoMethod *m = cr_method (r);
		return m == r->self ? (guint32) (gsize) r->self_im : m ? (guint32) (gsize) mono_interp_get_imethod (m) : 0;
	}
	case WJ_SYM_METHOD_HASH: {
		MonoMethod *m = cr_method (r);
		return m ? wj_mcache_bhash (m) : 0;
	}
	case WJ_SYM_RGCTX: {   /* the last argument of a call to m's precompiled body */
		extern gboolean mono_wasm_jit_aot_call_target (MonoMethod *m, gpointer *out_addr, gpointer *out_rgctx, gboolean *out_has_extra_arg);
		MonoMethod *m = cr_method (r);
		gpointer addr = NULL, rgctx = NULL;
		gboolean extra = FALSE;
		if (m && (!mono_wasm_jit_aot_call_target (m, &addr, &rgctx, &extra) || !extra))
			r->no = "precompiled callee";
		return (guint32) (gsize) rgctx;
	}
	case WJ_SYM_PATCH + MONO_PATCH_INFO_METHOD_RGCTX: {
		MonoMethod *m = cr_method (r);
		return m ? (guint32) (gsize) mini_method_get_rgctx (m) : 0;
	}
	case WJ_SYM_CHA_OWN: {
		MonoMethod *m = cr_method (r);
		gint32 *w = m ? mono_class_cha_word (m) : NULL;
		if (m && !w)
			r->no = "override word";
		return (guint32) (gsize) w;
	}
	case WJ_SYM_CHA: {   /* a word of this body's own, which any of the methods' overrides sets */
		guint32 n = cr_num (r), k;
		gint32 *w = mono_class_cha_dep_word_new ();
		for (k = 0; k < n && !r->no && !r->absent; ++k) {
			MonoMethod *m = cr_method (r);
			if (m)
				mono_class_cha_dep_register (m, w);
		}
		if (w && *w)
			wj_ci_overridden++;
		if (!w)
			r->no = "override word";
		return (guint32) (gsize) w;
	}
	case WJ_SYM_FSLOT: {
		MonoMethod *m = cr_method (r);
		WasmCallInfo ci;
		int f;
		if (!m)
			return 0;
		mono_wasm_get_call_info (mono_method_signature_internal (m), &ci);
		if (!ci.valid || !wj_ftype_add_sp (&ci.ftype)) {
			r->no = "callee's type";
			return 0;
		}
		f = cr_fslot (r, m, &ci.ftype);
		if (f > 0)
			wj_result_add_direct_dep (r->res, f, wj_functype_hash (&ci.ftype), m);
		return (guint32) f;
	}
	case WJ_SYM_PATCH + MONO_PATCH_INFO_FIELD:
		return (guint32) (gsize) cr_field (r);
	case WJ_SYM_SFLDA: {
		MonoClassField *f = cr_field (r);
		MonoVTable *vt = cr_vtable (r, f ? m_field_get_parent (f) : NULL);
		return vt ? (guint32) (gsize) mono_static_field_get_addr (vt, f) : 0;
	}
	case WJ_SYM_SPECIAL_STATIC: case WJ_SYM_TLS_ARRAY: case WJ_SYM_TLS_OFFSET: {
		MonoClassField *f = cr_field (r);
		MonoVTable *vt = cr_vtable (r, f ? m_field_get_parent (f) : NULL);
		guint32 v = vt ? GPOINTER_TO_UINT (mono_special_static_field_get_offset (f, error)) : 0;
		if (cr_failed (r, error))
			return 0;
		if (kind != WJ_SYM_SPECIAL_STATIC && (v & 0x80000000)) {   /* a context-static: not in the thread's data */
			r->no = "field is not thread-static";
			return 0;
		}
		return kind == WJ_SYM_TLS_ARRAY ? (v & 0x3f) * TARGET_SIZEOF_VOID_P : kind == WJ_SYM_TLS_OFFSET ? (v >> 6) & 0x1ffffff : v;
	}
	case WJ_SYM_LITERAL: {
		extern gpointer mono_wasm_jit_intern_literal (MonoObject *o);
		MonoObject *volatile o = NULL;   /* on the stack, which the collector scans */
		if (cr_u8 (r) == 'S') {
			guint32 n = cr_num (r);
			const guint8 *c = cr_bytes (r, n * 2);
			gunichar2 *t;
			if (!c)
				return 0;
			t = (gunichar2 *) g_malloc (n * 2 + 2);
			memcpy (t, c, n * 2);
			o = (MonoObject *) mono_string_new_utf16_checked (t, (gint32) n, error);
			g_free (t);
			if (is_ok (error))
				o = (MonoObject *) wj_ci_intern ((MonoString *) o, error);
		} else {
			MonoType *t = cr_type (r);
			if (!t)
				return 0;
			o = (MonoObject *) mono_type_get_object_checked (t, error);
		}
		if (cr_failed (r, error) || !o)
			return 0;
		return (guint32) (gsize) mono_wasm_jit_intern_literal (o);
	}
	case WJ_SYM_IC_VIRTUAL: {
		extern gpointer mono_wasm_jit_alloc_ic (int delegate_site, MonoMethod *caller, MonoMethod *base);
		MonoMethod *m = cr_method (r);
		return m ? (guint32) (gsize) mono_wasm_jit_alloc_ic (!strcmp (m->name, "Invoke") &&
			m_class_get_parent (m->klass) == mono_defaults.multicastdelegate_class, r->self, m) : 0;
	}
	case WJ_SYM_IC_AOT: {
		extern gpointer mono_wasm_jit_alloc_aot_ic (void);
		return (guint32) (gsize) mono_wasm_jit_alloc_aot_ic ();
	}
	case WJ_SYM_SITE_ID: case WJ_SYM_SITE_VPIC: case WJ_SYM_SITE_DPIC: {
		extern int mono_wasm_jit_vcall_ways;
		gpointer vic;
		guint32 id;
		WJ_PRIOR (vic);
		if (vic == (gpointer) wj_ci_nobody)
			return 0;
		id = mono_wasm_jit_vcall_pic_site_id (vic);
		return kind == WJ_SYM_SITE_ID ? id : id * (guint32) mono_wasm_jit_vcall_ways *
			(guint32) (kind == WJ_SYM_SITE_VPIC ? mono_wasm_jit_vcall_pic_stride () : mono_wasm_jit_delegate_pic_stride ());
	}
	case WJ_SYM_VSLOW: {
		gpointer vic, aic = NULL;
		guint32 a;
		MonoMethod *m;
		int ways, slot;
		WJ_PRIOR (vic);
		a = cr_num (r);
		if (a > nval) {
			r->no = "symbol index";
			return 0;
		}
		if (a)
			aic = (gpointer) (gsize) val [a - 1];
		m = cr_method (r);
		ways = (int) cr_num (r);
		slot = cr_snum (r);
		if (!m || r->no || vic == (gpointer) wj_ci_nobody)
			return 0;
		return (guint32) (gsize) wj_vslow_desc (vic, aic, m, (int) mono_wasm_jit_vcall_pic_site_id (vic), ways, slot);
	}
	case WJ_SYM_S2_COUNT: {
		gboolean root = cr_u8 (r) != 0;
		MonoMethod *m = cr_method (r);
		gint32 il = cr_snum (r);
		MonoMethodHeader *h = m && !r->no ? mono_method_get_header_checked (m, error) : NULL;
		WjS2Rec *rec;
		if (cr_failed (r, error) || !h)
			return 0;
		rec = wj_s2_get (root ? r->self : NULL, h->code, il);
		mono_metadata_free_mh (h);
		if (!rec)
			r->no = "counter";
		return rec ? (guint32) (gsize) &rec->count : 0;
	}
	case WJ_SYM_OSR: {
		extern gpointer mono_wasm_jit_osr_entry_for (gpointer im, MonoMethod *method, MonoMethodHeader *header, int il_offset);
		guint32 at = cr_num (r), il = cr_num (r);
		MonoMethodHeader *h = mono_method_get_header_checked (r->self, error);
		gpointer e = cr_failed (r, error) || !h ? NULL : mono_wasm_jit_osr_entry_for (r->self_im, r->self, h, (int) il);
		if (h)
			mono_metadata_free_mh (h);
		if (!e)
			r->no = "loop entry";
		return (guint32) (gsize) e + at;
	}
	case WJ_SYM_EH_TABLE: {
		WasmEhTable *t = (WasmEhTable *) g_malloc0 (sizeof (WasmEhTable));   /* never freed, like the emitter's */
		int k;
		t->method = r->self;
		t->body = r->self_im;
		t->name = g_strdup (r->body->name);
		t->nbbs = (gint32) cr_num (r);
		t->nclauses = (gint32) cr_num (r);
		t->root_size = (gint32) cr_num (r);
		t->ninst = (gint32) cr_num (r);
		if (r->no || (guint32) t->nbbs > 1u << 20 || (guint32) t->nclauses > 1u << 16 || (guint32) t->ninst > 1u << 16) {
			r->no = "exception table";
			return 0;
		}
		t->il_offsets = (gint32 *) g_malloc0 (sizeof (gint32) * MAX (t->nbbs, 1));
		for (k = 0; k < t->nbbs; ++k)
			t->il_offsets [k] = cr_snum (r);
		if (t->ninst)
			t->inst = (gint32 *) g_malloc0 (sizeof (gint32) * 3 * t->ninst);
		for (k = 0; k < t->ninst * 3; ++k)
			t->inst [k] = cr_snum (r);
		t->clauses = (WasmEhClause *) g_malloc0 (sizeof (WasmEhClause) * MAX (t->nclauses, 1));
		for (k = 0; k < t->nclauses && !r->no && !r->absent; ++k) {
			WasmEhClause *c = &t->clauses [k];
			c->flags = (gint16) cr_num (r);
			c->try_start = cr_snum (r);
			c->try_len = cr_snum (r);
			c->handler_bbidx = cr_snum (r);
			if (cr_u8 (r))
				c->catch_class = cr_class (r);
		}
		return (guint32) (gsize) t;
	}
	case WJ_SYM_PATCH + MONO_PATCH_INFO_DELEGATE_INFO: {
		MonoClass *k = cr_class (r);
		gboolean virt = cr_u8 (r) != 0;
		MonoMethod *m = cr_u8 (r) ? cr_method (r) : NULL;
		return k && !r->no && !r->absent ? (guint32) (gsize) mono_create_delegate_trampoline_info (k, m, virt) : 0;
	}
	case WJ_SYM_PATCH + MONO_PATCH_INFO_CASTCLASS_CACHE:   /* the class that last passed there */
	case WJ_SYM_WORD:
		return (guint32) (gsize) wj_word_alloc ();
	case WJ_SYM_RETIRED:
		return (guint32) (gsize) g_new0 (gint32, 1);   /* never freed: the code holds its address */
	case WJ_SYM_DEP_WORD:
		return (guint32) (gsize) mono_class_cha_dep_word_new ();
	case WJ_SYM_PATCH + MONO_PATCH_INFO_GC_CARD_TABLE_ADDR: {
		int bits;
		gpointer mask;
		return (guint32) (gsize) mono_gc_get_card_table (&bits, &mask);
	}
	default:
		r->no = "symbol kind";
		return 0;
	}
#undef WJ_PRIOR
}

static guint32
wj_ci_leb (guint8 *d, int enc, guint32 v)
{
	guint32 n = 0;
	if (enc == WASM_CONST_MEMARG) {
		for (; v >= 0x80; v >>= 7)
			d [n++] = (guint8) (v | 0x80);
		d [n++] = (guint8) v;
	} else {
		gint64 s = enc == WASM_CONST_I32 ? (gint64) (gint32) v : (gint64) v;
		for (;;) {
			guint8 c = (guint8) (s & 0x7f);
			s >>= 7;
			if ((s == 0 && !(c & 0x40)) || (s == -1 && (c & 0x40))) {
				d [n++] = c;
				break;
			}
			d [n++] = c | 0x80;
		}
	}
	return n;
}

/* Where an offset of the recording lies now: SHIFT [k] is how much the first k immediates grew. */
static guint32
wj_ci_map (const guint32 *off, const gint32 *shift, guint32 n, guint32 at)
{
	guint32 lo = 0, hi = n;
	while (lo < hi) {   /* the number of immediates that begin before `at` */
		guint32 mid = (lo + hi) / 2;
		if (off [mid] < at)
			lo = mid + 1;
		else
			hi = mid;
	}
	return at + (guint32) shift [lo];
}

static void
cr_buf (WjCir *r, WasmBuf *b, const guint32 *val, guint32 nval, const WasmFuncType *self_ft)
{
	guint32 len = cr_num (r), n, k, at, grow = 0, nr, nh;
	guint32 *off;
	gint32 *shift;
	guint8 *olen, (*leb) [10], *nlen, *w;
	const guint8 *code;
	wasm_buf_init (b);
	if (!len || r->no)
		return;
	b->n_ctl = cr_num (r);
	b->n_loop = cr_num (r);
	b->n_call = cr_num (r);
	n = cr_num (r);
	if (r->no || n > len || len > (1u << 26)) {
		r->no = r->no ? r->no : "buffer size";
		return;
	}
	off = (guint32 *) g_malloc (sizeof (guint32) * (n + 1));
	shift = (gint32 *) g_malloc0 (sizeof (gint32) * (n + 1));
	olen = (guint8 *) g_malloc (n + 1);
	nlen = (guint8 *) g_malloc (n + 1);
	leb = (guint8 (*) [10]) g_malloc (10 * (n + 1));
	for (k = 0, at = 0; k < n && !r->no; ++k) {
		guint32 enc, s, delta;
		off [k] = at + cr_num (r);
		olen [k] = (guint8) cr_u8 (r);
		enc = cr_u8 (r);
		s = cr_num (r);
		delta = cr_num (r);
		if (s >= nval || off [k] + olen [k] > len || enc > WASM_CONST_MEMARG) {
			r->no = "immediate";
			break;
		}
		nlen [k] = (guint8) wj_ci_leb (leb [k], (int) enc, val [s] + delta);
		at = off [k] + olen [k];
		grow += nlen [k];
		shift [k + 1] = shift [k] + (gint32) nlen [k] - (gint32) olen [k];
	}
	if (!r->no) {
		b->len = b->cap = (guint32) ((gint32) len + shift [n]);
		b->data = w = (guint8 *) g_malloc (b->len);
		code = cr_bytes (r, b->len - grow);
		for (k = 0, at = 0; code && k <= n; ++k) {
			guint32 run = (k < n ? off [k] : len) - at;
			memcpy (w, code, run);
			w += run;
			code += run;
			if (k < n) {
				memcpy (w, leb [k], nlen [k]);
				w += nlen [k];
				at = off [k] + olen [k];
			}
		}
	}
	nr = r->no ? 0 : cr_num (r);
	if (nr > len)
		r->no = "holes";
	if (nr && !r->no) {
		b->relocs = g_new0 (WasmRelocs, 1);
		b->relocs->r = g_new0 (WasmReloc, nr);
		b->relocs->n = b->relocs->cap = nr;
	}
	for (k = 0, at = 0; k < nr && !r->no; ++k) {
		WasmReloc *e = &b->relocs->r [k];
		guint32 kind, kd;
		at += cr_num (r);
		kind = cr_num (r);
		e->off = wj_ci_map (off, shift, n, at);
		e->kind = (guint16) kind;
		e->tpool = (guint16) cr_num (r);
		e->site_il = cr_snum (r);
		e->site_inl = (guint16) cr_num (r);
		kd = cr_num (r);
		if (kd & WASM_SITE_KD_MASK) {
			guint32 d = e->off - wj_ci_map (off, shift, n, at - (kd & WASM_SITE_KD_MASK));
			e->site_kd = d <= WASM_SITE_KD_MASK ? (guint16) (d | (kd & WASM_SITE_KD_CLOSED)) : 0;
		}
		if (cr_u8 (r))
			e->edge_cnt = (guint32) (gsize) wj_word_alloc ();
		if (e->tpool >= 2 + r->body->nextra) {
			r->no = "hole's type";
		} else if (kind == WASM_RELOC_CALL) {
			MonoMethod *m = NULL;
			CR_ENTRY (r, m = cr_method (r));
			if (r->no)
				break;
			if (r->absent || !m) {   /* never reached (wj_ci_kind_may_be_dead): any function will do */
				r->absent = FALSE;
				e->kind = WASM_RELOC_HELPER_CI;
				e->table_index = (guint32) (gsize) &mono_wasm_jit_scratch;
				e->edge_cnt = 0;
				wj_ci_dead_used++;
			} else {
				e->sym = m;
				e->table_index = (guint32) cr_fslot (r, m, e->tpool == 0 ? self_ft : &r->body->extra_types [e->tpool - 2]);
			}
		} else if (kind == WJ_CI_RELOC_VSLOW) {
			WasmFuncType ft;
			int retnorm, slot;
			cr_functype (r, &ft);
			retnorm = (int) cr_num (r);
			slot = r->no ? 0 : wj_vslow_slot (&ft, retnorm);
			e->kind = WASM_RELOC_HELPER;
			e->table_index = (guint32) slot;
			if (slot <= 0)
				r->no = "slow-call stub";
		} else if (kind == WASM_RELOC_SELF) {
			e->table_index = (guint32) r->self_f;
		} else {
			e->table_index = cr_num (r);
		}
	}
	nh = r->no ? 0 : cr_num (r);
	if (nh > len)
		r->no = "hints";
	if (nh && !r->no) {
		b->hints = g_new0 (WasmHints, 1);
		b->hints->off = g_new0 (guint32, nh);
		b->hints->val = g_new0 (guint8, nh);
		b->hints->n = b->hints->cap = nh;
		for (k = 0, at = 0; k < nh; ++k) {
			at += cr_num (r);
			b->hints->off [k] = wj_ci_map (off, shift, n, at);
			b->hints->val [k] = (guint8) cr_u8 (r);
		}
	}
	g_free (off); g_free (shift); g_free (olen); g_free (nlen); g_free (leb);
}

/* Whether what the body assumes holds in this session; reads it from R, which is at the assumptions. */
static void
cr_check_assumptions (WjCir *r)
{
	guint32 n = cr_num (r), k;
	for (k = 0; k < n && !r->no; ++k) {
		int kind = (int) cr_u8 (r);
		MonoClass *c = NULL;
		MonoClassField *f = NULL;
		MonoMethod *m = NULL;
		gint64 v = 0;
		CR_ENTRY (r, {
			if (kind == WJ_ASSUME_INIT)
				c = cr_class (r);
			else if (kind == WJ_ASSUME_FOLD) {
				v = (gint64) cr_num (r);
				v |= (gint64) ((guint64) cr_num (r) << 32);
				f = cr_field (r);
			} else
				m = cr_method (r);
		});
		if (r->no)
			return;
		if (r->absent) {
			r->absent = FALSE;
			continue;
		}
		if (kind == WJ_ASSUME_INIT) {
			MonoVTable *vt = c ? mono_class_try_get_vtable (c) : NULL;
			if (!vt || !vt->initialized) {
				r->no = "class not initialized yet";
				if (wj_ci_wait_init++ < 40)
					printf ("[wasm-jit code-image] waits for %s.%s: %s\n", c ? m_class_get_name_space (c) : "", c ? m_class_get_name (c) : "?",
						r->body->name);
			}
		} else if (kind == WJ_ASSUME_FOLD) {
			MonoVTable *vt = f ? mono_class_try_get_vtable (m_field_get_parent (f)) : NULL;
			if (!vt || !vt->initialized || wj_ro_field_value (mono_static_field_get_addr (vt, f), f->type->type) != v)
				r->no = "constant field differs";
		} else if (kind == WJ_ASSUME_NOGC) {
			if (!wj_fslot_is_nogc (m == r->self ? r->self_f : mono_wasm_jit_get_callee_fslot (m)))
				r->no = "callee may collect";
		}
		/* WJ_ASSUME_CHA: the words are resolved to answer it (WJ_SYM_CHA, WJ_SYM_DEP_WORD) */
	}
}

static void
cr_register_deps (const WjCir *at, gint32 *word)
{
	WjCir r = *at;
	guint32 n = cr_num (&r), k;
	for (k = 0; k < n && !r.no; ++k) {
		int kind = (int) cr_u8 (&r);
		MonoMethod *m = NULL;
		CR_ENTRY (&r, {
			if (kind == WJ_ASSUME_CHA)
				m = cr_method (&r);
		});
		if (m)
			mono_class_cha_dep_register (m, word);
		else if (kind == WJ_ASSUME_CHA)   /* a method that is not there: nothing would say when it is not the only one */
			mono_atomic_store_i32 (word, 1);
		r.absent = FALSE;
	}
	if (r.no)
		mono_atomic_store_i32 (word, 1);
}

/* The file is a unit's: use it if the module this thread was given is that one. Without it only the bodies that are whole in the
 * file are used. */
static void
wj_cu_open (const char *path)
{
	const WjCiHdr *h = (const WjCiHdr *) wj_ci_file;
	guint32 at = (guint32) (sizeof (WjCiHdr) + sizeof (WjCiEnt) * h->n), id, k, t, *off, *start;
	const WjCuHdr *u = (const WjCuHdr *) (wj_ci_file + at);
	const WjCuMember *m = (const WjCuMember *) (u + 1);
	if (at + sizeof (WjCuHdr) > wj_ci_file_len || u->n > (wj_ci_file_len - at - sizeof (WjCuHdr)) / sizeof (WjCuMember) || u->twins > u->n ||
	    u->words_addr != (guint32) (gsize) wj_cu_word || u->words > WJ_CU_WORDS) {
		printf ("[wasm-jit code-image] %s: the code unit does not fit this build\n", path);
		return;
	}
	id = (guint32) EM_ASM_INT ({
		try {
			var m = globalThis.__monoCodeUnit;
			return m ? new DataView (WebAssembly.Module.customSections (m, "wjcu")[0]).getInt32 (0, true) : 0;
		} catch (e) {
			return 0;
		}
	});
	if (id != u->id) {
		printf ("[wasm-jit code-image] %s: %s\n", path, id ? "the code unit's module is another one" : "the code unit's module is not here");
		return;
	}
	off = g_new (guint32, u->n + u->twins);
	start = g_new (guint32, u->n + u->twins);
	for (k = 0, t = u->n; k < u->n; ++k) {
		off [k] = m [k].f_off;
		start [k] = m [k].f_start;
		if (m [k].g_off && t < u->n + u->twins) {
			off [t] = m [k].g_off;
			start [t++] = m [k].g_start;
		}
	}
	wj_cu_payload = wj_payload_new ();
	mono_wasm_stackwalk_unit_note (wj_cu_payload, (int) t, off, start);
	g_free (off);
	g_free (start);
	wj_cu_member = m;
	wj_cu = u;
}

/* Reads the file named by MONO_WASM_JIT_CODE_IMAGE_FILE once it is there. The compile section serializes this. */
static void
wj_ci_open (void)
{
	static const char *path;
	const WjCiHdr *h;
	FILE *f;
	long len;
	size_t got = 0;
	if (!path)
		path = g_getenv ("MONO_WASM_JIT_CODE_IMAGE_FILE");
	if (!path || !*path) {
		wj_ci_file_state = -1;
		return;
	}
	f = fopen (path, "rb");
	if (!f)
		return;   /* the app has not put it there yet */
	wj_ci_file_state = -1;
	WJ_JS_BLOCKING_BEGIN (__wj_cookie, __wj_sd, __wj_entered);
	fseek (f, 0, SEEK_END);
	len = ftell (f);
	fseek (f, 0, SEEK_SET);
	if (len > (long) sizeof (WjCiHdr) && len < (1l << 28)) {
		wj_ci_file = (guint8 *) malloc ((size_t) len);
		got = wj_ci_file ? fread (wj_ci_file, 1, (size_t) len, f) : 0;
	}
	fclose (f);
	WJ_JS_BLOCKING_END (__wj_cookie, __wj_sd, __wj_entered);
	h = (const WjCiHdr *) wj_ci_file;
	if (!h || got != (size_t) len || (memcmp (h->magic, "WJCI0002", 8) && memcmp (h->magic, "WJCU0001", 8)) ||
	    h->n > ((guint32) len - sizeof (WjCiHdr)) / sizeof (WjCiEnt)) {
		printf ("[wasm-jit code-image] %s: not usable (%ld bytes, read %ld)\n", path, len, (long) got);
	} else if (h->session != wj_ci_session ()) {
		printf ("[wasm-jit code-image] %s: recorded by another build or under other settings (%016llx, this is %016llx)\n", path,
			(unsigned long long) h->session, (unsigned long long) wj_ci_session ());
	} else {
		int k;
		for (k = 0; k < (int) G_N_ELEMENTS (wj_ci_nobody); ++k)
			wj_ci_nobody [k] = 1;
		wj_ci_file_len = (guint32) len;
		wj_ci_tried = g_new0 (guint8, h->n + 1);
		if (!memcmp (h->magic, "WJCU0001", 8))
			wj_cu_open (path);
		mono_memory_barrier ();
		wj_ci_file_state = 1;
		printf ("[wasm-jit code-image] %s: %u bodies, %ld bytes\n", path, h->n, len);
		return;
	}
	free (wj_ci_file);
	wj_ci_file = NULL;
}

static void
wj_ci_refuse (const char *why)
{
	int k;
	for (k = 0; k < (int) G_N_ELEMENTS (wj_ci_refused) - 1 && wj_ci_refused [k].why && strcmp (wj_ci_refused [k].why, why); ++k)
		;
	wj_ci_refused [k].why = why;
	wj_ci_refused [k].n++;
}

static void
cr_sites (WjCir *r, WasmSites *st)
{
	guint32 n = cr_num (r), k, at = 0;
	memset (st, 0, sizeof (*st));
	if (r->no || !n)
		return;
	if (n > (guint32) (r->end - r->p)) {
		r->no = "call sites";
		return;
	}
	st->off = g_new (guint32, n);
	st->il = g_new (gint32, n);
	st->inl = g_new (guint16, n);
	st->kd = g_new (guint16, n);
	for (k = 0; k < n; ++k) {
		st->off [k] = at += cr_num (r);
		st->il [k] = cr_snum (r);
		st->inl [k] = (guint16) cr_num (r);
		st->kd [k] = (guint16) cr_num (r);
	}
	st->n = st->cap = n;
}

/* What the unit's member reads and calls, for this session: VAL, then the slot of each of its calls, which are dependencies the
 * way wj_asm_resolve_body makes them. Nothing runs the member before it is registered. Returns its number. */
static guint32
cr_unit (WjCir *r, const guint32 *val, guint32 nval, const WasmFuncType *self_ft, WasmSites *f_sites, WasmSites *g_sites)
{
	guint32 ix = cr_num (r), n = cr_num (r), k, *w;
	if (r->no)
		return 0;
	if (!wj_cu || ix >= wj_cu->n || wj_cu_member [ix].word0 > wj_cu->words || n > wj_cu->words || nval > wj_cu->words - wj_cu_member [ix].word0 ||
	    n > wj_cu->words - wj_cu_member [ix].word0 - nval) {
		r->no = wj_cu ? "code unit's member" : "no code unit";
		return 0;
	}
	w = &wj_cu_word [wj_cu_member [ix].word0];
	memcpy (w, val, sizeof (guint32) * nval);
	for (w += nval, k = 0; k < n && !r->no; ++k) {
		guint32 t = cr_num (r);
		if (!t) {
			WasmFuncType ft;
			int retnorm, slot;
			cr_functype (r, &ft);
			retnorm = (int) cr_num (r);
			slot = r->no ? 0 : wj_vslow_slot (&ft, retnorm);
			if (slot <= 0)
				r->no = r->no ? r->no : "slow-call stub";
			w [k] = (guint32) slot;
		} else if (t - 1 >= 2 + r->body->nextra) {
			r->no = "hole's type";
		} else {
			const WasmFuncType *ft = t == 1 ? self_ft : &r->body->extra_types [t < 3 ? 0 : t - 3];
			MonoMethod *m = NULL;
			CR_ENTRY (r, m = cr_method (r));
			if (r->no)
				break;
			w [k] = 0;
			if (r->absent || !m) {   /* never reached (wj_ci_kind_may_be_dead) */
				r->absent = FALSE;
				wj_ci_dead_used++;
			} else {
				w [k] = (guint32) cr_fslot (r, m, ft);
				if (!r->no)
					wj_result_add_direct_dep (r->res, (int) w [k], wj_functype_hash (ft), m);
			}
		}
	}
	cr_sites (r, f_sites);
	if (!r->no)
		cr_sites (r, g_sites);
	return ix;
}

/* The saved body E for METHOD, installed; FALSE with the reason in *NO: compile it. */
static gboolean
wj_ci_use (const WjCiEnt *e, MonoMethod *method, MonoWasmJitResult *res, const char **no)
{
	extern int mono_wasm_jit_reserve_self (MonoMethod *m, int *e_out, int *f_out);
	extern int mono_wasm_jit_register (MonoMethod *, int, int, void *, int, guint32, gboolean, const int *, const guint32 *, MonoMethod *const *, int, guint32);
	extern int mono_wasm_jit_reemit_validate;
	WjCir r, assumptions;
	const guint8 *start = wj_ci_file + e->off;
	guint32 nsym, symlen, k, flags, nedge, *val = NULL;
	const guint8 *syms;
	WasmFuncType self_ft, pft;
	WjBody *b = NULL;
	MonoMethod *m;
	MonoAssemblyLoadContext *alc;
	int tier, e_slot = 0, f_slot = 0;
	guint32 dep_word = 0, member = 0;
	gboolean in_unit;
	WasmSites unit_sites [2];
	WasmBuf out;
	char ierr [512];
	gboolean ok = FALSE;

	memset (&r, 0, sizeof (r));
	memset (&out, 0, sizeof (out));
	memset (unit_sites, 0, sizeof (unit_sites));
	alc = mono_image_get_alc (m_class_get_image (method->klass));
	if (alc == mono_alc_get_default ())
		alc = NULL;
	r.p = start;
	r.end = start + e->len;
	r.self = method;
	r.res = res;
	{ const guint8 *mg = cr_bytes (&r, 4);
	  guint32 magic = 0;
	  if (mg)
		memcpy (&magic, mg, 4);
	  if (magic != WJ_CI_MAGIC) {
		*no = "format";
		return FALSE;
	  } }
	r.nimg = cr_num (&r);
	if (r.nimg > G_N_ELEMENTS (r.img)) {
		*no = "images";
		return FALSE;
	}
	for (k = 0; k < r.nimg; ++k) {
		const guint8 *guid;
		cr_bytes (&r, cr_num (&r));   /* its name, for a reader */
		guid = cr_bytes (&r, 16);
		r.img [k] = guid ? wj_ci_image (guid, m_class_get_image (method->klass), &alc) : NULL;
		r.img_referenced [k] = (guint8) cr_u8 (&r);
	}
	nsym = cr_num (&r);
	symlen = cr_num (&r);
	syms = cr_bytes (&r, symlen);
	if (r.no || nsym > e->len) {
		*no = "format";
		return FALSE;
	}
	m = cr_method (&r);
	if (m != method) {
		*no = r.no ? r.no : "method";
		return FALSE;
	}
	r.self_im = mono_interp_get_imethod (method);
	tier = (int) cr_u8 (&r);
	flags = cr_u8 (&r);
	in_unit = (flags & 0x80) != 0;
	if (in_unit && !wj_cu) {
		*no = "no code unit";
		return FALSE;
	}

	r.body = b = g_new0 (WjBody, 1);
	b->method = method;
	b->name = mono_method_get_full_name (method);
	b->body_imethod = r.self_im;
	b->uses_calls = flags & 1;
	b->uses_eh_tag = (flags >> 1) & 1;
	b->t1down = (flags >> 3) & 1;
	b->nparams = cr_num (&r);
	if (b->nparams > WASM_FUNCTYPE_MAX_PARAMS) {
		r.no = "parameters";
		goto done;
	}
	memset (&self_ft, 0, sizeof (self_ft));
	self_ft.nparams = b->nparams;
	for (k = 0; k < b->nparams; ++k)
		self_ft.params [k] = b->param_types [k] = (WasmValtype) cr_u8 (&r);
	self_ft.ret = b->ret_type = (WasmValtype) cr_u8 (&r);
	for (k = 0; k < 4; ++k) {
		b->groups [k].count = cr_num (&r);
		b->groups [k].type = (WasmValtype) cr_u8 (&r);
	}
	b->nextra = cr_num (&r);
	if (b->nextra > WJ_EXTRA_TYPES_MAX) {
		r.no = "types";
		goto done;
	}
	b->extra_types = g_new0 (WasmFuncType, b->nextra + 1);
	for (k = 0; k < b->nextra; ++k)
		cr_functype (&r, &b->extra_types [k]);
	b->eh_tpool = cr_snum (&r);
	b->nglobals = cr_num (&r);
	{ guint32 alen = cr_num (&r);   /* the assumptions, in front of what resolving would create for nothing */
	  assumptions = r;
	  if (!cr_bytes (&r, alen))
		goto done;
	  assumptions.end = r.p;
	  assumptions.self_f = 0; }

	if (!mono_wasm_jit_reserve_self (method, &e_slot, &f_slot) || e_slot <= 0 || f_slot <= 0) {
		r.no = "table full";
		goto done;
	}
	if (wj_lazy_pool_ft (f_slot, &pft) && !functype_eq (&pft, &self_ft)) {
		r.no = "own type differs";
		goto done;
	}
	r.self_f = f_slot;
	{ WjCir c = assumptions;
	  c.self_f = f_slot;
	  cr_check_assumptions (&c);
	  if (c.no) {
		r.no = c.no;
		goto done;
	  } }

	val = g_new0 (guint32, nsym + 1);
	{ WjCir s = r;
	  s.p = syms;
	  s.end = syms + symlen;
	  for (k = 0; k < nsym && !s.no; ++k) {
		int kind = (int) cr_num (&s);
		CR_ENTRY (&s, val [k] = cr_sym_value (&s, kind, val, k));
		if (s.absent && !s.no) {
			if (!wj_ci_kind_may_be_dead (kind))
				s.no = "assembly not loaded yet";
			val [k] = wj_ci_kind_is_number (kind) ? 0 : (guint32) (gsize) wj_ci_nobody;
			wj_ci_dead_used++;
		} else if (!s.no && !val [k] && !wj_ci_kind_is_number (kind))
			s.no = "symbol without a value";
		if (kind == WJ_SYM_DEP_WORD)
			dep_word = val [k];
	  }
	  if (s.no) {
		r.no = s.no;
		goto done;
	  } }
	if (dep_word) {
		cr_register_deps (&assumptions, (gint32 *) (gsize) dep_word);
		if (*(gint32 *) (gsize) dep_word)
			wj_ci_overridden++;
	}

	if (in_unit)
		member = cr_unit (&r, val, nsym, &self_ft, &unit_sites [0], &unit_sites [1]);
	else
		cr_buf (&r, &b->f_body, val, nsym, &self_ft);
	if (!r.no && !in_unit)
		cr_buf (&r, &b->e_body, val, nsym, &self_ft);
	if (!r.no && !in_unit)
		cr_buf (&r, &b->g_body, val, nsym, &self_ft);
	if (r.no)
		goto done;
	b->sw_ninl = (int) cr_num (&r);
	if (b->sw_ninl) {
		if ((guint32) b->sw_ninl > e->len) {
			r.no = "inlinees";
			goto done;
		}
		b->sw_inl = g_new0 (WjSwInl, b->sw_ninl + 1);
		for (k = 1; k <= (guint32) b->sw_ninl; ++k) {
			MonoMethod *im = NULL;
			CR_ENTRY (&r, im = cr_method (&r));
			r.absent = FALSE;
			b->sw_inl [k].method = im ? im : method;
			b->sw_inl [k].parent = (guint16) cr_num (&r);
			b->sw_inl [k].call_il = cr_snum (&r);
			if (im && mono_body_override_info (im, NULL, NULL))
				r.no = "inlinee's body replaced";
		}
	}
	nedge = in_unit ? 0 : cr_num (&r);
	if (nedge && !r.no && nedge <= e->len) {
		b->edges = g_new0 (WjEdge, nedge);
		for (k = 0; k < nedge && !r.no; ++k) {
			const WasmBuf *eb = cr_u8 (&r) ? &b->g_body : &b->f_body;
			guint32 j = cr_num (&r), weight = cr_num (&r);
			WjEdge *ed = &b->edges [b->nedges];
			if (!eb->relocs || j >= eb->relocs->n || !eb->relocs->r [j].edge_cnt)
				continue;
			ed->callee = eb->relocs->r [j].sym;
			ed->fslot = (gint32) eb->relocs->r [j].table_index;
			ed->wptr = (gint32 *) (gsize) eb->relocs->r [j].edge_cnt;
			ed->base = weight;
			b->nedges++;
		}
	}
	if (r.no)
		goto done;

	{
		WjAsmMember am;
		WjAsmPolicy pol;
		WjAsmDeps deps;
		WasmSites *sites [2] = { NULL, NULL };
		void *cached;
		guint32 payload;
		double inst_ms = 0;
		int di, sw_n = b->sw_ninl;
		const void *swi = b->sw_inl;
		const guint8 has_g = b->g_body.len > 0;
		gboolean validate_only;

		wasm_buf_init (&out);
		if (in_unit) {
			WjCuToken tok = { { 'W', 'J', 'C', 'T' }, member };
			wasm_bytes (&out, (const guint8 *) &tok, sizeof (tok));
		} else {
			wj_member_from_body (&am, b, f_slot);
			wj_asm_policy_init (&pol, FALSE);
			memset (&deps, 0, sizeof (deps));
			if (!wj_assemble (&am, 1, 1, &pol, &out, NULL, &deps, sites) || !out.len) {
				r.no = "framing";
				wj_sw_sites_free (sites, 2);
				goto done;
			}
			for (di = 0; di < deps.n; ++di)
				wj_result_add_direct_dep (res, deps.slot [di], deps.sig [di], deps.method [di]);
			wj_asm_deps_free (&deps);
		}
		if (res->direct_deps_truncated || wj_snap_stale (method)) {
			r.no = res->direct_deps_truncated ? "too many callees" : "body replaced";
			wj_sw_sites_free (sites, 2);
			goto done;
		}
		cached = g_malloc (out.len);
		memcpy (cached, out.data, out.len);
		payload = wj_payload_new ();
		if (in_unit) {
			mono_wasm_stackwalk_unit_member (wj_cu_payload, (int) member, method, b->body_imethod, &unit_sites [0], swi, sw_n);
			if (wj_cu_member [member].g_off) {   /* the twins' records follow the members', in order */
				guint32 t = 0;
				for (k = 0; k < member; ++k)
					t += wj_cu_member [k].g_off != 0;
				mono_wasm_stackwalk_unit_member (wj_cu_payload, (int) (wj_cu->n + t), method, b->body_imethod, &unit_sites [1], swi, sw_n);
			}
		} else {
			mono_wasm_stackwalk_module_note (payload, 1, &b->method, (gpointer const *) &b->body_imethod, (const WasmSites *const *) sites,
				&swi, &sw_n, has_g ? &has_g : NULL, (const guint8 *) cached, (int) out.len);
			wj_sw_sites_free (sites, 2);
		}
		/* the rules the emitter's own tail installs by (R322, phase 5) */
		validate_only = (mono_wasm_jit_reemit_validate && (wj_slot_is_installed (f_slot) || wj_slot_is_installed (e_slot))) ||
			wj_lazy_is_pool_slot (f_slot);
		ierr [0] = 0;
		if (!mono_wasm_jit_instantiate_local (validate_only ? -1 : e_slot, validate_only ? -1 : f_slot, cached, (int) out.len,
		                                      ierr, (int) sizeof (ierr), &inst_ms, payload)) {
			printf ("[wasm-jit code-image] INVALID %s: %s\n", b->name, ierr);
			r.no = "module refused";
			g_free (cached);
			goto done;
		}
		res->f_sig_id = wj_functype_hash (&self_ft);
		res->desc_id = mono_wasm_jit_register (method, e_slot, f_slot, cached, (int) out.len, res->f_sig_id, (flags & 4) != 0,
			res->direct_deps, res->direct_dep_sig, res->direct_dep_method, res->ndirect_deps, payload);
		if (res->desc_id <= 0) {
			res->desc_id = 0;
			r.no = "registration";
			{ extern void mono_wasm_jit_bytes_forget (const void *bytes); mono_wasm_jit_bytes_forget (cached); }
			g_free (cached);
			goto done;
		}
		{
			WjRegEntry *re = wj_reg_at (res->desc_id - 1);
			extern void mono_wasm_jit_edge_note_name (int desc, const char *name);
			extern gint64 mono_wasm_jit_t2_bytes;
			if (re) {
				WjBody *old = re->body;
				re->body = in_unit ? NULL : b;   /* a unit's member has no body to frame again: tier 2 compiles it anew */
				re->body_nparams_p1 = (gint16) (b->nparams + 1);
				re->body_tier = (guint8) (0x80 | (tier & 0xf) | (b->t1down ? 0x10 : 0));
				mono_wasm_jit_edge_note_name (res->desc_id, b->name);
				if (old && old != b)
					wj_retire_payload (old, WJ_RETIRED_BODY);
			}
			if (tier >= 2)
				mono_atomic_add_i64 (&mono_wasm_jit_t2_bytes, (gint64) out.len);
			if (re && !in_unit)
				b = NULL;
			wj_cu_bound += in_unit;
		}
		if (G_UNLIKELY (mono_wasm_jit_stats)) {
			mono_wasm_jit_count (WJC_REGISTERED);
			mono_wasm_jit_add (WJC_BYTES_GENERATED, (gint64) out.len);
		}
		res->bytes = cached;
		res->bytes_len = (int) out.len;
		res->f_slot = f_slot;
		res->t2_tier = (guint8) (tier >= 2 ? tier : 0);
		mono_memory_barrier ();
		res->e_slot = e_slot;
		ok = TRUE;
	}
done:
	if (b)
		wj_body_free (b);
	for (k = 0; k < 2; ++k) {
		g_free (unit_sites [k].off);
		g_free (unit_sites [k].il);
		g_free (unit_sites [k].inl);
		g_free (unit_sites [k].kd);
	}
	g_free (val);
	wasm_buf_free (&out);
	*no = r.no ? r.no : "?";
	return ok;
}

/* METHOD's entry in the file, or NULL. */
static const WjCiEnt *
wj_ci_find (MonoMethod *method)
{
	const WjCiHdr *h = (const WjCiHdr *) wj_ci_file;
	const WjCiEnt *v = (const WjCiEnt *) (h + 1);
	guint32 lo = 0, hi = h->n;
	guint64 key;
	if (image_is_dynamic (m_class_get_image (method->klass)) || !(key = wj_ci_key (method)))
		return NULL;
	while (lo < hi) {
		guint32 mid = (lo + hi) / 2;
		if (v [mid].key < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < h->n && v [lo].key == key && v [lo].off <= wj_ci_file_len && v [lo].len <= wj_ci_file_len - v [lo].off ? &v [lo] : NULL;
}

/* MONO_WASM_JIT_CODE_IMAGE_EARLY=n: a method with a saved body gets it on its n-th call, a power of two, instead of when it is hot enough to
 * compile; 0 = then. On the first (interp.c wasm_jit_bind_saved) it needs no interpreter code. Such an attempt (mono_wasm_jit_ci_only)
 * compiles nothing, and one that fails for a reason that passes is made again each time its calls have doubled. */
int mono_wasm_jit_ci_early = 1;
__thread gboolean mono_wasm_jit_ci_only;

/* 1: METHOD has a saved body nobody tried yet. -1: not one that will be used. 0: the file is not there yet. Any thread. */
int mono_wasm_jit_ci_has (MonoMethod *method);
int
mono_wasm_jit_ci_has (MonoMethod *method)
{
	const WjCiEnt *e;
	if (wj_ci_file_state <= 0)
		return wj_ci_file_state;
	e = wj_ci_find (method);
	return e && !wj_ci_tried [e - (const WjCiEnt *) ((const WjCiHdr *) wj_ci_file + 1)] ? 1 : -1;
}

static gboolean
wj_ci_passes (const char *why)
{
	static const char *const passing [] = { "class not initialized yet", "constant field differs", "callee may collect", "assembly not loaded",
		"assembly not loaded yet" };
	int k;
	for (k = 0; k < (int) G_N_ELEMENTS (passing); ++k)
		if (why && !strcmp (why, passing [k]))
			return TRUE;
	return FALSE;
}

/* METHOD is about to be compiled for the first time: use its saved body instead if there is one that fits. In the compile
 * section. */
gboolean
mono_wasm_jit_ci_bind (MonoMethod *method, MonoWasmJitResult *out, gboolean only)
{
	extern int mono_wasm_jit_osr_req_il (void);
	const WjCiEnt *e;
	guint8 *tried;
	gint64 t0;
	const char *no = NULL;
	if (G_LIKELY (wj_ci_file_state < 0))
		return FALSE;
	if (!wj_ci_file_state) {
		wj_ci_open ();
		if (wj_ci_file_state <= 0)
			return FALSE;
	}
	if (mono_wasm_jit_osr_req_il () >= 0 || mono_wasm_jit_get_callee_fslot (method) > 0 || mono_body_override_info (method, NULL, NULL))
		return FALSE;
	e = wj_ci_find (method);
	if (!e)
		return FALSE;
	tried = &wj_ci_tried [e - (const WjCiEnt *) ((const WjCiHdr *) wj_ci_file + 1)];
	if (*tried)
		return FALSE;
	t0 = mono_100ns_ticks ();
	if (wj_ci_use (e, method, out, &no)) {
		*tried = 1;
		mono_atomic_inc_i32 (&wj_ci_bound);
		if (only)
			wj_ci_bound_early++;
	} else {
		memset (out, 0, sizeof (*out));
		if (only && wj_ci_passes (no)) {
			wj_ci_put_off++;
		} else {
			*tried = 1;
			wj_ci_refuse (no);
		}
	}
	wj_ci_bind_us += (mono_100ns_ticks () - t0) / 10;
	{ extern void mono_wasm_jit_ci_dump (void);
	  if (!(++wj_ci_asked & 511))
		mono_wasm_jit_ci_dump (); }
	return out->e_slot > 0;
}

void mono_wasm_jit_ci_dump (void);
void
mono_wasm_jit_ci_dump (void)
{
	if (mono_wasm_jit_code_image)
		printf ("[wasm-jit code-image] bodies=%d with_unnamed=%d lost_names=%d saved=%d\n", wj_ci_bodies, wj_ci_unnamed_bodies, wj_ci_lost, wj_ci_saved);
	if (wj_ci_file_state > 0) {
		int k;
		printf ("[wasm-jit code-image] bound=%d (early %d, put off %d) in %d ms, overridden=%d dead=%d", wj_ci_bound, wj_ci_bound_early, wj_ci_put_off,
			(int) (wj_ci_bind_us / 1000), wj_ci_overridden, wj_ci_dead_used);
		if (wj_cu)
			printf (" unit=%d (instances %d, failed %d)", wj_cu_bound, wj_cu_instances, wj_cu_failed);
		for (k = 0; k < (int) G_N_ELEMENTS (wj_ci_refused) && wj_ci_refused [k].why; ++k)
			printf ("%s %s %d", k ? "," : "; refused:", wj_ci_refused [k].why, wj_ci_refused [k].n);
		printf ("\n");
	}
}
#endif
