#!/usr/bin/env bash
# Reads the system and the calendar clock through their Mach services. Needs an installed Darling and
# tests/calendar-clock.c built for Darling.
# Usage: DPREFIX=<prefix> PROGRAM=<the built program, a path inside the prefix> tests/calendar-clock.sh
set -uo pipefail
export DPREFIX=${DPREFIX:-$HOME/.darling}
: "${PROGRAM:?PROGRAM: tests/calendar-clock.c built for Darling, a path inside the prefix}"

out=$(timeout 60 darling shell "$PROGRAM" </dev/null 2>&1)
echo "$out"
grep -q '^PASS: ' <<<"$out" && ! grep -q '^FAIL: ' <<<"$out"
