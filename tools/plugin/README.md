# Cafe plugin tools

Writing a plugin? Start with `GUIDE.md`. This file is the reference for the tools.

These tools build, check, and sign a Cafe plugin. They never run a script that
shipped inside the plugin directory. The only inputs are `plugin.json` and
`src/`.

A plugin is either a wasm module (`plugin.wasm`) or a native x64 DLL
(`plugin.dll`). Both are built from the same C sources. The contract header is
`src/public/cafe_plugin/cafe_plugin.h`.

## Layout

```
myplugin/plugin.json
myplugin/src/*.c
```

`plugin.json` is exactly these six keys, plus optional `hosts`:

```
id, version, tier, realm, api, caps[, hosts]
```

Rules:

- `id` matches `[a-z0-9_]{3,32}`
- `version` is `MAJOR.MINOR.PATCH` with each number 1 to 6 digits
- `tier` is `wasm` or `native` (the build command can override it)
- `realm` is `client`, `server`, or `both`
- `api` is an integer from 1 through `CAFE_PLUGIN_API_VERSION` (2)
- `caps` is a list of at most 12 unique names from
  `log`, `convars`, `script`, `events`, `usercmd`, `entities`, `net`, `storage`,
  `files`, `timers`, `http`
- No other keys are accepted.
- `hosts` (optional): list of 0 to 8 lowercase hostnames, each matching
  `[a-z0-9.-]{1,64}`. No scheme, port, path, leading or trailing dot, `..`,
  `localhost`, `*.localhost`, `*.local`, or IP literal (all digits and dots).
  Required and non-empty when `http` is in `caps`; absent or empty when it is not.
- `api` 2 is required when `caps` contains `files`, `timers` or `http`, or when the
  `hosts` key is present. `api` 1 plugins keep working unchanged.

Signed statements accept up to 12 cap names from the same table; `http` cannot be
put in a signed statement yet (a statement has no `hosts` field), so signed plugins
may use `files` and `timers` only with `api: 2`.

Allowed source files: `.c .cpp .h .hpp .inc .md .txt`. Anything else is refused.
The tree must stay under 4 MiB, 512 files, and 512 directories. Those caps are
applied while the tree is walked. Junctions, symlinks, and any other reparse
point are refused. Every allowed text file is scanned. The scan splices
backslash-newlines first. `#include` is recognized only outside comments and
string or character literals, including raw strings. `.incbin`, `#embed`,
`__asm`, `asm(`, and `asm volatile` are refused anywhere in that spliced text.
A `#include` that is absolute, contains `..`, or is not a quoted or
angle-bracket header is refused.

`source_sha256` is SHA-256 over a sorted manifest of those files (paths use
`/`). Each line is `path`, a NUL, the decimal size, a NUL, the file SHA-256,
and a newline.

## What the C file exports

Include `"cafe_plugin.h"`.

On wasm the header imports `cafe.<name>` and exports `cafe_<callback>`.
`cafe_plugin_init` is required. The other callbacks are optional at runtime;
this toolchain still needs a definition for each one so the module links.
Return the default from the header when you do not handle that event.

On native, put `CAFE_NATIVE_ENTRY()` in exactly one `.c` file. That exports
`CafePlugin_Init`. Do not call CRT functions (`printf`, `malloc`, `strlen`).
The link is `/NODEFAULTLIB`. `cafe_crt.c` supplies `memset`, `memcpy`,
`memmove`, `memcmp`, and `_fltused`.

Host calls are `cafe_<name>(...)`. Pointer arguments are paired with an
explicit length. Keep every buffer you pass within a fixed cap.

`cafe_on_chat` returns 0 to block the message and 1 to allow it.

## Build

Wasm uses pinned wasi-sdk-34 (`VERSION` must match, and the Windows tarball
sha256 recorded in `build_plugin.py` is checked when the archive sits next to
the toolchain directory). Native uses the MSVC toolset of the newest Visual Studio install (vswhere), or `CAFE_VS_ROOT`.

```
python -I tools/plugin/build_plugin.py myplugin --toolchain <wasi-sdk-34> --out build/wasm --tier wasm
python -I tools/plugin/build_plugin.py myplugin --toolchain <wasi-sdk-34> --out build/native --tier native
```

Outputs: `plugin.wasm` or `plugin.dll`, and `build.json` with `id`, `version`,
`tier`, `source_sha256`, `artifact_sha256`, `artifact_size`, `toolchain`, and
`flags`. The matching checker runs before the command succeeds.

Wasm compile flags include `--target=wasm32-wasip1 -O2 -fno-exceptions
-fno-rtti`, prefix maps onto `/plugin`, and `-I` only for `src/` plus a copy
of `cafe_plugin.h`. Every depfile entry must stay inside `src/`, that copy,
the wasi sysroot, or the compiler's own resource headers (the sysroot includes
`stddef.h` from there). The link step passes `-mexec-model=reactor` (this
clang accepts it when linking, and that is what selects the reactor runtime),
`--no-entry`, `--strip-all`, `--max-memory=67108864`, and `--export-memory`.

Native compile flags include `/O2 /GS- /Gs999999 /Zl /Gy /Brepro`. Sources are
compiled from a fixed relative layout with `/d1trimfile` so two builders that
start from different directories emit the same bytes. `/showIncludes` is
parsed and any include outside `src/`, the copied `cafe_plugin.h`, the MSVC
include directory, or the UCRT include directory fails the build. Link flags
include `/DLL /NOENTRY /NODEFAULTLIB /Brepro /OPT:REF /MACHINE:X64`.

## Checkers

```
python -I tools/plugin/wasm_check.py plugin.wasm
python -I tools/plugin/pe_check.py plugin.dll
```

Wasm: header and section bounds, capped LEB128, imports only from `cafe` (the
host list in the header) or a short `wasi_snapshot_preview1` allowlist. Each
import must be a function whose type matches that list. No start section.
Exports `memory` and `cafe_plugin_init`; `cafe_plugin_init` must be an in-range
function of type `() -> i32`. A declared memory maximum is required and is at
most 1024 pages. DataCount may precede Code. File at most 8 MiB.

Native: x64 DLL, address of entry point 0, import directory virtual address and
size 0, no delay import, no TLS, exactly one export named `CafePlugin_Init`
whose ordinal is in range and whose target is a nonzero executable RVA, no
writable+executable section, resources only VERSIONINFO or none, no `syscall` /
`int 2e` in executable sections, GS-segment loads flagged, file at most 16 MiB.

Both exit 0 on success and print `error:` lines otherwise.

## Sign

`plg1` is an offline RSA key of 3072 to 8192 bits. `keygen` writes a new
3072-bit key and refuses to overwrite an existing file. The private key is
PKCS#8 PEM. The public key is SPKI PEM. An empty public slot means nothing
verifies.

Two builders each produce a `build.json`. The records must agree on
`artifact_sha256`, `artifact_size`, and `source_sha256` (and on id, version,
and tier). Builder names are distinct.

```
python -I tools/plugin/sign_plugin.py keygen --out keys --key-id plg1
python -I tools/plugin/sign_plugin.py statement --build a/build.json --build b/build.json --builder-a builder-a --builder-b builder-b --realm server --caps log,events --approved-by reviewer1 --out statement.json
python -I tools/plugin/sign_plugin.py sign --key keys/plg1.priv.pem --statement statement.json --out statement.sig
python -I tools/plugin/sign_plugin.py verify --pub keys/plg1.pub.pem --statement statement.json --sig statement.sig
python -I tools/plugin/sign_plugin.py entry --statement statement.json --sig statement.sig --url https://cdn.r5flowstate.org/cas/ab/<artifact_sha256>
```

`statement.json` is the canonical statement bytes: UTF-8, compact, keys in the
fixed order, no trailing newline. The signature is RSASSA-PKCS1-v1_5 over
SHA-256 of those exact bytes. Do not reformat the file.

`tier native` with `realm client` or `both` requires `--first-party`.

`entry` prints one `plugins[]` object. `artifact_url` must be `https` on
`cdn.r5flowstate.org`. A path segment of `.` or `..` is rejected, as is any
`..` in the URL. The path must end with `/<artifact_sha256>` or
`/<artifact_sha256>.<ext>`.

The private key stays offline. `keygen` says so when it writes the file.

## Sample

`samples/chatfilter` is a server plugin. Caps: `log`, `convars`, `script`,
`events`, `storage`.

`samples/timerfiles` uses timers and files, and `samples/httpdemo` stages a header
and makes a request to its declared host. Both build as wasm or native.

`samples/eventdemo` is the C reference; `samples/eventdemo_cpp` is the same plugin
written against the C++17 header-only wrapper `src/public/cafe_plugin/cafe_plugin.hpp`
(typed ConVar and entity handles, string views, bounded log formatting, callbacks).
Both build as wasm or native and are checked by `selftest.py`.

`plugin_reload <id>` (server console or local client, `-moddev` or `-devsdk`, `-plugin_dev`
plugins only) unloads a dev plugin and loads its new file; see GUIDE.md section 10.

`cafe_plugin_init` registers convar `enabled` (default `1`), concommand `add`,
and server script native `AddWord(string) -> bool`, then loads storage key
`words`. `cafe_on_chat` returns 0 when the message contains a listed word,
ignoring ASCII case, and writes a log line. `add` and `AddWord` append a word
and store the list back under `words`.

Build it twice with `--tier wasm` and the wasm bytes match. `--tier native`
does the same for the DLL.

## Gate

```
python -I tools/plugin/selftest.py
```

The script prints a PASS/FAIL table and exits 0 only when every check passes.
Native is skipped only when MSVC cannot be found.

## Rust

`rust/template` is a `no_std` plugin for `wasm32-unknown-unknown` with bindings for the whole host table.
Copy it, change the id in `plugin.json`, then:

    cargo build --release

Put `target/wasm32-unknown-unknown/release/plugin.wasm` beside `plugin.json` in a `-plugin_dev` folder.
`rust/gen_bindings.py` writes `src/cafe.rs` from `cafe_plugin.h`; the selftest fails when the two differ.
Rust works in the dev lane only for now: mods ship source, and the build service compiles C and C++.
