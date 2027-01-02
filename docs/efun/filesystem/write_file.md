---
title: filesystem / write_file
---
# write_file

### NAME

    write_file() - appends a string to a file

### SYNOPSIS

    int write_file( string file, string str, int flag default: 0 );

### DESCRIPTION

    Write the string 'str' to the file 'file', creating the file if it does
    not exist. Returns 0 or 1 for failure or success.

    'flag' is optional and defaults to 0, which appends. It is a set of bits,
    defined in `src/include/file.h`, that can be combined with |:

        WRITE_APPEND    (0) - append to the file
        WRITE_OVERWRITE (1) - overwrite the file instead of appending
        WRITE_GZIP      (2) - write the data gzip-compressed

    WRITE_OVERWRITE | WRITE_GZIP replaces the file with compressed data.
    On a driver built without zlib, such as the WebAssembly build,
    WRITE_GZIP throws an error.

### SEE ALSO

    file_size(3), read_file(3), write_buffer(3), async_read(3),
    async_write_file(3),
    valid_read(4), valid_write(4)

