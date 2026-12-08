"""Captures an example program two times and checks the compare report of the two captures.

Usage: python compare_test.py <CacheSimReport exe> <work directory> <checks.json> <model> <example exe>
           --base=<arguments> --current=<arguments>

The argument strings are split at spaces. Each run also gets --model <model> and --output <file>.
<checks.json> has the form {"checks": [check, ...]}. A check has a "path", a "why" text and one of:
  "range": [min, max]   the value is a number in the range
  "equals": value       the value is equal to this value
  "count": [min, max]   the value is a list with min to max elements
A path selects one value in the JSON of "CacheSimReport <base> compare <current> --format json",
with the syntax of check_expected.py, for example "functions[Name].change.memory.wasted_bytes".

The exit code is 0 when all checks pass.
"""
import json
import os
import subprocess
import sys

from check_expected import resolve


def evaluate(check, value):
    """Returns (passed, shown value, expected text) for one check."""
    if "equals" in check:
        return value == check["equals"], value, repr(check["equals"])
    if "count" in check:
        low, high = check["count"]
        count = len(value) if isinstance(value, list) else None
        return count is not None and low <= count <= high, count, f"{low:g} - {high:g} items"
    low, high = check["range"]
    number = isinstance(value, (int, float)) and not isinstance(value, bool)
    return number and low <= value <= high, value, f"{low:g} - {high:g}"


def main():
    options = {}
    positional = []
    for arg in sys.argv[1:]:
        if arg.startswith("--") and "=" in arg:
            key, text = arg.split("=", 1)
            options[key] = text
        else:
            positional.append(arg)
    if len(positional) != 5 or "--base" not in options or "--current" not in options:
        print(__doc__)
        return 2
    report, work_dir, checks_file, model, example = positional
    os.makedirs(work_dir, exist_ok=True)

    name = os.path.splitext(os.path.basename(example))[0]
    captures = []
    for side in ("base", "current"):
        capture = os.path.join(work_dir, f"{name}_{model}_{side}.csim")
        subprocess.run([example, "--model", model, "--output", capture] + options["--" + side].split(), check=True)
        captures.append(capture)

    result = subprocess.run([report, captures[0], "compare", captures[1], "--format", "json", "--limit", "100000", "--min-fills", "0"],
                            check=True, capture_output=True, text=True)
    compare = json.loads(result.stdout)
    with open(checks_file, encoding="utf-8") as f:
        checks = json.load(f)["checks"]

    failures = 0
    print(f"{'Value':<64} {'Measured':>14}  {'Expected':>21}  Result")
    for check in checks:
        passed, value, expected = evaluate(check, resolve(compare, check["path"]))
        failures += 0 if passed else 1
        shown = "missing" if value is None else (f"{value:.4f}" if isinstance(value, float) else str(value))
        print(f"{check['path'][-64:]:<64} {shown:>14}  {expected:>21}  {'PASS' if passed else 'FAIL'}  {check.get('why', '')}")

    print(f"{len(checks) - failures} of {len(checks)} checks pass")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
