# Line-by-line Python model of the JSON encode/decode logic in
# sh_flowstate_api.gnut, with fuzz round trips. The C++ token stream and
# ModScript_JsonQuote are tested in api_tests.cpp.
import json
import math
import random
import struct
import sys

MAX_TEXT = 1024 * 1024
MAX_DEPTH = 32


def f32(x):
    return struct.unpack("f", struct.pack("f", float(x)))[0]


def is_finite_f32(x):
    return x == x and x - x == 0.0 and math.isfinite(x)


def float_text(f):
    if not is_finite_f32(f):
        return "null"
    s = format(f32(f), ".9g")
    if "." not in s and "e" not in s and "E" not in s:
        s += ".0"
    return s


def json_quote_bytes(data):
    # Mirrors ModScript_JsonQuote: UTF-8 decoded, invalid bytes -> U+FFFD.
    out = ['"']
    i = 0
    n = len(data)
    while i < n:
        c = data[i]
        cp = None
        step = 1
        if c < 0x80:
            cp = c
        elif 0xC2 <= c <= 0xDF and i + 1 < n and (data[i + 1] & 0xC0) == 0x80:
            cp = ((c & 0x1F) << 6) | (data[i + 1] & 0x3F)
            step = 2
        elif 0xE0 <= c <= 0xEF and i + 2 < n and (data[i + 1] & 0xC0) == 0x80 and (data[i + 2] & 0xC0) == 0x80:
            v = ((c & 0x0F) << 12) | ((data[i + 1] & 0x3F) << 6) | (data[i + 2] & 0x3F)
            if v >= 0x800 and not (0xD800 <= v <= 0xDFFF):
                cp = v
                step = 3
        elif 0xF0 <= c <= 0xF4 and i + 3 < n and all((data[i + k] & 0xC0) == 0x80 for k in (1, 2, 3)):
            v = ((c & 0x07) << 18) | ((data[i + 1] & 0x3F) << 12) | ((data[i + 2] & 0x3F) << 6) | (data[i + 3] & 0x3F)
            if 0x10000 <= v <= 0x10FFFF:
                cp = v
                step = 4
        if cp is None:
            cp = 0xFFFD
            step = 1
        i += step
        if cp == 0x22:
            out.append('\\"')
        elif cp == 0x5C:
            out.append("\\\\")
        elif cp == 0x08:
            out.append("\\b")
        elif cp == 0x0C:
            out.append("\\f")
        elif cp == 0x0A:
            out.append("\\n")
        elif cp == 0x0D:
            out.append("\\r")
        elif cp == 0x09:
            out.append("\\t")
        elif 0x20 <= cp <= 0x7E:
            out.append(chr(cp))
        elif cp <= 0xFFFF:
            out.append("\\u%04x" % cp)
        else:
            v = cp - 0x10000
            out.append("\\u%04x\\u%04x" % (0xD800 + (v >> 10), 0xDC00 + (v & 0x3FF)))
    out.append('"')
    return "".join(out)


def json_quote(text):
    return json_quote_bytes(text.encode("utf-8", "surrogatepass"))


class Vec:
    def __init__(self, x, y, z):
        self.x, self.y, self.z = x, y, z


class EncodeFail(Exception):
    def __init__(self, why):
        self.why = why


def model_encode(value):
    parts = []
    total = [0]

    def add(part):
        nl = total[0] + len(part)
        if nl > MAX_TEXT:
            raise EncodeFail("size")
        total[0] = nl
        parts.append(part)

    def enc(v, depth):
        if depth > MAX_DEPTH:
            raise EncodeFail("depth")
        if v is None:
            add("null")
            return
        if isinstance(v, bool):
            add("true" if v else "false")
            return
        if isinstance(v, int):
            add("%d" % v)
            return
        if isinstance(v, float):
            add(float_text(v))
            return
        if isinstance(v, str):
            add(json_quote(v))
            return
        if isinstance(v, Vec):
            add("[")
            add(float_text(v.x))
            add(",")
            add(float_text(v.y))
            add(",")
            add(float_text(v.z))
            add("]")
            return
        if isinstance(v, list):
            add("[")
            for i, item in enumerate(v):
                if i:
                    add(",")
                enc(item, depth + 1)
            add("]")
            return
        if isinstance(v, dict):
            pairs = []
            for k, val in v.items():
                if isinstance(k, str):
                    kt = k
                elif isinstance(k, int) and not isinstance(k, bool):
                    kt = "%d" % k
                else:
                    raise EncodeFail("keytype")
                pairs.append((kt, val))
            pairs.sort(key=lambda p: p[0])
            add("{")
            for i, (kt, val) in enumerate(pairs):
                if i:
                    add(",")
                add(json_quote(kt))
                add(":")
                enc(val, depth + 1)
            add("}")
            return
        raise EncodeFail("type")

    try:
        enc(value, 0)
        return "".join(parts)
    except EncodeFail as e:
        return ""


def model_decode_tokens(tokens):
    root = None
    have_root = False
    containers = []
    keys = []
    is_obj = []

    for tok in tokens:
        kind = tok[0]
        body = tok[1:]
        if kind in "{[":
            if len(containers) >= 33:
                return None
            container = {} if kind == "{" else []
            if not have_root:
                root = container
                have_root = True
            elif containers:
                parent = containers[-1]
                if is_obj[-1]:
                    parent[keys[-1]] = container
                    keys[-1] = ""
                else:
                    parent.append(container)
            containers.append(container)
            keys.append("")
            is_obj.append(kind == "{")
        elif kind in "}]":
            if not containers:
                return None
            if is_obj[-1] != (kind == "}"):
                return None
            containers.pop()
            keys.pop()
            is_obj.pop()
        elif kind == "k":
            if not containers or not is_obj[-1]:
                return None
            keys[-1] = body
        else:
            if len(containers) > 32:
                return None
            if kind == "s":
                value = body
            elif kind == "i":
                value = int(body)
            elif kind == "f":
                value = f32(float(body))
            elif kind == "t":
                value = True
            elif kind == "F":
                value = False
            elif kind == "n":
                value = None
            else:
                return None
            if not have_root:
                root = value
                have_root = True
            elif containers:
                parent = containers[-1]
                if is_obj[-1]:
                    parent[keys[-1]] = value
                    keys[-1] = ""
                else:
                    parent.append(value)
            else:
                return None
    if not have_root:
        return None
    return root


class Tokenizer:
    def __init__(self, text):
        self.s = text
        self.i = 0
        self.n = len(text)
        self.tokens = []

    def fail(self):
        raise ValueError("bad json")

    def ws(self):
        while self.i < self.n and self.s[self.i] in " \t\r\n":
            self.i += 1

    def string_value(self):
        self.ws()
        if self.i >= self.n or self.s[self.i] != '"':
            self.fail()
        start = self.i
        j = self.i + 1
        while j < self.n:
            if self.s[j] == "\\":
                j += 2
                continue
            if self.s[j] == '"':
                break
            j += 1
        if j >= self.n:
            self.fail()
        raw = self.s[start:j + 1]
        self.i = j + 1
        try:
            val = json.loads(raw)
        except Exception:
            self.fail()
        if "\x00" in val:
            self.fail()
        return val

    def number_token(self):
        self.ws()
        start = self.i
        j = self.i
        if j < self.n and self.s[j] == "-":
            j += 1
        while j < self.n and self.s[j].isdigit():
            j += 1
        is_float = False
        if j < self.n and self.s[j] == ".":
            is_float = True
            j += 1
            while j < self.n and self.s[j].isdigit():
                j += 1
        if j < self.n and self.s[j] in "eE":
            is_float = True
            j += 1
            if j < self.n and self.s[j] in "+-":
                j += 1
            while j < self.n and self.s[j].isdigit():
                j += 1
        if j == start:
            self.fail()
        num = self.s[start:j]
        self.i = j
        try:
            if is_float:
                d = float(num)
                if not math.isfinite(d) or abs(d) > 3.402823466e38:
                    self.fail()
                return "f" + float_text(f32(d))
            n = int(num)
            if -2147483648 <= n <= 2147483647:
                return "i%d" % n
            d = f32(float(n))
            if not is_finite_f32(d):
                self.fail()
            return "f" + float_text(d)
        except (ValueError, OverflowError):
            self.fail()

    def parse_value(self, depth):
        self.ws()
        if self.i >= self.n:
            self.fail()
        c = self.s[self.i]
        if c == "{":
            self.i += 1
            self.tokens.append("{")
            self.ws()
            if self.i < self.n and self.s[self.i] == "}":
                self.i += 1
                self.tokens.append("}")
                return
            while True:
                k = self.string_value()
                self.tokens.append("k" + k)
                self.ws()
                if self.i >= self.n or self.s[self.i] != ":":
                    self.fail()
                self.i += 1
                self.parse_value(depth + 1)
                self.ws()
                if self.i < self.n and self.s[self.i] == ",":
                    self.i += 1
                    continue
                if self.i < self.n and self.s[self.i] == "}":
                    self.i += 1
                    self.tokens.append("}")
                    return
                self.fail()
        if c == "[":
            self.i += 1
            self.tokens.append("[")
            self.ws()
            if self.i < self.n and self.s[self.i] == "]":
                self.i += 1
                self.tokens.append("]")
                return
            while True:
                self.parse_value(depth + 1)
                self.ws()
                if self.i < self.n and self.s[self.i] == ",":
                    self.i += 1
                    continue
                if self.i < self.n and self.s[self.i] == "]":
                    self.i += 1
                    self.tokens.append("]")
                    return
                self.fail()
        if c == '"':
            v = self.string_value()
            self.tokens.append("s" + v)
            return
        if self.s.startswith("true", self.i):
            self.i += 4
            self.tokens.append("t")
            return
        if self.s.startswith("false", self.i):
            self.i += 5
            self.tokens.append("F")
            return
        if self.s.startswith("null", self.i):
            self.i += 4
            self.tokens.append("n")
            return
        self.tokens.append(self.number_token())

    def run(self):
        self.parse_value(0)
        self.ws()
        if self.i != self.n:
            self.fail()
        return self.tokens


def model_decode(text):
    if not isinstance(text, str) or len(text.encode("utf-8")) > MAX_TEXT:
        return None
    try:
        tokens = Tokenizer(text).run()
    except ValueError:
        return None
    # Depth check like ModScriptHub::JsonTokenValueOk.
    return model_decode_tokens(tokens)


def normalize(v):
    if isinstance(v, bool) or v is None or isinstance(v, str) or isinstance(v, int) and not isinstance(v, bool):
        return v
    if isinstance(v, float):
        return f32(v)
    if isinstance(v, Vec):
        return [f32(v.x), f32(v.y), f32(v.z)]
    if isinstance(v, list):
        return [normalize(x) for x in v]
    if isinstance(v, dict):
        out = {}
        for k, val in v.items():
            kt = k if isinstance(k, str) else "%d" % k
            out[kt] = normalize(val)
        return out
    return v


failures = []


def check(name, ok, detail=""):
    if not ok:
        failures.append((name, detail))
        print("FAIL %s %s" % (name, detail))


def rand_string(rng):
    pool = ["a", "b", "Z", "0", " ", "\n", "\t", "\"", "\\", "\x01", "\u00e9", "\u20ac", "\U0001F600"]
    return "".join(rng.choice(pool) for _ in range(rng.randint(0, 8)))


def rand_float(rng):
    vals = [0.0, -0.0, 1.0, -1.0, 2.5, 0.1, 0.5, 123.25, 1e10, -3.5, 1000000.0]
    return vals[rng.randint(0, len(vals) - 1)]


def rand_value(rng, depth, allow_bad=False):
    choices = ["null", "bool", "int", "float", "str"]
    if depth < 5:
        choices += ["list", "dict", "vec"]
    if allow_bad and rng.random() < 0.02:
        return Tokenizer  # unsupported type stand-in
    t = rng.choice(choices)
    if t == "null":
        return None
    if t == "bool":
        return rng.choice([True, False])
    if t == "int":
        return rng.choice([0, 1, -1, 42, -2147483648, 2147483647, rng.randint(-100000, 100000)])
    if t == "float":
        return rand_float(rng)
    if t == "str":
        return rand_string(rng)
    if t == "vec":
        return Vec(rand_float(rng), rand_float(rng), rand_float(rng))
    if t == "list":
        return [rand_value(rng, depth + 1) for _ in range(rng.randint(0, 4))]
    d = {}
    for i in range(rng.randint(0, 5)):
        if rng.random() < 0.3:
            k = rng.randint(0, 100000)
        else:
            k = rand_string(rng)
        d[k] = rand_value(rng, depth + 1)
    # unique stringified keys for clean round trip expectations
    seen = {}
    for k, val in d.items():
        kt = k if isinstance(k, str) else "%d" % k
        seen[kt] = val
    return seen


def main():
    random.seed(12345)
    # Fixed edge cases.
    check("encode 1.0", model_encode(1.0) == "1.0", model_encode(1.0))
    check("encode sorted", model_encode({"b": 1, "a": 2}) == '{"a":2,"b":1}', model_encode({"b": 1, "a": 2}))
    check("encode int key", model_encode({5: "x"}) == '{"5":"x"}', model_encode({5: "x"}))
    check("encode vector", model_encode(Vec(1.0, 2.0, 3.0)) == "[1.0,2.0,3.0]", model_encode(Vec(1.0, 2.0, 3.0)))
    check("decode dup", model_decode('{"a":1,"a":2}') == {"a": 2})
    check("decode bigint", isinstance(model_decode("2147483648"), float))
    check("decode bad", model_decode("not json") is None)
    deep32 = "[" * 32 + "1" + "]" * 32
    deep33 = "[" * 33 + "1" + "]" * 33
    check("decode depth 32", model_decode(deep32) is not None)
    check("decode depth 33", model_decode(deep33) is None)
    deepv = 1
    for _ in range(33):
        deepv = [deepv]
    check("encode depth 33", model_encode(deepv) == "")
    check("encode unsupported", model_encode(Tokenizer) == "")
    check("quote emoji", json_quote("\U0001F600") == '"\\ud83d\\ude00"')
    check("quote controls", json_quote("a\n\x01") == '"a\\n\\u0001"')
    check("quote invalid", json_quote_bytes(b"\x80") == '"\\ufffd"')

    rng = random.Random(12345)
    for i in range(400):
        v = rand_value(rng, 0)
        text = model_encode(v)
        check("fuzz encode %d" % i, text != "", text)
        dec = model_decode(text)
        check("fuzz round %d" % i, dec == normalize(v), "v=%r text=%r dec=%r" % (v, text, dec))
        # Encode the decoded value again: stable canonical form.
        text2 = model_encode(dec)
        check("fuzz stable %d" % i, text2 == text, "text=%r text2=%r" % (text, text2))

    if failures:
        print("FAILED %d" % len(failures))
        return 1
    print("MODEL OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
