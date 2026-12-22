#!/usr/bin/env python3
"""Flatten Luciole's en.json translation catalog into a sorted constexpr C++ table."""
import json
import pathlib
import sys


def rebrand(value: str) -> str:
    # Replace user-facing brand name ("Luciole") with "Lerp Files" while
    # preserving lowercase technical prefixes such as ".luciole-create-*".
    return value.replace("Luciole", "Lerp Files")


def flatten(node, prefix, out):
    for key, val in node.items():
        dotted = f"{prefix}.{key}" if prefix else key
        if isinstance(val, dict):
            flatten(val, dotted, out)
        elif isinstance(val, str):
            out.append((dotted, rebrand(val)))


def c_escape(s: str) -> str:
    b = s.encode("utf-8")
    out = ['"']
    for ch in b:
        if ch == ord("\\"):
            out.append("\\\\")
        elif ch == ord('"'):
            out.append('\\"')
        elif ch == ord("\n"):
            out.append("\\n")
        elif ch == ord("\r"):
            out.append("\\r")
        elif ch == ord("\t"):
            out.append("\\t")
        elif 0x20 <= ch <= 0x7E:
            out.append(chr(ch))
        else:
            out.append(f"\\{ch:03o}")
    out.append('"')
    return "".join(out)


def main():
    if len(sys.argv) != 3:
        sys.exit(f"usage: {sys.argv[0]} <en.json> <output.inc>")
    src = pathlib.Path(sys.argv[1])
    dst = pathlib.Path(sys.argv[2])
    data = json.loads(src.read_text(encoding="utf-8"))
    entries = []
    flatten(data, "", entries)
    entries.sort(key=lambda kv: kv[0])

    lines = [
        "// Auto-generated from en.json; do not edit.",
        f"inline constexpr std::array<std::pair<std::string_view, std::string_view>, {len(entries)}> kEnglishCatalog = {{{{",
    ]
    for k, v in entries:
        lines.append(f"    {{{c_escape(k)}, {c_escape(v)}}},")
    lines.append("}};")
    dst.parent.mkdir(parents=True, exist_ok=True)
    new_text = "\n".join(lines) + "\n"
    if not dst.exists() or dst.read_text(encoding="utf-8") != new_text:
        dst.write_text(new_text, encoding="utf-8")


if __name__ == "__main__":
    main()
