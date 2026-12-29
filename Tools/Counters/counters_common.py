"""Shared functions of the counter scripts of all CPU vendors (AMD/uprof_*.py, Intel/vtune_*.py)."""

import math
import re
import statistics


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


def module_is_kernel(path):
    lower = (path or "").lower()
    return lower.endswith(".sys") or lower.endswith("ntoskrnl.exe") or lower.endswith("hal.dll") or "\\systemroot\\" in lower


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
