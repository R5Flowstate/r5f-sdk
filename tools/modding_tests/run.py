# Builds and runs the C++ unit tests for the engine-free script API core, then
# runs the Python model + fuzz of the JSON script logic. Exit 0 only on pass.
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SDK = HERE.parents[1]


def find_vcvars():
    cands = []
    env = os.environ.get("VCINSTALLDIR")
    if env:
        cands.append(Path(env) / "Auxiliary" / "Build" / "vcvars64.bat")
    vswhere = Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if vswhere.is_file():
        found = subprocess.run([str(vswhere), "-products", "*", "-prerelease", "-sort", "-property", "installationPath"],
                               stdout=subprocess.PIPE).stdout.decode("utf-8", "replace")
        cands += [Path(line.strip()) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat" for line in found.splitlines() if line.strip()]
    for c in cands:
        if c.exists():
            return c
    return None


def run(cmd, **kw):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def main():
    tmp = Path(tempfile.mkdtemp(prefix="modding_tests_"))
    try:
        vcvars = find_vcvars()
        if not vcvars:
            print("FAIL vcvars64.bat not found")
            return 1
        bat = tmp / "build.bat"
        api = HERE / "api_tests.cpp"
        api_cpp = SDK / "src" / "pluginsystem" / "mod_script_api.cpp"
        chat_cpp = SDK / "src" / "pluginsystem" / "chat_ui_api.cpp"
        engman_cpp = SDK / "src" / "pluginsystem" / "engine_mod_manifest.cpp"
        exe = tmp / "api_tests.exe"
        lines = [
            "@echo off",
            'call "%s" >nul' % vcvars,
            "if errorlevel 1 exit /b 1",
            'cl /nologo /std:c++17 /EHsc /Fo"%s\\\\" /Fe:"%s" /I "%s" /I "%s" /I "%s" "%s" "%s" "%s" "%s"'
            % (tmp, exe, SDK / "src", SDK / "src" / "thirdparty", SDK / "src" / "public", api, api_cpp, chat_cpp, engman_cpp),
        ]
        bat.write_text("\r\n".join(lines) + "\r\n", encoding="ascii")
        rc, out = run(["cmd", "/c", str(bat)])
        if rc != 0:
            print("FAIL build")
            print(out)
            return 1
        rc, out = run([str(exe)])
        print(out.rstrip())
        if rc != 0:
            print("FAIL api_tests")
            return 1
        rc, out = run([sys.executable, "-I", str(HERE / "model_test.py")])
        print(out.rstrip())
        if rc != 0:
            print("FAIL model_test")
            return 1
        hooks_cpp = SDK / "src" / "pluginsystem" / "engine_mod_hooks.cpp"
        hook_exe = tmp / "engine_hook_tests.exe"
        hook_bat = tmp / "build_hooks.bat"
        detours_lib = SDK / "lib" / "libdetours" / "Release" / "libdetours.lib"
        idetour_cpp = SDK / "src" / "thirdparty" / "detours" / "src" / "idetour.cpp"
        hlines = [
            "@echo off",
            'call "%s" >nul' % vcvars,
            "if errorlevel 1 exit /b 1",
            'cl /nologo /Od /std:c++17 /EHsc /Fo"%s\\\\hook\\\\" /Fe:"%s" /I "%s" /I "%s" /I "%s" "%s" "%s" "%s" /link "%s" advapi32.lib'
            % (tmp, hook_exe, SDK / "src", SDK / "src" / "thirdparty", SDK / "src" / "public",
               HERE / "engine_hook_tests.cpp", hooks_cpp, idetour_cpp, detours_lib),
        ]
        (tmp / "hook").mkdir(exist_ok=True)
        hook_bat.write_text("\r\n".join(hlines) + "\r\n", encoding="ascii")
        rc, out = run(["cmd", "/c", str(hook_bat)])
        if rc != 0:
            print("FAIL build engine_hook_tests")
            print(out)
            return 1
        rc, out = run([str(hook_exe)])
        print(out.rstrip())
        if rc != 0:
            print("FAIL engine_hook_tests")
            return 1
        for name in ("flowstate_engine.h", "flowstate_engine.hpp"):
            p1 = SDK / "src" / "public" / "flowstate_engine" / name
            p2 = SDK / "tools" / "engine_mod" / "headers" / name
            if p1.read_bytes() != p2.read_bytes():
                print("FAIL engine_mod headers differ: " + name)
                return 1
        print("MODDING TESTS OK")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
