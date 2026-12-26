# Flowstate engine mod tools

Engine mods are native x64 DLLs that run in the game client or dedicated
server with the player's or host's permissions. There is no sandbox. Safety is
consent (the launcher switch and per-mod approval), exact file pinning (sha256
and size in engine.json and the approvals file), review for one-click installs
(the signed plugin statement, tier "engine"), and clear attribution. It is not
"safe because a check passed".

## Package

A mod folder may carry `engine/<ns>__<name>/` holding:

- `engine.json`: `id`, `version`, `api` (1), `products` (`client` and/or
  `server`, each with `file`, `sha256`, `size`, `builds` = host exe
  TimeDateStamps), optional `extra` DLLs (each `file`, `sha256`, `size`). All
  names are `file` in the package folder; no paths.
- the listed DLLs (ordinary x64 DLLs; CRT, imports and exceptions inside the
  DLL are fine; 64 MiB max), their optional `.pdb`, and `src/`.

One export: `extern "C" __declspec(dllexport) bool FlowstateEngine_Init(const
FlowstateEngineApi*, FlowstateEngineMod*)`. The tables are versioned C structs
with a size field, append-only. DllMain must do nothing.

The loader hashes through the open handle without write sharing, checks the
payload is the mapped file, refuses reparse points, and loads with
`LOAD_LIBRARY_SEARCH_SYSTEM32` only. DLLs beside yours load only when `extra` lists them,
in that order, and each one is approved with the mod.

## Tools

- `python tools/engine_mod/build.py <engine package> [--product client|server|both] [--builds a,b] [--out dir]` builds with MSVC against `headers/` only and updates `engine.json` hashes. Without `--product` it builds the products `engine.json` lists.
- `python tools/engine_mod/check.py <mod folder or package>` validates the package the same way the CLI and launcher tests do.
- `template/CMakeLists.txt` is the CMake build.
- `headers/flowstate_engine.h` and `.hpp` are the public headers; a mod must build without the private SDK tree.

## Samples

The folder name must be the `id` in `engine.json`, so copy a sample to `<mod folder>/engine/<id>/` before building it.

- `samples/a_server_convar`: dedi hook plus ConVar and a command; logs `[FSTEST]` lines. Build with `--builds <r5apex_ds.exe TimeDateStamp>`, put the package in an enabled mod's `engine/`, approve its hash, run the dedi headless.
- `samples/b_pair_client_server`: client/server pair with a script native and a message.
  Messages reach the other half of the mod with the same id and version. `send` to a player
  who is still loading returns NOTFOUND: keep it and try again. `read` works only inside the
  message event.
- `samples/c_two_hooks/first` and `second`: two mods hooking one SDK function.

## Hook safety

Do not hook a small leaf function. Callers compiled with link-time code
generation can rely on registers a leaf function leaves alone, and a detour
that changes the register footprint can corrupt those callers. Hook a
function that already saves and restores the full ABI state, and prefer an
SDK function name lookup over a new pattern.

One engine function has one owner: the SDK detours the target once with a
small stub and keeps a chain, so any number of mods can hook it in load order
and each `next` slot is updated atomically. Add hooks in Init: the first hook on a
function rewrites its first bytes. Removing one only changes the chain. Hooks added to functions the SDK
already hooks are appended after the SDK chain (including after the dedi's
shared-target link pass).

## Consent and pinning

Off by default. `platform/plugins/engine_mods.json` (written by the launcher)
holds `{"v":1,"enabled":bool,"approvals":[{"id","version","product","sha256","date"}]}`.
A missing or malformed file loads nothing. A changed file is not loaded (one
log line) and is asked again in the launcher. Scripts, wasm plugins, mod cfg
files, ModManager natives and servers cannot write that file or turn the
switch on. `-no_engine_mods` turns all off; `-engine_dev <dir>` with `-devsdk`
loads unapproved builds with a loud log line; `-engine_mods <json>` is the
dedi operator's file.

Joining a server never downloads, approves or enables an engine mod; a
required mod containing one sends the player to the launcher, and an
unapproved engine mod counts as missing.

## Servers and fairness

The `sdk_mods` UserInfo value carries a separate list of engine mods as
`e:<id>@<sha8>` tokens within its length cap. `sv_engine_mods`: 0 refuses
clients reporting any, 1 allows only those the server also runs (default), 2
allows all. This is self-reported and is not anti-cheat. Any session with an
engine mod reports no stats.

## Crashes

The log and crash reports list loaded engine mods with version and hash
prefix; a fault address or frame inside a mod DLL names that mod first. Reports
with engine mods are marked `modded` and a fault inside a mod is not submitted
to our crash service as ours. A boot marker names the mod being
started; if the game dies there, that exact hash is quarantined
(`platform/plugins/engine_quarantine.json`). Once all have started, two starts in
a row that do not reach the first frame quarantine all of them. Retry or remove
them in the launcher.
