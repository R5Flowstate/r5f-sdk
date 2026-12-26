# Security

This page summarizes the design of the SDK's local security boundaries. It
is not a vulnerability list. Report vulnerabilities privately as described in
the root `SECURITY.md` (GitHub Security Advisories on the repository; do not
open a public issue).

## Supported-build binding

- `client_s30` is bound to one host image: `src/core_s30/s30_image.h` lists
  the single supported PE TimeDateStamp (`0x6AAB34CE`). Unknown images get no
  hooks; the build fails closed.
- `loader.dll` selects the worker module from the host executable name and PE
  TimeDateStamp. Before calling `SDK_Init`, it checks that the worker path
  resolves under the host directory, meets a minimum file size, passes basic
  x64 PE header sanity, and matches an optional SHA-256 pin passed with
  `-r5sdk_worker_sha256` or the per-role environment variable
  (`R5SDK_CLIENT_DLL_SHA256`, `R5SDK_SERVER_DLL_SHA256`). Unset pin is a
  development/lab mode and is logged.
- `loader.dll` itself is mapped by the host executable's import table, before
  any SDK authenticity check can run. Ship only a known-good loader next to
  the host executable.

## S30 client network guard

`client_s30` installs a default-deny network guard at early init. Winsock
connect, send and name-resolution paths are refused and logged unless they
are loopback or explicitly allowed by the SDK:

- Loopback is accepted only as a loopback address (`127.0.0.0/8` parsed as an
  IPv4 literal, or `::1`) or the exact name `localhost`. Arbitrary hostnames
  are not treated as loopback, even if they begin with `127.`.
- SDK-opened egress is allowed for the online sign-in path, the configured
  master server, the server the player joins, and the fixed hosts used by SDK
  features (for example update/news checks and the configured Spire host).
- The HTTPS request helper does not allowlist a host by itself. Each caller
  must explicitly allow its host through the guard before making the request.
- WinHTTP connections are checked by host name at the WinHTTP connect entry
  point, which is the path WinHTTP uses to open a connection.

With `-offline` / `-noorigin`, the client also refuses to start the EA
platform client and refuses page opens; online those actions are only logged
because the EA app provides sign-in. Offline mode is intended for local and
lab use, not for online play.

## Script ConVar guard

On `client_s30`, script access to engine convars is filtered:

- Secret convars (for example connect password and match tokens) read back
  empty to script.
- Script writes to protected prefixes are refused. The protected prefixes
  are `sdk_`, `bridge_`, `spire_`, `demo_`, `cl_local_`, `rcon_`, `cl_rcon_`,
  `cl_onlineAuth` and `curl_`. New guard, trust or host-control levers belong
  under these prefixes.
- `DevTextBufferDumpToFile` only writes a plain text file name under a fixed
  prefix; script cannot use it as an arbitrary file write.

## Mod tool pin and mod downloads

- In-game mod downloads run through `r5f-modtool.exe`, pinned by SHA-256 in
  the generated `src/engine/client/mod_tool_pin.h`.
- A client built without the generated pin has mod downloads disabled; the
  mod manager reports the tool unavailable (`ToolPinned()` is false).
- The tool writes only into its staging directory; approved installs and the
  enable/order list are journaled and applied at the next start. See
  `docs/BUILD.md` for the release step that generates the pin.

## Development-only agent link

- The local agent link is off by default and only enabled with `-devsdk` or
  `-agentlink [port]`; `-noagentlink` turns it off. It binds only loopback
  (`127.0.0.1`), accepts only local clients, and requires a per-launch token
  written to `platform/agentlink_client.token`.
- It exposes script evaluation, console commands and log reading to a local
  client. `-devsdk` is a normal development flag with broad local control of
  the game process; do not use it on an untrusted machine or with untrusted
  local input, and do not ship launch configurations that enable it by
  default.
- Keep new development hooks behind explicit dev flags, bound to loopback,
  and out of release defaults.

## Logging

- `S30Log` writes its file log under `platform/logs/client_s30/` unless
  `-nologfiles` or `-s30_nologfile` is given; console output is unaffected.
- Spire debug logging redacts credential fields (`token`, `platformToken`,
  `password`, `key`) and withholds the credential endpoint body instead of
  printing request secrets.
