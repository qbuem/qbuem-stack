#!/usr/bin/env python3
"""Finds `co_await` behind a condition where GCC 13 and 14 do not look at the condition, and give no warning.

    tool/check_co_await.py [FILE or DIRECTORY...]     without any: all of this repository

After `co_return a && co_await b;` GCC runs `b` even if `a` is false. The same with `||` and `?:`, in the condition of a loop,
within the arguments of a function, and in an `if` whose last operand has no `co_await`: `if (a && co_await b && c)`.
Clang is right everywhere. With both it is safe as the last operand of a plain if: `if (a && co_await b)`. In the value of a
variable GCC is right with some types and wrong with others, so that is found too. This reads the text, not the grammar.
"""
import pathlib
import re
import sys

NO_CODE = re.compile(r'R"([^(\s]*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|(?<![0-9a-fA-F])\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/', re.S)


def blank(text):
    """Without comments and texts, but everything is still where it was."""
    return NO_CODE.sub(lambda m: re.sub(r"[^\n]", "_" if m[0][0] in "\"R'" else " ", m[0]), text)


def is_condition(s, i):
    return s[i] == "?" or s[i - 1:i + 1] in ("&&", "||")


def after(s, i):
    """From the co_await to the end of what it is in: whether an operand without one comes last."""
    depth, last = 0, False
    while i < len(s):
        c = s[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth < 0 and s[i + 1:].lstrip()[:2] not in ("&&", "||") and not re.match(r"\s*[.=!<>-]", s[i + 1:]):
                break
            depth = max(depth, 0)
        elif depth == 0 and c == ";":
            break
        elif depth == 0 and s[i:i + 2] in ("&&", "||"):
            last = True
        elif s.startswith("co_await", i):
            last = False
        i += 1
    return last


def is_wrong(s, at):
    """Whether the co_await at `at` is behind a condition, and not the last operand of a plain if."""
    i = at
    while i > 0 and s[i - 1] in " \n(!*": # ! and * of the result, and what is only put in brackets
        i -= 1
    i -= 1
    depth = up = 0 # brackets that end before it, and those that it is in
    behind = nested = is_value = False
    irrelevant = False # another argument, or left of a `=`
    while i >= 0:
        c = s[i]
        if c in ")]":
            depth += 1
        elif c == "}":
            if depth == 0 and not re.match(r"\}\s*[,.)(\]]", s[i:i + 20]):
                break
            depth += 1
        elif depth > 0:
            depth -= c in "([{"
        elif c in "([":
            irrelevant = False
            up += 1
        elif c == "{":
            before = s[:i].rstrip()
            if not re.search(r"([=(,]|\breturn|[\w>])$", before[-20:]) or re.search(r"\b(else|do|try|noexcept|mutable|const|override)$", before[-20:]):
                break
            if re.search(r"(>|\w)$", before) and re.search(r"->\s*[\w:<>*& ]+$|\b(class|struct|namespace|enum)\b[^;{}]*$", before[-200:]):
                break # the body of a function, not a list
            irrelevant = False
            up += 1
        elif c == ";":
            break
        elif not irrelevant:
            if c == ",":
                irrelevant = True
            elif c == "=" and s[i - 1] not in "=!<>" and s[i + 1] != "=":
                irrelevant = is_value = True
            elif is_condition(s, i):
                behind = True
                nested = nested or up > 0
        i -= 1
    if not behind:
        return False
    head = s[i + 1:at].strip()
    # What stands before without braces of its own: else, while (...), for (...), a label.
    while True:
        m = re.match(r"(else\b|[\w:]+\s*:(?!:)|\[\[\w+\]\])\s*", head) or re.match(r"(while|for|if)\s*(?=\()", head)
        if not m:
            break
        if not m[1] in ("while", "for", "if"):
            head = head[m.end():]
            continue
        d, k = 0, m.end()
        while k < len(head):
            d += (head[k] == "(") - (head[k] == ")")
            k += 1
            if d == 0:
                break
        if d != 0:
            break # it is in there
        head = head[k:].strip()
    if re.match(r"if\s*(constexpr\s*)?\(", head):
        return nested or up != 1 or is_value or after(s, at)
    return True


def in_file(path):
    text = path.read_text(errors="replace")
    if path.suffix == ".md":
        parts = re.split(r"((?:^|(?<=\n))```[^\n]*)", text)
        is_code, s = False, ""
        for p in parts:
            if p.startswith("```"):
                is_code = not is_code and p.startswith("```cpp")
                s += ";" + " " * (len(p) - 1)
                continue
            s += blank(p) if is_code else re.sub(r"[^\n]", " ", p)
    else:
        s = blank(text)
    lines = text.split("\n")
    for m in re.finditer(r"\bco_await\b", s):
        if is_wrong(s, m.start()):
            n = s.count("\n", 0, m.start())
            yield f"{path}:{n + 1}: {lines[n].strip()[:160]}"


WRONG = """co_return a && co_await b;|co_return a && co_await b == 1 ? 5 : 6;|co_return a ? co_await b : c;|while (a && co_await b) x();|do {} while (a && co_await b);
for (; i < 2 && a && co_await b; ++i) {}|int x = id(a && co_await b);|x = co_await pass(a ? co_await b : c);|if (id(a && co_await b)) x();|if (a && co_await b && c) x();
int x = co_await c && a && co_await b;|b &= a && co_await b;|if (!f(a && co_await b) && c) x();|co_return (co_await a) != 0 && co_await b;|for (int i : {a ? co_await b : 3}) x();
check(s, c == 201 && co_await d.left(1) == 7);|if (int q = 0; a && co_await b == 1 && !q) x();
auto x = a ? co_await b : c;|auto x = up ? co_await a : co_await b;|const bool m = a && b.ok() && (co_await c.read());"""
RIGHT = """if (a && co_await b) x();|if (!a || !co_await b(c, std::move(*d))) co_return;|while (auto i = co_await n()) if (f(i) && !co_await s(i)) co_return;
if (a && co_await b && co_await c) x();|if (a && (co_await b).ok) x();|f(a && b, co_await c);
auto &&x = co_await b;|if (a && b) { co_await c; }|else if (a && co_await b) x();|if (co_await a && b) x();|x(a ? b : c); co_await d;|if ((a || b) && !co_await c) x();"""


def main():
    for text, expected in ((WRONG, True), (RIGHT, False)):
        for line in re.split(r"[|](?![|])(?<![|][|])|\n", text):
            code = f"Task<int> f() {{ {line} }}"
            if any(is_wrong(code, m.start()) for m in re.finditer(r"\bco_await\b", code)) != expected:
                sys.exit(f"this tool is wrong about: {line}")
    root = pathlib.Path(__file__).resolve().parent.parent
    roots = [pathlib.Path(a) for a in sys.argv[1:]] or [root / d for d in ("include", "src", "examples", "tests", "bench", "docs", "README.md")]
    if missing := [str(r) for r in roots if not r.exists()]:
        sys.exit(f"there is no {', '.join(missing)}")
    files = [f for r in roots for f in ([r] if r.is_file() else sorted(r.rglob("*"))) if f.suffix in (".hpp", ".h", ".cpp", ".mm", ".md")]
    found = [line for f in files for line in in_file(f)]
    print("\n".join(found))
    print(f"{len(files)} files, {len(found)} conditions that GCC does not look at")
    return 1 if found or not files else 0


if __name__ == "__main__":
    sys.exit(main())
