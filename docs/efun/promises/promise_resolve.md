---
title: promises / promise_resolve
---
# promise_resolve

### NAME
    promise_resolve - fulfill a pending promise

### SYNOPSIS
    void promise_resolve(promise p);
    void promise_resolve(promise p, mixed value);

### DESCRIPTION
    Fulfills the pending promise `p` with `value` (0 if omitted). Reactions
    attached with promise_then(3) and suspended `await` expressions resume
    from the microtask drain — never synchronously from this call, but
    still within the same gametick.

    If `value` is itself a promise, `p` adopts its eventual state instead
    of fulfilling immediately (flattening): `p` stays pending until `value`
    settles, then settles the same way. Resolving a promise with itself is
    an error when the cycle is a direct `promise_resolve(p, p)` — that
    call errors before anything is allocated. When the cycle arrives
    indirectly — a `promise_then()` handler returning the very promise its
    result settles, or an `async` body returning its own promise — there
    is no call to fail, and `p` rejects with `PROMISE_REASON_SELF_RESOLVED`
    (`"*promise resolved with itself"`) instead.

    It is an error to settle a promise that is already settled — including
    one whose fate is already committed to a pending adoption: after
    `promise_resolve(p, q)` with `q` still pending, a second
    `promise_resolve(p, ...)` or `promise_reject(p, ...)` errors even
    though `p` itself has not settled yet.

    The driver follows the same rule for the promises it settles that you
    can also hold: the timer promise from `call_out(delay)`, the promise
    forms of the async package's efuns (`async_read()`,
    `async_read_file()`, `async_write()`, `async_write_file()`,
    `async_getdir()`, `async_get_dir()`),
    promise_then()'s chained promise and a combinator's result
    (promise_all() and friends). Whatever settles or commits such a
    promise first wins; a later result from the driver is dropped. A
    rejection dropped that way because the promise was committed to an
    adoption is logged as "Discarded promise rejection".

    It is likewise an error to settle a promise returned by an `async`
    function — that promise belongs to the function body. See
    promise_reject(3).

### SEE ALSO
    promise_create(3), promise_reject(3), promise_then(3)
