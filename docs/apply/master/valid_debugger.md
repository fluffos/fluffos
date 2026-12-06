---
title: master / valid_debugger
---
# valid_debugger

### NAME

    valid_debugger - allow or deny a WebSocket LPC debugger attach

### SYNOPSIS

    int valid_debugger( string remote_ip );

### DESCRIPTION

    Consulted once, when a debugger client's `attach` request has already
    passed the driver's own gates (a correct `debugger password` token, if
    one is configured) but before the session is marked attached. Return a
    truthy value to allow the attach. Returning 0 denies it: the driver
    sends a DAP failure response and closes the connection, exactly like a
    bad password.

    **The master object must define this apply to use the debugger.** If it
    is not defined, every attach is denied (and the driver logs why), like
    the other sensitive master gates such as valid_ffi(4). An attached
    debugger reads any mudlib file and any object's variables, so a mudlib
    opts in explicitly. An apply that errors, or returns a promise, also
    denies.

    The single argument is the client's peer IP address (a dotted-quad or
    IPv6 literal, e.g. "127.0.0.1"), with no reverse DNS lookup performed.
    Use it to restrict attachment to a known set of addresses, log attach
    attempts, or rate-limit them on top of the password check. The simplest
    opt-in for a development server is:

        int valid_debugger(string remote_ip) { return 1; }

    The debugger operates at driver level, bypassing normal mudlib
    `valid_read`/`valid_write` policy once attached (see
    [Configuration](/driver/config) and the
    [WebSocket LPC Debugger](/concepts/general/debugger) guide) --
    `valid_debugger` is the only mudlib-side checkpoint before that access
    is granted.

### SEE ALSO

    [WebSocket LPC Debugger](/concepts/general/debugger), valid_ffi(4), valid_socket(4)
