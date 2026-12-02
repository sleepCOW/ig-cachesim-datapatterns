"""Runs an example program that writes expected ranges, then checks its capture.

Usage: python golden_test.py <example exe> <CacheSimReport exe> <work directory> <model> [example arguments...]
"""
import os
import subprocess
import sys


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        return 2
    example, report, work_dir, model = sys.argv[1:5]
    os.makedirs(work_dir, exist_ok=True)
    capture = os.path.join(work_dir, f"{os.path.splitext(os.path.basename(example))[0]}_{model}.csim")
    subprocess.run([example, "--model", model, "--output", capture] + sys.argv[5:], check=True)
    checker = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check_expected.py")
    return subprocess.run([sys.executable, checker, report, capture]).returncode


if __name__ == "__main__":
    sys.exit(main())
