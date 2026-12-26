# Development workflow

This is the short contributor workflow. The rules for writing code in this
tree are in `AGENTS.md`; build options and outputs are in `docs/BUILD.md`.

## 1. Configure and build

Run `CreateSolution.bat` once, then build the four Release targets
(`client`, `server`, `client_s30`, `loader`) with MSBuild or from
`build_intermediate/r5sdk.slnx`. Release only.

Re-run `CreateSolution.bat` whenever you add or remove a source file or
change CMake flags. If you change a class layout in a header, do a clean
rebuild of the affected products; incremental builds can otherwise keep two
layouts of the same class in one binary.

## 2. Follow the code conventions

The essentials (details in `AGENTS.md`):

- Match the surrounding file; do not modernize or reformat unrelated code.
- Hard tabs, Allman braces, `(void)` empty parameter lists, trailing
  `#endif // !X`.
- Detours use the existing `IDetour` / `REGISTER` table and
  `Module_FindPattern` chains (or `S30Pattern_FindUnique` on the S30 client).
  Never stack a second hook on an already hooked engine function.
- Unresolved patterns and missing hooks are logged and disable the feature;
  they are never silent.
- S21 code uses `eDLL_T` tags with `DevMsg` / `Warning`; S30 code uses
  `S30Log` and the S30 ConVar/command registry. New stubs are loud.
- Observe-only convars are `FCVAR_DEVELOPMENTONLY`; `FCVAR_RELEASE` is for
  levers that change behaviour.
- Treat wire data and script input as attacker-controlled: ceilings before
  allocation or cursor movement, keyed entity handles, checked return paths
  for script calls.
- Dual-body files (`#if defined(CLIENT_DLL)` / `#else`) compile for both
  products; never guess the product from the file path.
- The S21 client and its `*_cl` libraries use `vpc_cl`. `client_s30` is a
  standalone client and does not link those libraries; use its own logger,
  pattern matcher and plugin compatibility layer.

## 3. Adding a feature

- If the feature fits the plugin API (convars/commands, natives, hooks,
  usercmd, entity reads, plugin messages, storage), ship it as a plugin in a
  mod rather than changing the SDK. Guide: `tools/plugin/GUIDE.md`. Contract:
  `src/public/cafe_plugin/cafe_plugin.h`.
- New unfinished S21 features stay behind `SDK_WIP` until graduation
  (`OPTION_WIP`). S30 portal/sceneview/cubemap modules are released S30
  features and are built unconditionally; do not add WIP guards to them.
- New S21 features that mods may require must also be advertised in
  `public/sdk_features.h` under `SDK_WIP` so release builds refuse mods that
  need them.
- Update the relevant public doc when behaviour, supported builds, security
  boundaries or build steps change.

## 4. Checks and release steps

- `tools/check_convar_names.py` and `tools/check_hot_path.py` run as
  pre-build steps on the S21 `client` and `server` projects when Python is
  found. Fix duplicate names; if a new hot-path call is deliberate, update
  `tools/hot_path_baseline.txt` and explain it in review.
- Builds without `mod_tool_pin.h` have mod downloads disabled. For a release
  that ships mod downloads, run
  `py tools/gen_mod_tool_pin.py <path-to-r5f-modtool.exe>` before building
  the client products.
- Plugin tooling self-test: `python -I tools/plugin/selftest.py` (use
  `py -3` or your Python path as appropriate).
- Keep line endings as checked in; `.gitattributes` disables EOL conversion.
  Do not normalize files in bulk.

## 5. Changing the release pipeline

`.github/workflows/cert.yml` builds all four products in Release, writes
`SHA256SUMS.txt`, attests the artifacts for tags, and publishes a GitHub
release using `.github/release-notes/<tag>.md` with verification
instructions. Keep the workflow's toolset, SDK and CRT/link-input checks in
sync with the shipped builds when updating them, and keep the release notes
file name matching the tag.

## 6. Commits

- Stage explicit paths (`git add <path>`); never `git add -A` or `git add .`.
  Check `git status --short` before committing.
- Commit style: `unify: <subsystem> -- <summary>` (product-prefixed
  `client:` / `server:` for product-specific changes). Keep commits small and
  cohesive; do not mix unrelated reformatting with functional changes.
- Revert only the change intended; do not discard unrelated work in a file.

## 7. Debugging

Logs and crash files live under `platform/logs/<role>/<GUID>/`. S30 debug
logs go to `platform/logs/client_s30/` unless `-nologfiles` /
`-s30_nologfile` is passed. `apex_crash.txt` RVAs are module-relative; use
the PDB that matches the crashing DLL exactly when opening a dump. See
`AGENTS.md` for crash triage notes.
