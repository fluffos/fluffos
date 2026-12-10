---
title: LPC Debugger
---
# LPC Debugger

FluffOS can expose a source-level LPC debugger over a dedicated TCP port,
speaking the [Debug Adapter Protocol](https://microsoft.github.io/debug-adapter-protocol/)
(DAP) with standard `Content-Length` framing — the same protocol VS Code,
`nvim-dap`, and many other editors use natively. When enabled, a debugger
client can attach to a running driver, set breakpoints in mudlib source
files, single-step LPC execution, evaluate side-effect-free LPC expressions (watch, REPL, hover, conditions, logpoints), inspect disassembly,
and inspect (and edit) the call stack, local variables, and any loaded
object.

See `src/debugger/DESIGN.md` in the repository for the full architecture and
design rationale.

## Enabling the debugger

The debugger is disabled unless `debugger port` is set in your config file.
Disabled, it costs nothing: no listener, no session, no local-name tables,
and the interpreter runs the unmodified instruction loop (it switches to a
debugger-aware instantiation only while a client is attached).

Two things turn it on: the port, and your master object agreeing to it.

```
debugger port : 4711
```

```c
// in your master object
int valid_debugger(string remote_ip) { return 1; }
```

The master must define [valid_debugger](/apply/master/valid_debugger): without
it every attach is refused, and the driver's log says so. Use it to restrict
who may attach (see [Security](#security)).

By default the listener binds to `127.0.0.1` only. To accept connections
from another host, set `debugger password` (required for any non-loopback
`debugger address`) so an attaching client must present a shared secret:

```
debugger port : 4711
debugger address : 0.0.0.0
debugger password : change-me
```

The plain-TCP DAP transport is never encrypted: keep it on `127.0.0.1` and
use an SSH tunnel (`ssh -L 4711:127.0.0.1:4711 mudhost`) for remote
debugging.

See [Configuration](/driver/config) for the full option reference
(category "Debugger").

## How it works

- The debugger listens on a plain TCP socket using a private `libevent`
  event loop, independent from the player-facing telnet/websocket ports,
  speaking standard DAP `Content-Length` framing.
- While the VM is paused at a breakpoint, the entire driver is paused with
  it (no `heart_beat`, `call_out`, or player command is processed) — this is
  a stop-the-world debugger, intended for development servers. If the
  debugger client disconnects while the VM is stopped, the driver
  automatically resumes so a dropped connection can never freeze the mud.
- Breakpoints are resolved against the compiler's per-program line tables;
  a breakpoint on a line with no code snaps to the next line that has one.
  Breakpoints on a file that isn't loaded yet stay pending and bind
  automatically once a matching program is compiled. A breakpoint can also
  carry a hit count condition (VS Code's "Edit Breakpoint" → "Hit Count"):
  an optional comparator (`> >= < <= == !=` or `%`) followed by a number,
  e.g. `>= 3` or `% 2`; a bare number means `>= N`. Breakpoints work inside
  `#include`d header files too, not just the top-level source file, and
  follow their code when a file is hot-reloaded with `recompile_object()`.
  A breakpoint can also carry an LPC **condition** (`condition`, parsed at
  `setBreakpoints` time and evaluated with no side effects on each hit;
  runtime errors emit up to 5 `output` diagnostics per breakpoint and pause so
  the failure is visible) or a **logpoint** (`logMessage`, interpolating
  `{expr}` chunks with `{{`/`}}` escapes and emitting a DAP `output` event
  without stopping).
- **Function breakpoints** stop at the first line of a named function:
  `create` (every program that defines it) or `/std/room::create` (that
  program only), and also support `hitCondition`, `condition`, and
  `logMessage`. They bind to files loaded later, too.
- **Expression evaluation (`evaluate` / `fluffos/eval`)**: a built-in pure C++
  side-effect-free LPC expression evaluator evaluates DAP `evaluate` across
  `hover`, `watch`, `repl`, or omitted contexts while stopped, plus global
  expressions while running (all non-`hover` contexts and `fluffos/eval`). It
  supports literals, LPC operators with driver precedence and short-circuiting
  (`&&`, `||`, `??`, `?:`), indexing/slicing (`[i]`, `[<i]`, `[a..b]`), `.key`,
  `ob->var`, and read-only inspection builtins (`typeof`, `sizeof`, `keys`,
  `values`, `member_array`, `find_object`, `all_inventory`, etc.) without
  mutating VM state or calling into LPC.
- **Disassembly**: stack frames carry `instructionPointerReference`; DAP
  `disassemble` renders bytecode windows around an address, and `next` /
  `stepIn` with `granularity: "instruction"` step one opcode at a time.
- **Async functions** appear as extra threads while they are parked on an
  `await`, with their stack and variables. Stepping over an `await` stops
  where that function resumes, not in whatever ran in the meantime.
- Object and file browsing (`fluffos/objects` / `fluffos_objects`,
  `fluffos/object` / `fluffos_object`, `fluffos/files` / `fluffos_files`)
  work while the VM is **running** — you don't need to pause the mud to
  inspect what's loaded.
- Function arguments and locals show their real source names, not `arg0`/
  `local0` placeholders — the compiler captures them automatically whenever
  `debugger port` is set. (A local declared inside a `for`/`switch` block
  that has already exited by the time its function finishes compiling can't
  be recovered this way and falls back to an index name; everything else —
  including object variables — always shows real names.)
- Values can be edited while stopped (DAP `setVariable`): frame arguments
  and locals, object variables, array elements, and mapping values accept a
  new integer, float, or double-quoted string literal.

## Connecting from an editor

Any editor that speaks plain-TCP DAP can connect directly with no extension
or wrapper script. In VS Code, add a `launch.json` configuration with
`debugServer` (or configure your DAP client to connect to host/port `4711`):

```json
{
  "type": "node",
  "request": "attach",
  "name": "Attach to FluffOS",
  "debugServer": 4711,
  "token": "change-me",
  "localRoot": "${workspaceFolder}"
}
```

Set `localRoot` (or `mudlibRoot`) when your editor holds a local checkout of
the mudlib so stack traces and `setBreakpoints` map directly to your local files.
When `localRoot` is omitted, the driver emits mudlib-absolute paths (such as
`/single/master.lpc`) along with positive `sourceReference` ids so remote DAP
clients can fetch source content over DAP `source` without a local copy.

## Using `lpcdbg` (built-in terminal debugger)

FluffOS also ships [`lpcdbg`](/cli/lpcdbg), a standalone `gdb -tui`-style
terminal client speaking plain-TCP DAP with no extra runtime dependencies:

```bash
LPCDBG_TOKEN=change-me ./lpcdbg 127.0.0.1:4711
```

Inside `lpcdbg`, you can set line/function breakpoints (`b`), step (`n`, `s`,
`si`, `ni`, `fin`), inspect and mutate variables (`info locals`, `p`, `set`), switch
to parked `async` coroutine threads (`info threads`, `thread <id>`), view
bytecode disassembly (`layout split`), and query live objects/files even while
the mud is running. See [`cli / lpcdbg`](/cli/lpcdbg) for the full command and
CLI reference.

## LPC-facing efuns

- `int debugger_attached()` — returns 1 while a debugger client is attached,
  0 otherwise. Cheap to call from hot paths to guard expensive diagnostics.
- `void debug_break()` — a programmatic breakpoint, similar to JavaScript's
  `debugger;` statement. Pauses the VM at the next instruction when a
  debugger is attached; an exact no-op (safe to leave in shipped code)
  when no debugger is attached.

```c
void process_order(mapping order) {
    if (debugger_attached() && order["total"] < 0) {
        debug_break();  // inspect `order` interactively
    }
    // ...
}
```

## Security

The debugger operates at driver level: it can read and write any object's
variables regardless of mudlib `valid_read`/`valid_write` policy (see
`setVariable` above), and read mudlib source files directly. Treat `debugger port` like a root shell
on the mudlib:

- Leave it disabled (the default) on production/shared servers.
- Prefer loopback-only binding plus an SSH tunnel over exposing it
  directly, even with a password set.
- Rotate `debugger password` like any other credential (and do not include
  `#` in it, as `#` starts a config comment).
- Your master object decides who may attach:
  [valid_debugger](/apply/master/valid_debugger) is required, and is the
  place for an IP allowlist, logging or rate-limiting on top of the password
  check. Without it, nobody can attach.
- Browsers cannot talk to the debugger port: the transport enforces strict
  DAP `Content-Length` headers and immediately closes any connection that
  begins with an HTTP request line (such as a cross-origin `fetch()`).

## See Also

- [Configuration](/driver/config) — the `debugger port` /
  `debugger address` / `debugger password` options
- [valid_debugger](/apply/master/valid_debugger) — the master's say over who
  may attach
- [Tracing and Performance Profiling](/concepts/general/tracing) — a
  complementary, non-interactive profiling tool
- [dump_trace](/efun/internals/dump_trace) — one-shot LPC call stack
  dump, usable without a debugger attached
