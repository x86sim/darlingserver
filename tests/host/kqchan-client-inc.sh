#!/bin/sh
# Usage: kqchan-client-inc.sh <libkqueue-root> <out-dir>
# Writes what libkqueue's src/linux/machport.c includes, as far as kqchan_channel_client.c needs it. The state that the
# client shares with the server is cut out of platform.h.
set -eu
mkdir -p "$2/mach" "$2/darling/emulation/linux_premigration/ext"
echo '#pragma once' > "$2/mach/message.h"
echo '#pragma once' > "$2/private.h"
echo '#pragma once' > "$2/darling/emulation/linux_premigration/ext/for-libkqueue.h"
cp "$1/src/linux/machport.c" "$2/machport.c"
{
	sed -n '/^struct linux_machport_waiter {/,/^};/p' "$1/src/linux/platform.h"
	sed -n '/^struct linux_machport_state {/,/^};/p' "$1/src/linux/platform.h"
} > "$2/state.inc"
