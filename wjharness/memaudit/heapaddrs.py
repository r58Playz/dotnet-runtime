#!/usr/bin/env python3
"""memaudit/heapaddrs.py [<dotnet.native.debug.wasm>] -- the addresses memaudit/heapmap.js reads, as JSON, from the DWARF
of the SERVED build (default: $IKVMCRAFT/loader/obj/dotnet.native.debug.wasm, which every deploy rewrites).

These builds locate a global as DW_OP_WASM_location (global 4) + DW_OP_addr; global 4 initialises to 0 in the served
module (checked 2026-12-15), so the DW_OP_addr operand is the linear-memory address."""
import json, os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "lib")); import paths  # noqa: E402
WANT = {'sgen_nursery_start': 'sgen-nursery-allocator.c', 'sgen_nursery_end': 'sgen-nursery-allocator.c',
        'ms_block_size': 'sgen-marksweep.c', 'ms_arenas': 'sgen-marksweep.c', 'ms_arenas_n': 'sgen-marksweep.c',
        'sgen_los_object_array_list': 'sgen-los.c'}
dbg = sys.argv[1] if len(sys.argv) > 1 else os.path.join(paths.need("IKVMCRAFT"), "loader", "obj", "dotnet.native.debug.wasm")
dd = os.path.join(paths.need("EMSDK", "llvm-dwarfdump"), "bin", "llvm-dwarfdump")
out = subprocess.run([dd] + [f'--name={n}' for n in WANT] + [dbg], capture_output=True, text=True, check=True).stdout
A, cur = {}, {}
for line in out.splitlines() + ['DW_TAG_end']:
    if 'DW_TAG_' in line:
        if cur.get('name') in WANT and WANT[cur['name']] in cur.get('file', '') and 'addr' in cur:
            if A.get(cur['name'], cur['addr']) != cur['addr']:
                sys.exit(f"{cur['name']}: two addresses")
            A[cur['name']] = cur['addr']
        cur = {}
    m = re.search(r'DW_AT_name\s+\("([^"]+)"\)', line); cur['name'] = m.group(1) if m else cur.get('name')
    m = re.search(r'DW_AT_decl_file\s+\("([^"]+)"\)', line); cur['file'] = m.group(1) if m else cur.get('file', '')
    m = re.search(r'DW_OP_addr (0x[0-9a-f]+)', line)
    if m: cur['addr'] = int(m.group(1), 16)
miss = [k for k in WANT if k not in A]
if miss:
    sys.exit(f"not in {dbg}: {miss}")
print(json.dumps(A))
