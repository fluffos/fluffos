---
title: async / async_get_dir
---
# async_get_dir

### NAME

    async_get_dir() - list files matching a specification then execute a
    callback

### SYNOPSIS

    promise async_get_dir( string dir );
    promise async_get_dir( string dir, int flag );
    void async_get_dir( string dir, function callback );
    void async_get_dir( string dir, int flag, function callback );

### DESCRIPTION

    Lists files without blocking the driver while the filesystem is read.
    The arguments are get_dir(3)'s; like async_getdir(3), the result is
    always an array.

    'dir' and 'flag' mean what they mean to get_dir(3), and the array
    delivered is the one get_dir(dir, flag) returns:

    * 'dir' is a file specification. A directory name ending with a slash
      ("/u/", "/adm/") lists the files in that directory. Any other name
      lists the files matching it, with '*' and '?' as wildcards, so
      "/adm" yields the one entry "adm" and "/adm/*.c" yields the matching
      files in /adm.

    * With 'flag' omitted or 0, the result is a sorted array of filenames.

    * With 'flag' equal to -1, the result is an array of subarrays sorted
      by filename, each

          (\{ filename, size_of_file, last_time_file_touched \})

      where size_of_file is the size in bytes, or -2 for a directory, and
      last_time_file_touched is in seconds since January 1, 1970, the same
      format as time(3).

    Where get_dir(3) returns 0 (a directory that does not exist or cannot
    be opened), the result is an empty array. A missing directory and an
    empty one are therefore indistinguishable here -- use file_size(3) to
    tell them apart.

    With a callback, async_get_dir() returns 0, and the callback is called
    with the array once the listing has finished:

        async_get_dir("/adm/", -1, function(mixed *files) {
            // one (\{ filename, size, time \}) per file in /adm
        });

    Without a callback, async_get_dir() returns a promise fulfilled with
    the array. It is never rejected:

        mixed *files = await async_get_dir("/adm/", -1);

    If the master object's valid_read() denies 'dir', async_get_dir()
    raises "permission denied" at the call. valid_read() is asked with the
    function name "stat", as it is for get_dir(3).

    async_getdir(3) delivers its result the same way. It takes a directory
    name only, with no flag and no wildcards.

### NOTE

    When the 'this_player in call_out' driver setting is enabled,
    this_player() inside the callback is preserved from the time the
    request was made, like call_out().

### SEE ALSO

    get_dir(3), async_getdir(3), file_size(3), stat(3), time(3)
