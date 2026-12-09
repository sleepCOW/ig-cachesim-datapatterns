"""Function-to-part map of a CacheSim call tree.

Usage: python -I cachesim_parts.py <tree.json> <out.json> --part <name>=<regex> [--part <name>=<regex> ...]

tree.json: CacheSimReport <capture> tree --format json --depth 400 --min-share 0

A part is the subtree of the outermost node whose function name matches the regex of the part. Nodes outside
all parts belong to the part "other". For each function, the map gives the self instructions, the self L1 fills
and the self memory fills in each part. The uProf scripts use the map to give samples without a call stack to the
parts: the samples of a function go to its parts in the ratio of its CacheSim self instructions.

Example (the three parts of a Slate tick in Unreal Engine):

  python -I cachesim_parts.py tree.json parts.json --part "prepass=^FSlateApplication::DrawPrepass$"
      --part "paint=^FSlateApplication::DrawWindowAndChildren$" --part "renderer=^FSlateRHIRenderer::DrawWindows(_Private)?$"
"""

import json
import re
import sys
from collections import defaultdict


def parse_parts(arguments):
    parts = []
    index = 0
    while index < len(arguments):
        if arguments[index] == "--part" and index + 1 < len(arguments):
            name, _, pattern = arguments[index + 1].partition("=")
            parts.append((name, re.compile(pattern)))
            index += 2
        else:
            raise SystemExit(f"unknown argument {arguments[index]}")
    if not parts:
        raise SystemExit("give at least one --part <name>=<regex>")
    return parts


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    tree_path, out_path = sys.argv[1:3]
    parts = parse_parts(sys.argv[3:])
    tree = json.load(open(tree_path, encoding="utf-8"))
    table = defaultdict(lambda: defaultdict(lambda: {"instructions": 0, "l1_fills": 0, "memory_fills": 0}))
    stack = [(tree["root"], "other")]
    while stack:
        node, part = stack.pop()
        name = node.get("name", "?")
        if part == "other":
            part = next((part_name for part_name, pattern in parts if pattern.search(name)), "other")
        item = table[name][part]
        item["instructions"] += node.get("self_instructions", 0)
        item["l1_fills"] += node.get("l1", [0, 0, 0, 0])[2]
        item["memory_fills"] += node.get("memory", [0, 0, 0, 0])[2]
        for child in node.get("children", []):
            stack.append((child, part))

    result = {
        "schema": "cachesim-part-map/1",
        "parts": {name: pattern.pattern for name, pattern in parts},
        "functions": {name: dict(items) for name, items in table.items()},
    }
    with open(out_path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(result, handle, indent=1)

    totals = defaultdict(lambda: defaultdict(int))
    for items in result["functions"].values():
        for part, item in items.items():
            for key, value in item.items():
                totals[part][key] += value
    for part, item in sorted(totals.items()):
        print(f"{part}: {item['instructions']:,} instructions, {item['l1_fills']:,} L1 fills, {item['memory_fills']:,} memory fills")


if __name__ == "__main__":
    main()
