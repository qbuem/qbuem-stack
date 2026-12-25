#!/usr/bin/env python3
"""Every public class, function and value in include/ has a description, and Doxygen understands all of them.

Needs Doxygen. Not asked for: copy and move, destructors, what is deleted or defaulted, iterators' begin() and end(), macros,
and the functions that the language itself calls for coroutines."""
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
OBVIOUS = {"begin", "end", "value_type", "promise_type", "get_return_object", "initial_suspend", "final_suspend",
           "unhandled_exception", "return_value", "return_void"}
UNDOCUMENTED = re.compile(r"(\S+?:\d+): warning: (Member|Compound) (.*) is not documented")
OF = re.compile(r"\) of (?:class|struct|namespace|file|union) (.*)$")


def is_obvious(what):
    """Whether a member speaks for itself. `what` is `name(parameters) qualifiers (kind) of class owner`."""
    name = re.split(r"[\s(]", what)[0]
    owner = OF.search(what)
    owner = re.split(r"<", owner.group(1).split("::")[-1])[0].strip() if owner else ""
    return (name in OBVIOUS or name.startswith(("await_", "~", "operator=")) or (name.startswith("operator") and "|" in name)
            or re.search(r"=\s*(delete|default)\b", what) is not None or "(macro definition)" in what
            or (name == owner and re.search(rf"\((const )?{re.escape(owner)}(< ?\w+ ?>)? &&?\s*\w*\)", what) is not None))


config = "@INCLUDE = Doxyfile\nGENERATE_HTML = NO\nGENERATE_XML = NO\nWARN_IF_UNDOCUMENTED = YES\n"
try:
    log = subprocess.run(["doxygen", "-"], cwd=ROOT, input=config, capture_output=True, text=True, check=True).stderr
except FileNotFoundError:
    sys.exit("doxygen is not installed")

found = []
for line in log.splitlines():
    line = line.replace(f"{ROOT}/", "")
    m = UNDOCUMENTED.match(line)
    if m is None:
        if "No output formats selected" not in line:
            found.append(line)
    elif m[2] == "Compound" or not is_obvious(m[3]):
        found.append(f"{m[1]}: no description: {m[3]}")
print("\n".join(sorted(set(found)) if all("no description" in f for f in found) else found) or "Every public declaration has a description.")
sys.exit(1 if found else 0)
