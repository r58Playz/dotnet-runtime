/*
 * wasm-encoder.c: minimal WebAssembly byte encoder for the runtime wasm JIT backend.
 * See wasm-encoder.h. Host is little-endian (wasm target + x64 build host), which
 * matches the wasm encoding for raw float/double bytes.
 */

#include <config.h>
#include <glib.h>
#include <stdlib.h>
#include <string.h>
#include "wasm-encoder.h"

#define WASM_BUF_MIN_CAP 64

void
wasm_buf_init (WasmBuf *b)
{
	b->cap = WASM_BUF_MIN_CAP;
	b->len = 0;
	b->ctl_depth = 0; b->sp_synced = 0;
	b->n_ctl = 0; b->n_loop = 0; b->n_call = 0;
	b->data = (guint8 *) g_malloc (b->cap);
	/* Disarm the local.tee peephole. Buffers are stack-allocated at several call sites and are NOT zeroed,
	 * so leaving these as garbage could make a local.get rewrite a byte that is not a local.set. */
	b->tee_off = 0;
	b->tee_end = 0;
	b->tee_idx = 0;
	b->relocs = NULL;
	b->hints = NULL;
	b->origins = NULL;
	b->site_il = -1;
	b->site_inl = 0;
	b->sites = NULL;
	b->llog = NULL;
	b->consts = NULL;
	b->op_start = 0;
	b->key_src = -1;
	b->key_pending = -1;
}

void
wasm_hint (WasmBuf *b, guint8 likely)
{
	WasmHints *h = b->hints;
	if (!h)
		h = b->hints = g_new0 (WasmHints, 1);
	/* Offsets must be strictly increasing in the section; an emitter that rolled the buffer back and re-emitted
	 * could otherwise record a smaller one. Drop any hint at or past the current end first. */
	while (h->n && h->off [h->n - 1] >= b->len)
		h->n--;
	if (h->n == h->cap) {
		h->cap = h->cap ? h->cap * 2 : 16;
		h->off = (guint32 *) g_realloc (h->off, sizeof (guint32) * (gsize) h->cap);
		h->val = (guint8 *) g_realloc (h->val, (gsize) h->cap);
	}
	h->off [h->n] = b->len;
	h->val [h->n] = likely ? 1 : 0;
	h->n++;
}

void
wasm_buf_init_relocs (WasmBuf *b)
{
	b->relocs = g_new0 (WasmRelocs, 1);
}

void
wasm_buf_free (WasmBuf *b)
{
	g_free (b->data);
	b->data = NULL;
	b->len = b->cap = 0;
	if (b->relocs) {
		g_free (b->relocs->r);
		g_free (b->relocs);
		b->relocs = NULL;
	}
	if (b->hints) {
		g_free (b->hints->off);
		g_free (b->hints->val);
		g_free (b->hints);
		b->hints = NULL;
	}
	if (b->origins) {
		WasmOrigins *o = b->origins;
		if (!o->borrowed && o->mnames) {
			guint32 k;
			for (k = 0; k < o->nmeth; ++k)
				g_free (o->mnames [k]);
			g_free (o->mnames);
		}
		g_free (o->v);
		g_free (o);
		b->origins = NULL;
	}
	wasm_sites_free (b->sites);
	b->sites = NULL;
	if (b->consts) {
		g_free (b->consts->v);
		g_free (b->consts);
		b->consts = NULL;
	}
}

void
wasm_const_name (WasmBuf *b, guint16 kind, gpointer sym, guint32 val, guint32 delta)
{
	WasmConsts *cs = b->consts;
	WasmConst *c;
	if (G_LIKELY (!cs))
		return;
	if (cs->nnext == G_N_ELEMENTS (cs->next)) {
		memmove (&cs->next [0], &cs->next [1], sizeof (cs->next [0]) * (G_N_ELEMENTS (cs->next) - 1));
		cs->nnext--;
		cs->lost++;
	}
	c = &cs->next [cs->nnext++];
	memset (c, 0, sizeof (*c));
	c->kind = kind;
	c->sym = sym;
	c->val = val;
	c->delta = delta;
}

/* An immediate was written at [off, b->len). */
static void
wasm_const_note (WasmBuf *b, guint32 off, guint32 val, guint8 enc)
{
	WasmConsts *cs = b->consts;
	WasmConst c = { 0 };
	int i;
	for (i = 0; i < cs->nnext; ++i)
		if (cs->next [i].val == val) {
			c = cs->next [i];
			cs->nnext--;
			memmove (&cs->next [i], &cs->next [i + 1], sizeof (c) * (gsize) (cs->nnext - i));
			break;
		}
	c.off = off;
	c.len = (guint8) (b->len - off);
	c.enc = enc;
	c.val = val;
	c.op = cs->op;
	if (c.kind == WASM_CONST_PLAIN || (!c.kind && !cs->find (cs->ctx, &c)))
		return;
	if (c.val != val) {   /* a stand-in (WJ_STAND_IN): find put in the number it stands for */
		b->len = off;
		if (enc == WASM_CONST_MEMARG)
			wasm_uleb (b, c.val);
		else
			wasm_sleb (b, enc == WASM_CONST_I32 ? (gint64) (gint32) c.val : (gint64) c.val);
		c.len = (guint8) (b->len - off);
	}
	if (cs->n == cs->cap) {
		cs->cap = cs->cap ? cs->cap * 2 : 16;
		cs->v = (WasmConst *) g_realloc (cs->v, sizeof (WasmConst) * (gsize) cs->cap);
	}
	cs->v [cs->n++] = c;
}

void
wasm_sites_free (WasmSites *st)
{
	if (!st)
		return;
	g_free (st->off);
	g_free (st->il);
	g_free (st->inl);
	g_free (st->kd);
	g_free (st);
}

void
wasm_site_set (WasmBuf *b, guint16 inl, gint32 il)
{
	b->site_inl = inl;
	b->site_il = il;
}

/* A call opcode about to be written at out->len (relative to the body start `base`), tagged as reloc `r` was;
 * `key` is its key's offset in the same terms, or -1 (WasmSites.kd). */
static void
wasm_site_note (WasmBuf *out, guint32 base, const WasmReloc *r, gint64 key)
{
	WasmSites *st = out->sites;
	guint32 off = out->len - base;
	if (!st)
		st = out->sites = g_new0 (WasmSites, 1);
	if (st->n == st->cap) {
		st->cap = st->cap ? st->cap * 2 : 16;
		st->off = (guint32 *) g_realloc (st->off, sizeof (guint32) * (gsize) st->cap);
		st->il = (gint32 *) g_realloc (st->il, sizeof (gint32) * (gsize) st->cap);
		st->inl = (guint16 *) g_realloc (st->inl, sizeof (guint16) * (gsize) st->cap);
		st->kd = (guint16 *) g_realloc (st->kd, sizeof (guint16) * (gsize) st->cap);
	}
	st->off [st->n] = off;
	st->il [st->n] = r->site_il;
	st->inl [st->n] = r->site_inl;
	st->kd [st->n] = key >= 0 && key < off && off - key <= 0xffff ? (guint16) (off - key) : 0;
	st->n++;
}

/* The site-key tracker (WasmSites.kd). A call's run ends at a control op or at the next call; a key not followed
 * by a memory access before then is dropped, because a later call with no key of its own could report it. */
static void
wasm_site_key_open (WasmBuf *b)
{
	if (b->key_pending >= 0 && b->relocs && (guint32) b->key_pending < b->relocs->n)
		b->relocs->r [b->key_pending].site_kd = 0;
	b->key_pending = -1;
}

static void
wasm_site_key_close (WasmBuf *b)
{
	if (b->key_pending >= 0 && b->relocs && (guint32) b->key_pending < b->relocs->n)
		b->relocs->r [b->key_pending].site_kd |= WASM_SITE_KD_CLOSED;
	b->key_pending = -1;
}

void
wasm_origins_init (WasmBuf *b)
{
	b->origins = g_new0 (WasmOrigins, 1);
	b->origins->cur.tag = 0;
	b->origins->cur.il = -1;
	b->origins->cur.ilop = 0xFFFF;
}

static void
wasm_origin_append (WasmOrigins *o, guint32 off, guint32 nrel, const WasmOrigin *st)
{
	WasmOrigin *e;
	/* Same position as the last transition (same offset, same side of every hole): the later state wins. */
	if (o->n && o->v [o->n - 1].off == off && o->v [o->n - 1].nrel == nrel) {
		e = &o->v [o->n - 1];
	} else {
		if (o->n == o->cap) {
			o->cap = o->cap ? o->cap * 2 : 64;
			o->v = (WasmOrigin *) g_realloc (o->v, sizeof (WasmOrigin) * (gsize) o->cap);
		}
		e = &o->v [o->n++];
	}
	*e = *st;
	e->off = off;
	e->nrel = nrel;
	/* Drop a transition that restates its predecessor, so a run of identical states is one record. */
	if (o->n >= 2) {
		const WasmOrigin *p = &o->v [o->n - 2];
		if (p->tag == e->tag && p->meth == e->meth && p->il == e->il && p->ilop == e->ilop)
			o->n--;
	}
}

void
wasm_origin_set (WasmBuf *b, guint16 tag, guint16 meth, gint32 il, guint16 ilop)
{
	WasmOrigins *o = b->origins;
	if (!o)
		return;
	o->cur.tag = tag;
	o->cur.meth = meth;
	o->cur.il = il;
	o->cur.ilop = ilop;
	/* The body is append-only, but drop anything past the end in case an emitter ever rolls back. */
	while (o->n && o->v [o->n - 1].off > b->len)
		o->n--;
	wasm_origin_append (o, b->len, b->relocs ? b->relocs->n : 0, &o->cur);
}

guint16
wasm_origin_push (WasmBuf *b, guint16 tag)
{
	WasmOrigins *o = b->origins;
	guint16 prev;
	if (!o)
		return 0;
	prev = o->cur.tag;
	wasm_origin_set (b, tag, o->cur.meth, o->cur.il, o->cur.ilop);
	return prev;
}

void
wasm_origin_pop (WasmBuf *b, guint16 prev)
{
	WasmOrigins *o = b->origins;
	if (!o)
		return;
	wasm_origin_set (b, prev, o->cur.meth, o->cur.il, o->cur.ilop);
}

void
wasm_origins_set_methods (WasmBuf *b, char **mnames, guint32 nmeth)
{
	WasmOrigins *o = b->origins;
	guint32 k;
	if (!o) {
		for (k = 0; k < nmeth; ++k)
			g_free (mnames [k]);
		g_free (mnames);
		return;
	}
	o->mnames = mnames;
	o->nmeth = nmeth;
}

void
wasm_reloc (WasmBuf *b, WasmRelocKind kind, guint32 tpool, guint32 table_index, gpointer sym)
{
	WasmRelocs *rl = b->relocs;
	WasmReloc *e;

	g_assert (rl);   /* a body that emits holes must have had wasm_buf_init_relocs called on it */
	if (rl->n == rl->cap) {
		rl->cap = rl->cap ? rl->cap * 2 : 16;
		rl->r = (WasmReloc *) g_realloc (rl->r, sizeof (WasmReloc) * (gsize) rl->cap);
	}
	e = &rl->r [rl->n++];
	e->off = b->len;
	e->kind = (guint16) kind;
	e->tpool = (guint16) tpool;
	e->table_index = table_index;
	e->sym = sym;
	e->site_il = b->site_il;
	e->site_inl = b->site_inl;
	e->site_kd = 0;
	e->site_rec = 0;
	e->edge_cnt = 0;
	if (kind != WASM_RELOC_TYPE_U && kind != WASM_RELOC_TYPE_S && kind != WASM_RELOC_GLOBAL && kind != WASM_RELOC_IMG_GATE) {
		/* a call: it ends the previous call's run, and its key is the last memory access of its own */
		wasm_site_key_open (b);
		if (b->key_src >= 0 && (guint32) b->key_src < b->len && b->len - (guint32) b->key_src <= WASM_SITE_KD_MASK)
			e->site_kd = (guint16) (b->len - (guint32) b->key_src);
		b->key_pending = (gint32) (rl->n - 1);
	}
	b->key_src = -1;
	/* See the header: a zero-length hole would otherwise leave the local.tee peephole armed ACROSS it. */
	b->tee_end = 0;
}

int wasm_count_on;
guint32 wasm_count_sel_off;
guint32 wasm_count_bytes;
int wasm_count_roles;
guint32 wasm_count_role_off;

int wasm_sp_arg;

guint32
wasm_emit_count (WasmBuf *b, guint32 addr, guint32 sel_addr)
{
	guint32 at = b->len, last;
	wasm_i32_const (b, 0);
	wasm_i32_const (b, 0);
	wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, addr);
	wasm_i32_const (b, 1);
	wasm_op (b, WASM_OP_I32_ADD);
	last = b->len;
	wasm_op (b, WASM_OP_I32_STORE); wasm_memarg (b, 2, addr);
	if (sel_addr) {
		wasm_i32_const (b, 0);
		wasm_i32_const (b, 0);
		wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, sel_addr);
		wasm_op (b, WASM_OP_GLOBAL_GET); wasm_uleb (b, 7);
		wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, wasm_count_sel_off);
		wasm_op (b, WASM_OP_I32_ADD);
		last = b->len;
		wasm_op (b, WASM_OP_I32_STORE); wasm_memarg (b, 2, sel_addr);
		if (wasm_count_roles) {
			/* role set: address = role * stride (dynamic) + the set's static base (memarg offset) */
			guint32 rbase = sel_addr + 4 * (guint32) WASM_SF_N;
			int k;
			for (k = 0; k < 2; ++k) {
				wasm_op (b, WASM_OP_GLOBAL_GET); wasm_uleb (b, 7);
				wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, wasm_count_role_off);
				wasm_i32_const (b, 4 * (gint32) WASM_SF_N);
				wasm_op (b, WASM_OP_I32_MUL);
			}
			wasm_op (b, WASM_OP_I32_LOAD); wasm_memarg (b, 2, rbase);
			wasm_i32_const (b, 1);
			wasm_op (b, WASM_OP_I32_ADD);
			last = b->len;
			wasm_op (b, WASM_OP_I32_STORE); wasm_memarg (b, 2, rbase);
		}
	}
	wasm_count_bytes += b->len - at;
	return last;
}

/* The counter of form F for reloc `r`, written before its call. Its last store becomes the site's key: it is now
 * the last memory access before the call (see WasmSites). */
#define WASM_COUNT_SITE(F) do { \
		if (wasm_count_on && r->site_rec) { \
			guint32 _ko = wasm_emit_count (out, r->site_rec + 4 * (guint32) (F), r->site_rec + 4 * (guint32) (WASM_SF_N + (F))); \
			key = closed ? (gint64) (_ko - base) : -1; \
		} \
	} while (0)

/* One resolved call site. `ti` is the module type index; `fix` says which of the three forms to use; `key` is
 * the site's key in output terms (WasmSites.kd), or -1. */
static void
emit_call_site (WasmBuf *out, guint32 base, const WasmReloc *r, const WasmRelocFix *fix, guint32 ti, gint64 key)
{
	switch (fix->form) {
	case WASM_FORM_IMPORT:
	case WASM_FORM_LOCAL:
		/* Identical encoding; they differ only in which half of the function index space `idx` names,
		 * and therefore in what V8 makes of them (three loads and an indirect call, versus one
		 * `call rel32` that is also the only form V8 will inline through). */
		wasm_site_note (out, base, r, key);
		wasm_op (out, WASM_OP_CALL);
		wasm_uleb (out, fix->idx);
		break;
	case WASM_FORM_INDIRECT_MEM: {
		guint32 ko;
		wasm_i32_const (out, 0);
		ko = out->len - base;   /* this load is the last memory access before the call, so it is the key */
		wasm_op (out, WASM_OP_I32_LOAD); wasm_memarg (out, 2, fix->guard);
		wasm_site_note (out, base, r, r->site_kd & WASM_SITE_KD_CLOSED ? (gint64) ko : -1);
		wasm_op (out, WASM_OP_CALL_INDIRECT);
		wasm_uleb (out, ti);
		wasm_uleb (out, 0);
		break;
	}
	default:
		wasm_i32_const (out, (gint32) r->table_index);
		wasm_site_note (out, base, r, key);
		wasm_op (out, WASM_OP_CALL_INDIRECT);
		wasm_uleb (out, ti);
		wasm_uleb (out, 0);   /* table 0 (the imported f.f) */
		break;
	}
}

static void
wasm_hint_at (WasmHints *h, guint32 off, guint8 val)
{
	if (h->n && h->off [h->n - 1] >= off)
		return;   /* keep strictly increasing */
	if (h->n == h->cap) {
		h->cap = h->cap ? h->cap * 2 : 16;
		h->off = (guint32 *) g_realloc (h->off, sizeof (guint32) * (gsize) h->cap);
		h->val = (guint8 *) g_realloc (h->val, (gsize) h->cap);
	}
	h->off [h->n] = off;
	h->val [h->n] = val;
	h->n++;
}

void
wasm_body_serialize (const WasmBuf *src, const WasmRelocFix *fix, guint32 ti_base, WasmBuf *out)
{
	wasm_body_serialize_types (src, fix, ti_base, NULL, out);
}

void
wasm_body_serialize_types (const WasmBuf *src, const WasmRelocFix *fix, guint32 ti_base, const guint32 *ti_map, WasmBuf *out)
{
	const WasmRelocs *rl = src->relocs;
	const WasmHints *hs = src->hints;
	const WasmOrigins *os = src->origins;
	guint32 k, prev = 0, n = rl ? rl->n : 0, hi = 0, nh = hs ? hs->n : 0, base = out->len;
	guint32 oi = 0, no = os ? os->n : 0;
	if (os) {
		out->origins = g_new0 (WasmOrigins, 1);
		out->origins->mnames = os->mnames;
		out->origins->nmeth = os->nmeth;
		out->origins->borrowed = TRUE;
	}
	/* Origin map: a transition belongs BEFORE hole k iff it was recorded before hole k was (off < hole, or
	 * the same offset with nrel <= k); it lands at the output offset of its source offset in that span. */
#define WASM_FLUSH_ORIGINS(LIMIT, K) do { \
		guint32 _span_out = out->len; \
		while (oi < no && (os->v [oi].off < (LIMIT) || (os->v [oi].off == (LIMIT) && os->v [oi].nrel <= (K)))) { \
			WasmOrigin _t = os->v [oi]; \
			_t.off = _span_out - base + (os->v [oi].off - prev); \
			wasm_origin_append (out->origins, _t.off, 0, &_t); \
			oi++; \
		} \
	} while (0)
	/* R339: a hint at source offset o lands at (out offset of the span holding o) + (o - span start). A hole at
	 * exactly o is inserted BEFORE the byte at o, so such a hint belongs to the span that starts at the hole. */
#define WASM_FLUSH_HINTS(LIMIT) do { \
		guint32 _span_out = out->len; \
		while (hi < nh && hs->off [hi] < (LIMIT)) { \
			if (hs->off [hi] >= prev) { \
				if (!out->hints) out->hints = g_new0 (WasmHints, 1); \
				wasm_hint_at (out->hints, _span_out - base + (hs->off [hi] - prev), hs->val [hi]); \
			} \
			hi++; \
		} \
	} while (0)

	for (k = 0; k < n; ++k) {
		const WasmReloc *r = &rl->r [k];
		guint32 ti = ti_map ? ti_map [r->tpool] : ti_base + r->tpool;
		/* the site's key in output terms: it lies in the span about to be copied (the tracker resets at every hole) */
		guint32 kd = r->site_kd & WASM_SITE_KD_MASK;
		gboolean closed = (r->site_kd & WASM_SITE_KD_CLOSED) != 0;
		gint64 key = closed && kd && r->off - kd >= prev ? (gint64) (out->len - base) + (r->off - kd - prev) : -1;
		g_assert (r->off >= prev && r->off <= src->len);   /* relocs are sorted and in range */
		WASM_FLUSH_HINTS (r->off);
		WASM_FLUSH_ORIGINS (r->off, k);
		wasm_bytes (out, src->data + prev, r->off - prev);
		prev = r->off;
		switch ((WasmRelocKind) r->kind) {
		case WASM_RELOC_TYPE_U:
			wasm_uleb (out, ti);
			break;
		case WASM_RELOC_TYPE_S:
			wasm_sleb (out, (gint64) ti);
			break;
		case WASM_RELOC_GLOBAL:
			wasm_uleb (out, fix [k].idx);   /* the module's global index, resolved by the framer */
			break;
		case WASM_RELOC_INDIRECT:
			if (r->edge_cnt && fix [k].count_edge) {
				/* MONO_WASM_JIT_B4_IC: an IC site counts itself while its body is framed alone, like a named call */
				guint32 _ko = wasm_emit_count (out, r->edge_cnt, 0);
				key = closed ? (gint64) (_ko - base) : -1;
			}
			WASM_COUNT_SITE (WASM_SF_DYNAMIC);
			wasm_site_note (out, base, r, key);
			wasm_op (out, WASM_OP_CALL_INDIRECT);
			wasm_uleb (out, ti);
			wasm_uleb (out, 0);
			break;
		case WASM_RELOC_IMG_GATE:
			wasm_i32_const (out, (gint32) fix [k].idx);   /* 1 in the image module */
			break;
		case WASM_RELOC_IMG_INDIRECT:
			WASM_COUNT_SITE (WASM_SF_DYNAMIC);
			wasm_site_note (out, base, r, key);
			wasm_op (out, WASM_OP_CALL_INDIRECT);
			wasm_uleb (out, ti);
			wasm_uleb (out, fix [k].idx);                 /* table 1 in the image module, else 0 (dead code there) */
			break;
		case WASM_RELOC_SELF:
			/* The entry thunk calling its own method. Always module-local: they are framed together. */
			g_assert (fix [k].form == WASM_FORM_LOCAL);
			wasm_site_note (out, base, r, key);
			wasm_op (out, WASM_OP_CALL);
			wasm_uleb (out, fix [k].idx);
			break;
		case WASM_RELOC_AUX:
			/* MONO_WASM_JIT_CHA_DEP: a guard-free body handing its activation to its guarded twin, framed with it */
			g_assert (fix [k].form == WASM_FORM_LOCAL);
			wasm_site_note (out, base, r, key);
			wasm_op (out, WASM_OP_RETURN_CALL);
			wasm_uleb (out, fix [k].idx);
			break;
		default:
			if (fix [k].form == WASM_FORM_LOCAL_GUARDED) {
				/* plan2x S1. The arguments are already on the stack; the callee's functype (ti) is the `if`'s
				 * block type, so both arms take them as block params and leave its results. The taken arm --
				 * this group generation was superseded -- is the rare one, hinted so. */
				/* The guard load is the key: the hot `else` call follows it directly in V8's code (the taken arm
				 * is hinted cold), and both calls carry the one tag, so it is given to the first. */
				if (wasm_count_on && r->site_rec)   /* before the guard load, which stays the key */
					wasm_emit_count (out, r->site_rec + 4 * WASM_SF_LOCAL, r->site_rec + 4 * (WASM_SF_N + WASM_SF_LOCAL));
				wasm_i32_const (out, 0);
				key = closed ? (gint64) (out->len - base) : -1;
				wasm_op (out, WASM_OP_I32_LOAD); wasm_memarg (out, 2, fix [k].guard);
				if (!out->hints)
					out->hints = g_new0 (WasmHints, 1);
				wasm_hint_at (out->hints, out->len - base, 0);
				wasm_op (out, WASM_OP_IF); wasm_sleb (out, (gint64) ti);
					if (fix [k].guard_count) {
						wasm_i32_const (out, 0);
						wasm_i32_const (out, 0);
						wasm_op (out, WASM_OP_I32_LOAD); wasm_memarg (out, 2, fix [k].guard_count);
						wasm_i32_const (out, 1);
						wasm_op (out, WASM_OP_I32_ADD);
						wasm_op (out, WASM_OP_I32_STORE); wasm_memarg (out, 2, fix [k].guard_count);
					}
					if (wasm_count_on && r->site_rec)
						wasm_emit_count (out, r->site_rec + 4 * WASM_SF_SUPERSEDED, r->site_rec + 4 * (WASM_SF_N + WASM_SF_SUPERSEDED));
					wasm_i32_const (out, (gint32) r->table_index);
					wasm_site_note (out, base, r, key);
					wasm_op (out, WASM_OP_CALL_INDIRECT); wasm_uleb (out, ti); wasm_uleb (out, 0);
				wasm_op (out, WASM_OP_ELSE);
					wasm_site_note (out, base, r, -1);
					wasm_op (out, WASM_OP_CALL); wasm_uleb (out, fix [k].idx);
				wasm_op (out, WASM_OP_END);
			} else {
				if (r->edge_cnt && fix [k].count_edge) {
					/* MONO_WASM_JIT_B4_EXACT: a named call counts itself while its body is framed alone */
					guint32 _ko = wasm_emit_count (out, r->edge_cnt, 0);
					key = closed ? (gint64) (_ko - base) : -1;
				}
				if ((WasmRelocKind) r->kind == WASM_RELOC_CALL)
					WASM_COUNT_SITE (fix [k].form == WASM_FORM_LOCAL ? WASM_SF_LOCAL :
					                 fix [k].in_group ? WASM_SF_CALL_GROUP : WASM_SF_CALL_SOLO);
				else
					WASM_COUNT_SITE (WASM_SF_FIXED);
				emit_call_site (out, base, r, &fix [k], ti, key);
			}
			break;
		}
	}
	WASM_FLUSH_HINTS (src->len);
#undef WASM_FLUSH_HINTS
	WASM_FLUSH_ORIGINS (src->len, 0xffffffffu);
#undef WASM_FLUSH_ORIGINS
	wasm_bytes (out, src->data + prev, src->len - prev);
	/* Serializing must never disturb the peephole state of a buffer that is still being appended to. */
	out->tee_end = 0;
}

/* Drop the growth slack of a buffer that will not grow again soon: the bytes, the relocations and the branch hints
 * each double as they fill, so a stored relocatable body kept up to half its capacity empty (R531). Appending later
 * stays correct: every append path regrows from cap == len. */
void
wasm_buf_shrink (WasmBuf *b)
{
	if (b->data && b->cap > b->len) {
		b->data = b->len ? (guint8 *) g_realloc (b->data, b->len) : (g_free (b->data), (guint8 *) NULL);
		b->cap = b->len;
	}
	if (b->relocs && b->relocs->cap > b->relocs->n) {
		WasmRelocs *rl = b->relocs;
		rl->r = rl->n ? (WasmReloc *) g_realloc (rl->r, sizeof (WasmReloc) * (gsize) rl->n) : (g_free (rl->r), (WasmReloc *) NULL);
		rl->cap = rl->n;
	}
	if (b->hints && b->hints->cap > b->hints->n) {
		WasmHints *h = b->hints;
		if (h->n) {
			h->off = (guint32 *) g_realloc (h->off, sizeof (guint32) * (gsize) h->n);
			h->val = (guint8 *) g_realloc (h->val, (gsize) h->n);
		} else {
			g_free (h->off); g_free (h->val);
			h->off = NULL; h->val = NULL;
		}
		h->cap = h->n;
	}
}

static void
wasm_buf_ensure (WasmBuf *b, guint32 extra)
{
	/* 64-bit arithmetic so neither b->len + extra nor the doubling can wrap a guint32 to a too-small
	 * capacity (which would under-allocate -> heap overflow). JIT modules are bounded well under 4GB. */
	guint64 need = (guint64) b->len + extra;
	guint64 cap;
	if (need <= b->cap)
		return;
	cap = b->cap ? b->cap : WASM_BUF_MIN_CAP;
	/* by a quarter past 1 MB: a group's module is a few MB, and doubling asks a nearly full memory for 8 in one piece */
	while (cap < need)
		cap = cap < (1 << 20) ? cap * 2 : cap + cap / 4;
	if (cap > 0xffffffffu)
		g_error ("wasm-encoder buffer exceeds 4GB");   /* unreachable for real JIT modules */
	b->cap = (guint32) cap;
	b->data = (guint8 *) g_realloc (b->data, b->cap);
}

void
wasm_u8 (WasmBuf *b, guint8 v)
{
	wasm_buf_ensure (b, 1);
	b->data [b->len++] = v;
}

void
wasm_bytes (WasmBuf *b, const guint8 *p, guint32 n)
{
	if (!n)
		return;
	wasm_buf_ensure (b, n);
	memcpy (b->data + b->len, p, n);
	b->len += n;
}


void
wasm_uleb (WasmBuf *b, guint64 value)
{
	do {
		guint8 byte = (guint8) (value & 0x7f);
		value >>= 7;
		if (value != 0)
			byte |= 0x80;
		wasm_u8 (b, byte);
	} while (value != 0);
}

void
wasm_sleb (WasmBuf *b, gint64 value)
{
	gboolean more = TRUE;
	while (more) {
		guint8 byte = (guint8) (value & 0x7f);
		value >>= 7; /* arithmetic shift, value is signed */
		if ((value == 0 && !(byte & 0x40)) || (value == -1 && (byte & 0x40)))
			more = FALSE;
		else
			byte |= 0x80;
		wasm_u8 (b, byte);
	}
}

void
wasm_name (WasmBuf *b, const char *s)
{
	guint32 n = (guint32) strlen (s);
	wasm_uleb (b, n);
	wasm_bytes (b, (const guint8 *) s, n);
}

void
wasm_f32 (WasmBuf *b, float v)
{
	wasm_bytes (b, (const guint8 *) &v, 4);
}

void
wasm_f64 (WasmBuf *b, double v)
{
	wasm_bytes (b, (const guint8 *) &v, 8);
}

void
wasm_op (WasmBuf *b, WasmOpcode op)
{
	b->op_start = b->len;
	/* Control flow (0x00-0x19 but nop, and try_table) ends a call-site key's run. `unreachable` is a trap V8 gives
	 * a position, so it bounds the call before it the way a memory access does. */
	if ((guint8) op == 0x00)
		wasm_site_key_close (b);
	if (((guint8) op <= 0x19 && (guint8) op != 0x01) || (guint8) op == 0x1f) {
		wasm_site_key_open (b);
		b->key_src = -1;
	}
	switch ((guint8) op) {   /* WasmBuf.ctl_depth / sp_synced / n_ctl / n_loop */
	case 0x02: case 0x03: case 0x04: case 0x06: case 0x1f:
		b->ctl_depth++;
		b->n_ctl++;
		if ((guint8) op == 0x03) b->n_loop++;
		break;
	case 0x05:
		if (b->sp_synced > b->ctl_depth) b->sp_synced = 0;
		break;
	case 0x0b:
		if (b->sp_synced > b->ctl_depth) b->sp_synced = 0;
		b->ctl_depth--;
		break;
	case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
		b->n_call++;
		break;
	default:
		break;
	}
	wasm_u8 (b, (guint8) op);
}

/* Saturating float->int truncation: the 0xFC misc prefix plus a ULEB sub-opcode. See WasmSatOpcode
 * for why the saturating forms are the only correct choice (the plain ones trap). */
void
wasm_op_sat (WasmBuf *b, WasmSatOpcode op)
{
	wasm_u8 (b, 0xFC);
	wasm_uleb (b, (guint32) op);
}

void
wasm_op_local (WasmBuf *b, WasmOpcode op, guint32 local_idx)
{
	guint32 start;

	if (b->llog) {
		WasmLocalLog *lg = b->llog;
		if (lg->n == lg->cap) {
			lg->cap = lg->cap ? lg->cap * 2 : 1024;
			lg->v = (guint32 *) g_realloc (lg->v, sizeof (guint32) * lg->cap);
		}
		lg->v [lg->n++] = local_idx << 2 |
			(op == WASM_OP_LOCAL_GET ? WASM_LLOG_GET : op == WASM_OP_LOCAL_SET ? WASM_LLOG_SET : WASM_LLOG_TEE);
	}

	/* `local.set N` followed immediately by `local.get N` is `local.tee N`: set pops, get pushes the same
	 * value back, tee does both. Identical semantics, 2 bytes instead of 4. The emitter produces this pair
	 * constantly because every IR temp is materialised into its own local and read straight back — a hot
	 * method's body is roughly half `local.set K; local.get K`. Rewriting in place here (the single choke
	 * point for local ops) shrinks bodies with no change to what executes.
	 *
	 * Only fires when nothing was appended between the two, so an intervening instruction — crucially a
	 * block/loop/end, which could otherwise make the get reachable without the set — disarms it. */
	if (op == WASM_OP_LOCAL_GET && b->tee_end == b->len && b->tee_end != 0 && b->tee_idx == local_idx) {
		b->data [b->tee_off] = (guint8) WASM_OP_LOCAL_TEE;
		b->tee_end = 0;
		return;
	}

	start = b->len;
	wasm_u8 (b, (guint8) op);
	wasm_uleb (b, local_idx);
	if (op == WASM_OP_LOCAL_SET) {
		b->tee_off = start;
		b->tee_idx = local_idx;
		b->tee_end = b->len;
	} else {
		b->tee_end = 0;
	}
}

void
wasm_eh_region_open (WasmBuf *b)
{
	wasm_op (b, WASM_OP_LOOP); wasm_u8 (b, WASM_VOID);        /* $outer: re-dispatch loop */
	wasm_op (b, WASM_OP_BLOCK); wasm_u8 (b, WASM_I32);        /* $lp: a caught x.e lands here with its payload */
	wasm_op (b, WASM_OP_TRY_TABLE); wasm_u8 (b, WASM_VOID);
	wasm_uleb (b, 1);                                         /* one catch clause: */
	wasm_u8 (b, WASM_CATCH); wasm_uleb (b, 0);                /*   catch tag 0 (payload only) */
	wasm_uleb (b, 0);                                         /*   -> $lp: catch labels count from outside the try_table */
}

void
wasm_eh_region_catch (WasmBuf *b)
{
	wasm_op (b, WASM_OP_END);           /* the try_table */
	wasm_op (b, WASM_OP_UNREACHABLE);   /* nothing falls out of the region, so $lp's i32 is never owed here */
	wasm_op (b, WASM_OP_END);           /* $lp: reached only by a catch */
}

/* A `throw` of the same payload is how C++ itself rethrows under wasm EH (libunwind's _Unwind_RaiseException is
 * __builtin_wasm_throw (0, exception_object)); it needs no exnref local or multi-value block type. */
void
wasm_eh_throw_payload (WasmBuf *b, guint32 payload_local)
{
	wasm_op_local (b, WASM_OP_LOCAL_GET, payload_local);
	wasm_op (b, WASM_OP_THROW); wasm_uleb (b, 0);
}

void
wasm_i32_const (WasmBuf *b, gint32 v)
{
	guint32 at;
	wasm_u8 (b, WASM_OP_I32_CONST);
	at = b->len;
	wasm_sleb (b, v);
	if (G_UNLIKELY (b->consts))
		wasm_const_note (b, at, (guint32) v, WASM_CONST_I32);
}

void
wasm_i64_const (WasmBuf *b, gint64 v)
{
	guint32 at;
	wasm_u8 (b, WASM_OP_I64_CONST);
	at = b->len;
	wasm_sleb (b, v);
	if (G_UNLIKELY (b->consts) && (guint64) v <= 0xffffffffu)   /* a pointer widened (the virtual cache's 8-byte compare) */
		wasm_const_note (b, at, (guint32) v, WASM_CONST_I64);
}

void
wasm_f32_const (WasmBuf *b, float v)
{
	wasm_u8 (b, WASM_OP_F32_CONST);
	wasm_f32 (b, v);
}

void
wasm_f64_const (WasmBuf *b, double v)
{
	wasm_u8 (b, WASM_OP_F64_CONST);
	wasm_f64 (b, v);
}

void
wasm_memarg (WasmBuf *b, guint32 align_log2, guint32 offset)
{
	/* A memory access: V8 positions it (a trap-handler access, or its explicit bounds check). It bounds the
	 * pending call's key and is the next call's key -- if its opcode went through wasm_op, which this checks. */
	guint8 op = b->op_start < b->len ? b->data [b->op_start] : 0;
	wasm_site_key_close (b);
	b->key_src = (op >= 0x28 && op <= 0x3e) || op == WASM_OP_ATOMIC_PREFIX ? (gint32) b->op_start : -1;
	wasm_uleb (b, align_log2);
	{
		guint32 at = b->len;
		wasm_uleb (b, offset);
		if (G_UNLIKELY (b->consts))
			wasm_const_note (b, at, offset, WASM_CONST_MEMARG);
	}
}

static void
emit_section (WasmBuf *out, guint8 id, const WasmBuf *sec)
{
	wasm_u8 (out, id);
	wasm_uleb (out, sec->len);
	wasm_bytes (out, sec->data, sec->len);
}


static guint32
uleb_len (guint32 value)
{
	guint32 n = 1;
	while (value >>= 7)
		n++;
	return n;
}

/* The bytes of one function in the code section after its size: local declarations, body, end. */
static guint32
code_entry_len (const WasmLocalGroup *locals, guint32 nlocal_groups, const WasmBuf *body)
{
	guint32 i, ngroups = 0, len = body->len + 1;
	for (i = 0; i < nlocal_groups; ++i) {
		if (locals [i].count == 0)
			continue;
		ngroups++;
		len += uleb_len (locals [i].count) + 1;
	}
	return len + uleb_len (ngroups);
}

static void
emit_code_entry (WasmBuf *out, const WasmLocalGroup *locals, guint32 nlocal_groups, const WasmBuf *body)
{
	guint32 i, ngroups = 0, start;
	wasm_uleb (out, code_entry_len (locals, nlocal_groups, body));
	start = out->len;
	for (i = 0; i < nlocal_groups; ++i)
		if (locals [i].count > 0)
			ngroups++;
	wasm_uleb (out, ngroups);
	for (i = 0; i < nlocal_groups; ++i) {
		if (locals [i].count == 0)
			continue;
		wasm_uleb (out, locals [i].count);
		wasm_u8 (out, (guint8) locals [i].type);
	}
	wasm_bytes (out, body->data, body->len);
	wasm_u8 (out, WASM_OP_END);
	g_assert (out->len - start == code_entry_len (locals, nlocal_groups, body));
}

/* Room for EXTRA more bytes, or FALSE and an unchanged buffer. The other writers end the process when memory is out. */
static gboolean
wasm_buf_try_reserve (WasmBuf *b, guint32 extra)
{
	guint64 need = (guint64) b->len + extra;
	guint8 *data;
	if (need <= b->cap)
		return TRUE;
	if (need > 0xffffffffu || !(data = (guint8 *) realloc (b->data, (size_t) need)))
		return FALSE;
	b->data = data;
	b->cap = (guint32) need;
	return TRUE;
}


/* Append one functype (0x60 form) to a type section buffer. */
static void
emit_functype (WasmBuf *sec, const WasmValtype *params, guint32 nparams, WasmValtype ret)
{
	guint32 i;
	wasm_u8 (sec, 0x60);
	wasm_uleb (sec, nparams);
	for (i = 0; i < nparams; ++i)
		wasm_u8 (sec, (guint8) params [i]);
	if (ret == WASM_VOID) {
		wasm_uleb (sec, 0);
	} else {
		wasm_uleb (sec, 1);
		wasm_u8 (sec, (guint8) ret);
	}
}

/*
 * The import section, which is byte-identical in every module this backend frames. Factored out of the
 * two legacy framers so the hand-maintained import COUNT literal below exists exactly once: when it fell
 * out of step with the emits that follow it, every module was rejected with "section was shorter than
 * expected size", `registered` sat at 0 from boot, and it cost a whole measurement session to find.
 * Count the emits below before editing the literal.
 *
 * The global index space is a fixed contract with the emitter, which hard-codes `global.get/set 0..9`:
 *   0 s.p  __stack_pointer, i32 MUTABLE (the only mutable import; every framed method reads and writes it)
 *   1 s.l  &wj_slot_live          2 s.c  &wj_slot_live_cap
 *   3 s.v  &wj_vcall_pic          4 s.n  &wj_vcall_pic_cap
 *   5 s.d  &wj_delegate_pic       6 s.m  &wj_delegate_pic_cap
 *   7 s.b  the VALUE of this worker's residual scratch base (wj_scratch is a __thread ARRAY, so its
 *          address is constant for the thread's life and can be consumed directly, replacing a
 *          mono_wasm_jit_scratch() helper CALL on every residual and every vcall cold miss)
 *   8 s.i  &mono_wasm_jit_cur_island_il_state (a __thread POINTER, so its ADDRESS is constant for the
 *          thread's life). Same trick as s.b one line up, applied to the per-bb IL-offset store in
 *          eh_on methods: `global.get 8; i32.load; i32.const off; i32.store` replaces a
 *          mono_wasm_jit_set_il_offset helper CALL per basic block.
 *          NOT the same as MONO_WASM_JIT_INLINE_ILOFS, which measured 9.8% WORSE: that variant kept the
 *          il_state pointer in a wasm LOCAL, live across every call in the body. This re-derives it from
 *          the global at each store, so nothing is live between them.
 *   9 s.g  address of this worker's SAFEPOINT ACTION WORD (mini-wasm-publish.inc). Non-zero means the
 *          emitted safepoint must take its out-of-line helper: the GC wants to suspend, or a code
 *          publication has not been adopted here yet. One word rather than two conditions so the check
 *          stays a single load on every loop back-edge; the helper re-derives and clears it.
 * Every module declares all TEN whether or not it uses them, because the emitter's indices are absolute.
 *
 * Function imports come LAST in this section but FIRST in the function index space -- wasm gives imported
 * functions indices 0..nfimports-1 regardless of section order -- which is why every defined-function
 * index elsewhere is offset by nfimports.
 */
static void
emit_import_section (WasmBuf *out, gboolean import_table, gboolean import_eh_tag, guint32 eh_type_idx,
                     const WasmFuncImport *fimports, guint32 nfimports)
{
	static const char *const gnames [] = { "p", "l", "c", "v", "n", "d", "m", "b", "i", "g" };
	WasmBuf sec;
	guint32 i;

	wasm_buf_init (&sec);
	/* DERIVED from gnames, not a hand-maintained literal: when the two fell out of step every module was
	 * rejected with "section was shorter than expected size", `registered` sat at 0 from boot, and it cost
	 * a whole measurement session to find. Adding a global now needs one edit, not two. */
	wasm_uleb (&sec, (guint32) (1 /* m.h */ + (import_table ? 1 : 0) + (import_eh_tag ? 1 : 0) + (sizeof (gnames) / sizeof (gnames [0])) + nfimports));

	/* Shared heap m.h. The limits flag must match the runtime heap's SHARED-ness exactly: a threads build
	 * has a shared memory (0x03 = shared+max), a single-threaded build an unshared one (0x01 = max only);
	 * a mismatch fails instantiation with "mismatch in shared state of memory". */
	wasm_name (&sec, "m");
	wasm_name (&sec, "h");
	wasm_u8 (&sec, 0x02);
#ifdef DISABLE_THREADS
	wasm_u8 (&sec, 0x01);
#else
	wasm_u8 (&sec, 0x03);
#endif
	{
		/* the minimum: MONO_WASM_JIT_MEM_MIN (mini-wasm.c) */
		guint32 min_pages = 256;
#ifdef HOST_BROWSER
		extern int mono_wasm_jit_mem_min;
		if (mono_wasm_jit_mem_min) {
			guint32 cur = (guint32) __builtin_wasm_memory_size (0);
			if (cur > min_pages && cur <= 65535)
				min_pages = cur;
		}
#endif
		wasm_uleb (&sec, min_pages);
	}
	wasm_uleb (&sec, 65535);   /* must be >= the runtime heap's max (65535 pages); 32768 fails to match */

	if (import_table) {
		wasm_name (&sec, "f");
		wasm_name (&sec, "f");
		wasm_u8 (&sec, 0x01);                  /* kind: table */
		wasm_u8 (&sec, (guint8) WASM_FUNCREF);
		wasm_u8 (&sec, 0x00);                  /* limits: min only (matches any actual table) */
		wasm_uleb (&sec, 0);
	}
	if (import_eh_tag) {
		wasm_name (&sec, "x");
		wasm_name (&sec, "e");
		wasm_u8 (&sec, 0x04);                  /* kind: tag */
		wasm_u8 (&sec, 0x00);                  /* attribute: exception */
		wasm_uleb (&sec, eh_type_idx);         /* functype (i32)->void */
	}
	for (i = 0; i < (sizeof (gnames) / sizeof (gnames [0])); ++i) {
		wasm_name (&sec, "s");
		wasm_name (&sec, gnames [i]);
		wasm_u8 (&sec, 0x03);                  /* kind: global */
		wasm_u8 (&sec, (guint8) WASM_I32);
		wasm_u8 (&sec, i == 0 ? 0x01 : 0x00);  /* only s.p is mutable */
	}
	/* Named by table index in decimal; the page's import resolver is a Proxy over wasmTable.get, so any
	 * table index resolves and no linker export or fixed helper registry is needed.
	 *
	 * A METHOD f-slot is named "m<index>" instead of "<index>". See WasmFuncImport.method: the resolver
	 * must refuse an f-slot this worker has not instantiated, because that slot holds a CALLABLE
	 * placeholder rather than nothing, and binding it is silent corruption. A helper index needs no such
	 * check -- it is a C function fixed for the life of the process -- and paying one on every helper
	 * import would put a lookup in front of the whole shipped default path for nothing. */
	for (i = 0; i < nfimports; ++i) {
		char idxname [16];
		g_snprintf (idxname, sizeof (idxname), fimports [i].method ? "m%u" : "%u", (unsigned) fimports [i].table_index);
		wasm_name (&sec, "h");
		wasm_name (&sec, idxname);
		wasm_u8 (&sec, 0x00);                  /* kind: function */
		wasm_uleb (&sec, fimports [i].type_idx);
	}
	emit_section (out, 2, &sec);
	wasm_buf_free (&sec);
}

/*
 * Frame N members into one module. N == 1 produces byte-for-byte what wasm_module_method_and_entry
 * produced, which is the gate the relocatable-body refactor is verified against.
 *
 * Unlike the framers it replaces, this one bakes NOTHING into the bodies: `f_body`/`e_body` arrive already
 * relocated by the caller, which is what makes re-framing a member set a byte copy rather than a re-compile.
 * The type-index base a member's body was relocated against is `ti_base` as computed here -- the running
 * sum of `ntypes` -- and the caller must have used the same value. There is no assert for it any more
 * because the caller now derives it from this same rule rather than remembering it from an earlier emit.
 *
 * Layout:
 *   types:   member blocks back to back; member i occupies [ti_base_i .. ti_base_i + ntypes_i - 1] and its
 *            block is { method_i, entry_i, extras_i... }, so types[0] and types[1] are load-bearing.
 *   funcs:   0..nfimports-1 imported, then the N methods, then the N entry thunks. Methods precede thunks
 *            so member i's method is funcidx nfimports + i.
 *   exports: first `nexport` members only; nexport == 1 -> "f"/"e" (the single-method instantiate path),
 *            nexport > 1 -> "f<i>"/"e<i>" (the batch one). Members past nexport are shadows: callable
 *            in-module, exported nowhere.
 */
/* R460: bytes of the "wj.origin" custom section the last wasm_module_assemble on this thread wrote (0 = none). The
 * tier-2 body cap measures the module without it: under MONO_WASM_JIT_ORIGIN the map was ~half of a giant's module, so
 * every ORIGIN run (gates, ledger mapping runs) refused tier-2 bodies a normal run admits. */
__thread guint32 wasm_last_origin_section_len;

void
wasm_module_assemble (const WasmAsmMember *members, guint32 nmembers, guint32 nexport,
                      gboolean import_table, gboolean import_eh_tag, guint32 eh_type_idx,
                      const WasmFuncImport *fimports, guint32 nfimports,
                      WasmBuf *out)
{
	wasm_module_assemble_ex (members, nmembers, nexport, import_table, import_eh_tag, eh_type_idx, fimports, nfimports, 0, out);
}

/* The k-th body with locals and side tables (hints, origins) in function-index order: the N methods, then the guarded
 * twins (MONO_WASM_JIT_CHA_DEP). Sets its member and its function index above the imports; NULL past the last. */
static const WasmBuf *
asm_method_body (const WasmAsmMember *members, guint32 nmembers, guint32 k, guint32 *member, guint32 *fidx)
{
	guint32 i, r = nmembers;
	if (k < nmembers) {
		*member = k;
		*fidx = k;
		return members [k].f_body;
	}
	for (i = 0; i < nmembers; ++i) {
		if (!members [i].g_body)
			continue;
		if (r == k) {
			*member = i;
			*fidx = nmembers * 2 + (k - nmembers);
			return members [i].g_body;
		}
		r++;
	}
	return NULL;
}

gboolean
wasm_module_assemble_ex (const WasmAsmMember *members, guint32 nmembers, guint32 nexport,
                         gboolean import_table, gboolean import_eh_tag, guint32 eh_type_idx,
                         const WasmFuncImport *fimports, guint32 nfimports,
                         guint32 image_n,
                         WasmBuf *out)
{
	static const guint8 header [8] = { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00 };
	static const WasmLocalGroup no_locals [1] = { { WASM_I32, 0 } };
	WasmBuf sec;
	guint32 i, j, base, ng = 0;

	g_assert (nmembers > 0);
	g_assert (nexport > 0 && nexport <= nmembers);

	wasm_last_origin_section_len = 0;
	wasm_bytes (out, header, 8);

	/* Type section (1) */
	wasm_buf_init (&sec);
	{
		guint32 ntypes = 0;
		for (i = 0; i < nmembers; ++i) {
			g_assert (members [i].ntypes >= 2);   /* method + entry are mandatory */
			ntypes += members [i].ntypes;
		}
		wasm_uleb (&sec, ntypes);
	}
	for (i = 0; i < nmembers; ++i)
		for (j = 0; j < members [i].ntypes; ++j)
			emit_functype (&sec, members [i].types [j].params, members [i].types [j].nparams,
			               members [i].types [j].ret);
	emit_section (out, 1, &sec);
	wasm_buf_free (&sec);

	emit_import_section (out, import_table, import_eh_tag, eh_type_idx, fimports, nfimports);

	/* Function section (3): all N methods, then all N thunks, then the guarded twins (MONO_WASM_JIT_CHA_DEP). */
	for (i = 0; i < nmembers; ++i)
		if (members [i].g_body)
			ng++;
	wasm_buf_init (&sec);
	wasm_uleb (&sec, nmembers * 2 + ng);
	for (i = 0, base = 0; i < nmembers; base += members [i].ntypes, ++i)
		wasm_uleb (&sec, base);          /* method type = the member block's first entry */
	for (i = 0, base = 0; i < nmembers; base += members [i].ntypes, ++i)
		wasm_uleb (&sec, base + 1);      /* entry-thunk type = its second */
	for (i = 0, base = 0; i < nmembers; base += members [i].ntypes, ++i)
		if (members [i].g_body)
			wasm_uleb (&sec, base);      /* a twin has its method's type */
	emit_section (out, 3, &sec);
	wasm_buf_free (&sec);

	/* Table section (4), the image only: table 1, after the imported f.f */
	if (image_n) {
		g_assert (import_table && image_n <= nmembers);
		wasm_buf_init (&sec);
		wasm_uleb (&sec, 1);
		wasm_u8 (&sec, 0x70);            /* funcref */
		wasm_u8 (&sec, 0x01);            /* limits: min and max */
		wasm_uleb (&sec, image_n + 1);
		wasm_uleb (&sec, image_n + 1);
		emit_section (out, 4, &sec);
		wasm_buf_free (&sec);
	}

	/* Global section (6): the members' module-defined globals, in member order, each a mutable i32 starting at 0. No
	 * section at all when there are none, so a module without them is byte-identical to one framed before they
	 * existed. V8 places them in the instance's untagged globals buffer right after the imported s.* values. */
	{
		guint32 ng = 0;
		for (i = 0; i < nmembers; ++i)
			ng += members [i].nglobals;
		if (ng) {
			wasm_buf_init (&sec);
			wasm_uleb (&sec, ng);
			for (i = 0; i < ng; ++i) {
				wasm_u8 (&sec, (guint8) WASM_I32);
				wasm_u8 (&sec, 0x01);                  /* mutable */
				wasm_i32_const (&sec, 0);
				wasm_op (&sec, WASM_OP_END);
			}
			emit_section (out, 6, &sec);
			wasm_buf_free (&sec);
		}
	}

	/* Export section (7) */
	wasm_buf_init (&sec);
	wasm_uleb (&sec, nexport * 2);
	for (i = 0; i < nexport; ++i) {
		char nm [24];
		if (nexport == 1) { nm [0] = 'f'; nm [1] = 0; }
		else g_snprintf (nm, sizeof (nm), "f%u", i);
		wasm_name (&sec, nm);
		wasm_u8 (&sec, 0x00);
		wasm_uleb (&sec, nfimports + i);
	}
	for (i = 0; i < nexport; ++i) {
		char nm [24];
		if (nexport == 1) { nm [0] = 'e'; nm [1] = 0; }
		else g_snprintf (nm, sizeof (nm), "e%u", i);
		wasm_name (&sec, nm);
		wasm_u8 (&sec, 0x00);
		wasm_uleb (&sec, nfimports + nmembers + i);
	}
	emit_section (out, 7, &sec);
	wasm_buf_free (&sec);

	/* Element section (9), the image only: one active segment, flags 2 (an explicit table index), table 1 from
	 * offset 1, the members' method functions; entry 0 stays null and is never called */
	if (image_n) {
		wasm_buf_init (&sec);
		wasm_uleb (&sec, 1);
		wasm_uleb (&sec, 2);
		wasm_uleb (&sec, 1);
		wasm_op (&sec, WASM_OP_I32_CONST); wasm_sleb (&sec, 1); wasm_op (&sec, WASM_OP_END);
		wasm_u8 (&sec, 0x00);            /* elemkind: funcref */
		wasm_uleb (&sec, image_n);
		for (i = 0; i < image_n; ++i)
			wasm_uleb (&sec, nfimports + i);
		emit_section (out, 9, &sec);
		wasm_buf_free (&sec);
	}

	/* R339: branch hints (custom section "metadata.code.branch_hint"), before the code section. Offsets are relative
	 * to the start of each function's LOCAL DECLARATIONS (V8: pc_offset - locals_offset_), so add that length. */
	{
		guint32 nf = 0, k, mi, fi;
		const WasmBuf *fb;
		for (k = 0; (fb = asm_method_body (members, nmembers, k, &mi, &fi)); ++k)
			if (fb->hints && fb->hints->n)
				nf++;
		if (nf) {
			WasmBuf hsec;
			wasm_buf_init (&hsec);
			wasm_name (&hsec, "metadata.code.branch_hint");
			wasm_uleb (&hsec, nf);
			/* V8 drops the whole section unless functions come in increasing index order: methods, then twins */
			for (k = 0; (fb = asm_method_body (members, nmembers, k, &mi, &fi)); ++k) {
				const WasmHints *h = fb->hints;
				WasmBuf ld;
				guint32 j, g, ngroups = 0;
				i = mi;
				if (!h || !h->n)
					continue;
				wasm_buf_init (&ld);
				for (g = 0; g < members [i].nlocal_groups; ++g)
					if (members [i].locals [g].count > 0)
						ngroups++;
				wasm_uleb (&ld, ngroups);
				for (g = 0; g < members [i].nlocal_groups; ++g) {
					if (members [i].locals [g].count == 0)
						continue;
					wasm_uleb (&ld, members [i].locals [g].count);
					wasm_u8 (&ld, (guint8) members [i].locals [g].type);
				}
				wasm_uleb (&hsec, nfimports + fi);   /* methods precede the thunks; twins follow them */
				wasm_uleb (&hsec, h->n);
				for (j = 0; j < h->n; ++j) {
					wasm_uleb (&hsec, ld.len + h->off [j]);
					wasm_uleb (&hsec, 1);
					wasm_u8 (&hsec, h->val [j]);
				}
				wasm_buf_free (&ld);
			}
			emit_section (out, 0, &hsec);
			wasm_buf_free (&hsec);
		}
	}

	/* Code section (10): same order as the function section. Nearly all of the module, several MB for a big group, so its
	 * size is worked out first: it is written in place into one allocation (an eighth more, for the names), and a memory
	 * that has no such piece free is the caller's to deal with. */
	{
		guint32 len = uleb_len (nmembers * 2 + ng), l;
#define ADD_ENTRY(locals, n, body) do { l = code_entry_len ((locals), (n), (body)); len += uleb_len (l) + l; } while (0)
		for (i = 0; i < nmembers; ++i) {
			ADD_ENTRY (members [i].locals, members [i].nlocal_groups, members [i].f_body);
			ADD_ENTRY (no_locals, 1, members [i].e_body);
			if (members [i].g_body)
				ADD_ENTRY (members [i].locals, members [i].nlocal_groups, members [i].g_body);
		}
#undef ADD_ENTRY
		if (!wasm_buf_try_reserve (out, len + len / 8 + 64)) {
			out->len = 0;
			return FALSE;
		}
		wasm_u8 (out, 10);
		wasm_uleb (out, len);
		l = out->len;
		wasm_uleb (out, nmembers * 2 + ng);
		for (i = 0; i < nmembers; ++i)
			emit_code_entry (out, members [i].locals, members [i].nlocal_groups, members [i].f_body);
		for (i = 0; i < nmembers; ++i)
			emit_code_entry (out, no_locals, 1, members [i].e_body);
		for (i = 0; i < nmembers; ++i)
			if (members [i].g_body)
				emit_code_entry (out, members [i].locals, members [i].nlocal_groups, members [i].g_body);
		g_assert (out->len - l == len);
	}

	/* Origin map (MONO_WASM_JIT_ORIGIN): custom section "wj.origin", after the code section. Offsets are relative
	 * to the start of each function's local declarations, like the branch hints above, and that length is
	 * written too so a reader can rebase either way. Layout (LEB): version 1, nfuncs, then per function:
	 * func_index, locals_len, nmeth, (nmeth - 1) inlinee names, n, n x (off, tag, meth, sleb il, ilop). */
	{
		guint32 nf = 0, q, mi, fi;
		const WasmBuf *fb;
		for (q = 0; (fb = asm_method_body (members, nmembers, q, &mi, &fi)); ++q)
			if (fb->origins && fb->origins->n)
				nf++;
		if (nf) {
			WasmBuf osec;
			wasm_buf_init (&osec);
			wasm_name (&osec, "wj.origin");
			wasm_uleb (&osec, 1);
			wasm_uleb (&osec, nf);
			for (q = 0; (fb = asm_method_body (members, nmembers, q, &mi, &fi)); ++q) {
				const WasmOrigins *o = fb->origins;
				WasmBuf ld;
				guint32 g, ngroups = 0, k;
				i = mi;
				if (!o || !o->n)
					continue;
				wasm_buf_init (&ld);
				for (g = 0; g < members [i].nlocal_groups; ++g)
					if (members [i].locals [g].count > 0)
						ngroups++;
				wasm_uleb (&ld, ngroups);
				for (g = 0; g < members [i].nlocal_groups; ++g) {
					if (members [i].locals [g].count == 0)
						continue;
					wasm_uleb (&ld, members [i].locals [g].count);
					wasm_u8 (&ld, (guint8) members [i].locals [g].type);
				}
				wasm_uleb (&osec, nfimports + fi);   /* methods precede the thunks; twins follow them */
				wasm_uleb (&osec, ld.len);
				wasm_uleb (&osec, o->nmeth ? o->nmeth : 1);
				for (k = 1; k < o->nmeth; ++k)
					wasm_name (&osec, o->mnames [k] ? o->mnames [k] : "?");
				wasm_uleb (&osec, o->n);
				for (k = 0; k < o->n; ++k) {
					wasm_uleb (&osec, ld.len + o->v [k].off);
					wasm_uleb (&osec, o->v [k].tag);
					wasm_uleb (&osec, o->v [k].meth);
					wasm_sleb (&osec, o->v [k].il);
					wasm_uleb (&osec, o->v [k].ilop);
				}
				wasm_buf_free (&ld);
			}
			{ guint32 before = out->len;
			  emit_section (out, 0, &osec);
			  wasm_last_origin_section_len = out->len - before; }
			wasm_buf_free (&osec);
		}
	}
	return TRUE;
}

/*
 * Name section for a stub module (a lazy bank, a vslow stub): its k defined functions, at function indices
 * first..first+k-1 above the imports, all called `fname`. Without it perf reports them as wasm-function[N] -- the
 * vslow stub was 1.5% of the render thread and 1.2% of the server tick in j2d/w5 under that name, and N is just its
 * import count, so the symbol said nothing about what it was.
 */
static void
emit_stub_names (WasmBuf *out, const char *module_name, guint32 first, guint32 k, const char *fname)
{
	WasmBuf sec, sub;
	guint32 i;

	wasm_buf_init (&sec);
	wasm_name (&sec, "name");
	wasm_buf_init (&sub);
	wasm_name (&sub, module_name);
	wasm_u8 (&sec, 0x00);
	wasm_uleb (&sec, sub.len);
	wasm_bytes (&sec, sub.data, sub.len);
	wasm_buf_free (&sub);
	wasm_buf_init (&sub);
	wasm_uleb (&sub, k);
	for (i = 0; i < k; ++i) {
		wasm_uleb (&sub, first + i);
		wasm_name (&sub, fname);
	}
	wasm_u8 (&sec, 0x01);
	wasm_uleb (&sec, sub.len);
	wasm_bytes (&sec, sub.data, sub.len);
	wasm_buf_free (&sub);
	emit_section (out, 0, &sec);
	wasm_buf_free (&sec);
}

/*
 * A LAZY STUB BANK (MONO_WASM_JIT_LAZY_T1, mini-wasm-lazy.inc): k functions of the one functype `ft`, stub i
 * written into table slot f_slots [i] by an ACTIVE element segment -- so instantiating the bank on a worker is
 * exactly what makes those f-slots callable there, and nothing else ever has to install a stub.
 *
 * The four function imports are runtime helpers named by table index, like every JIT module's:
 *   [0] bind   (i32 slot)->i32     the f-slot to tail-call through, or 0 = run the callee in the interpreter
 *   [1] scratch ()->i32            THIS pthread's scratch (never s.b: a bank outlives the pthread that made it, R293)
 *   [2] interp (i32 slot, i32 buf)->i32   1 if the callee threw
 *   [3] continue_unwind ()->void   never returns
 * Of the ten s.* globals only s.p (0) is used; all ten are declared because emit_import_section is the one
 * definition of that section. Stub body, n params, locals old/sp/r at n, n+1, n+2:
 *   frame: every i32 param stored in a C-stack frame, i.e. under sgen's conservative stack scan, because bind
 *          can compile, instantiate, take GC-safe transitions and run a cctor -- all of which can collect
 *   r = bind (N); if r { pop; return_call_indirect ft (params..., r) }
 *   r = scratch (); params -> r + 8*j; if interp (N, r) { continue_unwind; unreachable }
 *   [ret = load r + 192]; pop
 * MONO_WASM_JIT_SP_ARG (wasm_sp_arg != 0): ft's LAST param is the caller's frame base, not an argument. The stub's
 * frame goes below that base rather than below s.p; the base is neither pinned nor spilled for the interpreter; and
 * the tail call passes it on (the stub's own frame is popped by then). The stub writes s.p where it did before, which
 * in mode 2 is what puts s.p below the caller's frames for bind, scratch and interp; a stub with no frame makes that
 * one write (s.p = the base) on its own.
 */
void
wasm_module_lazy_bank (const WasmFuncType *ft, const int *f_slots, guint32 k, const guint32 *helper_idx, WasmBuf *out)
{
	static const guint8 header [8] = { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00 };
	WasmFuncImport fim [4];
	WasmValtype p1 [1] = { WASM_I32 }, p2 [2] = { WASM_I32, WASM_I32 };
	WasmLocalGroup lg [1] = { { WASM_I32, 3 } };
	WasmBuf sec;
	guint32 i, j, n = ft->nparams, ni32 = 0, frame;
	guint32 l_old = n, l_sp = n + 1, l_r = n + 2;
	guint32 na = wasm_sp_arg ? n - 1 : n;   /* the callee's arguments: all of ft's params but a trailing frame base */

	g_assert (!wasm_sp_arg || (n >= 1 && ft->params [n - 1] == WASM_I32));
	for (j = 0; j < na; ++j)
		if (ft->params [j] == WASM_I32)
			ni32++;
	frame = (ni32 * 4 + 15) & ~15u;

	wasm_bytes (out, header, 8);
	/* types: 0 = the stub, 1..4 = the helpers in import order */
	wasm_buf_init (&sec);
	wasm_uleb (&sec, 5);
	emit_functype (&sec, ft->params, ft->nparams, ft->ret);
	emit_functype (&sec, p1, 1, WASM_I32);
	emit_functype (&sec, NULL, 0, WASM_I32);
	emit_functype (&sec, p2, 2, WASM_I32);
	emit_functype (&sec, NULL, 0, WASM_VOID);
	emit_section (out, 1, &sec);
	wasm_buf_free (&sec);

	for (i = 0; i < 4; ++i) {
		fim [i].table_index = helper_idx [i];
		fim [i].type_idx = 1 + i;
		fim [i].method = 0;
	}
	emit_import_section (out, TRUE, FALSE, 0, fim, 4);

	wasm_buf_init (&sec);
	wasm_uleb (&sec, k);
	for (i = 0; i < k; ++i)
		wasm_uleb (&sec, 0);
	emit_section (out, 3, &sec);
	wasm_buf_free (&sec);

	/* element: one active segment per stub, table 0 (the imported f.f), offset = its f-slot */
	wasm_buf_init (&sec);
	wasm_uleb (&sec, k);
	for (i = 0; i < k; ++i) {
		wasm_uleb (&sec, 0);                     /* flags 0: active, table 0, funcidx vector */
		wasm_op (&sec, WASM_OP_I32_CONST); wasm_sleb (&sec, f_slots [i]); wasm_op (&sec, WASM_OP_END);
		wasm_uleb (&sec, 1);
		wasm_uleb (&sec, 4 + i);                 /* after the four imported helpers */
	}
	emit_section (out, 9, &sec);
	wasm_buf_free (&sec);

	wasm_buf_init (&sec);
	wasm_uleb (&sec, k);
	for (i = 0; i < k; ++i) {
		WasmBuf body;
		guint32 kth = 0;
		wasm_buf_init (&body);
		if (frame) {
			if (wasm_sp_arg) {
				wasm_op_local (&body, WASM_OP_LOCAL_GET, na);
			} else {
				wasm_op (&body, WASM_OP_GLOBAL_GET); wasm_uleb (&body, 0);
			}
			wasm_op_local (&body, WASM_OP_LOCAL_TEE, l_old);
			wasm_i32_const (&body, (gint32) frame);
			wasm_op (&body, WASM_OP_I32_SUB);
			wasm_op_local (&body, WASM_OP_LOCAL_TEE, l_sp);
			wasm_op (&body, WASM_OP_GLOBAL_SET); wasm_uleb (&body, 0);
			for (j = 0; j < na; ++j) {
				if (ft->params [j] != WASM_I32)
					continue;
				wasm_op_local (&body, WASM_OP_LOCAL_GET, l_sp);
				wasm_op_local (&body, WASM_OP_LOCAL_GET, j);
				wasm_op (&body, WASM_OP_I32_STORE); wasm_memarg (&body, 2, 4 * kth++);
			}
		} else if (wasm_sp_arg >= 2) {
			/* no frame to write s.p for, and what follows is native */
			wasm_op_local (&body, WASM_OP_LOCAL_GET, na);
			wasm_op (&body, WASM_OP_GLOBAL_SET); wasm_uleb (&body, 0);
		}
		wasm_i32_const (&body, f_slots [i]);
		wasm_op (&body, WASM_OP_CALL); wasm_uleb (&body, 0);
		wasm_op_local (&body, WASM_OP_LOCAL_TEE, l_r);
		wasm_op (&body, WASM_OP_IF); wasm_u8 (&body, 0x40);
		if (frame) {
			wasm_op_local (&body, WASM_OP_LOCAL_GET, l_old);
			wasm_op (&body, WASM_OP_GLOBAL_SET); wasm_uleb (&body, 0);
		}
		for (j = 0; j < n; ++j)
			wasm_op_local (&body, WASM_OP_LOCAL_GET, j);
		wasm_op_local (&body, WASM_OP_LOCAL_GET, l_r);
		wasm_u8 (&body, 0x13);                  /* return_call_indirect */
		wasm_uleb (&body, 0);                    /* type 0 */
		wasm_uleb (&body, 0);                    /* table 0 */
		wasm_op (&body, WASM_OP_END);
		wasm_op (&body, WASM_OP_CALL); wasm_uleb (&body, 1);
		wasm_op_local (&body, WASM_OP_LOCAL_SET, l_r);
		for (j = 0; j < na; ++j) {
			WasmOpcode sop;
			guint32 al;
			switch (ft->params [j]) {
			case WASM_I64: sop = WASM_OP_I64_STORE; al = 3; break;
			case WASM_F32: sop = WASM_OP_F32_STORE; al = 2; break;
			case WASM_F64: sop = WASM_OP_F64_STORE; al = 3; break;
			default:       sop = WASM_OP_I32_STORE; al = 2; break;
			}
			wasm_op_local (&body, WASM_OP_LOCAL_GET, l_r);
			wasm_op_local (&body, WASM_OP_LOCAL_GET, j);
			wasm_op (&body, sop); wasm_memarg (&body, al, 8 * j);
		}
		wasm_i32_const (&body, f_slots [i]);
		wasm_op_local (&body, WASM_OP_LOCAL_GET, l_r);
		wasm_op (&body, WASM_OP_CALL); wasm_uleb (&body, 2);
		wasm_op (&body, WASM_OP_IF); wasm_u8 (&body, 0x40);
		wasm_op (&body, WASM_OP_CALL); wasm_uleb (&body, 3);
		wasm_op (&body, WASM_OP_UNREACHABLE);
		wasm_op (&body, WASM_OP_END);
		if (ft->ret != WASM_VOID) {
			WasmOpcode lop;
			guint32 al;
			switch (ft->ret) {
			case WASM_I64: lop = WASM_OP_I64_LOAD; al = 3; break;
			case WASM_F32: lop = WASM_OP_F32_LOAD; al = 2; break;
			case WASM_F64: lop = WASM_OP_F64_LOAD; al = 3; break;
			default:       lop = WASM_OP_I32_LOAD; al = 2; break;
			}
			wasm_op_local (&body, WASM_OP_LOCAL_GET, l_r);
			wasm_op (&body, lop); wasm_memarg (&body, al, 192);   /* WJ_SCRATCH_RET_OFF */
		}
		if (frame) {
			wasm_op_local (&body, WASM_OP_LOCAL_GET, l_old);
			wasm_op (&body, WASM_OP_GLOBAL_SET); wasm_uleb (&body, 0);
		}
		emit_code_entry (&sec, lg, 1, &body);
		wasm_buf_free (&body);
	}
	emit_section (out, 10, &sec);
	wasm_buf_free (&sec);
	emit_stub_names (out, "wjlazybank", 4, k, "wj_lazy_stub");
}

void
wasm_module_append_name_section (WasmBuf *out, const char *module_name, const char *func0_name, guint32 nfimports)
{
	/* Append a custom "name" section (id 0) so V8 prints real Mono method names in wasm stack
	 * traces (devtools, Error.stack, CDP) instead of anonymous wasm-function[N]. Custom sections
	 * may appear after the code section. Subsection 0 = module name; subsection 1 = function names.
	 *
	 * The method `f` and the entry thunk `e` are the module's DEFINED functions, so their indices sit
	 * above every imported function -- `nfimports` of them, from the direct-call helper imports. Naming
	 * indices 0 and 1 unconditionally (which this did while function imports did not exist) labels the
	 * IMPORTS instead and leaves the real bodies anonymous.
	 *
	 * That is not a cosmetic bug. perf resolves JIT'd wasm frames through these names, so getting it wrong
	 * silently moved ~45% of in-game samples into 4,250 `wasm-function[N]` symbols and made whole method
	 * families (`__<>MHC*` among them) read as 0% of the profile -- an apparent optimisation win that was
	 * only a lost name. CDP is unaffected because it reports the module name from subsection 0, which is
	 * why the tier snapshots still showed correct method names and the two tools disagreed. */
	WasmBuf sec, sub;
	const char *m = module_name ? module_name : "wasmjit";
	const char *f0 = func0_name ? func0_name : "method";

	wasm_buf_init (&sec);
	wasm_name (&sec, "name");

	/* subsection 0: module name */
	wasm_buf_init (&sub);
	wasm_name (&sub, m);
	wasm_u8 (&sec, 0x00);
	wasm_uleb (&sec, sub.len);
	wasm_bytes (&sec, sub.data, sub.len);
	wasm_buf_free (&sub);

	/* subsection 1: function names. Indices are nfimports + {0,1}: the defined method and entry thunk sit
	 * above the imported helpers. Name-map entries must be sorted by index, which they are. */
	wasm_buf_init (&sub);
	wasm_uleb (&sub, 2);                   /* two name-map entries */
	wasm_uleb (&sub, nfimports + 0);       /* the method `f` */
	wasm_name (&sub, f0);
	wasm_uleb (&sub, nfimports + 1);       /* the entry thunk `e` */
	wasm_name (&sub, "entry");
	wasm_u8 (&sec, 0x01);
	wasm_uleb (&sec, sub.len);
	wasm_bytes (&sec, sub.data, sub.len);
	wasm_buf_free (&sub);

	emit_section (out, 0, &sec);
	wasm_buf_free (&sec);
}

/*
 * Name section for a module with more than one member.
 *
 * The single-method variant above hardcodes a two-entry map because that module has exactly func0 =
 * method and func1 = entry thunk. A batch has N methods at indices 0..N-1 followed by N entry thunks at
 * N..2N-1, and nothing was emitting names for it at all -- so every batched module was anonymous and
 * the whole profiling toolkit (cdpperf, cdptrace, cdpprofile, the subsystem split) reported
 * wasm-function[N]. With island batching on by default for Minecraft that would have left the runtime
 * unprofilable exactly where profiling matters most.
 *
 * Name-map entries must be sorted by function index; 0..N-1 then N..2N-1 already is.
 */
void
wasm_module_append_name_section_multi (WasmBuf *out, const char *module_name, const char *const *names, guint32 n, guint32 nfimports)
{
	wasm_module_append_name_section_twins (out, module_name, names, n, nfimports, NULL);
}

/* ... and the guarded twins (MONO_WASM_JIT_CHA_DEP) after the thunks, "<name> [G]": has_g[i] says member i has one */
void
wasm_module_append_name_section_twins (WasmBuf *out, const char *module_name, const char *const *names, guint32 n, guint32 nfimports,
                                       const guint8 *has_g)
{
	WasmBuf sec, sub;
	guint32 i;

	if (!n)
		return;

	wasm_buf_init (&sec);
	wasm_name (&sec, "name");

	/* subsection 0: module name */
	wasm_buf_init (&sub);
	wasm_name (&sub, module_name ? module_name : "wasmjit-batch");
	wasm_u8 (&sec, 0x00);
	wasm_uleb (&sec, sub.len);
	wasm_bytes (&sec, sub.data, sub.len);
	wasm_buf_free (&sub);

	/* subsection 1: function names, methods then entry thunks, then twins */
	wasm_buf_init (&sub);
	{
		guint32 ng = 0;
		for (i = 0; has_g && i < n; ++i)
			ng += has_g [i] ? 1 : 0;
		wasm_uleb (&sub, n * 2 + ng);
	}
	/* nfimports offset: names index the FUNCTION index space, where imports occupy 0..nfimports-1. Without
	 * this every batched name would be attached to the wrong function once a batch declares imports, which
	 * silently mislabels profiles rather than failing. */
	for (i = 0; i < n; ++i) {
		wasm_uleb (&sub, nfimports + i);
		wasm_name (&sub, (names && names [i]) ? names [i] : "method");
	}
	for (i = 0; i < n; ++i) {
		char eb [512];
		g_snprintf (eb, sizeof (eb), "%s [entry]", (names && names [i]) ? names [i] : "method");
		wasm_uleb (&sub, nfimports + n + i);
		wasm_name (&sub, eb);
	}
	{
		guint32 r = 0;
		for (i = 0; has_g && i < n; ++i) {
			char gb [512];
			if (!has_g [i])
				continue;
			g_snprintf (gb, sizeof (gb), "%s [G]", (names && names [i]) ? names [i] : "method");
			wasm_uleb (&sub, nfimports + 2 * n + r++);
			wasm_name (&sub, gb);
		}
	}
	wasm_u8 (&sec, 0x01);
	wasm_uleb (&sec, sub.len);
	wasm_bytes (&sec, sub.data, sub.len);
	wasm_buf_free (&sub);

	emit_section (out, 0, &sec);
	wasm_buf_free (&sec);
}

#include "wasm-encoder-vslow.inc"
