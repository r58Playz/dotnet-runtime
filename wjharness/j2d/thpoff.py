#!/usr/bin/env python3
"""thpoff.py <cmd> ... -- run <cmd> with prctl(PR_SET_THP_DISABLE, 1): no transparent huge pages for it and every
process it forks or execs (the flag is inherited and survives execve), i.e. what Chromium's wasm memory gets on a
THP=madvise system (shipped V8 builds with v8_enable_hugepage = false, v8/BUILD.gn, so nothing madvises it)."""
import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
if libc.prctl(41, 1, 0, 0, 0) != 0:          # PR_SET_THP_DISABLE
    sys.exit(f"prctl failed: errno {ctypes.get_errno()}")
assert libc.prctl(42, 0, 0, 0, 0) == 1       # PR_GET_THP_DISABLE
os.execvp(sys.argv[1], sys.argv[1:])
