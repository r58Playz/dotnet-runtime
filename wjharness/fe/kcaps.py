#!/usr/bin/env python3
"""kcaps.py <run dir> [prefix...] -- knob arms compared in CYCLES, from `j2d/run --xctrace` captures (bottlenecks mode, no
--keep-trace needed): each <run dir>/<prefix><n>-<arm>/window.json carries xct.per, the bench thread's instructions and
cycles a step/tick over the timing window. Per arm: n, mean M instructions, mean M cycles (range), IPC, each run's GHz
(cycles / window wall), the change against arm `d` and the ratio to arm `tv` (TeaVM), and the number of distinct checksums.

Why cycles: under `taskpolicy -c background` (the E-core proxy, M89) the cluster's clock flips between ~1.1 and ~2.3 GHz,
inside a run too, so wall-time knob A/Bs there are void; cycles hold across the flip. Name arms `d` (the default) and `tv`
(TeaVM, the same-batch witness) for the relative columns. Default prefixes: every <prefix><n>-<arm> directory found."""
import glob, json, os, re, sys, statistics as st


def arms_of(root, pre):
    arms = {}
    for f in sorted(glob.glob(os.path.join(root, f"{pre}*-*", "window.json"))):
        m = re.fullmatch(rf"{re.escape(pre)}(\d+)-(\w+)", os.path.basename(os.path.dirname(f)))
        if not m:
            continue
        j = json.load(open(f))
        p = (j.get("xct") or {}).get("per")
        if not p or not j.get("ok"):
            print(f"  {f}: no xct.per / not ok", (j.get("xct") or {}).get("error", "")[:120])
            continue
        # j2d/run's coverage gate (XCT_MIN_COVERAGE), applied to captures written before it: per is clean sums / coverage
        cov = p.get("coverage")
        if cov is None:
            cov = next((t.get("coverage") for t in (j["xct"].get("threads") or []) if t.get("thread") == p.get("thread")), None)
        if cov is None or cov < 0.5:
            print(f"  {f}: capture incomplete, bench thread coverage {cov if cov is None else f'{100 * cov:.2f}%'} (< 50%): skipped")
            continue
        arms.setdefault(m.group(2), []).append(
            (int(m.group(1)), p["instructions"] / 1e6, p["cycles"] / 1e6, j["window_ms_per_step"], j.get("checksum")))
    return arms


def report(pre, arms):
    mc = {a: st.mean(x[2] for x in r) for a, r in arms.items()}
    mi = {a: st.mean(x[1] for x in r) for a, r in arms.items()}
    print(f"== {pre}")
    for a in sorted(arms, key=lambda a: (a not in ("tv", "d"), a)):
        r = sorted(arms[a])
        cy = [x[2] for x in r]
        rel = f" cyc {mc[a] / mc['d'] - 1:+.1%} ins {mi[a] / mi['d'] - 1:+.1%} vs d" if "d" in mc and a != "d" else ""
        tv = f" | {mc[a] / mc['tv']:.3f}x tv cyc" if "tv" in mc and a != "tv" else ""
        ghz = " ".join(f"{x[2] / x[3]:.2f}" for x in r)  # M cycles / ms = GHz
        print(f"  {a:3s} n={len(r)} ins {mi[a]:.3f} cyc {mc[a]:.3f} ({min(cy):.3f}-{max(cy):.3f}) IPC {mi[a] / mc[a]:.2f}"
              f" GHz {ghz}{rel}{tv}  cks {len(set(x[4] for x in r))}")


def main():
    if len(sys.argv) < 2 or sys.argv[1] in ("-h", "--help"):
        print(__doc__)
        sys.exit(0 if len(sys.argv) > 1 else 2)
    root, pres = sys.argv[1], sys.argv[2:]
    if not os.path.isdir(root):
        sys.exit(f"kcaps: {root}: not a directory")
    if not pres:
        found = set()
        for d in glob.glob(os.path.join(root, "*-*")):
            m = re.fullmatch(r"([A-Za-z]+)\d+-\w+", os.path.basename(d))
            if m and os.path.exists(os.path.join(d, "window.json")):
                found.add(m.group(1))
        pres = sorted(found)
    for pre in pres:
        arms = arms_of(root, pre)
        if arms:
            report(pre, arms)


if __name__ == "__main__":
    main()
