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

    # The same layout gives the same share for both metrics: fetch utilization (memory fills of
    # the function) and per-call density (lines that each call touched).
    failures = 0
    checks = 0
    print(f"{'Function':<24} {'Fill util':>9} {'Call dens':>9}  {'Expected':>15}  Result")
    for name, (low, high) in expected["functions"].items():
        match = [f for f in functions if f["name"] == name or f["name"].endswith("::" + name)]
        if not match:
            print(f"{name:<24} {'-':>9} {'-':>9}  {low:>6.3f} - {high:<6.3f}  MISSING")
            failures += 1
            checks += 1
            continue
        util = match[0]["memory"]["utilization"]
        values = [util]
        calls = match[0].get("calls")
        density = calls["density"] if calls and calls.get("calls") else None
        if density is not None:
            values.append(density)
        ok = all(low <= v <= high for v in values)
        checks += len(values)
        failures += sum(0 if low <= v <= high else 1 for v in values)
        density_text = f"{density:>9.4f}" if density is not None else f"{'-':>9}"
        print(f"{name:<24} {util:>9.4f} {density_text}  {low:>6.3f} - {high:<6.3f}  {'PASS' if ok else 'FAIL'}")

    print(f"{checks - failures} of {checks} values in range")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
