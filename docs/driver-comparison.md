---
title: FluffOS vs MudOS, LDMud, and DGD — Choosing & Migrating an LPMUD Driver
sidebar_label: Driver comparison & MudOS migration
slug: /mudos-migration
description: Compare FluffOS with MudOS, LDMud, and DGD, and follow a practical checklist to migrate a MudOS or older FluffOS mudlib to modern FluffOS master.
keywords:
  - FluffOS vs MudOS
  - MudOS migration
  - upgrade MudOS to FluffOS
  - LPMUD driver comparison
  - FluffOS vs LDMud
  - FluffOS vs DGD
  - LPC driver
  - FluffOS WebAssembly
---

# FluffOS vs MudOS, LDMud, and DGD

If you are building a new game or rescuing a legacy **MudOS** codebase, **FluffOS (`master`)** is the actively maintained LPMUD driver to target. It keeps source compatibility with MudOS mudlibs while adding UTF-8, native WebSocket/TLS, coroutine `async`/`await`, live object hot-reloading, built-in DAP debugger support (`lpcdbg` / IDE clients), and WebAssembly browser compilation.

This guide (alongside the short glossary in [MudOS, LPMUD, and LPC](/lpmud)) compares the four main LPMUD driver families and gives a concrete migration checklist from MudOS or older FluffOS (`v2017`–`v2019`) to current FluffOS `master`.

## LPMUD driver comparison

| Dimension | **FluffOS (`master`)** | **MudOS (historical)** | **LDMud** | **DGD (Dworkin's Generic Driver)** |
|---|---|---|---|---|
| **Maintenance status** | Active (`v2025.*` / `v2026.*`, `master`) | Unmaintained since 1990s/early 2000s | Active (separate Amylaar lineage) | Active (minimalist / persistence-first) |
| **LPC lineage & lib fit** | Direct **MudOS** successor: runs Dead Souls, Lima, Nightmare, Discworld, and ES2/XKX/NT/FY Chinese libs | Original 1990s MudOS codebase; requires ancient compiler workarounds | Amylaar/3.2 lineage (`driver_hook`, different sefun/efun conventions) | Minimalist dialect, explicit persistence (`dump_state`), not MudOS-drop-in |
| **Text & CJK support** | Native **UTF-8**, `widecharwidth`, built-in ICU transcoding (`string_encode`/`buffer_transcode`) + `gbk2utf8` | 8-bit/GBK hacks only; breaks modern terminals | UTF-8 supported (different string/charset model) | Byte/minimalist core; mudlib must build higher-level text layers |
| **Modern networking** | Built-in **Telnet**, **WebSocket**, **TLS/SSL**, GMCP, MXP | Plain Telnet only | Telnet, TLS, external/mudlib hooks | Minimal binary/telnet port model |
| **Async & DB I/O** | Native **`async`/`await`**, first-class promises, async SQL/external commands | Synchronous blocking or ad-hoc callbacks | Callouts / ERQ external daemon | Single-threaded atomic execution commits |
| **Live hot reload** | Compile-time dependency hooks (`inherit_program`/`include_file`) + in-place `recompile_object()` across clones (keeps state) | Manual `update` leaves stale inherits unless handled in-lib | Requires in-lib recompile tooling | First-class state dump + upgrade model |
| **WebAssembly / Browser** | Official **Emscripten WebAssembly** target + `jsbridge` | Not supported | Not standard | Not standard |
| **Editor & tooling** | `fluffos-vscode` (syntax, formatter, LSP), built-in DAP debugger + `lpcdbg`, `lpcshell`, clang-style diagnostics | None | Community editors | Custom tooling |

## When to choose FluffOS

Choose **FluffOS** when you want any of the following:

1. **You are rescuing or extending a MudOS mudlib.** English codebases such as Dead Souls, Lima, Discworld, TMI-2, and Nightmare — and Chinese wuxia lineages such as Eastern Story II (ES2), 侠客行 (XKX), 泥潭 (NT), 风云 (FY), and 书剑 — belong directly to the MudOS/FluffOS API family.
2. **You want modern protocols out of the box.** Native [WebSocket support](/concepts/general/websocket) and [TLS/SSL](/concepts/general/tls) let browser clients and encrypted MUD clients connect directly without fragile stunnel/wsproxy shims.
3. **You want modern LPC ergonomics.** Current `master` gives you clang-style [compiler diagnostics](/lpc/diagnostics), native [`async`/`await`](/concepts/general/async), live [hot reload](/concepts/general/hot_reload), an interactive [DAP debugger](/concepts/general/debugger), and optional [WebAssembly builds](/build-wasm) (as demonstrated across 285+ playable archives on [mudlibs.fluffos.info](https://mudlibs.fluffos.info/)).

Choose **LDMud** only if your codebase was originally written for Amylaar/LDMud hooks, and choose **DGD** only if you specifically want DGD's minimal kernel-lib / persistent snapshot architecture rather than MudOS compatibility.

## Migrating a MudOS or v2017–v2019 mudlib to FluffOS `master`

Follow this sequence to bring an older MudOS, FluffOS `v2017`, or `v2019` tree onto current FluffOS:

### 1. Start from `master` (not `v2017`)

Build from `master` (or a current release / container `ghcr.io/fluffos/fluffos:master`) using [Build from Source](/build). Legacy `v2017` is unmaintained and lacks modern compiler diagnostics, UTF-8 handling, and WebSocket fixes.

### 2. Generate a clean runtime config

Do not hand-copy legacy `MudOS` configs or `testsuite/etc/config.test`. Generate a fresh config with the driver binary and inspect every key against [Runtime Configuration](/driver/config):

```bash
./driver --generate-config > config.ini
```

Set `mudlib directory`, `master file`, `include directories`, and your Telnet/WebSocket ports cleanly, then launch the driver with your mudlib root path configured.

### 3. Normalize source encoding to UTF-8

Most legacy Chinese MudOS mudlibs (`GBK` / `GB2312` / `BIG5`) fail or scramble multibyte characters unless converted to UTF-8. Convert the tree once (with [fluffos/gbk2utf8](https://github.com/fluffos/gbk2utf8) listed in the [ecosystem guide](/ecosystem)), strip stray CR/EOF bytes, and set your terminal/encoding options for UTF-8.

### 4. Resolve strict LPC & diagnostic warnings

Modern FluffOS reports exact `file:line:column` errors and stricter semantic checks. Run your boot/load scripts and consult [Compiler Diagnostics](/lpc/diagnostics) and the [LPC language reference](/lpc/) for common legacy patterns:

- **Function prototypes & return types:** ensure returned expressions match the declared return type (`void` functions cannot return values, non-void functions warn on bare `return;`).
- **Pre-defined / strict types & efuns:** verify legacy efun names and argument counts against [Efuns](/efun/) and [Applies](/apply/) (or wrap missing legacy names in your `simul_efun` object).
- **Extension resolution:** FluffOS resolves both `.lpc` and `.c` source files cleanly (preferring `.lpc` when extensionless); see [Source Files & Object Names](/lpc/source-files).

### 5. Adopt modern features incrementally

Once your mudlib boots cleanly and passes login/combat smoke checks:

- Add encrypted/browser entry points via [WebSocket](/concepts/general/websocket) and [TLS](/concepts/general/tls)
- Replace blocking database/external calls with [`async`/`await`](/concepts/general/async)
- Wire [Hot reload](/concepts/general/hot_reload) into wizard build workflows and attach debugging via [DAP debugger](/concepts/general/debugger) or [IDE tooling](/lpc/dev-environment)
- Package a static browser edition using the [WASM driver cookbook](/driver/wasm) and [Build for WebAssembly](/build-wasm)

If you use Claude Code, Gemini CLI, or Codex while migrating, point your coding assistant at [`/llm`](/llm) and drop [`/mudlib-agents`](/mudlib-agents) into your mudlib repository root.

## Developer FAQ

**Is FluffOS backward-compatible with MudOS mudlibs?**
Usually yes, with minimal config and LPC cleanup. Nearly all MudOS efun and apply conventions remain intact, while unsupported 1990s K&R / ambiguous-type quirks now surface as clear diagnostics at compile time.

**Should a legacy MudOS v22.2 or FluffOS v2017/v2019 lib jump straight to `master`?**
Yes. Upgrading directly to `master` (rather than stopping at `v2017`) saves double migration work and gives you accurate compiler error messages, UTF-8 stability, and security fixes.

**Can an LDMud mudlib run on FluffOS without changes?**
Only if it does not depend on LDMud-specific `driver_hook` semantics and Amylaar-only efuns (for instance, `ldmuddev/lp245` uses `set_driver_hook`, whereas pre-fork `LPmud 2.4.5` boots directly on FluffOS with a tiny `master`/`simul_efun` shim).

**Can players test my migrated mudlib right in the browser?**
Yes. Compile with the Emscripten target ([Build for WebAssembly](/build-wasm)) or follow the [WASM driver cookbook](/driver/wasm) to bundle your mudlib directory (`pack-mudlib.sh` → `mudlib.data` + `mudlib.js`) with `fluffos.js` / `fluffos.wasm`.
