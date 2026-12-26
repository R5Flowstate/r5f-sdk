"""Generates the S30 script API reference from source.

    py -I tools/script_api/gen.py [--check] [--platform DIR]

Outputs docs/script-api/api.json and Markdown pages (all, by VM, by family).
Hand-written notes and examples live in notes.json next to this file; every
public Flowstate_, ModJson_, ModFile_ and ModHttp_ entry must have one.
"""
import argparse
import bisect
import json
import os
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SDK = HERE.parents[1]
OUT = SDK / "docs" / "script-api"
NOTES = HERE / "notes.json"
VM_ORDER = ("SERVER", "CLIENT", "UI")
SINCE = "s30.1"
NOTE_PREFIXES = ("Flowstate_", "ModJson_", "ModFile_", "ModHttp_")


def ascii_text(s):
    if s is None:
        return ""
    s = str(s)
    s = s.replace("\r\n", "\n").replace("\r", "\n")
    return s.encode("ascii", "replace").decode("ascii")


def norm_space(s):
    return re.sub(r"\s+", " ", ascii_text(s)).strip()


def clean_help(s):
    s = re.sub(r"https?://[^\s\"'<>]+", "[link]", s or "")
    s = re.sub(r"\b(?:\d{1,3}\.){3}\d{1,3}\b", "[address]", s)
    return s


def family_for(name, kind, source, unknown=False):
    if unknown:
        return "Stock natives"
    low = name.lower()
    if name.startswith("ModJson_"):
        return "ModJson"
    if name.startswith("ModFile_"):
        return "ModFile"
    if name.startswith("ModHttp_"):
        return "ModHttp"
    if "flowstate" in low:
        return "Flowstate"
    if kind == "method":
        return "Class methods"
    if kind == "script":
        rel = source[len("scripts/vscripts/"):] if source.startswith("scripts/vscripts/") else source
        parts = rel.split("/")
        if len(parts) > 1:
            return parts[0]
        return "core"
    prefix = name.split("_", 1)[0] if "_" in name else ""
    generic = {
        "Get", "Set", "Is", "Has", "Clear", "Add", "Remove", "Create", "Destroy",
        "Send", "Request", "Refresh", "Register", "Unregister", "Open", "Close",
        "Read", "Write", "Run", "Start", "Stop", "Play", "Print", "Find", "Update",
        "Try", "Validate", "Trigger", "Enable", "Disable", "Load", "Save", "Reset",
        "Delete", "Free", "Show", "Hide", "Client", "Server", "Script", "Utility",
        "Precache", "Rpc", "Alloc", "Log", "Apply", "Begin", "End", "Process",
        "Handle", "On", "New", "Push", "Pop", "Bind", "Call", "Make", "Do",
        "Give", "Take", "Use", "Spawn", "Kill", "Place", "Move", "Attach", "Detach",
    }
    if prefix and len(prefix) >= 3 and prefix.lower() not in {g.lower() for g in generic}:
        return prefix.lower()
    stem = Path(source).stem
    for suf in ("_natives", "_native", "_sdk", "_s30", "_client", "_server", "_sv"):
        if stem.endswith(suf) and len(stem) > len(suf):
            stem = stem[:-len(suf)]
            break
    return stem if stem else "Engine"


def sanitize_slug(text):
    slug = re.sub(r"[^A-Za-z0-9_.-]+", "_", text).strip("_").lower()
    return slug or "other"


# ---------------------------------------------------------------------------
# C++ source scanning
# ---------------------------------------------------------------------------

def cpp_strip(text):
    """Blank comments and preprocessor directives, keeping offsets and strings."""
    out = []
    i = 0
    n = len(text)
    line_start = True
    while i < n:
        c = text[i]
        if c == "\n":
            out.append(c)
            line_start = True
            i += 1
            continue
        if line_start and c in " \t":
            out.append(c)
            i += 1
            continue
        if line_start and c == "#":
            j = text.find("\n", i)
            if j < 0:
                j = n
            # keep newlines inside continued directives
            seg = text[i:j]
            while seg.endswith("\\") and j < n:
                j2 = text.find("\n", j + 1)
                if j2 < 0:
                    j2 = n
                seg = seg + text[j:j2]
                j = j2
            for ch in text[i:j]:
                out.append(ch if ch == "\n" else " ")
            i = j
            continue
        line_start = False
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            if j < 0:
                j = n
            out.append(" " * (j - i))
            i = j
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for ch in text[i:j]:
                out.append(ch if ch == "\n" else " ")
            i = j
            continue
        if c in "\"'":
            q = c
            out.append(c)
            i += 1
            while i < n:
                ch = text[i]
                out.append(ch)
                if ch == "\\" and i + 1 < n:
                    i += 1
                    out.append(text[i])
                    i += 1
                    continue
                i += 1
                if ch == q:
                    break
            continue
        out.append(c)
        i += 1
    return "".join(out)


def c_unescape(s):
    try:
        return bytes(s, "utf-8").decode("unicode_escape")
    except Exception:
        return s


def read_c_strings(segment):
    return [c_unescape(m.group(1)) for m in re.finditer(r'"((?:\\.|[^"\\])*)"', segment)]


def split_args(text, open_pos):
    """Split the argument list whose '(' is at open_pos. Returns (args, end_pos)."""
    depth = 0
    n = len(text)
    i = open_pos
    start = None
    args = []
    in_str = None
    while i < n:
        c = text[i]
        if in_str:
            if c == "\\" and i + 1 < n:
                i += 2
                continue
            if c == in_str:
                in_str = None
            i += 1
            continue
        if c in "\"'":
            in_str = c
            i += 1
            continue
        if c == "(":
            if depth == 0:
                start = i + 1
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                args.append(text[start:i])
                return args, i + 1
        elif c == "," and depth == 1:
            args.append(text[start:i])
            start = i + 1
        i += 1
    return args, n


def cpp_function_spans(stripped):
    """Coarse top-level function spans: list of (start, end, name)."""
    spans = []
    n = len(stripped)
    depth = 0
    stack = []
    last_boundary = 0
    i = 0
    while i < n:
        c = stripped[i]
        if c == "{":
            if depth == 0:
                head = stripped[last_boundary:i]
                m = None
                for mm in re.finditer(r"([A-Za-z_]\w*)\s*\([^;{}]*\)\s*(?:const\s*)?$", head):
                    m = mm
                if m and "=" not in head.split(m.group(1))[0]:
                    stack.append((m.group(1), i))
                else:
                    stack.append((None, i))
            else:
                stack.append((None, i))
            depth += 1
        elif c == "}":
            depth = max(0, depth - 1)
            if stack:
                name, start = stack.pop()
                if name is not None:
                    spans.append((start, i + 1, name))
            last_boundary = i + 1
        elif c == ";" and depth == 0:
            last_boundary = i + 1
        i += 1
    spans.sort()
    return spans


def container_at(spans, pos, starts):
    idx = bisect.bisect_right(starts, pos) - 1
    for j in range(idx, max(-1, idx - 3), -1):
        s, e, name = spans[j]
        if s <= pos < e:
            return name
    return ""


def vm_from_function(fn_name):
    low = fn_name.lower()
    if "uifunction" in low or "registerui" in low or low.endswith("ui"):
        return {"UI"}
    if "clientfunction" in low or "registerclient" in low:
        return {"CLIENT"}
    if "serverfunction" in low or "registerserver" in low or "registeronvm" in low:
        return {"SERVER"}
    return set()


def cpp_file_vm_default(rel, fn_name):
    vms = vm_from_function(fn_name)
    if vms:
        # Client/UI-only helpers: never assign SERVER to a client function.
        return vms
    p = rel.replace("\\", "/")
    if p.startswith("src/game/client/") or p.startswith("src/core_s30/"):
        return {"CLIENT"}
    if p.startswith("src/game/shared/"):
        return {"SERVER", "CLIENT", "UI"}
    return {"SERVER"}


CLASS_BY_VAR = {
    "entityStruct": "entity",
    "pEntityStruct": "entity",
    "g_serverScriptEntityStruct": "entity",
    "playerStruct": "player",
    "pPlayerStruct": "player",
    "g_serverScriptPlayerStruct": "player",
    "combatCharStruct": "combatCharacter",
    "combatCharacterStruct": "combatCharacter",
    "bccStruct": "combatCharacter",
    "g_serverScriptCombatCharacterStruct": "combatCharacter",
    "weaponStruct": "weapon",
    "g_serverScriptWeaponStruct": "weapon",
    "projectileStruct": "projectile",
    "g_serverScriptProjectileStruct": "projectile",
    "titanSoulStruct": "titanSoul",
    "g_serverScriptTitanSoulStruct": "titanSoul",
    "aiStruct": "ai",
    "g_serverScriptAIStruct": "ai",
    "spawnpointStruct": "spawnpoint",
    "g_serverScriptSpawnpointStruct": "spawnpoint",
    "playerDecoyStruct": "playerDecoy",
    "g_serverScriptPlayerDecoyStruct": "playerDecoy",
    "firstPersonProxyStruct": "firstPersonProxy",
    "g_serverScriptFirstPersonProxyStruct": "firstPersonProxy",
}


FN_CLASS = {
    "SMT_RegisterFunctions": "CScriptMover",
    "Hook_Script_RegisterAnimatingClassFuncs": "CBaseAnimating",
    "Missile_RegisterScriptClass": "CBaseMissile",
}


def class_from_receiver(receiver, fn_name, source_text, pos):
    if receiver in CLASS_BY_VAR:
        return CLASS_BY_VAR[receiver]
    if fn_name in FN_CLASS:
        return FN_CLASS[fn_name]
    low = fn_name.lower()
    if "animating" in low:
        return "CBaseAnimating"
    if "scriptmover" in low:
        return "CScriptMover"
    if "missile" in low:
        return "CBaseMissile"
    if "weapon" in low:
        return "weapon"
    if "player" in low:
        return "player"
    if "entity" in low:
        return "entity"
    return receiver


def parse_cpp_entries(sdk_root):
    entries = []
    src_root = sdk_root / "src"
    for path in sorted(src_root.rglob("*")):
        if path.suffix.lower() not in (".cpp", ".h"):
            continue
        rel = path.relative_to(sdk_root).as_posix()
        if rel.startswith("src/thirdparty/"):
            continue
        raw = path.read_text(encoding="utf-8", errors="replace")
        if not any(k in raw for k in ("S30Natives_Add", "SCRIPTFUNC_NAMED", "Script_RegisterFuncNamed", "->AddFunction(")):
            continue
        text = cpp_strip(raw)
        spans = cpp_function_spans(text)
        starts = [s for s, _, _ in spans]

        def add_entry(kind, name, ret, params, help_text, vms, cls=None):
            if not name or not vms or not ret:
                return
            entries.append({
                "kind": kind,
                "name": name,
                "class": cls or "",
                "return": norm_space(ret),
                "params": norm_space(params),
                "help": norm_space(help_text),
                "source": rel,
                "vms": set(vms),
                "symbol": "function",
                "members": [],
                "value": "",
                "since": SINCE if name.startswith("Flowstate_") else "",
            })

        # Native tables (ModScriptNative_t s_natives[])
        tbl = re.search(r"ModScriptNative_t\s+s_natives\s*\[\s*\]\s*=\s*\{", text)
        if tbl:
            i = tbl.end()
            depth = 1
            while i < len(text) and depth:
                if text[i] == "{":
                    depth += 1
                elif text[i] == "}":
                    depth -= 1
                i += 1
            body = text[tbl.end():i - 1]
            table_vms = {"SERVER"} if "vscript/mod_script_natives" in rel.replace("\\", "/") else {"CLIENT", "UI"}
            for m in re.finditer(r'\{\s*"([^"]+)"\s*,\s*"([^"]*)"\s*,\s*"([^"]*)"\s*,[^{}]+\}', body):
                add_entry("native", c_unescape(m.group(1)), c_unescape(m.group(2)),
                          c_unescape(m.group(3)), "", table_vms)

        # S30Natives_Add
        for m in re.finditer(r"\bS30Natives_Add\s*\(", text):
            args, _ = split_args(text, m.end() - 1)
            if len(args) < 5:
                continue
            vm_expr = args[0]
            strs = read_c_strings(args[1]) + read_c_strings(args[2]) + read_c_strings(args[3])
            if len(strs) < 3 or "S30_VM" not in vm_expr:
                continue
            if not (re.search(r"^\s*\"", args[1]) and re.search(r"^\s*\"", args[2]) and re.search(r"^\s*\"", args[3])):
                continue
            vms = set()
            if "S30_VM_CLIENT" in vm_expr:
                vms.add("CLIENT")
            if "S30_VM_UI" in vm_expr:
                vms.add("UI")
            add_entry("native", c_unescape(strs[0]), c_unescape(strs[1]), c_unescape(strs[2]), "", vms)

        # DEFINE_*_SCRIPTFUNC_NAMED
        for m in re.finditer(r"\bDEFINE_(SERVER|CLIENT|UI|SHARED)_SCRIPTFUNC_NAMED\s*\(", text):
            kind_vm = m.group(1)
            args, _ = split_args(text, m.end() - 1)
            if len(args) < 6:
                continue
            name = args[1].strip()
            if not re.match(r"^[A-Za-z_]\w*$", name):
                continue
            strs = read_c_strings(args[2]) + read_c_strings(args[3]) + read_c_strings(args[4])
            if len(strs) < 3:
                continue
            vms = {"SERVER": {"SERVER"}, "CLIENT": {"CLIENT"}, "UI": {"UI"},
                   "SHARED": {"SERVER", "CLIENT", "UI"}}[kind_vm]
            add_entry("native", name, c_unescape(strs[1]), c_unescape(strs[2]), c_unescape(strs[0]), vms)

        # Script_RegisterFuncNamed and Script_RegisterFuncTC_S21
        for m in re.finditer(r"\bScript_RegisterFunc(?:Named|TC_S21)\s*\(", text):
            if m.group(0).endswith("TC_S21"):
                # S21 client late-registration calls: literal form only.
                args, _ = split_args(text, m.end() - 1)
                if len(args) < 5:
                    continue
                if not all(re.search(r"^\s*\"", a) for a in args[1:5]):
                    continue
                strs = read_c_strings(args[1]) + read_c_strings(args[2]) + read_c_strings(args[3]) + read_c_strings(args[4])
                if len(strs) < 4:
                    continue
                fn_name = container_at(spans, m.start(), starts)
                vms = cpp_file_vm_default(rel, fn_name)
                if "RegisterUIFunctions" in fn_name or "RegisterServerBrowserUI" in fn_name or "RegisterConnectionPingUI" in fn_name or "RegisterPlatformIdentityUI" in fn_name:
                    vms = {"UI"}
                elif "RegisterClient" in fn_name or "RegisterChatMuteClient" in fn_name or "RegisterNetInfoClient" in fn_name:
                    vms = {"CLIENT"}
                add_entry("native", c_unescape(strs[0]), c_unescape(strs[2]), c_unescape(strs[3]), "", vms)
                continue
            args, _ = split_args(text, m.end() - 1)
            if len(args) < 7:
                continue
            if not all(re.search(r"^\s*\"", a) for a in args[1:6]):
                continue
            strs = read_c_strings(args[1]) + read_c_strings(args[2]) + read_c_strings(args[3]) + read_c_strings(args[4]) + read_c_strings(args[5])
            if len(strs) < 5:
                continue
            fn_name = container_at(spans, m.start(), starts)
            vms = cpp_file_vm_default(rel, fn_name)
            add_entry("native", c_unescape(strs[0]), c_unescape(strs[3]), c_unescape(strs[4]),
                      c_unescape(strs[2]), vms)

        # ScriptClassDescriptor_t::AddFunction
        for m in re.finditer(r"([A-Za-z_]\w*)\s*->\s*AddFunction\s*\(", text):
            receiver = m.group(1)
            args, _ = split_args(text, m.end() - 1)
            if len(args) < 5:
                continue
            if not all(re.search(r"^\s*\"", a) for a in args[0:5]):
                continue
            strs = []
            for a in args[0:5]:
                ss = read_c_strings(a)
                strs.append(ss[0] if ss else "")
            if not strs[0]:
                continue
            fn_name = container_at(spans, m.start(), starts)
            cls = class_from_receiver(receiver, fn_name, text, m.start())
            vms = vm_from_function(fn_name) or {"SERVER"}
            add_entry("method", strs[0], strs[3], strs[4], strs[2], vms, cls)

        # Local add(...) helpers in registration functions (arsenal_prop, spike_strip_info).
        if "const auto add = [entityStruct]" in raw:
            fn_name = "ArsenalProp_RegisterScriptFunctions" if "arsenal_prop" in rel else "SpikeStripInfo_RegisterScriptFunctions"
            for m in re.finditer(r"\badd\s*\(", text):
                args, _ = split_args(text, m.end() - 1)
                if len(args) < 5 or not all(re.search(r"^\s*\"", a) for a in args[0:5]):
                    continue
                strs = [read_c_strings(a)[0] for a in args[0:5]]
                add_entry("method", strs[0], strs[3], strs[4], strs[2], {"SERVER"}, "entity")
    return entries


# ---------------------------------------------------------------------------
# Platform script scanning
# ---------------------------------------------------------------------------

def parse_when_vms(expr):
    """VM roles named by a scripts.rson When expression."""
    expr = expr.split("//", 1)[0]
    vms = set()
    for tok in ("SERVER", "CLIENT", "UI"):
        if re.search(r"\b" + tok + r"\b", expr):
            vms.add(tok)
    return vms


def parse_compile_lists(plat_root):
    """Map relative file -> set of VMs from scripts.rson (SERVER) and scripts_s30.rson."""
    vdir = plat_root / "scripts" / "vscripts"
    mapping = {}

    def load(path, only_vms):
        if not path.is_file():
            return
        text = path.read_text(encoding="utf-8", errors="replace")
        lines = text.splitlines()
        i = 0
        while i < len(lines):
            m = re.match(r'^\s*When:\s*"([^"]*)"\s*$', lines[i])
            if not m:
                i += 1
                continue
            vms = parse_when_vms(m.group(1)) & only_vms
            i += 1
            while i < len(lines) and not re.match(r'^\s*Scripts:\s*$', lines[i]):
                i += 1
            if i >= len(lines):
                break
            i += 1
            while i < len(lines) and not re.match(r'^\s*\[', lines[i]):
                i += 1
            if i >= len(lines):
                break
            i += 1
            while i < len(lines) and not re.match(r'^\s*\]', lines[i]):
                entry = lines[i].split("//", 1)[0].strip()
                if entry and not entry.startswith("#"):
                    mapping.setdefault(entry.replace("\\", "/"), set()).update(vms)
                i += 1
        return

    load(vdir / "scripts.rson", {"SERVER"})
    load(vdir / "scripts_s30.rson", {"CLIENT", "UI"})
    return mapping


class CondParser:
    def __init__(self, expr, vm):
        self.toks = re.findall(r"&&|\|\||!|\(|\)|[A-Za-z_]\w*|[0-9]+", expr)
        self.i = 0
        self.vm = vm

    def peek(self):
        return self.toks[self.i] if self.i < len(self.toks) else None

    def take(self):
        t = self.peek()
        self.i += 1
        return t

    def parse(self):
        try:
            v = self.parse_or()
        except Exception:
            return False
        return v

    def parse_or(self):
        v = self.parse_and()
        while self.peek() == "||":
            self.take()
            r = self.parse_and()
            v = v or r
        return v

    def parse_and(self):
        v = self.parse_not()
        while self.peek() == "&&":
            self.take()
            r = self.parse_not()
            v = v and r
        return v

    def parse_not(self):
        if self.peek() == "!":
            self.take()
            return not self.parse_not()
        return self.parse_atom()

    def parse_atom(self):
        t = self.take()
        if t == "(":
            v = self.parse_or()
            if self.peek() == ")":
                self.take()
            return v
        if t is None:
            return False
        if t == self.vm:
            return True
        if t in ("SERVER", "CLIENT", "UI"):
            return False
        if t.isdigit():
            return int(t) != 0
        return False


def eval_cond(expr, vm):
    expr = expr.split("//", 1)[0]
    return CondParser(expr, vm).parse()


def strip_script_code_line(line, state):
    """Blank comments and string bodies; tracks block comments in state['block']."""
    out = []
    i = 0
    n = len(line)
    while i < n:
        if state["block"]:
            j = line.find("*/", i)
            if j < 0:
                out.append(" " * (n - i))
                break
            out.append(" " * (j + 2 - i))
            i = j + 2
            state["block"] = False
            continue
        c = line[i]
        if c == "/" and i + 1 < n and line[i + 1] == "/":
            out.append(" " * (n - i))
            break
        if c == "/" and i + 1 < n and line[i + 1] == "*":
            j = line.find("*/", i + 2)
            if j < 0:
                out.append(" " * (n - i))
                state["block"] = True
                break
            out.append(" " * (j + 2 - i))
            i = j + 2
            continue
        if c in "\"'@":
            if c == "@" and i + 1 < n and line[i + 1] == '"':
                out.append("  ")
                i += 2
                while i < n:
                    ch = line[i]
                    if ch == '"':
                        if i + 1 < n and line[i + 1] == '"':
                            out.append("  ")
                            i += 2
                            continue
                        out.append('"')
                        i += 1
                        break
                    out.append(" ")
                    i += 1
                continue
            out.append(c)
            i += 1
            while i < n:
                ch = line[i]
                if ch == "\\" and i + 1 < n:
                    out.append("  ")
                    i += 2
                    continue
                if ch == c:
                    out.append(c)
                    i += 1
                    break
                out.append(" ")
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def script_help_before(lines, idx):
    parts = []
    j = idx - 1
    while j >= 0:
        t = lines[j].strip()
        if t.startswith("//"):
            body = t.lstrip("/").strip()
            if body and not re.match(r"^[-=_*#]{3,}$", body):
                parts.append(body)
            j -= 1
            continue
        if t == "" and parts:
            break
        if t.startswith("/*") or t.startswith("*"):
            body = t.lstrip("/*").rstrip("*/").strip()
            if body and not re.match(r"^[-=_*#]{3,}$", body):
                parts.append(body)
            j -= 1
            continue
        break
    parts.reverse()
    text = " ".join(parts)
    text = re.sub(r"\s+", " ", text).strip()
    return text[:600]


def split_params(text):
    parts = []
    depth = 0
    start = 0
    in_str = None
    i = 0
    while i < len(text):
        c = text[i]
        if in_str:
            if c == "\\":
                i += 2
                continue
            if c == in_str:
                in_str = None
            i += 1
            continue
        if c in "\"'":
            in_str = c
            i += 1
            continue
        if c in "(<[":
            depth += 1
        elif c in ")]>":
            depth = max(0, depth - 1)
        elif c == "," and depth == 0:
            parts.append(text[start:i])
            start = i + 1
        i += 1
    parts.append(text[start:])
    out = [norm_space(p) for p in parts]
    return ", ".join(p for p in out if p)


def parse_script_file(path, rel, vms):
    raw = path.read_text(encoding="utf-8", errors="replace")
    lines = raw.splitlines()
    gaf = bool(re.search(r"(?m)^\s*globalize_all_functions\b", raw))
    declared_global = set()
    for ln in lines:
        m = re.match(r"^\s*global\s+function\s+([A-Za-z_]\w*)", ln)
        if m:
            declared_global.add(m.group(1))
    entries = []
    calls = {}
    for vm in sorted(vms):
        active_stack = []  # (parent_active, taken, active)
        block_state = {"block": False}
        code_lines = []
        raw_lines = []
        for idx, ln in enumerate(lines):
            stripped = ln.strip()
            if stripped.startswith("#"):
                body = stripped[1:]
                m = re.match(r"^(if|elseif|else|endif)\b(.*)$", body)
                if m:
                    kw, rest = m.group(1), m.group(2)
                    parent = active_stack[-1][2] if active_stack else True
                    if kw == "if":
                        cond = eval_cond(rest, vm) if parent else False
                        active_stack.append((parent, cond, parent and cond))
                    elif kw == "elseif":
                        if active_stack:
                            p, taken, _ = active_stack[-1]
                            cond = eval_cond(rest, vm) if (p and not taken) else False
                            active_stack[-1] = (p, taken or cond, p and not taken and cond)
                    elif kw == "else":
                        if active_stack:
                            p, taken, _ = active_stack[-1]
                            active_stack[-1] = (p, True, p and not taken)
                    elif kw == "endif":
                        if active_stack:
                            active_stack.pop()
                continue
            active = active_stack[-1][2] if active_stack else True
            if not active:
                continue
            code = strip_script_code_line(ln, block_state)
            code_lines.append((idx, code))
            raw_lines.append((idx, ln))

        for _, code in code_lines:
            for cm in re.finditer(r"(?<![.\w:])([A-Za-z_]\w*)\s*\(", code):
                nm = cm.group(1)
                if not nm[0].isupper() or nm.startswith("_"):
                    continue
                before = code[:cm.start()].rstrip()
                if before.endswith("expect"):
                    continue
                calls.setdefault(nm, set()).add(vm)

        # Scan active lines.
        i = 0
        n = len(code_lines)
        depth = 0
        global_names = set(declared_global)
        while i < n:
            orig_idx, code = code_lines[i]
            code_s = code.strip()
            if depth == 0 and code_s:
                # struct
                m = re.match(r"^global\s+struct\s+([A-Za-z_]\w*)\b", code_s)
                if m:
                    name = m.group(1)
                    help_text = script_help_before(lines, orig_idx)
                    members = []
                    j = i
                    d = 0
                    started = False
                    while j < n:
                        c2 = code_lines[j][1]
                        started = started or "{" in c2
                        for ch in c2:
                            if ch == "{":
                                d += 1
                            elif ch == "}":
                                d -= 1
                        if j > i and d == 1 and started:
                            mt = c2.strip()
                            if mt and mt not in ("{", "}"):
                                members.append(norm_space(mt))
                        if started and d <= 0:
                            break
                        j += 1
                    entries.append({
                        "kind": "script", "name": name, "class": "", "return": "",
                        "params": "", "help": help_text, "source": rel, "vms": {vm},
                        "symbol": "struct", "members": members, "value": "",
                        "since": SINCE if name.startswith("Flowstate_") else "",
                    })
                # enum
                m = re.match(r"^global\s+enum\s+([A-Za-z_]\w*)\b", code_s)
                if m:
                    name = m.group(1)
                    help_text = script_help_before(lines, orig_idx)
                    members = []
                    j = i
                    d = 0
                    started = False
                    while j < n:
                        c2 = code_lines[j][1]
                        started = started or "{" in c2
                        for ch in c2:
                            if ch == "{":
                                d += 1
                            elif ch == "}":
                                d -= 1
                        if j > i and d == 1 and started:
                            mt = c2.strip().rstrip(",")
                            if mt and mt not in ("{", "}"):
                                members.append(norm_space(mt))
                        if started and d <= 0:
                            break
                        j += 1
                    entries.append({
                        "kind": "script", "name": name, "class": "", "return": "",
                        "params": "", "help": help_text, "source": rel, "vms": {vm},
                        "symbol": "enum", "members": members, "value": "",
                        "since": SINCE if name.startswith("Flowstate_") else "",
                    })
                # const
                m = re.match(r"^global\s+const\s+(.+?)\s+([A-Za-z_]\w*)\s*=\s*(.*)$", code_s)
                if m:
                    ctype, name, value = m.group(1).strip(), m.group(2), m.group(3).strip()
                    entries.append({
                        "kind": "script", "name": name, "class": "", "return": norm_space(ctype),
                        "params": "", "help": script_help_before(lines, orig_idx), "source": rel,
                        "vms": {vm}, "symbol": "const", "members": [], "value": norm_space(value),
                        "since": SINCE if name.startswith("Flowstate_") else "",
                    })
                # function definition
                fm = re.match(r"^(global\s+)?(.+?)\s+function\s+([A-Za-z_]\w*)\s*\(", code_s)
                if fm:
                    is_global_kw = bool(fm.group(1))
                    ret = fm.group(2).strip()
                    name = fm.group(3)
                    is_global = gaf or name in global_names or is_global_kw
                    if is_global and ret and ret not in ("global", "local"):
                        # Gather params across lines until matching ')'
                        start_line_i = i
                        sig = code_s
                        after = sig.split("function", 1)[1]
                        paren_pos = after.find("(")
                        # find matching paren in accumulated active lines
                        buf = sig
                        j = i + 1
                        while True:
                            open_idx = buf.find("(")
                            pd = 0
                            end_idx = -1
                            for k in range(open_idx, len(buf)):
                                if buf[k] == "(":
                                    pd += 1
                                elif buf[k] == ")":
                                    pd -= 1
                                    if pd == 0:
                                        end_idx = k
                                        break
                            if end_idx >= 0:
                                break
                            if j >= n:
                                break
                            buf += " " + code_lines[j][1].strip()
                            j += 1
                        if end_idx >= 0 and open_idx >= 0:
                            params = split_params(buf[open_idx + 1:end_idx])
                        else:
                            params = ""
                        entries.append({
                            "kind": "script", "name": name, "class": "", "return": norm_space(ret),
                            "params": params, "help": script_help_before(lines, orig_idx), "source": rel,
                            "vms": {vm}, "symbol": "function", "members": [], "value": "",
                            "since": SINCE if name.startswith("Flowstate_") else "",
                        })
                        # advance past header lines consumed for signature
                        # (only when they did not open the body yet)
                        i = max(i, j - 1)
                    # fall through to brace update on the final consumed? update for all lines consumed
                    # We update depth below using original line i only; recalc over span.
            # brace depth update for current line
            for ch in code:
                if ch == "{":
                    depth += 1
                elif ch == "}":
                    depth = max(0, depth - 1)
            i += 1
    return entries, calls


def parse_scripts(plat_root):
    vdir = plat_root / "scripts" / "vscripts"
    mapping = parse_compile_lists(plat_root)
    entries = []
    all_calls = {}
    all_defs = set()
    call_sources = {}
    for rel, vms in sorted(mapping.items()):
        path = vdir / rel
        if not path.is_file():
            continue
        try:
            file_entries, calls = parse_script_file(path, "scripts/vscripts/" + rel, vms)
            entries.extend(file_entries)
            for nm, cvms in calls.items():
                all_calls.setdefault(nm, set()).update(cvms)
                call_sources.setdefault(nm, rel)
        except Exception as e:
            print("warning: %s: %s" % (rel, e), file=sys.stderr)
    defined = {e["name"] for e in entries}
    for rel in sorted(mapping):
        path = vdir / rel
        if not path.is_file():
            continue
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for m in re.finditer(r"\bfunction\s+([A-Za-z_]\w*)\s*\(", text):
            defined.add(m.group(1))
        for m in re.finditer(r"\bfunction\s+[A-Za-z_]\w*::([A-Za-z_]\w*)\s*\(", text):
            defined.add(m.group(1))
    return entries, all_calls, call_sources, defined


# ---------------------------------------------------------------------------
# Merge, notes, output
# ---------------------------------------------------------------------------

def merge_entries(raw):
    groups = {}
    for e in raw:
        key = (e["kind"], e["name"], e.get("class", ""), e.get("symbol", "function"))
        groups.setdefault(key, []).append(e)
    out = []
    for key, items in groups.items():
        by_sig = {}
        for e in items:
            sig = (e["return"], e["params"], tuple(e.get("members", [])), e.get("value", ""))
            by_sig.setdefault(sig, []).append(e)
        differs = len(by_sig) > 1
        for sig, group in by_sig.items():
            vms = set()
            for g in group:
                vms |= g["vms"]
            group_sorted = sorted(group, key=lambda x: (x["source"], x["help"]))
            best_help = ""
            for g in group_sorted:
                if g["help"]:
                    best_help = g["help"]
                    break
            e = dict(group_sorted[0])
            e["vms"] = sorted(vms, key=VM_ORDER.index)
            e["help"] = clean_help(best_help)
            source = sorted(g["source"] for g in group)[0]
            e["source"] = source
            e["family"] = family_for(e["name"], e["kind"], source, bool(e.get("signature_unknown")))
            if differs:
                e["differs"] = True
            out.append(e)
    out.sort(key=lambda x: (x["name"].lower(), x["name"], x["kind"], x.get("class", ""),
                            x.get("symbol", ""), x["return"], x["params"],
                            x.get("value", ""), ",".join(x["vms"])))
    return out


def required_note_names(entries):
    return sorted({e["name"] for e in entries
                   if e["symbol"] == "function" and e["name"].startswith(NOTE_PREFIXES)})


def load_notes(entries):
    if not NOTES.is_file():
        raise SystemExit("FAIL notes.json is missing: %s" % NOTES)
    try:
        notes = json.loads(NOTES.read_text(encoding="utf-8"))
    except Exception as e:
        raise SystemExit("FAIL notes.json is not valid JSON: %s" % e)
    if not isinstance(notes, dict):
        raise SystemExit("FAIL notes.json must be an object keyed by entry name")
    known = {e["name"] for e in entries if e["symbol"] == "function"}
    problems = []
    for name in required_note_names(entries):
        item = notes.get(name)
        if not isinstance(item, dict):
            problems.append("missing note for %s" % name)
            continue
        if not isinstance(item.get("note"), str) or not item["note"].strip():
            problems.append("missing note text for %s" % name)
        if not isinstance(item.get("example"), str) or not item["example"].strip():
            problems.append("missing example for %s" % name)
    for name, item in notes.items():
        if name not in known:
            problems.append("notes.json names %s, which no longer exists" % name)
            continue
        if not isinstance(item, dict) or not isinstance(item.get("note"), str) or not isinstance(item.get("example"), str):
            problems.append("notes.json entry %s needs note and example strings" % name)
    if problems:
        raise SystemExit("FAIL notes.json: " + "; ".join(problems[:20]))
    return notes


def build_api(entries, notes):
    api_entries = []
    for e in entries:
        item = {
            "name": e["name"],
            "kind": e["kind"],
            "symbol": e["symbol"],
            "return": e["return"],
            "parameters": e["params"],
            "vms": e["vms"],
            "family": e["family"],
            "help": e["help"],
            "source": e["source"],
        }
        if e.get("class"):
            item["class"] = e["class"]
        if e.get("since"):
            item["since"] = e["since"]
        if e.get("members"):
            item["members"] = e["members"]
        if e.get("value"):
            item["value"] = e["value"]
        if e.get("differs"):
            item["differs"] = True
        if e.get("signature_unknown"):
            item["signature_unknown"] = True
        n = notes.get(e["name"])
        if n and e["symbol"] == "function":
            item["note"] = ascii_text(n["note"]).strip()
            item["example"] = ascii_text(n["example"]).strip("\n")
        api_entries.append(item)
    families = sorted({e["family"] for e in api_entries})
    return {"v": 1, "since": SINCE, "vms": list(VM_ORDER), "families": families, "entries": api_entries}


def md_escape(s):
    return ascii_text(s).replace("|", "\\|").replace("\n", " ")


def signature_of(e):
    if e["symbol"] == "struct":
        return "struct %s" % e["name"]
    if e["symbol"] == "enum":
        return "enum %s" % e["name"]
    if e["symbol"] == "const":
        return "const %s %s = %s" % (e["return"], e["name"], e.get("value", ""))
    if e.get("signature_unknown"):
        return "%s( ... )  // signature unknown" % e["name"]
    prefix = (e["return"] + " ") if e["return"] else ""
    cls = (e["class"] + ".") if e.get("class") else ""
    return "%s%s%s( %s )" % (prefix, cls, e["name"], e["parameters"])


def md_entry(e, detail=True):
    lines = []
    anchor = re.sub(r"[^A-Za-z0-9_.-]", "_", e["name"])
    lines.append('<a id="%s"></a>' % anchor)
    lines.append("### %s" % md_escape(e["name"]))
    lines.append("")
    lines.append("```")
    lines.append(ascii_text(signature_of(e)))
    lines.append("```")
    meta = ["kind %s" % e["kind"], "VM %s" % ", ".join(e["vms"]), "family %s" % md_escape(e["family"])]
    if e.get("class"):
        meta.append("class %s" % md_escape(e["class"]))
    if e.get("symbol") != "function":
        meta.append("%s" % e["symbol"])
    if e.get("since"):
        meta.append("since %s" % e["since"])
    meta.append("source `%s`" % e["source"])
    if e.get("signature_unknown"):
        meta.append("signature unknown")
    if e.get("differs"):
        meta.append("differs between VMs")
    lines.append("- " + "; ".join(meta))
    if e["help"]:
        lines.append("- " + md_escape(e["help"]))
    if e.get("symbol") in ("struct", "enum") and e.get("members"):
        lines.append("")
        lines.append("```")
        for m in e["members"]:
            lines.append(ascii_text(m))
        lines.append("```")
    if detail and e.get("note"):
        lines.append("")
        lines.append(ascii_text(e["note"]).strip())
    if detail and e.get("example"):
        lines.append("")
        lines.append("```squirrel")
        lines.append(ascii_text(e["example"]).rstrip())
        lines.append("```")
    lines.append("")
    return "\n".join(lines)


def build_markdowns(api):
    entries = api["entries"]
    out = {}
    head = "# S30 script API reference\n\n"
    out["index.md"] = (
        head
        + "Generated from the SDK and platform script sources. Do not edit by hand.\n\n"
        + "- [all entries](all.md)\n"
        + "- by VM: [SERVER](vm/SERVER.md), [CLIENT](vm/CLIENT.md), [UI](vm/UI.md)\n"
        + "- by family: see `family/`\n\n"
        + "%d entries, %d families.\n" % (len(entries), len(api["families"]))
    )
    out["all.md"] = head + "## All entries\n\n" + "\n".join(md_entry(e) for e in entries)
    for vm in VM_ORDER:
        sel = [e for e in entries if vm in e["vms"]]
        out["vm/%s.md" % vm] = head + "## %s VM (%d entries)\n\n" % (vm, len(sel)) + "\n".join(md_entry(e) for e in sel)
    for fam in api["families"]:
        sel = [e for e in entries if e["family"] == fam]
        out["family/%s.md" % sanitize_slug(fam)] = (
            head + "## Family: %s (%d entries)\n\n" % (md_escape(fam), len(sel))
            + "\n".join(md_entry(e, detail=True) for e in sel))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description="Generate the S30 script API reference")
    ap.add_argument("--check", action="store_true", help="fail when committed output is stale")
    ap.add_argument("--platform", default=os.environ.get("R5F_S30_PLATFORM") or str(SDK.parent / "s30-platform"))
    args = ap.parse_args(argv)
    plat = Path(args.platform)
    if not (plat / "scripts" / "vscripts").is_dir():
        print("FAIL platform scripts not found: %s" % plat, file=sys.stderr)
        return 1
    cpp_entries = parse_cpp_entries(SDK)
    script_entries, all_calls, call_sources, all_defs = parse_scripts(plat)
    known = {e["name"] for e in cpp_entries} | all_defs
    known |= {"String", "Int", "Float", "Bool", "Array", "Table", "Vector", "Entity", "Asset"}
    unknown_entries = []
    for nm, vms in sorted(all_calls.items()):
        if nm in known:
            continue
        rel = "scripts/vscripts/" + call_sources[nm]
        unknown_entries.append({
            "kind": "native", "name": nm, "class": "", "return": "", "params": "",
            "help": "signature unknown", "source": rel, "vms": set(vms),
            "symbol": "function", "members": [], "value": "",
            "signature_unknown": True,
            "since": SINCE if nm.startswith("Flowstate_") else "",
        })
    raw = cpp_entries + script_entries + unknown_entries
    entries = merge_entries(raw)
    notes = load_notes(entries)
    api = build_api(entries, notes)
    payload = json.dumps(api, sort_keys=True, separators=(",", ":"), ensure_ascii=True) + "\n"
    mds = build_markdowns(api)
    expected = {"api.json": payload}
    for rel, body in mds.items():
        expected[rel] = ascii_text(body).rstrip("\n") + "\n"
    if args.check:
        problems = []
        for rel, body in sorted(expected.items()):
            p = OUT / rel
            if not p.is_file():
                problems.append("missing " + rel)
            elif p.read_text(encoding="utf-8", errors="replace") != body:
                problems.append("stale " + rel)
        for sub in ("vm", "family"):
            d = OUT / sub
            if d.is_dir():
                for p in sorted(d.glob("*.md")):
                    rel = sub + "/" + p.name
                    if rel not in expected:
                        problems.append("unexpected " + rel)
        if problems:
            print("FAIL docs/script-api is stale: " + ", ".join(problems[:10]), file=sys.stderr)
            return 1
        print("OK script API reference: %d entries, %d families" % (len(entries), len(api["families"])))
        return 0
    OUT.mkdir(parents=True, exist_ok=True)
    for rel, body in expected.items():
        p = OUT / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(body, encoding="ascii", newline="\n")
    for sub in ("vm", "family"):
        d = OUT / sub
        if d.is_dir():
            for p in sorted(d.glob("*.md")):
                rel = sub + "/" + p.name
                if rel not in expected:
                    p.unlink()
    print("wrote %d files (%d entries, %d families)" % (len(expected), len(entries), len(api["families"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
