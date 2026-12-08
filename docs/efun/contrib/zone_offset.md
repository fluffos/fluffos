---
title: contrib / zone_offset
---
# zone_offset

### NAME

    zone_offset() - a timezone's offset from UTC at a given time

### SYNOPSIS

    int zone_offset(string timezone, int timestamp);

### DESCRIPTION

    Returns the number of seconds `timezone` is ahead of UTC at
    `timestamp`. Zones east of UTC are positive and zones west of it are
    negative. Daylight saving time is included, so the same zone can
    return different offsets for different timestamps.

    `timezone` is a name from the system's zone database, such as
    "Asia/Kolkata", or any other value the system accepts in the TZ
    environment variable. `timestamp` is in seconds since the epoch, as
    returned by time().

        zone_offset("Asia/Kolkata", 1640995200)      // 19800  (+05:30)
        zone_offset("America/New_York", 1640995200)  // -18000 (-05:00)
        zone_offset("America/New_York", 1656633600)  // -14400 (-04:00, DST)
        zone_offset("UTC", 1640995200)               // 0

    Adding the result to `timestamp` gives a value that reads as the
    zone's local time when it is formatted as UTC.

### UNKNOWN ZONES AND TIMES

    A name the system does not recognize is not an error. Linux treats
    it as UTC and the result is 0, so a misspelled name such as
    "Asia/Kolkatta" returns 0 without complaint. Check a name against
    zone_names() to tell the two cases apart.

    A `timestamp` the system's C library cannot convert raises an error.
    Which timestamps those are depends on the system: Windows rejects
    times before 1970, where Linux accepts them.

### SYSTEMS WITHOUT ZONE DATA

    The offset comes from the system's zone database. Where that database
    is missing, zone names are not recognized and the result does not
    describe the named zone:

    - On Linux systems with no zone database installed (such as an Alpine
      image without the tzdata package), every named zone is treated as
      UTC and the result is 0.
    - On Windows there is no zone database. Only POSIX-style values such
      as "EST5EDT" give a meaningful result. A zone name such as
      "Asia/Kolkata" returns 0 for a winter timestamp and 3600 for a
      summer one, whatever the zone.
    - In the WebAssembly build, the zone argument is ignored. The result
      is the offset of the host's local timezone for every zone,
      including "UTC".

    zone_names() returns an empty array on these systems, which a mudlib
    can use to detect them.

### SEE ALSO

    zone_names(3), zonetime(3), is_daylight_savings_time(3), time(3)
