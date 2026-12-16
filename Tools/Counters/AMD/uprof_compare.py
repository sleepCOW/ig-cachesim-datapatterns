"""Compares the measured counters of a range with the CacheSim capture of the same range.

Usage:
  python -I uprof_compare.py --cachesim <functions.json> --uprof <scope.json> [--uprof <scope.json> ...]
                             [--parts <parts.json>] [--counters <counters.csv> ...] [--top 25]
                             [--cachesim-instruction-factor 1.0] [--json <out.json>] [--md <out.md>]

--cachesim  CacheSimReport <capture> top --format json --limit 100000 --min-fills 0
--uprof     Output of uprof_scope.py, one file for each uProf run. Runs with the same events are averaged.
--parts     Output of ../cachesim_parts.py. Gives the samples of each function to the parts.
--counters  Counter session files (*.counters.csv) of timer runs and uProf runs: exact time and core cycles.
--cachesim-instruction-factor
            Multiplies the CacheSim instruction counts. Captures of CacheSim 4423c3e and earlier count each
            instruction two times on Windows 11 build 26200: use 0.5 for them (see Docs/Counters.md).

The output has: the time and core cycles of each counters file, the totals of one execution (PMC events and the
ratios: IPC, stall shares, fills by source, events per 1000 instructions), the IBS load statistics, the parts, the
functions with the most CacheSim memory fills and with the most measured miss latency, and the rank correlation
of the CacheSim numbers with the measured numbers.
"""

import json
import math
import os
import re
import statistics
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))
import counters_frames  # noqa: E402
from uprof_scope import normalize  # noqa: E402

# Event names of the presets of run_uprof.ps1 (AMD Family 19h, Zen 3).
EVENTS = {
    "PMCx076.u00": "cycles",
    "PMCx0C0.u00": "instructions",
    "PMCx0AE.uF7": "dispatch_stall_resources",
    "PMCx0AF.u2F": "dispatch_stall_tokens",
    "PMCx0A9.u00": "op_queue_empty",
    "PMCx064.u08": "l2_misses_of_dc_requests",
    "PMCx043.u01": "dc_demand_fills_l2",
    "PMCx043.u02": "dc_demand_fills_ccx_cache",
    "PMCx043.u04": "dc_demand_fills_other_ccx",
    "PMCx043.u08": "dc_demand_fills_dram",
    "PMCx044.u5F": "dc_fills_all",
    "PMCx0AE.u02": "stall_load_queue",
    "PMCx0AE.u04": "stall_store_queue",
    "PMCx0AE.u01": "stall_int_register_file",
    "PMCx0AF.u20": "stall_retire_queue",
    "PMCx0AF.u0F": "stall_int_scheduler",
    "PMCx18E.u18": "ic_misses",
    "PMCx28F.u04": "op_cache_misses",
    "PMCx0C3.u00": "branch_mispredictions",
    "PMCx0C2.u00": "branches",
    "PMCx085.u07": "itlb_page_walks",
}
CYCLE_SHARES = ["dispatch_stall_resources", "dispatch_stall_tokens", "op_queue_empty", "stall_load_queue",
                "stall_store_queue", "stall_int_register_file", "stall_retire_queue", "stall_int_scheduler"]
PER_KILO_INSTRUCTION = ["l2_misses_of_dc_requests", "dc_demand_fills_l2", "dc_demand_fills_ccx_cache", "dc_demand_fills_other_ccx",
                        "dc_demand_fills_dram", "dc_fills_all", "ic_misses", "op_cache_misses", "branch_mispredictions",
                        "branches", "itlb_page_walks"]


def name_of(event):
    return EVENTS.get(event, event)


def mean(values):
    values = [value for value in values if value is not None]
    return statistics.fmean(values) if values else None


def spearman(xs, ys):
    def ranks(values):
        order = sorted(range(len(values)), key=lambda index: values[index])
        result = [0.0] * len(values)
        index = 0
        while index < len(order):
            end = index
            while end + 1 < len(order) and values[order[end + 1]] == values[order[index]]:
                end += 1
            for position in range(index, end + 1):
                result[order[position]] = (index + end) / 2.0
            index = end + 1
        return result

    if len(xs) < 3:
        return None
    rx, ry = ranks(xs), ranks(ys)
    mx, my = statistics.fmean(rx), statistics.fmean(ry)
    cov = sum((a - mx) * (b - my) for a, b in zip(rx, ry))
    vx = math.sqrt(sum((a - mx) ** 2 for a in rx))
    vy = math.sqrt(sum((b - my) ** 2 for b in ry))
    return cov / (vx * vy) if vx and vy else None


def scale_of(scope):
    """Multiplier from raw sample sums to one execution."""
    interval = next((value for value in scope["intervals"].values() if value), None)
    return interval / scope["executions"] if interval else None


def split_to_parts(function_samples, part_map, scope, event):
    """Gives the samples of each function to the parts in the ratio of its CacheSim self instructions."""
    parts = defaultdict(float)
    for name, events in function_samples.items():
        samples = events.get(event, 0)
        if not samples:
            continue
        shares = part_map.get(name)
        total = sum(item["instructions"] for item in shares.values()) if shares else 0
        if not total:
            parts["not in the capture"] += samples
            continue
        for part, item in shares.items():
            parts[part] += samples * item["instructions"] / total
    interval = scope["intervals"].get(event)
    if not interval:
        return {}
    return {part: samples * interval / scope["executions"] for part, samples in parts.items()}


def compare(args):
    cachesim = {f["name"]: f for f in json.load(open(args["cachesim"], encoding="utf-8"))["functions"]}
    factor = args["factor"]
    scopes = [json.load(open(path, encoding="utf-8")) for path in args["uprof"]]
    part_map = json.load(open(args["parts"], encoding="utf-8"))["functions"] if args["parts"] else None
    result = {"schema": "cachesim-counter-compare/1", "cachesim_instruction_factor": factor, "inputs": args}

    # Exact time and core cycles of each counter session.
    sessions = {}
    for path in args["counters"]:
        frames = counters_frames.analyze(path)
        sessions[os.path.basename(os.path.dirname(os.path.abspath(path))) + "/" + os.path.basename(path)] = {
            key: frames[key] for key in ("executions", "tsc_ghz", "frames_with_context_switch", "frames_migrated", "frames_valid_aperf",
                                         "time_us", "thread_time_us", "core_cycles", "core_ghz", "frame_period_ms")}
    result["counter_sessions"] = sessions

    # PMC totals for one execution: the mean over the runs that have the event.
    per_run = []
    for scope in scopes:
        if scope["kind"] != "pmc":
            continue
        values = {name_of(event): item.get("per_execution") for event, item in scope["totals"].get("scope", {}).items()}
        per_run.append(values)
    events = defaultdict(list)
    for values in per_run:
        for event, value in values.items():
            events[event].append(value)
    totals = {event: {"mean": mean(values), "runs": values} for event, values in events.items()}
    result["pmc_per_execution"] = totals

    # Ratios use the values of one run, so that the overhead and the view of each run cancel out.
    instructions = totals.get("instructions", {}).get("mean")
    cycles = totals.get("cycles", {}).get("mean")
    derived = {"instructions": instructions, "user_cycles": cycles,
               "ipc": mean([values["instructions"] / values["cycles"] for values in per_run if values.get("instructions") and values.get("cycles")])}
    for event in CYCLE_SHARES:
        shares = [values[event] / values["cycles"] for values in per_run if values.get(event) is not None and values.get("cycles")]
        if shares:
            derived[event + "_share"] = mean(shares)
    if instructions:
        for event in PER_KILO_INSTRUCTION:
            if event in totals:
                derived[event + "_per_kilo_instruction"] = totals[event]["mean"] / instructions * 1000
    fills = [totals.get(f"dc_demand_fills_{source}", {}).get("mean") for source in ("l2", "ccx_cache", "other_ccx", "dram")]
    if all(value is not None for value in fills):
        derived["dc_demand_fills"] = sum(fills)
        derived["dc_demand_fills_beyond_l2"] = sum(fills[1:])
    result["derived"] = derived

    # IBS.
    ibs_runs = [scope for scope in scopes if scope["kind"] == "ibs"]
    ibs = []
    for scope in ibs_runs:
        scale = scale_of(scope)
        sums = {event: item["samples"] for event, item in scope["totals"].get("scope", {}).items()}

        def ratio(numerator, denominator):
            return sums.get(numerator, 0) / sums[denominator] if sums.get(denominator) else None

        ibs.append({
            "session": scope["session"],
            "samples": sums.get("ops", 0),
            "ops": sums.get("ops", 0) * scale,
            "loads": sums.get("loads", 0) * scale,
            "stores": sums.get("stores", 0) * scale,
            "load_l1_miss_rate": ratio("load_dc_misses", "loads"),
            "load_l2_hits": sums.get("load_l2_hits", 0) * scale,
            "load_l2_misses": sums.get("load_l2_misses", 0) * scale,
            "loads_from_l3_or_other_cache": sums.get("nb_local_cache", 0) * scale,
            "loads_from_dram": sums.get("nb_dram", 0) * scale,
            "mean_l2_hit_latency": ratio("load_l2_hit_latency", "load_l2_hits"),
            "mean_dc_miss_latency": ratio("dc_miss_latency", "dc_misses"),
            "mean_local_cache_latency": ratio("local_cache_hit_latency", "nb_local_cache"),
            "mean_local_dram_latency": ratio("local_dram_latency", "nb_local_dram"),
            "dc_miss_latency_cycles": sums.get("dc_miss_latency", 0) * scale,
            "mean_tag_to_retire_cycles": ratio("tag_to_retire_cycles", "ops"),
        })
    result["ibs"] = ibs
    if ibs and cycles:
        derived["ibs_dc_miss_latency_share_of_cycles"] = mean([item["dc_miss_latency_cycles"] for item in ibs]) / cycles

    # Parts.
    if part_map:
        parts = defaultdict(lambda: defaultdict(list))
        for scope in scopes:
            if scope["kind"] == "pmc":
                run = defaultdict(dict)
                for event in {event for items in scope["functions"].values() for event in items}:
                    for part, value in split_to_parts(scope["functions"], part_map, scope, event).items():
                        parts[part][name_of(event)].append(value)
                        run[part][name_of(event)] = value
                # Ratios inside one run: IPC and the share of the cycles of each stall event.
                for part, values in run.items():
                    if not values.get("cycles"):
                        continue
                    if values.get("instructions"):
                        parts[part]["ipc"].append(values["instructions"] / values["cycles"])
                    for event in CYCLE_SHARES:
                        if event in values:
                            parts[part][event + "_share"].append(values[event] / values["cycles"])
            else:
                scale = scale_of(scope)
                for key in ("ops", "loads", "load_dc_misses", "load_l2_misses", "dc_miss_latency", "nb_dram"):
                    split = defaultdict(float)
                    for name, items in scope["functions"].items():
                        samples = items.get(key, 0)
                        shares = part_map.get(name)
                        total = sum(item["instructions"] for item in shares.values()) if shares else 0
                        if not samples:
                            continue
                        if not total:
                            split["not in the capture"] += samples
                            continue
                        for part, item in shares.items():
                            split[part] += samples * item["instructions"] / total
                    for part, samples in split.items():
                        parts[part]["ibs_" + key].append(samples * scale)
        cachesim_parts = defaultdict(lambda: defaultdict(float))
        for items in part_map.values():
            for part, item in items.items():
                cachesim_parts[part]["instructions"] += item["instructions"] * factor
                cachesim_parts[part]["memory_fills"] += item["memory_fills"]
                cachesim_parts[part]["l1_fills"] += item["l1_fills"]
        result["parts"] = {
            part: {"measured": {key: mean(values) for key, values in items.items()}, "cachesim": dict(cachesim_parts.get(part, {}))}
            for part, items in parts.items()
        }

    # Functions.
    ibs_functions = defaultdict(lambda: defaultdict(float))
    for scope in ibs_runs:
        scale = scale_of(scope) / len(ibs_runs)
        for name, items in scope["functions"].items():
            for key, samples in items.items():
                ibs_functions[name][key] += samples * scale
    ebp_cycles = defaultdict(list)
    for scope in scopes:
        if scope["kind"] != "pmc":
            continue
        event = next((event for event in scope["intervals"] if name_of(event) == "cycles"), None)
        if not event:
            continue
        for name, items in scope["functions"].items():
            ebp_cycles[name].append(items.get(event, 0) * scope["intervals"][event] / scope["executions"])

    def row(name):
        function = cachesim.get(name, {})
        measured = ibs_functions.get(name, {})
        return {
            "name": name,
            "cachesim_instructions": function["instructions"] * factor if function else None,
            "cachesim_memory_fills": function["memory"]["fills"] if function else None,
            "cachesim_memory_utilization": function["memory"]["utilization"] if function else None,
            "cachesim_memory_wasted_bytes": function["memory"]["wasted_bytes"] if function else None,
            "ibs_loads": measured.get("loads", 0),
            "ibs_load_l1_misses": measured.get("load_dc_misses", 0),
            "ibs_load_l2_misses": measured.get("load_l2_misses", 0),
            "ibs_dram_loads": measured.get("nb_dram", 0),
            "ibs_miss_latency_cycles": measured.get("dc_miss_latency", 0),
            "ibs_mean_miss_latency": measured.get("dc_miss_latency", 0) / measured["dc_misses"] if measured.get("dc_misses") else None,
            "ebp_cycles": mean(ebp_cycles.get(name, [])) if name in ebp_cycles else None,
        }

    top = args["top"]
    result["functions_by_cachesim_fills"] = [row(f["name"]) for f in sorted(cachesim.values(), key=lambda f: -f["memory"]["fills"])[:top]]
    result["functions_by_measured_miss_latency"] = [row(name) for name, _ in sorted(ibs_functions.items(), key=lambda item: -item[1].get("dc_miss_latency", 0))[:top]]
    pairs = [(f, ibs_functions[name]) for name, f in cachesim.items() if f["memory"]["fills"] >= 16 and ibs_functions.get(name, {}).get("ops")]
    predictors = {"memory_fills": lambda f: f["memory"]["fills"], "memory_wasted_bytes": lambda f: f["memory"]["wasted_bytes"],
                  "l1_fills": lambda f: f["l1"]["fills"], "l1_wasted_bytes": lambda f: f["l1"]["wasted_bytes"]}
    measured = {"ibs_load_l2_misses": lambda i: i.get("load_l2_misses", 0), "ibs_load_l1_misses": lambda i: i.get("load_dc_misses", 0),
                "ibs_miss_latency_cycles": lambda i: i.get("dc_miss_latency", 0)}
    result["rank_correlation"] = {
        "functions": len(pairs),
        "rule": "CacheSim functions with 16 or more memory fills and IBS samples. Spearman rank correlation.",
        "values": {f"{p}__vs__{m}": spearman([pf(f) for f, _ in pairs], [mf(i) for _, i in pairs]) for p, pf in predictors.items() for m, mf in measured.items()},
    }
    return result


def markdown(result):
    def num(value, digits=0):
        return "-" if value is None else f"{value:,.{digits}f}"

    def pct(value):
        return "-" if value is None else f"{value * 100:.1f} %"

    def code(name):
        text = name if len(name) <= 100 else name[:97] + "..."
        return f"`` {text} ``" if "`" in text else f"`{text}`"

    lines = []
    if result["counter_sessions"]:
        lines += ["### Time and core cycles of each execution (counter sessions)", "",
                  "| Session | Executions | Time median | Core cycles median | Core cycles p5 to p95 | CV | Clock |",
                  "|---|---:|---:|---:|---:|---:|---:|"]
        for name, item in result["counter_sessions"].items():
            cycles = item["core_cycles"] or {}
            lines.append(f"| `{name}` | {item['executions']:,} | {item['time_us']['median']:.0f} µs | {num(cycles.get('median'))} | "
                         f"{num(cycles.get('p05'))} to {num(cycles.get('p95'))} | {pct(cycles.get('cv'))} | {num((item['core_ghz'] or {}).get('median'), 2)} GHz |")
        lines.append("")
    derived = result["derived"]
    lines += ["### Totals of one execution", "", "| Number | Value |", "|---|---:|"]
    for key, value in derived.items():
        if value is None:
            continue
        text = pct(value) if key.endswith("_share") or key.endswith("_share_of_cycles") else num(value, 2 if key == "ipc" or key.endswith("per_kilo_instruction") else 0)
        lines.append(f"| {key.replace('_', ' ')} | {text} |")
    lines.append("")
    if result["ibs"]:
        lines += ["### IBS loads of one execution", "",
                  "| Samples | Ops | Loads | L1D miss rate | L2 hits | L3 or other cache | DRAM | Latency: L2 hit | L1D miss | L3 or other cache | DRAM |",
                  "|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for item in result["ibs"]:
            lines.append(f"| {item['samples']:,} | {num(item['ops'])} | {num(item['loads'])} | {pct(item['load_l1_miss_rate'])} | {num(item['load_l2_hits'])} | "
                         f"{num(item['loads_from_l3_or_other_cache'])} | {num(item['loads_from_dram'])} | {num(item['mean_l2_hit_latency'])} | "
                         f"{num(item['mean_dc_miss_latency'])} | {num(item['mean_local_cache_latency'])} | {num(item['mean_local_dram_latency'])} |")
        lines.append("")
    if result.get("parts"):
        lines += ["### Parts", "",
                  "| Part | CacheSim instructions | CacheSim memory fills | Measured cycles | Measured instructions | IPC | Retire queue full | Fills beyond L2 | IBS miss latency |",
                  "|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for part, item in sorted(result["parts"].items()):
            measured, cachesim = item["measured"], item["cachesim"]
            beyond = sum(measured.get(key) or 0 for key in ("dc_demand_fills_ccx_cache", "dc_demand_fills_other_ccx", "dc_demand_fills_dram")) or None
            lines.append(f"| {part} | {num(cachesim.get('instructions'))} | {num(cachesim.get('memory_fills'))} | {num(measured.get('cycles'))} | "
                         f"{num(measured.get('instructions'))} | {num(measured.get('ipc'), 2)} | {pct(measured.get('stall_retire_queue_share'))} | "
                         f"{num(beyond)} | {num(measured.get('ibs_dc_miss_latency'))} |")
        lines.append("")
    for title, key in (("Functions with the most measured miss latency (IBS)", "functions_by_measured_miss_latency"),
                       ("Functions with the most CacheSim memory fills", "functions_by_cachesim_fills")):
        lines += [f"### {title}", "",
                  "| Function | CacheSim fills | CacheSim util. | IBS loads | L1D misses | L2 misses | DRAM | Mean miss latency | Miss latency cycles |",
                  "|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
        for item in result[key]:
            lines.append(f"| {code(item['name'])} | {num(item['cachesim_memory_fills'])} | {pct(item['cachesim_memory_utilization'])} | {num(item['ibs_loads'])} | "
                         f"{num(item['ibs_load_l1_misses'])} | {num(item['ibs_load_l2_misses'])} | {num(item['ibs_dram_loads'])} | "
                         f"{num(item['ibs_mean_miss_latency'])} | {num(item['ibs_miss_latency_cycles'])} |")
        lines.append("")
    correlation = result["rank_correlation"]
    lines += [f"### Rank correlation ({correlation['functions']} functions)", "",
              "| CacheSim number | IBS L2-miss loads | IBS L1D-miss loads | IBS miss latency cycles |", "|---|---:|---:|---:|"]
    for predictor in ("memory_fills", "memory_wasted_bytes", "l1_fills", "l1_wasted_bytes"):
        values = correlation["values"]
        lines.append(f"| {predictor.replace('_', ' ')} | {num(values.get(predictor + '__vs__ibs_load_l2_misses'), 2)} | "
                     f"{num(values.get(predictor + '__vs__ibs_load_l1_misses'), 2)} | {num(values.get(predictor + '__vs__ibs_miss_latency_cycles'), 2)} |")
    return "\n".join(lines) + "\n"


def main():
    args = {"cachesim": None, "uprof": [], "parts": None, "counters": [], "top": 25, "factor": 1.0, "json": None, "md": None}
    arguments = sys.argv[1:]
    index = 0
    while index < len(arguments):
        key = arguments[index]
        value = arguments[index + 1] if index + 1 < len(arguments) else None
        if key in ("--uprof", "--counters"):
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
    if not args["cachesim"] or not args["uprof"]:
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
