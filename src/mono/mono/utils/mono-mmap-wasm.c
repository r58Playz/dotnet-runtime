
#include <config.h>

#ifdef HOST_WASM

#include <sys/types.h>
#if HAVE_SYS_STAT_H
#include <sys/stat.h>
#endif
#if HAVE_SYS_MMAN_H
#include <sys/mman.h>
#endif
#include <signal.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <errno.h>

#include "mono-mmap.h"
#include "mono-mmap-internals.h"
#include "mono-proclib.h"
#include <mono/utils/mono-threads.h>
#include <mono/utils/atomic.h>
#include <mono/utils/options.h>

#define BEGIN_CRITICAL_SECTION do { \
	MonoThreadInfo *__info = mono_thread_info_current_unchecked (); \
	if (__info) __info->inside_critical_region = TRUE;	\

#define END_CRITICAL_SECTION \
	if (__info) __info->inside_critical_region = FALSE;	\
} while (0)	\

int
mono_pagesize (void)
{
	return 16384;
}

int
mono_valloc_granule (void)
{
	return mono_pagesize ();
}

static int
prot_from_flags (int flags)
{
#if HOST_WASI
	// The mmap in wasi-sdk rejects PROT_NONE, but otherwise disregards the flags
	// We just need to pass an acceptable value
	return PROT_READ;
#endif

	int prot = PROT_NONE;
	/* translate the protection bits */
	if (flags & MONO_MMAP_READ)
		prot |= PROT_READ;
	if (flags & MONO_MMAP_WRITE)
		prot |= PROT_WRITE;
	if (flags & MONO_MMAP_EXEC)
		prot |= PROT_EXEC;

	return prot;
}

/**
 * mono_setmmapjit:
 * \param flag indicating whether to enable or disable the use of MAP_JIT in mmap
 *
 * Call this method to enable or disable the use of MAP_JIT to create the pages
 * for the JIT to use.   This is only needed for scenarios where Mono is bundled
 * as an App in MacOS
 */
void
mono_setmmapjit (int flag)
{
	/* Ignored on HOST_WASM */
}


void*
mono_valloc (void *addr, size_t length, int flags, MonoMemAccountType type)
{
	g_assert (addr == NULL);
	return mono_valloc_aligned (length, mono_pagesize (), flags, type);
}

/*
 * Aligned blocks that the same request can reuse (memwalk, 2026-11-08; findings log "the dlmalloc memalign ratchet").
 *
 * dlmalloc's memalign mallocs request + alignment + 12 and gives the leading and trailing slack back, so the block it
 * returns frees into a chunk of exactly the request -- which the same memalign can never use again, and the slack it
 * gave back is soon held by small allocations, so the hole cannot coalesce either. Every sgen block goes through here:
 * each LOS object (512-aligned, one allocation each: wasm has no LOS sections), each major-heap arena (32 blocks aligned
 * to the block, 64 KiB on wasm since R528) and every mono_valloc (16 KiB pagesize). Under continuous chunk loading each major freed thousands of large
 * objects into holes no large object could reuse (19,352 free chunks of exactly 16,904 B = a freed int[4096]), and the
 * sbrk break climbed ~35 MB/min with in-use memory flat, up to the 4 GiB wall.
 *
 * With MONO_WASM_VALLOC_SLACK on, an alignment in (16, VALLOC_SLACK_MAX_ALIGN] on a block of at least
 * VALLOC_SLACK_MIN_RATIO x the alignment is served by malloc (size + alignment), aligned inside and kept whole, so it
 * frees into exactly what the next same-size request asks for. The slack (alignment bytes, split before and after
 * the block) is dead space: no other allocation shares the block's cards. mono_vfree is passed no alignment and a
 * header could not be told from dlmalloc's own, so the aligned ->
 * raw mapping lives in a side table (every slack block, so the slack counters are exact); an address not in it
 * (posix_memalign) is freed as is.
 * Larger alignments (the nursery: its own size) and small blocks (16 KiB internal-allocator blocks) keep posix_memalign.
 * Trap: VALLOC_SLACK_MAX_ALIGN must stay >= sgen's major block size, or arenas fall back to posix_memalign and ratchet.
 * The accounts keep counting the requested size; the slack is mono_wasm_valloc_slack_bytes.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#define VALLOC_SLACK_MAX_ALIGN (64 * 1024)
#define VALLOC_SLACK_MIN_RATIO 4
typedef struct { uintptr_t key, raw, extra; } VallocSlot;   /* key 0: empty, 1: deleted */
static VallocSlot *valloc_tab;
static size_t valloc_cap, valloc_used, valloc_dead;
static pthread_mutex_t valloc_lock = PTHREAD_MUTEX_INITIALIZER;
static int valloc_slack = -1;   /* MONO_WASM_VALLOC_SLACK, read once; default 1 */
size_t mono_wasm_valloc_slack_blocks, mono_wasm_valloc_slack_bytes, mono_wasm_valloc_slack_allocs, mono_wasm_valloc_slack_tablefail;

static inline size_t
valloc_hash (uintptr_t k, size_t cap)
{
	return ((k >> 3) * 2654435761u) & (cap - 1);
}

/* Under valloc_lock. Rehashes into a table of the size the live entries need; the old table is freed (nothing reads it
 * outside the lock). */
static gboolean
valloc_tab_grow (void)
{
	size_t ncap = valloc_cap ? valloc_cap : 1024;
	while ((valloc_used + 1) * 2 > ncap)
		ncap *= 2;
	VallocSlot *nt = (VallocSlot *)calloc (ncap, sizeof (VallocSlot));
	if (!nt)
		return FALSE;
	for (size_t i = 0; i < valloc_cap; i++) {
		if (valloc_tab [i].key <= 1)
			continue;
		size_t j = valloc_hash (valloc_tab [i].key, ncap);
		while (nt [j].key)
			j = (j + 1) & (ncap - 1);
		nt [j] = valloc_tab [i];
	}
	free (valloc_tab);
	valloc_tab = nt;
	valloc_cap = ncap;
	valloc_dead = 0;
	return TRUE;
}

static gboolean
valloc_tab_insert (void *addr, void *raw, size_t extra)
{
	gboolean ok = TRUE;
	pthread_mutex_lock (&valloc_lock);
	if ((valloc_used + valloc_dead + 1) * 10 > valloc_cap * 6)
		ok = valloc_tab_grow ();
	if (ok) {
		size_t j = valloc_hash ((uintptr_t)addr, valloc_cap);
		while (valloc_tab [j].key > 1)
			j = (j + 1) & (valloc_cap - 1);
		if (valloc_tab [j].key == 1)
			valloc_dead--;
		valloc_tab [j].key = (uintptr_t)addr;
		valloc_tab [j].raw = (uintptr_t)raw;
		valloc_tab [j].extra = extra;
		valloc_used++;
		mono_wasm_valloc_slack_allocs++;
		mono_wasm_valloc_slack_blocks++;
		mono_wasm_valloc_slack_bytes += extra;
	} else {
		mono_wasm_valloc_slack_tablefail++;
	}
	pthread_mutex_unlock (&valloc_lock);
	return ok;
}

/* The raw pointer recorded for ADDR, removing it; NULL when ADDR was not served by the slack path. */
static void *
valloc_tab_remove (void *addr)
{
	void *raw = NULL;
	pthread_mutex_lock (&valloc_lock);
	if (valloc_cap) {
		size_t j = valloc_hash ((uintptr_t)addr, valloc_cap);
		while (valloc_tab [j].key) {
			if (valloc_tab [j].key == (uintptr_t)addr) {
				raw = (void *)valloc_tab [j].raw;
				mono_wasm_valloc_slack_blocks--;
				mono_wasm_valloc_slack_bytes -= valloc_tab [j].extra;
				valloc_tab [j].key = 1;
				valloc_used--;
				valloc_dead++;
				break;
			}
			j = (j + 1) & (valloc_cap - 1);
		}
	}
	pthread_mutex_unlock (&valloc_lock);
	return raw;
}

/*
 * Huge GC objects lie at the end of memory, from the top down, like what a Unix process mmaps, and the malloc heap grows
 * towards them from below (emscripten_sbrk_set_limit, FNA-WASM-Build's emsdk.15.patch; without it they are malloc'ed as
 * the rest). Two reasons:
 *   - the heap never shrinks, so a block of hundreds of MB in it leaves a hole that small blocks soon break up. Freed at
 *     the end of memory it is part of the contiguous room again.
 *   - the GC scans the C stacks conservatively, and a thread's stack has a dozen words that look like addresses: dates,
 *     sizes, floats, flags in the high bits, the low half of a minute in nanoseconds. An array that covers a sixteenth of
 *     memory is hit by one of them more often than not, and many stay for as long as the program runs. So the GC notes where
 *     they point (mono_wasm_valloc_high_avoid), as Boehm's collector does with its black list, and a block goes to the
 *     highest place that none points to, or that the fewest do.
 */
#ifdef HOST_BROWSER
#include <emscripten/heap.h>
extern int emscripten_sbrk_set_limit (uintptr_t limit) __attribute__ ((weak));
#define HIGH_BLOCK_MIN ((size_t)64 << 20)   /* a smaller one below a huge one that dies would keep malloc out of its room */
/* The last 16 MB are where small negative integers and opaque ARGB colours point, words that any stack is full of */
#define HIGH_END_GAP ((size_t)16 << 20)
#define HIGH_MALLOC_ROOM ((size_t)32 << 20)   /* what malloc can still take while there is a block above it */
#define HIGH_MAX_BLOCKS 64
static struct { uintptr_t start, end; } high_blocks [HIGH_MAX_BLOCKS];   /* from the highest down */
static int high_count;
static uintptr_t high_used_from = UINTPTR_MAX;   /* the lowest address a block ever started at: from there on memory may be dirty */
static pthread_mutex_t high_lock = PTHREAD_MUTEX_INITIALIZER;
size_t mono_wasm_valloc_high_bytes;

/* For every MB of the address space whether a word that the GC scanned conservatively pointed there: bit 7 for the last major
 * collection, bit 6 for the one before it... Written by the GC (sgen-gc.c), read here in no particular order. */
guint8 mono_wasm_valloc_high_avoid [4096];

/* The best place for a block in [LO, HI): the start and, in COST, how much points there. 0 = none fits. */
static uintptr_t
high_block_place (uintptr_t lo, uintptr_t hi, size_t size, size_t alignment, unsigned *cost)
{
	const uintptr_t step = MAX (alignment, (size_t)1 << 20);
	uintptr_t best = 0;

	if (hi < lo || hi - lo < size)
		return 0;
	for (uintptr_t start = (hi - size) & ~(uintptr_t)(alignment - 1); start >= lo; start -= step) {
		unsigned c = 0;
		for (uintptr_t mb = start >> 20; mb <= (start + size - 1) >> 20; ++mb)
			c += mono_wasm_valloc_high_avoid [mb];
		if (!best || c < *cost) {
			best = start;
			*cost = c;
		}
		if (!c || start < step)
			break;
	}
	return best;
}

static void*
high_block_alloc (size_t size, size_t alignment, gboolean zero)
{
	uintptr_t start = 0, dirty_from;
	unsigned cost = 0;
	int i = 0;

	pthread_mutex_lock (&high_lock);
	if (high_count < HIGH_MAX_BLOCKS) {
		const uintptr_t end = emscripten_get_heap_max () - HIGH_END_GAP, brk = (uintptr_t)sbrk (0);
		uintptr_t hi = end;
		/* between the blocks, and below them all with some room left for malloc; if need be right at its end */
		for (int k = 0; k <= high_count + 1; ++k) {
			uintptr_t lo = k < high_count ? high_blocks [k].end : k == high_count ? brk + HIGH_MALLOC_ROOM : brk;
			unsigned c = 0;
			uintptr_t at = k <= high_count || !start ? high_block_place (lo, hi, size, alignment, &c) : 0;
			if (at && (!start || c < cost)) {
				start = at;
				cost = c;
				i = MIN (k, high_count);
			}
			if (k < high_count)
				hi = high_blocks [k].start;
		}
		const gboolean lowest = i == high_count;
		if (start && lowest && !emscripten_sbrk_set_limit (start))
			start = 0;
		/* above the others too: they need not reach the end of memory, so it may not have grown that far yet */
		if (start && emscripten_get_heap_size () < start + size && !emscripten_resize_heap (start + size)) {
			if (lowest)
				emscripten_sbrk_set_limit (high_count ? high_blocks [high_count - 1].start : 0);
			start = 0;
		}
	}
	if (!start) {
		pthread_mutex_unlock (&high_lock);
		return NULL;
	}
	memmove (&high_blocks [i + 1], &high_blocks [i], (high_count - i) * sizeof (high_blocks [0]));
	high_blocks [i].start = start;
	high_blocks [i].end = start + size;
	high_count++;
	mono_wasm_valloc_high_bytes += size;
	dirty_from = high_used_from;
	high_used_from = MIN (high_used_from, start);
	pthread_mutex_unlock (&high_lock);

	if (zero && dirty_from < start + size) {
		dirty_from = MAX (dirty_from, start);
		memset ((void *)dirty_from, 0, start + size - dirty_from);
	}
	return (void *)start;
}

static gboolean
high_block_free (uintptr_t addr)
{
	gboolean found = FALSE;

	pthread_mutex_lock (&high_lock);
	for (int i = 0; i < high_count && !found; ++i) {
		if (high_blocks [i].start != addr)
			continue;
		found = TRUE;
		mono_wasm_valloc_high_bytes -= high_blocks [i].end - addr;
		high_count--;
		memmove (&high_blocks [i], &high_blocks [i + 1], (high_count - i) * sizeof (high_blocks [0]));
		emscripten_sbrk_set_limit (high_count ? high_blocks [high_count - 1].start : 0);
	}
	pthread_mutex_unlock (&high_lock);
	return found;
}
#endif /* HOST_BROWSER */

void*
mono_valloc_aligned (size_t size, size_t alignment, int flags, MonoMemAccountType type)
{
#ifdef DISABLE_THREADS
	void *old_sbrk = NULL;
	if ((flags & MONO_MMAP_NOZERO) == 0) {
		old_sbrk = sbrk (0);
	}
#endif

	void *res = NULL;
#ifdef HOST_BROWSER
	if (type == MONO_MEM_ACCOUNT_SGEN_LOS && size >= HIGH_BLOCK_MIN && emscripten_sbrk_set_limit) {
		res = high_block_alloc (size, alignment, (flags & MONO_MMAP_NOZERO) == 0);
		if (res) {
			mono_account_mem (type, (ssize_t)size);
			return res;
		}
	}
#endif
	if (valloc_slack < 0) {
		const char *e = getenv ("MONO_WASM_VALLOC_SLACK");
		valloc_slack = e ? atoi (e) : 1;
		fprintf (stderr, "[wasm-valloc] slack=%d (aligned blocks served by malloc + alignment up to %d B alignment)\n", valloc_slack, VALLOC_SLACK_MAX_ALIGN);
	}
	if (valloc_slack && alignment > 16 && alignment <= VALLOC_SLACK_MAX_ALIGN && size / VALLOC_SLACK_MIN_RATIO >= alignment
	    && size <= SIZE_MAX - alignment) {
		void *raw = malloc (size + alignment);
		if (!raw)
			return NULL;
		res = (void *)(((uintptr_t)raw + alignment - 1) & ~(uintptr_t)(alignment - 1));
		if (!valloc_tab_insert (res, raw, alignment)) {
			free (raw);
			return NULL;
		}
	} else if (posix_memalign (&res, alignment, size))
		return NULL;

#ifdef DISABLE_THREADS
	gboolean dirty = old_sbrk > res;
#ifdef HOST_BROWSER
	// or that a huge block used to be there
	dirty |= (uintptr_t)res + size > high_used_from;
#endif
	if ((flags & MONO_MMAP_NOZERO) == 0 && dirty) {
		// this means that we got an old block, not the new block from sbrk
		memset (res, 0, size);
	}
#else
	if ((flags & MONO_MMAP_NOZERO) == 0) {
		memset (res, 0, size);
	}
#endif

	mono_account_mem (type, (ssize_t)size);

	return res;
}

int
mono_vfree (void *addr, size_t length, MonoMemAccountType type)
{
	// NOTE: this doesn't implement partial freeing like munmap does
	// (sgen's major heap frees only whole arenas on wasm, R502)
#ifdef HOST_BROWSER
	if (type == MONO_MEM_ACCOUNT_SGEN_LOS && length >= HIGH_BLOCK_MIN && high_block_free ((uintptr_t)addr)) {
		mono_account_mem (type, -(ssize_t)length);
		return 0;
	}
#endif
	void *raw = valloc_cap ? valloc_tab_remove (addr) : NULL;
	g_free (raw ? raw : addr);

	mono_account_mem (type, -(ssize_t)length);

	return 0;
}

void*
mono_file_map (size_t length, int flags, int fd, guint64 offset, void **ret_handle)
{
	void *ptr;
	int mflags = 0;
	int prot = prot_from_flags (flags);
	/* translate the flags */
	if (flags & MONO_MMAP_PRIVATE)
		mflags |= MAP_PRIVATE;
	if (flags & MONO_MMAP_SHARED)
		mflags |= MAP_SHARED;
	if (flags & MONO_MMAP_FIXED)
		mflags |= MAP_FIXED;

	if (length == 0)
		/* emscripten throws an exception on 0 length */
		return NULL;

	BEGIN_CRITICAL_SECTION;
	ptr = mmap (0, length, prot, mflags, fd, offset);
	END_CRITICAL_SECTION;
	if (ptr == MAP_FAILED)
		return NULL;
	*ret_handle = (void*)length;
	return ptr;
}

void*
mono_file_map_error (size_t length, int flags, int fd, guint64 offset, void **ret_handle,
	const char *filepath, char **error_message)
{
	return mono_file_map (length, flags, fd, offset, ret_handle);
}

int
mono_file_unmap (void *addr, void *handle)
{
	int res;

	BEGIN_CRITICAL_SECTION;
	res = munmap (addr, (size_t)handle);
	END_CRITICAL_SECTION;

	return res;
}

int
mono_mprotect (void *addr, size_t length, int flags)
{
	if (flags & MONO_MMAP_DISCARD) {
		memset (addr, 0, length);
	}
	return 0;
}

#endif
