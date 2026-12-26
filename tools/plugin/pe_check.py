# x64 DLL check for native Cafe plugins.
import sys
from pathlib import Path

PE_MAX = 16 * 1024 * 1024
IMAGE_FILE_MACHINE_AMD64 = 0x8664
IMAGE_FILE_DLL = 0x2000
IMAGE_NT_OPTIONAL_HDR64_MAGIC = 0x20B
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000
DIR_EXPORT = 0
DIR_IMPORT = 1
DIR_RESOURCE = 2
DIR_TLS = 9
DIR_DELAY = 13
RT_VERSION = 16
EXPORT_NAME = b"CafePlugin_Init"


def u16(b, off):
    return int.from_bytes(b[off:off + 2], "little")


def u32(b, off):
    return int.from_bytes(b[off:off + 4], "little")


def read_rva(data, sections, rva, size):
    if size < 0 or rva < 0:
        return None
    for sec in sections:
        if sec["va"] <= rva < sec["va"] + max(sec["vsize"], sec["rawsize"]):
            delta = rva - sec["va"]
            if delta + size > sec["rawsize"]:
                return None
            off = sec["raw"] + delta
            if off < 0 or off + size > len(data):
                return None
            return data[off:off + size]
    return None


def read_cstr(data, sections, rva, cap):
    blob = read_rva(data, sections, rva, cap)
    if blob is None:
        # Walk one byte at a time so a short section still yields a name.
        chars = []
        for i in range(cap):
            one = read_rva(data, sections, rva + i, 1)
            if one is None:
                return None
            if one == b"\0":
                return bytes(chars)
            chars.append(one[0])
        return None
    end = blob.find(b"\0")
    if end < 0:
        return None
    return blob[:end]


def data_dir(opt, opt_size, index):
    off = 112 + index * 8
    if opt_size < off + 8:
        return 0, 0
    return u32(opt, off), u32(opt, off + 4)


def check_resources(data, sections, res_va, res_size, reasons):
    if res_size == 0:
        return
    # Resource entry offsets are relative to the resource directory.
    seen = {"n": 0}

    def walk(rel, depth):
        seen["n"] += 1
        if seen["n"] > 64 or depth > 3:
            reasons.append("resource tree too large")
            return
        hdr = read_rva(data, sections, res_va + rel, 16)
        if hdr is None:
            reasons.append("resource directory out of bounds")
            return
        named = u16(hdr, 12)
        ids = u16(hdr, 14)
        total = named + ids
        if total > 32:
            reasons.append("too many resource entries")
            return
        for i in range(total):
            ent = read_rva(data, sections, res_va + rel + 16 + i * 8, 8)
            if ent is None:
                reasons.append("resource entry out of bounds")
                return
            name = u32(ent, 0)
            off = u32(ent, 4)
            is_named = (name & 0x80000000) != 0
            is_dir = (off & 0x80000000) != 0
            if depth == 0:
                if is_named or (name & 0x7FFFFFFF) != RT_VERSION:
                    reasons.append("resource is not VERSIONINFO")
                    return
            child = off & 0x7FFFFFFF
            if child > res_size:
                reasons.append("resource offset out of bounds")
                return
            if is_dir:
                walk(child, depth + 1)
            else:
                if read_rva(data, sections, res_va + child, 16) is None:
                    reasons.append("resource data entry out of bounds")
                    return

    walk(0, 0)


def rva_executable(sections, rva):
    if rva <= 0:
        return False
    for sec in sections:
        span = sec["vsize"] if sec["vsize"] else sec["rawsize"]
        if span and sec["va"] <= rva < sec["va"] + span:
            return (sec["chars"] & IMAGE_SCN_MEM_EXECUTE) != 0
    return False


def scan_exec(chunk, name, reasons):
    # Flag GS-segment loads (65 48 8B). Reject syscall and int 2e.
    i = 0
    n = len(chunk)
    while i + 1 < n:
        if chunk[i] == 0x0F and chunk[i + 1] == 0x05:
            reasons.append("syscall opcode in section %s at +%#x" % (name, i))
            i += 2
            continue
        if chunk[i] == 0xCD and chunk[i + 1] == 0x2E:
            reasons.append("int 2e in section %s at +%#x" % (name, i))
            i += 2
            continue
        if i + 2 < n and chunk[i] == 0x65 and chunk[i + 1] == 0x48 and chunk[i + 2] == 0x8B:
            reasons.append("FLAG gs-load in section %s at +%#x" % (name, i))
            i += 3
            continue
        i += 1


def check(data):
    reasons = []
    if len(data) > PE_MAX:
        return ["DLL exceeds 16 MiB"]
    if len(data) < 0x40 or data[:2] != b"MZ":
        return ["not a PE file"]
    e_lfanew = u32(data, 0x3C)
    if e_lfanew < 0x40 or e_lfanew > 0x1000 or e_lfanew + 24 > len(data):
        return ["bad e_lfanew"]
    if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        return ["bad PE signature"]
    fh = e_lfanew + 4
    machine = u16(data, fh)
    nsec = u16(data, fh + 2)
    opt_size = u16(data, fh + 16)
    chars = u16(data, fh + 18)
    if machine != IMAGE_FILE_MACHINE_AMD64:
        reasons.append("not an x64 image")
    if (chars & IMAGE_FILE_DLL) == 0:
        reasons.append("not a DLL")
    if nsec < 1 or nsec > 96:
        reasons.append("section count %d" % nsec)
    opt_off = e_lfanew + 24
    if opt_off + opt_size > len(data) or opt_size < 112:
        reasons.append("optional header out of bounds")
        return reasons
    opt = data[opt_off:opt_off + opt_size]
    if u16(opt, 0) != IMAGE_NT_OPTIONAL_HDR64_MAGIC:
        reasons.append("not PE32+")
    if u32(opt, 16) != 0:
        reasons.append("AddressOfEntryPoint is %#x" % u32(opt, 16))
    for index, label in (
        (DIR_IMPORT, "import directory"),
        (DIR_DELAY, "delay import"),
        (DIR_TLS, "TLS directory"),
    ):
        va, size = data_dir(opt, opt_size, index)
        if va != 0 or size != 0:
            reasons.append("%s is not empty" % label)
    exp_va, exp_size = data_dir(opt, opt_size, DIR_EXPORT)
    res_va, res_size = data_dir(opt, opt_size, DIR_RESOURCE)
    sec_off = opt_off + opt_size
    if sec_off + nsec * 40 > len(data):
        reasons.append("section headers exceed file")
        return reasons
    sections = []
    for i in range(nsec):
        raw = data[sec_off + i * 40:sec_off + (i + 1) * 40]
        name = raw[:8].split(b"\0", 1)[0].decode("ascii", "replace")
        vsize = u32(raw, 8)
        va = u32(raw, 12)
        rawsize = u32(raw, 16)
        rawptr = u32(raw, 20)
        schars = u32(raw, 36)
        if rawsize:
            if rawptr > len(data) or rawsize > len(data) - rawptr:
                reasons.append("section %s raw data exceeds file" % name)
                continue
        sections.append({
            "name": name,
            "vsize": vsize,
            "va": va,
            "rawsize": rawsize,
            "raw": rawptr,
            "chars": schars,
        })
        if (schars & IMAGE_SCN_MEM_EXECUTE) and (schars & IMAGE_SCN_MEM_WRITE):
            reasons.append("section %s is writable and executable" % name)
        if schars & IMAGE_SCN_MEM_EXECUTE and rawsize:
            scan_exec(data[rawptr:rawptr + rawsize], name, reasons)
    if exp_size == 0 or exp_va == 0:
        reasons.append("missing export directory")
    else:
        exp = read_rva(data, sections, exp_va, 40)
        if exp is None:
            reasons.append("export directory out of bounds")
        else:
            nfuncs = u32(exp, 20)
            nnames = u32(exp, 24)
            if nfuncs != 1 or nnames != 1:
                reasons.append("expected exactly one export, functions=%d names=%d" % (nfuncs, nnames))
            else:
                names_rva = u32(exp, 32)
                ords_rva = u32(exp, 36)
                funcs_rva = u32(exp, 28)
                name_ptr = read_rva(data, sections, names_rva, 4)
                ord_slot = read_rva(data, sections, ords_rva, 2)
                if name_ptr is None or ord_slot is None:
                    reasons.append("export name table out of bounds")
                else:
                    name = read_cstr(data, sections, u32(name_ptr, 0), 64)
                    ordinal = u16(ord_slot, 0)
                    if name != EXPORT_NAME:
                        reasons.append("export name is not CafePlugin_Init")
                    if ordinal >= nfuncs:
                        reasons.append("export ordinal out of range")
                    else:
                        func_ptr = read_rva(data, sections, funcs_rva + ordinal * 4, 4)
                        if func_ptr is None:
                            reasons.append("export address out of bounds")
                        else:
                            func_rva = u32(func_ptr, 0)
                            if func_rva == 0:
                                reasons.append("CafePlugin_Init address is zero")
                            elif not rva_executable(sections, func_rva):
                                reasons.append("CafePlugin_Init is not in an executable section")
                            elif exp_va <= func_rva < exp_va + exp_size:
                                reasons.append("CafePlugin_Init is a forwarder")
    if not any(r.startswith("section") and "exceeds" in r for r in reasons):
        check_resources(data, sections, res_va, res_size, reasons)
    return reasons


def main(argv):
    if len(argv) != 1:
        print("usage: pe_check.py <file>", file=sys.stderr)
        return 2
    path = Path(argv[0])
    if not path.is_file():
        print("error: file not found", file=sys.stderr)
        return 1
    size = path.stat().st_size
    if size > PE_MAX or size == 0:
        print("error: DLL exceeds 16 MiB" if size > PE_MAX else "error: empty file", file=sys.stderr)
        return 1
    reasons = check(path.read_bytes())
    if reasons:
        for reason in reasons:
            print("error: " + reason, file=sys.stderr)
        return 1
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
