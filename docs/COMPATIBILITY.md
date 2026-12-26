# Compatibility

## Supported game builds

| product | supported build | identity check |
|---------|-----------------|----------------|
| `client` | `R5pc_r5-211_J12_CL6933961_2024_06_14_13_58` (S21 client) | S21 client image / launcher path |
| `server` | `R5pc_r5launch_N1094_CL456479_2019_10_30_05_20_PM` (S3 dedicated server) | dedicated executable name |
| `client_s30` | `R5pc_r5-301_J28_CL11570498_FSv30_1_2026_09_16_17_18` (S30 client), PE TimeDateStamp `0x6AAB34CE` | PE TimeDateStamp in `src/core_s30/s30_image.h` |

### S30 image gate

`client_s30` is tied to the single image listed in
`src/core_s30/s30_image.h`. `loader.dll` checks the host PE TimeDateStamp: it
loads `client_s30.dll` only for `0x6AAB34CE` and otherwise keeps the S21
`client.dll` path. Inside `client_s30`, hooks resolve only for known images;
on any other image `S30Image_Get` returns null and no hooks are installed. An
updated or patched executable is unsupported and fails closed rather than
running against shifted offsets.

## Products and client coverage

- **S21 client (`client`)** - retained. Builds the S21 bridge and the S21
  client-only gameplay modules in `src/game/client` and `src/engine/client`.
- **Dedicated server (`server`)** - one binary serves both clients.
  `+bridge_client_set auto|s21|s30` selects the client build; `auto` reads the
  install's client executable and treats non-S21 installs as S30. See
  `docs/ARCHITECTURE.md`.
- **S30 client (`client_s30`)** - a separate implementation in
  `src/core_s30`, not a link of the S21 client code. It carries its own S30
  net bridge, platform guards, mod manager, plugin host wiring, overlay,
  gameplay hooks, practice/demo tools, and portal/sceneview/cubemap tooling.

The S21 and S30 clients are not two builds of one module set. The S30 client
does not aim for line-for-line parity with every S21 client module; the
sections below list the main coverage and the compatibility shims honestly.

## S30 client feature coverage

Present in `client_s30` (source under `src/core_s30/`):

- Default-deny network guard, offline/EA-platform isolation, platform
  identity state, HTTPS helper, Spire master-server client, update/news check.
- Net bridge: signon, handshake, netchan, datablocks, persistence, activity
  mapping, usercmd, C2S traffic, script remote, user messages, HUD,
  prediction diagnostics and tolerance, netvars, payload bounds and guards.
- Script, localization, datatable, weapon KV and settings loading from disk;
  mod loading, playlists, script wrapping, mod manager and mod sync.
- S30 ConVar/command registry, console, dev menu, overlay/panels, browser,
  movement lab, PSO diagnostics, legacy lighting, Miles bank view.
- Plugins through the shared plugin host (wasm via WAMR) and the S30
  compatibility layer for the host's SDK calls.
- Gameplay tools: movement compatibility natives, dodge rules, aim settings
  mods, rig extension, trigger cannon, visual clutter, weapon cycle, RUI
  stretch, recoil practice, demo play/record/view, portal, sceneview,
  cubemap capture, static prop probe, collision debug.
- Portal, sceneview and cubemap capture are compiled unconditionally in every
  configuration, including CERTAIN builds.

S21 client modules that are **not** part of `client_s30` include the S21
client-only gameplay modules under `src/game/client/` (for example
`glide_flight`, `phase_door_depth`, `mantle_boost`, `mantle_boost_anim`,
`mantle_boost_rui`, `double_jump_power`, `c_zipline`, `jumppad_predict`,
`jump_rise_hold`, `weapon_akimbo_activity`, `halfduck_zip_parity`). They
remain available through the S21 `client` product.

## Compatibility shims in `client_s30`

S30 scripts can still name some S21 natives and convars. These are handled by
explicit compatibility code, not by porting the S21 module:

- **Movement compatibility natives** (`src/core_s30/gameplay/movement_compat.cpp`) register S21
  script names such as `MantleBoost_GetState`,
  `MantleBoost_GetTraversalProgress`, `MantleBoost_GetSweetSpotFrac`,
  `MantleBoost_GetUiSetting` and `MantleBoost_GetViewAngleRuiOffset`. Getters
  read S30 player state or S30 functions; the `SetLocal*` calls
  (`SetLocalMantleBoostProfile`, `SetLocalDoubleJumpPowerEnabled`,
  `SetLocalWallLaunchEnabled`) log once and do nothing because S30 carries
  those as settings fields driven by its own script settings.
  `MantleBoost_GetCrosshairRuiOffset` and `HasLocalUsedWallLaunch` have no S30
  equivalent: they log once as stubs and return default values.
- **Placeholder convars** (`src/core_s30/platform/convar_stubs.cpp`) register the convars
  scripts read that the S30 client does not define, so a script lookup does
  not raise an error and disconnect the client. These are placeholder
  definitions with defaults, not engine behaviour; a script reading one gets
  the stub value.
- **Plugin host stub** - `CrashHandler_SetModuleNotify` in `src/core_s30/mods/plugins.cpp`
  is a no-op because the S30 crash handler records the faulting module
  itself.

## S21 WIP gates

`OPTION_WIP` / `SDK_WIP` still gates the S21 client's unfinished portal gun,
scene views and cubemap capture modules. When `OPTION_CERTAIN=ON`,
`OPTION_WIP` defaults to `OFF`, so those S21 modules are left out of a CERT
S21 client unless explicitly enabled. The S30 client's corresponding modules
are not gated by `OPTION_WIP`.

## Verified scope

Compatibility is validated by building all four products and running their
startup checks; it is not a guarantee that every S21 feature exists on S30 or
that every S30 module matches S21 behaviour. Treat the lists above as the
source-derived status at this release; check the named source files for
current detail.
