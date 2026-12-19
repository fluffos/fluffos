---
title: async / async_write
---
# async_write

### NAME

    async_write() - appends a string to a file then executes a callback

### SYNOPSIS

    void async_write( string file, string str, int flag, function callback );
    promise async_write( string file, string str, int flag );

### DESCRIPTION

    Write the string 'str' to the file 'file', creating the file if it does
    not exist. The write happens in the background; async_write() returns
    without waiting for it.

    'flag' is required, unlike in write_file(), where it defaults to 0. It
    is a set of bits, defined in `src/include/file.h`, that can be combined
    with |:

        WRITE_APPEND    (0) - append to the file
        WRITE_OVERWRITE (1) - overwrite the file instead of appending
        WRITE_GZIP      (2) - write the data gzip-compressed

    WRITE_OVERWRITE | WRITE_GZIP replaces the file with compressed data.

    'callback' is a function pointer. It is called with one argument, the
    result, once the write has finished.

    The path is checked with valid_write() in the master object, which is
    passed "write_file" as the calling function. If it is denied,
    async_write() throws the error "permission denied" immediately; the
    callback is not called and no promise is returned.

    Unlike write_file, which returns 0 for failure or 1 for success, this efun
    will return -1 for failure and 0 for success to the callback.

    The callback should follow this format:

        function (int res) {
            // -1 for failure
            //  0 for success
        }


    With the callback OMITTED, returns a promise instead: fulfilled (with
    undefined) on success, rejected with the negative int the callback
    would have received on failure -- `await async_write(f, data, WRITE_OVERWRITE);`.

### NOTE

    When the 'this_player in call_out' driver setting is enabled,
    this_player() inside the callback is preserved from the time the
    request was made, like call_out().

### SEE ALSO

    file_size(3), read_file(3), write_buffer(3), write_file(3), async_read(3),
    valid_read(4), valid_write(4)

