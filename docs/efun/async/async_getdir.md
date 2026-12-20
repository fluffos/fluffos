---
title: async / async_getdir
---
# async_getdir

### NAME

    async_getdir() - returns information pertaining to a filesystem directory

### SYNOPSIS

    void async_getdir( string dir, function callback );
    promise async_getdir( string dir );

### DESCRIPTION

    'dir' names a directory ("/u/", "/adm" -- the trailing slash is
    optional). Every filename in that directory is returned to the callback
    as a sorted array of strings. "." and ".." are never included.

    Unlike the get_dir routine, 'dir' is not a file specification: '*' and
    '?' are not wildcards here, and a path naming a plain file or containing
    a wildcard is not a directory, so it yields an empty array. Filter the
    returned names in LPC instead. This efun also does not take an integer
    second argument to specify more information (filename, filesize, last
    touched). async_get_dir(3) does all of these: it takes the same
    arguments as get_dir and delivers its result the same way.

    The callback should follow this format:

        function(mixed res) {
            // empty array when the directory doesn't exist, can't be
            //   opened, or holds no files
            // otherwise a sorted array of filenames
        }

    A directory that does not exist is not an error: the callback receives
    an empty array, and the promise form is fulfilled with one. It is never
    rejected and never yields 0, so a missing directory and an empty one are
    indistinguishable here -- use file_size() to tell them apart.


    With the callback OMITTED, returns a promise fulfilled with the sorted
    array of names -- `string *names = await async_getdir(dir);`.

### NOTE

    When the 'this_player in call_out' driver setting is enabled,
    this_player() inside the callback is preserved from the time the
    request was made, like call_out().

### SEE ALSO

    async_get_dir(3), file_size(3), get_dir(3), stat(3), time(3)

