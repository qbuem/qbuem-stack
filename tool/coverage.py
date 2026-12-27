#!/usr/bin/env python3
"""Which lines of include/ and src/ do the tests run? Needs a build by Clang with -DQBUEM_COVERAGE=ON.

    tool/coverage.py run BUILD OUT.json [--jobs N]       run the tests of that build, write what they covered
    tool/coverage.py report [--lines] [--least PERCENT] A.json [B.json ...]

No system runs everything: kqueue and Metal are on macOS, epoll and io_uring on Linux. So write one file on each and
give all of them to `report`: a line counts as run if it was on any. --lines names those that never were.

What cannot be run in a test has a reason next to it, and is listed apart:

    // not covered: the reason                  this line
    // not covered from here: the reason        until `// covered again`

Not counted: what the preprocessor leaves out, comments, lone braces, and `consteval` functions, which only the compiler runs.
Not seen: a template that no test uses, because then the compiler makes nothing of it, and code for other processors.
"""
import argparse
import collections
import concurrent.futures as futures
import functools
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
CODE, EXPANSION, SKIPPED, GAP = range(4)


def tool(name):
    for candidate in (name, name + "-18"):
        if shutil.which(candidate):
            return [candidate]
    return ["xcrun", name]


def export(program, profile):
    """{(file, line, column) of a function: {its regions: how often each has run}}"""
    text = subprocess.run([*tool("llvm-cov"), "export", f"-instr-profile={profile}", program], capture_output=True, check=True).stdout
    found = {}
    for f in json.loads(text)["data"][0].get("functions", []):
        names = [(m := re.search(r"/((?:include/qbuem|src)/.*)", n)) and m[1] for n in f["filenames"]]
        if not names[0] or not f["filenames"][0].startswith(str(ROOT)):
            continue
        regions = f["regions"]
        shape = tuple((names[r[5]], r[0], r[1], r[2], r[3], r[7]) for r in regions)
        counts = [r[4] for r in regions]
        shapes = found.setdefault((names[0], regions[0][0], regions[0][1]), {})
        shapes[shape] = [max(a, b) for a, b in zip(shapes[shape], counts)] if shape in shapes else counts
    return found


def lines_of(shapes):
    """How often each line of a function has run, of all the ways in which it was compiled."""
    out = collections.defaultdict(lambda: collections.defaultdict(int))
    for shape, counts in shapes.items():
        cells = collections.defaultdict(dict)  # (file, line) -> column -> count
        # What is inside comes later and paints over what is around it.
        for (file, l0, c0, l1, c1, kind), n in sorted(zip(shape, counts), key=lambda r: (r[0][0] or "", r[0][1], r[0][2], -r[0][3], -r[0][4])):
            if file is None or kind not in (CODE, SKIPPED, GAP):
                continue
            for line in range(l0, l1 + 1):
                for column in code_in(file, line):
                    if (line > l0 or column >= c0) and (line < l1 or column < c1):
                        if kind != GAP:
                            cells[file, line][column] = None if kind == SKIPPED else n
        for (file, line), columns in cells.items():
            seen = [n for n in columns.values() if n is not None]
            if seen:
                out[file][line] = max(out[file][line], *seen)
    return out


@functools.cache
def code_of(file):
    """For each line the columns that hold code: no comments, no lone braces, nothing for the preprocessor."""
    text = (ROOT / file).read_text()
    keep = list(text)
    for m in re.finditer(r'//[^\n]*|/\*.*?\*/|R"(\w*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|(?<![0-9a-fA-F])\'(?:\\.|[^\'\\])+\'|^[ \t]*#(?:[^\n]*\\\n)*[^\n]*', text, re.S | re.M):
        if m[0].startswith("/") or m[0].lstrip().startswith("#"):
            for i in range(*m.span()):
                if keep[i] != "\n":
                    keep[i] = " "
    lines = []
    for l in "".join(keep).split("\n"):
        lines.append([] if re.fullmatch(r"[\s{}();,]*|\s*\}?\s*else\s*\{?\s*", l) else [i + 1 for i, c in enumerate(l) if not c.isspace()])
    return lines


def code_in(file, line):
    lines = code_of(file)
    return lines[line - 1] if line <= len(lines) else []


def run(build, out, jobs):
    programs = sorted(str(p) for p in pathlib.Path(build, "tests").glob("qbuem_*") if p.is_file() and os.access(p, os.X_OK) and p.suffix == "")
    with tempfile.TemporaryDirectory() as t:
        env = dict(os.environ, LLVM_PROFILE_FILE=f"{t}/%c%m-%p.profraw")
        tests = subprocess.run(["ctest", "--test-dir", build, f"-j{jobs}", "--timeout", "600", "--output-on-failure"], env=env, capture_output=True, text=True)
        said = tests.stdout.splitlines()
        # All that a failed test has said, and of the others only that they are well.
        print("\n".join(l for l in said if re.search(r"tests passed|\*\*\*|Failure", l)) if tests.returncode == 0 else
              "\n".join(l for l in said if not re.search(r"\.\.\. +Passed|^ +Start |\[ RUN|\[  OK", l)))
        listed = pathlib.Path(t, "list")
        listed.write_text("\n".join(str(p) for p in pathlib.Path(t).glob("*.profraw")))
        subprocess.run([*tool("llvm-profdata"), "merge", "-sparse", "-failure-mode=all", "-f", str(listed), "-o", f"{t}/all"], check=True)
        functions = {}
        with futures.ProcessPoolExecutor(jobs) as pool:
            for found in pool.map(export, programs, [f"{t}/all"] * len(programs)):
                for where, shapes in found.items():
                    into = functions.setdefault(where, {})
                    for shape, counts in shapes.items():
                        into[shape] = [max(a, b) for a, b in zip(into[shape], counts)] if shape in into else counts
    result = []
    for (file, line, column), shapes in sorted(functions.items()):
        ran = {s: c for s, c in shapes.items() if any(c)}
        # Where nobody calls it the compiler describes it only roughly.
        use = ran or dict([max(shapes.items(), key=lambda s: len(s[0]))])
        result.append([file, line, column, bool(ran), lines_of(use)])
    pathlib.Path(out).write_text(json.dumps(result))
    return tests.returncode


def report(files, show, least):
    functions = collections.defaultdict(list)
    for f in files:
        for file, line, column, ran, lines in json.loads(pathlib.Path(f).read_text()):
            functions[file, line, column].append((ran, lines))
    lines = collections.defaultdict(lambda: collections.defaultdict(int))
    for (file, line, _), seen in functions.items():
        head = " ".join((ROOT / file).read_text().splitlines()[max(0, line - 2):line])
        if "consteval" in head:
            continue
        for ran, some in seen:
            if not ran and any(r for r, _ in seen):
                continue
            for name, counts in some.items():
                for n, c in counts.items():
                    lines[name][int(n)] = max(lines[name][int(n)], c)
    total = ran = 0
    excused = []
    rows = []
    for file in sorted(lines):
        source = (ROOT / file).read_text().splitlines()
        why = {}
        reason = None
        for i, text in enumerate(source, 1):
            if m := re.search(r"// not covered from here: (.+)", text):
                reason = m[1]
            elif m := re.search(r"// not covered: (.+)", text):
                why[i] = m[1]
            if reason:
                why[i] = reason
            if "// covered again" in text:
                reason = None
        missing = [n for n, c in sorted(lines[file].items()) if c == 0]
        excused += [(file, n, why[n]) for n in missing if n in why]
        missing = [n for n in missing if n not in why]
        count = len(lines[file])
        total += count
        ran += sum(c > 0 for c in lines[file].values())
        if missing:
            rows.append((len(missing), file, count, missing, source))
    for n, file, count, missing, source in sorted(rows, key=lambda r: (-r[0], r[1])):
        print(f"{n:5} of {count:5}  {file}")
        if show:
            for m in missing:
                print(f"        {m:5}  {source[m - 1].strip()[:150]}")
    counted = total - len(excused)
    percent = 100 * ran / counted if counted else 0
    if show:
        for file, n, reason in excused:
            print(f"  {file}:{n}: {reason}")
    print(f"\n{ran} of {counted} lines: {percent:.2f} %. {len(excused)} more cannot be covered, for reasons that stand next to them.")
    return 0 if percent >= least else 1


p = argparse.ArgumentParser()
sub = p.add_subparsers(dest="what", required=True)
a = sub.add_parser("run")
a.add_argument("build")
a.add_argument("out")
a.add_argument("--jobs", type=int, default=4)
b = sub.add_parser("report")
b.add_argument("files", nargs="+")
b.add_argument("--lines", action="store_true")
b.add_argument("--least", type=float, default=0)
if __name__ == "__main__":
    o = p.parse_args()
    sys.exit(run(o.build, o.out, o.jobs) if o.what == "run" else report(o.files, o.lines, o.least))
