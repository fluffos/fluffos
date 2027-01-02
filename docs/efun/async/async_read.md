---
title: async / async_read
---
# async_read

### NAME

    async_read() - read a file into a string then executes a callback

### SYNOPSIS

    void async_read( string file, function callback );
    promise async_read( string file );

### DESCRIPTION

    Read  a  line  of text from a file into a string.  Normally, read_file
    takes a second and third arguments for start_line and number_of_lines to
    read, but async_read will return the entire file to the callback.
    async_read_file(3) takes those arguments and delivers its result the
    same way.

    The callback should follow this format:

        function(mixed res) {
            // -1 for file not read
            // string file contents otherwise
        }


    With the callback OMITTED, returns a promise instead: fulfilled with
    the file's contents, or rejected with -1 on failure. 'await' raises a
    rejection as an error, so wrap it in acatch() to handle a failed read.
    acatch() returns:

        0                      - the file was read
        -1                     - the file could not be read
        "*permission denied\n" - valid_read() denied the path

    The contents come from the 'await' itself, so assign them inside the
    acatch():

        async void show_file( string file ) {
            string text;
            mixed err = acatch( text = await async_read( file ) );

            if( stringp( err ) )    // an error, such as "*permission denied\n"
                write( "Could not read the file: " + err );
            else if( err )          // -1
                write( "Could not read the file: read failed.\n" );
            else                    // 0
                write( text );
        }

    Without acatch(), a failure ends the async function at the 'await', and
    the function's own promise is rejected with the same value. A plain
    catch() cannot be used: 'await' inside one is a compile error.

### NOTE

    When the 'this_player in call_out' driver setting is enabled,
    this_player() inside the callback is preserved from the time the
    request was made, like call_out().

### SEE ALSO

    async_read_file(3), file_size(3), read_buffer(3), read_file(3),
    write_file(3), async_write(3),
    valid_read(4), valid_write(4)

