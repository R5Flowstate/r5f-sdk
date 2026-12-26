# Cafe plugins: author guide

A plugin is compiled C or C++ that the game loads next to the engine. It can register
console variables and commands, add Squirrel natives, react to server events, rewrite
player input, read player and entity state, talk to its own copy on the other side of
the connection, keep a small private store and private files on disk, run timers, and
make HTTPS requests to hosts it declared. It cannot open arbitrary files, sockets or
processes, and it cannot call anything that is not in the API below.

Contract header: `src/public/cafe_plugin/cafe_plugin.h`. Tools: this folder
(`README.md` covers the tool flags in depth). Working sample: `samples/chatfilter`.

---

## 1. Plugins, mods and DLLs

| | Mod | Wasm plugin | Native plugin |
|---|---|---|---|
| Contains | scripts, assets, paks, plugin **source** | `plugin.wasm` | `plugin.dll` |
| Runs on player PCs | yes | yes (sandboxed) | first-party only |
| Runs on servers | yes | yes | first-party, or operator-pinned |
| Can call Win32 / CRT | no | no | no (empty import table) |
| How it reaches players | mod install | signed curated list or community lane | first-party only |

- **Plugin source is what the verified list ships.** A verified mod carries plugin
  source at `plugins/<namespace>__<name>/` (`plugin.json` + `src/`). The curators
  build it, sign it and host the binary; players only load a binary whose SHA-256 a
  signed statement names. A community mod may also carry a prebuilt `plugin.wasm`
  inside the mod zip; it is installed only after the player turns on "Allow
  community mods" and is accepted only when `community.json` lists its hash. Plugin
  binaries are never dropped loose into the mod folder by the tools.
- **Players only ever run wasm.** A wasm plugin runs in a sandbox with an instruction
  budget, a frame-time budget and bounds-checked memory. A bad plugin is stopped and
  switched off for the session; it cannot take the game down.
- **Native DLLs are for server operators.** They use the exact same C API and nothing
  else. The checker refuses any import, a DllMain, TLS and writable+executable
  sections, so a DLL cannot call Windows or the C runtime. Native buys speed, not
  extra power. Native runs in-process with no sandbox, so third-party native code
  never loads from the signed list: players run a local server from the same install,
  and its enabled plugins are theirs. A hosted server runs third-party native code only
  through the operator lane (section 8), pinned by hash.
- **Write once, build both.** The same sources build to wasm or native with one flag.

---

## 2. Quick start (wasm, local dedi)

You need Python 3.10 or newer and wasi-sdk 34.

```
myplugin/plugin.json
myplugin/src/main.c
```

Inside a mod this folder is `plugins/<namespace>__<name>/` and the id is that folder name
(section 9). A bare id like `hello` is fine for local testing.

`plugin.json`:

```json
{"id":"hello","version":"1.0.0","tier":"wasm","realm":"server","api":1,"caps":["log","convars","events"]}
```

`src/main.c`:

```c
#include "cafe_plugin.h"

static int32_t s_greet;

static uint32_t slen(const char* s)
{
	uint32_t n = 0;
	while (s[n])
		++n;
	return n;
}

static void say(const char* s)
{
	cafe_log(CAFE_LOG_INFO, s, slen(s));
}

int32_t cafe_plugin_init(void)
{
	static const char help[] = "Greet players when they join";
	s_greet = cafe_convar_register("greet", 5, "1", 1, help, slen(help), CAFE_CVAR_ARCHIVE);
	if (s_greet < 0)
		return CAFE_ERR;
	say("loaded");
	return CAFE_OK;
}

int32_t cafe_on_client_connect(int32_t slot)
{
	if (cafe_convar_get_int(s_greet))
		say("a player is joining");
	return 1;
}

/* wasm links every callback, so define the ones you do not use. */
int32_t cafe_plugin_shutdown(void) { return CAFE_OK; }
int32_t cafe_on_level_init(void) { return CAFE_OK; }
int32_t cafe_on_level_shutdown(void) { return CAFE_OK; }
int32_t cafe_on_frame(void) { return CAFE_OK; }
int32_t cafe_on_client_disconnect(int32_t slot) { return CAFE_OK; }
int32_t cafe_on_chat(int32_t slot, int32_t teamOnly) { return 1; }
int32_t cafe_on_usercmd(int32_t slot) { return CAFE_OK; }
int32_t cafe_on_net(int32_t slot) { return CAFE_OK; }
int32_t cafe_on_native(int32_t vm, int32_t fnId) { return CAFE_OK; }
int32_t cafe_on_command(int32_t cmdId) { return CAFE_OK; }
int32_t cafe_on_timer(int32_t id) { return CAFE_OK; }
int32_t cafe_on_http(int32_t id, int32_t status, int32_t bodyLen) { return CAFE_OK; }
```

Build straight into a dev folder (the folder name must equal the plugin id):

```
python -I tools/plugin/build_plugin.py myplugin --toolchain <wasi-sdk-34> --out <devdir>/hello --tier wasm
```

Add this to the server's launch arguments (in the launcher, use the Dev profile; the
player profile drops it):

```
-plugin_dev <devdir>
```

The console prints `[PLUGIN] loaded=1 ...` and a line with `hello@1.0.0 wasm ... src=dev`.
`plugin_list` prints it again at any time. Your convar is `hello_greet`. Every log line
from the plugin starts with `[plugin:hello]`.

---

## 3. `plugin.json`

Exactly these six keys, plus optional `hosts`, nothing else:

| Key | Rule |
|---|---|
| `id` | `[a-z0-9_]{3,32}`, not starting with `_`. Prefixes every name you register. |
| `version` | `MAJOR.MINOR.PATCH`, each 1 to 6 digits. |
| `tier` | `wasm` or `native`. The build `--tier` flag overrides it. |
| `realm` | `server`, `client` or `both`. The plugin only loads where this matches. |
| `api` | 1 up to `CAFE_PLUGIN_API_VERSION` (2). |
| `caps` | Up to 12 unique names from the table in section 5. |
| `hosts` | Optional. Up to 8 lowercase hostnames `[a-z0-9.-]{1,64}`; no scheme, port, path, leading or trailing dot, `..`, `localhost`, `*.localhost`, `*.local`, or IP literal (all digits and dots). Required non-empty when `http` is in `caps`; absent or empty when it is not. |

`api` 2 is required when `caps` includes `files`, `timers` or `http`, or when the
`hosts` key is present. A v1 plugin (`api: 1`, six keys, v1 caps) loads unchanged.

A host call outside your caps returns `CAFE_DENIED`. A callback outside your caps never
fires. Ask for the least you need; reviewers read the cap list first.

Source tree rules: only `.c .cpp .h .hpp .inc .md .txt`; at most 4 MiB, 512 files and
512 directories; no symlinks or junctions; no absolute or `..` includes; no inline
assembly, `.incbin` or `#embed`.

---

## 4. How the API behaves

- **Return codes.** `CAFE_OK` 0, `CAFE_ERR` -1, `CAFE_DENIED` -2 (missing cap, wrong realm
  or wrong callback), `CAFE_BADARG` -3, `CAFE_NOTFOUND` -4, `CAFE_FULL` -5. Calls that
  return a count or a handle use a negative value for failure.
- **Strings are pointer + length.** Nothing reads to a NUL. You pass the length.
- **Reading strings.** Functions that fill `buf` return the length. Pass `cap` 0 to ask
  for the length first. A buffer smaller than length + 1 returns `CAFE_ERR` and writes
  nothing. Output is always NUL-terminated.
- **Registration happens in `cafe_plugin_init` only.** Convars, commands and script
  natives registered later return `CAFE_DENIED`.
- **Context-bound calls.** `cmd_*` work only inside `on_command`, `arg_*` / `ret_*` /
  `script_error` only inside `on_native`, `chat_text` only inside `on_chat`, `usercmd_*`
  only inside `on_usercmd`, `net_read` only inside `on_net`, `http_read` only inside
  `on_http`.
- **One thread.** Every callback runs on the game's main thread. If a callback triggers
  another callback into the same plugin (a native that runs a console command of
  yours), the inner one is queued (8 deep) and runs when the outer one returns.
- **`cafe_plugin_init` must return `CAFE_OK`.** Anything else leaves the plugin loaded
  but disabled for the session; its names stay reserved and do nothing.
- **Plain text.** Convar defaults, help text and convar values may not contain control
  characters, `"` or `;` (so a value can never chain a second console command).
- **Names are yours alone.** A convar or command whose full name the game already has
  is not registered: the handle reads its default and sets do nothing. The client
  registers the game's own names after plugins load, so this is decided when the
  console comes up and logged as `[PLUGIN] convar <name> already exists`.
- **Players cannot touch server plugin names.** A connected client's string command
  naming any plugin convar or command is dropped.

---

## 5. Caps and host functions

`S` = server realm, `C` = client realm.

### Always available

| Function | Realm | Notes |
|---|---|---|
| `api_version()` | S C | Host API version. |
| `realm()` | S C | `CAFE_REALM_SERVER` or `CAFE_REALM_CLIENT`. |
| `time()` | S C | Seconds since the host started, as a double. |
| `log(level, msg, len)` | S C | `CAFE_LOG_INFO` or `CAFE_LOG_WARN`. 1024 chars per line, 50 lines per second; extra lines are dropped. Control characters become spaces. |

### `convars`

| Function | Realm | Notes |
|---|---|---|
| `convar_register(name, len, def, len, help, len, flags)` | S C | Init only. Name `[a-z0-9_]{1,48}`, becomes `<id>_<name>`. Default and help at most 256 chars. `flags` is 0 or `CAFE_CVAR_ARCHIVE` (saved across runs). Returns a handle. 32 per plugin. Fails if the full name already exists. |
| `convar_get_int / get_float / get_string(h, ...)` | S C | Your own convars only. Strings up to 1024 chars. |
| `convar_set_string(h, val, len)` | S C | Plain text, at most 1024 chars. |
| `concommand_register(name, len, help, len, cmdId)` | S C | Init only. Becomes `<id>_<name>`. 32 per plugin. Runs `on_command(cmdId)`. On the server, only the server console and RCON run it; a connected player cannot. |
| `cmd_argc()` / `cmd_arg(i, buf, cap)` | S C | Inside `on_command`. Argument 0 is the command name. 64 arguments at most. |

### `script`

| Function | Realm | Notes |
|---|---|---|
| `script_register(vm, name, len, argTypes, argCount, retType, fnId)` | S C | Init only. `vm`: `CAFE_VM_SERVER` on the server; `CAFE_VM_CLIENT` or `CAFE_VM_UI` on the client. Name `[A-Za-z0-9_]{1,48}`, visible to scripts as `plugin_<id>_<name>`. Up to 8 arguments of `CAFE_T_INT/FLOAT/BOOL/STRING/VECTOR/ENT`; return any of those or `CAFE_T_VOID`. 1024 natives per VM shared by all plugins. Calls run `on_native(vm, fnId)`. |
| `arg_count()`, `arg_int/float/bool(i)`, `arg_string(i, buf, cap)` | S C | Inside `on_native`. The type must match what you registered. Strings are at most 4096 bytes. |
| `arg_vector(i, float out[3], 12)` | S C | Inside `on_native` for a `CAFE_T_VECTOR` argument. `outBytes` must be 12. Returns `CAFE_OK`. |
| `arg_ent(i)` | S C | Inside `on_native` for a `CAFE_T_ENT` argument. Returns the entity handle, 0 for null. |
| `ret_int/float/bool(v)`, `ret_string(s, len)` | S C | Inside `on_native`. Must match the registered return type. Strings are cut at 4095 bytes. No `ret_*` call returns the type's zero value. |
| `ret_vector(x, y, z)` | S C | Inside `on_native` for a `CAFE_T_VECTOR` return. |
| `ret_ent(ent)` | S C | Inside `on_native` for a `CAFE_T_ENT` return. |
| `script_error(msg, len)` | S C | Inside `on_native`. Raises a script error in the caller with your message (255 chars). |
| `script_push_int/float/bool(v)`, `script_push_string(s, len)` | S C | Stage one argument for the next `script_call`. At most 8. Strings are copied, at most 4096 bytes. |
| `script_push_vector(x, y, z)`, `script_push_ent(ent)` | S C | Stage a vector or entity handle argument. An argument the target VM cannot carry is refused by `script_call`. |
| `script_call(vm, name, len)` | S C | Queue a void script call, fire and forget. `name` must start `PluginCallback_<id>_`; at most 8 staged arguments; 64 queued per plugin, dropped at level shutdown. Runs on the main thread at a safe point, never inside another VM call. Clears the staged arguments whether queued or refused; arguments staged in one callback do not carry over to the next. A missing function logs one warning. |

From Squirrel:

```squirrel
bool added = plugin_chatfilter_AddWord( "badword" )
```

A script that names a native compiles only while that plugin is loaded. Call a plugin's
natives only from content that requires that plugin.

### `events`

| Callback / function | Realm | Notes |
|---|---|---|
| `on_level_init()`, `on_level_shutdown()` | S C | Map load and unload. |
| `on_frame()` | S C | Once per frame. Counts against the frame budget (section 7). |
| `on_client_connect(slot)` | S | Return 0 to refuse the connection, 1 to allow it. |
| `on_client_disconnect(slot)` | S | |
| `on_chat(slot, teamOnly)` | S | Return 0 to block the message, 1 to let it through. |
| `chat_text(buf, cap)` | S | Inside `on_chat`: the message text. |
| `on_player_spawned(slot)` | S | A player respawned. Bots have slots too. |
| `on_player_killed(victimSlot, attackerSlot)` | S | A player was killed. `attackerSlot` is -1 when no player is the attacker. |
| `on_damage(victimEnt, attackerEnt, damageMilli)` | S | Observe-only damage from the platform damage callback. `damageMilli` is health + shield damage in thousandths of a point; handles are `CafeEnt` values (0 for none). |

### `usercmd` (server)

`on_usercmd(slot)` runs for each input packet a player sends, before the game moves them.

| Function | Notes |
|---|---|
| `usercmd_get(field)` | `CAFE_CMD_FORWARD`, `SIDE`, `UP` (move axes) and `PITCH`, `YAW`, `ROLL` (view angles). |
| `usercmd_set(field, value)` | Rewrites that field for this packet. |
| `usercmd_buttons()` | Button bits held this packet. |
| `usercmd_clear_buttons(mask)` | Releases those buttons for this packet. |

### `entities` (server)

| Function | Notes |
|---|---|
| `player_max()`, `player_connected(slot)` | Slots run from 0 to `player_max() - 1`. |
| `player_name(slot, buf, cap)`, `player_uid(slot, buf, cap)` | Display name and account id. |
| `player_ent(slot)` | A `CafeEnt` handle, 0 for none. Handles are re-checked on every call, so a stale one simply fails. |
| `ent_valid(e)`, `ent_health(e)`, `ent_team(e)` | |
| `ent_origin(e, float out[3], 12)` | World position. |
| `ent_set_health(e, hp)` | Living entities only, `hp` 1 to the entity's max health, main thread. Returns `CAFE_OK`, `CAFE_NOTFOUND` for a stale handle, `CAFE_BADARG` for an out-of-range value, `CAFE_ERR` for a dead entity. |

Client realm notes:

| Function | Notes |
|---|---|
| `local_player()` | Client returns the local player's `CafeEnt` handle; server returns 0. |
| `ent_valid(e)`, `ent_health(e)`, `ent_team(e)`, `ent_origin(e, out, 12)` | Work on the local player handle (and any handle the client resolves). `ent_set_health` is server-only and returns `CAFE_DENIED` on the client. |

The client product supplies its own entity provider, so `local_player()` and the client
`ent_*` reads work on the S30 client.

### `net`

Your plugin's server copy and client copy can send each other byte messages. Use this
for client-side features that need data from the server.

| Function | Realm | Notes |
|---|---|---|
| `net_send(slot, data, len)` | S C | At most 1024 bytes. The server sends to one player slot. On the client the slot is ignored and the message goes to the server. Returns `CAFE_FULL` when rate limited. |
| `on_net(slot)` + `net_read(buf, cap)` | S C | `slot` is the sender on the server and -1 on the client. |

A message is delivered only to the plugin with the same id **and the same build**: the
first 4 bytes of the artifact hash ride in every frame. So a `net` plugin is normally
`realm: both`, with one artifact running on both sides.

Rate limits:

| Direction | Messages | Bytes |
|---|---|---|
| Client to server, per player | 32/s, burst 64 | 16 KiB/s |
| Server to one player | 32/s, burst 32 | 16 KiB/s, burst 8 KiB |
| Server to all players | 64/s, burst 32 | 32 KiB/s, burst 16 KiB |
| Client outbound | 64/s, burst 128 | queue of 32 |

### Plugin to plugin

Plugins loaded in the same host process (same realm) can find each other and exchange messages.
The sender id is always supplied by the host, never by the sender, and message bytes are copied
(no pointers cross the boundary).

| Function | Realm | Notes |
|---|---|---|
| `plugin_find(id, len)` | S C | Returns a handle (1..N) for a loaded, enabled plugin with that id, or `CAFE_NOTFOUND`. |
| `plugin_send(id, len, data, len)` | S C | Queues at most 1024 bytes to that receiver (same realm; a disabled receiver is `CAFE_NOTFOUND`). 64 queued per receiver, then `CAFE_FULL`. |
| `on_plugin_message(from, len)` (export) | S C | Optional. `from` is the sender's handle, `len` the message length; runs on the main thread through the drain path. |
| `plugin_message_from(buf, cap)` | S C | Inside `on_plugin_message`: the sender's id. |
| `plugin_message_read(buf, cap)` | S C | Inside `on_plugin_message`: the message bytes. `cap` 0 asks for the length. |

A message loops end at the 64-entry receiver queue and the per-frame budget.

### `storage`

A private key/value store per plugin, on disk under `platform/plugin_data/<id>/kv/`.

| Function | Notes |
|---|---|
| `storage_get(key, len, buf, cap)` | Returns the value size (`cap` 0 asks for the size). `CAFE_NOTFOUND` when missing. |
| `storage_set(key, len, val, len)` | Replaces the value. |
| `storage_delete(key, len)` | |

Keys are `[a-z0-9_.-]{1,64}`, cannot be `.` or `..` and cannot end with `.`. All values
together are capped at 1 MiB per plugin (`CAFE_FULL` past that). A `both` plugin whose
server and client run from one install shares that folder.

### `files`

A private file tree per plugin on disk under `platform/plugin_data/<id>/files/`, created
on the first write. Paths are 1 to 128 characters, `/`-separated segments of
`[A-Za-z0-9_.-]+`: no empty segment, no leading or trailing `/`, and no `.` or `..`
segment. Anything else is `CAFE_BADARG`.

| Function | Notes |
|---|---|
| `file_read(path, len, buf, cap)` | Returns the file length; `cap` 0 asks for the length. Output is NUL-terminated; a buffer smaller than length + 1 returns `CAFE_ERR` and writes nothing. Missing is `CAFE_NOTFOUND`. At most 4 MiB per file. |
| `file_write(path, len, data, len)` | Creates parent directories, writes a temp file and renames it over the target. At most 4 MiB per file, 256 files and 32 MiB in total per plugin (`CAFE_FULL`). Writes also draw from a per-plugin budget: a 4 MiB burst that refills at 1 MiB/s; an empty budget returns `CAFE_FULL`. |
| `file_delete(path, len)` | Missing is `CAFE_NOTFOUND`. Removes parent directories that became empty, up to `files/`. |
| `file_list(dir, len, buf, cap)` | Non-recursive names of files and subdirectories, each followed by NUL. Returns bytes written; `cap` 0 asks for the size; an empty directory returns 0. |
| `file_size(path, len)` | Bytes, or `CAFE_NOTFOUND`. |

### `timers`

| Function | Notes |
|---|---|
| `timer_set(ms, repeat)` | `ms` 10 to 3600000, `repeat` 0 (one-shot) or 1 (repeating). Returns a timer id 1 to 16, or `CAFE_FULL` when all 16 are armed. |
| `timer_cancel(id)` | `CAFE_NOTFOUND` when not armed. |
| `on_timer(id)` | Fires on the main thread from the frame pump. One-shot timers disarm before the call; repeating timers re-arm after it. Does not fire while the plugin is disabled; shutdown cancels all. |

### `http`

Outbound HTTPS only, to the hosts named in `plugin.json`'s `hosts` list. Loopback,
private, link-local, CGNAT, multicast, unspecified and their IPv6 / v4-mapped
equivalents are refused after name resolution.

| Function | Notes |
|---|---|
| `http_request(method, url, urlLen, body, bodyLen)` | `method` 0 GET, 1 POST. URL is `https://host[:port]/path`, 8 to 1024 chars, no userinfo, `#`, `@`, `\`, spaces, control characters or `..`. `?` is allowed after the first `/` following the host, and `%` only as `%XX`. The host (lowercased, without port) must match one `hosts` entry exactly. POST body at most 64 KiB. Returns a request id 1 to 8, or a negative error. Max 8 in flight per plugin and 30 requests per minute (`CAFE_FULL`). Clears any headers staged by `http_header`, whether the call succeeds or not. |
| `http_header(name, nameLen, value, valueLen)` | Stages one request header for this plugin's next `http_request`. Up to 8; name `[A-Za-z0-9-]{1,64}`, value 1 to 1024 printable ASCII bytes. `host`, `content-length`, `transfer-encoding`, `connection`, `cookie` and `proxy-*` are refused. |
| `http_read(buf, cap)` | Inside `on_http` only. Returns the response body length; `cap` 0 asks for the size. |
| `on_http(id, status, bodyLen)` | Fires on the main thread when a request completes. `status` is the HTTP status, or 0 for a transport failure. The body is freed after the callback returns. |

Requests run off the main thread (libcurl) with a 10 s timeout, redirects disabled, and a
1 MiB response cap (a larger response is reported as status 0). Shutdown waits at most
2 s for the worker and leaves anything it still uses alone on timeout.

---

### `cafe_plugin.hpp` (C++17)

`src/public/cafe_plugin/cafe_plugin.hpp` is a header-only C++17 wrapper over the C header: `cafe::Str`
string views, `cafe::Buf` + `cafe::Format` / `cafe::LogFmt` bounded formatting (no stdio, no
allocation), `cafe::ConVar`, `cafe::Command`, `cafe::Ent`, `cafe::FindPlugin` / `SendPlugin`,
`cafe::PluginMessageFrom` / `cafe::PluginMessageRead`, and `CAFE_PLUGIN_HPP_CALLBACKS({...})`
which defines every export from one `cafe::Callbacks` initializer. On native follow it with
`CAFE_NATIVE_ENTRY()` in the same file. The tools copy the wrapper beside `cafe_plugin.h`.
`samples/eventdemo_cpp` is the `eventdemo` sample ported to it; the C sample stays.

## 6. C environment

- **Wasm** is built with wasi-sdk 34 (`wasm32-wasip1`, `-O2`, no exceptions, no RTTI).
  The libc subset that needs no system calls works (`string.h`, `stdlib.h`, `math.h`,
  `malloc`). `printf` output is discarded, so use `cafe_log`. There is no file access.
  The WASI clock and `random_get` (OS randomness) work. Memory is capped at 64 MiB.
  There is no `main`: the module is a reactor, and the host runs its static
  initializers before `cafe_plugin_init`.
- **Native** is built with MSVC `/O2 /GS- /NODEFAULTLIB /NOENTRY`. There is no C runtime at
  all: `cafe_crt.c` provides only `memset`, `memcpy`, `memmove`, `memcmp` and
  `_fltused`. Put `CAFE_NATIVE_ENTRY()` in exactly one `.c` file. Native plugins do not
  need the unused-callback stubs.
- **C++** works on both tiers without exceptions or RTTI. Keep `extern "C"` on the
  callbacks (the header already wraps its declarations).
- **Both builds are reproducible.** Building the same sources on two machines gives the
  same bytes, which is what lets two people vouch for one artifact.

---

## 7. Budgets, faults and quarantine

| Limit | Server | Client |
|---|---|---|
| Instructions per callback (wasm) | 20 million | 5 million |
| Wall clock per frame, all callbacks summed | 4 ms | 2 ms |
| Memory (wasm) | 64 MiB | 16 MiB |
| Plugins loaded | 64 | 64 |

- A plugin that goes past the frame budget, or a wasm plugin that runs out of
  instructions or traps, is disabled for the session with one warning. The game keeps
  running.
- A native plugin that crashes the process is recorded in
  `platform/plugin_data/_crashes_<realm>.txt`. Two recorded crashes quarantine that
  exact build. Launch with `-plugin_quarantine_reset` to clear the ledger.
- `-pluginsystem_disable` loads no plugins at all.

---

## 8. Where plugins load from

| Lane | Realm | How | Signature |
|---|---|---|---|
| Signed (Verified) | server and client | `platform/plugins/<id>/<version>/plugin.wasm` (or a first-party `.dll`) named in the signed curated list and enabled in `platform/plugins/enabled.json` | Required |
| Community | server and client | `platform/plugins/<id>/<version>/plugin.json` + `plugin.wasm`, allowed by `platform/plugins/community.json` and enabled in `platform/plugins/enabled.json` | Hash entry in `community.json` |
| Dev | server and client | `-plugin_dev <dir>`: each `<dir>/<id>/` holds `plugin.json` and the artifact. The client and native plugins also need `-devsdk`. | None, local testing only |
| Operator | server only | `-plugins_unsigned` with `platform/cfg/plugins_trust.cfg` | Pinned by hash |

Community lane: `platform/plugins/community.json` is written by the launcher only after
the user turns on "Allow community mods" (a server operator writes it to opt in). It is
at most 64 KiB and 64 entries, with fixed key order:

```json
{"v":1,"plugins":[{"id":"chatfilter","version":"1.0.0","sha256":"<64 lowercase hex>","caps":["log","convars"],"hosts":[]}]}
```

A plugin is accepted from this lane when its manifest matches the entry's id, version,
caps and hosts, its `plugin.wasm` SHA-256 matches the entry, the tier is `wasm` (native is
refused), the id/version is not in the curated list, and the manifest's `id@version` is
listed in `enabled.json`. Curated revocations apply to every lane. The load report prints
`src=community`, and a server with community plugins counts as unverified.

`enabled.json`:

```json
{"v":1,"enabled":["chatfilter@1.0.0"]}
```

`enabled.json` is read once, independently of `curated.json`, and is required for both
the signed and community lanes. If it is missing or malformed, no plugin loads and one
log line says why. A pin with no matching curated or community entry is reported as
`not listed` only when `community.json` does not list it.

`plugins_trust.cfg`, one plugin per line (the folder `platform/plugins/<id>/<version>/`
holds `plugin.json` and the artifact):

```
<sha256 of the artifact, 64 hex> chatfilter@1.0.0
```

On the player profile the launcher removes `-plugin_dev` and `-plugins_unsigned` from
everything it starts, including pasted extra arguments, so a player cannot be talked into
loading unsigned code. The Dev profile keeps them. A host with
dev plugins prints `[PLUGIN] dev plugins are loaded unsigned` on every map load, and a
client with dev plugins reports that to the server it joins.

---

## 9. Publishing a plugin

Players only load plugins that went through this flow:

1. **Ship the source in your mod** at `plugins/<namespace>__<name>/`:
   ```
   plugins/<namespace>__<name>/plugin.json
   plugins/<namespace>__<name>/src/...        .c .cpp .h .hpp .inc (+ .md .txt)
   ```
   The folder name is the plugin id and must equal `id` in `plugin.json`. Dependencies go
   in `src/` as source; no prebuilt libraries, build scripts or binaries. Include a license
   that lets the curators compile and redistribute the binary. The mod packager
   (`build.py` in the mods repo) checks this layout. Reviewers start from the cap list.
2. **Two builders** build it on separate machines straight from the mod's plugin folder:
   ```
   python -I tools/plugin/build_plugin.py <mod>/plugins/<id> --toolchain <wasi-sdk-34> --out a --tier wasm
   ```
   Both `build.json` files must report the same `source_sha256` and `artifact_sha256`.
   A mod update that changes the source is a new version and a new review.
3. **Statement.** The two builds and one to four distinct reviewers go into one statement:
   ```
   python -I tools/plugin/sign_plugin.py statement --build a/build.json --build b/build.json --builder-a <name> --builder-b <name> --realm both --caps log,net --approved-by <reviewer> --out statement.json
   ```
   Native needs `--first-party`; the signed list never loads third-party native code.
4. **Sign offline.** The plugin key holder signs the exact statement bytes:
   ```
   python -I tools/plugin/sign_plugin.py sign --key plg1.priv.pem --statement statement.json --out statement.sig
   ```
5. **Upload** the artifact to the content store, named by its SHA-256.
6. **List it.** The master server checks the signature and the URL, then publishes it in the
   next curated list:
   ```
   r5fms plugin add --statement statement.json --sig statement.sig --url https://cdn.r5flowstate.org/cas/<aa>/<artifact_sha256>
   ```
7. **Revoke** a version at any time. Every client drops it on the next list:
   ```
   r5fms plugin revoke <id> <version> --reason "<why>"
   ```

### What players see

- The launcher's Plugins page lists the signed plugins. Players install, enable, disable
  and remove them. Every download is checked against the signed hash.
- A server that runs a signed `realm: both` plugin advertises it as required. When a
  player joins, the launcher installs and enables it from the curated list, then restarts
  the game before connecting.
- Each client reports the plugin builds it loaded to the server it joins.

---

## 10. Troubleshooting

`[PLUGIN] loaded=N refused=M (sig hash revoked realm expired quarantine other)` prints at
every boot.

| Bucket | Meaning |
|---|---|
| `sig` | The statement signature or the curated list signature does not verify. |
| `hash` | The file on disk does not match the signed hash. Reinstall it. |
| `revoked` | The list revoked this version. |
| `realm` | Wrong realm for this product, or native code that is not first-party. |
| `expired` | The curated list is too old. Start the launcher once to refresh it. |
| `quarantine` | This build crashed the process twice (section 7). |
| `other` | Bad `plugin.json`, a missing file, a refused list (the warning line says why), or a dev plugin without `-devsdk` (client, or native). |

- `plugin_list` reprints the report.
- `plugin_reload <id>` reloads a `-plugin_dev` plugin with `-moddev` or `-devsdk` (server console
  or the local client only). It runs the shutdown callback, drops the plugin's commands, ConVars,
  timers, HTTP, net and queued script calls, loads the new file and runs `on_level_init` when a
  level is active. Script natives of a VM already running cannot be added or removed safely: calls
  to a removed native return the default, and a changed native signature needs `moddev_reload`.
  A new file that fails to load is reported and left off.
- `[plugin:<id>]` lines are the plugin's own log.
- A plugin that is listed but disabled printed one warning saying why (budget, trap or init).
- With `-moddev`, script errors name the file and owning mod: `[MODDEV] compile error
  path=... line=... mod=...` and `[MODDEV] runtime error path=... line=... mod=...` on the
  dedicated server's VM, and `[MODDEV] script error path=... line=... mod=...` on the S30
  client. Without `enabled.json` no signed or community plugin loads; it is logged when `community.json` lists any.

---

## 11. Not in this API version

- Script callbacks are fire-and-forget and void only, and only names prefixed
  `PluginCallback_<id>_` can be called; they run outside the calling VM and at most 64
  are queued per plugin.
- No HUD or drawing calls.
- Damage, spawn and kill events are observe-only; a plugin cannot cancel or change them.
- `ent_set_health` is server-only; the client returns `CAFE_DENIED`.
- No arbitrary file, socket or process access: `files` only reaches the plugin's own
  data folder and `http` only reaches the declared `hosts` over HTTPS.
- A hosted dedicated server reads the curated list from `platform/plugins/curated.json`
  but does not fetch it itself yet; for now, use the operator lane on hosted servers.
