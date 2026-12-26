"""Validate an engine mod package.

Usage: python -I check.py <mod folder or engine package folder> [--json]
"""
import hashlib
import json
import os
import re
import stat
import struct
import sys
from pathlib import Path

MAX_BYTES = 64 * 1024 * 1024
MAX_JSON = 8192
MAX_BUILDS = 16
MAX_EXTRA = 16
ID_RE = re.compile(r"^(?=.*__)[a-z0-9_]{3,32}$")
VER_RE = re.compile(r"^[0-9]{1,6}\.[0-9]{1,6}\.[0-9]{1,6}$")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
FILE_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}\.dll$")


def is_reparse(path):
    try:
        st = os.lstat(path)
    except OSError:
        return False
    attrs = getattr(st, "st_file_attributes", 0)
    return bool(attrs & stat.FILE_ATTRIBUTE_REPARSE_POINT) or stat.S_ISLNK(st.st_mode)


def pe_check(data, want_export):
    if len(data) < 0x40 or data[:2] != b"MZ":
        return "not a PE image"
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew < 0x40 or e_lfanew + 24 > len(data):
        return "bad PE header"
    if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        return "bad PE signature"
    machine, nsec, ts, _, _, opt_size, chars = struct.unpack_from("<HHIIIHH", data, e_lfanew + 4)
    if machine != 0x8664:
        return "not x64"
    if not (chars & 0x2000):
        return "not a DLL"
    if nsec == 0 or nsec > 96:
        return "bad section count"
    opt_off = e_lfanew + 24
    if opt_size < 240 or opt_off + opt_size > len(data):
        return "bad optional header"
    if struct.unpack_from("<H", data, opt_off)[0] != 0x20B:
        return "not PE32+"
    size_of_image = struct.unpack_from("<I", data, opt_off + 56)[0]
    if size_of_image < 0x40 or size_of_image > 256 * 1024 * 1024:
        return "bad image size"
    ndirs = struct.unpack_from("<I", data, opt_off + 108)[0]
    if ndirs <= 0:
        return "no data directories"
    sec_off = opt_off + opt_size
    if sec_off + nsec * 40 > len(data):
        return "bad section table"
    sections = []
    for i in range(nsec):
        s = sec_off + i * 40
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, s + 8)
        schar = struct.unpack_from("<I", data, s + 36)[0]
        if (schar & 0x80000000) and (schar & 0x20000000):
            return "writable and executable section"
        sections.append((vaddr, max(vsize, rawsize), rawptr, rawsize))
    exp_rva, exp_size = struct.unpack_from("<II", data, opt_off + 112)
    if exp_rva == 0 or exp_size < 40:
        return "no export table"

    def rva_off(rva):
        for vaddr, span, rawptr, rawsize in sections:
            if vaddr <= rva < vaddr + span:
                d = rva - vaddr
                if d >= rawsize:
                    return None
                off = rawptr + d
                if off >= len(data):
                    return None
                return off
        return None

    off = rva_off(exp_rva)
    if off is None or off + 40 > len(data):
        return "bad export table"
    (_, _, _, _, _, _, nfuncs, nnames, a_funcs, a_names, a_ords) = struct.unpack_from("<IIHHIIIIIII", data, off)
    if nnames != 1 or nfuncs < 1:
        return "must export only %s" % want_export
    no = rva_off(a_names)
    oo = rva_off(a_ords)
    fo = rva_off(a_funcs)
    if no is None or no + 4 > len(data) or oo is None or oo + 2 > len(data) or fo is None or fo + 4 > len(data):
        return "bad export table"
    name_rva = struct.unpack_from("<I", data, no)[0]
    name_off = rva_off(name_rva)
    if name_off is None:
        return "bad export name"
    end = data.find(b"\0", name_off, min(len(data), name_off + 128))
    if end < 0:
        return "bad export name"
    if data[name_off:end] != want_export.encode("ascii"):
        return "export is not %s" % want_export
    ordv = struct.unpack_from("<H", data, oo)[0]
    if ordv >= nfuncs:
        return "bad export ordinal"
    frva = struct.unpack_from("<I", data, fo + ordv * 4)[0]
    if frva == 0 or (exp_rva <= frva < exp_rva + exp_size):
        return "bad export function offset"
    return None


def check_package(folder):
    errors = []
    folder = Path(folder)
    if not folder.is_dir():
        return ["not a folder: %s" % folder]
    if is_reparse(folder):
        return ["engine package folder is a reparse point"]
    man_path = folder / "engine.json"
    if not man_path.is_file() or is_reparse(man_path):
        return ["engine.json missing"]
    if man_path.stat().st_size > MAX_JSON:
        return ["engine.json exceeds %d bytes" % MAX_JSON]
    try:
        man = json.loads(man_path.read_bytes().decode("utf-8"))
    except (ValueError, UnicodeDecodeError) as e:
        return ["engine.json is not valid JSON: %s" % e]
    if not isinstance(man, dict):
        return ["engine.json must be an object"]
    if set(man.keys()) - {"id", "version", "api", "products", "extra"}:
        errors.append("engine.json has unknown keys")
    mid = man.get("id")
    if not isinstance(mid, str) or not ID_RE.match(mid) or folder.name != mid:
        errors.append("id must match the folder name and [a-z0-9_]{3,32}")
    ver = man.get("version")
    if not isinstance(ver, str) or not VER_RE.match(ver):
        errors.append("version must be MAJOR.MINOR.PATCH")
    if man.get("api") != 1 or isinstance(man.get("api"), bool):
        errors.append("api must be 1")
    products = man.get("products")
    if not isinstance(products, dict) or set(products.keys()) - {"client", "server"}:
        errors.append("products must be an object with client and/or server")
        products = {}
    if not products:
        errors.append("products lists no product")
    listed = {}
    for pname in ("client", "server"):
        if pname not in products:
            continue
        p = products[pname]
        if not isinstance(p, dict) or set(p.keys()) != {"file", "sha256", "size", "builds"}:
            errors.append("%s must have file, sha256, size, builds" % pname)
            continue
        f = p["file"]
        if not isinstance(f, str) or not FILE_RE.match(f):
            errors.append("%s.file must be a .dll file name in the package folder" % pname)
            continue
        if not isinstance(p["sha256"], str) or not SHA_RE.match(p["sha256"]):
            errors.append("%s.sha256 must be 64 lowercase hex characters" % pname)
        if not isinstance(p["size"], int) or isinstance(p["size"], bool) or p["size"] < 1 or p["size"] > MAX_BYTES:
            errors.append("%s.size must be 1..%d" % (pname, MAX_BYTES))
        builds = p["builds"]
        if not isinstance(builds, list) or not (1 <= len(builds) <= MAX_BUILDS) or any(
                not isinstance(b, int) or isinstance(b, bool) or not (0 <= b <= 0xFFFFFFFF) for b in builds):
            errors.append("%s.builds must be 1..%d host timestamps" % (pname, MAX_BUILDS))
        listed[f.lower()] = (pname, p)
    extras = man.get("extra", [])
    if not isinstance(extras, list) or len(extras) > MAX_EXTRA:
        errors.append("extra must be a list of at most %d DLLs" % MAX_EXTRA)
        extras = []
    for i, x in enumerate(extras):
        if not isinstance(x, dict) or set(x.keys()) != {"file", "sha256", "size"}:
            errors.append("extra[%d] must have file, sha256, size" % i)
            continue
        f = x["file"]
        if not isinstance(f, str) or not FILE_RE.match(f):
            errors.append("extra[%d].file must be a .dll file name" % i)
            continue
        if f.lower() in listed:
            errors.append("extra file duplicates a product file: %s" % f)
        listed[f.lower()] = ("extra", x)
        if not isinstance(x["sha256"], str) or not SHA_RE.match(x["sha256"]):
            errors.append("extra[%d].sha256 is invalid" % i)
        if not isinstance(x["size"], int) or isinstance(x["size"], bool) or x["size"] < 1 or x["size"] > MAX_BYTES:
            errors.append("extra[%d].size is invalid" % i)
    src = folder / "src"
    if not src.is_dir() or is_reparse(src):
        errors.append("src/ is required")
    else:
        if not any(p.is_file() for p in src.rglob("*")):
            errors.append("src/ is empty")
    if errors:
        return errors
    for p in folder.iterdir():
        rel = p.name
        if rel == "engine.json" or rel.lower() == "src":
            continue
        if p.is_dir():
            errors.append("unexpected folder in engine package: %s" % rel)
            continue
        if is_reparse(p):
            errors.append("reparse point in engine package: %s" % rel)
            continue
        low = rel.lower()
        if low in listed:
            continue
        if low.endswith(".pdb"):
            stem = low[:-4]
            if any(k[:-4] == stem for k in listed):
                continue
        errors.append("unexpected file in engine package: %s" % rel)
    for lowname, (kind, item) in listed.items():
        f = item["file"]
        path = folder / f
        if not path.is_file() or is_reparse(path):
            errors.append("missing DLL: %s" % f)
            continue
        size = path.stat().st_size
        if size != item["size"]:
            errors.append("%s size %d does not match engine.json %d" % (f, size, item["size"]))
        if size > MAX_BYTES:
            errors.append("%s exceeds %d bytes" % (f, MAX_BYTES))
        data = path.read_bytes()
        sha = hashlib.sha256(data).hexdigest()
        if sha != item["sha256"]:
            errors.append("%s sha256 does not match engine.json" % f)
        if kind == "client" or kind == "server":
            err = pe_check(data, "FlowstateEngine_Init")
            if err:
                errors.append("%s: %s" % (f, err))
    return errors


def check_mod(mod_root):
    mod_root = Path(mod_root)
    eng = mod_root / "engine"
    if not eng.is_dir():
        return ["engine/ not found"]
    if is_reparse(eng):
        return ["engine/ is a reparse point"]
    errors = []
    seen = 0
    for child in sorted(eng.iterdir()):
        if not child.is_dir():
            errors.append("engine/ holds package folders only: %s" % child.name)
            continue
        if seen >= 64:
            errors.append("more than 64 engine packages")
            break
        seen += 1
        errors.extend("engine/%s: %s" % (child.name, e) for e in check_package(child))
    if seen == 0:
        errors.append("engine/ holds no package")
    return errors


def main(argv):
    args = argv[1:]
    as_json = "--json" in args
    args = [a for a in args if a != "--json"]
    if len(args) != 1:
        print("usage: check.py <mod folder or engine package folder> [--json]", file=sys.stderr)
        return 2
    target = Path(args[0]).resolve()
    errors = check_mod(target) if (target / "engine").is_dir() else check_package(target)
    if as_json:
        print(json.dumps({"ok": not errors, "errors": errors}, ensure_ascii=True))
    elif errors:
        for e in errors:
            print("error: " + e)
    else:
        print("OK  " + str(target))
    return 0 if not errors else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
