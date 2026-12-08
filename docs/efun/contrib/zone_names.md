---
title: contrib / zone_names
---
# zone_names

### NAME

    zone_names() - list the timezone names the system knows

### SYNOPSIS

    string *zone_names();

### DESCRIPTION

    Returns the name of every timezone in the system's zone database, in
    sorted order. Each name can be passed to zone_offset(), zonetime() and
    is_daylight_savings_time().

    The list is everything the system holds:

    - region names such as "America/New_York" and
      "America/Argentina/Buenos_Aires";
    - alias names such as "Asia/Calcutta", which the database keeps for
      zones that have been renamed;
    - single-word names such as "UTC", "GMT" and "EST5EDT", and the fixed
      offsets under "Etc/".

    A mudlib that wants only the region names can filter the result:

        string *regions = filter(zone_names(), (: strsrch($1, "/") != -1 :));

    The names are read from the directory named by the TZDIR environment
    variable, or from /usr/share/zoneinfo when TZDIR is not set. The
    result has at most `maximum array size` elements.

    Entries that cannot be read, such as a broken link, are left out; the
    rest of the list is still returned.

### SYSTEMS WITHOUT ZONE DATA

    Returns an empty array when the system has no zone database. This is
    the case on Windows, in the WebAssembly build, and on Linux systems
    where the database is not installed (such as an Alpine image without
    the tzdata package).

### SEE ALSO

    zone_offset(3), zonetime(3), is_daylight_savings_time(3)
