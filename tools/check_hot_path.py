#!/usr/bin/env python3
"""Fail the build when a detour or send proxy newly reaches an expensive call.

Hooks and send proxies run on game threads, often per entity or per frame. A
syscall there can cost milliseconds: VirtualQuery walks the whole region, so it
gets slower the larger the allocation is. Each root's calls are followed through
the functions of its own file. Pairs accepted so far live in hot_path_baseline.txt;
being listed there does not mean a pair has been reviewed.

  check_hot_path.py [--src DIR] [--baseline FILE] [--write-baseline] [--list]
"""
from __future__ import annotations

import argparse
import os
import re
import sys
from pathlib import Path

SCAN_DIRS = ("core_s30", "game", "engine", "datacache", "vscript", "rtech", "materialsystem", "tier1", "pluginsystem")
SKIP_NAMES = ("_diag", "_dump", "_probe", "_probes")

EXPENSIVE = re.compile(
    r"\b(VirtualQuery|VirtualQueryEx|Mem_IsReadable|DTExtend_IsSafeToRead|IsBadReadPtr|IsBadWritePtr"
    r"|CreateFile[AW]?|fopen|fopen_s|_fsopen|ifstream|FindFirstFile[AW]?|GetFileAttributes(?:Ex)?[AW]?|FlushFileBuffers"
    r"|RtlCaptureStackBackTrace|CaptureStackBackTrace|LoadLibrary[AW]?|LoadLibraryEx[AW]?|GetProcAddress"
    r"|GetModuleHandle(?:Ex)?[AW]?|CreateToolhelp32Snapshot|Sleep|Module_FindPattern|S30Pattern_FindUnique)\b(?=\s*[(<\s])"
)
ROOT_NAME = re.compile(r"^(h_\w+|Hook_\w+|\w+_ValueProxy|\w+_SendProxy|\w+Proxy)$")
FUNC_HEAD = re.compile(r"^[A-Za-z_][\w:<>,\*&\s~\[\]\(\)]*?\b([A-Za-z_~][\w~]*(?:::[A-Za-z_~][\w~]*)*)\s*\([^;]*$")
CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
NOT_FUNCS = {"if", "for", "while", "switch", "return", "sizeof", "catch", "__except", "__try", "defined", "static_cast", "reinterpret_cast"}


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def functions(text: str) -> dict[str, str]:
    """Top-level bodies: a column-0 signature, then braces until they balance."""
    out: dict[str, str] = {}
    lines = text.split("\n")
    i = 0
    while i < len(lines):
        head = lines[i]
        match = FUNC_HEAD.match(head) if head and not head[0].isspace() and head[0] not in "#}{" else None
        if not match or match.group(1) in NOT_FUNCS:
            i += 1
            continue
        j = i
        while j < len(lines) and j < i + 8 and "{" not in lines[j] and ";" not in lines[j]:
            j += 1
        if j >= len(lines) or "{" not in lines[j]:
            i += 1
            continue
        depth = 0
        body: list[str] = []
        k = j
        while k < len(lines):
            depth += lines[k].count("{") - lines[k].count("}")
            body.append(lines[k])
            k += 1
            if depth <= 0:
                break
        name = match.group(1).split("::")[-1]
        out[name] = out.get(name, "") + "\n".join(body)
        i = k
    return out


def scan_file(path: Path) -> set[tuple[str, str]]:
    funcs = functions(strip_comments(path.read_text(errors="replace")))
    direct = {n: set(EXPENSIVE.findall(b)) for n, b in funcs.items()}
    calls = {n: {c for c in CALL.findall(b) if c in funcs and c != n} for n, b in funcs.items()}
    found: set[tuple[str, str]] = set()
    for root in funcs:
        if not ROOT_NAME.match(root):
            continue
        seen = {root}
        stack = [root]
        while stack:
            cur = stack.pop()
            for prim in direct.get(cur, ()):
                found.add((root, prim))
            for callee in calls.get(cur, ()):
                if callee not in seen:
                    seen.add(callee)
                    stack.append(callee)
    return found


def main() -> int:
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default=str(here.parent / "src"))
    ap.add_argument("--baseline", default=str(here / "hot_path_baseline.txt"))
    ap.add_argument("--write-baseline", action="store_true")
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()

    src = Path(args.src)
    rows: set[str] = set()
    for sub in SCAN_DIRS:
        for dirpath, _, names in os.walk(src / sub):
            for name in names:
                if not name.endswith(".cpp") or any(s in name for s in SKIP_NAMES):
                    continue
                path = Path(dirpath) / name
                rel = path.relative_to(src).as_posix()
                for root, prim in scan_file(path):
                    rows.add(f"{rel} {root} {prim}")

    if args.list:
        print("\n".join(sorted(rows)))
        return 0
    if args.write_baseline:
        Path(args.baseline).write_text("\n".join(sorted(rows)) + "\n", newline="\n")
        print(f"[check_hot_path] baseline written: {len(rows)} accepted pairs")
        return 0

    known = set()
    if os.path.exists(args.baseline):
        known = {l.strip() for l in open(args.baseline) if l.strip()}
    new = sorted(rows - known)
    if new:
        print("[check_hot_path] hook or send proxy reaches an expensive call:", file=sys.stderr)
        for row in new:
            print(f"  {row}", file=sys.stderr)
        print("Use a cached or O(1) check. If the path is cold, add the line to tools/hot_path_baseline.txt.", file=sys.stderr)
        return 1
    print(f"[check_hot_path] OK ({len(rows)} accepted pairs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
