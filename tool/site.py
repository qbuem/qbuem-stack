#!/usr/bin/env python3
"""Makes the web site from docs/: `tool/site.py [--out build/site] [--no-api]`. Needs Python and, for the reference, Doxygen.

Pages are the Markdown files that docs/site/nav.txt names. They stay readable on GitHub: diagrams are written in the part of
Mermaid's language that tool/uml.py knows. Names in `code` that the reference has become links to it. A link that leads nowhere, a
diagram that cannot be drawn, and Markdown that is not known here are errors.
"""
import argparse
import html
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as xml

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import uml  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
DOCS = ROOT / "docs"
SITE = DOCS / "site"
GITHUB = "https://github.com/qbuem/qbuem-stack"

args = argparse.ArgumentParser()
args.add_argument("--out", type=pathlib.Path, default=ROOT / "build" / "site")
args.add_argument("--no-api", action="store_true", help="without the reference of Doxygen")
opt = args.parse_args()
problems = []


def escape(s):
    return html.escape(s, quote=False)


# ─── The reference ───────────────────────────────────────────────────────────


def make_reference(out):
    """Run Doxygen. Gives name -> page for what has exactly one place."""
    with tempfile.TemporaryDirectory() as tmp:
        tags = pathlib.Path(tmp, "tags.xml")
        settings = (ROOT / "Doxyfile").read_text() + f"\nOUTPUT_DIRECTORY={out}\nHTML_OUTPUT=api\nGENERATE_TAGFILE={tags}\n"
        run = subprocess.run(["doxygen", "-"], input=settings, text=True, cwd=ROOT, capture_output=True)
        if run.returncode != 0:
            sys.exit(run.stderr)
        places = {}
        for c in xml.parse(tags).getroot().iter("compound"):
            if c.get("kind") not in ("class", "struct", "namespace", "concept", "group"):
                continue
            name, page = c.findtext("name"), c.findtext("filename")
            if c.get("kind") in ("class", "struct", "concept"):
                full = re.sub(r"<.*", "", name).replace("qbuem::", "", 1)
                places.setdefault(full, set()).add(page)
                places.setdefault(full.split("::")[-1], set()).add(page)
            for m in c.findall("member"):
                if m.get("kind") not in ("function", "enumeration", "typedef"):
                    continue
                at = f"{m.findtext('anchorfile')}#{m.findtext('anchor')}"
                call = "()" if m.get("kind") == "function" else ""
                if c.get("kind") in ("class", "struct"):
                    if m.findtext("name") == name.split("::")[-1]:
                        continue  # a constructor
                    places.setdefault(f"{re.sub(r'<.*', '', name).replace('qbuem::', '', 1)}::{m.findtext('name')}{call}", set()).add(at)
                else:
                    places.setdefault(m.findtext("name") + call, set()).add(at)
    # Overloads are next to each other: the first will do. Names in several classes stay without a link.
    links = {}
    for name, at in places.items():
        pages = {a.partition("#")[0] for a in at}
        if len(pages) == 1 or len(at) == 1:
            links[name] = sorted(at)[0]
    return links


# ─── C++ in colours ──────────────────────────────────────────────────────────

CPP = re.compile(r"""(?P<c>//[^\n]*|/\*.*?\*/)|(?P<s>R"\((?:.|\n)*?\)"|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])+')|(?P<p>^[ \t]*\#[a-z]+(?:[ \t]*<[^>\n]+>)?)
|(?P<n>\b\d[\d'.]*(?:[eE][+-]?\d+)?[a-zA-Z]*\b)
|(?P<k>\b(?:co_await|co_return|co_yield|return|if|else|for|while|do|switch|case|break|continue|const|constexpr|auto|struct|class|enum|template|typename|using|namespace|
public|private|protected|override|final|virtual|static|inline|noexcept|new|delete|sizeof|operator|explicit|requires|concept|this|true|false|nullptr|throw|try|catch|
void|bool|char|int|float|double|unsigned|friend|default|mutable)\b)|(?P<t>\b(?:std::)?[A-Z]\w*\b|\b(?:u?int\d+_t|size_t|string|string_view|vector|span|optional)\b)|(?P<f>\b[a-z_]\w*(?=\())""", re.X | re.S | re.M)


def highlight(code, language):
    if language not in ("cpp", "cmake", "bash", "sh"):
        return escape(code)
    if language != "cpp":
        return re.sub(r"(^|\s)(#[^\n]*)", lambda m: f'{m[1]}<i class="c">{m[2]}</i>', escape(code))
    out, at = [], 0
    for m in CPP.finditer(code):
        out.append(escape(code[at:m.start()]))
        out.append(f'<i class="{m.lastgroup}">{escape(m[0])}</i>')
        at = m.end()
    return "".join(out) + escape(code[at:])


# ─── Markdown ────────────────────────────────────────────────────────────────


def slug(heading):  # what GitHub makes of it
    h = re.sub(r"\[([^]]*)\]\([^)]*\)", r"\1", heading).strip().lower()
    return re.sub(r"[^\w\- ]", "", h).replace(" ", "-")


class Page:
    def __init__(self, source, title, places):
        self.source, self.title, self.places = source, title, places
        self.toc, self.sections, self.diagrams = [], [], 0
        self.out = "index.html" if source == SITE / "index.md" else str(source.relative_to(DOCS)).replace("README.md", "index.md").replace(".md", ".html")
        self.up = "../" * self.out.count("/")

    def problem(self, what):
        problems.append(f"{self.source.relative_to(ROOT)}: {what}")

    def link(self, target):
        if re.match(r"\w+:", target):
            return target
        path, _, anchor = target.partition("#")
        if path == "api/":
            return f"{self.up}api/index.html"
        file = (self.source.parent / path).resolve() if path else self.source
        if not file.exists():
            self.problem(f"{target} leads nowhere")
            return "#"
        if file in pages:
            wanted_anchors.append((self, file, anchor))
            to = os.path.relpath(pages[file].out, os.path.dirname(self.out) or ".")
            return (to if path else "") + (f"#{anchor}" if anchor else "")
        kind = "tree" if file.is_dir() else "blob"
        return f"{GITHUB}/{kind}/main/{file.relative_to(ROOT)}" + (f"#{anchor}" if anchor else "")

    def inline(self, text, links=True):
        kept = []

        def keep(s):
            kept.append(s)
            return f"\x01{len(kept) - 1}\x02"

        def code(m):
            name = m[2].strip()
            shown = f"<code>{escape(name)}</code>"
            at = self.places.get(re.sub(r"^(qbuem|std)::", "", re.sub(r"<.*>$|\(.+\)$", lambda k: "()" if k[0][0] == "(" else "", name))) if links else None
            return keep(f'<a class="ref" href="{self.up}api/{at}">{shown}</a>' if at and not name.startswith("std::") else shown)

        def anchor(m):
            inside = self.inline(m[1], links=False)
            return keep(f'<a href="{html.escape(self.link(m[2]))}">{inside}</a>')

        text = re.sub(r"\[((?:`[^`]*`|[^\]`])*)\]\(([^)\s]+)\)", anchor, text)
        text = re.sub(r"<code v-pre>(.*?)</code>", lambda m: keep(f"<code>{escape(m[1])}</code>"), text)
        text = re.sub(r"(`+)(.+?)\1", code, text)
        text = re.sub(r"</?(?:br|kbd|sub|sup)\s*/?>", lambda m: keep(m[0]), text)
        text = re.sub(r"<(https?://[^>]+)>", lambda m: keep(f'<a href="{m[1]}">{m[1]}</a>'), text)
        text = re.sub(r"&(?!\w+;|#\d+;)", "&amp;", text).replace("<", "&lt;").replace(">", "&gt;")
        text = re.sub(r"\*\*(.+?)\*\*", r"<strong>\1</strong>", text)
        text = re.sub(r"(?<![\w*])\*(?!\s)([^*]+?)(?<!\s)\*(?![\w*])", r"<em>\1</em>", text)
        while "\x01" in text:
            text = re.sub(r"\x01(\d+)\x02", lambda m: kept[int(m[1])], text)
        return text

    def heading(self, level, text):
        name = slug(text)
        while name in [t[1] for t in self.toc]:
            name += "-1"
        plain = re.sub(r"\[([^]]*)\]\([^)]*\)", r"\1", text).replace("`", "")
        self.toc.append((level, name, plain))
        self.sections.append([name, plain, ""])
        return f'<h{level} id="{name}">{self.inline(text, links=False)}<a class="anchor" href="#{name}" aria-label="Link to this section">#</a></h{level}>'

    def note(self, text):  # for the search
        if self.sections:
            text = re.sub(r"\[([^]]*)\]\([^)]*\)", r"\1", text)
            self.sections[-1][2] += " " + re.sub(r"[`*|]|:?-{2,}:?", "", text)

    def table(self, rows):
        cells = [[c.strip().replace("\\|", "|") for c in re.split(r"(?<!\\)\|", r.strip().strip("|"))] for r in rows]
        align = ["r" if re.fullmatch(r"-+:", c) else "" for c in cells[1]]
        head = "".join(f"<th{' class=r' if a else ''}>{self.inline(c)}</th>" for c, a in zip(cells[0], align))
        body = ""
        for r in cells[2:]:
            if len(r) != len(cells[0]):
                self.problem(f"a table with rows of different length: {rows[0][:60]}")
            body += "<tr>" + "".join(f"<td{' class=r' if a else ''}>{self.inline(c)}</td>" for c, a in zip(r, align)) + "</tr>"
        head = f"<thead><tr>{head}</tr></thead>" if any(cells[0]) else ""
        return f'<div class="table" tabindex="0"><table>{head}<tbody>{body}</tbody></table></div>'

    def blocks(self, lines):
        out, i = [], 0
        while i < len(lines):
            line = lines[i]
            if not line.strip() or line.startswith(":::"):
                i += 1
            elif m := re.match(r"(`{3,})(\w*)", line):
                end = next(k for k in range(i + 1, len(lines)) if lines[k].startswith(m[1]))
                code = "\n".join(lines[i + 1:end])
                if m[2] == "mermaid":
                    out.append(self.diagram(code))
                else:
                    out.append(f'<div class="code"><button type="button">Copy</button><pre tabindex="0"><code>{highlight(code, m[2])}</code></pre></div>')
                i = end + 1
            elif m := re.match(r"(#{1,4}) (.+)", line):
                out.append(self.heading(len(m[1]), m[2]))
                i += 1
            elif line.startswith("|"):
                end = i
                while end < len(lines) and lines[end].startswith("|"):
                    end += 1
                self.note(" ".join(lines[i:end]))
                out.append(self.table(lines[i:end]))
                i = end
            elif line.startswith("<div") or line.startswith("</div"):  # only in docs/site: `<div class="cards">`
                out.append(line)
                i += 1
            elif line.startswith(">"):
                end = i
                while end < len(lines) and lines[end].startswith(">"):
                    end += 1
                out.append("<blockquote>" + self.blocks([re.sub(r"^> ?", "", l) for l in lines[i:end]]) + "</blockquote>")
                i = end
            elif m := re.match(r"([-*]|\d+\.) ", line):
                ordered = m[1][0].isdigit()
                items = []
                while i < len(lines) and (lines[i].startswith("  ") or not lines[i].strip() or re.match(r"\d+\. " if ordered else r"[-*] ", lines[i])):
                    if not lines[i].strip():
                        rest = next((l for l in lines[i:] if l.strip()), "")
                        if not (rest.startswith("  ") or re.match(r"\d+\. " if ordered else r"[-*] ", rest)):
                            break
                        items[-1].append("")
                    elif lines[i].startswith("  "):
                        items[-1].append(lines[i].lstrip() if "```" not in "".join(items[-1]) else re.sub(r"^ {2,3}", "", lines[i]))
                    else:
                        items.append([re.sub(r"^([-*]|\d+\.) +", "", lines[i])])
                    i += 1
                tag = "ol" if ordered else "ul"
                inner = ""
                for item in items:
                    b = self.blocks(item)
                    b = re.sub(r"^<p>(.*?)</p>", r"\1", b, count=1, flags=re.S)
                    task = re.match(r"\[( |x)\] ", b)
                    if task: b = f'<input type="checkbox" aria-label="done"{" checked" if task[1] == "x" else ""}> ' + b[4:]
                    inner += ("<li class=task>" if task else "<li>") + b + "</li>"
                out.append(f"<{tag}>{inner}</{tag}>")
            else:
                end = i
                while end < len(lines) and lines[end].strip() and not re.match(r"```|#{1,4} |\||:::|<div|</div|>", lines[end]) and not (end > i and re.match(r"[-*] |1\. ", lines[end])):
                    end += 1
                text = " ".join(l.strip() for l in lines[i:end])
                self.note(text)
                out.append(f"<p>{self.inline(text)}</p>")
                i = end
        return "\n".join(out)

    def diagram(self, code):
        self.diagrams += 1
        try:
            svg, title = uml.draw(code)
        except uml.UmlError as e:
            self.problem(f"diagram {self.diagrams}: {e}")
            return ""
        prefix = f"d{self.diagrams}-"  # names within the page
        svg = svg.replace('id="u-', f'id="{prefix}u-').replace("url(#u-", f"url(#{prefix}u-")
        w = float(re.search(r'width="(\d+)"', svg)[1])
        if w > 1040:
            self.problem(f"the diagram {title!r} is {w:.0f} wide: too small to read on a page")
        return f'<figure tabindex="0">{svg}<figcaption>{self.inline(title)}</figcaption></figure>'

    def body(self):
        text = self.source.read_text()
        text = re.sub(r"<!--.*?-->\n?", "", text, flags=re.S)
        return self.blocks(text.splitlines())


# ─── Pages ───────────────────────────────────────────────────────────────────

version = re.search(r'QBUEM_VERSION_STRING "([\d.]+)"', (ROOT / "include/qbuem/version.hpp").read_text())[1]
out = opt.out.resolve()
if out.exists():
    if any(out.iterdir()) and not (out / ".qbuem-site").exists():
        sys.exit(f"{out} was not made by this program: not touched")
    shutil.rmtree(out)
out.mkdir(parents=True)
(out / ".qbuem-site").touch()
(out / ".nojekyll").touch()  # GitHub shall serve the files as they are

places = {} if opt.no_api else make_reference(out)
nav, pages, wanted_anchors = [], {}, []
for line in (SITE / "nav.txt").read_text().splitlines():
    if not line.strip() or line.startswith("#"):
        continue
    if not line.startswith(" "):
        nav.append((line.strip(), []))
        continue
    path, _, title = line.strip().partition(" ")
    if path == "api/":
        nav[-1][1].append((None, title.strip()))
        continue
    p = Page((DOCS / path).resolve(), title.strip(), places)
    pages[p.source] = p
    nav[-1][1].append((p, p.title))
for file in [*(DOCS / "guide").glob("*.md"), *DOCS.glob("*.md")]:
    if file not in pages:
        problems.append(f"{file.relative_to(ROOT)} is not in docs/site/nav.txt")


def side(current):
    s = ""
    for group, entries in nav:
        s += f"<h2>{escape(group)}</h2><ul>"
        for p, title in entries:
            to = current.up + (p.out if p else "api/index.html")
            s += f'<li><a href="{to}"{" aria-current=page" if p is current else ""}>{escape(title)}</a></li>'
        s += "</ul>"
    return s


template = (SITE / "page.html").read_text()
order = [p for _g, entries in nav for p, _t in entries if p]
index = []
for n, p in enumerate(order):
    body = p.body()
    description = re.sub(r"<[^>]+>", "", (re.search(r"<p>(.*?)</p>", body, re.S) or [0, ""])[1])
    toc = "".join(f'<li class="l{level}"><a href="#{name}">{escape(text)}</a></li>' for level, name, text in p.toc if level in (2, 3))
    ends = []
    for cls, k in (("before", n - 1), ("after", n + 1)):
        if 0 <= k < len(order):
            ends.append(f'<a class="{cls}" href="{p.up}{order[k].out}"><span>{"Before" if cls == "before" else "Next"}</span>{escape(order[k].title)}</a>')
    values = {
        "title": "qbuem-stack" if p.out == "index.html" else f"{p.title} · qbuem-stack", "description": html.unescape(description)[:300].replace('"', "&quot;"),
        "up": p.up, "nav": side(p), "body": body, "toc": toc, "ends": "".join(ends), "version": version, "class": "home" if p.out == "index.html" else "",
        "edit": f"{GITHUB}/blob/main/{p.source.relative_to(ROOT)}", "github": GITHUB, "api": "" if not opt.no_api else "hidden",
    }
    page = re.sub(r"\{\{(\w+)\}\}", lambda m: values[m[1]], template)
    to = out / p.out
    to.parent.mkdir(parents=True, exist_ok=True)
    to.write_text(page)
    index += [[p.out + "#" + name, p.title, text, content.strip()] for name, text, content in p.sections]

for p, file, anchor in wanted_anchors:
    if anchor and anchor not in [t[1] for t in pages[file].toc]:
        p.problem(f"{file.name}#{anchor} leads nowhere")
if not opt.no_api:
    index += [["api/" + at, "Reference", name, ""] for name, at in sorted(places.items())]
(out / "search.json").write_text(json.dumps(index, ensure_ascii=False, separators=(",", ":")))
for file in ("style.css", "page.js", "logo.svg"):
    shutil.copy(SITE / file, out / file)

for what in problems:
    print("✗", what)
print(f"{len(order)} pages, {sum(p.diagrams for p in order)} diagrams, {len(places)} names of the reference, in {out}")
sys.exit(1 if problems else 0)
