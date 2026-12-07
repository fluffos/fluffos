---
title: WebSocket LPC Debugger
---
# WebSocket LPC Debugger

FluffOS can expose a source-level LPC debugger over a dedicated WebSocket
port, speaking the [Debug Adapter Protocol](https://microsoft.github.io/debug-adapter-protocol/)
(DAP) — the same protocol VS Code, and many other editors, use for native
language debuggers. When enabled, a debugger client can attach to a running
driver, set breakpoints in mudlib source files, single-step LPC execution,
and inspect (and edit) the call stack, local variables, and any loaded
object.

See `src/debugger/DESIGN.md` in the repository for the full architecture and
design rationale.

## Enabling the debugger

The debugger is disabled unless `debugger port` (websocket) or
`debugger tcp port` (plain TCP) is set in your config file.
Disabled, it costs nothing: no listener, no session, and the interpreter runs
exactly the same loop and data structures as a driver without it (it switches
to a debugger-aware copy of the loop only while a client is attached).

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

To serve the websocket port as `wss://` instead, add `debugger tls` with the
same syntax as `external_port_N_tls` (paths relative to the mudlib):

```
debugger tls : cert=etc/cert.pem key=etc/key.pem
```

Editors that speak DAP natively (VS Code's `debugServer`, nvim-dap, ...)
can skip the websocket and connect to `debugger tcp port`, which uses the
standard `Content-Length` framing. It shares `debugger address`,
`debugger password` and the one-client-at-a-time rule with the websocket
port, and is never encrypted: keep it on loopback or behind an SSH tunnel.

```
debugger tcp port : 4712
```

See [Configuration](/driver/config) for the full option reference
(category "Debugger").

## How it works

- The debugger listens on its own `libwebsockets` context, independent from
  the player-facing telnet/websocket ports, using the `dap` subprotocol.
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
- A breakpoint can carry an LPC **condition** (stop only when it is true)
  or be a **logpoint** (`sum is {a + b}` prints to the debug console without
  stopping). Both are evaluated in the hitting frame; a condition that does
  not compile or errors stops with reason "exception" and says why.
- **Function breakpoints** stop at the first line of a named function:
  `create` (every program that defines it) or `/std/room::create` (that
  program only). They bind to files loaded later, too.
- **Evaluate** (watch expressions, the debug console, hover) runs an LPC
  expression in the stopped frame: the object's globals (private ones
  included), its functions, efuns and simul_efuns, and the frame's arguments
  and locals, which an assignment writes back (`i = 5`). Hover only reads
  plain variables. Errors come back as the result's message; the stop is
  not disturbed.
- **Async functions** appear as extra threads while they are parked on an
  `await`, with their stack and variables. Stepping over an `await` stops
  where that function resumes, not in whatever ran in the meantime.
- Object and file browsing (`fluffos/objects`, `fluffos/object`,
  `fluffos/files` custom DAP requests) work while the VM is **running** —
  you don't need to pause the mud to inspect what's loaded.
- Function arguments and locals show their real source names, not `arg0`/
  `local0` placeholders — the compiler captures them automatically whenever
  `debugger port` is set. (A local declared inside a `for`/`switch` block
  that has already exited by the time its function finishes compiling can't
  be recovered this way and falls back to an index name; everything else —
  including object variables — always shows real names.)
- Values can be edited while stopped (DAP `setVariable`): frame arguments
  and locals, object variables, array elements, and mapping values accept a
  new integer, float, or double-quoted string literal. For anything else,
  assign through evaluate (`m["key"] = ({ 1, 2 })`).

## Connecting from VS Code

See `tools/vscode-lpc-debug/` in the repository for the companion extension.
A minimal `launch.json` attach configuration looks like:

```json
{
  "type": "fluffos",
  "request": "attach",
  "name": "Attach to FluffOS",
  "host": "127.0.0.1",
  "port": 4711,
  "token": "change-me"
}
```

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
`setVariable` above), and evaluate, conditions and logpoints execute
arbitrary LPC as the stopped object. Treat `debugger port` like a root shell
on the mudlib:

- Leave it disabled (the default) on production/shared servers.
- Prefer loopback-only binding plus an SSH tunnel over exposing it
  directly, even with a password set.
- Rotate `debugger password` like any other credential.
- `debugger eval : 0` turns off evaluate, conditions and logpoints, for
  inspection without code execution.
- Your master object decides who may attach:
  [valid_debugger](/apply/master/valid_debugger) is required, and is the
  place for an IP allowlist, logging or rate-limiting on top of the password
  check. Without it, nobody can attach.
- Web pages cannot attach: the debugger refuses any websocket handshake that
  carries an `Origin` header, which browsers always send and DAP clients never
  do. Without this, any page open in your browser could reach a loopback
  debugger port. The TCP port refuses anything that does not start with a
  DAP `Content-Length` header, so a page's cross-origin HTTP request is
  closed unread.

## See Also

- [Configuration](/driver/config) — the `debugger port` /
  `debugger address` / `debugger password` options
- [valid_debugger](/apply/master/valid_debugger) — the master's say over who
  may attach
- [Tracing and Performance Profiling](/concepts/general/tracing) — a
  complementary, non-interactive profiling tool
- [dump_trace](/efun/internals/dump_trace) — one-shot LPC call stack
  dump, usable without a debugger attached
