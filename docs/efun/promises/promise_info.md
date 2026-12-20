---
title: promises / promise_info
---
# promise_info

### NAME
    promise_info - list the pending promises and the objects that created them

### SYNOPSIS
    mapping *promise_info();

### DESCRIPTION
    Returns one mapping per pending promise, oldest first. Each entry has:

        "object"  object  the object that created the promise
        "kind"    string  what created it (see below)
        "age"     int     seconds since it was created

    This is the promise counterpart of call_out_info(3): each object answers
    for the pending work it started. An object's clean_up() can use it to
    stay loaded while it has promises outstanding, the same way it would for
    pending call_outs.

    The creator is the object whose code was running when the promise was
    made, not whichever object ends up holding it. A promise returned by
    `daemon->request()` belongs to the daemon. A promise_then(3) handler
    attached to it creates a second, chained promise, and that one belongs
    to the object that called promise_then(3) -- so a callback chain is
    listed under the object waiting on it, even when nothing holds the
    chained promise and nothing awaits it.

    A promise is listed from its creation until it settles (fulfilled,
    rejected or cancelled) or until its last reference is dropped, whichever
    comes first. Two cases stay listed longer than they may appear to:

    - A promise resolved with another promise that is still pending is
      itself still pending. It stays listed until the promise it adopted
      settles and that result has been delivered to it.
    - An async function cancelled with promise_cancel(3) stays listed until
      the cancellation reaches it at its next `await`.

    A promise the driver itself keeps alive stays listed even when the
    mudlib discarded the value: the result of external_run(3), or of
    external_start(3) called without callbacks, is listed until the process
    exits.

    Like call_out_info(3), this is a listing only. No entry contains the
    promise itself, so promise_info() gives no object the means to settle
    or chain onto another object's promise.

    `"kind"` is one of the PROMISE_KIND_* strings from <promise.h>:

        PROMISE_KIND_CREATE      "create"      promise_create()
        PROMISE_KIND_THEN        "then"        promise_then(), promise_catch()
        PROMISE_KIND_ASYNC       "async"       the result of an async function
        PROMISE_KIND_COMBINATOR  "combinator"  promise_all(), promise_any(),
                                               promise_race(),
                                               promise_all_settled()
        PROMISE_KIND_CALL_OUT    "call_out"    call_out(delay),
                                               call_out_walltime(delay)
        PROMISE_KIND_YIELD       "yield"       async_yield()
        PROMISE_KIND_IO          "io"          the promise forms of
                                               async_read(),
                                               async_read_file(),
                                               async_write(),
                                               async_write_file(),
                                               async_getdir(),
                                               async_get_dir() and
                                               async_db_exec()
        PROMISE_KIND_EXTERNAL    "external"    external_run(), and
                                               external_start() called
                                               without callbacks

    Two kinds are also visible elsewhere. A suspended async function is in
    async_info(3) as well as here under "async", and a call_out(delay) timer
    is in call_out_info(3) as well as here under "call_out". An async
    function that returns without ever suspending has settled its promise by
    the time the call returns, so it is never listed.

    The promises of a destructed object are not listed. They are otherwise
    untouched: still pending, and still settleable by whoever holds them.

    A promise that is kept referenced but never settled is listed for as
    long as it exists. `"age"` is there so a caller can stop counting a
    promise that has been pending longer than its work could take.

### EXAMPLES
    ```c
    #include <promise.h>

    // in clean_up(): stay loaded while this object has promise work pending
    // that call_out_info() and async_info() do not already report
    int has_pending_promises() {
        return sizeof(filter(promise_info(), function(mapping info) {
            return info["object"] == this_object() &&
                   info["kind"] != PROMISE_KIND_ASYNC &&
                   info["kind"] != PROMISE_KIND_CALL_OUT &&
                   info["age"] < 300;
        }));
    }
    ```

### SEE ALSO
    async_info(3), call_out_info(3), promise_create(3), promise_then(3),
    promise_status(3)
