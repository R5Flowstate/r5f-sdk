# Wasm binary check for Cafe plugins. No third-party deps.
import re
import sys
from pathlib import Path

WASM_MAX = 8 * 1024 * 1024
# 64 KiB pages. 1024 pages is the 64 MiB link cap.
MEMORY_MAX_PAGES = 1024
HEADER = Path(__file__).resolve().parents[2] / "src" / "public" / "cafe_plugin" / "cafe_plugin.h"
I32 = 0x7F
I64 = 0x7E
F32 = 0x7D
F64 = 0x7C
NUMTYPES = {I32, I64, F32, F64}
# DataCount (12) is specified before Code (10).
SECTION_RANK = {
    1: 1,
    2: 2,
    3: 3,
    4: 4,
    5: 5,
    6: 6,
    7: 7,
    9: 8,
    12: 9,
    10: 10,
    11: 11,
}
SIG_CHAR = {"i": I32, "f": F32, "F": F64, "*": I32, "~": I32}
WASI_TYPES = {
    "fd_write": ((I32, I32, I32, I32), (I32,)),
    "clock_time_get": ((I32, I64, I32), (I32,)),
    "random_get": ((I32, I32), (I32,)),
    "proc_exit": ((I32,), ()),
    "environ_sizes_get": ((I32, I32), (I32,)),
    "environ_get": ((I32, I32), (I32,)),
    "args_sizes_get": ((I32, I32), (I32,)),
    "args_get": ((I32, I32), (I32,)),
    "fd_close": ((I32,), (I32,)),
    "fd_seek": ((I32, I64, I32, I32), (I32,)),
    "fd_fdstat_get": ((I32, I32), (I32,)),
}
INIT_SIG = ((), (I32,))


class WasmError(Exception):
    pass


def macro_body(text, name):
    lines = []
    started = False
    needle = name + "(X)"
    for line in text.splitlines():
        if not started:
            if needle in line:
                started = True
            continue
        lines.append(line)
        if not line.rstrip().endswith("\\"):
            break
    if not lines:
        raise WasmError("could not parse %s" % name)
    return "\n".join(lines)


def parse_sig(sig):
    if len(sig) > 64 or sig.count(")") != 1 or not sig.startswith("("):
        raise WasmError("bad wasm signature")
    params, ret = sig[1:].split(")", 1)

    def conv(chars):
        out = []
        for ch in chars:
            if ch not in SIG_CHAR:
                raise WasmError("bad wasm signature")
            out.append(SIG_CHAR[ch])
        return tuple(out)

    return conv(params), conv(ret)


def host_func_types(text):
    found = {}
    for line in macro_body(text, "CAFE_HOST_FUNCS").splitlines():
        match = re.search(
            r'\bX\s*\(\s*[^,]+,\s*([A-Za-z_][A-Za-z0-9_]*)\s*,.*"([^"]+)"\s*\)',
            line,
        )
        if not match:
            continue
        found[match.group(1)] = parse_sig(match.group(2))
    if len(found) < 10:
        raise WasmError("could not parse CAFE_HOST_FUNCS")
    return found


def callback_type(text, name):
    body = macro_body(text, "CAFE_CALLBACKS")
    match = re.search(r"\bX\s*\(\s*" + re.escape(name) + r"\s*,\s*\(([^)]*)\)", body)
    if not match:
        raise WasmError("could not parse callback %s" % name)
    raw = match.group(1).strip()
    if raw == "" or raw == "void":
        return INIT_SIG
    params = []
    for part in raw.split(","):
        ctype = part.split()[0] if part.split() else ""
        if ctype != "int32_t":
            raise WasmError("unsupported callback param in %s" % name)
        params.append(I32)
    return tuple(params), (I32,)


def load_specs(text):
    return host_func_types(text), callback_type(text, "plugin_init")


def read_uleb32(buf, pos, end):
    if pos >= end:
        raise WasmError("truncated LEB128")
    val = 0
    shift = 0
    for i in range(5):
        if pos >= end:
            raise WasmError("truncated LEB128")
        b = buf[pos]
        pos += 1
        if i == 4 and (b & 0x80):
            raise WasmError("LEB128 longer than 5 bytes")
        if i == 4 and (b & 0x70):
            raise WasmError("LEB128 overflows u32")
        val |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            if i > 0 and b == 0:
                raise WasmError("non-minimal LEB128")
            return val, pos
        shift += 7
    raise WasmError("LEB128 longer than 5 bytes")


def skip_leb(buf, pos, end):
    for _i in range(5):
        if pos >= end:
            raise WasmError("truncated LEB128")
        b = buf[pos]
        pos += 1
        if (b & 0x80) == 0:
            return pos
    raise WasmError("LEB128 longer than 5 bytes")


def read_name(buf, pos, end):
    n, pos = read_uleb32(buf, pos, end)
    if n > 1024:
        raise WasmError("name longer than 1024")
    if pos + n > end:
        raise WasmError("name exceeds section")
    raw = buf[pos:pos + n]
    pos += n
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise WasmError("name is not utf-8") from exc
    return text, pos


def read_limits(buf, pos, end, memory):
    if pos >= end:
        raise WasmError("truncated limits")
    flags = buf[pos]
    pos += 1
    if flags not in (0x00, 0x01):
        raise WasmError("unsupported limits flags %#x" % flags)
    minv, pos = read_uleb32(buf, pos, end)
    maxv = None
    if flags & 1:
        maxv, pos = read_uleb32(buf, pos, end)
        if maxv < minv:
            raise WasmError("limits max < min")
    if memory:
        if flags == 0:
            raise WasmError("memory has no maximum")
        if minv > MEMORY_MAX_PAGES or maxv > MEMORY_MAX_PAGES:
            raise WasmError("memory max %d pages exceeds %d" % (maxv, MEMORY_MAX_PAGES))
    return pos


def read_valtypes(buf, pos, end):
    n, pos = read_uleb32(buf, pos, end)
    if n > 64:
        raise WasmError("too many valtypes")
    out = []
    for _i in range(n):
        if pos >= end:
            raise WasmError("truncated valtype")
        kind = buf[pos]
        pos += 1
        if kind not in NUMTYPES:
            raise WasmError("unsupported valtype %#x" % kind)
        out.append(kind)
    return tuple(out), pos


def parse_types(buf):
    pos = 0
    end = len(buf)
    count, pos = read_uleb32(buf, pos, end)
    if count > 4096:
        raise WasmError("too many types")
    types = []
    for _i in range(count):
        if pos >= end or buf[pos] != 0x60:
            raise WasmError("bad functype")
        pos += 1
        params, pos = read_valtypes(buf, pos, end)
        results, pos = read_valtypes(buf, pos, end)
        types.append((params, results))
    if pos != end:
        raise WasmError("type section has trailing bytes")
    return types


def parse_imports(buf, cafe_types, types):
    pos = 0
    end = len(buf)
    count, pos = read_uleb32(buf, pos, end)
    if count > 4096:
        raise WasmError("too many imports")
    funcs = []
    for _i in range(count):
        mod, pos = read_name(buf, pos, end)
        field, pos = read_name(buf, pos, end)
        if pos >= end:
            raise WasmError("truncated import")
        if mod == "cafe":
            if field not in cafe_types:
                raise WasmError("import cafe.%s is not a host function" % field)
            expect = cafe_types[field]
        elif mod == "wasi_snapshot_preview1":
            if field not in WASI_TYPES:
                raise WasmError("import wasi_snapshot_preview1.%s is not allowed" % field)
            expect = WASI_TYPES[field]
        else:
            raise WasmError("import module %s is not allowed" % mod)
        kind = buf[pos]
        pos += 1
        if kind != 0x00:
            raise WasmError("import %s.%s is not a function" % (mod, field))
        idx, pos = read_uleb32(buf, pos, end)
        if idx >= len(types):
            raise WasmError("import %s.%s type index out of range" % (mod, field))
        if types[idx] != expect:
            raise WasmError("import %s.%s has the wrong type" % (mod, field))
        funcs.append(idx)
    if pos != end:
        raise WasmError("import section has trailing bytes")
    return funcs


def parse_functions(buf, ntypes):
    pos = 0
    end = len(buf)
    count, pos = read_uleb32(buf, pos, end)
    if count > 65536:
        raise WasmError("too many functions")
    funcs = []
    for _i in range(count):
        idx, pos = read_uleb32(buf, pos, end)
        if idx >= ntypes:
            raise WasmError("function type index out of range")
        funcs.append(idx)
    if pos != end:
        raise WasmError("function section has trailing bytes")
    return funcs


def parse_tables(buf):
    pos = 0
    end = len(buf)
    count, pos = read_uleb32(buf, pos, end)
    if count > 4:
        raise WasmError("too many tables")
    for _i in range(count):
        if pos >= end or buf[pos] not in (0x70, 0x6F):
            raise WasmError("bad table type")
        pos += 1
        pos = read_limits(buf, pos, end, False)
    if pos != end:
        raise WasmError("table section has trailing bytes")
    return count


def parse_memory(buf):
    pos = 0
    end = len(buf)
    count, pos = read_uleb32(buf, pos, end)
    if count > 1:
        raise WasmError("more than one memory")
    for _i in range(count):
        pos = read_limits(buf, pos, end, True)
    if pos != end:
        raise WasmError("memory section has trailing bytes")
    return count


def skip_init(buf, pos, end):
    while pos < end:
        op = buf[pos]
        pos += 1
        if op == 0x0B:
            return pos
        if op in (0x41, 0x42, 0x23, 0xD2):
            pos = skip_leb(buf, pos, end)
            continue
        if op == 0x43:
            if pos + 4 > end:
                raise WasmError("truncated global init")
            pos += 4
            continue
        if op == 0x44:
            if pos + 8 > end:
                raise WasmError("truncated global init")
            pos += 8
            continue
        if op == 0xD0:
            if pos >= end:
                raise WasmError("truncated global init")
            pos += 1
            continue
        raise WasmError("unsupported constant opcode %#x" % op)
    raise WasmError("truncated global init")


def parse_globals(buf):
    pos = 0
    end = len(buf)
    count, pos = read_uleb32(buf, pos, end)
    if count > 1024:
        raise WasmError("too many globals")
    for _i in range(count):
        if pos + 2 > end:
            raise WasmError("truncated global")
        if buf[pos] not in NUMTYPES or buf[pos + 1] not in (0x00, 0x01):
            raise WasmError("bad global type")
        pos = skip_init(buf, pos + 2, end)
    if pos != end:
        raise WasmError("global section has trailing bytes")
    return count


def parse_exports(buf, func_types, types, ntables, nmems, nglobals, init_sig):
    pos = 0
    end = len(buf)
    count, pos = read_uleb32(buf, pos, end)
    if count > 4096:
        raise WasmError("too many exports")
    nfuncs = len(func_types)
    limits = (nfuncs, ntables, nmems, nglobals)
    found_mem = False
    found_init = False
    for _i in range(count):
        name, pos = read_name(buf, pos, end)
        if pos >= end:
            raise WasmError("truncated export")
        kind = buf[pos]
        pos += 1
        idx, pos = read_uleb32(buf, pos, end)
        if kind > 3:
            raise WasmError("bad export kind")
        if idx >= limits[kind]:
            raise WasmError("export %s index out of range" % name)
        if name == "memory" and kind == 2:
            found_mem = True
        if name == "cafe_plugin_init":
            if kind != 0:
                raise WasmError("cafe_plugin_init is not a function")
            sig = types[func_types[idx]]
            if sig != init_sig:
                raise WasmError("cafe_plugin_init has the wrong signature")
            found_init = True
    if pos != end:
        raise WasmError("export section has trailing bytes")
    if not found_mem:
        raise WasmError("missing export memory")
    if not found_init:
        raise WasmError("missing export cafe_plugin_init")


def check(data):
    reasons = []
    if len(data) > WASM_MAX:
        return ["wasm exceeds 8 MiB"]
    if len(data) < 8 or data[:4] != b"\0asm" or int.from_bytes(data[4:8], "little") != 1:
        return ["bad wasm header"]
    try:
        if HEADER.stat().st_size > 256 * 1024:
            return ["cafe_plugin.h too large"]
        text = HEADER.read_text(encoding="utf-8")
        cafe_types, init_sig = load_specs(text)
    except (OSError, WasmError) as exc:
        return [str(exc)]
    pos = 8
    end = len(data)
    last_rank = 0
    types = []
    func_types = []
    defined = []
    ntables = 0
    nmems = 0
    nglobals = 0
    saw_export = False
    try:
        while pos < end:
            sid = data[pos]
            pos += 1
            size, pos = read_uleb32(data, pos, end)
            if size > end - pos:
                raise WasmError("section %d exceeds file" % sid)
            sec_end = pos + size
            payload = data[pos:sec_end]
            if sid == 8:
                raise WasmError("start section is not allowed")
            if sid == 0:
                pass
            elif sid in SECTION_RANK:
                rank = SECTION_RANK[sid]
                if rank <= last_rank:
                    raise WasmError("section %d out of order" % sid)
                last_rank = rank
            else:
                raise WasmError("unknown section %d" % sid)
            if sid == 1:
                types = parse_types(payload)
            elif sid == 2:
                func_types = parse_imports(payload, cafe_types, types)
            elif sid == 3:
                defined = parse_functions(payload, len(types))
                func_types = func_types + defined
            elif sid == 4:
                ntables = parse_tables(payload)
            elif sid == 5:
                nmems = parse_memory(payload)
            elif sid == 6:
                nglobals = parse_globals(payload)
            elif sid == 7:
                parse_exports(payload, func_types, types, ntables, nmems, nglobals, init_sig)
                saw_export = True
            pos = sec_end
    except WasmError as exc:
        reasons.append(str(exc))
    if not reasons and not saw_export:
        reasons.append("missing export section")
    return reasons


def main(argv):
    if len(argv) != 1:
        print("usage: wasm_check.py <file>", file=sys.stderr)
        return 2
    path = Path(argv[0])
    if not path.is_file():
        print("error: file not found", file=sys.stderr)
        return 1
    size = path.stat().st_size
    if size > WASM_MAX:
        print("error: wasm exceeds 8 MiB", file=sys.stderr)
        return 1
    data = path.read_bytes()
    reasons = check(data)
    if reasons:
        for reason in reasons:
            print("error: " + reason, file=sys.stderr)
        return 1
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
