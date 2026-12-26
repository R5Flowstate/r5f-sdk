# R5Flowstate SDK - contributor guide

Human overview: `README.md`. Build and checks: `docs/BUILD.md`. This file is
how to organize and write code in this tree.

Match the surrounding file. Do not modernize. Do not invent a second
registration table, a second dirty-mark helper, or a second PCH.

---

## What this is

A Source-engine detour layer injected into Apex Legends. Not a standalone game.

This tree builds three products plus the loader:

| product | injects into | macros / PCH | output |
|---------|--------------|--------------|--------|
| `client` | S21 `r5apex.exe` | `CLIENT_DLL`, `vpc_cl` PCH | `game/client.dll` |
| `server` | S3 `r5apex_ds.exe` | `DEDICATED`, `vpc` PCH | `game/server.dll` |
| `client_s30` | S30 client | standalone, no shared PCH | `game/client_s30.dll` |
| loader | host executable (client or dedicated) | none | `game/loader.dll` |

`loader.dll` selects `client.dll` or `client_s30.dll` by the host PE
TimeDateStamp (and `server.dll` for `r5apex_ds.exe`), stages required flags,
and starts the SDK at the `LauncherMain` gate. For a known S30 image it also
runs `S30_EarlyInit` from its `DllMain` so boot-time guards are armed before
host code runs.

Dual-body sources use `#if defined(CLIENT_DLL)` / `#else`. **Never infer
client vs server from the file path**: walk the preprocessor half or the CMake
gate.

Client + every `*_cl` lib **must** reuse `vpc_cl`. Shared `vpc` freezes S3
layouts; dual-ABI headers then AV the client at ConVar register.

Dual ABI headers (sizes differ by product):

- `public/tier1/convar.h` (0x98 / 0xA0)
- `gametrace.h`
- `game/shared/basehandle.h`
- `iconvar.h`

`src/core/` is **client-only** except `logdef` / `logger` / `termutil` /
`stdafx`. The scan/validate/hook detour registry is client-only (linked into
core but never driven on the dedi; `init_server.cpp` walks `GetCon` / `GetFun`
/ `GetVar` in a plain loop). `game/shared/dt_extend.cpp` is server-only; the
client links `dt_extend_client_stub.cpp`.

`gpGlobals` is **server-only**. Client code must not dirty-mark edicts;
replication is the dedi's job.

If a field is **networked**, the fix is on the dedi. The S21 client is a retail
build; writing client code so something renders, moves, collides, culls,
sounds, or displays is the signal that the server is not publishing the field.
A promoted class inherits the S3 parent's value for every prop nobody set; that
inherited value is usually the bug.

The dedi binary carries **both** halves (`CWeaponX` and `C_WeaponX`). A byte
signature that hits twice is expected. Identify the **server** half (script
class banner `"CWeaponX server class"` vs `"CWeaponX client class"`) and
re-derive offsets on that half. Never carry an offset across the twin
boundary.

The S3 dedicated server is dual-client: `Bridge_ClientIsS30()` reads
`+bridge_client_set auto|s21|s30` (default `auto`, from the install's client
executable). Server code that touches client-version-dependent data (activity
ids, datatable shapes, user messages, prediction fields) must branch on it.

In-tree `note(...)` / `TODO[ ... ]` markers are the original author's
unfinished markers. Leave them. Do not call the async filesystem surface
(purecall).

### S30 client product rules

- `src/core_s30/` is a standalone client: it does not link the S21 `*_cl`
  libraries. Their dual-ABI layouts (ConVar, sqvm, ...) belong to S21 until
  proven for S30. Do not share S21 engine headers into `core_s30` without an
  engine-free interface.
- The S30 client has its own image identity (`s30_image.h`), logger
  (`s30_log.h`), pattern matcher (`s30_pattern.h`) and ConVar/command registry.
  `S30Pattern_FindUnique` accepts a signature only when it matches exactly
  once; a second match returns null. Unresolved hooks are disabled, not guessed.
- `s30_image.h` lists the supported S30 image by PE TimeDateStamp. The product
  is tied to that exact image and fails closed on other images.
- S30 portal, sceneview and cubemap capture are released S30 features and are
  built unconditionally in `client_s30` in every configuration (including
  CERTAIN builds). `OPTION_WIP` / `SDK_WIP` gates only the remaining S21 WIP
  features.
- Exception model: `client_s30` keeps `/EHsc` and uses explicit
  `__try/__except` for SEH. The S21 client uses `/EHa` via
  `apply_client_seh_options`, and every S21 client-only `*_cl` lib must get
  that macro too.
- The shared plugin host (`src/pluginsystem/`) is compiled into `client_s30`
  with `plugins_s30_compat.h` and the `plugin_compat/` shim headers placed
  ahead of the include path. Keep shared host code on that compatibility
  surface; do not pull engine headers into it.
- `S30Log` is the S30 logger. The file sink opens under
  `platform/logs/client_s30/` and is skipped with `-nologfiles` or
  `-s30_nologfile`.
- Dev-only tooling (for example the local agent link) must stay gated behind
  explicit dev flags and bound to loopback. See `docs/SECURITY.md`.

### Plugin system and shared helpers

- A feature that fits the plugin API ships as a **plugin inside a mod**, not
  as a `client.dll` / `server.dll` change. Author guide:
  `tools/plugin/GUIDE.md`. Contract: `src/public/cafe_plugin/cafe_plugin.h`.
- The API covers convars and commands, Squirrel natives (all three VMs), level
  / frame / connect / disconnect / chat hooks, server usercmd rewrite, server
  player and entity reads, messages between a plugin's own client and server
  copies, and per-plugin storage. Anything else (detours, offsets, rendering,
  netcode) is an SDK change.
- Mods usually carry plugin **source**: `plugins/<namespace>__<name>/plugin.json`
  plus `src/`. Community-lane mod zips may also carry `plugin.wasm` and are
  accepted only through `community.json` by hash; never commit a `.wasm` or
  `.dll` into a mod folder for the verified lane. Build with
  `tools/plugin/build_plugin.py` into a dev folder, then run with
  `-plugin_dev <dir>` (native also needs `-devsdk`). `plugin_list` prints the
  load report.
- When a plugin needs one more engine fact, extend the API:
  1. Add one `X(...)` row to `CAFE_HOST_FUNCS` in `cafe_plugin.h`. The wasm
     signature uses `i` `I` `f` `F`; `*~` is a pointer + length pair the
     runtime bounds-checks. Never reorder or remove rows.
  2. Add `Cafe_<name>` in `pluginsystem/pluginhost.cpp` with the realm check,
     `Need(<cap>)`, and `PluginHost_Context()` if it is callback-bound.
  3. Add `W_<name>` and its `s_cafeSyms` row in
     `pluginsystem/plugin_wasm.cpp` with the same signature string.
  4. Document the row in `tools/plugin/GUIDE.md` section 5 and run
     `python -I tools/plugin/selftest.py`.
- Plugin input is attacker-controlled, like the wire. Host functions take
  lengths with ceilings, hand out handles rather than raw pointers, and never
  expose files, processes, sockets or arbitrary memory. All 11 capability bits
  (log, convars, script, events, usercmd, entities, net, storage, files, timers,
  http) are allocated; signed statements still exclude http.
- Engine-free shared helpers used by both clients and the dedi live in neutral
  headers (for example the S3 message skip-width helpers in
  `src/engine/shared/msg_skip.h` and the command-queue shed frame in
  `src/engine/shared/cmdq_shed.h`). Keep them engine-free and include-light.
- Generated tables (for example `src/game/shared/activity_s30_table.h`,
  generated by `tools/activity_tables.py`, and
  `src/core_s30/platform/pdef_s30_missing_types.h`) are checked in. Do not hand-edit
  them; update the source data and regenerate.

---

## Style

Hard tabs. Allman braces. `(void)` empty params. Trailing `#endif // !X`.
No formatter.

| kind | form |
|------|------|
| class | `C` (`CMemory`) |
| interface | `I` (`IDetour`) |
| detour holder | `V` : `IDetour` (`VHost`) |
| member | `m_` + type (`m_pPtr`, `m_bFlag`, `m_nCount`, `m_flScale`, `m_pszName`) |
| global | `g_` + type |
| file static | `s_` |
| resolved engine fn | `v_Name` or `Class__Method` |
| free function | `Subsystem_Name` |
| ConVar | lowercase, subsystem prefix |
| ConCommand cb | `CC_Name_Action` / `Name_f` / `Class::Method_f` |
| new enum | `enum class` + `_t` |

Guard-clause early returns. C++ casts in new code (`reinterpret_cast`,
`CMemory::RCast` / `CCast`). Match `NULL` vs `nullptr` to the file.
C++17 `inline` header globals. Magic offsets get a one-line meaning.
Engine-structure walks carry a safety counter.

Banners: Valve files keep the Valve box; project-original files use the
`====` box. Detour classes sit between
`///////////////////////////////////////////////////////////////////////////////`
lines, inline in the subsystem header.

---

## Detours

`IDetour` (`src/thirdparty/detours/include/idetour.h`): `GetAdr` / `GetFun` /
`GetVar` / `GetCon` / `Detour`. `REGISTER(VName)` self-registers into
`g_DetourVec`. Do not invent a second table.

```cpp
///////////////////////////////////////////////////////////////////////////////
class VExample : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("Example", v_Example);
	}
	virtual void GetFun(void) const;
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////
```

Unresolved pattern = loud `Warning`, feature off -- never a silent no-op.

One engine function has one entry jmp. Within a Detours transaction the FIRST
attach owns it and every later hook on the same address never runs, with no
error. Two differently named patterns often land on the same function. Before
a new `DetourSetup`, grep for any `v_` that resolves to the same address and
check the boot log for `[DETOUR] shared target`. If the function is already
hooked, extend the owning hook. Never stack a second detour on an already
hooked function.

---

## Patterns

Canonical navigation (`src/public/tier0/memaddr.h`):

```cpp
Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 57 48 83 EC 20 ...")
	.GetPtr(v_Example);

g_pSomeSize = fn.Offset(0x1B)
	.ResolveRelativeAddress(2, 10)
	.RCast<int*>();

Module_FindPattern(g_GameDll, "E8 ?? ?? ?? ?? 8B ?? 0C")
	.FollowNearCallSelf()
	.GetPtr(v_Cmd_Dispatch);
```

Hex + `??` wildcards. Distinctive signatures; confirm uniqueness in the
target binary before shipping. RVAs only when a pattern is impractical, and
commented as such. Direct `.exe` patch is the exception (`VirtualProtect` +
rewrite).

x64: everything is `__fastcall`; `this` is RCX. The dedi VEH catches AVs
before frame SEH -- do not deref wild pointers under `__try` expecting SEH
to save you. `abort()` bypasses the SDK process-exit hooks (silent close,
no dump). An AV in the heap walker is **never** the named subsystem; hunt
the earlier write through a wrong-half or wrong-offset pointer.

---

## Log / ConVar / Error

S21 code uses `eDLL_T` first and a bracketed `[Tag]`:

```cpp
DevMsg(eDLL_T::ENGINE, "[DT_Inject] Injected %d\n", n);
```

`Error(eDLL_T, code, ...)` is **not** stock Source. Nonzero code
`TerminateProcess`es. `Error(..., NO_ERROR, ...)` logs and **returns**.
After `Error(NO_ERROR)`: hard-return. Never `SetState(HS_RUN)` on that
branch. Do not make `Error()` stock-fatal -- RCON pre-auth depends on
`NO_ERROR` being non-fatal (`base_rcon.cpp`).

Observe-only ConVars (`*_diag` / `*_probe` / `*_trace` / `*_dump` / `*_tap`
/ `*_census` / `*_log` / `*_debug`) are `FCVAR_DEVELOPMENTONLY`, written
out at the declaration. `FCVAR_RELEASE` is for levers that change
behaviour. The ctor auto-adds `DEVELOPMENTONLY` when no release-mask flag
is set; stating it makes the intent reviewable. `-devsdk` strips the flag
at run time. Hiding a lever does not turn it off -- a non-zero default
still runs every boot. Before demoting an existing ConVar, grep
`platform/cfg/*.cfg` for its name.

Cross-thread ConVars need `FCVAR_ACCESSIBLE_FROM_THREADS`. Hot-path diags
are rate-limited and gated.

Console recipes (value differs from ship default only): one pasteable line
per engine, `name value;name value` with no space after `;`. Separate
**DEDI** and **CLIENT** lines. Boot-time levers also as `+name value`.
Include the lever under test, anything a cfg overrides, and any competing
lever that would confound the measurement.

S30 code uses `S30Log` plus the S30 ConVar/command registry. On the S30
client, watch names under the protected prefixes (`sdk_`, `bridge_`, `spire_`,
`demo_`, `cl_local_`, `rcon_`, `cl_rcon_`, `cl_onlineAuth`, `curl_`): script
reads are blanked and writes are refused for those names. New security or
host-control levers must live under one of those prefixes.

---

## Squirrel

Three VMs: SERVER (dedi), CLIENT, UI. Name `ServerScript_` /
`ClientScript_` / `SharedScript_`. Stack index 2 is the first argument.
Return through `SCRIPT_CHECK_AND_RETURN`. Treat script input as
attacker-controlled.

An uncaught server-VM error schedules `HS_GAME_SHUTDOWN` (~80 ms;
`Shutdown host game`). The player reads a random kick. Every
player-reachable `ExecuteFunction` (C2S ScriptRemote first) must check
`SCRIPT_ERROR`, log + drop, and restore `HS_RUN` if shutdown was
scheduled. Contain at the dispatch (`game/server/scriptremotefunctions.cpp`).
`Remote_RegisterServerFunction(..., "int", INT_MIN, INT_MAX)` plus
`default: Assert(false)` is a one-packet match kill -- register the real
range; default is `Warning` + return.

---

## Containment

Contain at the **boundary**, not at each handler.

| symptom | cause |
|---------|--------|
| `Shutdown host game` / random kick, no AV | uncaught `SCRIPT_ERROR` (above) |
| `Error(...)` then empty `HS_RUN` | `Error(NO_ERROR)` returned; do not `SetState(HS_RUN)` |
| silent close / `abort()` / huge `new` | wire `u32` size with no ceiling |
| dedi crash on compressed C2S | LZSS checked output only; pass `unInputSize` |
| AV after changelevel / toss | `void*` entity cache; key with `SDKEntityHandle` |

Wire sizes, counts, and names are attacker-controlled. Ceiling before
`new` / `VirtualAlloc` / bit-cursor move (`new (std::nothrow)` + drop).
Validate `dataLen` against remaining bits **before** moving `bitPos`.
Map names go through `Bridge_IsBareMapName` (`[a-zA-Z0-9_]{3,63}`) --
`..`, `/`, UNC are not a name. Signon `m_nDataBytes` is 22-bit
(`0x3FFFFF`); a 4 MiB ceiling wraps to 0.

Dedi entity caches: `SDKEntityHandle` / `SDKEntityMap`, erase on destroy,
`SDKEntityState_FlushAll` at LevelShutdown, apply to **every** map in the
file.

Snapshot desyncs are bit-exact. First-divergence wins; everything after
is cascade. Watch encode and decode. A hypothesis ruled out on one side
is not ruled out.

No allocations on per-snapshot / per-frame paths. Pre-size file-scope
buffers with a hard bounds check.

---

## Build

Release only. CMake lists sources at configure time -- re-run configure
after adding or removing a `.cpp` / `.h`, after CMake flag changes, or on
a fresh checkout. Incremental MSBuild ignores new TUs until then.

A header layout change needs a **clean** rebuild. Two layouts of one class
in one binary is a real failure mode. Trust a crash repro only after the
log shows `All N functions were compiled because no usable IPDB/IOBJ`.

```
cmake -B build_intermediate -G "Visual Studio 18 2026" -A x64
  -DBOOST_REGEX_STANDALONE=OFF -DOPTION_CERTAIN=OFF -DOPTION_RETAIL=ON
  -DOPTION_LTCG_MODE=ALL -DOPTION_WARNINGS_AS_ERRORS=OFF
```

Build the four product targets:

```
msbuild src/core/client.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
msbuild src/core/server.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
msbuild src/core_s30/client_s30.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
msbuild src/loader/loader.vcxproj -t:Build -p:Configuration=Release -p:Platform=x64
```

Build `loader` through its own vcxproj, not through a solution target name.
Never pipe MSBuild through `tail` / `head` -- the pipe hides the exit code.

`/EHa` is S21 client-only (`apply_client_seh_options`); `client_s30` and the
dedi keep `/EHsc`. `__try/__except` works under both.

Dead `_client.inl` files under `game/shared/` are merge artifacts -- not
in CMake. Ignore them when grepping callers.

Before writing a helper, search for the existing one. If it returns too
little, widen it -- do not copy it.

Pre-build checks (`tools/check_convar_names.py`, `tools/check_hot_path.py`)
and the `mod_tool_pin.h` release step are documented in `docs/BUILD.md`.

---

## WIP

Every new S21 feature lands behind `SDK_WIP` until it is finished. No feature
branches: the gate is the preprocessor. CMake `OPTION_WIP` defines it (default
OFF when `OPTION_CERTAIN=ON`, ON otherwise). S30 portal, sceneview and cubemap
capture are released S30 features and are not WIP-gated.

- New TUs: exclude from CMake unless `OPTION_WIP` (see the portal blocks in
  `game/CMakeLists.txt`). Call sites: `#if defined(SDK_WIP)` /
  `#endif // SDK_WIP`.
- A feature mods may require is advertised in `public/sdk_features.h`
  only under `SDK_WIP`, so `RequiresFeatures` refuses the mod on
  release builds.
- The base build must survive with WIP off: the client still
  recognizes and drops foreign frames, the dedi still refuses the
  feature's natives. Never leave a WIP-off build that AVs on live data.
- Graduation = delete the guards, keep the feature compiling with
  `OPTION_WIP` both ON and OFF, and confirm the CERT strings are gone
  from the release DLLs.

---

## Logs and crashes

File logs are OFF by default on the S21 client and dedi (release
minimum-disk): stdout is the log, and only crash-time files hit disk
(`apex_crash.txt` + `*.dmp` under `platform/logs/<role>/<GUID>/`,
`veh_crash.log` in `platform\`). File sinks are created only with `-devsdk` /
`-dev` / `-developer` / `-logfiles` (`-nologfiles` forces them off even
then); each such run writes its own `platform/logs/<client|server>/<GUID>/`
channel-split `.log` set. The S30 client writes `S30Log` files under
`platform/logs/client_s30/` unless `-nologfiles` / `-s30_nologfile` is given.

`apex_crash.txt` RVAs are already module-relative. DLL and PDB must match
the crashing build (size / mtime). Codebook and string-table changes need
a full client restart, not a reconnect.

When debugging a crash or hang, start from the log folder, then open the
minidump with the symbols of the exact build that crashed:

    cdb -z minidump.dmp -y <install>;<build>/game -c ".ecxr; k 40; ~*k 8; q"

Engine frames (`r5apex+0x...`) are engine code. Zero SDK frames does not
clear the SDK -- the bridge often supplied the bad input.

---

## Git

Stage **explicit paths**. Never `git add -A` / `git add .`.
`git status --short` before every commit. Log style
`unify: <subsystem> -- <summary>` (`client:` / `server:` when
product-specific). Smaller cohesive commits.

Revert means that change only. `git checkout HEAD -- <file>` only when
the whole file's recent history is meant to go.

---

## Checklist

- Hard tabs, Allman, `(void)`, matching banner.
- `C` / `I` / `V`; `m_` / `g_` / `s_` / `v_` + type letter.
- `eDLL_T` + `[Tag]` (S21) or `S30Log` (S30); stubs are loud.
- Observe-only ConVar is `FCVAR_DEVELOPMENTONLY`.
- Engine code via `Module_FindPattern` chains (or `S30Pattern_FindUnique` on
  S30), not raw RVAs.
- New detour: inline in the subsystem header, `REGISTER(VName)`.
- Dual-body: `#if CLIENT_DLL` is the product, not the folder.
- S21 client / `*_cl` reuse `vpc_cl`; `client_s30` does not link them.
- After `Error(NO_ERROR)`, hard-return.
- Player-reachable `ExecuteFunction` traps `SCRIPT_ERROR` and cancels
  `HS_GAME_SHUTDOWN`.
- Wire sizes / counts / names have a ceiling; LZSS takes input length;
  dedi caches are handle-keyed.
- `#endif // !X` on every conditional region.
- Pattern unique in the target binary.
- New S21 feature behind `SDK_WIP` until finished; S30 portal/sceneview/
  cubemap are unconditional.
- Fits the plugin API? Ship it as a plugin in a mod instead (see Plugins).
- Do not modernize the file you are in.
