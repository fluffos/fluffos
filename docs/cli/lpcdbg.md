---
title: cli / lpcdbg
---

# cli / lpcdbg

`lpcdbg` is a standalone interactive terminal and `gdb -tui`-style debugger for
running FluffOS drivers. It connects directly to the driver's plain-TCP
[Debug Adapter Protocol (DAP)](/concepts/general/debugger) listener (`Content-Length`
framing) with no extra runtime dependencies (links vendored libevent), letting you
set breakpoints, single-step source or bytecode, evaluate expressions, inspect and edit live variables,
inspect parked `async` coroutines, and browse loaded mudlib objects right from an
SSH terminal. All source files are fetched directly from the running driver over
the DAP `source` request rather than read from local disk.

## Usage

```bash
./lpcdbg [options] [[host:]port]
```

| Option | Default | Description |
|---|---|---|
| `[host:]port` / `port` | `127.0.0.1:4711` | Optional target endpoint (`[ipv6]:port`, `host:port`, or bare `port`). |
| `-H`, `--host <host>` | `127.0.0.1` | Debugger host to connect to. |
| `-p`, `--port <port>` | `4711` | Debugger TCP port. |
| `-t`, `--token <secret>` | `$LPCDBG_TOKEN` | Shared `debugger password` from the driver config. Prefer `LPCDBG_TOKEN` on shared hosts so secrets stay out of process listings. |
| `--local-root <dir>` | *(empty)* | Optional local mudlib path passed as DAP `localRoot` for path display/mapping (source files are still read from the driver over the DAP session). |
| `--tui` | auto on POSIX TTY | Start in the full-screen `gdb -tui` split interface on POSIX terminals (Windows runs in streaming CLI mode). |
| `--no-tui` | off | Run in plain line CLI mode even on a TTY. |
| `-ex`, `--eval-command <cmd>` | *(none)* | Execute a debugger command immediately after attaching (repeatable). |
| `-x`, `--command <file>` | *(none)* | Execute debugger commands from a script file. |
| `--batch` | off | Execute `-ex` / `-x` commands non-interactively and exit with status 0/1. |
| `--timeout <ms>` | `10000` | DAP request and step-stop wait timeout in milliseconds. |

## Modes

| Mode | When | Behavior |
|---|---|---|
| Interactive TUI | Default on a POSIX TTY (`--tui`), unless `--no-tui` or `--batch` | Renders the full-screen `gdb -tui` interface with syntax-highlighted source and bytecode disassembly panes. |
| Streaming CLI | `--no-tui` on a POSIX TTY (or interactive console on Windows) | Prints line-oriented debugger output with `(lpcdbg) ` prompts; press `Ctrl-C` to pause or `Ctrl-D` (`Ctrl-Z` then `Enter` on Windows) to detach and exit. |
| Piped / Script | `-x <file>`, or non-TTY pipe / file stdin without `--batch` | Runs startup commands, then drains further stdin commands alongside asynchronous DAP stop/output events until EOF or `q`. |
| Batch | `--batch` | Runs `-ex` and `-x` commands sequentially non-interactively, stops on the first failing command, and exits with status `0` or `1`. |

## TUI Layouts & Keybindings

When running in TUI mode (`--tui` or default TTY), `lpcdbg` renders a split
source/bytecode viewport above a status bar and interactive `(lpcdbg)` command
console:

| Key / Command | Action |
|---|---|
| `layout src` | Show syntax-highlighted LPC source with `B+` (verified), `b-` (pending), and `>` (PC) gutter markers. |
| `layout split` | Show both the LPC source window and the live LPC bytecode disassembly pane. |
| `layout asm` | Show only the disassembly pane above the command console. |
| `layout none` | Switch to full-height command output inside the TUI. |
| `Ctrl-X A` | Toggle between full-screen TUI mode and plain scrolling CLI mode without detaching. |
| `Ctrl-C` | Send DAP `pause` when running (or clear the current input line when paused). |
| `Left` / `Right` / `Delete` | Move the cursor or delete within the current command line. |
| `Ctrl-A` / `Home` / `Ctrl-E` / `End` | Jump to the start or end of the input line. |
| `Ctrl-K` / `Ctrl-U` / `Ctrl-W` | Kill to end of line, clear the entire line, or delete the previous word. |
| `Up` / `Down` | Navigate command history. |
| `PgUp` / `PgDn` | Scroll the TUI source viewport. |
| `Tab` | Complete debugger command names. |
| `Ctrl-D` (or `Ctrl-Z` + `Enter` on Windows) | Quit and detach cleanly when pressed on an empty line. |
| Empty `Enter` | Repeat the previous execution command (`n`, `s`, `si`, `stepi`, `ni`, `nexti`, `fin`, `c`). |

## Commands

| Command | Aliases | Description |
|---|---|---|
| `b [file:]line [if <expr>] [hit <cond>] [log <msg>]` | `break` | Set a line breakpoint (pending if file is not loaded yet) with optional condition (`if`), hit condition (`hit >= 3`), and logpoint message (`log "x={x}"`). |
| `b <func> [clauses]` / `fb <func> [clauses]` | — | Set a function breakpoint (`create` or `/std/room::create`) with optional `if`/`hit`/`log` clauses. |
| `info breakpoints` | `i b`, `i bp` | List all line and function breakpoints with state, conditions, hit conditions, and logpoint messages. |
| `delete [num]` | `d [num]` | Delete one breakpoint by number, or all breakpoints if omitted. |
| `c` | `continue` | Resume execution (also resumes if you later `quit` while paused). |
| `n` / `s` / `fin` | `next`, `step`, `finish` | Step over (`n`), step into (`s`), or step out (`fin`). |
| `si` / `stepi` | — | Step into one LPC bytecode instruction (`stepIn`, `granularity: "instruction"`). |
| `ni` / `nexti` | — | Step over one LPC bytecode instruction (`next`, `granularity: "instruction"`). |
| `pause` / `wait [sec]` | — | Arm an instruction pause, or wait synchronously up to `sec` seconds for a stop event. |
| `bt` | `backtrace`, `where` | Print the call stack with program names, source paths, and line numbers. |
| `frame <n>` / `up` / `down` | `f <n>` | Select a frame in the current call stack for variable/source inspection. |
| `info locals` / `args` / `globals` | `i locals`, `i lo` | Print frame arguments, locals (with expanded mappings/arrays), and object globals. |
| `p <expr>` / `eval <expr>` | `print <expr>` | Evaluate a side-effect-free LPC expression (`sizeof(arr)`, `m["k"]`, `ob->var`; works stopped via `evaluate` and running via `fluffos/eval`). |
| `set <var> = <literal>` | — | Mutate a local, argument, or object global in-place (`int`, `float`, or `"string"`). |
| `info threads` / `thread <id>` | `i th`, `t <id>` | List Thread #1 and any `async` coroutines parked on `await`, and switch focus between them. |
| `list [file[:line]]` | `l` | Fetch mudlib source over the DAP session and print 11 lines around the current frame or target file/line. |
| `disassemble [count]` | `disas` | Render LPC bytecode around the selected frame's `instructionPointerReference`. |
| `catch <uncaught\|all\|off>` | — | Configure exception breakpoints on LPC runtime errors. |
| `objects [filter]` / `object <name>` | — | Browse loaded objects and inspect any object's globals (works while the VM is running). |
| `files [dir]` / `sources` | — | List mudlib files or compiled `loadedSources` (works while the VM is running). |
| `help` | `h` | Print a concise summary of debugger commands. |
| `q` | `quit`, `detach` | Send DAP `disconnect` and detach cleanly without shutting down the mud. |

## Example

```bash
LPCDBG_TOKEN=change-me ./lpcdbg 127.0.0.1:4711
```

Inside `(lpcdbg)`:

```text
(lpcdbg) b /demo/combat.lpc:25
Breakpoint 1 at /demo/combat.lpc:25 (pending until loaded)
Breakpoint 1, resolve_attack () at /demo/combat.lpc:25
(lpcdbg) p sword["name"] + " (" + sizeof(keys(sword)) + ")"
$1 = "Frostbrand (3)" (string)
(lpcdbg) b /std/room:42 if hp < 10 hit >= 2 log "low hp={hp}"
(lpcdbg) set bonus = 50
bonus = 50 (int)
(lpcdbg) s
calc_damage () at /demo/combat.lpc:5
(lpcdbg) layout split
(lpcdbg) si
calc_damage () at /demo/combat.lpc:7  (0x14000001b)
(lpcdbg) q
Detached cleanly from 127.0.0.1:4711.
```

## Batch / Scripting Example

```bash
LPCDBG_TOKEN=change-me ./lpcdbg 127.0.0.1:4711 --batch \
  -ex "objects /single" \
  -ex "list /single/master.lpc:1" \
  -ex q
```

## Exit Codes

| Code | Description |
|---|---|
| `0` | Clean detach (`q` / `quit` / `detach` / stdin EOF), or all `--batch` commands succeeded. |
| `1` | Invalid CLI arguments, connection or authentication failure, unreadable `-x` command file, failed `--batch` command, or unexpected server disconnect / termination. |

## See Also

- [LPC Debugger](/concepts/general/debugger) — driver configuration, security, and DAP overview
- [`valid_debugger`](/apply/master/valid_debugger) — master apply gating debugger access
- [cli / lpcshell](/cli/lpcshell) — interactive LPC expression/statement shell
