#!/usr/bin/env python3
"""Nothing in this repository may need another library: the C++ standard library and the operating system have to be enough.

Looks at every #include of the sources, and at what CMake finds, fetches and links."""
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

# Headers with a / or .h that belong to the C library, the kernel, the compiler or macOS. Those without either are C++'s.
SYSTEM = re.compile(r"""^(
    (arpa|dispatch|linux|mach|malloc|net|netinet|objc|pthread|sys)/[\w/]+\.h |
    (crt_externs|dirent|dlfcn|fcntl|ifaddrs|locale|malloc|netdb|poll|pthread|sched|signal|spawn|string|termios|unistd|xlocale)\.h |
    (arm_neon|cpuid|emmintrin|immintrin|x86intrin)\.h | sanitizer/\w+\.h
)$""", re.X)
FRAMEWORKS = {"AVFoundation", "CoreFoundation", "CoreGraphics", "CoreMedia", "CoreML", "CoreVideo", "Foundation", "Metal",
              "MetalPerformanceShaders", "MetalPerformanceShadersGraph", "VideoToolbox"}
INCLUDE = re.compile(r'^\s*#\s*(?:include|import|if.*__has_include\()\s*([<"])([^>"]+)[>"]', re.M)

files = [ROOT / f for f in subprocess.run(["git", "ls-files", "-co", "--exclude-standard"], cwd=ROOT, capture_output=True, text=True, check=True).stdout.split("\n") if f]
found = []


def complain(file, text, position, what):
    found.append(f"{file.relative_to(ROOT)}:{text.count(chr(10), 0, position) + 1}: {what}")


for file in files:
    if not file.is_file():
        continue
    if file.suffix in {".hpp", ".cpp", ".h", ".c", ".mm", ".inl"}:
        text = file.read_text()
        for m in INCLUDE.finditer(text):
            kind, name = m.groups()
            if kind == '"':
                ok = any((d / name).is_file() for d in (file.parent, ROOT / "include", ROOT / "tests" / "support", ROOT / "src" / "accel", ROOT / "src" / "video"))
            elif name.startswith("qbuem/"):
                ok = (ROOT / "include" / name).is_file()
            else:
                ok = re.fullmatch(r"[a-z_0-9]+", name) or SYSTEM.match(name) or name.split("/")[0] in FRAMEWORKS
            if not ok:
                complain(file, text, m.start(), f"{name} is of neither the standard library nor the system")
    elif file.name == "CMakeLists.txt" or ".cmake" in file.name:
        text = re.sub(r"#[^\n]*", "", file.read_text())
        for m in re.finditer(r"\b(find_package|find_dependency)\s*\(\s*([\w-]+)", text):
            if m[2] not in {"Threads", "qbuem-stack"}:
                complain(file, text, m.start(), f"looks for {m[2]}")
        for m in re.finditer(r"\b(FetchContent\w*|ExternalProject\w*|find_library|find_path|pkg_\w+)\s*\(", text):
            complain(file, text, m.start(), f"{m[1]}() brings in something else")
        for m in re.finditer(r"target_link_libraries\s*\(([^)]*)\)", text):
            for word in re.findall(r'"[^"]*"|\S+', m[1])[1:]:
                framework = re.fullmatch(r'"-framework (\w+)"', word)
                if not (framework and framework[1] in FRAMEWORKS or re.match(r"(PUBLIC|PRIVATE|INTERFACE|Threads::Threads|rt|qbuem[\w:-]*|\$\{\w+\}|qbuem-stack::\S+)$", word)):
                    complain(file, text, m.start(), f"links to {word}")

print("\n".join(found) or "Nothing but the standard library and the system.")
sys.exit(1 if found else 0)
