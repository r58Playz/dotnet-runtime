/* names the module Forks.cs's P/Invokes look in; the fork and the messages themselves are the runtime's (mono-wasm-coop.h) */
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include <emscripten/proxying.h>
#include <emscripten/wasmfs.h>

int cooptest_mount_opfs (const char *path)
{
	return wasmfs_create_directory (path, 0777, wasmfs_create_opfs_backend ());
}

/* A thread that is sent something while it runs, and exits. That frees its mailbox (_emscripten_thread_exit), and until it is joined
 * the thread is still there to be told of its mail. A key's destructor, which runs after that, takes the memory of the freed queue
 * for one of the same layout (em_task_queue.h) that has a task in it: `late` says that somebody looked. */
typedef struct { int notification; pthread_mutex_t mutex; pthread_t thread; int processing; void *tasks; int capacity, head, tail; void *prev, *next; } Mailbox;
typedef struct { void (*func) (void *); void (*cancel) (void *); void *arg; } Task;
static volatile int late, running;
static void look_late (void *arg) { late++; }
static void nothing (void *arg) { }
static Task late_task [2] = { { look_late, NULL, NULL } };
static Mailbox *taken [64];

static void take_freed (void *value)
{
	for (int i = 0; i < 64; i++) {
		taken [i] = calloc (1, sizeof (Mailbox));
		taken [i]->tasks = late_task;
		taken [i]->capacity = 2;
		taken [i]->tail = 1;
	}
}

static void *exits_with_mail (void *key)
{
	pthread_setspecific (*(pthread_key_t *) key, key);
	running = 1;
	usleep (30000);
	return NULL;
}

int cooptest_mail_after_exit (void)
{
	pthread_key_t key;
	pthread_t thread;
	pthread_key_create (&key, take_freed);
	late = running = 0;
	if (pthread_create (&thread, NULL, exits_with_mail, &key))
		return -1;
	while (!running)
		usleep (1000);
	if (!emscripten_proxy_async (emscripten_proxy_get_system_queue (), thread, nothing, NULL))
		return -2;
	usleep (200000);
	pthread_join (thread, NULL);
	pthread_key_delete (key);
	for (int i = 0; i < 64; i++)
		free (taken [i]);
	return late;
}

/* the threaded runtime has none of these, and nothing calls them there */
__attribute__((weak)) void mono_wasm_coop_foreground (int share) { }
__attribute__((weak)) int mono_wasm_fork (int (*child) (void *), void *arg, int timeout_ms) { return -1; }
__attribute__((weak)) int mono_wasm_fork_wait (int pid, int *code, int timeout_ms) { return -1; }
__attribute__((weak)) int mono_wasm_ipc_send (int pid, int channel, const void *data, int length) { return -1; }
__attribute__((weak)) int mono_wasm_ipc_receive (int pid, int channel, void **data, int timeout_ms) { return -1; }
