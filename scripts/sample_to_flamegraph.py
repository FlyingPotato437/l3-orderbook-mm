"""Convert macOS /usr/bin/sample Call graph output to a zoomable SVG."""
import argparse
from collections import defaultdict
from dataclasses import dataclass, field
from html import escape
from pathlib import Path
import re
import zlib


@dataclass
class Frame:
    name: str
    count: int
    children: list = field(default_factory=list)


def parse_sample(text):
    if "Call graph:" not in text:
        raise ValueError("Missing Call graph section")
    graph = text.split("Call graph:", 1)[1].split("Total number in stack", 1)[0]
    graph = graph.split("Sort by top of stack", 1)[0]
    root = Frame("All sampled threads", 0)
    parents = [(-1, root)]
    for line in graph.splitlines():
        match = re.match(r"^([ |+!:>*.-]*?)(\d+)\s+(\S.*)$", line)
        if not match:
            continue
        depth = len(match[1])
        name = re.split(r"\s+\(in |\s+\[0x|\s+\+ \d+", match[3], maxsplit=1)[0]
        while parents[-1][0] >= depth:
            parents.pop()
        frame = Frame(name, int(match[2]))
        parents[-1][1].children.append(frame)
        parents.append((depth, frame))
    root.count = sum(frame.count for frame in root.children)
    if not root.count:
        raise ValueError("No sampled frames found")
    return root


def fold(frame, path, stacks):
    path = (*path, frame.name)
    remaining = frame.count - sum(child.count for child in frame.children)
    if remaining < 0:
        raise ValueError(f"Inconsistent sample counts under {frame.name}")
    if remaining:
        stacks[path] += remaining
    for child in frame.children:
        fold(child, path, stacks)


def color(name):
    if re.search(r"malloc|operator new|_Rb_tree|__tree|free", name):
        return "#fc9969"
    hue = 175 + zlib.crc32(name.encode()) % 31
    return f"hsl({hue}, 51%, 69%)"


def render(root, stacks, title):
    width, row = 1200, 22
    levels = max(map(len, stacks))
    height = levels * row + 90
    rectangles = []

    def emit(frame, offset, depth):
        x = width * offset / root.count
        w = width * frame.count / root.count
        y = height - 24 - (depth + 1) * row
        label = escape(frame.name)
        rectangles.append(
            f'<g class="frame" data-x="{x:.8f}" data-w="{w:.8f}" data-y="{y}"'
            f' data-label="{label}" onclick="zoom(this)">'
            f'<title>{label} · {frame.count:,} samples ({frame.count / root.count:.1%})</title>'
            f'<rect x="{x:.8f}" y="{y}" width="{w:.8f}" height="{row - 1}" fill="{color(frame.name)}"/>'
            f'<text x="{x + 4:.8f}" y="{y + 15}"></text></g>'
        )
        for child in frame.children:
            emit(child, offset, depth + 1)
            offset += child.count

    emit(root, 0, 0)
    safe_title = escape(title)
    return f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" onload="zoom()">
<title>{safe_title}</title>
<style>
text {{ font: 12px system-ui, sans-serif; fill: #142933; }}
.frame, .reset {{ cursor: pointer; }}
.frame:hover rect {{ stroke: #142933; stroke-width: 1.5; }}
.heading {{ font-size: 24px; font-weight: 700; }}
</style>
<rect width="100%" height="100%" fill="#f6faf9"/>
<text class="heading" x="18" y="30">{safe_title}</text>
<text x="18" y="54">{root.count:,} sampled thread stacks · Click a frame to zoom · Orange marks allocator and tree symbols</text>
<text class="reset" x="1090" y="30" onclick="zoom()">Reset zoom</text>
{"".join(rectangles)}
<script><![CDATA[
function zoom(target) {{
    const width = {width};
    const left = target ? Number(target.dataset.x) : 0;
    const span = target ? Number(target.dataset.w) : width;
    const baseline = Number(document.querySelector(".frame").dataset.y);
    const bottom = target ? Number(target.dataset.y) : baseline;
    document.querySelectorAll(".frame").forEach(frame => {{
        const x = Number(frame.dataset.x);
        const w = Number(frame.dataset.w);
        const y = Number(frame.dataset.y);
        const visible = x >= left - 1e-6 && x + w <= left + span + 1e-6 && y <= bottom;
        frame.style.display = visible ? "" : "none";
        if (!visible) return;
        const leftEdge = (x - left) * width / span;
        const boxWidth = w * width / span;
        const top = y + baseline - bottom;
        const box = frame.querySelector("rect");
        box.setAttribute("x", leftEdge);
        box.setAttribute("width", boxWidth);
        box.setAttribute("y", top);
        const text = frame.querySelector("text");
        text.setAttribute("x", leftEdge + 4);
        text.setAttribute("y", top + 15);
        text.textContent = frame.dataset.label;
        if (boxWidth < 14) {{ text.textContent = ""; return; }}
        while (text.getComputedTextLength() > boxWidth - 8 && text.textContent.length > 1) {{
            const label = text.textContent.replace(/…$/, "");
            text.textContent = label.slice(0, -1) + "…";
        }}
    }});
}}
]]></script>
</svg>
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--title", default="Order book replay")
    parser.add_argument("--folded", type=Path)
    args = parser.parse_args()
    root = parse_sample(args.input.read_text())
    stacks = defaultdict(int)
    fold(root, (), stacks)
    if args.folded:
        args.folded.write_text("".join(
            f"{';'.join(name.replace(';', ':') for name in path)} {count}\n"
            for path, count in sorted(stacks.items())
        ))
    args.output.write_text(render(root, stacks, args.title))


if __name__ == "__main__":
    main()
