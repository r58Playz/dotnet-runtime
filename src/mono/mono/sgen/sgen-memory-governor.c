/**
 * \file
 * When to schedule collections based on memory usage.
 *
 * Author:
 * 	Rodrigo Kumpera (rkumpera@novell.com)
 *
 * Copyright 2001-2003 Ximian, Inc
 * Copyright 2003-2010 Novell, Inc.
 * Copyright 2011 Xamarin Inc (http://www.xamarin.com)
 * Copyright (C) 2012 Xamarin Inc
 *
 * Licensed under the MIT license. See LICENSE file in the project root for full license information.
 */

#include "config.h"
#ifdef HAVE_SGEN_GC

#include <stdlib.h>

#include "mono/sgen/sgen-gc.h"
#include "mono/sgen/sgen-memory-governor.h"
#include "mono/sgen/sgen-workers.h"
#include "mono/sgen/sgen-client.h"
#include "mono/utils/memfuncs.h"

/*
 * The allowance we are targeting is a third of the current heap size. Still, we
 * allow the heap to grow at least 4 times the nursery size before triggering a
 * major, to reduce unnecessary collections. We make sure we don't set the minimum
 * allowance too high when using a soft heap limit.
 */
#define MIN_MINOR_COLLECTION_ALLOWANCE	(MIN(((mword)(sgen_nursery_size * default_allowance_nursery_size_ratio)), (soft_heap_limit * SGEN_DEFAULT_ALLOWANCE_HEAP_SIZE_RATIO)))

static SgenPointerQueue log_entries = SGEN_POINTER_QUEUE_INIT (INTERNAL_MEM_TEMPORARY);
static mono_mutex_t log_entries_mutex;

mword sgen_total_promoted_size = 0;
mword sgen_total_allocated_major = 0;
static mword total_promoted_size_start;
static mword total_allocated_major_end;

/*Heap limits and allocation knobs*/
static mword max_heap_size = ((mword)0)- ((mword)1);
static mword soft_heap_limit = ((mword)0) - ((mword)1);

static double default_allowance_nursery_size_ratio = SGEN_DEFAULT_ALLOWANCE_NURSERY_SIZE_RATIO;

/**/
static mword allocated_heap;
static mword total_alloc = 0;
static mword total_alloc_max = 0;

static SGEN_TV_DECLARE(last_minor_start);
static SGEN_TV_DECLARE(last_major_start);

/* GC triggers. */

static gboolean debug_print_allowance = FALSE;


/* use this to tune when to do a major/minor collection */
static mword major_collection_trigger_size;

#ifdef HOST_BROWSER
#include <unistd.h>
#include <emscripten/heap.h>

/*
 * A wasm32 memory is 4 GiB at most, and the GC heap shares it with everything malloc'ed: metadata, compiled code, an
 * application's own native memory. The allowances here know the GC heap alone, so a heap of 1.5 GB may grow by a third
 * and keep a third of its blocks empty in reserve while the next malloc finds nothing. So what a collection allows is
 * also bounded by the room there is: an eighth of it past a reserve. The share is that small because the memory never
 * shrinks: whatever garbage gets to lie at its end takes from the one contiguous piece that a large allocation needs.
 *
 * MONO_GC_WASM_RESERVE_MB (default 160): that reserve. Below it a minor collection asks for a major one, once the heap
 * has grown by WASM_MIN_ALLOWANCE since the last: a concurrent one, for a serial one stops a 2 GB heap for a second, and
 * a program can live below the reserve for good. Below a third of it the serial one, which also compacts, has to be, and
 * a concurrent one that is running is finished in its pause. 0: no bound, as before.
 */
#define WASM_MIN_ALLOWANCE ((size_t)48 << 20)
#define WASM_ALLOWANCE_SHARE 8
extern size_t emscripten_dlmalloc_inuse (void) __attribute__ ((weak));   /* FNA-WASM-Build's emsdk.10.patch */
extern size_t mono_wasm_valloc_high_bytes;   /* mono-mmap-wasm.c: the huge objects outside the malloc heap */
static size_t wasm_reserve = (size_t)160 << 20;
static size_t wasm_heap_after_major;

/* What can still be allocated: holes in the malloc heap count, though not every size fits in them. */
static size_t
wasm_room (void)
{
	size_t max = emscripten_get_heap_max ();
	size_t used = (emscripten_dlmalloc_inuse ? emscripten_dlmalloc_inuse () : (size_t)sbrk (0)) + mono_wasm_valloc_high_bytes;
	return used < max ? max - used : 0;
}

static size_t
wasm_bound_allowance (size_t allowance, size_t reusable)
{
	if (!wasm_reserve)
		return allowance;
	size_t room = wasm_room () + reusable;
	size_t bound = room > wasm_reserve ? (room - wasm_reserve) / WASM_ALLOWANCE_SHARE : 0;
	return MIN (allowance, MAX (bound, WASM_MIN_ALLOWANCE));
}

static gboolean
wasm_short_of_room (size_t heap_size)
{
	return wasm_reserve && heap_size > wasm_heap_after_major + WASM_MIN_ALLOWANCE && wasm_room () < wasm_reserve;
}

static gboolean
wasm_out_of_room (size_t heap_size)
{
	return wasm_short_of_room (heap_size) && wasm_room () < wasm_reserve / 3;
}

/*
 * How full the blocks of a slot size must be for the next major collection to leave them alone. The usual two thirds let
 * a third of the heap be holes that only the GC can fill. With less than WASM_COMPACT_ROOM left for everything else that
 * is no longer a fair trade for the copying it saves.
 */
#define WASM_COMPACT_ROOM ((size_t)1024 << 20)
#define WASM_COMPACT_THRESHOLD 0.9f
float
sgen_memgov_evacuation_threshold (float threshold)
{
	return wasm_reserve && threshold < WASM_COMPACT_THRESHOLD && wasm_room () < WASM_COMPACT_ROOM ? WASM_COMPACT_THRESHOLD : threshold;
}

/* Whether a major collection is to empty whole block arenas for the rest of the program (ms_choose_sparse_arenas). */
gboolean
sgen_memgov_short_of_room_for_arenas (void)
{
	return wasm_reserve && wasm_room () < WASM_COMPACT_ROOM;
}

/* Written with the world stopped, when nothing may be logged: printed at the collection's end. */
static size_t arenas_chosen, arenas_fixed, arenas_all, arenas_live, arenas_empty, arenas_freed, arenas_empty_after;
void
sgen_memgov_note_arenas (size_t chosen, size_t fixed, size_t all, size_t live, size_t empty)
{
	arenas_fixed = fixed;
	arenas_chosen = chosen;
	arenas_all = all;
	arenas_live = live;
	arenas_empty = empty;
}

void
sgen_memgov_note_freed_arenas (size_t freed, size_t empty)
{
	arenas_freed = freed;
	arenas_empty_after = empty;
}
#endif

static mword major_pre_sweep_heap_size;
static mword major_start_heap_size;

static gboolean need_calculate_minor_collection_allowance;

/* The size of the LOS after the last major collection, after sweeping. */
static mword last_collection_los_memory_usage = 0;
static mword last_used_slots_size = 0;

static mword sgen_memgov_available_free_space (void);

/* GC trigger heuristics. */

static void
sgen_memgov_calculate_minor_collection_allowance (void)
{
	size_t new_major, new_heap_size, allowance_target, allowance;
	size_t decrease;

	if (!need_calculate_minor_collection_allowance)
		return;

	SGEN_ASSERT (0, sgen_major_collector.have_swept (), "Can only calculate allowance if heap is swept");

	new_major = sgen_major_collector.get_bytes_survived_last_sweep ();
	new_heap_size = new_major + last_collection_los_memory_usage;

	/*
	 * We allow the heap to grow by one third its current size before we start the next
	 * major collection.
	 */
	allowance_target = GDOUBLE_TO_SIZE (new_heap_size * SGEN_DEFAULT_ALLOWANCE_HEAP_SIZE_RATIO);

	allowance = MAX (allowance_target, GDOUBLE_TO_SIZE (MIN_MINOR_COLLECTION_ALLOWANCE));

	/*
	 * For the concurrent collector, we decrease the allowance relative to the memory
	 * growth during the M&S phase, survival rate of the collection and the allowance
	 * ratio.
	 */
	decrease = GDOUBLE_TO_SIZE ((major_pre_sweep_heap_size - major_start_heap_size) * ((float)new_heap_size / major_pre_sweep_heap_size) * (SGEN_DEFAULT_ALLOWANCE_HEAP_SIZE_RATIO + 1));
	if (decrease > allowance)
		decrease = allowance;
	allowance -= decrease;

	if (new_heap_size + allowance > soft_heap_limit) {
		if (new_heap_size > soft_heap_limit)
			allowance = GDOUBLE_TO_SIZE (MIN_MINOR_COLLECTION_ALLOWANCE);
		else
			allowance = MAX (soft_heap_limit - new_heap_size, GDOUBLE_TO_SIZE (MIN_MINOR_COLLECTION_ALLOWANCE));
	}

#ifdef HOST_BROWSER
	wasm_heap_after_major = new_heap_size;
	allowance = wasm_bound_allowance (allowance, sgen_major_collector.get_num_empty_blocks () * sgen_major_collector.section_size);
#endif

	/* FIXME: Why is this here? */
	if (sgen_major_collector.free_swept_blocks) {
		size_t reserve = GDOUBLE_TO_SIZE (sgen_major_collector.get_num_major_sections () * SGEN_DEFAULT_ALLOWANCE_HEAP_SIZE_RATIO);
#ifdef HOST_BROWSER
		/* no more blocks than the heap may fill before the next major collection */
		if (wasm_reserve)
			reserve = MIN (reserve, allowance / sgen_major_collector.section_size);
#endif
		sgen_major_collector.free_swept_blocks (reserve);
	}

	major_collection_trigger_size = new_heap_size + allowance;

	need_calculate_minor_collection_allowance = FALSE;

	if (debug_print_allowance) {
		SGEN_LOG (0, "Surviving sweep: %ld bytes (%ld major, %ld LOS)", (long)new_heap_size, (long)new_major, (long)last_collection_los_memory_usage);
		SGEN_LOG (0, "Allowance: %ld bytes", (long)allowance);
		SGEN_LOG (0, "Trigger size: %ld bytes", (long)major_collection_trigger_size);
	}
}

// This can be called while sweep is running to determine earlier if there is so much memory growth
// that we know we will require a GC once sweep finishes.
static gboolean
sgen_need_major_collection_conservative (void)
{
	size_t min_heap_size = sgen_los_memory_usage + sgen_major_collector.get_min_live_major_sections () * sgen_major_collector.section_size;

	size_t max_last_collection_heap_size = last_collection_los_memory_usage + sgen_major_collector.get_max_last_major_survived_sections () * sgen_major_collector.section_size;
	size_t max_allowance = GDOUBLE_TO_SIZE (max_last_collection_heap_size * SGEN_DEFAULT_ALLOWANCE_HEAP_SIZE_RATIO);
	max_allowance = MAX (max_allowance, GDOUBLE_TO_SIZE (MIN_MINOR_COLLECTION_ALLOWANCE));

	return min_heap_size > (max_last_collection_heap_size + max_allowance);
}

static size_t
get_heap_size (void)
{
	return sgen_major_collector.get_num_major_sections () * sgen_major_collector.section_size + sgen_los_memory_usage;
}

static void
update_gc_info (mword used_slots_size)
{
	mword major_size = sgen_major_collector.get_num_major_sections () * sgen_major_collector.section_size;
	mword major_size_in_use = used_slots_size + sgen_total_allocated_major - total_allocated_major_end;

	sgen_gc_info.heap_size_bytes = major_size + sgen_los_memory_usage_total;
	sgen_gc_info.fragmented_bytes = sgen_gc_info.heap_size_bytes - sgen_los_memory_usage - major_size_in_use;
	sgen_gc_info.total_committed_bytes = major_size_in_use + sgen_los_memory_usage;
	sgen_gc_info.total_promoted_bytes = sgen_total_promoted_size - total_promoted_size_start;
	sgen_gc_info.total_major_size_bytes = major_size;
	sgen_gc_info.total_major_size_in_use_bytes = major_size_in_use;
	sgen_gc_info.total_los_size_bytes = sgen_los_memory_usage_total;
	sgen_gc_info.total_los_size_in_use_bytes = sgen_los_memory_usage;
}

static void
update_gc_info_memory_load (void)
{
	// We update this separately because it is not safe to do it during GC stw
	guint64 physical_ram_size = mono_determine_physical_ram_size ();
	sgen_gc_info.memory_load_bytes = physical_ram_size ? sgen_gc_info.total_available_memory_bytes - (guint64)(((double)sgen_gc_info.total_available_memory_bytes*mono_determine_physical_ram_available_size ())/physical_ram_size) : 0;
}

gboolean
sgen_need_major_collection (mword space_needed, gboolean *forced)
{
	size_t heap_size;

	*forced = FALSE;

	if (sgen_get_concurrent_collection_in_progress ()) {
		heap_size = get_heap_size ();

		if (heap_size <= major_collection_trigger_size)
			return FALSE;

		/*
		 * The more the heap grows, the more we need to decrease the allowance above,
		 * in order to have similar trigger sizes as the synchronous collector.
		 * If the heap grows so much that we would need to have a negative allowance,
		 * we force the finishing of the collection, to avoid increased memory usage.
		 */
		if ((heap_size - major_start_heap_size) > major_start_heap_size * SGEN_DEFAULT_ALLOWANCE_HEAP_SIZE_RATIO)
			return TRUE;
#ifdef HOST_BROWSER
		if (wasm_out_of_room (heap_size))
			return TRUE;
#endif
		return FALSE;
	}

	if (!sgen_major_collector.have_swept ()) {
		if (sgen_need_major_collection_conservative ())
			return TRUE;
		return FALSE;
	}

	if (space_needed > sgen_memgov_available_free_space ())
		return TRUE;

	sgen_memgov_calculate_minor_collection_allowance ();

	heap_size = get_heap_size ();

	*forced = heap_size > soft_heap_limit;
#ifdef HOST_BROWSER
	if (wasm_short_of_room (heap_size)) {
		*forced = *forced || wasm_out_of_room (heap_size);
		return TRUE;
	}
#endif
	return heap_size > major_collection_trigger_size;
}

void
sgen_memgov_minor_collection_start (void)
{
	total_promoted_size_start = sgen_total_promoted_size;
	SGEN_TV_GETTIME (last_minor_start);
}

static void
sgen_add_log_entry (SgenLogEntry *log_entry)
{
	mono_os_mutex_lock (&log_entries_mutex);
	sgen_pointer_queue_add (&log_entries, log_entry);
	mono_os_mutex_unlock (&log_entries_mutex);
}

void
sgen_memgov_minor_collection_end (const char *reason, gboolean is_overflow)
{
	update_gc_info (last_used_slots_size);

	if (mono_trace_is_traced (G_LOG_LEVEL_INFO, MONO_TRACE_GC)) {
		SgenLogEntry *log_entry = (SgenLogEntry*)sgen_alloc_internal (INTERNAL_MEM_LOG_ENTRY);
		SGEN_TV_DECLARE (current_time);
		SGEN_TV_GETTIME (current_time);

		log_entry->type = SGEN_LOG_NURSERY;
		log_entry->reason = reason;
		log_entry->is_overflow = is_overflow;
		log_entry->time = SGEN_TV_ELAPSED (last_minor_start, current_time);
		log_entry->promoted_size = (mword)sgen_gc_info.total_promoted_bytes;
		log_entry->major_size = (mword)sgen_gc_info.total_major_size_bytes;
		log_entry->major_size_in_use = (mword)sgen_gc_info.total_major_size_in_use_bytes;
		log_entry->major_empty_reserved_size = (mword)sgen_major_collector.get_num_empty_blocks () * sgen_major_collector.section_size;
		log_entry->los_size = (mword)sgen_gc_info.total_los_size_bytes;
		log_entry->los_size_in_use = (mword)sgen_gc_info.total_los_size_in_use_bytes;

		sgen_add_log_entry (log_entry);
	}
}

void
sgen_memgov_major_pre_sweep (void)
{
	if (sgen_get_concurrent_collection_in_progress ()) {
		major_pre_sweep_heap_size = get_heap_size ();
	} else {
		/* We decrease the allowance only in the concurrent case */
		major_pre_sweep_heap_size = major_start_heap_size;
	}
}

void
sgen_memgov_major_post_sweep (mword used_slots_size)
{
	update_gc_info (used_slots_size);

	if (mono_trace_is_traced (G_LOG_LEVEL_INFO, MONO_TRACE_GC)) {
		SgenLogEntry *log_entry = (SgenLogEntry*)sgen_alloc_internal (INTERNAL_MEM_LOG_ENTRY);

		log_entry->type = SGEN_LOG_MAJOR_SWEEP_FINISH;
		log_entry->major_size = (mword)sgen_gc_info.total_major_size_bytes;
		log_entry->major_size_in_use = (mword)sgen_gc_info.total_major_size_in_use_bytes;

		sgen_add_log_entry (log_entry);
	}

	last_used_slots_size = used_slots_size;
}

void
sgen_memgov_major_collection_start (gboolean concurrent, const char *reason)
{
	need_calculate_minor_collection_allowance = TRUE;
	major_start_heap_size = get_heap_size ();

	if (debug_print_allowance) {
		SGEN_LOG (0, "Starting collection with heap size %ld bytes", (long)major_start_heap_size);
	}
	if (concurrent && mono_trace_is_traced (G_LOG_LEVEL_INFO, MONO_TRACE_GC)) {
		SgenLogEntry *log_entry = (SgenLogEntry*)sgen_alloc_internal (INTERNAL_MEM_LOG_ENTRY);

		log_entry->type = SGEN_LOG_MAJOR_CONC_START;
		log_entry->reason = reason;

		sgen_add_log_entry (log_entry);
	}
	SGEN_TV_GETTIME (last_major_start);
}

void
sgen_memgov_major_collection_end (gboolean forced, gboolean concurrent, const char *reason, gboolean is_overflow)
{
	if (mono_trace_is_traced (G_LOG_LEVEL_INFO, MONO_TRACE_GC)) {
		SgenLogEntry *log_entry = (SgenLogEntry*)sgen_alloc_internal (INTERNAL_MEM_LOG_ENTRY);
		SGEN_TV_DECLARE (current_time);
		SGEN_TV_GETTIME (current_time);

		if (concurrent) {
			log_entry->type = SGEN_LOG_MAJOR_CONC_FINISH;
		} else {
			log_entry->type = SGEN_LOG_MAJOR_SERIAL;
		}
		log_entry->time = SGEN_TV_ELAPSED (last_major_start, current_time);
		log_entry->reason = reason;
		log_entry->is_overflow = is_overflow;
		log_entry->los_size = sgen_los_memory_usage_total;
		log_entry->los_size_in_use = sgen_los_memory_usage;

		sgen_add_log_entry (log_entry);
	}

	last_collection_los_memory_usage = sgen_los_memory_usage;
	total_allocated_major_end = sgen_total_allocated_major;
	/* Short of room, a serial major also hands back what it freed at once: whoever asked for it (a native allocation that
	 * found none, say) is waiting for that, and the next minor may be far off. */
	if (forced || (!concurrent && sgen_memgov_short_of_room_for_arenas ())) {
		sgen_get_major_collector ()->finish_sweeping ();
		sgen_memgov_calculate_minor_collection_allowance ();
	}
}

void
sgen_memgov_collection_start (int generation)
{
}

static void
sgen_output_log_entry (SgenLogEntry *entry, gint64 stw_time, int generation)
{
	char full_timing_buff [1024];
	full_timing_buff [0] = '\0';

	if (!entry->is_overflow)
                sprintf (full_timing_buff, "stw %.2fms", stw_time / 10000.0f);

	switch (entry->type) {
		case SGEN_LOG_NURSERY:
			mono_trace (G_LOG_LEVEL_DEBUG, MONO_TRACE_GC, "GC_MINOR%s: (%s) time %.2fms, %s promoted %luK major size: %luK in use: %luK empty reserved: %luK los size: %luK in use: %luK",
				entry->is_overflow ? "_OVERFLOW" : "",
				entry->reason ? entry->reason : "",
				entry->time / 10000.0f,
				(generation == GENERATION_NURSERY) ? full_timing_buff : "",
				(unsigned long)entry->promoted_size / 1024,
				(unsigned long)entry->major_size / 1024,
				(unsigned long)entry->major_size_in_use / 1024,
				(unsigned long)entry->major_empty_reserved_size / 1024,
				(unsigned long)entry->los_size / 1024,
				(unsigned long)entry->los_size_in_use / 1024);
			break;
		case SGEN_LOG_MAJOR_SERIAL:
			mono_trace (G_LOG_LEVEL_DEBUG, MONO_TRACE_GC, "GC_MAJOR%s: (%s) time %.2fms, %s los size: %luK in use: %luK",
				entry->is_overflow ? "_OVERFLOW" : "",
				entry->reason ? entry->reason : "",
				(int)entry->time / 10000.0f,
				full_timing_buff,
				(unsigned long)entry->los_size / 1024,
				(unsigned long)entry->los_size_in_use / 1024);
			break;
		case SGEN_LOG_MAJOR_CONC_START:
			mono_trace (G_LOG_LEVEL_DEBUG, MONO_TRACE_GC, "GC_MAJOR_CONCURRENT_START: (%s)", entry->reason ? entry->reason : "");
			break;
		case SGEN_LOG_MAJOR_CONC_FINISH:
			mono_trace (G_LOG_LEVEL_DEBUG, MONO_TRACE_GC, "GC_MAJOR_CONCURRENT_FINISH: (%s) time %.2fms, %s los size: %luK in use: %luK",
				entry->reason ? entry->reason : "",
				entry->time / 10000.0f,
				full_timing_buff,
				(unsigned long)entry->los_size / 1024,
				(unsigned long)entry->los_size_in_use / 1024);
			break;
		case SGEN_LOG_MAJOR_SWEEP_FINISH:
			mono_trace (G_LOG_LEVEL_DEBUG, MONO_TRACE_GC, "GC_MAJOR_SWEEP: major size: %luK in use: %luK empty reserved: %luK",
				(unsigned long)entry->major_size / 1024,
				(unsigned long)entry->major_size_in_use / 1024,
				(unsigned long)entry->major_empty_reserved_size / 1024);
			break;
		default:
			SGEN_ASSERT (0, FALSE, "Invalid log entry type");
			break;
	}
}

void
sgen_memgov_collection_end (int generation, gint64 stw_time)
{
	/*
	 * At this moment the world has been restarted which means we can log all pending entries
	 * without risking deadlocks.
	 */
	if (mono_trace_is_traced (G_LOG_LEVEL_INFO, MONO_TRACE_GC)) {
		size_t i;
		SGEN_ASSERT (0, !sgen_is_world_stopped (), "We can't log if the world is stopped");
		mono_os_mutex_lock (&log_entries_mutex);
		for (i = 0; i < log_entries.next_slot; i++) {
			sgen_output_log_entry ((SgenLogEntry*)log_entries.data [i], stw_time, generation);
			sgen_free_internal (log_entries.data [i], INTERNAL_MEM_LOG_ENTRY);
		}
		sgen_pointer_queue_clear (&log_entries);
		mono_os_mutex_unlock (&log_entries_mutex);
#ifdef HOST_BROWSER
		if (arenas_all) {
			mono_trace (G_LOG_LEVEL_DEBUG, MONO_TRACE_GC, "GC_MAJOR_ARENAS: emptying %lu of %lu (%lu have pinned objects), %luK live in them, %luK empty before; %lu freed, %luK empty left",
				(unsigned long)arenas_chosen, (unsigned long)arenas_all, (unsigned long)arenas_fixed, (unsigned long)arenas_live / 1024, (unsigned long)arenas_empty / 1024,
				(unsigned long)arenas_freed, (unsigned long)arenas_empty_after / 1024);
			arenas_all = 0;
			arenas_freed = 0;
		}
#endif
	}

	update_gc_info_memory_load ();
}

/*
Global GC memory tracking.
This tracks the total usage of memory by the GC. This includes
managed and unmanaged memory.
*/

static unsigned long
prot_flags_for_activate (int activate)
{
	unsigned long prot_flags = activate? MONO_MMAP_READ|MONO_MMAP_WRITE: MONO_MMAP_NONE;
	return prot_flags | MONO_MMAP_PRIVATE | MONO_MMAP_ANON;
}

void
sgen_assert_memory_alloc (void *ptr, size_t requested_size, const char *assert_description)
{
	if (ptr || !assert_description)
		return;
	fprintf (stderr, "Error: Garbage collector could not allocate %" G_GSIZE_FORMAT "u bytes of memory for %s.\n", requested_size, assert_description);
	exit (1);
}

/*
 * Allocate a big chunk of memory from the OS (usually 64KB to several megabytes).
 * This must not require any lock.
 */
void*
sgen_alloc_os_memory (size_t size, SgenAllocFlags flags, const char *assert_description, MonoMemAccountType type)
{
	void *ptr;

	g_assert (!(flags & ~(SGEN_ALLOC_HEAP | SGEN_ALLOC_ACTIVATE)));

	ptr = mono_valloc (0, size, prot_flags_for_activate (flags & SGEN_ALLOC_ACTIVATE), type);
	sgen_assert_memory_alloc (ptr, size, assert_description);
	if (ptr) {
		SGEN_ATOMIC_ADD_P (total_alloc, size);
		total_alloc_max = MAX (total_alloc_max, total_alloc);
	}
	return ptr;
}

/* size must be a power of 2 */
// FIXME: remove assert_description
void*
sgen_alloc_os_memory_aligned (size_t size, mword alignment, SgenAllocFlags flags, const char *assert_description, MonoMemAccountType type)
{
	void *ptr;

	g_assert (!(flags & ~(SGEN_ALLOC_HEAP | SGEN_ALLOC_ACTIVATE)));

	ptr = mono_valloc_aligned (size, alignment, prot_flags_for_activate (flags & SGEN_ALLOC_ACTIVATE), type);
	sgen_assert_memory_alloc (ptr, size, assert_description);
	if (ptr) {
		SGEN_ATOMIC_ADD_P (total_alloc, size);
		total_alloc_max = MAX (total_alloc_max, total_alloc);
	}
	return ptr;
}

/*
 * Free the memory returned by sgen_alloc_os_memory (), returning it to the OS.
 */
void
sgen_free_os_memory (void *addr, size_t size, SgenAllocFlags flags, MonoMemAccountType type)
{
	g_assert (!(flags & ~SGEN_ALLOC_HEAP));

	mono_vfree (addr, size, type);
	SGEN_ATOMIC_ADD_P (total_alloc, -(gssize)size);
	total_alloc_max = MAX (total_alloc_max, total_alloc);
}

size_t
sgen_gc_get_total_heap_allocation (void)
{
	return total_alloc;
}


/*
Heap Sizing limits.
This limit the max size of the heap. It takes into account
only memory actively in use to hold heap objects and not
for other parts of the GC.
 */
static mword
sgen_memgov_available_free_space (void)
{
	return max_heap_size - MIN (allocated_heap, max_heap_size);
}

void
sgen_memgov_release_space (mword size, int space)
{
	SGEN_ATOMIC_ADD_P (allocated_heap, -(gssize)size);
}

gboolean
sgen_memgov_try_alloc_space (mword size, int space)
{
	if (sgen_memgov_available_free_space () < size) {
		SGEN_ASSERT (4, !sgen_workers_is_worker_thread (mono_native_thread_id_get ()), "Memory shouldn't run out in worker thread");
		return FALSE;
	}

	SGEN_ATOMIC_ADD_P (allocated_heap, size);
	sgen_client_total_allocated_heap_changed (allocated_heap);
	return TRUE;
}

void
sgen_memgov_init (size_t max_heap, size_t soft_limit, gboolean debug_allowance, double allowance_ratio)
{
	if (soft_limit)
		soft_heap_limit = soft_limit;

	debug_print_allowance = debug_allowance;
#ifdef HOST_BROWSER
	{
		char *reserve = g_getenv ("MONO_GC_WASM_RESERVE_MB");
		if (reserve && *reserve)
			wasm_reserve = (size_t)MAX (atoi (reserve), 0) << 20;
		g_free (reserve);
	}
#endif
	major_collection_trigger_size = GDOUBLE_TO_SIZE (MIN_MINOR_COLLECTION_ALLOWANCE);

	mono_counters_register ("Memgov alloc", MONO_COUNTER_GC | MONO_COUNTER_WORD | MONO_COUNTER_BYTES | MONO_COUNTER_VARIABLE, (void*)&total_alloc);
	mono_counters_register ("Memgov max alloc", MONO_COUNTER_GC | MONO_COUNTER_WORD | MONO_COUNTER_BYTES | MONO_COUNTER_MONOTONIC, (void*)&total_alloc_max);

	mono_os_mutex_init (&log_entries_mutex);

	sgen_register_fixed_internal_mem_type (INTERNAL_MEM_LOG_ENTRY, sizeof (SgenLogEntry));

	sgen_gc_info.total_nursery_size_bytes = sgen_get_nursery_end () - sgen_get_nursery_start ();

	if (allowance_ratio)
		default_allowance_nursery_size_ratio = allowance_ratio;

	if (max_heap == 0) {
		sgen_gc_info.total_available_memory_bytes = mono_determine_physical_ram_size ();

		// This threshold is commonly used by software caches to detect when they are approaching the limit of available memory.
		// In sgen it is not adjusted dynamically, since sgen does not adjust compaction strategies based on a threshold.
		sgen_gc_info.high_memory_load_threshold_bytes = GDOUBLE_TO_UINT64 (.9 * sgen_gc_info.total_available_memory_bytes);

		if (!sgen_gc_info.total_available_memory_bytes) {
			SGEN_LOG(9, "Warning: Unable to determine physical ram size for GCMemoryInfo");
		}

		return;
	}

	if (max_heap < soft_limit) {
		sgen_env_var_error (MONO_GC_PARAMS_NAME, "Setting to minimum.", "`max-heap-size` must be at least as large as `soft-heap-limit`.");
		max_heap = soft_limit;
	}

	if (max_heap < SGEN_DEFAULT_NURSERY_SIZE * 4) {
		sgen_env_var_error (MONO_GC_PARAMS_NAME, "Setting to minimum.", "`max-heap-size` must be at least 4 times as large as `nursery size`.");
		max_heap = SGEN_DEFAULT_NURSERY_SIZE * 4;
	}
	max_heap_size = max_heap;

	sgen_gc_info.total_available_memory_bytes = max_heap;
	sgen_gc_info.high_memory_load_threshold_bytes = GDOUBLE_TO_UINT64 (.9 * sgen_gc_info.total_available_memory_bytes);
}

#endif
