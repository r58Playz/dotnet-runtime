/*
 * interp-prepare.inc: transform the methods of the last start ahead of their first call, on a thread of their own.
 *
 * A method is transformed at its first call, on the thread that calls it, and a program's start is a first call of many: 107,000 up to 30 s
 * after the title of Minecraft 26.2 with 149 mods, 76,000 without (2026-12-22, n=1 each), most of them on one thread. Which they are
 * hardly changes from one start to the next, so a start logs them (mono_interp_prepare_note, in the order of their first calls),
 * mono_interp_prepare_save writes the log to a file, and in the next start a thread the program gives to it runs mono_interp_prepare_run,
 * which makes for each what its first call will look for (mono_interp_prepare_method).
 *
 * The file is a hint and no more. A method is named by its module's MVID and its token, so one of another build names nothing; one that
 * is not called costs its transform; one that is called before its turn is transformed by the call, as ever.
 *
 * THE THREAD MUST NOT LOAD AN ASSEMBLY. A transform loads types, a type's reference can be to an assembly nobody has loaded yet, and
 * loading that asks managed code (an AssemblyLoadContext), which takes locks of its own while mono's loader lock is held here: the thread that
 * holds those waits for the loader lock, and the first version hung every start. So a method waits until all its image's references are
 * loaded, and theirs. A program that knows it will need them has mono_interp_prepare_load load them, on a thread that would.
 */

typedef struct {
	MonoImage *image;
	guint32 token;
} WjPrepNote;

/* The file: this, then nimages of WjPrepImage, then nmethods of WjPrepMethod. */
typedef struct {
	guint32 magic, version, nimages, nmethods;
} WjPrepHeader;

typedef struct {
	guint8 mvid [16];
	guint32 nth;   /* which of the images with that MVID, in the order they were loaded: one assembly can be in several load contexts */
} WjPrepImage;

typedef struct {
	guint32 image, token;
} WjPrepMethod;

#define WJ_PREP_MAGIC 0x50524A57   /* "WJRP" */
#define WJ_PREP_VERSION 1
#define WJ_PREP_MAX (256 * 1024)   /* a start that goes into a world with those mods makes more than 131,072 */

static WjPrepNote *wj_prep_log;
static gint32 wj_prep_nlog;

/* Called for each method as it is transformed for a call. An image is never unloaded here, a method can be: hence its token. */
void
mono_interp_prepare_note (MonoMethod *method)
{
	MonoImage *image = m_class_get_image (method->klass);
	WjPrepNote *log = wj_prep_log;
	gint32 at;

	if (method->wrapper_type != MONO_WRAPPER_NONE || method->dynamic || method->is_inflated || image_is_dynamic (image) || wj_prep_nlog >= WJ_PREP_MAX ||
	    mono_metadata_token_table (method->token) != MONO_TABLE_METHOD)
		return;
	if (!log) {
		log = g_new0 (WjPrepNote, WJ_PREP_MAX);
		if (mono_atomic_cas_ptr ((gpointer *)&wj_prep_log, log, NULL)) {
			g_free (log);
			log = wj_prep_log;
		}
	}
	at = mono_atomic_inc_i32 (&wj_prep_nlog) - 1;
	if (at >= WJ_PREP_MAX)
		return;
	log [at].token = method->token;
	mono_memory_barrier ();
	log [at].image = image;   /* last: the note is complete */
}

static const guint8 *
wj_prep_mvid (MonoImage *image)
{
	return (const guint8 *) mono_metadata_guid_heap (image, mono_metadata_decode_row_col (&image->tables [MONO_TABLE_MODULE], 0, MONO_MODULE_MVID));
}

/* The loaded image WANT names, or NULL. */
static MonoImage *
wj_prep_find (GPtrArray *all, const WjPrepImage *want)
{
	guint32 nth = 0;
	for (guint k = 0; k < all->len; ++k) {
		MonoImage *image = ((MonoAssembly *) all->pdata [k])->image;
		if (image && !image_is_dynamic (image) && !memcmp (wj_prep_mvid (image), want->mvid, 16) && nth++ == want->nth)
			return image;
	}
	return NULL;
}

static MonoImage *
wj_prep_reference (MonoImage *image, int i, gboolean *loaded)
{
	MonoAssembly *of = image->references ? image->references [i] : NULL;
	*loaded = of != NULL;   /* one that cannot be loaded is not asked for again */
	return of && of != REFERENCE_MISSING && !image_is_dynamic (of->image) ? of->image : NULL;
}

/* Whether IMAGE's references are loaded, and theirs. SEEN collects them. */
static gboolean
wj_prep_closed (MonoImage *image, GHashTable *seen)
{
	int n = table_info_get_rows (&image->tables [MONO_TABLE_ASSEMBLYREF]);
	if (g_hash_table_lookup (seen, image))
		return TRUE;
	g_hash_table_insert (seen, image, image);
	for (int i = 0; i < n; ++i) {
		gboolean loaded;
		MonoImage *of = wj_prep_reference (image, i, &loaded);
		if (!loaded || (of && !wj_prep_closed (of, seen)))
			return FALSE;
	}
	return TRUE;
}

static int
wj_prep_load (MonoImage *image, GHashTable *seen)
{
	int n = table_info_get_rows (&image->tables [MONO_TABLE_ASSEMBLYREF]), asked = 0;
	if (g_hash_table_lookup (seen, image))
		return 0;
	g_hash_table_insert (seen, image, image);
	for (int i = 0; i < n; ++i) {
		gboolean loaded;
		MonoImage *of;
		wj_prep_reference (image, i, &loaded);
		if (!loaded) {
			mono_assembly_load_reference (image, i);
			asked++;
		}
		of = wj_prep_reference (image, i, &loaded);
		if (of)
			asked += wj_prep_load (of, seen);
	}
	return asked;
}

/* Loads all that ASSEMBLY refers to, for its methods to be prepared. For the thread that would load them, where it could. */
EMSCRIPTEN_KEEPALIVE int
mono_interp_prepare_load (MonoAssembly *assembly)
{
	int asked;
	gint64 start = mono_msec_ticks ();
	MONO_ENTER_GC_UNSAFE;
	GHashTable *seen = g_hash_table_new (NULL, NULL);
	asked = wj_prep_load (assembly->image, seen);
	printf ("[interp prepare] %s: %d references loaded in %d ms, %d assemblies in all\n", assembly->image->assembly_name ? assembly->image->assembly_name : "?", asked,
		(int) (mono_msec_ticks () - start), g_hash_table_size (seen));
	g_hash_table_destroy (seen);
	MONO_EXIT_GC_UNSAFE;
	return asked;
}

/* Writes the methods called so far, in that order. Returns how many, or -1. */
EMSCRIPTEN_KEEPALIVE int
mono_interp_prepare_save (const char *path)
{
	int n = MIN (wj_prep_nlog, WJ_PREP_MAX), nout = 0;
	WjPrepHeader h = { WJ_PREP_MAGIC, WJ_PREP_VERSION, 0, 0 };
	WjPrepMethod *out;
	WjPrepImage *images;
	GPtrArray *all;
	FILE *f;
	gboolean ok;

	if (!wj_prep_log || n == 0)
		return 0;
	MONO_ENTER_GC_UNSAFE;
	all = mono_alc_get_all_loaded_assemblies ();
	MONO_EXIT_GC_UNSAFE;
	images = g_new0 (WjPrepImage, MAX (all->len, 1));
	for (guint k = 0; k < all->len; ++k) {
		MonoImage *image = ((MonoAssembly *) all->pdata [k])->image;
		if (!image || image_is_dynamic (image))
			continue;
		memcpy (images [k].mvid, wj_prep_mvid (image), 16);
		for (guint j = 0; j < k; ++j)
			images [k].nth += !memcmp (images [j].mvid, images [k].mvid, 16);
	}
	out = g_new (WjPrepMethod, n);
	for (int i = 0; i < n; ++i) {
		MonoImage *image = wj_prep_log [i].image;
		/* the last one's assembly, mostly: they come in runs */
		static guint at;
		if (!image)
			continue;
		if (at >= all->len || ((MonoAssembly *) all->pdata [at])->image != image)
			for (at = 0; at < all->len && ((MonoAssembly *) all->pdata [at])->image != image; ++at);
		if (at == all->len)
			continue;
		out [nout].image = at;
		out [nout++].token = wj_prep_log [i].token;
	}
	h.nimages = all->len;
	h.nmethods = nout;
	f = fopen (path, "wb");
	ok = f && fwrite (&h, sizeof (h), 1, f) == 1 && fwrite (images, sizeof (WjPrepImage), all->len, f) == all->len &&
		fwrite (out, sizeof (WjPrepMethod), nout, f) == (size_t) nout;
	if (f)
		ok = fclose (f) == 0 && ok;
	g_ptr_array_free (all, TRUE);
	g_free (images);
	g_free (out);
	return ok ? nout : -1;
}

/* The methods whose image is not loaded yet, or not all it refers to, are left for when it is, up to MS milliseconds. Returns how many were made, or -1. */
EMSCRIPTEN_KEEPALIVE int
mono_interp_prepare_run (const char *path, int ms)
{
	WjPrepHeader h;
	WjPrepImage *want = NULL;
	WjPrepMethod *methods = NULL;
	MonoImage **images = NULL;   /* once their methods can be made */
	guint8 *done = NULL;
	int made = 0, called = 0, failed = 0, first = 0, left, since, nap = 20;
	gint64 start = mono_msec_ticks (), busy = 0;
	FILE *f = fopen (path, "rb");

	if (!f)
		return -1;
	if (fread (&h, sizeof (h), 1, f) == 1 && h.magic == WJ_PREP_MAGIC && h.version == WJ_PREP_VERSION && h.nimages < 65536 && h.nmethods <= WJ_PREP_MAX) {
		want = g_new (WjPrepImage, h.nimages + 1);
		methods = g_new (WjPrepMethod, h.nmethods + 1);
		if (fread (want, sizeof (WjPrepImage), h.nimages, f) != h.nimages || fread (methods, sizeof (WjPrepMethod), h.nmethods, f) != h.nmethods) {
			g_free (methods);
			methods = NULL;
		}
	}
	fclose (f);
	if (!methods) {
		g_free (want);
		return -1;
	}
	images = g_new0 (MonoImage *, h.nimages + 1);
	done = g_new0 (guint8, h.nmethods + 1);

	do {
		gint64 pass = mono_msec_ticks ();
		gboolean again = FALSE;
		left = 0;
		since = 1024;
		for (int i = first; i < (int) h.nmethods && !again; ++i) {
			WjPrepMethod *m = &methods [i];
			/* A newly loaded image's come first: the calls are about to reach them. Looked for once in as many methods made, not
			 * passed: a list from before an update names images that never come, and going over it is then all this thread does. */
			if (since >= 1024) {
				since = 0;
				MONO_ENTER_GC_UNSAFE;
				GPtrArray *all = mono_alc_get_all_loaded_assemblies ();
				for (guint k = 0; k < h.nimages; ++k) {
					MonoImage *image = images [k] ? NULL : wj_prep_find (all, &want [k]);
					if (image) {
						GHashTable *seen = g_hash_table_new (NULL, NULL);
						if (wj_prep_closed (image, seen)) {
							images [k] = image;
							again = i != first;
							nap = 20;
						}
						g_hash_table_destroy (seen);
					}
				}
				g_ptr_array_free (all, TRUE);
				MONO_EXIT_GC_UNSAFE;
				if (again)
					break;
			}
			if (done [i])
				continue;
			if (m->image >= h.nimages || !images [m->image]) {
				left++;
				continue;
			}
			done [i] = 1;
			since++;
			MONO_ENTER_GC_UNSAFE;
			{
				ERROR_DECL (error);
				MonoMethod *method = mono_get_method_checked (images [m->image], m->token, NULL, NULL, error);
				if (is_ok (error) && method && !method->is_generic && !mono_class_is_gtd (method->klass)) {
					InterpMethod *imethod = mono_interp_get_imethod (method);
					if (imethod->transformed)
						called++;
					else if (mono_interp_prepare_method (imethod, error))
						made++;
				}
				if (!is_ok (error)) {
					failed++;
					mono_error_cleanup (error);
				}
			}
			MONO_EXIT_GC_UNSAFE;
		}
		while (first < (int) h.nmethods && done [first])
			first++;
		busy += mono_msec_ticks () - pass;
		if (again)
			left = 1;
		else if (left) {
			g_usleep (nap * 1000);
			nap = MIN (nap * 2, 320);
		}
	} while (left && mono_msec_ticks () - start < ms);

	printf ("[interp prepare] %d of %u made in %d ms of %d, %d called before their turn, %d failed, %d not for lack of an assembly; so far %d taken, %d late, %d stale\n", made, h.nmethods,
		(int) busy, (int) (mono_msec_ticks () - start), called, failed, left, mono_interp_prepare_taken, mono_interp_prepare_late, mono_interp_prepare_stale);
	g_free (want);
	g_free (methods);
	g_free (images);
	g_free (done);
	return made;
}

/* For the log: how many first calls found theirs. */
EMSCRIPTEN_KEEPALIVE int
mono_interp_prepare_used (void)
{
	return mono_interp_prepare_taken;
}
