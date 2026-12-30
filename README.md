<p align="center">
  <img src="assets/logo-mark.png" width="160" alt="Orion logo">
</p>

<h1 align="center">Orion Module</h1>

<p align="center">
  Native Luau execution environment, scripting API, overlay UI and diagnostics server for the Orion executor.
</p>

<p align="center">
  <img alt="Windows" src="https://img.shields.io/badge/platform-Windows%20x64-0078D4">
  <img alt="C++" src="https://img.shields.io/badge/C%2B%2B-20-00599C">
  <img alt="Luau" src="https://img.shields.io/badge/runtime-Luau-1f6feb">
  <img alt="License" src="https://img.shields.io/badge/license-GPL--3.0-blue">
</p>

> **Module version:** `1.8.23`
> **Target client:** `0.751.0.7511608` (`version-dad5a61e875c45b3 supported`)
> **Repository:** [Orion-Executor/Module](https://github.com/Orion-Executor/Module)

---

## Related Repositories

| Repository | Role |
| --- | --- |
| [Orion-Executor/Module](https://github.com/Orion-Executor/Module) | This repository: the native `Module.dll` runtime, API, overlay and diagnostics. |
| [Orion-Executor/Emulator](https://github.com/Orion-Executor/Emulator) | The `RobloxPlayerBeta.dll` emulator: PE restore, client startup, stealth hooks and `Module.dll` loading. |

---

## Table of Contents

- [Related Repositories](#related-repositories)
- [Overview](#overview)
- [Feature Highlights](#feature-highlights)
- [Runtime Architecture](#runtime-architecture)
- [Lua API Surface](#lua-api-surface)
- [Internal UI and Tools](#internal-ui-and-tools)
- [MCP Server](#mcp-server)
- [Diagnostics, Logging and Health](#diagnostics-logging-and-health)
- [Configuration and Feature Gates](#configuration-and-feature-gates)
- [Communication Protocol](#communication-protocol)
- [Requirements](#requirements)
- [Build](#build)
- [Testing and QA](#testing-and-qa)
- [Release Pipeline](#release-pipeline)
- [Data Locations](#data-locations)
- [Repository Layout](#repository-layout)
- [Troubleshooting](#troubleshooting)
- [Security and Responsible Use](#security-and-responsible-use)
- [Special thanks](#special-thanks)
- [License](#license)

---

## Overview

**Orion Module** is the native `Module.dll` payload loaded into the Roblox Windows client by the Orion emulator. It hooks the client task scheduler and script VM, initializes a sandboxed executor environment, registers the Lua libraries, and runs scripts sent from the Orion desktop application.

The module is responsible for the full scripting runtime:

- Finding and hooking the Roblox `ScriptContext` / `WHSJ` VM and task scheduler.
- Installing a Luau environment with executor identity and capabilities.
- Registering the scripting libraries, reflection helpers, drawing APIs, UI bridge and compatibility APIs.
- Compiling and executing scripts with yielding support and telemetry.
- Providing an internal overlay UI, Explorer, Output, Editor, Properties and Instances tools.
- Exposing an optional local MCP server for AI tooling.
- Serving the desktop application over a token-authenticated loopback TCP bridge.
- Verifying build identity and release signatures.

The module is designed to be paired with the [Orion Emulator (`RobloxPlayerBeta.dll`)](https://github.com/Orion-Executor/Emulator) and the Orion desktop application. The source tree also includes `tools/` for deterministic smoke checks, script delivery, release signing and build identity generation.

---

## Feature Highlights

### Execution Runtime

- Hooks the Roblox script VM (`WHSJ` vtable) and task scheduler step callback.
- Handles client build validation before environment initialization.
- Applies the current Luau bytecode opcode remapping for the supported client build.
- Runs scripts with executor identity `8` and full thread/Proto capabilities.
- Supports yielding and resume-safe execution.
- Compiles scripts to Luau bytecode through the client-compatible compiler path.
- Provides `getperf()` / `getperf_history()` timing data, including compile time, bytecode size, execution time, yield count, memory usage and cache hits.
- Supports auto-execution scripts, teleport queues and script dispatch from the Orion app.
- Supports Actor VM execution through `run_on_actor`, `run_on_thread`, actor communication channels and `LuaStateProxy`.
- Includes `loadstring`, environment/proxy helpers, closure cloning, hooking and bytecode inspection.

### Scripting Libraries

The `src/client/env/libs/` tree contains the complete registered API surface:

| Area | Libraries |
| --- | --- |
| Core environment | `bit`, `cache`, `closures`, `debug`, `environment` helpers, `metatable`, `misc`, `reflection`, `script`, `signals` |
| Runtime bridge | `actor`, `lua_state_proxy`, `instances`, `input`, `console` |
| Compatibility | `oth`, `net` (opt-in), `raknet` (opt-in), `websocket` |
| Data and encoding | `crypt` (including SHA3 and BLAKE2B), `json`, `regex`, `filesystem`, `http`, `file_dialog` |
| Graphics | `drawing`, `drawingimmediate`, `DrawFont`, custom Font/Shader drawing objects, `luaui` |
| Diagnostics / app | `emu`, internal UI, MCP bridge, performance wrappers, embedded script bridge |

The current API is aligned with the common executor conventions used by **Volt**, **Potassium**, **Real** and **supQ**, including signal aliases, `LuaStateProxy`, `DrawingImmediate`, `json`, `imgui`, `Regex`, `disassemble`, custom fonts/shaders and optional `net` packet access.

### Compatibility Surface

Examples of supported compatibility behavior:

- `Signal = VoltSignal = PsmSignal = RealSignal` signal library with connections, `Once`, `Wait`, `Disconnect`, `DisconnectAll`.
- `LuaStateProxy` with stable state `Id`, `GetActors()`, `Execute(source, ...)` across VMs and shared `Event` broadcast.
- State/actor APIs: `getluastate`, `getgamestate`, `getactorstates`, `getactors`, `get_current_actor`, `run_on_actor`, `run_on_thread`, `get_comm_channel`, `create_comm_channel`.
- `Drawing` objects including `Line`, `Text`, `Circle`, `Square`/`Rectangle`, `Triangle`, `Quad`, `Image`, `Font` and `Shader`.
- `DrawingImmediate.GetPaint(zIndex)` with `Connect`, `Once`, `Disconnect` and per-frame drawing primitives.
- `json` with a null sentinel, decode key-order preservation, safe parsing, pretty/compact formatting, path lookup, cloning and array/object wrappers.
- `imgui` tracked windows with `REAL_IM_UI` default title, duplicate-title protection, chained builders and safe destroy behavior.
- `Regex` with `Match` positions/captures, `MatchMany`, `Replace`, `Escape`/`escape` and `Pattern`.
- `disassemble` returning formatted Luau bytecode listings with recursive/constant/line/string-preview options.

### Internal Overlay UI

The module includes an ImGui-based overlay rendered over the Roblox window:

- Main Orion panel with Editor, Output, Scripts, Settings and Instances tabs.
- Chunked Explorer refresh: scans in small time slices with a node cap, keeps the previous snapshot visible while rebuilding and refreshes automatically every 15 seconds.
- Properties view with reflection metadata and editable property controls.
- Output viewer with level/source filters, search, copy and `.log` export.
- Script editor tabs with persistent tab state.
- Built-in editor shortcuts (`Ctrl+A/C/V/X`, undo/redo) keep working while the panel holds the keyboard: ImGui modifiers are tracked from the window key messages instead of the hooked key-state exports.
- `getgc` / `filtergc` walk the GC page list directly (weak-key result table, GC paused only during the walk) and the executor environment exposes a full Luau `collectgarbage` (`collect`, `count`, `countb`, `step`, `isrunning`, `stop`, `restart`) in place of Roblox's count-only stub.
- Independent Lua-created `imgui` windows for scripts.
- Drawing and DrawingImmediate overlay rendered through the shared overlay draw list.
- FPS overlay (opt-in) and optional custom shader overlay pass.
- Internal UI gate can disable the panel and its hotkeys while leaving the game input untouched.
- `F9` is passed through to Roblox's own developer console.

### MCP Server

Optional local Model Context Protocol server for AI tooling:

- Off by default; enabled with `%APPDATA%\Orion\mcp.on` or the Settings UI.
- Streamable HTTP on `127.0.0.1:38210/mcp` through `38229/mcp`, loopback only.
- Bearer token authentication using `%LOCALAPPDATA%\Orion\mcp.token`.
- Token and instance metadata are written with current-user-only ACLs.
- Rate limited to 120 requests/second.
- 256-entry audit ring exposed through `get_mcp_audit`.
- Tools include:
  - `execute_luau`
  - `get_console`
  - `explorer_get_children`
  - `explorer_find`
  - `explorer_get_properties`
  - `decompile_script`
  - `get_game_info`
  - `get_api_manifest`
  - `set_property` (whitelist; `confirm=true` required for sensitive properties)
  - `set_attributes` (`confirm=true` required for replacement/reserved names)
  - `get_health`
  - `list_instances`
  - `get_dispatch_status`
  - `get_mcp_audit`
  - `execute_on_instances`

### SaveInstance and Decompilation

- `saveinstance` / `saveplace` with `.rbxl` and `.rbxmx` output formats.
- Root checkpoint resume support and checkpoint metadata.
- `decompile` integration through the embedded Tovek V3 static library (`third_party/tovek`, no helper executable).
- supQ-compatible `decompile(target, options?)` with `DecompilerOptions.new()` and `DecompilerFormatter.new()`.
  - Defaults: `SmartVariableRenamer`, `FunctionDeclarations`, `GuardClauses`, `ConstantFolding`, `ConditionalStructurer`, `TypeInference`, `RecoverInlinedCalls`, `Inliner`, `KnownConstants`, `StringInterpolation` = `true`; `DoBlockInsertionThreshold = 170`; `Formatter` is a `DecompilerFormatter`.
  - Forwarded to Tovek: `Flags` / `DecompileFlags` / `decompile_flags`, `DontReuseVar`, `RecoverInlinedCalls = false` (`no-deinline`), and `Formatter.{IndentWidth, ColumnLimit, ParenthesizeConditions, AppendSemicolons}`.
  - SaveInstance forwards the same option table through `SaveInstanceOptions.new().DecompilerOptions`.
  - Tovek-owned lifting passes and formatter metadata toggles exist on the option table for API compatibility; only the passes Tovek exposes as flags can be changed.
- `disassemble` with configurable output options.
- API manifest metadata for functions and library tables.

### Trust and Release Identity

- Build watermark generation at build time (`tools/gen_build_watermark.py`).
- `.orion` PE watermark section and build identity validation.
- Embedded Lua blobs encrypted with build-specific watermark key material.
- Release signature verification using ECDSA P-256 / SHA-256 and sidecar `.sig` files.
- Release tooling:
  - `tools/sign_release.py`
  - `tools/verify_release.py`
- Runtime APIs:
  - `identifyexecutor()`
  - `getexecutorname()`
  - `getexecutorversion()`
  - `getbuildinfo()`
  - `get_process_identifier()`

---

## Runtime Architecture

Orion Module is loaded as `Module.dll` next to the Roblox client binaries. The emulator loads the module after restoring the original client PE and starting the client process.

```text
Orion desktop app / script sender
        │
        │  TCP 127.0.0.1:6969 (token + framed script)
        ▼
Module.dll ─────────────────────────────────────────────┐
  ├─ Entry / attach bridge                             │
  ├─ Scheduler and VM hooks                            │
  ├─ Roblox offsets and version guard                  │
  ├─ Environment and Lua libraries                     │
  ├─ Execution pipeline + embedded Lua scripts         │
  ├─ Overlay renderer / internal UI                    │
  ├─ MCP server (optional)                             │
  ├─ Diagnostics, health and crash handler             │
  └─ Trust identity / signature verification           │
        ▲                                              │
        │  LoadLibrary + orion_emu_attach             │
        │                                              │
RobloxPlayerBeta.dll (Orion Emulator) ─────────────────┘
```

Key startup stages:

1. Client starts and loads `Module.dll` through the emulator.
2. `DllMain` stores the module handle and applies the Luau patch.
3. `orion_emu_attach` binds the emulator API and starts the module thread.
4. Logging, build identity, PE marker and health monitoring initialize.
5. Communication, instance control and optional MCP listeners start.
6. The task scheduler finds the `ScriptContext` / VM and installs hooks.
7. The environment is initialized and embedded bootstrap scripts are decrypted and executed.
8. Scripts are accepted from the Orion app or queued teleport/auto-exec sources.

---

## Lua API Surface

The complete registered surface is available at runtime through the API manifest (`get_api_manifest` in MCP) or by inspecting `src/client/env/libs/`. Major areas include:

### Environment and Execution

- `loadstring`, `runbytecode`, `getgenv`, `getrenv`, `gettenv`, `getsenv`, `getmenv`, `getreg`, `getregistry`
- `getgc`, `filtergc`, `collectgarbage`, `getfilter`, `getthreads`, `getallthreads`, `getloadedmodules`, `getmodules`
- `getinstances`, `getallinstances`, `getnilinstances`, `getinstancesbyclass`, `getinstancesbytag`, `get_instances_by_tag`, `getinstancecache`, `getservice`
- `getactors`, `get_current_actor`, `getcurrentactor`, `getactorthreads`, `getactorfromthread`, `getactorfromstate`, `get_actor_from_state`, `getdeletedactors`, `get_deleted_actors`
- `run_on_actor`, `runonactor`, `run_on_thread`, `runonthread`, `isparallel`, `checkparallel`, `create_comm_channel`, `createcommchannel`, `get_comm_channel`, `getcommchannel`
- `LuaStateProxy.new`, `getluastate`, `getgamestate`, `getactorstates`
- `identifyexecutor`, `getexecutorname`, `getexecutorversion`, `getbuildinfo`, `getfingerprint`, `get_process_identifier`
- `getperf`, `getperf_history`, `getfflag`, `setfflag`, `getfpscap`, `setfpscap`, `calltrace`, `calltracemark`
- `saveinstance`, `saveplace`, `decompile`, `disassemble`, `createmodule`, `create_toast`, `toast_notification`
- `queue_on_teleport`, `clear_teleport_queue`
- `getosinfo`, `getuptime`, `getmemoryusage`, `getscreenresolution`, `getmonotonictime`, `gettimezone`, `getcpucount`, `getmonitorcount`, `getprocessuptime`
- `formatbytes`, `formatduration`, `deepclone`, `deepfreeze`, `deepequal`, `tablekeys`, `tablevalues`, `tablecount`, `tablemerge`, `tableinvert`, `tableisarray`, `tablecontains`, `tablefind`, `tableflatten`, `tableunique`, `tablechunk`
- `strtrim`, `strsplit`, `strstartswith`, `strendswith`, `strreplace`, `getwindowtitle`, `setwindowtitle`, `setwindowicon`, `set_capture_excluded`, `is_capture_excluded`, `GetObjects`, `getobjects`, `getobjectreferences`, `getfunctionreferences`, `getcurrentline`, `getuserdatatag`, `getresumethread`

### Closures, Hooks, Debug and Metatables

- `hookfunction`, `hookfunc`, `replaceclosure`, `hookmetamethod`, `restoremetamethod`, `hookproto`, `restorefunction`, `restorefunc`, `restoreproto`, `isfunctionhooked`, `isprotohooked`
- `isfunctionprotected`, `is_function_protected`, `isprotectedfunction`, `newcclosure`, `newlclosure`, `wrapclosure`, `clonefunction`, `getfunctionhash`, `getfunctionbytecode`, `getclosureinfo`, `get_closure_info`
- `checkcaller`, `iscclosure`, `islclosure`, `isexecutorclosure`, `isourclosure`, `checkclosure`, `isexecutorfunction`, `isnewcclosure`, `isccustomcclosure`, `getwrappedoriginal`
- `compareclosures`, `comparefunctions`, `comparefunction`, `setstackhidden`, `sethiddenstack`, `set_stack_hidden`, `ishiddenstack`, `ishidden`, `isstackhidden`, `is_stack_hidden`, `setname`, `setfenv`
- `getnamecallmethod`, `setnamecallmethod`, `setreadonly`, `isreadonly`, `iswritable`, `iswriteable`, `getrawmetatable`, `setrawmetatable`, `makereadonly`, `makewriteable`, `makewritable`, `getmetafield`, `hasmetafield`, `hasmetatable`, `isprotected`, `is_protected`
- `getscriptbytecode`, `dumpstring`, `getscriptclosure`, `getscriptfunction`, `getscriptfromthread`, `getscriptfromfunction`, `get_script_from_function`, `getscripts`, `getrunningscripts`, `getcallingscript`, `getscripthash`, `iscorescript`
- `getscriptthread`, `getscriptglobals`, `isourthread`, `is_our_thread`, `isexecutorthread`
- `debug`: `isuntouched`, `setuntouched`, `isvalidlevel`, `validlevel`, `setstack`, `getstack`, `getconstant`, `setconstant`, `getconstants`, `getproto`, `getprotos`, `getupvalue`, `setupvalue`, `getupvalues`, `getinfo`, `setspoofsource`, `getspoofsource`

### Reflection and Instances

- `getproperties`, `get_properties`, `getcallbackvalue`, `get_callback_value`, `setcallbackvalue`, `set_callback_value`, `getcallbackmember`, `get_callback_member`, `setcallbackmember`, `set_callback_member`, `getcallbackthread`, `get_callback_thread`, `geteventmember`, `get_event_member`
- `gethiddenproperty`, `get_hidden_property`, `gethiddenprop`, `get_hidden_prop`, `gethiddenproperties`, `get_hidden_properties`, `sethiddenproperty`, `set_hidden_property`, `sethiddenprop`, `set_hidden_prop`
- `isscriptable`, `is_scriptable`, `setscriptable`, `set_scriptable`, `getpcd`, `getpcdprop`, `getbspval`, `getreferencedby`, `getreferences`, `getattributes`
- `getthreadidentity`, `setthreadidentity`
- `getsimulationradius`, `setsimulationradius`, `isnetworkowner`, `getspecialinfo`
- `cloneref`, `clonereference`, `compareinstances`, `gethui`
- `fireclickdetector`, `firetouchinterest`, `fireproximityprompt`, `setproximitypromptduration`, `getproximitypromptduration`
- `getcustomasset`, `writecustomasset`, `getrendersteppedlist`

### Signals

- `getconnections`, `getfriends`, `get_signal_cons`, `getconnection`, `firesignal`, `cfiresignal`, `c_fire_signal`, `defersignal`, `replicatesignal`
- `cansignalreplicate`, `getsignalarguments`, `getsignalargumentsinfo`, `getsignalwhitelist`
- `isluaconnection`, `is_lua_connection`, `isconnectionenabled`, `is_connection_enabled`, `setconnectionenabled`, `set_connection_enabled`, `getconnectionthread`, `get_connection_thread`, `getconnectionfunction`, `get_connection_function`, `iswaitingconnection`, `is_waiting_connection`, `isgamescriptconnection`, `is_game_script_connection`
- `hooksignal`, `issignalhooked`, `is_signal_hooked`, `restoresignal`

### Drawing, Input, Console and UI

- `Drawing.new` for `Line`, `Text`, `Circle`, `Square` / `Rectangle`, `Triangle`, `Quad`, `Image`, `Font`, `Shader`
- `createrenderobj`, `createrenderobject`, `isrenderobj`, `isrenderobject`, `is_render_obj`, `getrenderproperty`, `get_render_property`, `getrenderpropvalue`, `setrenderproperty`, `set_render_property`, `cleardrawcache`, `clear_draw_cache`
- `DrawingImmediate.GetPaint`, `Line`, `Circle`, `FilledCircle`, `Triangle`, `FilledTriangle`, `Rectangle`, `FilledRectangle`, `Quad`, `FilledQuad`, `Text`, `OutlinedText`
- `DrawFont.Register` with TTF/OTF data, optional glyph ranges and `GetTextBounds`
- `imgui.create`, `imgui.setvsync` and chained window controls (`Text`, `Button`, `Checkbox`, `SliderFloat`, `SliderInt`, `InputText`, `ColorPicker`, `CollapsingHeader`, `SameLine`, `Separator`, `destroy`)
- Input & Clipboard: `setclipboard`, `setrbxclipboard`, `getclipboard`, `toclipboard`, `messagebox`, `gethwid`, `isrbxactive`, `isgameactive`, `iswindowactive`, `keypress`, `keyclick`, `keytap`, `keyrelease`, `mouse1click`, `mouse1press`, `mouse1release`, `mouse2click`, `mouse2press`, `mouse2release`, `mousemoverel`, `mousemoveabs`, `mousescroll`, `getmousestate`, `setmousestate`, `iskeydown`, `iskeytoggled`
- Console: `rconsoleinfo`, `info`, `rconsolewarn`, `rconsoleerr`, `rconsoleerror`, `rconsoleshow`, `rconsolehide`, `rconsoletoggle`, `rconsoletop`, `rconsoleclose`, `rconsolehidden`

### Data, Filesystem and Network

- `crypt.hash`, `crypt.hmac`, `crypt.encrypt`, `crypt.decrypt`, `crypt.generatebytes`, `crypt.generatekey`, `crypt.random`, plus `crypt.vigenere`, `crypt.morse`, `crypt.railfence`, `crypt.binary`, `crypt.rle`, `crypt.hex`, `crypt.url`, `crypt.base64`, `crypt.base32`, `crypt.base85`
- `base64encode`, `base64decode`, `base64_encode`, `base64_decode`, `base32encode`, `base32decode`, `base85encode`, `base85decode`, `lz4compress`, `lz4decompress`, `zstdcompress`, `zstddecompress`
- `json.encode`, `json.decode`, `json.decodeSafe`, `json.validate`, `json.format`, `json.minify`, plus helpers and aliases
- `Regex.new`, `Regex.Escape` / `Regex.escape`, `Match`, `MatchMany`, `Replace`
- `writefile`, `readfile`, `appendfile`, `delfile`, `isfile`, `listfiles`, `makefolder`, `delfolder`, `isfolder`, `copyfile`, `movefile`, `renamefile`, `getfilesize`, `getfilemodified`, `ensurefolder`, `getfileextension`, `getfilename`, `getparentfolder`, `isfolderempty`, `truncatefile`, `getfilecount`, `getfiles`, `getfolders`, `readfilelines`, `writefilelines`, `readfilebytes`, `writefilebytes`, `findfiles`, `dofile`, `loadfile`, `runfile`, `runfileasync`, `writefileasync`, `readfileasync`, `appendfileasync`, `loadfileasync`
- File Dialogs: `openfiledialog`, `openfilesdialog`, `openfolderdialog`, `savefiledialog`
- `request`, `http_request`, `HttpPost`, `Cookie`, `Fingerprint`, `WebSocket.connect`
- `net` (opt-in): `net.is_available`, `net.on_send`, `net.on_receive`, `net.send`, `net.receive`, `Packet`, `ChannelId`
- `raknet`: `raknet.send`, `raknet.receive`, `raknet.add_send_hook`, `raknet.add_receive_hook`, `raknet.remove_send_hook`, `raknet.remove_receive_hook`, `raknet.removeallsendhooks`, `raknet.removeallreceivehooks`, `raknet.BitStream`, `raknet.getpacketlog`, `raknet.desync`, `raknet.desyncping`, `raknet.status`
- `oth.hook`, `oth.unhook`, `oth.get_original_thread`, `oth.get_root_callback`, `oth.is_hook_thread`, `checkcallstack`

> The runtime API is intentionally broad. `net` and `raknet` are disabled by default because packet-level hooks carry account risk.

---

## Internal UI and Tools

The internal UI is rendered inside the Roblox window by the module renderer.

### Main Panel

- **Editor**: tabbed Luau scripts with syntax highlighting, persistent tabs and execution controls.
- **Output**: captured console output with text search, level filter (`Debug+`, `Info+`, `Warn+`, `Error+`, `Fatal`), source filter, copy and timestamped `.log` export.
- **Scripts**: built-in and user script shortcuts.
- **Explorer**: chunked, resumable tree scanner with a 25,000-node safety cap, partial snapshots while scanning, and a 15-second automatic refresh interval. Manual refresh uses the same sliced scanner.
- **Instances**: target selection and script dispatch (`Execute All`, `Execute Selected`, `Execute Current`) through the multi-instance manager.
- **Settings**: feature gates, visual settings, MCP server controls, auto-exec and update-related settings.

### Overlay Rendering

- `Drawing` objects render in z-order through the overlay draw list.
- `DrawingImmediate` callbacks run on each rendered frame in ascending z-index order.
- Custom `Shader` drawing objects compile HLSL with `D3DCompile` and render through a dedicated D3D11 pass.
- Custom fonts are loaded into the shared ImGui atlas with bounded font/atlas memory limits.
- Internal UI visibility and input capture are controlled by the `internal-ui` feature gate.

---

## MCP Server

The MCP server is optional and off by default.

- Enable it from **Settings → General → MCP server** or create `%APPDATA%\Orion\mcp.on`.
- Listen address: `127.0.0.1:38210` through `127.0.0.1:38229` (next free port).
- Transport: Streamable HTTP (`/mcp`).
- Authentication: bearer token from `%LOCALAPPDATA%\Orion\mcp.token`.
- Token, information and instance registry files are written with current-user-only permissions.
- Requests are rate limited to 120/second.
- Recent requests are recorded in a 256-entry audit ring and mirrored to the Output log.

The settings card includes a **Copy command** action that creates a ready-to-use `claude mcp add --transport http ...` command.

---

## Diagnostics, Logging and Health

### Logging

- `Logs.log` and `Logs.prev.log` are written next to `Module.dll` when the `logs.on` marker is present.
- Release builds keep logging code compiled in, but gated at runtime by `FeatureGates::Logs()`.
- Structured lifecycle events are emitted as JSON lines prefixed with `[Event] `:
  - `Loaded`
  - `GameInit`
  - `Reset`
  - `MCP start`
  - `MCP stop`
  - `Update`
- Each event includes `ts_ms`, `pid`, `event` and `detail`.

### Health

- Component health checks cover communication, instances, scheduler, graphics, auto-exec and updater.
- Health state and recent reset reasons are exposed through MCP `get_health`.
- Scheduler resets are tracked by generation and reason.

### Crash Handling

Crash logs under `%LOCALAPPDATA%\Orion\Crashlogs` include:

- Orion module version and supported target client version.
- Active offset RVAs.
- Loaded module map.
- Registers and exception details.
- Module-symbolized stack information.

### Performance Diagnostics

- `getperf()` exposes compile and execution timing, bytes, yields, memory and cache status.
- `getperf_history()` exposes recent execution records.
- The Output tab includes exportable logs for troubleshooting.

---

## Configuration and Feature Gates

Marker files live in `%APPDATA%\Orion`. Library gates are read when an environment is created, so changing them takes effect on the next inject or teleport. Runtime gates poll their marker at most every 500 ms.

| Gate | Marker | Default | Effect |
| --- | --- | --- | --- |
| Logs | `logs.on` | off | Creates and appends `Logs.log` next to `Module.dll`. |
| Internal UI | `internal-ui.off` | on | Disables the main overlay panel and its hotkeys when present. |
| Auto-exec | `autoexec.off` | on | Disables the `autoexec` script watcher when present. |
| Auto-update | `auto-update.on` | off | Enables background update checks when present. |
| MCP server | `mcp.on` | off | Starts the local MCP HTTP server when present. |
| FPS overlay | `fps-overlay.on` | off | Shows the FPS overlay when present. |
| `oth` | `oth.off` | on | Disables `oth` hooks and `trampoline_call` when present. |
| `raknet` | `raknet.on` | off | Enables the legacy RakNet API and packet hooks when present. |
| `net` | `net.on` | off | Enables the Volt-style `net` API and packet hooks when present. |

`net` and `raknet` are deliberately off by default because packet inspection, modification and raw sends carry account risk. Enable only when required and understand the risk before rejoining the game.

---

## Communication Protocol

The Orion desktop application talks to the module through a loopback TCP server.

- Address: `127.0.0.1:6969`
- Token file: `%LOCALAPPDATA%\Orion\port.token`
- Token format: 32 ASCII hexadecimal bytes, regenerated on each injection.
- Frame format:

```text
connect 127.0.0.1:6969
send    32-byte ASCII hex token
send    uint32 big-endian script length
send    script bytes
close
```

- Maximum script payload: 8 MiB.
- Client socket timeout: 3 seconds.
- Maximum concurrent connections: 16.
- `SO_REUSEADDR` is intentionally not set, preventing another local process from taking the port.
- The module drops invalid tokens and zero-length frames without executing anything.
- `tools/send_script.py` implements the client side of the protocol.

---

## Requirements

- **OS:** Windows 10 / 11 (x64)
- **IDE / Build Tools:** Visual Studio 2022 or 2026 with the **Desktop development with C++** workload
- **Platform Toolset:** Default: `v143` (Visual Studio 2022, or Visual Studio 2026 with the `v143` toolset installed). Optional Visual Studio 2026 toolset: `v145` via `/p:PlatformToolset=v145`.
- **Windows SDK:** `10.0`
- **C++ Standard:** C++20 (`/std:c++20`)
- **Python:** Python 3.12 (smoke checks and release tooling)
- **Dependencies:** All third-party libraries are vendored under `third_party/` (`cpp-httplib`, `cpr`, `curl`, `imgui`, `ixwebsocket`, `luau`, `mbedtls`, `monaco`, `nlohmann`, `psa`, `tovek`, `webview2`, `zstd`). No separate `vcpkg` install is required.
- **Target client:** `0.751.0.7511608` (`version-dad5a61e875c45b3 supported`). Offsets must match the installed client version.

### Toolset Matrix

| Environment | Toolset | Notes |
| --- | --- | --- |
| Default (`Orion.vcxproj`) | `v143` | Visual Studio 2022 and Visual Studio 2026 Build Tools with `v143` installed; used by CI |
| Optional | `v145` | Visual Studio 2026 Build Tools; pass `/p:PlatformToolset=v145` |

---

## Build

### Visual Studio

1. Open `Orion.sln`.
2. Select configuration **Release** and platform **x64**.
3. Build the solution (`Ctrl+Shift+B`).

### MSBuild CLI

```powershell
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /m /v:minimal
```

Override the toolset or version when needed:

```powershell
# Visual Studio 2026 toolset
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /p:PlatformToolset=v145 /m /v:minimal

# Custom version (default comes from src/core/module_info.hpp)
msbuild Orion.sln /p:Configuration=Release /p:Platform=x64 /p:OrionVersion=1.6.9 /m /v:minimal
```

`ORION_VERSION` in `src/core/module_info.hpp` is the single source of truth for the module version. `Orion.vcxproj` and `.github/workflows/release.yml` read it from there.

### Build Outputs

- `build/bin/x64/Release/Module.dll`
- `build/bin/x64/Release/Tovek-LICENSE.txt`

The Luau decompiler (Tovek V3, MIT) is compiled as a Rust `staticlib`
(`third_party/tovek/tovek_ffi.lib`) and linked directly into `Module.dll`; there
is no `decompiler.exe` sidecar. A prebuilt library is checked in, and the source
is vendored under `third_party/tovek`. Rebuild it with the pinned nightly
toolchain when changing the wrapper:

```powershell
powershell -ExecutionPolicy Bypass -File tools\build_tovek.ps1
```

### Generated Files

The build regenerates two ignored headers:

- `src/core/build_watermark.generated.hpp`
- `src/core/embed/lua_blobs.generated.hpp`

They are generated by `tools/gen_build_watermark.py` and contain per-build watermark data and encrypted embedded Lua scripts. Do not commit or hand-edit them.

---

## Testing and QA

### Deterministic Smoke Checks

Run without Roblox or network access:

```powershell
python tools/ci_smoke.py
```

The deterministic suite validates:

- `ORION_VERSION`, supported client version and tag consistency with `offsets/client.hpp`.
- Toolset and README build documentation consistency.
- Every `src/**/*.cpp` file is registered in `Orion.vcxproj`.
- MCP tool schemas are valid JSON, uniquely named and include required tools.
- Crash handler version/offset/module diagnostics.
- Structured lifecycle events.
- Output log filters and `.log` export support.
- API manifest signatures and library metadata.
- Build watermark wiring across identity, signature, updater and execution.
- Embedded Lua script encryption and watermark validation.
- PE `.orion` section and release verifier checks.
- Release signature verification wiring.
- `saveinstance` format and checkpoint resume support.
- `getperf` cleanup behavior.
- Local smoke Lua suite coverage and absence of network calls.
- Script sender protocol roundtrip.

### Live Local Smoke Test

With an injected Orion client running:

```powershell
python tools/ci_smoke.py --live
```

Live mode sends `tests/local_smoke.lua` through the local `127.0.0.1:6969` listener, writes `orion_smoke_result.json` into the Orion workspace, and prints the JSON report.

### Additional Test Scripts

- `tests/local_smoke.lua` — deterministic smoke suite.
- `tests/sunc.lua` — sUNC-style API checks.
- `tests/debunc.lua` — debUNC regression checks.
- `tests/deploy_smoke.lua` — deployment smoke test.
- `tests/luarmor_compatibility_test.lua` — compatibility checks.
- `tests/send_flags.lua` — feature/flag checks.
- `tools/auto_sunc.py` / `tools/auto_debunc.py` — suite runners.
- `tools/send_script.py` — send a script to a running client.

For live client tests, run one Roblox client at a time and do not rebuild while a client is running. Release builds only write `Logs.log` while `%APPDATA%\Orion\logs.on` exists.

---

## Release Pipeline

The GitHub workflow `.github/workflows/release.yml` runs on pushes to `master`, tags matching `v*`, pull requests and manual dispatch.

- Runs `python tools/ci_smoke.py` before building.
- Builds `Module.dll` in `Release|x64` with MSBuild.
- Signs release artifacts when version changes or when manually dispatched/tagged.
- Produces a signed `.sig` sidecar and SHA-256 checksum asset.
- Creates GitHub attestation/provenance data.
- Publishes a release when `src/core/module_info.hpp` changes, a version tag is pushed, or the workflow is manually dispatched.
- `.github/workflows/format.yml` runs `clang-format` checks.

Version bumps are intentionally explicit: update `ORION_VERSION` in `src/core/module_info.hpp` as part of the change.

---

## Data Locations

| Path | Purpose |
| --- | --- |
| `%APPDATA%\Orion\` | Feature gate markers (`logs.on`, `mcp.on`, `net.on`, `raknet.on`, `internal-ui.off`, `autoexec.off`, `fps-overlay.on`, `auto-update.on`). |
| `%LOCALAPPDATA%\Orion\port.token` | Per-injection communication token for TCP `6969`. |
| `%LOCALAPPDATA%\Orion\mcp.token` | MCP bearer token while MCP is running. |
| `%LOCALAPPDATA%\Orion\Crashlogs\` | Crash reports with version, offsets, registers and stack data. |
| `Orion/workspace/` | Script workspace directory (`readfile`, `writefile`, `getcustomasset`, smoke results). Located beside the client version folders (for ExploitStrap: `%LOCALAPPDATA%\ExploitStrap\Versions\Orion\Workspace`; fallback: `%LOCALAPPDATA%\Roblox\Versions\Orion\Workspace`). |
| `Orion/autoexec/` | Auto-executed `.txt` / `.lua` / `.luau` scripts watched by the module. |
| `Orion/Scripts/` | Script directory created alongside the workspace. |
| `Logs.log` / `Logs.prev.log` | Diagnostic log next to `Module.dll` when `logs.on` is present. |

---

## Repository Layout

```text
module/
├─ src/
│  ├─ entry.cpp                  Module entry point, DLL attach and main thread
│  ├─ client/
│  │  ├─ env/                    Environment bootstrap and library registration
│  │  │  ├─ env.cpp
│  │  │  ├─ hooks/               VM, task scheduler and client hooks
│  │  │  ├─ yielding/            Yield/resume handling
│  │  │  └─ libs/                Registered scripting libraries
│  │  └─ ...
│  ├─ core/
│  │  ├─ autoexec/               Auto-exec watcher
│  │  ├─ bridge/                 Explorer / property bridge
│  │  ├─ communication/          TCP port 6969 script transport
│  │  ├─ diagnostics/            Logging, health, crash handler
│  │  ├─ embed/                  Embedded Lua scripts and blob decoding
│  │  ├─ emulator/               Emulator API bridge
│  │  ├─ execution/              Compiler, execution pipeline, perf telemetry
│  │  ├─ features/               Feature gate polling
│  │  ├─ instances/              Multi-instance dispatch manager
│  │  ├─ mcp/                    MCP HTTP server and tools
│  │  ├─ roblox/                 Offsets, version guard, security helpers
│  │  ├─ saveinstance_config.hpp SaveInstance configuration and formatting
│  │  ├─ scheduler/              VM/scheduler step hook and reset handling
│  │  ├─ trust/                  Build identity, PE marker, release signatures
│  │  └─ updater/                Optional update checker
│  ├─ handler/                   Teleport handler
│  ├─ renderer/                  ImGui renderer, internal UI and overlay
│  └─ utils/                     Shared utilities
├─ tools/                        Smoke checks, script sender, watermark/sign/verify tools
├─ tests/                        Lua smoke and compatibility suites
├─ third_party/                  Vendored native dependencies
├─ assets/                       README logo and documentation assets
├─ .github/workflows/            CI, clang-format and release workflows
├─ Orion.vcxproj / Orion.sln     Visual Studio project
├─ README.md
└─ LICENSE
```

---

## Troubleshooting

| Symptom | Check |
| --- | --- |
| Module does not attach | Confirm the client version matches `ModuleInfo::SupportedClientVersion` and offsets in `src/core/roblox/offsets/client.hpp` match the installed client. Check emulator `emu.ini` / `emu_status.txt` and `boot.log`. |
| `VersionGuard` failure | Update offsets for the current Roblox build and keep `SupportedClientVersion` / `SupportedClientTag` in sync with `module_info.hpp`. |
| No `Logs.log` | Create `%APPDATA%\Orion\logs.on` before launching; logging is off by default. |
| Script sender rejects payload | Re-read `%LOCALAPPDATA%\Orion\port.token`; stale tokens are rejected. Ensure the script is under the 8 MiB limit. |
| `net` or `raknet` is nil | Both libraries are disabled by default. Create `%APPDATA%\Orion\net.on` or `raknet.on` and reinject/rejoin. |
| MCP tools unavailable | Enable `mcp.on` (or Settings → General), confirm the loopback port range `38210-38229`, and use the current token from `%LOCALAPPDATA%\Orion\mcp.token`. |
| Internal UI hotkeys do nothing | Check `%APPDATA%\Orion\internal-ui.off`; removing it restores the panel and its hotkeys on the next poll/inject. |
| Auto-exec scripts do not run | Check `%APPDATA%\Orion\autoexec.off` and place scripts in the `Orion/autoexec` directory. |
| Explorer refresh appears frozen | Explorer scans are sliced and capped; a large place can temporarily show the previous snapshot while the new tree builds. Check `Logs.log` and crash dump count before treating it as a hang. |
| Client crash | Inspect `%LOCALAPPDATA%\Orion\Crashlogs` and preserve the matching `Module.pdb` for symbolization. Do not reuse a PDB from another build. |

---

## Security and Responsible Use

- The communication listener binds only to `127.0.0.1` and requires the per-process token from `%LOCALAPPDATA%\Orion\port.token`.
- The MCP listener binds only to loopback and uses bearer-token authentication.
- `SO_REUSEADDR` is intentionally omitted from the script port.
- Script payload size, connection count, file path boundaries, feature gates and reflection property writes have explicit limits/guards.
- `net` and `raknet` are disabled by default because packet hooks and raw sends can violate game/account rules.
- This project is not affiliated with Roblox Corporation. Use it only in environments you own or are authorized to test.

---

## Special thanks

- **Kiet1308** and Tovek contributors for the embedded Luau decompiler (MIT)
- **27km** for latestv12
- **rqxcq** for latestv9

---

## License

Orion Module is distributed under the **GNU General Public License v3.0**. See [`LICENSE`](LICENSE) for the full text. 
