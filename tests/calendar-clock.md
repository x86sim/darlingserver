# The calendar clock gives the time of day

Runs against an installed Darling, with `tests/calendar-clock.c` built for Darling and given by path:

```sh
DPREFIX=~/.darling PROGRAM=/path/in/the/prefix/calendar-clock tests/calendar-clock.sh   # DPREFIX defaults to ~/.darling
```

The program calls `clock_get_time()` on `SYSTEM_CLOCK` and `CALENDAR_CLOCK` (`host_get_clock_service()`) and compares
the calendar's seconds with `time()`.

Without the fix the server died of SIGFPE at the second call, and with it everything in the prefix: `get_scaled_time()`
divides by `ticks_per_sec`, which `clock_config()` sets, and duct-tape doesn't run that. The calendar now is the host's
`CLOCK_REALTIME`.
