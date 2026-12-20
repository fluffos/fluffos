---
title: async / async_write_file
---
# async_write_file

### NAME

    async_write_file() - write a string to a file then execute a callback

### SYNOPSIS

    promise async_write_file( string file, string str );
    promise async_write_file( string file, string str, int flag );
    void async_write_file( string file, string str, function callback );
    void async_write_file( string file, string str, int flag,
                           function callback );

### DESCRIPTION

    Writes the string 'str' to the file 'file' without blocking the driver
    while the file is written. The arguments are write_file(3)'s; the
    result is delivered the way async_write(3) delivers it.

    'flag' means what it means to write_file(3) and, as there, may be
    omitted:

    * omitted or 0: append 'str' to the file
    * 1: overwrite the file with 'str'
    * 2: write gzip-compressed data; combine with 1 (flag 3) to overwrite

    A write succeeds only when the file could be opened, the whole string
    was written and the file was closed without error.

    Requests run on worker threads, several at a time, so two writes to the
    same file are not ordered unless the second is made after the first
    has finished (after its await returns or its callback is called). Two
    unfinished appends each land whole, in either order; two unfinished
    overwrites, or gzip writes, can leave a mix of both.

    With a callback, async_write_file() returns 0, and the callback is
    called once the write has finished:

        async_write_file(file, data, 1, function(int res) {
            // -1 for failure
            //  0 for success
        });

    Without a callback, async_write_file() returns a promise. It is
    fulfilled (with undefined) on success, or rejected with -1 on failure,
    so an await raises -1 as an error:

        await async_write_file("/log/events", line);

        mixed err = acatch(await async_write_file(file, data, 1));
        if (err) {
            // err is -1: the file was not written
        }

    A file that cannot be opened is a failure delivered this way. The file
    is opened on the worker thread, so no error is raised at the call as
    write_file(3) raises one.

    If the master object's valid_write() denies 'file', async_write_file()
    raises "permission denied" at the call.

    async_write(3) delivers its result the same way and requires its flag.

### NOTE

    When the 'this_player in call_out' driver setting is enabled,
    this_player() inside the callback is preserved from the time the
    request was made, like call_out().

### SEE ALSO

    write_file(3), async_write(3), async_read_file(3), read_file(3),
    file_size(3), valid_write(4)
