# Cafe plugin statements: keygen, canonical JSON, sign, verify, list entry.
import argparse
import base64
import json
import os
import re
import sys
from pathlib import Path

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa

STATEMENT_MAX = 4096
API_HEADER = Path(__file__).resolve().parents[2] / "src" / "public" / "cafe_plugin" / "cafe_plugin.h"
CAPS = ("log", "convars", "script", "events", "usercmd", "entities", "net", "storage", "files", "timers", "http")
CAPS_MAX = 12
V2_CAPS = ("files", "timers", "http")
HOSTS_MAX = 8
STATEMENT_KEYS = (
    "v",
    "id",
    "version",
    "tier",
    "realm",
    "first_party",
    "api",
    "caps",
    "artifact_sha256",
    "artifact_size",
    "source_sha256",
    "builders",
    "approved_by",
)
# Content-addressed objects are served from this host (cas/<prefix>/<sha256>).
CAS_HOST = "cdn.r5flowstate.org"
ID_RE = re.compile(r"^[a-z0-9_]{3,32}$")
VER_RE = re.compile(r"^[0-9]{1,6}\.[0-9]{1,6}\.[0-9]{1,6}$")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
HOST_RE = re.compile(r"^[a-z0-9.-]{1,64}$")
TOKEN_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")
KEY_ID_RE = re.compile(r"^[a-z0-9]{3,8}$")
WASM_MAX = 8 * 1024 * 1024
NATIVE_MAX = 16 * 1024 * 1024
RSA_MIN_BITS = 3072
RSA_MAX_BITS = 8192


class StatementError(Exception):
    pass


def die(msg, code=1):
    print("error: " + msg, file=sys.stderr)
    raise SystemExit(code)


def warn(msg):
    print("Warning: " + msg, file=sys.stderr)


def is_int(n):
    return isinstance(n, int) and not isinstance(n, bool)


def read_capped(path, limit, what):
    p = Path(path)
    if not p.is_file():
        die("%s not found: %s" % (what, p))
    size = p.stat().st_size
    if size > limit:
        die("%s exceeds %d bytes" % (what, limit))
    data = p.read_bytes()
    if len(data) > limit:
        die("%s exceeds %d bytes" % (what, limit))
    return data


def header_text():
    if not API_HEADER.is_file():
        die("cafe_plugin.h not found")
    data = read_capped(API_HEADER, 256 * 1024, "cafe_plugin.h")
    return data.decode("utf-8", "strict")


def api_version():
    m = re.search(r"#define\s+CAFE_PLUGIN_API_VERSION\s+([0-9]+)", header_text())
    if not m:
        die("CAFE_PLUGIN_API_VERSION missing from cafe_plugin.h")
    return int(m.group(1))


class Obj(dict):
    order = None


def pairs_hook(pairs):
    obj = Obj()
    order = []
    for key, value in pairs:
        if not isinstance(key, str):
            raise ValueError("non-string key")
        if key in obj:
            raise ValueError("duplicate key %s" % key)
        order.append(key)
        obj[key] = value
    obj.order = order
    return obj


def parse_json(data, what):
    if data.startswith(b"\xef\xbb\xbf"):
        raise StatementError("%s must not start with a BOM" % what)
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise StatementError("%s is not utf-8" % what) from exc
    try:
        obj = json.loads(text, object_pairs_hook=pairs_hook)
    except ValueError as exc:
        raise StatementError("%s is not valid JSON: %s" % (what, exc)) from exc
    if not isinstance(obj, dict):
        raise StatementError("%s must be a JSON object" % what)
    return obj


def validate_caps(caps):
    if not isinstance(caps, list):
        raise StatementError("caps must be a list")
    if len(caps) > CAPS_MAX:
        raise StatementError("caps max is %d" % CAPS_MAX)
    seen = set()
    out = []
    for cap in caps:
        if not isinstance(cap, str) or cap not in CAPS:
            raise StatementError("unknown cap")
        if cap in seen:
            raise StatementError("duplicate cap")
        seen.add(cap)
        out.append(cap)
    return out


def valid_host(host):
    if not isinstance(host, str) or not HOST_RE.fullmatch(host):
        return False
    if host.startswith(".") or host.endswith("."):
        return False
    if ".." in host:
        return False
    if host == "localhost" or host.endswith(".localhost") or host.endswith(".local"):
        return False
    if all(c.isdigit() or c == "." for c in host):
        return False
    return True


def validate_hosts(hosts):
    if not isinstance(hosts, list):
        raise StatementError("hosts must be a list")
    if len(hosts) > HOSTS_MAX:
        raise StatementError("hosts max is %d" % HOSTS_MAX)
    for host in hosts:
        if not valid_host(host):
            raise StatementError("bad host name")
    return list(hosts)


def validate_tokens(items, what, lo, hi):
    if not isinstance(items, list):
        raise StatementError("%s must be a list" % what)
    if len(items) < lo or len(items) > hi:
        raise StatementError("%s count out of range" % what)
    for item in items:
        if not isinstance(item, str) or not TOKEN_RE.fullmatch(item):
            raise StatementError("%s has an illegal name" % what)
    if len(set(items)) != len(items):
        raise StatementError("%s names must be distinct" % what)
    return list(items)


def validate_meta(obj, api_max):
    """plugin.json fields. Unknown keys are refused. Key order is not signed."""
    base = ["id", "version", "tier", "realm", "api", "caps"]
    keys = set(obj.keys())
    if keys != set(base) and keys != set(base + ["hosts"]):
        raise StatementError("plugin.json keys must be id, version, tier, realm, api, caps and optional hosts")
    has_hosts = "hosts" in obj
    ident = obj["id"]
    version = obj["version"]
    tier = obj["tier"]
    realm = obj["realm"]
    api = obj["api"]
    if not isinstance(ident, str) or not ID_RE.fullmatch(ident):
        raise StatementError("id must match [a-z0-9_]{3,32}")
    if not isinstance(version, str) or not VER_RE.fullmatch(version):
        raise StatementError("version must be MAJOR.MINOR.PATCH")
    if tier not in ("wasm", "native"):
        raise StatementError("tier must be wasm or native")
    if realm not in ("client", "server", "both"):
        raise StatementError("realm must be client, server, or both")
    if not is_int(api) or api < 1 or api > api_max:
        raise StatementError("api must be an integer 1..%d" % api_max)
    caps = validate_caps(obj["caps"])
    hosts = validate_hosts(obj["hosts"]) if has_hosts else []
    if "http" in caps and not hosts:
        raise StatementError("http requires hosts")
    if "http" not in caps and hosts:
        raise StatementError("hosts requires http")
    if any(c in V2_CAPS for c in caps) or has_hosts:
        if api < 2:
            raise StatementError("api 2 required for hosts, files, timers, or http")
    return {
        "id": ident,
        "version": version,
        "tier": tier,
        "realm": realm,
        "api": api,
        "caps": caps,
    }


def canonical_statement(fields):
    if not isinstance(fields, dict):
        raise StatementError("statement must be an object")
    order = getattr(fields, "order", list(fields.keys()))
    if tuple(order) != STATEMENT_KEYS:
        raise StatementError("statement keys are missing, extra, or out of order")
    if fields["v"] != 1 or not is_int(fields["v"]):
        raise StatementError("v must be 1")
    ident = fields["id"]
    version = fields["version"]
    tier = fields["tier"]
    realm = fields["realm"]
    first = fields["first_party"]
    api = fields["api"]
    if not isinstance(ident, str) or not ID_RE.fullmatch(ident):
        raise StatementError("id must match [a-z0-9_]{3,32}")
    if not isinstance(version, str) or not VER_RE.fullmatch(version):
        raise StatementError("version must be MAJOR.MINOR.PATCH")
    if tier not in ("wasm", "native"):
        raise StatementError("tier must be wasm or native")
    if realm not in ("client", "server", "both"):
        raise StatementError("realm must be client, server, or both")
    if not isinstance(first, bool):
        raise StatementError("first_party must be a bool")
    api_max = api_version()
    if not is_int(api) or api < 1 or api > api_max:
        raise StatementError("api must be an integer 1..%d" % api_max)
    caps = validate_caps(fields["caps"])
    if "http" in caps:
        raise StatementError("http cap is not allowed in a signed statement")
    if any(c in ("files", "timers") for c in caps) and api < 2:
        raise StatementError("api 2 required for files or timers")
    art = fields["artifact_sha256"]
    src = fields["source_sha256"]
    if not isinstance(art, str) or not SHA_RE.fullmatch(art):
        raise StatementError("artifact_sha256 must be 64 lowercase hex")
    if not isinstance(src, str) or not SHA_RE.fullmatch(src):
        raise StatementError("source_sha256 must be 64 lowercase hex")
    size = fields["artifact_size"]
    if not is_int(size):
        raise StatementError("artifact_size must be an integer")
    hi = WASM_MAX if tier == "wasm" else NATIVE_MAX
    if size < 1 or size > hi:
        raise StatementError("artifact_size out of range for %s" % tier)
    builders = validate_tokens(fields["builders"], "builders", 2, 2)
    approved = validate_tokens(fields["approved_by"], "approved_by", 1, 4)
    if tier == "native" and realm in ("client", "both") and not first:
        raise StatementError("native client plugins require first_party")
    obj = {
        "v": 1,
        "id": ident,
        "version": version,
        "tier": tier,
        "realm": realm,
        "first_party": first,
        "api": api,
        "caps": caps,
        "artifact_sha256": art,
        "artifact_size": size,
        "source_sha256": src,
        "builders": builders,
        "approved_by": approved,
    }
    data = json.dumps(obj, ensure_ascii=True, separators=(",", ":")).encode("ascii")
    if len(data) > STATEMENT_MAX:
        raise StatementError("statement exceeds 4096 bytes")
    return data


def load_statement_bytes(path):
    data = read_capped(path, STATEMENT_MAX, "statement")
    if len(data) == 0:
        die("statement is empty")
    try:
        obj = parse_json(data, "statement")
        canon = canonical_statement(obj)
    except StatementError as exc:
        die(str(exc))
    if canon != data:
        die("statement is not canonical bytes")
    return data


def require_rsa_bits(bits):
    if not isinstance(bits, int) or isinstance(bits, bool):
        die("RSA key size is not an integer")
    if bits < RSA_MIN_BITS or bits > RSA_MAX_BITS:
        die("RSA key is %d bits; need %d..%d" % (bits, RSA_MIN_BITS, RSA_MAX_BITS))


def load_rsa_private(path):
    pem = read_capped(path, 64 * 1024, "private key")
    try:
        key = serialization.load_pem_private_key(pem, password=None)
    except (ValueError, TypeError) as exc:
        die("private key rejected: %s" % exc)
    if not isinstance(key, rsa.RSAPrivateKey):
        die("private key is not RSA")
    require_rsa_bits(key.key_size)
    return key


def load_rsa_public(path):
    pem = read_capped(path, 64 * 1024, "public key")
    try:
        key = serialization.load_pem_public_key(pem)
    except (ValueError, TypeError) as exc:
        die("public key rejected: %s" % exc)
    if not isinstance(key, rsa.RSAPublicKey):
        die("public key is not RSA")
    require_rsa_bits(key.key_size)
    return key


def decode_sig(raw):
    if len(raw) > 4096:
        die("signature exceeds 4096 bytes")
    try:
        text = raw.decode("ascii").strip()
    except UnicodeDecodeError:
        die("signature is not ascii base64")
    if not re.fullmatch(r"[A-Za-z0-9+/]+={0,2}", text):
        die("signature is not base64")
    try:
        sig = base64.b64decode(text, validate=True)
    except ValueError:
        die("signature is not base64")
    if len(sig) < 384 or len(sig) > 1024:
        die("signature length is not an RSA >= 3072 signature")
    return sig, text


def validate_artifact_url(url, artifact_sha256):
    if not isinstance(url, str) or len(url) > 2048:
        raise StatementError("artifact_url length")
    if ".." in url:
        raise StatementError("artifact_url path is not allowed")
    if not re.fullmatch(r"https://cdn\.r5flowstate\.org(/[A-Za-z0-9._~-]+)+", url):
        raise StatementError("artifact_url must be https on %s" % CAS_HOST)
    segments = url.split("/")[3:]
    if not segments or any(seg == "" or seg == "." or seg == ".." for seg in segments):
        raise StatementError("artifact_url path is not allowed")
    name = segments[-1]
    ext = ""
    if name == artifact_sha256:
        return
    prefix = artifact_sha256 + "."
    if name.startswith(prefix):
        ext = name[len(prefix):]
        if re.fullmatch(r"[A-Za-z0-9]{1,8}", ext):
            return
    raise StatementError("artifact_url must end with /<artifact_sha256>[.<ext>]")


def write_new(path, data):
    try:
        fd = os.open(str(path), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    except FileExistsError:
        die("refusing to overwrite %s" % path)
    except OSError:
        die("refusing to overwrite %s" % path)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)


def cmd_keygen(args):
    if not KEY_ID_RE.fullmatch(args.key_id):
        die("key-id must match [a-z0-9]{3,8}")
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    priv_path = out / ("%s.priv.pem" % args.key_id)
    pub_path = out / ("%s.pub.pem" % args.key_id)
    if priv_path.exists() or pub_path.exists():
        die("refusing to overwrite %s" % out)
    key = rsa.generate_private_key(public_exponent=65537, key_size=3072)
    priv = key.private_bytes(
        encoding=serialization.Encoding.PEM,
        format=serialization.PrivateFormat.PKCS8,
        encryption_algorithm=serialization.NoEncryption(),
    )
    pub = key.public_key().public_bytes(
        encoding=serialization.Encoding.PEM,
        format=serialization.PublicFormat.SubjectPublicKeyInfo,
    )
    write_new(priv_path, priv)
    try:
        write_new(pub_path, pub)
    except SystemExit:
        try:
            priv_path.unlink()
        except OSError:
            pass
        raise
    warn("%s is a private key and must stay offline" % priv_path)
    print("wrote %s" % priv_path)
    print("wrote %s" % pub_path)


def load_build(path):
    data = read_capped(path, 64 * 1024, "build record")
    try:
        obj = parse_json(data, "build record")
    except StatementError as exc:
        die(str(exc))
    need = ("id", "version", "tier", "source_sha256", "artifact_sha256", "artifact_size")
    for key in need:
        if key not in obj:
            die("build record missing %s" % key)
    return obj


def split_multi(values):
    out = []
    for value in values or []:
        for part in str(value).split(","):
            part = part.strip()
            if part:
                out.append(part)
    return out


def cmd_statement(args):
    if len(args.build) != 2:
        die("statement needs exactly two --build records")
    a = load_build(args.build[0])
    b = load_build(args.build[1])
    for key in ("id", "version", "tier", "source_sha256", "artifact_sha256", "artifact_size"):
        if a[key] != b[key]:
            die("build records disagree on %s" % key)
    if args.builder_a == args.builder_b:
        die("builder names must be distinct")
    fields = Obj()
    fields.order = list(STATEMENT_KEYS)
    fields["v"] = 1
    fields["id"] = a["id"]
    fields["version"] = a["version"]
    fields["tier"] = a["tier"]
    fields["realm"] = args.realm
    fields["first_party"] = bool(args.first_party)
    fields["api"] = args.api
    fields["caps"] = split_multi(args.caps)
    fields["artifact_sha256"] = a["artifact_sha256"]
    fields["artifact_size"] = a["artifact_size"]
    fields["source_sha256"] = a["source_sha256"]
    fields["builders"] = [args.builder_a, args.builder_b]
    fields["approved_by"] = split_multi(args.approved_by)
    try:
        data = canonical_statement(fields)
    except StatementError as exc:
        die(str(exc))
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(data)
    print("wrote %s (%d bytes)" % (out, len(data)))


def cmd_sign(args):
    key = load_rsa_private(args.key)
    data = load_statement_bytes(args.statement)
    sig = key.sign(data, padding.PKCS1v15(), hashes.SHA256())
    text = base64.b64encode(sig).decode("ascii")
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes((text + "\n").encode("ascii"))
    print("wrote %s" % out)


def cmd_verify(args):
    key = load_rsa_public(args.pub)
    data = load_statement_bytes(args.statement)
    sig, _text = decode_sig(read_capped(args.sig, 4096, "signature"))
    if len(sig) != key.key_size // 8:
        die("signature length does not match the public key")
    try:
        key.verify(sig, data, padding.PKCS1v15(), hashes.SHA256())
    except Exception:
        die("signature did not verify")
    print("ok")


def cmd_entry(args):
    data = load_statement_bytes(args.statement)
    sig, _text = decode_sig(read_capped(args.sig, 4096, "signature"))
    try:
        obj = parse_json(data, "statement")
        validate_artifact_url(args.url, obj["artifact_sha256"])
    except StatementError as exc:
        die(str(exc))
    if not KEY_ID_RE.fullmatch(args.key_id):
        die("key-id must match [a-z0-9]{3,8}")
    entry = {
        "key_id": args.key_id,
        "statement": base64.b64encode(data).decode("ascii"),
        "sig": base64.b64encode(sig).decode("ascii"),
        "artifact_url": args.url,
    }
    print(json.dumps(entry, ensure_ascii=True, separators=(",", ":")))


def main(argv):
    parser = argparse.ArgumentParser(description="Sign Cafe plugin statements")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("keygen")
    p.add_argument("--out", required=True)
    p.add_argument("--key-id", required=True)
    p.set_defaults(func=cmd_keygen)

    p = sub.add_parser("statement")
    p.add_argument("--build", action="append", required=True)
    p.add_argument("--builder-a", required=True)
    p.add_argument("--builder-b", required=True)
    p.add_argument("--realm", required=True)
    p.add_argument("--caps", action="append", required=True)
    p.add_argument("--approved-by", action="append", required=True)
    p.add_argument("--first-party", action="store_true")
    p.add_argument("--api", type=int, default=1)
    p.add_argument("--out", required=True)
    p.set_defaults(func=cmd_statement)

    p = sub.add_parser("sign")
    p.add_argument("--key", required=True)
    p.add_argument("--statement", required=True)
    p.add_argument("--out", required=True)
    p.set_defaults(func=cmd_sign)

    p = sub.add_parser("verify")
    p.add_argument("--pub", required=True)
    p.add_argument("--statement", required=True)
    p.add_argument("--sig", required=True)
    p.set_defaults(func=cmd_verify)

    p = sub.add_parser("entry")
    p.add_argument("--statement", required=True)
    p.add_argument("--sig", required=True)
    p.add_argument("--url", required=True)
    p.add_argument("--key-id", default="plg1")
    p.set_defaults(func=cmd_entry)

    args = parser.parse_args(argv)
    args.func(args)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except BrokenPipeError:
        sys.exit(1)
