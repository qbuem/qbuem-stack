#!/usr/bin/env python3
"""Warnings that somebody sees who uses the library with -Wall -Wextra: `tool/check_warnings.py [--cxx g++-14] [--jobs 4] [FLAGS]`.

A template warns only where it is used, so the headers alone show nothing. Compiles all tests, examples and benchmarks, without making
anything, and shows what comes from include/ or is about a member there that has no value from the start. Exit code 1 if there is any.
"""
import argparse
import concurrent.futures
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OURS = re.compile(r"^(include/qbuem/|\S*/include/qbuem/).*warning:|warning: missing initializer for member 'qbuem::")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--jobs", type=int, default=os.cpu_count())
    args, flags = parser.parse_known_args()
    command = [args.cxx, "-std=c++23", "-Wall", "-Wextra", "-fsyntax-only", *(f"-I{d}" for d in ("include", "src", "tests/support", "tests")), *flags]
    files = sorted(str(p.relative_to(ROOT)) for d in ("tests", "examples", "bench") for p in (ROOT / d).rglob("*.cpp"))

    def look(file):
        said = subprocess.run([*command, file], cwd=ROOT, capture_output=True, text=True)
        return file, said.returncode, said.stderr

    seen, skipped = {}, []
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for file, code, text in pool.map(look, files):
            if code != 0:  # another system, or something that is not installed
                skipped.append(f"{file}: {next((line for line in text.splitlines() if 'error:' in line), 'no reason')}")
            for line in text.splitlines():
                if OURS.search(line):
                    seen.setdefault(line, file)
    for line, file in seen.items():
        print(f"{line}\n    seen in {file}")
    for line in skipped:
        print(f"not compiled: {line}")
    print(f"{len(files) - len(skipped)} of {len(files)} files, {len(seen)} warnings for users of the library")
    return 1 if seen or len(skipped) > len(files) // 20 else 0


if __name__ == "__main__":
    sys.exit(main())
