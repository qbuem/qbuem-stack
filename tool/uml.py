"""Draws diagrams as SVG: the part of Mermaid's language that docs/ uses, so that GitHub shows the same diagrams.

    flowchart LR | TD     a[box] --> b([round]) <--> z[box] -->|label| c{choice} -.-> d[(store)]    subgraph id [title] ... end
    stateDiagram-v2       [*] --> A    A --> B: label    direction LR
    classDiagram          class A { <<interface>> +function() }    A <|-- B    A *-- B : has    A --> B    A ..> B
    sequenceDiagram       participant A as Name    A->>B: text    A-->>B: text    Note over A,B: text    alt|opt|loop|par ... else ... end

`%% title: ...` is the line below the diagram. What it does not understand, and boxes that overlap, are errors.
"""
import html
import re

SIZE = 14
NARROW, WIDE = set("iljtfrI.,:;'|!()[]{} -/"), set("mwMWQGOD@%&—→")


class UmlError(ValueError):
    pass


def width(text, size=SIZE):
    return sum(0.36 if c in NARROW else 0.9 if c in WIDE else 0.69 if c.isupper() else 0.575 for c in text) * size


def lines_of(text):
    return [part.strip() for part in re.split(r"<br\s*/?>", text.strip().strip('"'))]


def text_svg(lines, x, y, cls="", anchor="middle", step=18):
    """Lines around the middle (x, y)."""
    top = y - (len(lines) - 1) * step / 2
    return "".join(f'<text class="{cls}" x="{x:.1f}" y="{top + i * step:.1f}" text-anchor="{anchor}" dominant-baseline="central">{html.escape(l)}</text>'
                   for i, l in enumerate(lines))


# ─── Boxes and arrows in layers ──────────────────────────────────────────────


class Node:
    def __init__(self, name, lines, shape="box", members=()):
        self.name, self.lines, self.shape, self.members = name, lines, shape, list(members)
        self.group = None
        self.stereotype = None

    def measure(self):
        if self.shape == "point":
            self.w = self.h = 0
        elif self.shape == "dot":
            self.w = self.h = 16
        elif self.shape == "label":
            self.w, self.h = max(width(l, 12.5) for l in self.lines) + 12, 17 * len(self.lines) + 4
        elif self.shape == "class":
            head = [self.name] + ([f"«{self.stereotype}»"] if self.stereotype else [])
            self.w = max([width(l, 14.5) * 1.06 for l in head] + [width(m, 12.5) for m in self.members]) + 28
            self.head = 14 + 18 * len(head)
            self.h = self.head + (12 + 18 * len(self.members) if self.members else 0)
        else:
            self.w = max(width(l) for l in self.lines) + 30
            self.h = 18 * len(self.lines) + 20
            if self.shape == "choice":
                self.w, self.h = self.w * 1.35 + 8, self.h * 1.6 + 6
            elif self.shape == "store":
                self.h += 12


class Edge:
    def __init__(self, a, b, label="", style="line", head="arrow", tail=None):
        self.a, self.b, self.label, self.style, self.head, self.tail = a, b, label, style, head, tail


def spread(wanted, gaps):
    """Positions close to the wanted ones (least squares) with at least gaps[i] between i and i + 1."""
    offset = [0.0]
    for g in gaps:
        offset.append(offset[-1] + g)
    blocks = []
    for w, o in zip(wanted, offset):
        blocks.append([w - o, 1])
        while len(blocks) > 1 and blocks[-2][0] > blocks[-1][0]:
            v, n = blocks.pop()
            blocks[-1] = [(blocks[-1][0] * blocks[-1][1] + v * n) / (blocks[-1][1] + n), blocks[-1][1] + n]
    flat = [v for v, n in blocks for _ in range(n)]
    return [v + o for v, o in zip(flat, offset)]


def layered(nodes, edges, groups, across):
    """An SVG. `across`: from left to right, otherwise from top to bottom."""
    names = list(nodes)
    place = {n: i for i, n in enumerate(names)}
    loops = [e for e in edges if e.a == e.b]
    edges = [e for e in edges if e.a != e.b]

    # Which edges go back? Those that lead to a node that is still being visited.
    state, back = {}, set()

    def visit(n):
        state[n] = 1
        for e in edges:
            if e.a == n and id(e) not in back:
                if state.get(e.b) == 1:
                    back.add(id(e))
                elif e.b not in state:
                    visit(e.b)
        state[n] = 2

    into = {e.b for e in edges}
    for n in [n for n in names if n not in into] + names:
        if n not in state:
            visit(n)
    pairs = [((e.b, e.a) if id(e) in back else (e.a, e.b), e) for e in edges]

    # A label is a node between two layers, so nothing can lie on it.
    level = {n: 0 for n in names}
    for _ in range(len(names) + 1):
        for (a, b), _e in pairs:
            level[b] = max(level[b], level[a] + 2)
    for n in reversed(sorted(names, key=lambda n: level[n])):  # as close as possible to what follows
        after = [level[b] for (a, b), _e in pairs if a == n]
        if after and n not in {b for (_a, b), _e in pairs}:
            level[n] = min(after) - 2

    every = dict(nodes)
    links, chains = [], []
    for k, ((a, b), e) in enumerate(pairs):
        chain = [a]
        middle = (level[a] + level[b]) // 2
        middle += 1 - middle % 2
        for l in range(level[a] + 1, level[b]):
            is_label = bool(e.label) and l == middle
            p = Node(f"\0{k}.{l}", lines_of(e.label) if is_label else [], "label" if is_label else "point")
            if nodes[a].group is not None and nodes[a].group == nodes[b].group:
                p.group = nodes[a].group
            every[p.name] = p
            level[p.name] = l
            place[p.name] = place[a] + (place[b] - place[a]) * (l - level[a]) / (level[b] - level[a]) + k * 1e-4
            chain.append(p.name)
        chain.append(b)
        links += list(zip(chain, chain[1:]))
        chains.append((chain, e, id(e) in back))
    for n in every.values():
        n.measure()

    for g, title in groups.items():  # room for the title
        of = [n for n in nodes.values() if n.group == g]
        if across and len({level[n.name] for n in of}) == 1:
            for n in of:
                n.w = max(n.w, width(title, 13))

    layers = [[] for _ in range(max(level.values()) + 1)]
    for n in every:
        layers[level[n]].append(n)
    near = {n: [] for n in every}
    for a, b in links:
        near[a].append(b)
        near[b].append(a)
    order = {}

    group_index = {g: i for i, g in enumerate(groups)}

    def number(layer):
        for i, n in enumerate(layer):
            order[n] = i

    for layer in layers:
        layer.sort(key=lambda n: place[n])
        number(layer)

    def crossings():
        c = 0
        for l in range(len(layers) - 1):
            here = [(order[a], order[b]) for a, b in links if level[a] == l]
            c += sum((p[0] - q[0]) * (p[1] - q[1]) < 0 for i, p in enumerate(here) for q in here[:i])
        return c

    def arrange(towards):
        for l in (range(1, len(layers)) if towards < 0 else range(len(layers) - 2, -1, -1)):
            layer = layers[l]
            weight = {}
            for i, n in enumerate(layer):
                seen = [order[m] / max(1, len(layers[level[m]]) - 1) for m in near[n] if level[m] == l + towards]
                weight[n] = sum(seen) / len(seen) if seen else i / max(1, len(layer) - 1)
            means = {}
            for g in {every[n].group for n in layer}:  # what is in a group stays together
                of = [weight[n] for n in layer if every[n].group == g]
                means[g] = sum(of) / len(of)
            layer.sort(key=lambda n: ((means[every[n].group], group_index.get(every[n].group, -1)) if every[n].group is not None else (weight[n], -1), weight[n], order[n]))
            number(layer)

    best = (crossings(), [list(l) for l in layers])
    for round_ in range(12):
        arrange(-1 if round_ % 2 == 0 else 1)
        c = crossings()
        if c < best[0]:
            best = (c, [list(l) for l in layers])
    layers = best[1]
    for layer in layers:
        number(layer)

    def side(n):  # its size within the layer
        return every[n].h if across else every[n].w

    def deep(n):
        return every[n].w if across else every[n].h

    def gap(m, n):
        g = 14 if every[m].shape in ("point", "label") or every[n].shape in ("point", "label") else 26
        if every[m].group != every[n].group:
            g += 26
        return (side(m) + side(n)) / 2 + g

    pos = {}
    for layer in layers:
        at = 0.0
        for i, n in enumerate(layer):
            at += gap(layer[i - 1], n) if i else 0
            pos[n] = at
        middle = (pos[layer[0]] + pos[layer[-1]]) / 2
        for n in layer:
            pos[n] -= middle
    for round_ in range(40):
        for l in (range(len(layers)) if round_ % 2 == 0 else range(len(layers) - 1, -1, -1)):
            layer = layers[l]
            if round_ >= 34:
                wanted = [(sum(pos[m] for m in near[n]) / len(near[n])) if near[n] else pos[n] for n in layer]
            else:
                before = [[pos[m] for m in near[n] if (level[m] < l) == (round_ % 2 == 0)] for n in layer]
                wanted = [sum(b) / len(b) if b else pos[n] for n, b in zip(layer, before)]
            for n, p in zip(layer, spread(wanted, [gap(a, b) for a, b in zip(layer, layer[1:])])):
                pos[n] = p

    at, depth = 0.0, []
    for l, layer in enumerate(layers):
        size = max(deep(n) for n in layer)
        has_label = any(every[n].shape == "label" for n in layer)
        if l % 2:
            size = max(size + (14 if across else 10), 26) if has_label else 34
        depth.append(at + size / 2)
        at += size + (5 if has_label else 0)
    for n in every.values():
        c = (depth[level[n.name]], pos[n.name])
        n.x, n.y = c if across else (c[1], c[0])

    # Groups are frames around their members.
    out, frames = [], []
    for g, title in groups.items():
        of = [n for n in nodes.values() if n.group == g]
        if not of:
            raise UmlError(f"nothing is in the group {g}")
        x0, x1 = min(n.x - n.w / 2 for n in of) - 14, max(n.x + n.w / 2 for n in of) + 14
        y0, y1 = min(n.y - n.h / 2 for n in of) - 34, max(n.y + n.h / 2 for n in of) + 14
        x1 = max(x1, x0 + width(title, 13) + 24)
        frames.append((g, x0, y0, x1, y1))
        out.append(f'<rect class="u-group" x="{x0:.1f}" y="{y0:.1f}" width="{x1 - x0:.1f}" height="{y1 - y0:.1f}" rx="10"/>'
                   + text_svg([title], x0 + 12, y0 + 16, "u-grouptitle", "start"))
        for n in nodes.values():
            if n.group != g and n.x - n.w / 2 < x1 and n.x + n.w / 2 > x0 and n.y - n.h / 2 < y1 and n.y + n.h / 2 > y0:
                raise UmlError(f"{n.name} lies in the group {title}")
    for i, f in enumerate(frames):
        for h in frames[:i]:
            if f[1] < h[3] and f[3] > h[1] and f[2] < h[4] and f[4] > h[2]:
                raise UmlError(f"the groups {f[0]} and {h[0]} overlap")

    def border(n, x, y):
        """Where the line from the middle of n to (x, y) leaves it."""
        dx, dy = x - n.x, y - n.y
        if n.shape == "dot":
            r = (dx * dx + dy * dy) ** 0.5 or 1
            return n.x + dx / r * n.w / 2, n.y + dy / r * n.h / 2
        if n.shape == "choice":
            t = 1 / (abs(dx) / (n.w / 2) + abs(dy) / (n.h / 2) or 1)
        else:
            t = min(n.w / 2 / abs(dx) if dx else 1e9, n.h / 2 / abs(dy) if dy else 1e9)
        return n.x + dx * t, n.y + dy * t

    # Several lines at one side of a node do not all begin in its middle.
    ports = {}
    for c, (chain, e, _b) in enumerate(chains):
        ports.setdefault((chain[0], 1), []).append((pos[chain[1]], c))
        ports.setdefault((chain[-1], -1), []).append((pos[chain[-2]], c))
    port = {}
    for (n, s), ends in ports.items():
        room = side(n) * (0 if every[n].shape in ("choice", "dot") else 0.62)
        step = min(26, room / max(1, len(ends) - 1))
        for i, (_p, c) in enumerate(sorted(ends)):
            port[(c, s)] = (i - (len(ends) - 1) / 2) * step

    for c, (chain, e, is_back) in enumerate(chains):
        points = []
        for i, name in enumerate(chain):
            n = every[name]
            if 0 < i < len(chain) - 1:
                half = deep(name) / 2 if n.shape == "label" else 0
                points += [(n.x - half, n.y), (n.x + half, n.y)] if across else [(n.x, n.y - half), (n.x, n.y + half)]
                continue
            s = 1 if i == 0 else -1
            o = port[(c, s)]
            if every[name].shape in ("choice", "dot"):
                points.append((n.x + s * n.w / 2, n.y) if across else (n.x, n.y + s * n.h / 2))
            else:
                points.append((n.x + s * n.w / 2, n.y + o) if across else (n.x + o, n.y + s * n.h / 2))
        if is_back:
            points.reverse()
        d = f"M{points[0][0]:.1f} {points[0][1]:.1f}"
        gaps = {((n.x - n.w / 2, n.y), (n.x + n.w / 2, n.y)) if across else ((n.x, n.y - n.h / 2), (n.x, n.y + n.h / 2))
                for n in map(every.get, chain) if n.shape == "label"}
        for (x0, y0), (x1, y1) in zip(points, points[1:]):
            if ((x0, y0), (x1, y1)) in gaps or ((x1, y1), (x0, y0)) in gaps:
                d += f"M{x1:.1f} {y1:.1f}"  # not through the text
                continue
            if across:
                m = (x0 + x1) / 2
                d += f"C{m:.1f} {y0:.1f} {m:.1f} {y1:.1f} {x1:.1f} {y1:.1f}"
            else:
                m = (y0 + y1) / 2
                d += f"C{x0:.1f} {m:.1f} {x1:.1f} {m:.1f} {x1:.1f} {y1:.1f}"
        marks = (f' marker-end="url(#u-{e.head})"' if e.head else "") + (f' marker-start="url(#u-{e.tail})"' if e.tail else "")
        out.append(f'<path class="u-line{" u-dashed" if e.style == "dashed" else ""}" d="{d}"{marks}/>')
    for e in loops:
        n = nodes[e.a]
        x, y = n.x + n.w / 2, n.y
        out.append(f'<path class="u-line" d="M{x:.1f} {y - 9:.1f}C{x + 34:.1f} {y - 22:.1f} {x + 34:.1f} {y + 22:.1f} {x:.1f} {y + 9:.1f}" marker-end="url(#u-arrow)"/>')
        if e.label:
            out.append(text_svg(lines_of(e.label), x + 32, y, "u-label", "start", 16))
    for n in every.values():
        out.append(shape_svg(n))
    right = max([n.x + n.w / 2 for n in every.values()] + [f[3] for f in frames]
                + [nodes[e.a].x + nodes[e.a].w / 2 + 36 + max([width(l, 12.5) for l in lines_of(e.label)] + [0]) for e in loops])
    left = min([n.x - n.w / 2 for n in every.values()] + [f[1] for f in frames])
    top = min([n.y - n.h / 2 for n in every.values()] + [f[2] for f in frames])
    bottom = max([n.y + n.h / 2 for n in every.values()] + [f[4] for f in frames])
    return "".join(out), (left - 6, top - 6, right - left + 12, bottom - top + 12)


def shape_svg(n):
    x, y, w, h = n.x - n.w / 2, n.y - n.h / 2, n.w, n.h
    if n.shape == "point":
        return ""
    if n.shape == "dot":
        end = n.name == "\0end"
        return f'<circle class="u-dot" cx="{n.x:.1f}" cy="{n.y:.1f}" r="{5 if end else 7}"/>' + (f'<circle class="u-ring" cx="{n.x:.1f}" cy="{n.y:.1f}" r="8"/>' if end else "")
    if n.shape == "label":
        return text_svg(n.lines, n.x, n.y, "u-label", step=16)
    if n.shape == "class":
        s = f'<rect class="u-box" x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" rx="6"/>'
        row = y + 16
        if n.stereotype:
            s += text_svg([f"«{n.stereotype}»"], n.x, row, "u-label")
            row += 17
        s += text_svg([n.name], n.x, row, "u-name")
        if n.members:
            s += f'<path class="u-rule" d="M{x:.1f} {y + n.head:.1f}h{w:.1f}"/>'
            for i, m in enumerate(n.members):
                s += text_svg([m], x + 14, y + n.head + 15 + 18 * i, "u-member", "start")
        return s
    if n.shape == "choice":
        s = f'<path class="u-choice" d="M{n.x:.1f} {y:.1f}L{x + w:.1f} {n.y:.1f}L{n.x:.1f} {y + h:.1f}L{x:.1f} {n.y:.1f}Z"/>'
        return s + text_svg(n.lines, n.x, n.y, "u-text")
    if n.shape == "store":
        s = (f'<path class="u-store" d="M{x:.1f} {y + 7:.1f}v{h - 14:.1f}a{w / 2:.1f} 7 0 0 0 {w:.1f} 0v{14 - h:.1f}a{w / 2:.1f} 7 0 0 0 {-w:.1f} 0a{w / 2:.1f} 7 0 0 0 {w:.1f} 0"/>')
        return s + text_svg(n.lines, n.x, n.y + 6, "u-text")
    r = h / 2 if n.shape == "round" else 8 if n.shape == "state" else 5
    return f'<rect class="{"u-round" if n.shape == "round" else "u-box"}" x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" rx="{r:.1f}"/>' + text_svg(n.lines, n.x, n.y, "u-text")


# ─── What is written ─────────────────────────────────────────────────────────

SHAPES = [(r"\(\[(.+?)\]\)", "round"), (r"\[\((.+?)\)\]", "store"), (r"\[(.+?)\]", "box"), (r"\{(.+?)\}", "choice"), (r"\((.+?)\)", "round")]


def flowchart(rows, across):
    nodes, edges, groups, group, grouped = {}, [], {}, None, {}

    def node(text):
        m = re.match(r"\s*([A-Za-z_]\w*)", text)
        if not m:
            raise UmlError(f"no node: {text!r}")
        name, rest = m[1], text[m.end():]
        for pattern, shape in SHAPES:
            if k := re.match(pattern, rest):
                nodes[name] = Node(name, lines_of(k[1]), shape)
                nodes[name].group = group if group is not None else grouped.get(name)
                rest = rest[k.end():]
                break
        else:
            nodes.setdefault(name, None)  # described later
        if group is not None and nodes[name] is None:
            grouped[name] = group
        elif group is not None and nodes[name].group is None:
            nodes[name].group = group  # as in Mermaid: whoever is named there belongs there
        return name, rest

    for row in rows:
        if m := re.match(r"subgraph (\w+) ?\[(.+)\]$", row):
            group = m[1]
            groups[group] = m[2].strip('"')
        elif row == "end":
            group = None
        else:
            left, rest = node(row)
            while rest.strip():
                m = re.match(r"\s*(<-->|-->|-\.->|---)(?:\|([^|]*)\|)?", rest)
                if not m:
                    raise UmlError(f"not understood: {row!r}")
                right, rest = node(rest[m.end():])
                edges.append(Edge(left, right, m[2] or "", "dashed" if "." in m[1] else "line", None if m[1] == "---" else "arrow", "arrow" if m[1] == "<-->" else None))
                left = right
    for name, n in nodes.items():
        if n is None:
            raise UmlError(f"{name} is used, but not described")
    return layered(nodes, edges, groups, across)


def states(rows):
    nodes, edges, across = {}, [], False

    def node(name, first):
        if name == "[*]":
            name = "\0begin" if first else "\0end"
            nodes.setdefault(name, Node(name, [], "dot"))
        else:
            nodes.setdefault(name, Node(name, [name], "state"))
        return name

    for row in rows:
        if m := re.match(r"direction (LR|TB)$", row):
            across = m[1] == "LR"
        elif m := re.match(r'state "(.+)" as (\w+)$', row):
            nodes[m[2]] = Node(m[2], lines_of(m[1]), "state")
        elif m := re.match(r"(\S+) --> ([^\s:]+)\s*(?::\s*(.+))?$", row):
            edges.append(Edge(node(m[1], True), node(m[2], False), m[3] or ""))
        else:
            raise UmlError(f"not understood: {row!r}")
    return layered(nodes, edges, {}, across)


RELATIONS = {"<|--": ("line", None, "is"), "<|..": ("dashed", None, "is"), "*--": ("line", None, "has"), "o--": ("line", None, "uses"),
             "-->": ("line", "arrow", None), "..>": ("dashed", "arrow", None)}


def classes(rows):
    nodes, edges, inside, across = {}, [], None, False
    for row in rows:
        if inside:
            if row == "}":
                inside = None
            elif m := re.match(r"<<(.+)>>$", row):
                inside.stereotype = m[1]
            else:
                inside.members.append(re.sub(r"~([^~]+)~", r"<\1>", row.lstrip("+")))
        elif m := re.match(r"direction (LR|TB)$", row):
            across = m[1] == "LR"
        elif m := re.match(r"class (\w+)\s*(\{)?$", row):
            n = nodes.setdefault(m[1], Node(m[1], [m[1]], "class"))
            inside = n if m[2] else None
        elif m := re.match(r"(\w+)\s+(<\|--|<\|\.\.|\*--|o--|-->|\.\.>)\s+(\w+)\s*(?::\s*(.+))?$", row):
            for n in (m[1], m[3]):
                nodes.setdefault(n, Node(n, [n], "class"))
            style, head, tail = RELATIONS[m[2]]
            edges.append(Edge(m[1], m[3], m[4] or "", style, head, tail))
        else:
            raise UmlError(f"not understood: {row!r}")
    return layered(nodes, edges, {}, across)


def sequence(rows):
    who, steps = {}, []
    for row in rows:
        if m := re.match(r"(?:participant|actor) (\w+)(?: as (.+))?$", row):
            who[m[1]] = lines_of(m[2] or m[1])
        elif m := re.match(r"(\w+)\s*(-->>|->>|--x|-x)\s*(\w+)\s*:\s*(.+)$", row):
            for n in (m[1], m[3]):
                who.setdefault(n, [n])
            steps.append(("message", m[1], m[3], m[2], lines_of(m[4])))
        elif m := re.match(r"Note over (\w+)(?:\s*,\s*(\w+))?\s*:\s*(.+)$", row):
            steps.append(("note", m[1], m[2] or m[1], None, lines_of(m[3])))
        elif m := re.match(r"(alt|opt|loop|par)\b\s*(.*)$", row):
            steps.append(("begin", m[1], m[2], None, None))
        elif m := re.match(r"(else|and)\b\s*(.*)$", row):
            steps.append(("else", m[2], None, None, None))
        elif row == "end":
            steps.append(("end", None, None, None, None))
        else:
            raise UmlError(f"not understood: {row!r}")
    names = list(who)
    index = {n: i for i, n in enumerate(names)}
    wide = {n: max(width(l) for l in who[n]) + 28 for n in names}

    # The distances are such that every text has room.
    x = [0.0] * len(names)
    need = [(i, i + 1, (wide[names[i]] + wide[names[i + 1]]) / 2 + 24) for i in range(len(names) - 1)]
    beyond = 0.0
    for kind, a, b, _arrow, text in steps:
        if kind == "message":
            i, j = sorted((index[a], index[b]))
            w = max(width(l, 13) for l in text) + 26
            if i == j:
                if i + 1 < len(names):
                    need.append((i, i + 1, w + 34))
                else:
                    beyond = max(beyond, w + 34)
            else:
                need.append((i, j, w))
        elif kind == "note":
            i, j = sorted((index[a], index[b]))
            w = max(width(l, 13) for l in text) + 24
            if i < j:
                need.append((i, j, w - 50))
            else:
                if i:
                    need.append((i - 1, i, w / 2 + 14))
                if i + 1 < len(names):
                    need.append((i, i + 1, w / 2 + 14))
    for j in range(1, len(names)):
        x[j] = max([x[i] + w for i, k, w in need if k == j] + [x[j - 1]])

    head = 18 * max(len(l) for l in who.values()) + 18
    y = head + 26
    out, frames, done, reach = [], [], [], [-wide[names[0]] / 2, x[-1] + max(wide[names[-1]] / 2, beyond)]
    for kind, a, b, arrow, text in steps:
        if kind == "message":
            i, j = index[a], index[b]
            dashed = " u-dashed" if arrow.startswith("--") else ""
            mark = "cross" if arrow.endswith("x") else "arrow"
            if i == j:
                y += 16 * (len(text) - 1) / 2
                out.append(f'<path class="u-line{dashed}" d="M{x[i]:.1f} {y - 8:.1f}h26v18h-24" marker-end="url(#u-{mark})"/>'
                           + text_svg(text, x[i] + 34, y, "u-message", "start", 16))
                y += 36 + 16 * (len(text) - 1) / 2
            else:
                y += 16 * (len(text) - 1)
                out.append(text_svg(text, (x[i] + x[j]) / 2, y - 8 * (len(text) - 1) - 9, "u-message", step=16)
                           + f'<path class="u-line{dashed}" d="M{x[i]:.1f} {y + 4:.1f}H{x[j] + (3 if j < i else -3):.1f}" marker-end="url(#u-{mark})"/>')
                y += 38
        elif kind == "note":
            i, j = sorted((index[a], index[b]))
            w = max(width(l, 13) for l in text) + 24
            w = max(w, x[j] - x[i] + 50) if i < j else w
            h = 16 * len(text) + 14
            c = (x[i] + x[j]) / 2
            out.append(f'<rect class="u-note" x="{c - w / 2:.1f}" y="{y - 14:.1f}" width="{w:.1f}" height="{h}" rx="4"/>' + text_svg(text, c, y - 14 + h / 2, "u-message", step=16))
            reach = [min(reach[0], c - w / 2), max(reach[1], c + w / 2)]
            y += h + 14
        elif kind == "begin":
            frames.append((a, b, y - 12, len(frames), []))
            y += 34
        elif kind == "else":
            frames[-1][4].append((y - 8, a))
            y += 26
        else:
            word, title, top, deep, parts = frames.pop()
            done.append((word, title, top, y - 10, deep, parts))
            y += 14
    if frames:
        raise UmlError("an `end` is missing")
    boxes = ""
    depth = max([f[4] for f in done] + [-1]) + 1
    for word, title, top, bottom, deep, parts in done:
        m = 10 * (depth - deep)
        x0, x1 = reach[0] - m, max(reach[1] + m, reach[0] - m + width(title, 13) + 90)
        boxes += (f'<rect class="u-frame" x="{x0:.1f}" y="{top:.1f}" width="{x1 - x0:.1f}" height="{bottom - top:.1f}" rx="6"/>'
                  f'<path class="u-tab" d="M{x0:.1f} {top + 6:.1f}a6 6 0 0 1 6 -6h38v14l-7 7h-37Z"/>' + text_svg([word], x0 + 21, top + 11, "u-word")
                  + text_svg([title], x0 + 54, top + 11, "u-label", "start"))
        for at, text in parts:
            boxes += f'<path class="u-line u-dashed u-soft" d="M{x0:.1f} {at:.1f}H{x1:.1f}"/>' + text_svg([text], x0 + 12, at + 13, "u-label", "start")
    lines = "".join(f'<path class="u-life" d="M{x[i]:.1f} {head:.1f}V{y:.1f}"/>'
                    f'<rect class="u-box" x="{x[i] - wide[n] / 2:.1f}" y="0" width="{wide[n]:.1f}" height="{head}" rx="5"/>' + text_svg(who[n], x[i], head / 2, "u-text")
                    for i, n in enumerate(names))
    m = 10 * depth + 6
    right = max(reach[1] + m, max([reach[0] - 10 + width(f[1], 13) + 100 for f in done] + [0]))
    return boxes + lines + "".join(out), (reach[0] - m, -6, right - reach[0] + m, y + 12)


MARKS = ('<defs><marker id="u-arrow" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="8" markerHeight="8" orient="auto-start-reverse"><path class="u-head" d="M0 0.8L10 5L0 9.2Z"/></marker>'
         '<marker id="u-cross" viewBox="0 0 10 10" refX="8" refY="5" markerWidth="9" markerHeight="9" orient="auto"><path class="u-line" d="M1 1L9 9M9 1L1 9"/></marker>'
         '<marker id="u-is" viewBox="0 0 12 12" refX="1" refY="6" markerWidth="12" markerHeight="12" orient="auto"><path class="u-open" d="M11 1L1 6L11 11Z"/></marker>'
         '<marker id="u-has" viewBox="0 0 16 10" refX="1" refY="5" markerWidth="13" markerHeight="9" orient="auto"><path class="u-head" d="M1 5L8 1L15 5L8 9Z"/></marker>'
         '<marker id="u-uses" viewBox="0 0 16 10" refX="1" refY="5" markerWidth="13" markerHeight="9" orient="auto"><path class="u-open" d="M1 5L8 1L15 5L8 9Z"/></marker></defs>')


def draw(source):
    """(svg, title) of a diagram."""
    title = re.search(r"^\s*%% title: (.+)$", source, re.M)
    if not title:
        raise UmlError("a diagram needs a line `%% title: ...`")
    rows = [r.strip() for r in source.splitlines() if r.strip() and not r.strip().startswith("%%")]
    kind, rows = rows[0], rows[1:]
    if m := re.match(r"flowchart (LR|TD|TB)$", kind):
        body, box = flowchart(rows, m[1] == "LR")
    elif kind == "stateDiagram-v2":
        body, box = states(rows)
    elif kind == "classDiagram":
        body, box = classes(rows)
    elif kind == "sequenceDiagram":
        body, box = sequence(rows)
    else:
        raise UmlError(f"no diagram of this kind: {kind}")
    x, y, w, h = box
    label = html.escape(title[1], quote=True)
    return (f'<svg class="uml" viewBox="{x:.1f} {y:.1f} {w:.1f} {h:.1f}" width="{w:.0f}" height="{h:.0f}" role="img" aria-label="{label}">{MARKS}{body}</svg>', title[1])
