"""Samples of an Intel VTune run for the range of a CacheSim counter session.

Usage: python -I vtune_scope.py <run folder> --json <out.json> [--counters <counters.csv>]

<run folder>  A folder <preset>_run<n> of run_vtune.ps1. It has events.csv (the VTune report by thread, task and
              function) and the file of the counter session (<Name>_<date>_<time>.counters.csv).

CacheSimVTune.dll marks each execution of the range as an ITT task "CacheSimRange". The script keeps the samples of the
thread of the range (thread_id of the counters file) and divides them:

* by group: "scope" (the code of the range), "measurement" (VTune, CacheSimVTune.dll and the counter session),
  "kernel" (kernel modules) and "outside" (the thread between two executions of the range).
* by event: the estimated count for one execution. VTune multiplies the samples by the sampling interval.
  The preset "time" gives "cpu_time_us".
* by function, with the function names of CacheSimReport: no parameter list, no return type, no class/struct.
"""

import csv
import glob
import json
import os
import re
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from counters_common import module_is_kernel, normalize, read_header  # noqa: E402

TASK = "CacheSimRange"
COUNT = "Hardware Event Count:"
MEASUREMENT = re.compile(r"(CacheSim::(Begin|End)CounterScope|CacheSim::CounterSession::|CountersPrivate::|CacheSimVTune_|^__itt_)")
MEASUREMENT_MODULES = ("cachesimvtune.dll", "ittnotify_collector.dll")


def read_command_line(run_dir):
    path = os.path.join(run_dir, "command_line.txt")
    if not os.path.exists(path):
        return ""
    with open(path, encoding="utf-8-sig") as handle:
        return handle.read().strip()


def analyze(run_dir, counters_csv=None):
    if not counters_csv:
        found = sorted(glob.glob(os.path.join(glob.escape(run_dir), "*.counters.csv")))
        if len(found) != 1:
            raise SystemExit(f"{len(found)} files *.counters.csv in {run_dir}. Give the file of this run with --counters.")
        counters_csv = found[0]
    header = read_header(counters_csv)
    if header.get("vtune") != "1":
        raise SystemExit(f"{counters_csv} comes from a run without CacheSimVTune.dll: VTune has no range.")
    thread_id = header["thread_id"]
    executions = int(header["executions"])
    if not executions:
        raise SystemExit(f"{counters_csv} has no executions.")

    totals = defaultdict(lambda: defaultdict(float))
    by_function = defaultdict(lambda: defaultdict(float))
    function_module = {}
    other_threads = 0.0
    all_threads = 0.0
    with open(os.path.join(run_dir, "events.csv"), encoding="utf-8-sig", newline="") as handle:
        rows = csv.reader(handle, delimiter="\t")
        columns = next(rows)
        # Column index -> event. The unit of the values is one execution of the range.
        events = {index: name[len(COUNT):] for index, name in enumerate(columns) if name.startswith(COUNT)}
        scale = 1.0 / executions
        kind = "pmc"
        if not events:
            events = {columns.index("CPU Time"): "cpu_time_us"}
            scale = 1e6 / executions
            kind = "time"
        task_column = columns.index("Task Type")
        thread_column = columns.index("TID")
        module_column = columns.index("Module")
        # The full name has the parameter list. normalize() removes it.
        name_column = columns.index("Function (Full)")
        first_event = next(iter(events))
        for row in rows:
            values = {event: float(row[index] or 0) * scale for index, event in events.items()}
            all_threads += float(row[first_event] or 0)
            if row[thread_column] != thread_id:
                other_threads += float(row[first_event] or 0)
                continue
            module = row[module_column]
            name = normalize(row[name_column])
            if row[task_column] != TASK:
                group = "outside"
            elif module_is_kernel(module):
                group = "kernel"
            elif module.lower() in MEASUREMENT_MODULES or MEASUREMENT.search(name):
                group = "measurement"
            else:
                group = "scope"
            for event, value in values.items():
                if not value:
                    continue
                totals[group][event] += value
                if group == "scope":
                    by_function[name][event] += value
            if group == "scope":
                function_module.setdefault(name, module)

    if not totals["scope"]:
        raise SystemExit(f"No samples of thread {thread_id} in the range. See vtune_collect.log in {run_dir}.")
    return {
        "schema": "cachesim-vtune-scope/1",
        "run": os.path.abspath(run_dir),
        "counters": os.path.abspath(counters_csv),
        "command_line": read_command_line(run_dir),
        "kind": kind,
        "thread_id": int(thread_id),
        "executions": executions,
        "cpu_brand": header.get("cpu_brand", "?"),
        "share_of_other_threads": other_threads / all_threads if all_threads else 0.0,
        "events": sorted(events.values()),
        # Each event of the run is in each group: a missing key means that the run did not measure the event.
        "totals": {group: {event: values.get(event, 0.0) for event in events.values()} for group, values in totals.items() if values},
        "functions": {name: dict(values) for name, values in by_function.items()},
        "function_modules": function_module,
        "definitions": {
            "totals": "Estimated count for one execution of the range, by group.",
            "functions": "Estimated count for one execution of the range, by function (scope group only).",
        },
    }


def main():
    arguments = sys.argv[1:]
    options = {"--json": None, "--counters": None}
    positional = []
    index = 0
    while index < len(arguments):
        if arguments[index] in options and index + 1 < len(arguments):
            options[arguments[index]] = arguments[index + 1]
            index += 2
        else:
            positional.append(arguments[index])
            index += 1
    if len(positional) != 1:
        raise SystemExit(__doc__)
    result = analyze(positional[0], options["--counters"])
    print(f"kind {result['kind']}, thread {result['thread_id']}, executions {result['executions']}, "
          f"other threads {result['share_of_other_threads'] * 100:.1f} % of the samples")
    for group, values in result["totals"].items():
        print(f"== {group}")
        for event, value in values.items():
            print(f"   {event}: {value:,.0f} for each execution")
    if options["--json"]:
        with open(options["--json"], "w", encoding="utf-8", newline="\n") as handle:
            json.dump(result, handle, indent=1)


if __name__ == "__main__":
    main()
