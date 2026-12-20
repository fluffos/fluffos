---
title: stdlib / matches_git_globs
---
# matches_git_globs

### NAME

    matches_git_globs() - check whether a path is excluded by a list of
    .gitignore lines

### SYNOPSIS

    int matches_git_globs( string path, string *globs );

### DESCRIPTION

    Checks whether `path` is excluded by the lines in `globs`, the way git
    decides whether a path is ignored. Returns 1 if the path is excluded,
    otherwise 0, including when `path` is not a string or `globs` is not an
    array.

    Each line is a pattern as
    [matches_git_glob()](/stdlib/paths/matches_git_glob) reads it, with the
    line syntax of a .gitignore file on top:

    - A line that starts with `!` takes back what it matches. Write `\!` for
      a name that starts with a literal `!`.
    - A line that starts with `#` is a comment. Write `\#` for a literal `#`.
    - Trailing spaces are dropped unless a backslash escapes them.

    The last line that matches a path decides. A path is excluded when it or
    any directory above it is, so a path under an excluded directory stays
    excluded whatever later lines say. To take back part of a directory,
    exclude its contents (`/data/*`) and not the directory itself (`/data/`).

    A line that says nothing or is invalid is skipped, and the rest still
    apply: an empty line, a line of only spaces, `!`, `/`, a line with an
    unclosed set, and so on. An entry that is not a string is skipped too.

    The path is a plain string, so a trailing slash is what marks it as a
    directory. Its leading slash is optional.

    This function is built on [pcre_match()](/efun/pcre/pcre_match), so it
    is available only when the driver is built with the PCRE package.

### EXAMPLE

```c
string *globs = ({ "/data/*", "!/data/users/" }) ;

matches_git_globs( "/data/notes.txt", globs ) ;                // 1
matches_git_globs( "/data/users/g/gesslar/waypoints.txt", globs ) ; // 0
```

```c
// Everything but LPC source
string *globs = ({ "*", "!*/", "!*.lpc" }) ;

matches_git_globs( "/d/village/notes.txt", globs ) ; // 1
matches_git_globs( "/d/village/room.lpc", globs ) ;  // 0
```

```c
// The lines of a file, as they stand
string *globs = explode( read_file( "/.gitignore" ), "\n" ) ;

matches_git_globs( "/log/debug.log", globs ) ;
```

### SEE ALSO

    matches_git_glob(3), pcre_match(3)
