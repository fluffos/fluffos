---
title: stdlib / matches_git_glob
---
# matches_git_glob

### NAME

    matches_git_glob() - check whether a path is covered by one .gitignore
    pattern

### SYNOPSIS

    int matches_git_glob( string path, string glob );

### DESCRIPTION

    Checks whether `path` is covered by the single .gitignore pattern `glob`,
    the way git reads one. Returns 1 if the pattern covers the path, otherwise
    0, including when either argument is empty or not a string.

    Where the pattern applies:

    - A pattern with no slash matches a name at any depth.
    - A slash at the start or in the middle ties the pattern to the top of
      the tree.
    - A pattern with a trailing slash matches directories only.
    - A pattern that matches a directory covers everything under it.

    What the pattern may hold:

    - `*` matches any run of characters within one path segment.
    - `?` matches one character of a segment.
    - `[abc]`, `[a-z]` and `[!abc]` (or `[^abc]`) match one character from a
      set. A set may hold a named class, as in `[[:digit:]]`: alnum, alpha,
      blank, cntrl, digit, graph, lower, print, punct, space, upper, xdigit.
      A set never matches a slash.
    - `**` as a whole segment spans any number of directories: `**/name`
      matches at any depth, `dir/**` matches everything inside `dir`, and
      `a/**/b` matches zero or more directories between `a` and `b`. Beside
      other characters, `**` is the same as `*`.
    - A backslash makes the next character literal.

    The path is a plain string, so a trailing slash is what marks it as a
    directory: "/d/village/" is one and "/d/village" is not. Its leading
    slash is optional. Matching is case-sensitive.

    A pattern that is invalid matches nothing: one with an unclosed set, an
    unknown named class, or a trailing backslash.

    Two things differ from git on purpose:

    - A multibyte character counts as one character, where git counts its
      bytes: `caf?.lpc` matches "café.lpc".
    - A set holding a range written backwards, such as `[c-a]`, is invalid
      and the pattern matches nothing, where git still matches the range's
      first character.

    The pattern is read as it stands. A leading `!` or `#` is an ordinary
    character and trailing spaces count. That line syntax belongs to
    [matches_git_globs()](/stdlib/paths/matches_git_globs).

    This function is built on [pcre_match()](/efun/pcre/pcre_match), so it
    is available only when the driver is built with the PCRE package.

### EXAMPLE

```c
matches_git_glob( "/d/village/room.lpc", "*.lpc" ) ;      // 1
matches_git_glob( "/d/village/room.lpc", "/d/*.lpc" ) ;   // 0
matches_git_glob( "/d/village/room.lpc", "/d/**/*.lpc" ) ; // 1
matches_git_glob( "/d/village/room.lpc", "village" ) ;    // 1
matches_git_glob( "/d/village/", "village/" ) ;           // 1
matches_git_glob( "/d/village", "village/" ) ;            // 0
matches_git_glob( "/d/room7.lpc", "room[0-9].lpc" ) ;     // 1
```

### SEE ALSO

    matches_git_globs(3), pcre_match(3)
