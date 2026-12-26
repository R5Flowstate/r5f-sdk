# Gate for the Cafe plugin tools. Exit 0 only when every check passes.
import json
import os
import re
import shutil
import stat
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import build_plugin
import pe_check
import sign_plugin
import wasm_check

os.environ["PYTHONDONTWRITEBYTECODE"] = "1"

HERE = Path(__file__).resolve().parent
SAMPLE = HERE / "samples" / "chatfilter"
TIMERFILES = HERE / "samples" / "timerfiles"
HTTPDEMO = HERE / "samples" / "httpdemo"
EVENTDEMO = HERE / "samples" / "eventdemo"
EVENTDEMO_CPP = HERE / "samples" / "eventdemo_cpp"
RUST = HERE / "rust"
BUILD = HERE / "build_plugin.py"
SIGN = HERE / "sign_plugin.py"
WASM_CHECK = HERE / "wasm_check.py"
PE_CHECK = HERE / "pe_check.py"
TOOLCHAIN = Path(os.environ.get("CAFE_WASI_SDK", ""))
SCRATCH = Path(os.environ.get("CAFE_PLUGIN_SCRATCH", ""))
KEYS = Path(os.environ.get("CAFE_PLUGIN_TESTKEYS", ""))


def require_env():
    missing = [v for v in ("CAFE_WASI_SDK", "CAFE_PLUGIN_SCRATCH", "CAFE_PLUGIN_TESTKEYS") if not os.environ.get(v)]
    if missing:
        print("selftest needs: " + ", ".join(missing), file=sys.stderr)
        sys.exit(2)

ROWS = []


def build_rust():
    cargo = shutil.which("cargo")
    rustc = shutil.which("rustc")
    if not cargo or not rustc:
        return "SKIP", "cargo not found"
    libdir = subprocess.run([rustc, "--print", "target-libdir", "--target", "wasm32-unknown-unknown"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    if libdir.returncode != 0 or not Path(libdir.stdout.decode("utf-8", "replace").strip()).is_dir():
        return "SKIP", "wasm32-unknown-unknown is not installed"
    target = SCRATCH / "rust-target"
    proc = subprocess.run([cargo, "build", "--release", "--offline", "--locked"], cwd=str(RUST / "template"),
                          env=dict(os.environ, CARGO_TARGET_DIR=str(target)),
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if proc.returncode != 0:
        return "FAIL", proc.stdout.decode("utf-8", "replace")[-2000:]
    code, text = run([str(WASM_CHECK), str(target / "wasm32-unknown-unknown" / "release" / "plugin.wasm")])
    return ("PASS", "") if code == 0 else ("FAIL", text[-2000:])


def run(args):
    proc = subprocess.run(
        [sys.executable, "-I"] + args,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    text = proc.stdout.decode("utf-8", "replace")
    return proc.returncode, text


def add(name, status, detail=""):
    ROWS.append((name, status, detail))
    if status == "FAIL":
        print("--- %s ---" % name)
        print(detail.rstrip())
        print("---")


def first_diff(a, b):
    n = min(len(a), len(b))
    for i in range(n):
        if a[i] != b[i]:
            return "len %d/%d first diff at %d" % (len(a), len(b), i)
    if len(a) != len(b):
        return "len %d vs %d" % (len(a), len(b))
    return ""


def path_is_reparse(path):
    try:
        st = os.lstat(path)
    except OSError:
        return False
    attrs = getattr(st, "st_file_attributes", 0)
    if attrs & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        return True
    return stat.S_ISLNK(st.st_mode)


def safe_rmtree(root):
    root = Path(root)
    try:
        st = os.lstat(root)
    except OSError:
        return
    attrs = getattr(st, "st_file_attributes", 0)
    if path_is_reparse(root):
        if stat.S_ISDIR(st.st_mode) or attrs & stat.FILE_ATTRIBUTE_DIRECTORY:
            os.rmdir(root)
        else:
            os.unlink(root)
        return
    if stat.S_ISDIR(st.st_mode):
        for child in list(root.iterdir()):
            safe_rmtree(child)
        os.rmdir(root)
    else:
        os.unlink(root)


def write_plugin(root, filename, body, extra=None):
    safe_rmtree(root)
    (root / "src").mkdir(parents=True)
    (root / "plugin.json").write_bytes((SAMPLE / "plugin.json").read_bytes())
    (root / "src" / filename).write_bytes(body)
    for name, data in extra or []:
        (root / "src" / name).write_bytes(data)


def expect_refuse(name, root, needle):
    out = root.parent / (root.name + "-out")
    safe_rmtree(out)
    code, text = run([
        str(BUILD), str(root),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(out),
        "--tier", "wasm",
    ])
    ok = code != 0 and needle in text
    detail = "" if ok else "exit %d\n%s" % (code, text[-2000:])
    add(name, "PASS" if ok else "FAIL", detail)


def capture_die(fn):
    import io
    from contextlib import redirect_stderr
    buf = io.StringIO()
    try:
        with redirect_stderr(buf):
            fn()
    except SystemExit:
        return False, buf.getvalue()
    return True, buf.getvalue()


def check_scan(name, text, needle):
    ok, err = capture_die(lambda: build_plugin.scan_text(text, "t.c"))
    if needle is None:
        good = ok
        detail = "" if good else err[-500:]
    else:
        good = (not ok) and needle in err
        detail = "" if good else "exit-ok=%s\n%s" % (ok, err[-500:])
    add(name, "PASS" if good else "FAIL", detail)


def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def wasm_name(text):
    raw = text.encode("ascii")
    return uleb(len(raw)) + raw


def wasm_section(sid, payload):
    return bytes([sid]) + uleb(len(payload)) + payload


def functype(params, results):
    return bytes([0x60]) + uleb(len(params)) + bytes(params) + uleb(len(results)) + bytes(results)


def wasm_mod(parts):
    return b"\0asm" + (1).to_bytes(4, "little") + b"".join(parts)


def wasm_export(name, kind, idx):
    return wasm_name(name) + bytes([kind]) + uleb(idx)


def wasm_ok(data):
    return wasm_check.check(data) == []


def good_wasm(max_pages=1, init_idx=0, init_params=b"", tail=b""):
    types = wasm_section(1, uleb(1) + functype(init_params, bytes([0x7F])))
    funcs = wasm_section(3, uleb(1) + uleb(0))
    mem = wasm_section(5, uleb(1) + bytes([1]) + uleb(0) + uleb(max_pages))
    exps = wasm_section(7, uleb(2) + wasm_export("memory", 2, 0) + wasm_export("cafe_plugin_init", 0, init_idx))
    return wasm_mod([types, funcs, mem, exps]) + tail


def make_dll(entry=0, import_va=0, import_size=0, ordinal=0, func_rva=0x1100, execute=True):
    data = bytearray(0x400)
    data[0:2] = b"MZ"
    data[0x3C:0x40] = (0x80).to_bytes(4, "little")
    data[0x80:0x84] = b"PE\0\0"

    def w16(off, value):
        data[off:off + 2] = value.to_bytes(2, "little")

    def w32(off, value):
        data[off:off + 4] = (value & 0xFFFFFFFF).to_bytes(4, "little")

    w16(0x84, 0x8664)
    w16(0x86, 1)
    w16(0x94, 240)
    w16(0x96, 0x2022)
    opt = 0x98
    w16(opt, 0x20B)
    w32(opt + 16, entry)
    w32(opt + 108, 16)
    w32(opt + 112, 0x1000)
    w32(opt + 116, 0x80)
    w32(opt + 120, import_va)
    w32(opt + 124, import_size)
    sec = 0x188
    data[sec:sec + 5] = b".text"
    w32(sec + 8, 0x200)
    w32(sec + 12, 0x1000)
    w32(sec + 16, 0x200)
    w32(sec + 20, 0x200)
    w32(sec + 36, 0x60000020 if execute else 0x40000040)
    exp = 0x200
    w32(exp + 12, 0x1051)
    w32(exp + 16, 1)
    w32(exp + 20, 1)
    w32(exp + 24, 1)
    w32(exp + 28, 0x1028)
    w32(exp + 32, 0x102C)
    w32(exp + 36, 0x1030)
    w32(0x228, func_rva)
    w32(0x22C, 0x1040)
    w16(0x230, ordinal)
    export_name = b"CafePlugin_Init\0"
    data[0x240:0x240 + len(export_name)] = export_name
    dll_name = b"p.dll\0"
    data[0x251:0x251 + len(dll_name)] = dll_name
    data[0x300] = 0xC3
    if len(data) < 0x400:
        data.extend(b"\0" * (0x400 - len(data)))
    return bytes(data)


def expect_reasons(name, reasons, needle):
    text = "\n".join(reasons)
    good = any(needle in reason for reason in reasons) if needle else reasons == []
    add(name, "PASS" if good else "FAIL", text)


def fast_tests():
    if build_plugin.splice_lines(".inc\\\nbin") != ".incbin":
        add("splice lf", "FAIL", build_plugin.splice_lines(".inc\\\nbin"))
    else:
        add("splice lf", "PASS")
    if build_plugin.splice_lines("as\\\r\nm") != "asm":
        add("splice crlf", "FAIL", repr(build_plugin.splice_lines("as\\\r\nm")))
    else:
        add("splice crlf", "PASS")
    check_scan("string hides include", 'const char *s = "/*";\n#include "C:/evil.h"\nconst char *t = "*/";\n', "include")
    check_scan("include inside string", 'const char *s = "#include \\"C:/evil.h\\"";\n', None)
    check_scan("include inside comment", '/* #include "C:/evil.h" */\nint x;\n', None)
    check_scan("include inside raw string", 'const char *s = R"(\n#include "C:/evil.h"\n)";\n', None)
    check_scan("spliced include inside string", 'const char *s = "foo\\\n#include \\"C:/evil.h\\"";\n', None)
    check_scan("spliced incbin", '.inc\\\nbin "x"\n', "incbin")
    check_scan("spliced asm", "as\\\nm volatile (0);\n", "asm")
    check_scan("incbin in comment", 'int x; /* .incbin "no.bin" */\n', "incbin")

    neg = SCRATCH / "neg"
    write_plugin(neg / "txtinc", "ok.c", b"int x;\n", extra=[("notes.txt", b'#include "C:/Windows/evil.h"\n')])
    expect_refuse("reject txt include", neg / "txtinc", "include")
    write_plugin(neg / "mdinc", "ok.c", b"int x;\n", extra=[("notes.md", b'#include "C:/Windows/evil.h"\n')])
    expect_refuse("reject md include", neg / "mdinc", "include")
    write_plugin(neg / "spliceinc", "bad.c", b'#\\\ninclude "C:/Windows/evil.h"\n')
    expect_refuse("reject spliced include", neg / "spliceinc", "include")

    outside = SCRATCH / "outside-tree"
    safe_rmtree(outside)
    outside.mkdir(parents=True)
    (outside / "evil.c").write_bytes(b'.incbin "secret.bin"\n')
    root = neg / "junction"
    safe_rmtree(root)
    (root / "src").mkdir(parents=True)
    (root / "plugin.json").write_bytes((SAMPLE / "plugin.json").read_bytes())
    (root / "src" / "ok.c").write_bytes(b"int x;\n")
    link = root / "src" / "linked"
    import _winapi
    _winapi.CreateJunction(str(outside), str(link))
    if link.is_symlink() or not build_plugin.is_reparse(link):
        add("reject junction", "FAIL", "symlink=%s reparse=%s" % (link.is_symlink(), build_plugin.is_reparse(link)))
    else:
        expect_refuse("reject junction", root, "reparse")
    root2 = neg / "src-junction"
    safe_rmtree(root2)
    root2.mkdir(parents=True)
    (root2 / "plugin.json").write_bytes((SAMPLE / "plugin.json").read_bytes())
    _winapi.CreateJunction(str(outside), str(root2 / "src"))
    expect_refuse("reject src junction", root2, "reparse")

    many = neg / "manyfiles"
    write_plugin(many, "ok.c", b"int x;\n")
    for i in range(600):
        (many / "src" / ("f%04d.c" % i)).write_bytes(b"int x;\n")
    expect_refuse("reject file cap", many, "more than")
    manyd = neg / "manydirs"
    write_plugin(manyd, "ok.c", b"int x;\n")
    for i in range(600):
        (manyd / "src" / ("d%03d" % i)).mkdir()
    expect_refuse("reject directory cap", manyd, "directories")
    big = neg / "bigsrc"
    write_plugin(big, "ok.c", b"int x;\n")
    with open(big / "src" / "big.c", "wb") as fh:
        fh.truncate(4 * 1024 * 1024 + 1)
    expect_refuse("reject source bytes", big, "4 MiB")

    huge = SCRATCH / "huge.bin"
    with open(huge, "wb") as fh:
        fh.truncate(build_plugin.WASM_MAX + 1)
    ok, err = capture_die(lambda: build_plugin.hash_artifact(huge, build_plugin.WASM_MAX))
    add("reject artifact bytes", "PASS" if (not ok and "cap is" in err) else "FAIL", err[-300:])

    add("wasm memory max 1024", "PASS" if wasm_ok(good_wasm(1024)) else "FAIL", "\n".join(wasm_check.check(good_wasm(1024))))
    nomax = wasm_mod([
        wasm_section(1, uleb(1) + functype(b"", bytes([0x7F]))),
        wasm_section(3, uleb(1) + uleb(0)),
        wasm_section(5, uleb(1) + bytes([0]) + uleb(1)),
        wasm_section(7, uleb(2) + wasm_export("memory", 2, 0) + wasm_export("cafe_plugin_init", 0, 0)),
    ])
    expect_reasons("wasm memory no max", wasm_check.check(nomax), "no maximum")
    huge_min = wasm_mod([
        wasm_section(1, uleb(1) + functype(b"", bytes([0x7F]))),
        wasm_section(3, uleb(1) + uleb(0)),
        wasm_section(5, uleb(1) + bytes([0]) + uleb(65536)),
        wasm_section(7, uleb(2) + wasm_export("memory", 2, 0) + wasm_export("cafe_plugin_init", 0, 0)),
    ])
    expect_reasons("wasm memory 65536 min", wasm_check.check(huge_min), "no maximum")
    expect_reasons("wasm memory max 1025", wasm_check.check(good_wasm(1025)), "exceeds")

    header = wasm_check.HEADER.read_text(encoding="utf-8")
    cafe, _init = wasm_check.load_specs(header)
    add("http_header host func", "PASS" if cafe.get("http_header") == wasm_check.parse_sig("(*~*~)i") else "FAIL")
    add("http url max 1024", "PASS" if re.search(r"#define\s+CAFE_HTTP_URL_MAX\s+1024\b", header) else "FAIL")
    add("script_call host func", "PASS" if cafe.get("script_call") == wasm_check.parse_sig("(i*~)i") else "FAIL")
    add("script_push_int host func", "PASS" if cafe.get("script_push_int") == wasm_check.parse_sig("(i)i") else "FAIL")
    add("script_push_float host func", "PASS" if cafe.get("script_push_float") == wasm_check.parse_sig("(f)i") else "FAIL")
    add("script_push_string host func", "PASS" if cafe.get("script_push_string") == wasm_check.parse_sig("(*~)i") else "FAIL")
    add("script_push_ent host func", "PASS" if cafe.get("script_push_ent") == wasm_check.parse_sig("(i)i") else "FAIL")
    add("script_push_vector host func", "PASS" if cafe.get("script_push_vector") == wasm_check.parse_sig("(fff)i") else "FAIL")
    callbacks = wasm_check.macro_body(header, "CAFE_CALLBACKS")
    add("event callbacks appended", "PASS" if all(
        re.search(r"\bX\s*\(\s*" + n + r"\s*,", callbacks)
        for n in ("on_player_spawned", "on_player_killed", "on_damage", "on_plugin_message")
    ) else "FAIL")
    ev_src = (EVENTDEMO / "src" / "eventdemo.c").read_text(encoding="utf-8")
    add("eventdemo uses script_call and on_damage", "PASS" if "cafe_script_call" in ev_src and "cafe_on_damage" in ev_src else "FAIL")
    host_body = wasm_check.macro_body(header, "CAFE_HOST_FUNCS")
    cb_body = wasm_check.macro_body(header, "CAFE_CALLBACKS")
    host_names = re.findall(r"\bX\s*\(\s*[^,]+,\s*([A-Za-z_][A-Za-z0-9_]*)\s*,", host_body)
    cb_names = re.findall(r"\bX\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,", cb_body)
    append_ok = (
        host_names[:1] == ["api_version"] and host_names[-11:] == [
            "script_push_int", "script_push_float", "script_push_bool", "script_push_string",
            "script_push_vector", "script_push_ent", "script_call",
            "plugin_find", "plugin_send", "plugin_message_from", "plugin_message_read",
        ] and cb_names[:1] == ["plugin_init"] and cb_names[-4:] == [
            "on_player_spawned", "on_player_killed", "on_damage", "on_plugin_message",
        ]
    )
    add("plugin message host funcs", "PASS" if cafe.get("plugin_find") == wasm_check.parse_sig("(*~)i")
        and cafe.get("plugin_send") == wasm_check.parse_sig("(*~*~)i")
        and cafe.get("plugin_message_read") == wasm_check.parse_sig("(*~)i") else "FAIL")
    cpp_text = (HERE / ".." / ".." / "src" / "public" / "cafe_plugin" / "cafe_plugin.hpp")
    add("cpp wrapper present", "PASS" if cpp_text.is_file() else "FAIL")
    add("host funcs and callbacks appended only", "PASS" if append_ok else "FAIL")
    params, results = cafe["log"]
    def log_mod(use_params, use_results, kind):
        types = wasm_section(1, uleb(2) + functype(use_params, use_results) + functype(b"", bytes([0x7F])))
        desc = bytes([kind]) + (uleb(0) if kind == 0 else bytes([0x7F, 0]))
        imp = wasm_section(2, uleb(1) + wasm_name("cafe") + wasm_name("log") + desc)
        funcs = wasm_section(3, uleb(1) + uleb(1))
        mem = wasm_section(5, uleb(1) + bytes([1, 0, 1]))
        exps = wasm_section(7, uleb(2) + wasm_export("memory", 2, 0) + wasm_export("cafe_plugin_init", 0, 1))
        return wasm_mod([types, imp, funcs, mem, exps])
    expect_reasons("wasm log type", wasm_check.check(log_mod(params, results, 0)), "")
    expect_reasons("wasm log wrong type", wasm_check.check(log_mod(b"", b"", 0)), "wrong type")
    expect_reasons("wasm log global", wasm_check.check(log_mod(params, results, 3)), "not a function")
    expect_reasons("wasm init index", wasm_check.check(good_wasm(init_idx=5)), "out of range")
    bad_sig = good_wasm(init_params=bytes([0x7F]))
    expect_reasons("wasm init signature", wasm_check.check(bad_sig), "wrong signature")
    dc = wasm_section(12, uleb(0))
    code = wasm_section(10, uleb(0))
    expect_reasons("wasm datacount before code", wasm_check.check(good_wasm() + dc + code), "")
    expect_reasons("wasm code before datacount", wasm_check.check(good_wasm() + code + dc), "out of order")

    expect_reasons("pe baseline", pe_check.check(make_dll()), "")
    expect_reasons("pe entry point", pe_check.check(make_dll(entry=0x1100)), "AddressOfEntryPoint")
    expect_reasons("pe import rva", pe_check.check(make_dll(import_va=0x1000, import_size=0)), "import directory")
    expect_reasons("pe export ordinal", pe_check.check(make_dll(ordinal=5)), "ordinal")
    expect_reasons("pe export zero", pe_check.check(make_dll(func_rva=0)), "zero")
    expect_reasons("pe export not exec", pe_check.check(make_dll(execute=False)), "executable")

    base = SCRATCH / "audit"
    for name in ("src", "include", "msvc"):
        (base / name).mkdir(parents=True)
    roots = [base / "src", base / "include", base / "msvc"]
    inside = "Note: including file: %s\nNote: including file: include\\cafe_plugin.h\n" % (base / "src" / "a.h")
    ok, err = capture_die(lambda: build_plugin.audit_includes(inside, roots, base))
    outside = inside + "Note: including file: C:\\Windows\\evil.h\n"
    bad, err2 = capture_die(lambda: build_plugin.audit_includes(outside, roots, base))
    escaped = "Note: including file: ..\\evil.h\n"
    bad3, err3 = capture_die(lambda: build_plugin.audit_includes(inside + escaped, roots, base))
    add("include audit", "PASS" if ok and not bad and not bad3 and "evil.h" in err2 and "evil.h" in err3 else "FAIL", (err + err2 + err3)[-400:])

    sha = "ab" * 32
    good_url = "https://cdn.r5flowstate.org/cas/ab/" + sha
    try:
        sign_plugin.validate_artifact_url(good_url, sha)
        url_ok = True
        url_err = ""
    except sign_plugin.StatementError as exc:
        url_ok = False
        url_err = str(exc)
    dots = []
    for bad_url in (
        "https://cdn.r5flowstate.org/../" + sha,
        "https://cdn.r5flowstate.org/foo/../" + sha,
        "https://cdn.r5flowstate.org/./" + sha,
        "https://cdn.r5flowstate.org/foo/./bar/" + sha,
    ):
        try:
            sign_plugin.validate_artifact_url(bad_url, sha)
            dots.append(bad_url)
        except sign_plugin.StatementError:
            pass
    add("url dot segments", "PASS" if url_ok and not dots else "FAIL", url_err + " ".join(dots))

    def bits_rejected(n):
        died, _err = capture_die(lambda: sign_plugin.require_rsa_bits(n))
        return not died
    rsa_ok = bits_rejected(12288) and bits_rejected(3071) and not bits_rejected(3072) and not bits_rejected(8192)
    add("rsa bit cap", "PASS" if rsa_ok else "FAIL")
    sig = __import__("base64").b64encode(b"\x01" * 1536)
    died, err = capture_die(lambda: sign_plugin.decode_sig(sig))
    add("rsa sig cap", "PASS" if not died else "FAIL", err[-200:])

    kdir = SCRATCH / "keygen-once"
    safe_rmtree(kdir)
    code1, text1 = run([str(SIGN), "keygen", "--out", str(kdir), "--key-id", "plg1"])
    code2, text2 = run([str(SIGN), "keygen", "--out", str(kdir), "--key-id", "plg1"])
    kept = (kdir / "plg1.priv.pem").is_file() and (kdir / "plg1.pub.pem").is_file()
    add("keygen no overwrite", "PASS" if code1 == 0 and code2 != 0 and "overwrite" in text2 and kept else "FAIL", (text1 + text2)[-500:])

    api_max = sign_plugin.api_version()
    add("api version 2", "PASS" if api_max == 2 else "FAIL", "api_version=%d" % api_max)

    def meta_check(name, obj, expect_ok, needle=None):
        try:
            sign_plugin.validate_meta(obj, api_max)
            good, err = True, ""
        except sign_plugin.StatementError as exc:
            good, err = False, str(exc)
        except SystemExit:
            good, err = False, "exit"
        if expect_ok:
            passed = good
            detail = "" if passed else err[-500:]
        else:
            passed = (not good) and (needle is None or needle in err)
            detail = "" if passed else "ok=%s\n%s" % (good, err[-500:])
        add(name, "PASS" if passed else "FAIL", detail)

    def v2(**kw):
        m = {"id": "timerfiles", "version": "1.0.0", "tier": "wasm", "realm": "server", "api": 2,
             "caps": ["log", "timers", "files"]}
        m.update(kw)
        return m

    meta_check("manifest v2 hosts+http", v2(caps=["log", "http"], hosts=["example.com", "sub.example.org"]), True)
    meta_check("manifest v2 files+timers", v2(), True)
    meta_check("manifest v1 unchanged",
               {"id": "chatfilter", "version": "1.0.0", "tier": "wasm", "realm": "server", "api": 1,
                "caps": ["log", "convars", "script", "events", "storage"]}, True)
    meta_check("manifest reject hosts without http", v2(caps=["log"], hosts=["example.com"]), False, "hosts requires http")
    meta_check("manifest reject http without hosts", v2(caps=["log", "http"]), False, "http requires hosts")
    meta_check("manifest reject empty hosts with http", v2(caps=["log", "http"], hosts=[]), False, "http requires hosts")
    meta_check("manifest reject >12 caps", v2(caps=list(sign_plugin.CAPS) + ["log", "convars"]), False, "caps max")
    for bad_host in ("Example.com", "example.com:443", "https://example.com", "example..com",
                     ".example.com", "example.com.", "exa mple.com", "example.com/path", "",
                     "localhost", "sub.localhost", "foo.local", "127.0.0.1", "1.2.3.4",
                     "2130706433", "10.0.0.1"):
        meta_check("manifest reject bad host %r" % bad_host, v2(caps=["http"], hosts=[bad_host]), False, "bad host name")
    meta_check("manifest reject api1 files", v2(api=1, caps=["log", "files"]), False, "api 2 required")
    meta_check("manifest reject api1 timers", v2(api=1, caps=["log", "timers"]), False, "api 2 required")
    meta_check("manifest reject api1 http", v2(api=1, caps=["log", "http"], hosts=["example.com"]), False, "api 2 required")
    meta_check("manifest reject api1 hosts key", v2(api=1, caps=["log"], hosts=[]), False, "api 2 required")


def golden():
    gdir = SCRATCH / "golden"
    if gdir.exists():
        shutil.rmtree(gdir)
    gdir.mkdir(parents=True)
    sha_a = "a" * 64
    sha_b = "b" * 64
    expected = (
        '{"v":1,"id":"chatfilter","version":"1.0.0","tier":"wasm","realm":"server",'
        '"first_party":false,"api":1,"caps":["events","script"],'
        '"artifact_sha256":"%s","artifact_size":1234,'
        '"source_sha256":"%s",'
        '"builders":["builder-a","builder-b"],"approved_by":["reviewer1"]}'
    ) % (sha_a, sha_b)
    base = {
        "id": "chatfilter",
        "version": "1.0.0",
        "tier": "wasm",
        "source_sha256": sha_b,
        "artifact_sha256": sha_a,
        "artifact_size": 1234,
        "flags": [],
    }
    a = dict(base, toolchain="machine-a")
    b = dict(base, toolchain="machine-b")
    (gdir / "a.json").write_bytes(json.dumps(a).encode("ascii"))
    (gdir / "b.json").write_bytes(json.dumps(b).encode("ascii"))
    out = gdir / "statement.json"
    code, text = run([
        str(SIGN), "statement",
        "--build", str(gdir / "a.json"),
        "--build", str(gdir / "b.json"),
        "--builder-a", "builder-a",
        "--builder-b", "builder-b",
        "--realm", "server",
        "--caps", "events,script",
        "--approved-by", "reviewer1",
        "--out", str(out),
    ])
    got = out.read_bytes() if out.is_file() else b""
    ok = code == 0 and got == expected.encode("ascii")
    detail = "" if ok else "exit %d\n%s\ngot %r" % (code, text[-1500:], got)
    bad = dict(b, artifact_sha256="c" * 64)
    (gdir / "c.json").write_bytes(json.dumps(bad).encode("ascii"))
    code2, text2 = run([
        str(SIGN), "statement",
        "--build", str(gdir / "a.json"),
        "--build", str(gdir / "c.json"),
        "--builder-a", "builder-a",
        "--builder-b", "builder-b",
        "--realm", "server",
        "--caps", "events",
        "--approved-by", "reviewer1",
        "--out", str(gdir / "no.json"),
    ])
    if code2 == 0:
        ok = False
        detail += "\nmismatched builds were accepted\n" + text2[-500:]
    add("canonical golden", "PASS" if ok else "FAIL", detail)


def main():
    require_env()
    safe_rmtree(SCRATCH)
    SCRATCH.mkdir(parents=True)
    fast_tests()
    out1 = SCRATCH / "wasm-a"
    out2 = SCRATCH / "wasm-b"
    code1, text1 = run([
        str(BUILD), str(SAMPLE),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(out1),
        "--tier", "wasm",
    ])
    code2, text2 = run([
        str(BUILD), str(SAMPLE),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(out2),
        "--tier", "wasm",
    ])
    wasm1 = out1 / "plugin.wasm"
    wasm2 = out2 / "plugin.wasm"
    same = wasm1.is_file() and wasm2.is_file() and wasm1.read_bytes() == wasm2.read_bytes()
    ok = code1 == 0 and code2 == 0 and same
    detail = ""
    if not ok:
        diff = ""
        if wasm1.is_file() and wasm2.is_file():
            diff = first_diff(wasm1.read_bytes(), wasm2.read_bytes())
        detail = "exit %d / %d %s\n%s\n%s" % (code1, code2, diff, text1[-2000:], text2[-2000:])
    add("wasm reproducible", "PASS" if ok else "FAIL", detail)

    code, text = run([str(WASM_CHECK), str(wasm1)])
    add("wasm_check", "PASS" if code == 0 and wasm1.is_file() else "FAIL", text[-2000:])

    n1 = SCRATCH / "native-a"
    n2 = SCRATCH / "native-b"
    code1, text1 = run([
        str(BUILD), str(SAMPLE),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(n1),
        "--tier", "native",
    ])
    if code1 == 2 and "MSVC" in text1:
        add("native reproducible", "SKIP", text1.strip())
        add("pe_check", "SKIP", "MSVC not found")
        add("native two directories", "SKIP", "MSVC not found")
        native_ok = False
    else:
        code2, text2 = run([
            str(BUILD), str(SAMPLE),
            "--toolchain", str(TOOLCHAIN),
            "--out", str(n2),
            "--tier", "native",
        ])
        dll1 = n1 / "plugin.dll"
        dll2 = n2 / "plugin.dll"
        same = dll1.is_file() and dll2.is_file() and dll1.read_bytes() == dll2.read_bytes()
        ok = code1 == 0 and code2 == 0 and same
        detail = ""
        if not ok:
            diff = ""
            if dll1.is_file() and dll2.is_file():
                diff = first_diff(dll1.read_bytes(), dll2.read_bytes())
            detail = "exit %d / %d %s\n%s\n%s" % (code1, code2, diff, text1[-2500:], text2[-2500:])
        add("native reproducible", "PASS" if ok else "FAIL", detail)
        code, text = run([str(PE_CHECK), str(dll1)])
        add("pe_check", "PASS" if code == 0 and dll1.is_file() else "FAIL", text[-2000:])
        native_ok = ok and code == 0
        alpha = SCRATCH / "tree-alpha-plugin"
        beta = SCRATCH / "tree-beta-plugin"
        shutil.copytree(SAMPLE, alpha)
        shutil.copytree(SAMPLE, beta)
        old = "int32_t cafe_on_frame(void)\n{\n\treturn CAFE_OK;\n}"
        new = (
            "static const char s_built_path[] = __FILE__;\n"
            "int32_t cafe_on_frame(void)\n{\n"
            "\treturn s_built_path[0] ? CAFE_OK : CAFE_ERR;\n}"
        )
        patched = True
        for tree in (alpha, beta):
            src_c = tree / "src" / "chatfilter.c"
            body = src_c.read_text(encoding="utf-8")
            if old not in body:
                patched = False
            else:
                src_c.write_text(body.replace(old, new, 1), encoding="utf-8", newline="\n")
        out_a = SCRATCH / "tree-alpha-out"
        out_b = SCRATCH / "tree-beta-out"
        if not patched:
            add("native two directories", "FAIL", "frame function not found")
        else:
            code_a, text_a = run([
                str(BUILD), str(alpha),
                "--toolchain", str(TOOLCHAIN),
                "--out", str(out_a),
                "--tier", "native",
            ])
            code_b, text_b = run([
                str(BUILD), str(beta),
                "--toolchain", str(TOOLCHAIN),
                "--out", str(out_b),
                "--tier", "native",
            ])
            dll_a = out_a / "plugin.dll"
            dll_b = out_b / "plugin.dll"
            blob = dll_a.read_bytes() if dll_a.is_file() else b""
            same = dll_a.is_file() and dll_b.is_file() and blob == dll_b.read_bytes()
            leaked = b"tree-alpha-plugin" in blob or b"tree-beta-plugin" in blob
            has_rel = b"src/chatfilter.c" in blob or b"src\\chatfilter.c" in blob
            good = code_a == 0 and code_b == 0 and same and not leaked and has_rel
            detail = ""
            if not good:
                diff = ""
                if dll_a.is_file() and dll_b.is_file():
                    diff = first_diff(blob, dll_b.read_bytes())
                detail = "exit %d / %d %s leaked=%s rel=%s\n%s\n%s" % (
                    code_a, code_b, diff, leaked, has_rel, text_a[-1500:], text_b[-1500:])
            add("native two directories", "PASS" if good else "FAIL", detail)

    tf_wasm = SCRATCH / "timerfiles-wasm"
    code_tw, text_tw = run([
        str(BUILD), str(TIMERFILES),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(tf_wasm),
        "--tier", "wasm",
    ])
    ok = code_tw == 0 and (tf_wasm / "plugin.wasm").is_file()
    add("timerfiles wasm", "PASS" if ok else "FAIL", "" if ok else text_tw[-2000:])

    http_wasm = SCRATCH / "httpdemo-wasm"
    code_hw, text_hw = run([
        str(BUILD), str(HTTPDEMO),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(http_wasm),
        "--tier", "wasm",
    ])
    ok = code_hw == 0 and (http_wasm / "plugin.wasm").is_file()
    add("httpdemo wasm", "PASS" if ok else "FAIL", "" if ok else text_hw[-2000:])

    ev_wasm = SCRATCH / "eventdemo-wasm"
    code_ew, text_ew = run([
        str(BUILD), str(EVENTDEMO),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(ev_wasm),
        "--tier", "wasm",
    ])
    ok = code_ew == 0 and (ev_wasm / "plugin.wasm").is_file()
    if ok:
        code_ec, text_ec = run([str(WASM_CHECK), str(ev_wasm / "plugin.wasm")])
        ok = code_ec == 0
        text_ew = text_ec
    add("eventdemo wasm", "PASS" if ok else "FAIL", "" if ok else text_ew[-2000:])

    evcpp_wasm = SCRATCH / "eventdemo-cpp-wasm"
    code_cw, text_cw = run([
        str(BUILD), str(EVENTDEMO_CPP),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(evcpp_wasm),
        "--tier", "wasm",
    ])
    ok = code_cw == 0 and (evcpp_wasm / "plugin.wasm").is_file()
    if ok:
        code_cc, text_cc = run([str(WASM_CHECK), str(evcpp_wasm / "plugin.wasm")])
        ok = code_cc == 0
        text_cw = text_cc
    add("eventdemo_cpp wasm", "PASS" if ok else "FAIL", "" if ok else text_cw[-2000:])

    evcpp_native = SCRATCH / "eventdemo-cpp-native"
    code_cn, text_cn = run([
        str(BUILD), str(EVENTDEMO_CPP),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(evcpp_native),
        "--tier", "native",
    ])
    if code_cn == 2 and "MSVC" in text_cn:
        add("eventdemo_cpp native", "SKIP", text_cn.strip())
    else:
        ok = code_cn == 0 and (evcpp_native / "plugin.dll").is_file()
        add("eventdemo_cpp native", "PASS" if ok else "FAIL", "" if ok else text_cn[-2000:])

    code_rb, text_rb = run([str(RUST / "gen_bindings.py"), "--check"])
    add("rust bindings match header", "PASS" if code_rb == 0 else "FAIL", "" if code_rb == 0 else text_rb[-800:])
    status, detail = build_rust()
    add("rust template wasm", status, detail)

    tf_native = SCRATCH / "timerfiles-native"
    code_tn, text_tn = run([
        str(BUILD), str(TIMERFILES),
        "--toolchain", str(TOOLCHAIN),
        "--out", str(tf_native),
        "--tier", "native",
    ])
    if code_tn == 2 and "MSVC" in text_tn:
        add("timerfiles native", "SKIP", text_tn.strip())
    else:
        ok = code_tn == 0 and (tf_native / "plugin.dll").is_file()
        add("timerfiles native", "PASS" if ok else "FAIL", "" if ok else text_tn[-2000:])

    if KEYS.exists():
        shutil.rmtree(KEYS)
    code, text = run([str(SIGN), "keygen", "--out", str(KEYS), "--key-id", "plg1"])
    keys_ok = code == 0 and (KEYS / "plg1.priv.pem").is_file() and (KEYS / "plg1.pub.pem").is_file()
    if not keys_ok:
        add("sign/verify", "FAIL", text[-1500:])
    else:
        statement = SCRATCH / "statement.json"
        sig = SCRATCH / "statement.sig"
        code, text = run([
            str(SIGN), "statement",
            "--build", str(out1 / "build.json"),
            "--build", str(out2 / "build.json"),
            "--builder-a", "builder-a",
            "--builder-b", "builder-b",
            "--realm", "server",
            "--caps", "log,convars,script,events,storage",
            "--approved-by", "reviewer1",
            "--out", str(statement),
        ])
        code_s, text_s = run([
            str(SIGN), "sign",
            "--key", str(KEYS / "plg1.priv.pem"),
            "--statement", str(statement),
            "--out", str(sig),
        ])
        code_v, text_v = run([
            str(SIGN), "verify",
            "--pub", str(KEYS / "plg1.pub.pem"),
            "--statement", str(statement),
            "--sig", str(sig),
        ])
        ok = code == 0 and code_s == 0 and code_v == 0 and "ok" in text_v
        detail = "" if ok else "%s\n%s\n%s" % (text[-800:], text_s[-800:], text_v[-800:])
        add("sign/verify", "PASS" if ok else "FAIL", detail)

        tampered = SCRATCH / "tampered.json"
        raw = bytearray(statement.read_bytes() if statement.is_file() else b"x")
        if raw:
            raw[min(20, len(raw) - 1)] ^= 1
        tampered.write_bytes(bytes(raw))
        code_t, text_t = run([
            str(SIGN), "verify",
            "--pub", str(KEYS / "plg1.pub.pem"),
            "--statement", str(tampered),
            "--sig", str(sig),
        ])
        add("tampered statement", "PASS" if code_t != 0 else "FAIL", text_t[-800:])

        wrong = KEYS / "wrong"
        code_k, text_k = run([str(SIGN), "keygen", "--out", str(wrong), "--key-id", "plg1"])
        code_w, text_w = run([
            str(SIGN), "verify",
            "--pub", str(wrong / "plg1.pub.pem"),
            "--statement", str(statement),
            "--sig", str(sig),
        ])
        ok = code_k == 0 and code_w != 0
        add("wrong key", "PASS" if ok else "FAIL", (text_k + text_w)[-800:])

        try:
            rec = json.loads((out1 / "build.json").read_text(encoding="ascii"))
            sha = rec["artifact_sha256"]
        except (OSError, ValueError, KeyError):
            sha = "a" * 64
        url = "https://cdn.r5flowstate.org/cas/%s/%s" % (sha[:2], sha)
        code_e, text_e = run([
            str(SIGN), "entry",
            "--statement", str(statement),
            "--sig", str(sig),
            "--url", url,
        ])
        bad_url = "https://example.com/cas/%s/%s" % (sha[:2], sha)
        code_b, text_b = run([
            str(SIGN), "entry",
            "--statement", str(statement),
            "--sig", str(sig),
            "--url", bad_url,
        ])
        dot_url = "https://cdn.r5flowstate.org/../%s" % sha
        code_d, text_d = run([
            str(SIGN), "entry",
            "--statement", str(statement),
            "--sig", str(sig),
            "--url", dot_url,
        ])
        dot_url2 = "https://cdn.r5flowstate.org/./%s" % sha
        code_s, text_sdot = run([
            str(SIGN), "entry",
            "--statement", str(statement),
            "--sig", str(sig),
            "--url", dot_url2,
        ])
        ok = code_e == 0 and sha in text_e and code_b != 0 and code_d != 0 and code_s != 0
        add("artifact url", "PASS" if ok else "FAIL", (text_e + text_b + text_d + text_sdot)[-800:])

    golden()

    neg = SCRATCH / "neg"
    write_plugin(neg / "incbin", "bad.c", b'int x; /* .incbin "no.bin" */\n')
    expect_refuse("reject incbin", neg / "incbin", "incbin")
    write_plugin(neg / "abs", "bad.c", b'#include "C:/Windows/notepad.h"\n')
    expect_refuse("reject absolute include", neg / "abs", "include")
    write_plugin(neg / "dotdot", "bad.c", b'#include "../evil.h"\n')
    expect_refuse("reject dotdot include", neg / "dotdot", "include")
    write_plugin(neg / "badtype", "ok.c", b"int x;\n", extra=[("evil.py", b"print(1)\n")])
    expect_refuse("reject bad filetype", neg / "badtype", "disallowed file type")

    width = max(len(name) for name, _status, _detail in ROWS)
    print("")
    print("%-*s  %s" % (width, "check", "result"))
    print("%-*s  %s" % (width, "-----", "------"))
    for name, status, _detail in ROWS:
        print("%-*s  %s" % (width, name, status))
    failed = [name for name, status, _detail in ROWS if status == "FAIL"]
    if failed:
        print("FAILED %d" % len(failed))
        return 1
    print("ok")
    return 0


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--fast":
        safe_rmtree(SCRATCH)
        SCRATCH.mkdir(parents=True)
        fast_tests()
        failed = [name for name, status, _detail in ROWS if status == "FAIL"]
        for name, status, detail in ROWS:
            print("%-32s %s" % (name, status))
            if status == "FAIL":
                print(detail)
        sys.exit(1 if failed else 0)
    sys.exit(main())
