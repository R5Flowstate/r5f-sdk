# Architecture

This repository is one source tree that produces three SDK products and an
injection loader. All products are detour layers over retail Apex Legends
binaries; none is a standalone game.

## Products

| product | output | host | role |
|---------|--------|------|------|
| `client` | `game/client.dll` | S21 `r5apex.exe` | S21 client SDK |
| `server` | `game/server.dll` | S3 `r5apex_ds.exe` | dual-client dedicated server SDK |
| `client_s30` | `game/client_s30.dll` | S30 client executable | S30 client SDK |
| `loader` | `game/loader.dll` | client or dedicated executable | staging and init gate |

Products are built from their own CMake targets:

- `src/core/client.vcxproj` and `src/core/server.vcxproj`
- `src/core_s30/client_s30.vcxproj`
- `src/loader/loader.vcxproj`

`client` and `server` share the `src/core` init and logging layer and the
engine/game tree. `client_s30` is a separate client implementation that does
not link the S21 `*_cl` libraries.

## Loader flow

`loader.dll` is imported by the host executable. At process attach it:

1. Relaunches the host with required flags if they are missing (live-client
   defaults on a cold start; the dedicated signon flags on a server). The
   relaunch passes a product flag so the child does not loop.
2. Picks the worker module from the host:
   - `r5apex_ds*.exe` -> `server.dll`
   - client with a known S30 PE TimeDateStamp -> `client_s30.dll`
   - any other client -> `client.dll`
3. For a known S30 image, loads `client_s30.dll` and calls its
   `S30_EarlyInit` export from `DllMain`, before host code runs. This arms the
   S30 log and the default-deny network guard early, because the S30 host
   starts resolving network hosts before `LauncherMain`.
4. Hooks the host's `LauncherMain` and, on entry, authenticates and loads the
   worker module from the host directory, then calls its `SDK_Init` export.

Worker authentication checks that the resolved path stays under the host
directory, meets a minimum file size, passes basic PE x64 header sanity, and
matches an optional SHA-256 pin (`-r5sdk_worker_sha256 <hex>` or the
`R5SDK_CLIENT_DLL_SHA256` / `R5SDK_SERVER_DLL_SHA256` environment variable).
`loader.dll` itself is mapped by the host's import table and must be shipped
as a known-good file; see `docs/SECURITY.md`.

## S21 client bridge vs S30 client

### S21 client (`client`)

The S21 bridge lives in the shared engine/game tree:

- `src/engine/client/` contains the S21 client engine hooks, the network
  bridge (`net_bridge_*`), connect/join auth, demo, Discord, lobby, local
  lobby, listen host, mod manager and update-check modules.
- `src/game/client/` contains S21 client gameplay modules (movement, mantle,
  zipline, akimbo, glide, phase door, and so on).
- The S21 client links the `*_cl` libraries built with the `CLIENT_DLL`
  layout and the `vpc_cl` precompiled header. These carry the S21 dual-ABI
  layouts for ConVar, Squirrel and related engine interfaces.

### S30 client (`client_s30`)

The S30 product is self-contained under `src/core_s30/`, grouped into
`bridge/`, `platform/`, `mods/`, `pak/`, `overlay/`, `gameplay/`, `practice/`
and `debug/` (plus `plugin_compat/` shims). It links only operating-system, CRT and selected third-party libraries plus the
shared plugin host; it does not link the S21 `*_cl` libraries.

Its modules fall into these roles:

- **Core** - entry points, image identity (`s30_image.h`), logging
  (`s30_log.*`), pattern matching (`s30_pattern.h`), S30 ConVar/command
  registry, console, crash hook, script print and natives.
- **Net bridge** - `bridge_*` modules for signon, handshake, netchan,
  datablock, persistence, activity, usercmd, C2S, script remote, user
  messages, HUD, prediction diagnostics/tolerance, netvars, guards and
  payload clamps; plus disk-backed script, localization, datatable, weapon KV
  and settings loading, and mod/playlist script wrapping.
- **Platform** - default-deny network guard, HTTPS helper, Spire master-server
  client, offline/EA-platform isolation, identity state, pak/bounds/module
  guards, ConVar policy, stringtable guard, FOV and hardware survey modules.
- **Overlay and UI** - overlay, panels, browser, dev menu, movement lab,
  console, ImGui configuration, PSO diagnostics, legacy lighting, Miles bank
  list.
- **Mods and plugins** - S30 mod manager, mod sync, pak preload/module
  handling, and the shared plugin host wired to the S30 client.
- **Gameplay and practice** - movement compatibility natives, dodge rules,
  aim settings mods, rig extension, trigger cannon, recoil practice, demo
  play/record/view, and related tools.
- **S30 tooling** - portal, sceneview, cubemap capture, static prop probe,
  collision debug and runtime patches. Portal, sceneview and cubemap capture
  are released S30 features and are compiled in every configuration.

The S30 client can carry S21-named script interfaces where scripts expect
them, but these are compatibility shims; see `docs/COMPATIBILITY.md`.

## Dual-client dedicated server

`server.dll` is one binary serving both S21 and S30 clients. The switch is
`Bridge_ClientIsS30()` in `src/game/shared/activity_s3_to_s21.cpp`:

- `bridge_client_set` convar (default `auto`), also read directly from
  `+bridge_client_set <value>` on the command line because send tables are
  rewritten before command-line convars are applied.
- `auto` checks the client executable in the install: a known S21 image means
  S21, anything else means S30.
- `s21` and `s30` force the client build.

Server, shared and engine code branch on this for activity ids, datatable
shapes, user-message mapping, usercmd checks, prediction fields and viewmodel
behaviour. S30.1 clients also send `sdk_client_build=s30` in connect userinfo;
S21 clients send no such key.

## Module map

| path | role |
|------|------|
| `src/core/` | S21 client and dedi init, entry points, detour registry/validator, logging, shared PCH |
| `src/core_s30/` | S30 client product |
| `src/engine/` | engine detours and hooks (client, server, shared) |
| `src/game/client/` | S21 client gameplay modules |
| `src/game/server/` | dedicated server gameplay modules |
| `src/game/shared/` | shared game code, activity tables and S3-to-client mapping |
| `src/loader/` | `loader.dll` |
| `src/pluginsystem/` | plugin host, mod system, verification and wasm runtime glue |
| `src/public/cafe_plugin/` | plugin C API contract |
| `src/public/`, `src/tier*`, `src/vstdlib/`, `src/vscript/`, `src/networksystem/`, `src/vpklib/`, ... | SDK foundations, engine interfaces and libraries |
| `src/thirdparty/` | vendored dependencies |
| `tools/` | build checks, activity table generators, and plugin build/check/sign tools |

## Plugin system

Plugins are compiled C/C++ that extend a mod without an SDK rebuild. The
shared host lives in `src/pluginsystem/`; the contract header is
`src/public/cafe_plugin/cafe_plugin.h`; the author guide is
`tools/plugin/GUIDE.md`.

- The host exposes convars and commands, Squirrel natives (server, client and
  UI VMs), level/frame/connect/chat hooks, usercmd rewrite, player and entity
  reads, client-server plugin messages, per-plugin storage and declared-host
  HTTPS.
- Wasm plugins run in WAMR with instruction, memory and frame budgets. Native
  plugins use the same C API with an empty import table and are restricted to
  first-party or operator-pinned use. Mods carry plugin source, never a
  compiled `.wasm` or `.dll`.
- The S21 client links the plugin host as `pluginsystem_cl` and the dedi links
  plain `pluginsystem`. `client_s30` compiles the shared host sources directly
  and provides the SDK interfaces they expect through `plugins_s30_compat.h`
  and the `plugin_compat/` shim headers placed ahead of the include path. Keep
  this compatibility surface in mind when changing shared host code; it must
  compile for both hosts.

## Shared bridge and skip helpers

Engine-free wire helpers are shared between products:

- `src/engine/shared/msg_skip.h` - verdict-only S3 message body widths for
  non-sendtable messages (`BridgeSkip_*`), plus the CreateStringTable
  entry-count check. Used by the S21 bridge and by S30 bridge modules
  (datablock, frametime, handshake, netchan).
- `src/engine/shared/cmdq_shed.h` - wire format for the server-to-client
  command-queue shed frame and its constants.

Keep these headers engine-free and include-light so both clients and the
dedicated server can compile them.

## Generated tables

Some data tables are generated and checked in as headers:

- `src/game/shared/activity_s30_table.h` - the single S30 activity table and
  S3/S21-to-S30 mapping, generated by `tools/activity_tables.py` from the
  engine activity lists and `tools/activity_list.py`. It is shared by the
  server (`activity_s3_to_s21.cpp`) and the S30 client
  (`bridge/bridge_activity.cpp`). The S21 activity list and mapping are in
  `src/game/shared/activity_s21_enum.h` and `activity_s3_to_s21_table.h`.
- `src/core_s30/platform/pdef_s30_missing_types.h` - S30 persistent-var types missing
  from the dedi's pdef.

Do not hand-edit generated headers. Update the source data and regenerate.
