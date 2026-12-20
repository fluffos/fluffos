---
title: async / async_read_file
---
# async_read_file

### NAME

    async_read_file() - read a file into a string then execute a callback

### SYNOPSIS

    promise async_read_file( string file );
    promise async_read_file( string file, int start_line );
    promise async_read_file( string file, int start_line,
                             int number_of_lines );
    void async_read_file( string file, function callback );
    void async_read_file( string file, int start_line, function callback );
    void async_read_file( string file, int start_line,
                          int number_of_lines, function callback );

### DESCRIPTION

    Reads text from a file without blocking the driver while the file is
    read. The arguments are read_file(3)'s; the result is delivered the
    way async_read(3) delivers it.

    'start_line' and 'number_of_lines' mean what they mean to read_file(3)
    and are optional in the same way:

    * With only 'file', the entire file is read.

    * 'start_line' is the line to start reading from, counting from 1. A
      negative 'start_line' counts back from the end of the file, so -2
      starts at the second-to-last line.

    * 'number_of_lines' limits how many lines are read. Omitted or 0, the
      file is read from 'start_line' to its end.

    The text read is the string read_file(3) returns for the same
    arguments: a gzip-compressed file is decompressed as it is read,
    "\r\n" line endings arrive as "\n", and the 'maximum read file size'
    driver setting limits the text.

    The read fails where read_file(3) returns 0: the file does not exist,
    is a directory or cannot be read, 'start_line' is past the end of the
    file, or 'number_of_lines' is negative.

    With a callback, async_read_file() returns 0, and the callback is
    called once the read has finished:

        async_read_file("/log/events", 1, 10, function(mixed res) {
            // -1 for file not read
            // string file contents otherwise
        });

    Without a callback, async_read_file() returns a promise. It is
    fulfilled with the text, or rejected with -1 when the read fails, so
    an await raises -1 as an error:

        string text = await async_read_file("/log/events");
        string tail = await async_read_file("/log/events", -20);

        mixed err = acatch(text = await async_read_file(file));
        if (err) {
            // err is -1: the file was not read
        }

    If the master object's valid_read() denies 'file', async_read_file()
    raises "permission denied" at the call.

    async_read(3) delivers its result the same way and reads the whole
    file only.

### NOTE

    When the 'this_player in call_out' driver setting is enabled,
    this_player() inside the callback is preserved from the time the
    request was made, like call_out().

### SEE ALSO

    read_file(3), async_read(3), async_write_file(3), file_size(3),
    valid_read(4)
