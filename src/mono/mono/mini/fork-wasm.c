/**
 * \file
 * The runtime in a forked child (coop threads: mono/utils/mono-wasm-coop.c).
 *
 * The heap is the parent's. What has to change is what described the stacks that are gone: the one of the thread that
 * forked, which goes on with an empty one, and those of the threads that the child does not have.
 */

#include "config.h"
#include <mono/utils/mono-compiler.h>
#include <mono/utils/mono-wasm-coop.h>

#if MONO_WASM_REALM_SHARED

#include "mini.h"
#include "mini-runtime.h"
#include <mono/metadata/class-internals.h>
#include <mono/metadata/gc-internals.h>
#include <mono/metadata/handle.h>
#include <mono/metadata/monitor.h>
#include <mono/metadata/threads-types.h>
#include <mono/utils/mono-threads.h>
#include <mono/utils/mono-threads-coop.h>
#include <mono/utils/mono-tls-inline.h>

extern void mono_interp_wasm_fork_child (void);
extern void mono_monitor_wasm_fork_child (void);
extern void mono_gc_wasm_fork_child (void);
void mono_wasm_fork_init (void);

static GArray *fork_threads;               /* gchandles of the other managed threads, dead or alive */

static void
fork_self (void)
{
	MonoThreadInfo *self = mono_thread_info_current ();
	MonoJitTlsData *jit_tls = mono_tls_get_jit_tls ();
	HandleStack *handles = self->handle_stack;

	/* its stack is empty: so are the lists that go through it */
	mono_set_lmf (jit_tls->first_lmf);
	jit_tls->thrown_exc = 0;
	jit_tls->thrown_non_exc = 0;
	mono_interp_wasm_fork_child ();
	handles->top = handles->bottom;
	handles->bottom->size = 0;

	/* the exit of a thread takes it off every list there is: remember who there was */
	fork_threads = g_array_new (FALSE, FALSE, sizeof (MonoGCHandle));
	FOREACH_THREAD_ALL (info) {
		/* mono_thread_info_try_get_internal_thread_gchandle is for the thread itself */
		if (info != self && info->internal_thread_gchandle) {
			MonoGCHandle handle = mono_gchandle_new_internal (mono_gchandle_get_target_internal (info->internal_thread_gchandle), FALSE);
			g_array_append_val (fork_threads, handle);
		}
	} FOREACH_THREAD_END
}

static void
fork_runtime (void)
{
	ERROR_DECL (error);
	MONO_ENTER_GC_UNSAFE;
	HANDLE_FUNCTION_ENTER ();

	mono_monitor_wasm_fork_child ();
	mono_gc_wasm_fork_child ();

	MonoClass *thread_class = mono_defaults.internal_thread_class;
	MonoArrayHandle threads = mono_array_new_handle (thread_class, fork_threads->len, error);
	mono_error_assert_ok (error);
	for (guint i = 0; i < fork_threads->len; i++) {
		MonoGCHandle handle = g_array_index (fork_threads, MonoGCHandle, i);
		MONO_HANDLE_ARRAY_SETREF (threads, i, mono_gchandle_get_target_handle (handle));
		mono_gchandle_free_internal (handle);
	}
	g_array_free (fork_threads, TRUE);
	fork_threads = NULL;

	MonoClass *pool = mono_class_load_from_name (mono_defaults.corlib, "System.Threading", "ThreadPool");
	MonoMethod *reset = mono_class_get_method_from_name_checked (pool, "ResetAfterFork", 1, 0, error);
	mono_error_assert_ok (error);
	g_assertf (reset, "ThreadPool.ResetAfterFork is not there: the class library is another build's");
	gpointer args [] = { MONO_HANDLE_RAW (threads) };
	mono_runtime_invoke_checked (reset, NULL, args, error);
	mono_error_assert_ok (error);

	HANDLE_FUNCTION_RETURN ();
	MONO_EXIT_GC_UNSAFE;
}

static void
fork_child (MonoWasmForkPhase phase)
{
	if (phase == MONO_WASM_FORK_SELF)
		fork_self ();
	else
		fork_runtime ();
}

void
mono_wasm_fork_init (void)
{
	mono_wasm_coop_set_fork_hook (fork_child);
}

#else

MONO_EMPTY_SOURCE_FILE (fork_wasm);

#endif
