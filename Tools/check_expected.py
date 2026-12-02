"""Compares the utilization of the functions in a capture with expected ranges.

Usage: python check_expected.py <CacheSimReport executable> <capture.csim>

The ranges come from <capture.csim>.expected.json, which the example programs write:
  {"metric": "memory_fill_utilization", "functions": {"Name": [min, max], ...}}
A function matches when its name is the expected name or ends with "::" + the name.
The exit code is 0 when all functions are in range.
"""
import json
import subprocess
import sys


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    report_exe, capture = sys.argv[1], sys.argv[2]
    with open(capture + ".expected.json", encoding="utf-8") as f:
        expected = json.load(f)

    out = subprocess.run([report_exe, capture, "top", "--format", "json", "--limit", "100000", "--min-fills", "0"],
                         check=True, capture_output=True, text=True).stdout
    functions = json.loads(out)["functions"]

    failures = 0
    print(f"{'Function':<24} {'Utilization':>11}  {'Expected':>15}  Result")
    for name, (low, high) in expected["functions"].items():
        match = [f for f in functions if f["name"] == name or f["name"].endswith("::" + name)]
        if not match:
            print(f"{name:<24} {'-':>11}  {low:>6.3f} - {high:<6.3f}  MISSING")
            failures += 1
            continue
        util = match[0]["memory"]["utilization"]
        ok = low <= util <= high
        failures += 0 if ok else 1
        print(f"{name:<24} {util:>11.4f}  {low:>6.3f} - {high:<6.3f}  {'PASS' if ok else 'FAIL'}")

    print(f"{len(expected['functions']) - failures} of {len(expected['functions'])} in range")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
