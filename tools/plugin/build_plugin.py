# Build a Cafe plugin from plugin.json + src/. Never runs author build scripts.
import argparse
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys

sys.dont_write_bytecode = True

from pathlib import Path

# python -I does not put this directory on sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))

from sign_plugin import (
    API_HEADER,
    NATIVE_MAX,
    StatementError,
    WASM_MAX,
    api_version,
    parse_json,
    validate_meta,
)

# sha256 of wasi-sdk-34.0-x86_64-windows.tar.gz from the wasi-sdk-34 release.
WASI_SDK_SHA256 = "cccb5c323a9b34f0349a9b09e8804a0a7632c68c3310f4b5f437ed57d7e71d8f"
WASI_SDK_VERSION = (
    "34.0\n"
    "wasi-libc: 2e6fb9d8ee0c\n"
    "llvm: 895aa2c896ad\n"
    "llvm-version: 23.1.0\n"
    "config: f992bcc08219"
)
WASI_TARBALL_NAME = "wasi-sdk-34.0-x86_64-windows.tar.gz"
SOURCE_MAX = 4 * 1024 * 1024
MAX_FILES = 512
PLUGIN_JSON_MAX = 4096
ALLOWED_EXT = {".c", ".cpp", ".h", ".hpp", ".inc", ".md", ".txt"}
COMPILE_EXT = {".c", ".cpp"}
SHOW_INCLUDES = "Note: including file:"
def vs_install():
    env = os.environ.get("CAFE_VS_ROOT")
    if env:
        return Path(env)
    vswhere = Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if vswhere.is_file():
        r = subprocess.run([str(vswhere), "-latest", "-products", "*", "-property", "installationPath"],
                           capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return Path(r.stdout.strip().splitlines()[0])
    return Path("__no_visual_studio__")


VS_ROOT = vs_install()
MSVC_ROOT = VS_ROOT / "VC" / "Tools" / "MSVC"
MSVC_IDE = VS_ROOT / "Common7" / "IDE"


def die(msg, code=1):
    print("error: " + msg, file=sys.stderr)
    raise SystemExit(code)


def warn(msg):
    print("Warning: " + msg, file=sys.stderr)


def read_capped(path, limit, what):
    p = Path(path)
    if not p.is_file():
        die("%s not found" % what)
    if p.stat().st_size > limit:
        die("%s exceeds %d bytes" % (what, limit))
    data = p.read_bytes()
    if len(data) > limit:
        die("%s exceeds %d bytes" % (what, limit))
    return data


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        while True:
            blob = fh.read(8 * 1024 * 1024)
            if not blob:
                break
            h.update(blob)
    return h.hexdigest()


def version_text(path):
    raw = read_capped(path, 4096, "toolchain VERSION")
    text = raw.decode("utf-8", "replace").replace("\r\n", "\n").replace("\r", "\n").strip()
    return text


def check_version_only(toolchain):
    toolchain = Path(toolchain)
    if not toolchain.is_dir():
        die("toolchain dir not found")
    ver = version_text(toolchain / "VERSION")
    if ver != WASI_SDK_VERSION:
        die("toolchain VERSION does not match wasi-sdk-34")
    return ver


def check_toolchain(toolchain):
    toolchain = Path(toolchain)
    ver = check_version_only(toolchain)
    tarball = toolchain.parent / WASI_TARBALL_NAME
    if tarball.is_file():
        digest = sha256_file(tarball)
        if digest != WASI_SDK_SHA256:
            die("wasi-sdk tarball sha256 mismatch")
    clang = toolchain / "bin" / "clang.exe"
    if not clang.is_file():
        clang = toolchain / "bin" / "clang"
    if not clang.is_file():
        die("clang not found in toolchain")
    sysroot = toolchain / "share" / "wasi-sysroot"
    if not sysroot.is_dir():
        die("toolchain sysroot not found")
    return clang, sysroot, ver.split("\n", 1)[0]


def valid_component(name):
    if not name or name in (".", "..") or name.startswith("."):
        return False
    if len(name) > 128:
        return False
    return re.fullmatch(r"[A-Za-z0-9_.+-]+", name) is not None


def is_reparse(path):
    try:
        st = os.lstat(path)
    except OSError:
        die("cannot stat %s" % path)
    attrs = getattr(st, "st_file_attributes", 0)
    if attrs & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        return True
    return stat.S_ISLNK(st.st_mode)


def note_file(files, total, nfiles, rel, size, path):
    nfiles += 1
    if nfiles > MAX_FILES:
        die("more than %d files" % MAX_FILES)
    if rel == "plugin.json" and size > PLUGIN_JSON_MAX:
        die("plugin.json exceeds 4096 bytes")
    if size > SOURCE_MAX or total > SOURCE_MAX - size:
        die("source exceeds 4 MiB")
    total += size
    files.append((rel, Path(path)))
    return total, nfiles


def collect_files(plugin):
    plugin = Path(plugin)
    if not plugin.is_dir():
        die("plugin dir not found")
    if is_reparse(plugin):
        die("refusing reparse point: %s" % plugin.name)
    files = []
    total = 0
    nfiles = 0
    saw_json = False
    saw_src = False
    try:
        entries = list(os.scandir(plugin))
    except OSError:
        die("cannot read plugin dir")
    for ent in entries:
        if is_reparse(ent.path):
            die("refusing reparse point: %s" % ent.name)
        if ent.name == "plugin.json":
            if not ent.is_file(follow_symlinks=False):
                die("plugin.json must be a file")
            saw_json = True
            size = ent.stat(follow_symlinks=False).st_size
            total, nfiles = note_file(files, total, nfiles, "plugin.json", size, ent.path)
            continue
        if ent.name == "src":
            if not ent.is_dir(follow_symlinks=False):
                die("src must be a directory")
            saw_src = True
            continue
        die("unexpected plugin entry: %s" % ent.name)
    if not saw_json:
        die("plugin.json missing")
    if not saw_src:
        die("src missing")
    src = plugin / "src"
    if is_reparse(src):
        die("refusing reparse point: src")
    dirs_seen = 1
    stack = [src]
    while stack:
        current = stack.pop()
        try:
            iterator = os.scandir(current)
        except OSError:
            die("cannot read directory")
        with iterator:
            for ent in iterator:
                if is_reparse(ent.path):
                    die("refusing reparse point: %s" % ent.name)
                if not valid_component(ent.name):
                    die("bad file name: %s" % ent.name)
                if ent.is_dir(follow_symlinks=False):
                    dirs_seen += 1
                    if dirs_seen > MAX_FILES:
                        die("more than %d directories" % MAX_FILES)
                    stack.append(Path(ent.path))
                    continue
                if not ent.is_file(follow_symlinks=False):
                    die("refusing non-regular file: %s" % ent.name)
                rel = Path(ent.path).relative_to(plugin).as_posix()
                for part in rel.split("/"):
                    if not valid_component(part):
                        die("bad path: %s" % rel)
                ext = Path(rel).suffix.lower()
                if ext not in ALLOWED_EXT:
                    die("disallowed file type: %s" % rel)
                size = ent.stat(follow_symlinks=False).st_size
                total, nfiles = note_file(files, total, nfiles, rel, size, ent.path)
    return files


def splice_lines(text):
    out = []
    i = 0
    n = len(text)
    while i < n:
        if text[i] == "\\" and i + 1 < n and text[i + 1] in "\r\n":
            i += 2
            if text[i - 1] == "\r" and i < n and text[i] == "\n":
                i += 1
            continue
        out.append(text[i])
        i += 1
    return "".join(out)


def token_start(text, i):
    if i == 0:
        return True
    prev = text[i - 1]
    return not (prev.isalnum() or prev == "_")


def try_raw_string(text, i):
    if not token_start(text, i):
        return None
    n = len(text)
    for pref in ("u8R\"", "UR\"", "uR\"", "LR\"", "R\""):
        if not text.startswith(pref, i):
            continue
        start = i + len(pref)
        j = start
        while j < n and (j - start) < 16 and text[j] not in " ()\\\t\v\f\r\n":
            j += 1
        if j >= n or text[j] != "(":
            return None
        delim = text[start:j]
        end_pat = ")" + delim + "\""
        found = text.find(end_pat, j + 1)
        if found < 0:
            return n
        return found + len(end_pat)
    return None


def try_quoted(text, i):
    if not token_start(text, i):
        return None
    n = len(text)
    for pref in ("u8", "u", "U", "L", ""):
        if pref and not text.startswith(pref, i):
            continue
        j = i + len(pref)
        if j >= n or text[j] not in "\"'":
            continue
        quote = text[j]
        j += 1
        while j < n:
            if text[j] == "\\":
                j += 2
                continue
            if text[j] == "\n":
                return j
            if text[j] == quote:
                return j + 1
            j += 1
        return n
    return None


def logical_source(text):
    """Comments and literals removed. Block comments do not keep their newlines."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        if text.startswith("//", i):
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            out.append(" ")
            continue
        if text.startswith("/*", i):
            i += 2
            while i + 1 < n and not text.startswith("*/", i):
                i += 1
            i = min(n, i + 2)
            out.append(" ")
            continue
        raw_end = try_raw_string(text, i)
        if raw_end is not None:
            i = raw_end
            out.append(" ")
            continue
        quoted = try_quoted(text, i)
        if quoted is not None:
            i = quoted
            out.append(" ")
            continue
        out.append(text[i])
        i += 1
    return "".join(out)


def is_abs_include(path):
    if path == "" or path.startswith("/") or path.startswith("\\"):
        return True
    if len(path) >= 2 and path[0].isalpha() and path[1] == ":":
        return True
    return False


def skip_ws_comments(text, i):
    n = len(text)
    while i < n:
        if text[i] in " \t\r":
            i += 1
            continue
        if text.startswith("//", i):
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        if text.startswith("/*", i):
            i += 2
            while i + 1 < n and not text.startswith("*/", i):
                i += 1
            i = min(n, i + 2)
            continue
        break
    return i


def check_include_path(inc, name):
    parts = re.split(r"[\\/]", inc)
    if is_abs_include(inc) or ".." in parts:
        die("forbidden #include \"%s\" in %s" % (inc, name))


def scan_directive(text, i, name):
    n = len(text)
    i = skip_ws_comments(text, i + 1)
    if i >= n or text[i] == "\n" or not (text[i].isalpha() or text[i] == "_"):
        return i
    start = i
    while i < n and (text[i].isalnum() or text[i] == "_"):
        i += 1
    word = text[start:i]
    if word == "embed":
        die("forbidden #embed in %s" % name)
    if word != "include":
        return i
    i = skip_ws_comments(text, i)
    if i >= n or text[i] not in "<\"":
        die("computed #include in %s" % name)
    endq = ">" if text[i] == "<" else "\""
    i += 1
    body = []
    while i < n and text[i] != endq and text[i] != "\n":
        body.append(text[i])
        i += 1
    if i >= n or text[i] != endq:
        die("bad #include in %s" % name)
    check_include_path("".join(body), name)
    return i + 1


def scan_directives(text, name):
    i = 0
    n = len(text)
    line_start = True
    while i < n:
        c = text[i]
        if c in " \t\r":
            i += 1
            continue
        if c == "\n":
            i += 1
            line_start = True
            continue
        if text.startswith("//", i):
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        if text.startswith("/*", i):
            i += 2
            while i + 1 < n and not text.startswith("*/", i):
                i += 1
            i = min(n, i + 2)
            continue
        if line_start and c == "#":
            i = scan_directive(text, i, name)
            line_start = False
            continue
        line_start = False
        raw_end = try_raw_string(text, i)
        if raw_end is not None:
            i = raw_end
            continue
        quoted = try_quoted(text, i)
        if quoted is not None:
            i = quoted
            continue
        i += 1


def scan_text(text, name):
    if len(text) > SOURCE_MAX:
        die("source exceeds 4 MiB")
    spliced = splice_lines(text)
    if ".incbin" in spliced:
        die("forbidden .incbin in %s" % name)
    if "#embed" in spliced:
        die("forbidden #embed in %s" % name)
    if "__asm" in spliced:
        die("forbidden __asm in %s" % name)
    if re.search(r"\basm\s*\(", spliced) or re.search(r"\basm\s+volatile\b", spliced):
        die("forbidden asm in %s" % name)
    scan_directives(spliced, name)


def scan_source(path):
    data = Path(path).read_bytes()
    if len(data) > SOURCE_MAX:
        die("source exceeds 4 MiB")
    scan_text(data.decode("latin1"), Path(path).name)


def file_has_include(path):
    data = Path(path).read_bytes()
    if len(data) > SOURCE_MAX:
        return True
    text = logical_source(splice_lines(data.decode("latin1")))
    return re.search(r"(?m)^[ \t]*#[ \t]*include\b", text) is not None


def source_manifest(files):
    acc = hashlib.sha256()
    for rel, path in sorted(files, key=lambda item: item[0]):
        try:
            rel.encode("ascii")
        except UnicodeEncodeError:
            die("non-ascii path: %s" % rel)
        data = path.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        acc.update(rel.encode("ascii"))
        acc.update(b"\0")
        acc.update(str(len(data)).encode("ascii"))
        acc.update(b"\0")
        acc.update(digest.encode("ascii"))
        acc.update(b"\n")
    return acc.hexdigest()


def run_cmd(cmd, env=None, cwd=None):
    try:
        proc = subprocess.run(
            cmd,
            env=env,
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=180,
        )
    except subprocess.TimeoutExpired:
        die("command timed out: %s" % cmd[0])
    text = proc.stdout.decode("utf-8", "replace")
    if proc.returncode != 0:
        sys.stderr.write(text)
        die("command failed (%d): %s" % (proc.returncode, Path(cmd[0]).name))
    return text


def split_dep_rule(text):
    i = 0
    while True:
        j = text.find(":", i)
        if j < 0:
            die("depfile has no rule separator")
        nxt = text[j + 1] if j + 1 < len(text) else ""
        prev = text[j - 1] if j > 0 else ""
        if prev.isalpha() and nxt in "/\\":
            i = j + 1
            continue
        return text[j + 1:]


def is_within(path, root):
    try:
        rp = os.path.normcase(os.path.normpath(os.path.abspath(path)))
        rr = os.path.normcase(os.path.normpath(os.path.abspath(root)))
    except (OSError, ValueError):
        return False
    if rp == rr:
        return True
    if not rr.endswith(os.sep):
        rr += os.sep
    return rp.startswith(rr)


def check_depfile(dep_path, src, include_dir, sysroot, clang_include):
    raw = read_capped(dep_path, 1024 * 1024, "depfile")
    text = raw.decode("utf-8", "replace").replace("\\\r\n", " ").replace("\\\n", " ")
    # clang escapes spaces and # inside a path with a backslash.
    deps = [d.replace("\\ ", " ").replace("\\#", "#") for d in re.split(r"(?<!\\)\s+", split_dep_rule(text)) if d]
    if not deps:
        die("depfile listed no files")
    # stddef.h is in the compiler resource dir; the sysroot includes it.
    roots = (src, include_dir, sysroot, clang_include)
    for dep in deps:
        candidate = Path(dep)
        if not candidate.is_file():
            alt = Path(dep.replace("\\", "/"))
            if alt.is_file():
                candidate = alt
            else:
                die("dependency does not exist: %s" % dep)
        if not any(is_within(candidate, root) for root in roots):
            die("dependency outside src, cafe header, and sysroot: %s" % candidate)


def forms(path):
    text = str(path)
    found = []
    for item in (text, text.replace("\\", "/"), text.replace("/", "\\")):
        if item not in found:
            found.append(item)
    return found


def fwd(path):
    return str(path).replace("\\", "/")


def obj_stem(rel):
    suffix = Path(rel).suffix
    stem = rel[:-len(suffix)] if suffix else rel
    return stem.replace("/", "__")


def prefix_maps(src, include_dir):
    flags = []
    for root in (src, include_dir):
        for form in forms(root):
            flags.append("-ffile-prefix-map=%s=/plugin" % form)
            flags.append("-fdebug-prefix-map=%s=/plugin" % form)
    return flags


def run_checker(kind, artifact):
    name = "wasm_check.py" if kind == "wasm" else "pe_check.py"
    script = Path(__file__).resolve().parent / name
    proc = subprocess.run(
        [sys.executable, "-I", str(script), str(artifact)],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=60,
    )
    text = proc.stdout.decode("utf-8", "replace")
    sys.stdout.write(text)
    if proc.returncode != 0:
        die("%s failed" % name)


def hash_artifact(path, limit):
    try:
        size = Path(path).stat().st_size
    except OSError:
        die("artifact not found")
    if size < 1 or size > limit:
        die("artifact is %d bytes; cap is %d" % (size, limit))
    digest = hashlib.sha256()
    left = size
    with open(path, "rb") as fh:
        while left:
            blob = fh.read(min(1024 * 1024, left))
            if not blob:
                die("artifact changed while hashing")
            digest.update(blob)
            left -= len(blob)
    return digest.hexdigest(), size


def audit_includes(text, roots, base=None):
    live = []
    for root in roots:
        if root is not None and Path(root).is_dir():
            live.append(root)
    if len(live) < 3:
        die("include audit is missing a root")
    saw = False
    for line in text.splitlines():
        idx = line.find(SHOW_INCLUDES)
        if idx < 0:
            continue
        saw = True
        inc = line[idx + len(SHOW_INCLUDES):].strip().strip('"')
        if base is not None and inc and not os.path.isabs(inc):
            inc = os.path.join(str(base), inc)
        if not inc or not any(is_within(inc, root) for root in live):
            die("include outside src, cafe header, and system include: %s" % inc)
    return saw


def trim_flags(root):
    base = str(Path(root).resolve())
    forms = []
    for item in (base, base + "\\", base.replace("\\", "/"), base.replace("\\", "/") + "/"):
        if item not in forms:
            forms.append(item)
    return ["/d1trimfile:" + item for item in forms]


def stage_work(files, out):
    work = out / "work"
    if work.exists():
        shutil.rmtree(work)
    (work / "src").mkdir(parents=True)
    (work / "include").mkdir()
    for rel, path in files:
        if not rel.startswith("src/"):
            continue
        dest = work / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, dest)
    shutil.copyfile(API_HEADER, work / "include" / "cafe_plugin.h")
    cpp_header = Path(API_HEADER).parent / "cafe_plugin.hpp"
    if cpp_header.is_file():
        shutil.copyfile(cpp_header, work / "include" / "cafe_plugin.hpp")
    shutil.copyfile(Path(__file__).resolve().parent / "cafe_crt.c", work / "cafe_crt.c")
    return work


def write_record(out, meta, tier, source_hash, artifact, toolchain, flags):
    limit = WASM_MAX if tier == "wasm" else NATIVE_MAX
    digest, size = hash_artifact(artifact, limit)
    record = {
        "id": meta["id"],
        "version": meta["version"],
        "tier": tier,
        "source_sha256": source_hash,
        "artifact_sha256": digest,
        "artifact_size": size,
        "toolchain": toolchain,
        "flags": flags,
    }
    data = json.dumps(record, indent=2, ensure_ascii=True).encode("ascii") + b"\n"
    (out / "build.json").write_bytes(data)
    print("built %s %s %s" % (tier, meta["id"], meta["version"]))
    print("artifact %s %d" % (record["artifact_sha256"], record["artifact_size"]))
    print("source %s" % source_hash)
    return record


def build_wasm(plugin, files, meta, toolchain, out, source_hash):
    clang, sysroot, ver = check_toolchain(toolchain)
    src = Path(plugin) / "src"
    include_dir = out / "include"
    obj_dir = out / "obj"
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    include_dir.mkdir(parents=True, exist_ok=True)
    obj_dir.mkdir(parents=True)
    shutil.copyfile(API_HEADER, include_dir / "cafe_plugin.h")
    cpp_header = Path(API_HEADER).parent / "cafe_plugin.hpp"
    if cpp_header.is_file():
        shutil.copyfile(cpp_header, include_dir / "cafe_plugin.hpp")
    units = [(rel, path) for rel, path in files if path.suffix.lower() in COMPILE_EXT]
    if not units:
        die("no .c or .cpp sources")
    units.sort(key=lambda item: item[0])
    sysroot_flag = "--sysroot=" + fwd(sysroot)
    # This clang accepts -mexec-model only when linking; it selects crt1-reactor.o.
    common = [
        str(clang),
        "--target=wasm32-wasip1",
        sysroot_flag,
        "-O2",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-ident",
        "-frandom-seed=cafe-plugin",
        "-fdebug-compilation-dir=/plugin",
    ]
    common.extend(prefix_maps(src, include_dir))
    common.extend(["-I", fwd(src), "-I", fwd(include_dir)])
    objs = []
    for rel, path in units:
        stem = obj_stem(rel)
        obj = obj_dir / (stem + ".o")
        dep = obj_dir / (stem + ".d")
        std = ["-std=c++17"] if path.suffix.lower() == ".cpp" else []
        cmd = common + std + ["-MD", "-MF", fwd(dep), "-c", fwd(path), "-o", fwd(obj)]
        run_cmd(cmd)
        check_depfile(dep, src, include_dir, sysroot, Path(toolchain) / "lib" / "clang")
        objs.append(fwd(obj))
    artifact = out / "plugin.wasm"
    link = [
        str(clang),
        "--target=wasm32-wasip1",
        sysroot_flag,
        "-mexec-model=reactor",
        "-Wl,--no-entry",
        "-Wl,--strip-all",
        "-Wl,--max-memory=67108864",
        "-Wl,--export-memory",
        "-o",
        fwd(artifact),
    ] + objs
    run_cmd(link)
    stale = out / "plugin.dll"
    if stale.exists():
        stale.unlink()
    flags = [
        "--target=wasm32-wasip1",
        "-mexec-model=reactor",
        "-O2",
        "-fno-exceptions",
        "-fno-rtti",
        "-ffile-prefix-map=<src>=/plugin",
        "-fdebug-prefix-map=<src>=/plugin",
        "-Wl,--no-entry",
        "-Wl,--strip-all",
        "-Wl,--max-memory=67108864",
        "-Wl,--export-memory",
    ]
    write_record(out, meta, "wasm", source_hash, artifact, "wasi-sdk-34 " + ver, flags)
    run_checker("wasm", artifact)


def find_msvc():
    if not MSVC_ROOT.is_dir():
        return None
    found = []
    for toolset in MSVC_ROOT.iterdir():
        cl = toolset / "bin" / "Hostx64" / "x64" / "cl.exe"
        link = toolset / "bin" / "Hostx64" / "x64" / "link.exe"
        if cl.is_file() and link.is_file() and (toolset / "include").is_dir():
            found.append(toolset)
    if not found:
        return None

    def key(path):
        parts = []
        for piece in path.name.split("."):
            parts.append(int(piece) if piece.isdigit() else 0)
        return parts

    found.sort(key=key)
    return found[-1]


def windows_ucrt():
    kits = Path("C:/Program Files (x86)/Windows Kits/10/Include")
    if not kits.is_dir():
        return None
    found = []
    for ver in kits.iterdir():
        if (ver / "ucrt" / "stddef.h").is_file():
            found.append(ver)
    if not found:
        return None

    def key(path):
        parts = []
        for piece in path.name.split("."):
            parts.append(int(piece) if piece.isdigit() else 0)
        return parts

    found.sort(key=key)
    return found[-1] / "ucrt"


def msvc_env(toolset):
    bindir = toolset / "bin" / "Hostx64" / "x64"
    env = os.environ.copy()
    for key in ("CL", "_CL_", "LINK", "_LINK_"):
        env.pop(key, None)
    includes = [str(toolset / "include")]
    ucrt = windows_ucrt()
    if ucrt is not None:
        includes.append(str(ucrt))
    env["INCLUDE"] = os.pathsep.join(includes)
    env["LIB"] = ""
    env["VSLANG"] = "1033"
    prefix = [str(bindir)]
    if MSVC_IDE.is_dir():
        prefix.append(str(MSVC_IDE))
    env["PATH"] = os.pathsep.join(prefix + [env.get("PATH", "")])
    return env, bindir / "cl.exe", bindir / "link.exe"


def build_native(plugin, files, meta, out, source_hash):
    toolset = find_msvc()
    if toolset is None:
        warn("MSVC cl.exe was not found (set CAFE_VS_ROOT to the Visual Studio install)")
        raise SystemExit(2)
    env, cl, link = msvc_env(toolset)
    ucrt = windows_ucrt()
    work = stage_work(files, out)
    obj_dir = out / "obj"
    if obj_dir.exists():
        shutil.rmtree(obj_dir)
    obj_dir.mkdir(parents=True)
    units = [rel for rel, path in files if path.suffix.lower() in COMPILE_EXT]
    if not units:
        die("no .c or .cpp sources")
    units.sort()
    units.append("cafe_crt.c")
    compile_flags = [
        "/nologo",
        "/c",
        "/O2",
        "/GS-",
        "/Gs999999",
        "/Zl",
        "/Gy",
        "/Brepro",
        "/D_NO_CRT_STDIO_INLINE",
        "/showIncludes",
        "/Isrc",
        "/Iinclude",
    ]
    compile_flags.extend(trim_flags(work))
    roots = [work / "src", work / "include", toolset / "include", ucrt]
    objs = []
    reported = False
    for rel in units:
        obj = obj_dir / (obj_stem(rel) + ".obj")
        suffix = Path(rel).suffix.lower()
        lang = ["/TP", "/std:c++17", "/GR-", "/EHs-c-"] if suffix == ".cpp" else ["/TC"]
        cmd = [str(cl)] + compile_flags + lang + ["/Fo" + str(obj), rel.replace("\\", "/")]
        text = run_cmd(cmd, env=env, cwd=work)
        if audit_includes(text, roots, work):
            reported = True
        elif file_has_include(work / rel):
            die("compiler did not report includes for %s" % rel)
        objs.append(str(obj))
    if not reported:
        die("compiler did not report includes")
    artifact = out / "plugin.dll"
    link_cmd = [
        str(link),
        "/nologo",
        "/DLL",
        "/NOENTRY",
        "/NODEFAULTLIB",
        "/Brepro",
        "/OPT:REF",
        "/INCREMENTAL:NO",
        "/MACHINE:X64",
        "/OUT:" + str(artifact),
    ] + objs
    run_cmd(link_cmd, env=env)
    stale = out / "plugin.wasm"
    if stale.exists():
        stale.unlink()
    flags = [
        "/c",
        "/O2",
        "/GS-",
        "/Gs999999",
        "/Zl",
        "/Gy",
        "/Brepro",
        "/D_NO_CRT_STDIO_INLINE",
        "/showIncludes",
        "/d1trimfile=<work>",
        "/DLL",
        "/NOENTRY",
        "/NODEFAULTLIB",
        "/Brepro",
        "/OPT:REF",
        "/MACHINE:X64",
    ]
    write_record(out, meta, "native", source_hash, artifact, "msvc " + toolset.name, flags)
    run_checker("native", artifact)


def main(argv):
    parser = argparse.ArgumentParser(description="Build a Cafe plugin")
    parser.add_argument("plugin")
    parser.add_argument("--toolchain", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--tier", choices=("wasm", "native"))
    args = parser.parse_args(argv)
    plugin = Path(args.plugin).resolve()
    out = Path(args.out).resolve()
    if out == plugin or plugin in out.parents:
        die("out dir must not be inside the plugin dir")
    if not API_HEADER.is_file():
        die("cafe_plugin.h not found")
    files = collect_files(plugin)
    for rel, path in files:
        if rel != "plugin.json" and path.suffix.lower() in ALLOWED_EXT:
            scan_source(path)
    raw = read_capped(plugin / "plugin.json", PLUGIN_JSON_MAX, "plugin.json")
    try:
        meta = validate_meta(parse_json(raw, "plugin.json"), api_version())
    except StatementError as exc:
        die(str(exc))
    tier = args.tier or meta["tier"]
    check_version_only(args.toolchain)
    source_hash = source_manifest(files)
    out.mkdir(parents=True, exist_ok=True)
    if tier == "wasm":
        build_wasm(plugin, files, meta, args.toolchain, out, source_hash)
    elif tier == "native":
        build_native(plugin, files, meta, out, source_hash)
    else:
        die("unknown tier")
    # The dev folder loads plugin.json next to the artifact.
    if tier == meta["tier"]:
        (out / "plugin.json").write_bytes(raw)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
