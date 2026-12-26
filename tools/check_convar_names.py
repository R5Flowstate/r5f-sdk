#!/usr/bin/env python3
"""Duplicate ConVar/ConCommand name checker (per product).

Walks src/ (skipping thirdparty), parses ConVar/ConCommand declarations, and
exits 1 when the same wire name is declared more than once for one product.

Dual-body sources declare the same name once under #if defined(CLIENT_DLL) and
once under the matching #else; those are legal cross-product and must not fail.

Product membership comes from the generated Visual Studio projects when
--build-dir is given: a .cpp belongs to a product when a project that product
links compiles it. Headers, and any run without a build dir, fall back to the
tree's exclusive path layout below.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from collections import defaultdict
from pathlib import Path

# Match ConVar/ConCommand name("wire_name", ...) including multiline open paren.
DECL_RE = re.compile(
    r"\b(?:static\s+)?(?:ConVar|ConCommand)\s+\w+\s*\(\s*\"([^\"]+)\""
)

# Paths exclusive to one product (posix, under repo root). Prefix match.
CLIENT_ONLY_PREFIXES = (
    "src/game/client/",
    "src/engine/client/net_bridge",
    "src/windows/dlss",
    "src/windows/pso_cache",
    "src/windows/framegen",
    "src/codecs/miles/miles_banklist",
    "src/materialsystem/shader_teardown",
    "src/materialsystem/texture_stream_abort_free",
    "src/gameui/",
    "src/rtech/rui/",
    "src/slop/portal/client/",
    "src/slop/aimtrainer/client/",
)
SERVER_ONLY_PREFIXES = (
    "src/game/server/",
    "src/slop/vehicle_pack/",
    "src/slop/portal/server/",
    "src/slop/aimtrainer/server/",
    "src/slop/mapedit/server/",
)

# Product-gated TUs whose path is not under a client/server exclusive prefix.
CLIENT_ONLY_FILES = frozenset(
    {
        "src/core/detour_registry.cpp",
        "src/core/detour_validator.cpp",
        "src/core/init_client.cpp",
        "src/core/dllmain_client.cpp",
        "src/engine/client/bridge_connect_cmd.cpp",
        "src/engine/client/local_lobby.cpp",
        "src/engine/client/listen_host.cpp",
        "src/engine/client/lobby_modes.cpp",
        "src/engine/client/mod_manager.cpp",
        "src/engine/client/update_check.cpp",
        "src/engine/client/bridge_join_auth.cpp",
        "src/engine/client/discord_ipc.cpp",
        "src/engine/client/discord_presence.cpp",
        "src/engine/client/discord_rpc_wrapper.cpp",
        "src/engine/client/demo_record.cpp",
        "src/engine/client/demo_play.cpp",
        "src/engine/cmodel_surfdata.cpp",
        "src/engine/sys_integrity.cpp",
        "src/engine/stringtable_diag.cpp",
        "src/engine/skinnames_stub.cpp",
        "src/engine/mdl_precache_client_grow.cpp",
        "src/rtech/pak/pak_lobby_world.cpp",
        "src/slop/mapedit/client/mapedit_paks_cl.cpp",
        "src/rtech/pak/pak_census.cpp",
        "src/rtech/pak/ui_image_skip.cpp",
        "src/rtech/vfx_alias.cpp",
        "src/rtech/efct_child_link.cpp",
        "src/datacache/anim_desc.cpp",
        "src/datacache/studio_seqdesc.cpp",
        "src/ebisusdk/origin_offline.cpp",
        "src/ebisusdk/origin_igo.cpp",
    }
)

SERVER_ONLY_FILES = frozenset(
    {
        "src/core/init_server.cpp",
        "src/core/dllmain_server.cpp",
        "src/engine/server/demo_record_sv.cpp",
    }
)

# SendTable TUs that stay under game/shared/ but compile only into game_shared_static.
SERVER_ONLY_SHARED = frozenset(
    {
        "src/game/shared/dt_extend.cpp",
        "src/game/shared/dt_extend_diag.cpp",
        "src/game/shared/dt_extend_system14.cpp",
        "src/game/shared/player_extend_sidecar.cpp",
    }
)


def file_belongs_to_product(rel_posix: str, product: str) -> bool:
    """True if this source file can be compiled into the given product."""
    if rel_posix in CLIENT_ONLY_FILES or any(
        rel_posix.startswith(p) for p in CLIENT_ONLY_PREFIXES
    ):
        return product == "client"
    if rel_posix in SERVER_ONLY_FILES or any(
        rel_posix.startswith(p) for p in SERVER_ONLY_PREFIXES
    ):
        return product == "server"
    if rel_posix in SERVER_ONLY_SHARED:
        return product == "server"
    return True


def _eval_product_cond(cond: str, product: str) -> bool | None:
    """Return True/False for product gates, None if unrelated."""
    c = cond.strip()
    while c.startswith("(") and c.endswith(")"):
        depth = 0
        balanced = True
        for i, ch in enumerate(c):
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0 and i != len(c) - 1:
                    balanced = False
                    break
        if not balanced or depth != 0:
            break
        c = c[1:-1].strip()

    c = re.sub(r"\s+", " ", c)

    m = re.fullmatch(r"!?\s*defined\s*\(\s*CLIENT_DLL\s*\)", c)
    if m:
        want_client = not c.lstrip().startswith("!")
        return (product == "client") if want_client else (product == "server")

    m = re.fullmatch(r"!?\s*defined\s*\(\s*DEDICATED\s*\)", c)
    if m:
        want_dedi = not c.lstrip().startswith("!")
        return (product == "server") if want_dedi else (product == "client")

    bare = re.fullmatch(r"!?CLIENT_DLL", c)
    if bare:
        want_client = not c.startswith("!")
        return (product == "client") if want_client else (product == "server")

    bare = re.fullmatch(r"!?DEDICATED", c)
    if bare:
        want_dedi = not c.startswith("!")
        return (product == "server") if want_dedi else (product == "client")

    return None


def _strip_line_comment(line: str) -> str:
    """Remove // comments outside of string literals (best-effort)."""
    out = []
    i = 0
    in_str = False
    while i < len(line):
        ch = line[i]
        if in_str:
            out.append(ch)
            if ch == "\\" and i + 1 < len(line):
                out.append(line[i + 1])
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
            i += 1
            continue
        if ch == "/" and i + 1 < len(line) and line[i + 1] == "/":
            break
        out.append(ch)
        i += 1
    return "".join(out)


def scan_file(path: Path, product: str) -> list[tuple[str, int]]:
    """Return list of (wire_name, line_number) active for product."""
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        print(f"WARN: cannot read {path}: {exc}", file=sys.stderr)
        return []

    # Stack frames: product_gated, active, parent_active, took_arm.
    stack: list[dict] = []
    results: list[tuple[str, int]] = []
    in_block_comment = False
    pending = ""
    pending_start_line = 0

    def currently_active() -> bool:
        for frame in stack:
            if not frame["active"]:
                return False
        return True

    for lineno, raw in enumerate(text.splitlines(), start=1):
        line = raw

        if in_block_comment:
            end = line.find("*/")
            if end < 0:
                continue
            line = line[end + 2 :]
            in_block_comment = False

        cleaned_parts = []
        i = 0
        while i < len(line):
            start = line.find("/*", i)
            if start < 0:
                cleaned_parts.append(line[i:])
                break
            cleaned_parts.append(line[i:start])
            end = line.find("*/", start + 2)
            if end < 0:
                in_block_comment = True
                break
            i = end + 2
        line = "".join(cleaned_parts)

        stripped = line.lstrip()
        if stripped.startswith("#"):
            pending = ""
            dir_body = _strip_line_comment(stripped[1:]).strip()

            if dir_body.startswith("ifdef"):
                rest = dir_body[len("ifdef") :].strip()
                cond = f"defined({rest})"
                parent_active = currently_active()
                ev = _eval_product_cond(cond, product)
                if ev is None:
                    stack.append(
                        {
                            "product_gated": False,
                            "active": parent_active,
                            "parent_active": parent_active,
                            "took_arm": parent_active,
                        }
                    )
                else:
                    arm = parent_active and ev
                    stack.append(
                        {
                            "product_gated": True,
                            "active": arm,
                            "parent_active": parent_active,
                            "took_arm": arm,
                        }
                    )
                continue

            if dir_body.startswith("ifndef"):
                rest = dir_body[len("ifndef") :].strip()
                cond = f"!defined({rest})"
                parent_active = currently_active()
                ev = _eval_product_cond(cond, product)
                if ev is None:
                    stack.append(
                        {
                            "product_gated": False,
                            "active": parent_active,
                            "parent_active": parent_active,
                            "took_arm": parent_active,
                        }
                    )
                else:
                    arm = parent_active and ev
                    stack.append(
                        {
                            "product_gated": True,
                            "active": arm,
                            "parent_active": parent_active,
                            "took_arm": arm,
                        }
                    )
                continue

            if dir_body.startswith("if") and not dir_body.startswith("ifn"):
                # #if ... (not ifdef/ifndef; those handled above)
                cond = dir_body[len("if") :].strip()
                parent_active = currently_active()
                ev = _eval_product_cond(cond, product)
                if ev is None:
                    stack.append(
                        {
                            "product_gated": False,
                            "active": parent_active,
                            "parent_active": parent_active,
                            "took_arm": parent_active,
                        }
                    )
                else:
                    arm = parent_active and ev
                    stack.append(
                        {
                            "product_gated": True,
                            "active": arm,
                            "parent_active": parent_active,
                            "took_arm": arm,
                        }
                    )
                continue

            if dir_body.startswith("elif"):
                if not stack:
                    continue
                frame = stack[-1]
                cond = dir_body[len("elif") :].strip()
                if not frame["product_gated"]:
                    frame["active"] = frame["parent_active"]
                    continue
                if frame["took_arm"]:
                    frame["active"] = False
                else:
                    ev = _eval_product_cond(cond, product)
                    if ev is None:
                        frame["active"] = False
                    else:
                        arm = frame["parent_active"] and ev
                        frame["active"] = arm
                        if arm:
                            frame["took_arm"] = True
                continue

            if dir_body.startswith("else"):
                if not stack:
                    continue
                frame = stack[-1]
                if not frame["product_gated"]:
                    frame["active"] = frame["parent_active"]
                else:
                    if frame["took_arm"]:
                        frame["active"] = False
                    else:
                        frame["active"] = frame["parent_active"]
                        frame["took_arm"] = frame["active"]
                continue

            if dir_body.startswith("endif"):
                if stack:
                    stack.pop()
                continue

            continue

        code = _strip_line_comment(line)

        if not currently_active():
            pending = ""
            continue

        if pending:
            chunk = pending + " " + code.strip()
        else:
            chunk = code

        if not pending and "ConVar" not in chunk and "ConCommand" not in chunk:
            continue

        for m in DECL_RE.finditer(chunk):
            name = m.group(1)
            start_line = pending_start_line if pending else lineno
            results.append((name, start_line))

        if re.search(r"\b(?:static\s+)?(?:ConVar|ConCommand)\s+\w+\s*\(\s*$", chunk):
            if not pending:
                pending_start_line = lineno
            pending = chunk
            if len(pending) > 500:
                pending = ""
            continue

        if pending and '"' not in chunk:
            pending = chunk
            if len(pending) > 500:
                pending = ""
            continue

        pending = ""

    return results


_PROJ_SRC_RE = re.compile(r'<ClCompile Include="([^"]+)"')
_PROJ_REF_RE = re.compile(r'<ProjectReference Include="([^"]+)"')


def product_sources_from_build(build_dir: Path, root: Path, product: str) -> set[str] | None:
    """Repo-relative sources compiled into product, or None when the build dir has no projects."""
    projects: dict[str, tuple[list[str], list[str]]] = {}
    for proj in build_dir.rglob("*.vcxproj"):
        text = proj.read_text(encoding="utf-8", errors="replace")
        refs = [Path(r.replace("\\", "/")).stem for r in _PROJ_REF_RE.findall(text)]
        projects[proj.stem] = (_PROJ_SRC_RE.findall(text), refs)
    if product not in projects:
        return None

    seen: set[str] = set()
    stack = [product]
    while stack:
        name = stack.pop()
        if name in seen or name not in projects:
            continue
        seen.add(name)
        stack.extend(projects[name][1])

    root_resolved = root.resolve()
    out: set[str] = set()
    for name in seen:
        for src in projects[name][0]:
            try:
                out.add(Path(src).resolve().relative_to(root_resolved).as_posix())
            except ValueError:
                continue
    return out


def iter_source_files(src_root: Path):
    for dirpath, dirnames, filenames in os.walk(src_root):
        dirnames[:] = [
            d for d in dirnames if d != "thirdparty" and not d.startswith(".")
        ]
        for fn in filenames:
            if fn.endswith((".cpp", ".cc", ".cxx", ".h", ".hpp", ".inl", ".c")):
                yield Path(dirpath) / fn


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--product",
        required=True,
        choices=("client", "server"),
        help="Which product half to attribute dual-body declarations to",
    )
    ap.add_argument(
        "--root",
        default=None,
        help="Repository root (default: parent of tools/)",
    )
    ap.add_argument(
        "--build-dir",
        default=None,
        help="CMake build directory; product membership is read from its projects",
    )
    args = ap.parse_args()

    root = Path(args.root) if args.root else Path(__file__).resolve().parent.parent
    src_root = root / "src"
    if not src_root.is_dir():
        print(f"error: src/ not found under {root}", file=sys.stderr)
        return 2

    built = product_sources_from_build(Path(args.build_dir), root, args.product) if args.build_dir else None
    if args.build_dir and built is None:
        print(f"warning: no {args.product} project under {args.build_dir}; using path rules", file=sys.stderr)

    sites: dict[str, list[str]] = defaultdict(list)
    total = 0
    for path in iter_source_files(src_root):
        rel = path.relative_to(root).as_posix()
        if built is not None and path.suffix in (".cpp", ".cc", ".cxx", ".c"):
            if rel not in built:
                continue
        elif not file_belongs_to_product(rel, args.product):
            continue
        for name, lineno in scan_file(path, args.product):
            sites[name].append(f"{rel}:{lineno}")
            total += 1

    dups = {n: locs for n, locs in sites.items() if len(locs) > 1}
    if dups:
        print(
            f"error: {len(dups)} duplicate ConVar/ConCommand name(s) "
            f"for product={args.product}"
        )
        for name in sorted(dups):
            print(f"  {name}")
            for loc in dups[name]:
                print(f"    {loc}")
        return 1

    print(
        f"checked {total} declarations, {len(sites)} unique names "
        f"(product={args.product})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
