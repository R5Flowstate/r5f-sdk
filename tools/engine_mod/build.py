"""Build an engine mod package with MSVC.

Usage: python -I build.py <engine package folder> [--product client|server|both]
       [--builds <u32,u32>] [--out <folder>]

Builds the DLL(s) from src/ against tools/engine_mod/headers only and updates
engine.json with the file size and sha256. A mod must not need the private SDK.
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
HEADERS = HERE / "headers"


def find_vcvars():
    """FLOWSTATE_VCVARS, the active VS prompt, then the newest installed Visual Studio."""
    tail = Path("VC") / "Auxiliary" / "Build" / "vcvars64.bat"
    cands = []
    if os.environ.get("FLOWSTATE_VCVARS"):
        cands.append(Path(os.environ["FLOWSTATE_VCVARS"]))
    if os.environ.get("VCINSTALLDIR"):
        cands.append(Path(os.environ["VCINSTALLDIR"]).parent / tail)
    vswhere = Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if vswhere.is_file():
        found = subprocess.run([str(vswhere), "-products", "*", "-prerelease", "-sort", "-property", "installationPath"],
                               stdout=subprocess.PIPE).stdout.decode("utf-8", "replace")
        cands += [Path(line.strip()) / tail for line in found.splitlines() if line.strip()]
    return next((c for c in cands if c.is_file()), None)


def die(msg):
    print("error: " + msg, file=sys.stderr)
    raise SystemExit(1)


def main(argv):
    args = list(argv[1:])
    if not args:
        die("usage: build.py <engine package folder> [--product client|server|both] [--builds a,b] [--out dir]")
    folder = Path(args[0]).resolve()
    product = None
    builds = None
    out = None
    i = 1
    while i < len(args):
        if args[i] == "--product" and i + 1 < len(args):
            product = args[i + 1]
            i += 2
        elif args[i] == "--builds" and i + 1 < len(args):
            builds = [int(x, 0) for x in args[i + 1].split(",") if x.strip()]
            i += 2
        elif args[i] == "--out" and i + 1 < len(args):
            out = Path(args[i + 1]).resolve()
            i += 2
        else:
            die("unknown argument: " + args[i])
    if product not in (None, "client", "server", "both"):
        die("--product must be client, server or both")
    man_path = folder / "engine.json"
    if not man_path.is_file():
        die("engine.json not found in " + str(folder))
    man = json.loads(man_path.read_text(encoding="utf-8"))
    mid = man.get("id") or folder.name
    if mid != folder.name:
        die("engine.json id does not match folder name")
    src_dir = folder / "src"
    sources = sorted(list(src_dir.rglob("*.cpp")) + list(src_dir.rglob("*.c")))
    if not sources:
        die("src/ has no .c or .cpp files")
    vcvars = find_vcvars()
    if not vcvars:
        die("vcvars64.bat not found")
    existing = man.get("products") if isinstance(man.get("products"), dict) else {}
    if product is None:
        products = [p for p in ("client", "server") if p in existing] or ["client", "server"]
    else:
        products = ["client", "server"] if product == "both" else [product]
    for prod in products:
        entry = existing.get(prod) if isinstance(existing.get(prod), dict) else {}
        fname = entry.get("file") or (prod + ".dll")
        if not fname.endswith(".dll"):
            die("product file must end with .dll")
        use_builds = builds if builds is not None else entry.get("builds")
        if not isinstance(use_builds, list) or not use_builds:
            die("no builds timestamps for %s; pass --builds <exe-timestamp> or fill engine.json" % prod)
        dst = (out / fname) if out else (folder / fname)
        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp = Path(tempfile.mkdtemp(prefix="enginemod_"))
        try:
            bat = tmp / "build.bat"
            srcs = " ".join('"%s"' % p for p in sources)
            defs = "/DFLOWSTATE_ENGINE_TARGET_CLIENT=1" if prod == "client" else "/DFLOWSTATE_ENGINE_TARGET_SERVER=1"
            cmd = (
                'cl /nologo /LD /std:c++17 /EHsc /O2 /W4 /permissive- /GS /utf-8 %s '
                '/I"%s" /I"%s" /Fo"%s\\\\" /Fe:"%s" %s /link /DLL /NOLOGO /IMPLIB:"%s" /PDB:"%s"'
                % (defs, HEADERS, src_dir, tmp, dst, srcs, tmp / "out.lib", tmp / "out.pdb")
            )
            bat.write_text('@echo off\r\ncall "%s" >nul\r\nif errorlevel 1 exit /b 1\r\n%s\r\n' % (vcvars, cmd),
                           encoding="ascii")
            proc = subprocess.run(["cmd", "/c", str(bat)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            out_text = proc.stdout.decode("utf-8", "replace")
            if proc.returncode != 0:
                sys.stderr.write(out_text)
                die("build failed for %s" % prod)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        data = dst.read_bytes()
        entry = {
            "file": fname,
            "sha256": hashlib.sha256(data).hexdigest(),
            "size": len(data),
            "builds": use_builds,
        }
        existing[prod] = entry
        print("built %s %s (%d bytes)" % (prod, fname, len(data)))
    man["products"] = existing
    man_path.write_text(json.dumps(man, indent=2) + "\n", encoding="ascii")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
