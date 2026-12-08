---
title: cli / lpcshell
---

# cli / lpcshell

`lpcshell` is an interactive shell for LPC. It boots a mudlib the way
[`lpcc`](/cli/lpcc) does (config file, simul_efun object, master object),
then reads LPC from the terminal and evaluates each input as it is entered.
Given a script, it runs LPC as a scripting language.

## Usage

```bash
./lpcshell config_file [script_file]
```

| Argument      | Description                                      |
|---------------|--------------------------------------------------|
| `config_file` | Path to the driver configuration file            |
| `script_file` | Optional file of LPC input to run instead of stdin |

`lpcshell` runs in one of two modes:

| Mode        | When                                                    | Behavior |
|-------------|---------------------------------------------------------|----------|
| Interactive | No `script_file`, and stdin is a terminal               | Prints a banner and a `>>> ` prompt (`... ` while an input is incomplete). Ctrl-D exits. |
| Script      | A `script_file` is given, or stdin is a pipe or a file  | No banner and no prompts. The exit code reports whether any input failed. |

The mudlib's own boot output comes first in both modes: the master's
[`epilog()`](/apply/master/epilog) runs before the first input is read.

## Example

```text
>>> 1 + 1
2
>>> int x = 5;
5
>>> x = x * 2;
10
>>> ({ x,
...    "a" })
({ /* sizeof() == 2 */
  10,
  "a"
})
>>> if (x == 10) x = 0;
>>> x
0
>>> error("boom")
error: boom
```

## How input is evaluated

An input is complete when its brackets, parentheses, braces, string
literals and comments are all closed. Until then `lpcshell` keeps reading
lines and adds them to the same input. Heredocs are the exception: the
shell does not track them, so a multi-line heredoc is a compile error.

Each complete input is tried as an **expression** first. If it compiles,
it runs and its value is printed the way `sprintf("%O", value)` prints it.
An assignment is an expression, so `x = x * 2` prints the new value, and a
call to a `void` function prints `0`.

Input that does not compile as an expression is run as a **statement**
(`if`, `for`, `while`, several statements on one line, ...) and prints
nothing of its own. A missing final `;` is supplied.

Input that compiles in neither form is a compile error, reported with the
driver's usual [diagnostics](/lpc/diagnostics).

A runtime error is caught and reported as `error: <message>`, and the
session carries on with the next input. An input that ran and then errored
is not retried as a statement, so its side effects happen once.

Each input gets a whole `maximum evaluation cost` of its own, and no time
counts while the shell waits for the next one. An endless loop is stopped
at the limit and the session carries on.

## Variables

A variable declared at the prompt stays defined for the rest of the
session:

```text
>>> mapping m = ([ "k": 1 ]);
([ /* sizeof() == 1 */
  "k" : 1,
])
>>> m["k"] + 1
2
```

The declaration has to have this shape, on a single line, ending in `;`:

```text
type [*] name [= value];
```

`type` is one of `int`, `float`, `string`, `object`, `mixed`, `mapping`,
`function` or `buffer`. Anything else is an ordinary local that is gone
when the input finishes: a declaration without its `;`, one that spans
lines, one that declares several names (`int a, b;`), or one with a class
type.

A declaration of several names, such as `int a = 1, b = 2;`, runs as an
ordinary statement: `a` and `b` are locals, gone after that input. Declare
session variables one per input.

Values are carried from one input to the next with
[`save_variable()`](/efun/general/save_variable) and
[`restore_variable()`](/efun/general/restore_variable), so a variable
holds what those efuns can represent: numbers, strings, arrays, mappings
and nestings of them. An **object, function or buffer value does not
survive**; the variable reads as `0` in the next input:

```text
>>> object o = find_object("/single/master");
/single/master
>>> o
0
```

Use the value in the same input that produces it, or keep a string (a
file name) and look the object up again.

## What does not carry over

Each input is compiled as a separate object (`/lpcshell#0`,
`/lpcshell#1`, ...), with the input as the body of a function. Two things
follow:

- Only variables persist. A `#define` or `#include` applies to the input
  it appears in and is forgotten afterwards.
- An input cannot define a function or a class. Put those in a file in
  the mudlib and load it with
  [`load_object()`](/efun/objects/load_object).

`this_object()` is the per-input object, so it differs from one input to
the next.

## No player

Nobody is connected to the shell. `this_player()`, `this_user()` and
`this_interactive()` return `0` and `users()` is empty, so code that
expects a player (a command, anything that calls `this_player()->...`)
has to be handed an object explicitly.

What [`write()`](/efun/interactive/write) does with no player is set by
the `noninteractive stderr write` [config option](/driver/config). With
the default of `0` the text is discarded. Set to `1`, the text is written
to stderr with a `]` in front of it. To print from a script whatever the
config says, make the value the result of the input, or call
[`debug_message()`](/efun/contrib/debug_message).

## Tool boots

`lpcshell` predefines `__DRIVER_TOOL__` as `1`, like `lpcc` and
`symbol`, so the mudlib can tell a tool boot from a live one; see
[Tool boots](/lpc/preprocessor/#tool-boots-__driver_tool__). It also
predefines `__LPCSHELL__` as `1` for what is specific to the shell. Both
are in place when the master object compiles, so the master can branch on
them in `epilog()`:

```lpc
#ifdef __DRIVER_TOOL__
private nosave int tool_boot = 1;
#else
private nosave int tool_boot = 0;
#endif
```

## Exit codes

| Code | Description |
|------|-------------|
| `0`  | Interactive session ended, or every input of a script succeeded |
| `1`  | Bad usage, the script file could not be opened, or (script mode only) at least one input failed with a compile or runtime error |
| `255` | The mudlib did not boot: the config file could not be read, the mudlib directory is wrong, or the simul_efun or master object failed to load |

A script that ends in the middle of an unfinished input has that input
evaluated as it stands, which normally fails.

## See also

- [lpcc](/cli/lpcc) - compile one file and dump its bytecode
- [symbol](/cli/symbol) - load one file and report whether it compiled
