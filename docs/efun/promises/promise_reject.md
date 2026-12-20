---
title: promises / promise_reject
---
# promise_reject

### NAME
    promise_reject - reject a pending promise

### SYNOPSIS
    void promise_reject(promise p);
    void promise_reject(promise p, mixed reason);

### DESCRIPTION
    Rejects the pending promise `p` with `reason`. Omitting `reason` does
    not reject with `0` — the driver substitutes `PROMISE_REASON_NO_REASON`
    (`"*promise rejected"`), so that a bare reject is never falsy: `acatch`
    signals failure by yielding the reason and success by yielding `0`, so
    a falsy reason would read as success. An explicitly falsy reason
    (`promise_reject(p, 0)`) is still the caller's choice, and still
    ambiguous — `promise_status()` is the unambiguous test. Rejection
    handlers attached with promise_then(3)/promise_catch(3) run from the
    microtask drain — never synchronously from this call, but still within
    the same gametick. An `await` suspended on `p` raises `reason` as an
    error at the await point (catchable with `acatch`).

    It is an error to reject a promise with itself (`promise_reject(p, p)`).

    It is an error to settle a promise that is already settled — including
    one whose fate is already committed to a pending adoption (see
    promise_resolve(3)).

    It is likewise an error to settle a promise returned by an `async`
    function. That promise is the function body's result channel: the body
    settles it when it returns or fails, and letting anything else settle it
    first would silently discard whatever the body goes on to return. It
    would not stop the body either — it keeps running to completion — so it
    is not a cancellation primitive.

    That refusal applies to `async` function promises only. The promises the
    driver hands out for a pending operation — `call_out(delay)`,
    async_read(3)/async_write(3)/async_getdir(3) and their
    async_read_file(3)/async_write_file(3)/async_get_dir(3) counterparts,
    and the promise
    promise_then(3) returns — stay settleable, which is what makes a
    consumer-side timeout possible (the wrapper idiom is in
    [the async execution model](../../concepts/general/async)). Settling one of those first
    does mean the driver's own result is dropped when it arrives, silently:
    a pre-settled async_read(3) promise discards the file contents, and a
    pre-resolved one turns a read failure into an apparent success. Settle a
    promise you did not create only when you mean to stop caring about its
    result. Exception: rejecting an `external_start` / `external_run`
    promise also kills the child process. To stop a handle and still
    read the result, use `external_kill(handle)` instead.

    A rejected promise whose rejection is never observed (no handler
    attached, result never read) is reported to the debug log when it is
    deallocated. The report names where the promise was REJECTED --
    `Unhandled promise rejection (rejected by /obj/thing at
    /obj/thing.lpc:42): reason` -- because deallocation can be arbitrarily
    far from the rejection, and the reason on its own is often not enough to
    identify it (`(int) 0` is an ordinary rejection value for the promise
    forms of async_read(3) and friends).

### SEE ALSO
    promise_resolve(3), promise_catch(3), promise_then(3)
