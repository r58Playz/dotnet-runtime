#!/usr/bin/env python3
"""j2d/permethod.py <rundir> [top] -- per-method cycles of a JVM or CLR arm (HotSpot, IKVM on CoreCLR) from a
`j2d/run --events EM` capture whose perf map was moved into <rundir>: the cycles samples of the busiest thread inside
window.json's window, by symbol, as M cycles a unit (the EM set's cycles period x samples / steps). linux, perf on PATH.

The map: HotSpot JAVA_TOOL_OPTIONS="-XX:+UnlockDiagnosticVMOptions -XX:+DumpPerfMapAtExit"; CoreCLR DOTNET_PerfMapEnabled=1
AND DOTNET_EnableWriteXorExecute=0 (CoreCLR 10 double-maps JIT code through a memfd, and perf then charges every sample to
that mapping without reading the map: 99% [unknown]). Either writes /tmp/perf-<pid>.map; move it into <rundir> after the
run (bench/README.md, mcgen). `perf script` reads maps only from /tmp, so they are copied back for the read.
Browser arms (ours, TeaVM) need the jitdump readers instead (fe/emiss.py, read/perfraw.py)."""
import collections, glob, json, os, re, shutil, subprocess, sys
d = sys.argv[1]; top = int(sys.argv[2]) if len(sys.argv) > 2 else 40
w = json.load(open(os.path.join(d, "window.json"))); t0, t1 = w["window"]; steps = w["steps"]
maps = glob.glob(os.path.join(d, "perf-*.map"))
for m in maps: shutil.copy(m, "/tmp/" + os.path.basename(m))
out = subprocess.run(["perf", "script", "-i", os.path.join(d, "perf.data"), "-F", "tid,time,event,ip,sym", "--ns"],
                     capture_output=True, text=True).stdout
for m in maps: os.remove("/tmp/" + os.path.basename(m))
rx = re.compile(r"^\s*(\d+)\s+([\d.]+):\s+(\S+):\s+[0-9a-f]+\s+(.*)$")
per = collections.defaultdict(collections.Counter)
for l in out.splitlines():
    m = rx.match(l)
    if not m or "cycles" not in m.group(3): continue
    t = float(m.group(2))
    if t < t0 or t > t1: continue
    per[int(m.group(1))][m.group(4).strip() or "[unknown]"] += 1
tid = max(per, key=lambda k: sum(per[k].values())); c = per[tid]; n = sum(c.values())
P = 8000009   # j2d/run.mjs EVENTS.EM: cycles,period=8000009
print(f"{d}: tid {tid}, {n} cycles samples in the window = {n * P / steps / 1e6:.1f} M cycles a unit")
for s, v in c.most_common(top):
    print(f"  {v * P / steps / 1e6:7.2f}  {100 * v / n:5.1f}%  {s[:150]}")
