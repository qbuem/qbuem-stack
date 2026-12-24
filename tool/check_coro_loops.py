#!/usr/bin/env python3
"""No `while (a && co_await b)`: GCC 13 and 14 run the co_await even if `a` is false.

Only conditions of loops are concerned, also `||` and those of `for`. In an `if` it is right.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
bad = []
for top in ("include", "src", "examples", "tests", "bench", "docs/guide"):
    for path in sorted((ROOT / top).rglob("*")):
        if path.suffix not in (".hpp", ".cpp", ".md"):
            continue
        text = path.read_text(errors="replace")
        for loop in re.finditer(r"\b(while|for)\s*\(", text):
            depth, end = 1, loop.end()
            while end < len(text) and depth:
                depth += {"(": 1, ")": -1}.get(text[end], 0)
                end += 1
            head = text[loop.end():end - 1]
            if loop[1] == "for":
                parts = head.split(";")
                head = parts[1] if len(parts) == 3 else ""
            if re.search(r"(&&|\|\|).*\bco_await\b", head, re.S) and "GCC" not in text[end:end + 120].split("\n")[0]:
                bad.append(f"{path.relative_to(ROOT)}:{text.count(chr(10), 0, loop.start()) + 1}: {' '.join(head.split())}")
if bad:
    print("co_await behind && or || in the condition of a loop. GCC runs it always; put an `if` with `break` inside:")
    print("\n".join(bad))
    sys.exit(1)
print("OK: no co_await behind && or || in the condition of a loop.")
