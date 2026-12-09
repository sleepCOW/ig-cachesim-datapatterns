"""Per-frame statistics of a CacheSim counter session (<Name>_<date>_<time>.counters.csv).

Usage: python -I counters_frames.py <counters.csv> [--json <out.json>] [--skip <N>]

For each execution of the scope the file has begin and end values of: QPC, TSC, the thread cycle time
(QueryThreadCycleTime, in TSC ticks, without the time when the thread does not run), APERF and MPERF (RDPRU),
the logical processor and the context switch count of the thread.

APERF counts the core clock cycles of one logical processor. An APERF difference is valid only when the
execution starts and ends on the same processor without a context switch. The script marks the other
executions and leaves them out of the APERF statistics.
"""

import csv
import json
import math
import statistics
import sys


def read_counters(path):
    header = {}
    rows = []
    with open(path, encoding="utf-8") as handle:
        lines = [line for line in handle]
    data_lines = []
    for line in lines:
        if line.startswith("# "):
            key, _, value = line[2:].strip().partition("=")
            header[key] = value
        elif line.strip():
            data_lines.append(line)
    for row in csv.DictReader(data_lines):
        rows.append({key: int(value) for key, value in row.items()})
    return header, rows


def stats(values):
    if not values:
        return None
    ordered = sorted(values)

    def pct(p):
        index = (len(ordered) - 1) * p
        low = math.floor(index)
        high = math.ceil(index)
        return ordered[low] + (ordered[high] - ordered[low]) * (index - low)

    mean = statistics.fmean(ordered)
    std = statistics.pstdev(ordered) if len(ordered) > 1 else 0.0
    return {
        "count": len(ordered),
        "mean": mean,
        "std": std,
        "cv": std / mean if mean else 0.0,
        "min": ordered[0],
        "p05": pct(0.05),
        "p25": pct(0.25),
        "median": pct(0.5),
        "p75": pct(0.75),
        "p95": pct(0.95),
        "max": ordered[-1],
    }


def analyze(path, skip=0):
    header, rows = read_counters(path)
    qpc_frequency = float(header["qpc_frequency"])
    rows = rows[skip:]
    if not rows:
        raise SystemExit("no executions")
    # TSC frequency from the whole session: TSC and QPC run all the time.
    tsc_span = rows[-1]["tsc_end"] - rows[0]["tsc_begin"]
    qpc_span = rows[-1]["qpc_end"] - rows[0]["qpc_begin"]
    tsc_hz = tsc_span / (qpc_span / qpc_frequency)

    frames = []
    for row in rows:
        same_cpu = row["cpu_begin"] == row["cpu_end"]
        switches = row["switches_end"] - row["switches_begin"]
        aperf = row["aperf_end"] - row["aperf_begin"]
        mperf = row["mperf_end"] - row["mperf_begin"]
        valid = same_cpu and switches == 0 and aperf > 0 and mperf > 0
        frames.append({
            "execution": row["execution"],
            "frame": row["frame"],
            "time_us": (row["qpc_end"] - row["qpc_begin"]) / qpc_frequency * 1e6,
            "tsc": row["tsc_end"] - row["tsc_begin"],
            "thread_cycles": row["thread_cycles_end"] - row["thread_cycles_begin"],
            "aperf": aperf if valid else None,
            "mperf": mperf if valid else None,
            "ghz": aperf / mperf * tsc_hz / 1e9 if valid else None,
            "cpu": row["cpu_begin"],
            "migrated": not same_cpu,
            "switches": switches,
            "period_us": None,
        })
    for previous, current in zip(rows, rows[1:]):
        frames[current["execution"] - rows[0]["execution"]]["period_us"] = (current["qpc_begin"] - previous["qpc_begin"]) / qpc_frequency * 1e6

    valid = [frame for frame in frames if frame["aperf"] is not None]
    result = {
        "file": path,
        "header": header,
        "skipped_executions": skip,
        "executions": len(frames),
        "tsc_ghz": tsc_hz / 1e9,
        "frames_with_context_switch": sum(1 for frame in frames if frame["switches"] > 0),
        "frames_migrated": sum(1 for frame in frames if frame["migrated"]),
        "frames_valid_aperf": len(valid),
        "cpus_used": sorted({frame["cpu"] for frame in frames}),
        "time_us": stats([frame["time_us"] for frame in frames]),
        "thread_time_us": stats([frame["thread_cycles"] / tsc_hz * 1e6 for frame in frames]),
        "core_cycles": stats([frame["aperf"] for frame in valid]),
        "core_ghz": stats([frame["ghz"] for frame in valid]),
        "frame_period_ms": stats([frame["period_us"] / 1000 for frame in frames if frame["period_us"]]),
        "frames": frames,
    }
    return result


def main():
    args = sys.argv[1:]
    out_json = None
    skip = 0
    if "--json" in args:
        index = args.index("--json")
        out_json = args[index + 1]
        del args[index:index + 2]
    if "--skip" in args:
        index = args.index("--skip")
        skip = int(args[index + 1])
        del args[index:index + 2]
    result = analyze(args[0], skip)
    for key in ("executions", "tsc_ghz", "frames_with_context_switch", "frames_migrated", "frames_valid_aperf", "cpus_used"):
        print(f"{key}: {result[key]}")
    for key in ("time_us", "thread_time_us", "core_cycles", "core_ghz", "frame_period_ms"):
        s = result[key]
        if s:
            print(f"{key}: mean {s['mean']:.4g} std {s['std']:.3g} (cv {s['cv'] * 100:.1f} %) median {s['median']:.4g} p05 {s['p05']:.4g} p95 {s['p95']:.4g} min {s['min']:.4g} max {s['max']:.4g}")
    if out_json:
        with open(out_json, "w", encoding="utf-8", newline="\n") as handle:
            json.dump(result, handle, indent=1)


if __name__ == "__main__":
    main()
