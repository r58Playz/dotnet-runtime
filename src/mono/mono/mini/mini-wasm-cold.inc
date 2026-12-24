/* -*- C -*-
 * THE COLD STORE (MONO_WASM_JIT_COLD, default on): bytes the JIT keeps but hardly reads, outside the wasm memory.
 *
 * Every module the JIT emits stays, since each thread instantiates it for itself, perhaps much later. In a large program
 * that is a hundred MB of a memory that ends at 4 GB and that the GC heap needs. JavaScript is the only reader, and it
 * copies the bytes before it compiles them, so they can as well lie in a SharedArrayBuffer of their own. The page makes
 * that buffer (globalThis.__monoJitCold, pthreads/ui-thread.ts) and hands it to each worker with the configuration.
 *
 * The bodies it frames into modules again (WjBody) go there too (wj_body_cool).
 *
 * wj_bytes_keep returns what stands for the bytes everywhere a pointer to them did: a WjCold, or, without a buffer or
 * when it is full, a plain copy. The first word tells which (a module begins with "\0asm"). wj_bytes_free takes either.
 */
#define WJ_COLD_MAGIC 0x444c4f43u   /* "COLD" */
#define WJ_COLD_UNIT 64
#define WJ_COLD_BINS 1024           /* free blocks of 1 .. BINS-1 units by size, larger ones in bin 0 */
#define WJ_COLD_STEP (16 * 1024 * 1024 / WJ_COLD_UNIT)

typedef struct _WjCold {
	guint32 magic;
	guint32 at;              /* units from the start of the buffer */
	guint32 units;
	guint32 len;             /* bytes */
	struct _WjCold *next;    /* while free */
} WjCold;

int mono_wasm_jit_cold = 1;
static mono_mutex_t wj_cold_mutex;
static volatile gint32 wj_cold_state;   /* 0 = not asked, 1 = being set up, 2 = in use, -1 = none */
static WjCold *wj_cold_bins [WJ_COLD_BINS];
static guint32 wj_cold_top, wj_cold_size, wj_cold_max;   /* units: used so far, the buffer's size, the most it can have */
static gint64 wj_cold_live, wj_cold_kept;                /* bytes in use; blocks ever kept */

static gboolean
wj_cold_on (void)
{
	gint32 s = mono_atomic_load_i32 (&wj_cold_state);
	if (G_LIKELY (s == 2 || s == -1))
		return s == 2;
	if (mono_atomic_cas_i32 (&wj_cold_state, 1, 0) != 0)
		return FALSE;   /* another thread is at it: this one's bytes stay in the heap */
	double max = mono_wasm_jit_cold ? EM_ASM_DOUBLE ({
		var b = globalThis.__monoJitCold;
		return b && b.growable ? b.maxByteLength : 0;
	}) : 0;
	if (max > 0) {
		mono_os_mutex_init (&wj_cold_mutex);
		wj_cold_max = (guint32) (max / WJ_COLD_UNIT);
		wj_cold_size = (guint32) (EM_ASM_DOUBLE ({ return globalThis.__monoJitCold.byteLength; }) / WJ_COLD_UNIT);
	}
	mono_memory_barrier ();
	mono_atomic_store_i32 (&wj_cold_state, max > 0 ? 2 : -1);
	return max > 0;
}

/* A block for LEN bytes, or NULL. The lock is a leaf: nothing under it allocates from the GC or waits. */
static WjCold *
wj_cold_alloc (guint32 len)
{
	guint32 units = MAX (1, (len + WJ_COLD_UNIT - 1) / WJ_COLD_UNIT);
	WjCold *c = NULL, **pp;
	if (!wj_cold_on ())
		return NULL;
	mono_os_mutex_lock (&wj_cold_mutex);
	for (pp = &wj_cold_bins [units < WJ_COLD_BINS ? units : 0]; *pp; pp = &(*pp)->next) {
		/* a large block may be up to an eighth larger than asked for */
		if ((*pp)->units >= units && (*pp)->units - units <= units / 8) {
			c = *pp;
			*pp = c->next;
			break;
		}
	}
	if (!c) {
		if (units > wj_cold_size - wj_cold_top) {
			guint32 want = MIN (wj_cold_max, wj_cold_top + MAX (units, WJ_COLD_STEP));
			if (want >= units && want - units >= wj_cold_top && EM_ASM_INT ({
				try { globalThis.__monoJitCold.grow ($0); return 1; } catch (e) { return 0; }
			}, (double) want * WJ_COLD_UNIT))
				wj_cold_size = want;
		}
		if (units <= wj_cold_size - wj_cold_top) {
			c = g_new0 (WjCold, 1);
			c->magic = WJ_COLD_MAGIC;
			c->at = wj_cold_top;
			c->units = units;
			wj_cold_top += units;
		}
	}
	if (c) {
		c->len = len;
		c->next = NULL;
		wj_cold_live += (gint64) c->units * WJ_COLD_UNIT;
		wj_cold_kept++;
	}
	mono_os_mutex_unlock (&wj_cold_mutex);
	return c;
}

static void
wj_cold_free (WjCold *c)
{
	WjCold **bin = &wj_cold_bins [c->units < WJ_COLD_BINS ? c->units : 0];
	mono_os_mutex_lock (&wj_cold_mutex);
	wj_cold_live -= (gint64) c->units * WJ_COLD_UNIT;
	c->next = *bin;
	*bin = c;
	mono_os_mutex_unlock (&wj_cold_mutex);
}

static void
wj_cold_write (WjCold *c, guint32 off, const void *data, guint32 len)
{
	EM_ASM ({
		var p = $1 < 0 ? $1 + 4294967296 : $1;
		new Uint8Array (globalThis.__monoJitCold, $0, $2).set (HEAPU8.subarray (p, p + $2));
	}, (double) c->at * WJ_COLD_UNIT + off, data, len);
}

static void
wj_cold_read (const WjCold *c, guint32 off, void *to, guint32 len)
{
	EM_ASM ({
		var p = $1 < 0 ? $1 + 4294967296 : $1;
		HEAPU8.set (new Uint8Array (globalThis.__monoJitCold, $0, $2), p);
	}, (double) c->at * WJ_COLD_UNIT + off, to, len);
}

static gboolean
wj_bytes_are_cold (const void *p)
{
	return p && *(const guint32 *) p == WJ_COLD_MAGIC;
}

static void *
wj_bytes_keep (const void *data, gsize len)
{
	WjCold *c = wj_cold_alloc ((guint32) len);
	void *copy;
	if (c) {
		wj_cold_write (c, 0, data, (guint32) len);
		return c;
	}
	copy = g_malloc (len);
	memcpy (copy, data, len);
	return copy;
}

void mono_wasm_jit_bytes_free (void *p);
void
mono_wasm_jit_bytes_free (void *p)
{
	if (wj_bytes_are_cold (p))
		wj_cold_free ((WjCold *) p);   /* the WjCold itself waits in its bin */
	else
		g_free (p);
}
