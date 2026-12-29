"""Compares the measured counters of a range with the CacheSim capture of the same range (Intel VTune).

Usage:
  python -I vtune_compare.py --cachesim <functions.json> --vtune <scope.json> [--vtune <scope.json> ...]
                             [--parts <parts.json>] [--counters <counters.csv> ...] [--top 25]
                             [--cachesim-instruction-factor 1.0] [--json <out.json>] [--md <out.md>]

--cachesim  CacheSimReport <capture> top --format json --limit 100000 --min-fills 0
--vtune     Output of vtune_scope.py, one file for each run. Runs with the same events are averaged.
--parts     Output of ../cachesim_parts.py. Gives the counts of each function to the parts.
--counters  Counter session files (*.counters.csv) of timer runs and VTune runs: the exact time.
--cachesim-instruction-factor
            Multiplies the CacheSim instruction counts. Captures of CacheSim 4423c3e and earlier count each
            instruction two times on Windows 11 build 26200: use 0.5 for them (see Docs/Counters.md).

The output has the schema cachesim-counter-compare/1, as ../AMD/uprof_compare.py: the time of each counters file, the
totals of one execution and their ratios, the parts, the functions with the most CacheSim memory fills and with the
highest measured memory cost, and the rank correlation of the CacheSim numbers with the measured numbers.
"""

import json
import os
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import counters_frames  # noqa: E402
from counters_common import mean, spearman  # noqa: E402

# Event names of the presets of run_vtune.ps1 (Golden Cove and Raptor Cove).
EVENTS = {
    "CPU_CLK_UNHALTED.THREAD": "cycles",
    "CPU_CLK_UNHALTED.REF_TSC": "reference_cycles",
    "INST_RETIRED.ANY": "instructions",
    "TOPDOWN.SLOTS_P": "slots",
    "TOPDOWN.BACKEND_BOUND_SLOTS": "backend_bound",
    "TOPDOWN.MEMORY_BOUND_SLOTS": "memory_bound",
    "IDQ_BUBBLES.CORE": "frontend_bound",
    "TOPDOWN.BAD_SPEC_SLOTS": "bad_speculation",
    "MEMORY_ACTIVITY.STALLS_L1D_MISS": "stall_l1d_miss",
    "MEMORY_ACTIVITY.STALLS_L2_MISS": "stall_l2_miss",
    "MEMORY_ACTIVITY.STALLS_L3_MISS": "stall_l3_miss",
    "EXE_ACTIVITY.BOUND_ON_STORES": "stall_store_buffer",
    "MEM_LOAD_RETIRED.FB_HIT": "loads_line_in_flight",
    "MEM_LOAD_RETIRED.L2_HIT": "loads_l2",
    "MEM_LOAD_RETIRED.L3_HIT": "loads_l3",
    "MEM_LOAD_RETIRED.L3_MISS": "loads_dram",
    "L1D.REPLACEMENT": "l1d_fills",
    "L2_RQSTS.MISS": "l2_misses",
    "OFFCORE_REQUESTS.DATA_RD": "data_reads_beyond_l2",
    "OFFCORE_REQUESTS.DEMAND_DATA_RD": "demand_data_reads_beyond_l2",
    "ICACHE_DATA.STALLS": "stall_icache_data",
    "ICACHE_TAG.STALLS": "stall_icache_tag",
    "BR_MISP_RETIRED.ALL_BRANCHES": "branch_mispredictions",
    "BR_INST_RETIRED.ALL_BRANCHES": "branches",
    # Each cycle adds the number of L1D load misses in flight, so the sum is the total latency of the misses.
    "L1D_PEND_MISS.PENDING": "miss_latency_cycles",
    "MEM_LOAD_COMPLETED.L1_MISS_ANY": "l1d_load_misses",
    "L1D_PEND_MISS.FB_FULL": "stall_fill_buffers_full",
    "DTLB_LOAD_MISSES.WALK_ACTIVE": "load_page_walk",
}
SLOT_SHARES = ["backend_bound", "memory_bound", "frontend_bound", "bad_speculation"]
CYCLE_SHARES = ["stall_l1d_miss", "stall_l2_miss", "stall_l3_miss", "stall_store_buffer", "stall_fill_buffers_full", "load_page_walk", "stall_icache_data", "stall_icache_tag"]
PER_KILO_INSTRUCTION = ["loads_line_in_flight", "loads_l2", "loads_l3", "loads_dram", "l1d_fills", "l2_misses", "data_reads_beyond_l2",
                        "demand_data_reads_beyond_l2", "l1d_load_misses", "branch_mispredictions", "branches"]


def rename(values):
    """Counts with the names of EVENTS, and the sums of events of the same run."""
    out = {EVENTS.get(event, event): value for event, value in values.items()}
    if "loads_l3" in out or "loads_dram" in out:
        out["loads_beyond_l2"] = out.get("loads_l3", 0) + out.get("loads_dram", 0)
    if "stall_l1d_miss" in out and "stall_store_buffer" in out:
        # The store event counts only cycles without a stall on a load, so no cycle counts two times.
        out["memory_stall_cycles"] = out["stall_l1d_miss"] + out["stall_store_buffer"]
    return out


def ratios(values):
    """Ratios inside one run, so that the overhead and the view of each run cancel out."""
    out = {}
    if values.get("cycles") and values.get("instructions") is not None:
        out["ipc"] = values["instructions"] / values["cycles"]
    for events, base in ((SLOT_SHARES, "slots"), (CYCLE_SHARES, "cycles")):
        for event in events:
            if event in values and values.get(base):
                out[event + "_share"] = values[event] / values[base]
    if values.get("l1d_load_misses") and "miss_latency_cycles" in values:
        out["mean_miss_latency"] = values["miss_latency_cycles"] / values["l1d_load_misses"]
    return out


def average(runs):
    """Mean of each number over the runs that have it."""
    collected = defaultdict(list)
    for values in runs:
        for key, value in values.items():
            collected[key].append(value)
    return {key: mean(values) for key, values in collected.items()}


def split_to_parts(functions, part_map):
    """Gives the counts of each function to the parts in the ratio of its CacheSim self instructions."""
    parts = defaultdict(lambda: defaultdict(float))
    for name, values in functions.items():
        shares = part_map.get(name) or {}
        total = sum(item["instructions"] for item in shares.values())
        weights = {part: item["instructions"] / total for part, item in shares.items()} if total else {"not in the capture": 1.0}
        for part, weight in weights.items():
            for event, value in values.items():
                parts[part][event] += value * weight
    return parts


def compare(args):
    with open(args["cachesim"], encoding="utf-8") as handle:
        cachesim = {function["name"]: function for function in json.load(handle)["functions"]}
    factor = args["factor"]
    scopes = []
    for path in args["vtune"]:
        with open(path, encoding="utf-8") as handle:
            scopes.append(json.load(handle))
    result = {"schema": "cachesim-counter-compare/1", "vendor": "intel", "cachesim_instruction_factor": factor, "inputs": args,
              "cpu": scopes[0]["cpu_brand"]}

    sessions = {}
    for path in args["counters"]:
        frames = counters_frames.analyze(path)
        sessions[os.path.basename(os.path.dirname(os.path.abspath(path))) + "/" + os.path.basename(path)] = {
            key: frames[key] for key in ("executions", "tsc_ghz", "frames_with_context_switch", "frames_migrated", "time_us",
                                         "thread_time_us", "frame_period_ms")}
    result["counter_sessions"] = sessions

    # Totals of one execution.
    runs = [rename(scope["totals"]["scope"]) for scope in scopes]
    collected = defaultdict(list)
    for values in runs:
        for event, value in values.items():
            collected[event].append(value)
    totals = {event: {"mean": mean(values), "runs": values} for event, values in collected.items()}
    result["pmc_per_execution"] = totals
    derived = average([ratios(values) for values in runs])
    instructions = totals.get("instructions", {}).get("mean")
    if instructions:
        for event in PER_KILO_INSTRUCTION:
            if event in totals:
                derived[event + "_per_kilo_instruction"] = totals[event]["mean"] / instructions * 1000
        cachesim_instructions = sum(function["instructions"] for function in cachesim.values()) * factor
        if cachesim_instructions:
            derived["instructions_vs_cachesim"] = instructions / cachesim_instructions
    result["derived"] = derived

    if args["parts"]:
        with open(args["parts"], encoding="utf-8") as handle:
            part_map = json.load(handle)["functions"]
        part_runs = defaultdict(list)
        for scope in scopes:
            names = scope["events"]
            for part, values in split_to_parts(scope["functions"], part_map).items():
                counts = rename({event: values.get(event, 0.0) for event in names})
                part_runs[part].append({**counts, **ratios(counts)})
        cachesim_parts = defaultdict(lambda: defaultdict(float))
        for items in part_map.values():
            for part, item in items.items():
                cachesim_parts[part]["instructions"] += item["instructions"] * factor
                cachesim_parts[part]["memory_fills"] += item["memory_fills"]
                cachesim_parts[part]["l1_fills"] += item["l1_fills"]
        result["parts"] = {part: {"measured": average(values), "cachesim": dict(cachesim_parts.get(part, {}))} for part, values in part_runs.items()}

    # Functions. A run that measured an event and has no sample of it in a function counts as 0.
    names = {name for scope in scopes for name in scope["functions"]}
    measured = {}
    for name in names:
        function_runs = []
        for scope in scopes:
            counts = rename({event: scope["functions"].get(name, {}).get(event, 0.0) for event in scope["events"]})
            function_runs.append({**counts, **ratios(counts)})
        measured[name] = average(function_runs)

    def row(name):
        function = cachesim.get(name)
        return {
            "name": name,
            "cachesim_instructions": function["instructions"] * factor if function else None,
            "cachesim_memory_fills": function["memory"]["fills"] if function else None,
            "cachesim_memory_utilization": function["memory"]["utilization"] if function else None,
            "cachesim_memory_wasted_bytes": function["memory"]["wasted_bytes"] if function else None,
            "measured": measured.get(name, {}),
        }

    top = args["top"]
    result["functions_by_cachesim_fills"] = [row(name) for name in sorted(cachesim, key=lambda name: -cachesim[name]["memory"]["fills"])[:top]]
    # The first number that the runs have ranks the functions. Stall cycles come before the miss latency: misses that
    # overlap add up in the latency, but they cost the time only once.
    cost = next((key for key in ("memory_stall_cycles", "miss_latency_cycles", "loads_beyond_l2", "cycles", "cpu_time_us") if key in totals), None)
    result["measured_rank_key"] = cost
    result["functions_by_measured_miss_latency"] = [row(name) for name in sorted(measured, key=lambda name: -(measured[name].get(cost) or 0))[:top]]

    pairs = [(function, measured[name]) for name, function in cachesim.items() if function["memory"]["fills"] >= 16 and name in measured]
    predictors = {"memory_fills": lambda f: f["memory"]["fills"], "memory_wasted_bytes": lambda f: f["memory"]["wasted_bytes"],
                  "l1_fills": lambda f: f["l1"]["fills"], "l1_wasted_bytes": lambda f: f["l1"]["wasted_bytes"]}
    result["rank_correlation"] = {
        "functions": len(pairs),
        "rule": "CacheSim functions with 16 or more memory fills and VTune samples. Spearman rank correlation.",
        "values": {f"{predictor}__vs__{key}": spearman([get(function) for function, _ in pairs], [values.get(key) or 0 for _, values in pairs])
                   for predictor, get in predictors.items() for key in CORRELATED if key in totals},
    }
    return result


# Measured numbers of the rank correlation, and their column titles.
CORRELATED = {"loads_beyond_l2": "Loads beyond L2", "memory_stall_cycles": "Memory stall cycles", "miss_latency_cycles": "Miss latency cycles"}


def markdown(result):
    def num(value, digits=0):
        return "-" if value is None else f"{value:,.{digits}f}"

    def pct(value):
        return "-" if value is None else f"{value * 100:.1f} %"

    def code(name):
        text = name if len(name) <= 100 else name[:97] + "..."
        return f"`` {text} ``" if "`" in text else f"`{text}`"

    lines = [f"CPU: {result['cpu']}", ""]
    if result["counter_sessions"]:
        lines += ["### Time of each execution (counter sessions)", "", "| Session | Executions | Time median | Time p5 to p95 | CV | Context switches |",
                  "|---|---:|---:|---:|---:|---:|"]
        for name, item in result["counter_sessions"].items():
            time = item["time_us"]
            lines.append(f"| `{name}` | {item['executions']:,} | {time['median']:.0f} µs | {time['p05']:.0f} to {time['p95']:.0f} µs | {pct(time['cv'])} | "
                         f"{item['frames_with_context_switch']} |")
        lines.append("")
    lines += ["### Totals of one execution", "", "| Number | Mean | Runs |", "|---|---:|---|"]
    for event, item in result["pmc_per_execution"].items():
        lines.append(f"| {event.replace('_', ' ')} | {num(item['mean'])} | {', '.join(num(value) for value in item['runs'])} |")
    lines += ["", "### Ratios", "", "| Number | Value |", "|---|---:|"]
    for key, value in result["derived"].items():
        lines.append(f"| {key.replace('_', ' ')} | {pct(value) if key.endswith('_share') or key.endswith('_cachesim') else num(value, 2)} |")
    lines.append("")
    if result.get("parts"):
        lines += ["### Parts", "",
                  "| Part | CacheSim instructions | CacheSim memory fills | Measured cycles | Measured instructions | IPC | Memory bound | L1D-miss stalls | Loads beyond L2 | Miss latency cycles |",
                  "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for part, item in sorted(result["parts"].items()):
            measured, cachesim = item["measured"], item["cachesim"]
            lines.append(f"| {part} | {num(cachesim.get('instructions'))} | {num(cachesim.get('memory_fills'))} | {num(measured.get('cycles'))} | "
                         f"{num(measured.get('instructions'))} | {num(measured.get('ipc'), 2)} | {pct(measured.get('memory_bound_share'))} | "
                         f"{pct(measured.get('stall_l1d_miss_share'))} | {num(measured.get('loads_beyond_l2'))} | {num(measured.get('miss_latency_cycles'))} |")
        lines.append("")
    for title, key in ((f"Functions with the highest measured cost ({result['measured_rank_key']})", "functions_by_measured_miss_latency"),
                       ("Functions with the most CacheSim memory fills", "functions_by_cachesim_fills")):
        lines += [f"### {title}", "",
                  "| Function | CacheSim fills | CacheSim util. | CacheSim wasted bytes | Cycles | IPC | Memory stall cycles | L1D-miss stalls | Store stalls | Loads beyond L2 | Mean miss latency | Miss latency cycles |",
                  "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for item in result[key]:
            measured = item["measured"]
            lines.append(f"| {code(item['name'])} | {num(item['cachesim_memory_fills'])} | {pct(item['cachesim_memory_utilization'])} | "
                         f"{num(item['cachesim_memory_wasted_bytes'])} | {num(measured.get('cycles'))} | {num(measured.get('ipc'), 2)} | "
                         f"{num(measured.get('memory_stall_cycles'))} | {pct(measured.get('stall_l1d_miss_share'))} | {pct(measured.get('stall_store_buffer_share'))} | {num(measured.get('loads_beyond_l2'))} | "
                         f"{num(measured.get('mean_miss_latency'), 1)} | {num(measured.get('miss_latency_cycles'))} |")
        lines.append("")
    correlation = result["rank_correlation"]
    columns = [key for key in CORRELATED if f"memory_fills__vs__{key}" in correlation["values"]]
    if columns:
        lines += [f"### Rank correlation ({correlation['functions']} functions)", "", "| CacheSim number | " + " | ".join(CORRELATED[key] for key in columns) + " |",
                  "|---|" + "---:|" * len(columns)]
        for predictor in ("memory_fills", "memory_wasted_bytes", "l1_fills", "l1_wasted_bytes"):
            cells = [num(correlation["values"][f"{predictor}__vs__{key}"], 2) for key in columns]
            lines.append(f"| {predictor.replace('_', ' ')} | " + " | ".join(cells) + " |")
    return "\n".join(lines) + "\n"


def main():
    args = {"cachesim": None, "vtune": [], "parts": None, "counters": [], "top": 25, "factor": 1.0, "json": None, "md": None}
    arguments = sys.argv[1:]
    index = 0
    while index < len(arguments):
        key = arguments[index]
        value = arguments[index + 1] if index + 1 < len(arguments) else None
        if key in ("--vtune", "--counters"):
            args[key[2:]].append(value)
        elif key in ("--cachesim", "--parts", "--json", "--md"):
            args[key[2:]] = value
        elif key == "--top":
            args["top"] = int(value)
        elif key == "--cachesim-instruction-factor":
            args["factor"] = float(value)
        else:
            raise SystemExit(f"unknown argument {key}\n\n{__doc__}")
        index += 2
    if not args["cachesim"] or not args["vtune"]:
        raise SystemExit(__doc__)
    result = compare(args)
    text = markdown(result)
    if args["json"]:
        with open(args["json"], "w", encoding="utf-8", newline="\n") as handle:
            json.dump(result, handle, indent=1)
    if args["md"]:
        with open(args["md"], "w", encoding="utf-8", newline="\n") as handle:
            handle.write(text)
    sys.stdout.reconfigure(encoding="utf-8")
    print(text)


if __name__ == "__main__":
    main()
