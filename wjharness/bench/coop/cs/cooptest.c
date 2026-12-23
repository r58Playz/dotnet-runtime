/* names the module Forks.cs's P/Invokes look in; the fork and the messages themselves are the runtime's (mono-wasm-coop.h) */
#include <emscripten/wasmfs.h>

int cooptest_mount_opfs (const char *path)
{
	return wasmfs_create_directory (path, 0777, wasmfs_create_opfs_backend ());
}

/* the threaded runtime has none of these, and nothing calls them there */
__attribute__((weak)) int mono_wasm_fork (int (*child) (void *), void *arg, int timeout_ms) { return -1; }
__attribute__((weak)) int mono_wasm_fork_wait (int pid, int *code, int timeout_ms) { return -1; }
__attribute__((weak)) int mono_wasm_ipc_send (int pid, int channel, const void *data, int length) { return -1; }
__attribute__((weak)) int mono_wasm_ipc_receive (int pid, int channel, void **data, int timeout_ms) { return -1; }
