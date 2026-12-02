"""Compares the numbers of a capture with expected ranges.

Usage: python check_expected.py <CacheSimReport executable> <capture.csim>

The ranges come from <capture.csim>.expected.json, which the example programs write:
  {"functions": {"Name": [min, max], ...},
   "checks": [{"path": "functions[Name].l1.utilization", "range": [min, max], "why": "text"}, ...]}

"functions" checks two values of each function against one range: the memory fill utilization
and the per-call density. A function matches when its name is Name or ends with "::Name".

A "checks" path selects one value in the report JSON. A path that starts with "functions[Name]"
selects a function of the "top" report. Other paths start at the root of the "export" report.
"key[Name]" selects the element of a list whose "name" matches, for example
"memory.regions[Particles].touched_bytes".

The exit code is 0 when all values are in range.
"""
import json
import os
import subprocess
import sys
import tempfile


def name_matches(name, wanted):
    return name == wanted or name.endswith("::" + wanted)


def parse_path(path):
    """Splits "a.b[Name].c" into [("a", None), ("b", "Name"), ("c", None)]."""
    parts = []
    i = 0
    while i < len(path):
        j = i
        while j < len(path) and path[j] not in ".[":
            j += 1
        key = path[i:j]
        selector = None
        if j < len(path) and path[j] == "[":
            end = path.index("]", j)
            selector = path[j + 1:end]
            j = end + 1
        parts.append((key, selector))
        i = j + 1 if j < len(path) and path[j] == "." else j
    return parts


def resolve(root, path):
    value = root
    for key, selector in parse_path(path):
        if not isinstance(value, dict) or key not in value:
            return None
        value = value[key]
        if selector is not None:
            match = [e for e in value if isinstance(e, dict) and name_matches(e.get("name", ""), selector)]
            if not match:
                return None
            value = match[0]
    return value


def run_json(args):
    return json.loads(subprocess.run(args, check=True, capture_output=True, text=True).stdout)


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    report_exe, capture = sys.argv[1], sys.argv[2]
    with open(capture + ".expected.json", encoding="utf-8") as f:
        expected = json.load(f)

    top = run_json([report_exe, capture, "top", "--format", "json", "--limit", "100000", "--min-fills", "0"])
    export = None
    checks = list(expected.get("checks", []))
    if any(not c["path"].startswith("functions[") for c in checks):
        with tempfile.TemporaryDirectory() as tmp:
            out = os.path.join(tmp, "export.json")
            subprocess.run([report_exe, capture, "export", "--json", out], check=True, capture_output=True)
            with open(out, encoding="utf-8") as f:
                export = json.load(f)

    # The old form: memory fill utilization and per-call density against one range.
    for name, (low, high) in expected.get("functions", {}).items():
        checks.append({"path": f"functions[{name}].memory.utilization", "range": [low, high], "why": name})
        match = [f for f in top["functions"] if name_matches(f["name"], name)]
        if match and match[0].get("calls") and match[0]["calls"].get("calls"):
            checks.append({"path": f"functions[{name}].calls.density", "range": [low, high], "why": name})

    failures = 0
    print(f"{'Value':<64} {'Measured':>12}  {'Expected':>21}  Result")
    for check in checks:
        path = check["path"]
        low, high = check["range"]
        value = resolve(top if path.startswith("functions[") else export, path)
        ok = isinstance(value, (int, float)) and low <= value <= high
        failures += 0 if ok else 1
        shown = "missing" if value is None else (f"{value:.4f}" if isinstance(value, float) else str(value))
        expected_text = f"{low:g} - {high:g}"
        print(f"{path[-64:]:<64} {shown:>12}  {expected_text:>21}  {'PASS' if ok else 'FAIL'}  {check.get('why', '')}")

    print(f"{len(checks) - failures} of {len(checks)} values in range")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
