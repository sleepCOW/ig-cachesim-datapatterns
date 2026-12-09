"""Samples of an AMD uProf session for the range of a CacheSim counter session.

Usage: python -I uprof_scope.py <session folder> <counters.csv> --json <out.json> [--part <name>=<regex> ...]

<session folder>  The folder AMDuProf-<program>-<type>_<date> that "AMDuProfCLI collect" makes. Translate it first
                  with "AMDuProfCLI report -i <session folder>" (run_uprof.ps1 does it): that writes cpu.db and
                  report.csv into the folder.
<counters.csv>    The file of the counter session of the same run (<Name>_<date>_<time>.counters.csv). Its header
                  gives the thread of the range (thread_id) and the number of executions.

The program resumed the collection at each start of the range and paused it at each end, so all samples come
from the range. The script keeps the samples of the thread of the range and divides them:

* by group: "scope" (the code of the range), "measurement" (the counter session, CacheSimUProf.dll and the uProf
  SDK at the range ends) and "kernel" (kernel modules; EBP presets count user mode only).
* by event: estimated count = samples x sampling interval (PMC events). IBS values are sums over the sampled ops:
  counts of ops and loads, and latency cycles. Each IBS sample stands for <interval> dispatched ops.
* by function, with the function names of CacheSimReport: no parameter list, no return type, no class/struct.
* by part, when you give --part: a sample belongs to a part when the call stack of the sample has a function
  that matches the regex. Samples without such a function are "no part in stack". uProf call stacks need
  "--call-graph" at the collection (see README.md).
"""

import json
import os
import re
import sqlite3
import sys
from collections import defaultdict

MEASUREMENT = re.compile(
    r"(CacheSim::(Begin|End)CounterScope|CountersPrivate::|^AMDT|^amdProfile|^amdGetLastProfileError|CacheSimUProf_|"
    r"getClientId|getCpuProfilerPid|getParentPid|getCurrentPid)")

# IBS op event ids of uProf 4.1 (column "event#0x100000000fXXX" of cpu.db).
IBS = {
    0xF100: "ops",
    0xF101: "tag_to_retire_cycles",
    0xF102: "completion_to_retire_cycles",
    0xF103: "branches",
    0xF104: "mispredicted_branches",
    0xF200: "load_store_ops",
    0xF201: "loads",
    0xF202: "stores",
    0xF205: "dtlb_l1_l2_misses",
    0xF206: "dc_misses",
    0xF207: "dc_hits",
    0xF210: "dc_miss_mab_hits",
    0xF219: "dc_miss_latency_sum",
    0xF21E: "store_dc_misses",
    0xF220: "load_dc_hits",
    0xF221: "load_dc_misses",
    0xF222: "load_l2_hits",
    0xF223: "load_l2_misses",
    0xF224: "load_l2_hit_latency_sum",
    0xF225: "dtlb_refill_latency_sum",
    0xF243: "nb_local_cache",
    0xF244: "nb_remote_cache",
    0xF245: "nb_local_dram",
    0xF246: "nb_remote_dram",
    0xF247: "nb_local_other",
    0xF258: "nb_dram",
    0xF260: "nb_other",
    0xF281: "dc_miss_latency",
    0xF282: "load_l2_hit_latency",
    0xF285: "local_cache_hit_latency",
    0xF286: "remote_cache_hit_latency",
    0xF287: "local_dram_latency",
    0xF289: "dram_latency",
}


def normalize(name):
    """The function name in the form of CacheSimReport."""
    text = (name or "?").strip()
    text = re.sub(r"\b(class|struct|enum|union) ", "", text)
    for suffix in (" const", " volatile"):
        if text.endswith(suffix):
            text = text[: -len(suffix)]
    # The parameter list at the end, but not the parentheses of "operator()".
    if text.endswith(")"):
        depth = 0
        for index in range(len(text) - 1, -1, -1):
            if text[index] == ")":
                depth += 1
            elif text[index] == "(":
                depth -= 1
                if depth == 0:
                    if not text[:index].endswith("operator"):
                        text = text[:index]
                    break
    # Parameter lists inside quoted scopes: `Foo<T>(params)'::`2'::<lambda_1> -> `Foo<T>'::`2'::<lambda_1>
    previous = None
    while previous != text:
        previous = text
        text = re.sub(r"\([^()`']*\)'", "'", text)
    # Return types: words before the first space outside <>, () and quotes, for example "unsigned __int64 Foo".
    while True:
        depth = 0
        quoted = False
        cut = None
        for index, char in enumerate(text):
            if char == "`":
                quoted = True
            elif char == "'":
                quoted = False
            elif char in "<(":
                depth += 1
            elif char in ">)":
                depth -= 1
            elif char == " " and depth == 0 and not quoted:
                head = text[:index]
                if re.fullmatch(r"[A-Za-z_][\w\*&]*", head) and head != "operator":
                    cut = index + 1
                break
        if cut is None:
            break
        text = text[cut:]
    return text.strip()


def read_header(counters_csv):
    header = {}
    with open(counters_csv, encoding="utf-8") as handle:
        for line in handle:
            if line.startswith("# "):
                key, _, value = line[2:].strip().partition("=")
                header[key] = value
    return header


def read_intervals(session_dir):
    """Column id -> sampling interval, from the part 'MONITORED EVENTS' of report.csv."""
    intervals = {}
    path = os.path.join(session_dir, "report.csv")
    if not os.path.exists(path):
        raise SystemExit(f"{path} is missing. Translate the session first: AMDuProfCLI report -i {session_dir}")
    with open(path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    for match in re.finditer(r'^,"[^"]*\(PMCx([0-9A-Fa-f]+)\)",(\d+),0x([0-9A-Fa-f]+),0x([0-9A-Fa-f]+),(\w+),(\w+),(\w+)', text, re.M):
        event = int(match.group(1), 16)
        umask = int(match.group(3), 16)
        user = match.group(6) == "True"
        os_mode = match.group(7) == "True"
        intervals[(int(os_mode) << 25) | (int(user) << 24) | (umask << 16) | event] = int(match.group(2))
    match = re.search(r'"IBS_ALL_OPS","(\d+)\s*([A-Za-z ]*)"', text)
    if match:
        intervals["ibs"] = int(match.group(1))
        intervals["ibs_unit"] = match.group(2).strip()
    return intervals


def module_is_kernel(path):
    lower = (path or "").lower()
    return lower.endswith(".sys") or lower.endswith("ntoskrnl.exe") or lower.endswith("hal.dll") or "\\systemroot\\" in lower


def analyze(session_dir, counters_csv, parts=()):
    header = read_header(counters_csv)
    thread_id = int(header["thread_id"])
    executions = int(header["executions"])
    db_path = os.path.join(session_dir, "cpu.db")
    if not os.path.exists(db_path):
        raise SystemExit(f"{db_path} is missing. Translate the session first: AMDuProfCLI report -i {session_dir}")
    db = sqlite3.connect(db_path)
    columns = [row[1] for row in db.execute("pragma table_info(UnifiedSampleSeries)")]
    event_columns = [column for column in columns if column.startswith("event#")]
    event_ids = {column: int(column[len("event#"):], 16) for column in event_columns}
    is_ibs = any(value > 0xFFFFFFFF and (value & 0xFFFF) >= 0xF000 for value in event_ids.values())
    intervals = read_intervals(session_dir)

    def event_name(column):
        value = event_ids[column]
        if is_ibs:
            return IBS.get(value & 0xFFFF, f"ibs_0x{value & 0xFFFF:x}")
        return f"PMCx{value & 0xFFF:03X}.u{(value >> 16) & 0xFF:02X}{'.os' if value & (1 << 25) else ''}"

    def interval_of(column):
        return intervals.get("ibs") if is_ibs else intervals.get(event_ids[column])

    modules = {row[0]: row[1] for row in db.execute("select id, path from Module")}
    functions = {row[0]: normalize(row[1]) for row in db.execute("select id, name from Function")}
    stacks = defaultdict(list)
    if parts:
        for callstack_id, function_id in db.execute("select callstackId, functionId from CallstackFrame order by callstackId, depth"):
            stacks[callstack_id].append(function_id)
    part_cache = {}

    def part_of(callstack_id, leaf):
        key = (callstack_id, leaf)
        if key not in part_cache:
            names = [functions.get(leaf, "?")] + [functions.get(f, "?") for f in stacks.get(callstack_id, [])]
            part_cache[key] = next((name for name, pattern in parts for function in names if pattern.search(function)), "no part in stack")
        return part_cache[key]

    totals = defaultdict(lambda: defaultdict(int))
    by_part = defaultdict(lambda: defaultdict(int))
    by_function = defaultdict(lambda: defaultdict(int))
    function_module = {}
    other_threads = defaultdict(int)
    select = ", ".join(f'"{column}"' for column in event_columns)
    for row in db.execute(f"select threadId, moduleId, functionId, callsiteId, {select} from UnifiedSampleSeries"):
        tid, module_id, function_id, callsite_id = row[:4]
        values = row[4:]
        if tid != thread_id:
            other_threads[tid] += sum(value or 0 for value in values)
            continue
        module_path = modules.get(module_id, "")
        name = functions.get(function_id, f"{os.path.basename(module_path)}!?")
        if module_is_kernel(module_path):
            group = "kernel"
        elif MEASUREMENT.search(name) or module_path.lower().endswith("cachesimuprof.dll"):
            group = "measurement"
        else:
            group = "scope"
        part = part_of(callsite_id, function_id) if parts and group == "scope" else None
        for column, value in zip(event_columns, values):
            if not value:
                continue
            event = event_name(column)
            totals[group][event] += value
            if group == "scope":
                by_function[name][event] += value
                if part:
                    by_part[part][event] += value
        if group == "scope":
            function_module.setdefault(name, os.path.basename(module_path))

    def summarize(samples):
        out = {}
        for column in event_columns:
            event = event_name(column)
            item = {"samples": samples.get(event, 0)}
            interval = interval_of(column)
            if interval:
                item["per_execution"] = item["samples"] * interval / executions
            out[event] = item
        return out

    return {
        "schema": "cachesim-uprof-scope/1",
        "session": os.path.abspath(session_dir),
        "counters": os.path.abspath(counters_csv),
        "kind": "ibs" if is_ibs else "pmc",
        "thread_id": thread_id,
        "executions": executions,
        "intervals": {event_name(column): interval_of(column) for column in event_columns},
        "interval_unit": intervals.get("ibs_unit") if is_ibs else "events",
        "samples_of_other_threads": sum(other_threads.values()),
        "totals": {group: summarize(values) for group, values in totals.items()},
        "parts": {part: summarize(values) for part, values in by_part.items()},
        "functions": {name: dict(values) for name, values in by_function.items()},
        "function_modules": function_module,
        "definitions": {
            "per_execution": "PMC: samples x interval / executions. IBS: (sum over the samples) x interval / executions: an estimate for one execution.",
            "functions": "Raw sample sums of each function (scope group only). Multiply by the interval and divide by the executions for one execution.",
        },
    }


def main():
    arguments = sys.argv[1:]
    out_json = None
    parts = []
    positional = []
    index = 0
    while index < len(arguments):
        if arguments[index] == "--json":
            out_json = arguments[index + 1]
            index += 2
        elif arguments[index] == "--part":
            name, _, pattern = arguments[index + 1].partition("=")
            parts.append((name, re.compile(pattern)))
            index += 2
        else:
            positional.append(arguments[index])
            index += 1
    if len(positional) != 2:
        raise SystemExit(__doc__)
    result = analyze(positional[0], positional[1], parts)
    print(f"kind {result['kind']}, thread {result['thread_id']}, executions {result['executions']}, "
          f"samples of other threads {result['samples_of_other_threads']}")
    for group, values in result["totals"].items():
        print(f"== {group}")
        for event, item in values.items():
            estimate = item.get("per_execution")
            print(f"   {event}: {item['samples']} samples" + (f", {estimate:,.0f} for each execution" if estimate is not None else ""))
    for part, values in sorted(result["parts"].items()):
        first = next(iter(values.items()))
        print(f"part {part}: {first[0]} {first[1]}")
    if out_json:
        with open(out_json, "w", encoding="utf-8", newline="\n") as handle:
            json.dump(result, handle, indent=1)


if __name__ == "__main__":
    main()
