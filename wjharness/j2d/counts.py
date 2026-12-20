#!/usr/bin/env python3
"""j2d/counts.py -- per-step hardware counts of the BENCH thread inside a run's window (j2d/run.mjs output).

  counts.py <rundir> [<rundir> ...] [--json]

For each run: the busiest thread by cycles samples inside window.json's window (the bench's batches 2..12 = 2200
steps), then every event's samples x its fixed period for that thread inside the window, per step. Also the THROTTLE
record count (kernel.perf_event_max_sample_rate is 3000/s here; a throttled event undercounts) and the thread's
share of all cycles samples in the window (a check that the bench is one thread).
Prints one line per run; --json writes <rundir>/counts.json."""
import collections, json, mmap, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "lib")); import paths  # noqa: E402,F401 -- every harness code dir on sys.path
import perfread

NAMES = {   # perf evlist names -> short keys
    'instructions': 'instructions', 'cycles': 'cycles',
    'mem_load_retired.l1_miss': 'l1_miss', 'mem_load_retired.l2_miss': 'l2_miss', 'mem_load_retired.l3_miss': 'l3_miss',
    'br_inst_retired.near_call': 'near_call', 'mem_inst_retired.all_loads': 'loads', 'mem_inst_retired.all_stores': 'stores',
    'dtlb_load_misses.walk_active': 'dtlb_walk_cycles', 'dtlb_load_misses.walk_completed': 'dtlb_walks',
    'br_inst_retired.indirect': 'indirect_br', 'icache_data.stalls': 'icache_stall_cycles',
    'itlb_misses.walk_completed': 'itlb_walks', 'br_misp_retired.all_branches': 'br_misp',
    'memory_activity.stalls_l1d_miss': 'l1d_miss_stall_cycles',
    # sets MA..MD and LL (P-core memory: stalls by serving level, misses in flight, load sources, L2 and prefetch,
    # stores and blocks; PEBS load latency)
    'memory_activity.stalls_l2_miss': 'l2_miss_stall_cycles', 'memory_activity.stalls_l3_miss': 'l3_miss_stall_cycles',
    'l1d_pend_miss.pending': 'l1d_pending', 'l1d_pend_miss.pending_cycles': 'l1d_pending_cycles',
    'l1d_pend_miss.fb_full': 'fb_full_cycles', 'mem_load_retired.fb_hit': 'fb_hit', 'mem_load_retired.l2_hit': 'l2_hit',
    'mem_load_retired.l3_hit': 'l3_hit', 'mem_load_l3_hit_retired.xsnp_fwd': 'xsnp_fwd', 'mem_load_l3_hit_retired.xsnp_no_fwd': 'xsnp_no_fwd',
    'mem_load_l3_miss_retired.local_dram': 'local_dram',
    'l2_rqsts.demand_data_rd_miss': 'l2_dd_miss', 'l2_rqsts.all_demand_data_rd': 'l2_dd_all',
    'l2_rqsts.code_rd_miss': 'l2_code_miss', 'l2_rqsts.all_code_rd': 'l2_code_all', 'offcore_requests.demand_data_rd': 'offcore_data_rd',
    'l2_lines_out.useless_hwpf': 'useless_hwpf', 'l2_lines_in.all': 'l2_lines_in', 'ld_blocks.store_forward': 'st_fwd_block',
    'resource_stalls.sb': 'sb_full_cycles', 'exe_activity.bound_on_stores': 'store_bound_cycles',
    'l2_rqsts.rfo_miss': 'rfo_l2_miss', 'mem-loads-aux': 'ldlat_aux', 'mem-loads': 'ldlat_loads',
    # set E (Gracemont, j2d/run --events E): the same keys where the question is the same
    'mem_load_uops_retired.l1_miss': 'l1_miss', 'mem_load_uops_retired.l2_miss': 'l2_miss',
    'mem_uops_retired.all_loads': 'loads', 'mem_uops_retired.all_stores': 'stores',
    'mem_bound_stalls.load': 'load_stall_cycles',
    # set ET (Gracemont top-down, in slots)
    'topdown_fe_bound.all': 'fe_slots', 'topdown_bad_speculation.all': 'badspec_slots',
    'topdown_be_bound.all': 'be_slots', 'topdown_retiring.all': 'retiring_slots', 'icache.misses': 'icache_misses',
    # sets EB / EF (Gracemont): mispredicts by kind, machine clears; front-end bound by cause (slots)
    'topdown_bad_speculation.mispredict': 'badspec_misp_slots', 'topdown_bad_speculation.machine_clears': 'badspec_clear_slots',
    'br_misp_retired.cond': 'misp_cond', 'br_misp_retired.indirect': 'misp_indirect',
    'machine_clears.memory_ordering': 'clears_mem_order',
    'topdown_fe_bound.icache': 'fe_icache_slots', 'topdown_fe_bound.itlb': 'fe_itlb_slots',
    'topdown_fe_bound.branch_resteer': 'fe_resteer_slots', 'topdown_fe_bound.branch_detect': 'fe_detect_slots',
    'topdown_fe_bound.frontend_bandwidth': 'fe_bandwidth_slots',
    # ED (Gracemont): cycles retirement waits on the oldest load, by why; walk cycles; load stalls served by DRAM
    'ld_head.any_at_ret': 'ldhead_any_cyc', 'ld_head.l1_miss_at_ret': 'ldhead_l1miss_cyc',
    'ld_head.dtlb_miss_at_ret': 'ldhead_dtlb_cyc', 'ld_head.pgwalk_at_ret': 'ldhead_pgwalk_cyc',
    'mem_bound_stalls.load_dram_hit': 'load_stall_dram_cycles',
    # ES (Gracemont): cycles the scheduler blocked uops on a full store buffer / for any reason
    'mem_scheduler_block.st_buf': 'stbuf_block_cyc', 'mem_scheduler_block.all': 'sched_block_cyc',
    # EW (Gracemont): loads that missed the STLB (PEBS, a page walk each)
    'mem_uops_retired.stlb_miss_loads': 'stlb_miss_loads',
}


def key_of(name):
    """The longest NAMES key inside the perf event name (mem_bound_stalls.load is inside .load_dram_hit)."""
    k = max((k for k in NAMES if k in name), key=len, default=None)
    return NAMES[k] if k else name


def throttles(path, at, tid, t0, t1):
    """THROTTLE records (type 5) of the bench thread inside the window, per attr index. A throttled event stops
    sampling until the next tick, so its samples x period UNDERCOUNTS: any non-zero entry voids that event's count.
    Record body: time, id, stream_id, then sample_id_all (pid/tid first, as these captures sample TID)."""
    id2a = {}
    for i, x in enumerate(at):
        for j in x['ids']:
            id2a[j] = i
    f = open(path, 'rb'); mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    off, size = struct.unpack_from('<QQ', mm, 40)
    o, end = off, off + size
    out = collections.Counter()
    a0, a1 = int(t0 * 1e9), int(t1 * 1e9)
    while o < end:
        typ, _m, sz = struct.unpack_from('<IHH', mm, o)
        if sz == 0:
            break
        if typ == 5:
            t, ident, _sid = struct.unpack_from('<QQQ', mm, o + 8)
            _pid, rtid = struct.unpack_from('<II', mm, o + 32)
            if rtid == tid and a0 <= t <= a1:
                out[id2a.get(ident, -1)] += 1
        o += sz
    return out


def run_counts(rundir):
    w = json.load(open(os.path.join(rundir, 'window.json')))
    if not w.get('ok') or not w.get('window'):
        return dict(rundir=rundir, ok=False)
    t0, t1 = w['window']
    data = os.path.join(rundir, 'perf.data')
    at = perfread.attrs(data)
    keys = [key_of(x['name']) for x in at]
    cyc_ai = keys.index('cycles')
    by_tid = collections.Counter()
    per = collections.defaultdict(collections.Counter)    # tid -> attr -> samples
    for ai, ip, t, tid, chain, lbr in perfread.samples(data, t0=t0, t1=t1, want_chain=False, want_lbr=False):
        per[tid][ai] += 1
        if ai == cyc_ai:
            by_tid[tid] += 1
    tid, n = by_tid.most_common(1)[0]
    steps = w['steps']
    out = dict(rundir=rundir, arm=w['arm'], set=w['set'], ok=True, tid=tid, steps=steps, span_s=t1 - t0,
               thread_share=n / sum(by_tid.values()), ms_per_step=w['window_ms_per_step'],
               mean_ms_per_step=w['mean_ms_per_step'], checksum=w['checksum'], throttles={},
               per_step={}, samples={})
    thr = throttles(data, at, tid, t0, t1)
    for ai, x in enumerate(at):
        out['per_step'][keys[ai]] = per[tid][ai] * x['period'] / steps
        if thr.get(ai):
            out['throttles'][keys[ai]] = thr[ai]
        out['samples'][keys[ai]] = per[tid][ai]
    # the bench's own clock against the counted cycles: cycles / (window seconds) = effective GHz of that thread
    out['ghz'] = out['per_step']['cycles'] * steps / (t1 - t0) / 1e9
    return out


def main():
    a = sys.argv[1:]
    js = '--json' in a
    for d in [x for x in a if not x.startswith('--')]:
        c = run_counts(d)
        if not c['ok']:
            print(f'{d}: not ok'); continue
        ps = c['per_step']
        ipc = ps['instructions'] / ps['cycles']
        extra = ' '.join(f'{k}={v/1e3:.1f}k' for k, v in ps.items() if k not in ('instructions', 'cycles', 'dummy:u'))
        print(f"{os.path.basename(d):12s} {c['ms_per_step']:.4f} ms/step  instr {ps['instructions']/1e6:.3f} M  "
              f"cyc {ps['cycles']/1e6:.3f} M  IPC {ipc:.2f}  {c['ghz']:.2f} GHz  thr {c['thread_share']:.0%}  "
              f"throttled {c['throttles'] or 0}  {extra}")
        if js:
            json.dump(c, open(os.path.join(d, 'counts.json'), 'w'), indent=1)


if __name__ == '__main__':
    main()
