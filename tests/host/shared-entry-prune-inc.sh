#!/bin/sh
# Usage: tests/host/shared-entry-prune-inc.sh <source-root> <out.inc>
#
# Writes the input of tests/host/shared_entry_prune_test.c: DTAPE_PRUNE_INTERVAL_NS, the entry tree's comparison and
# generated functions, and dtape_map_insert_shared_entry_locked(), dtape_map_prune_shared_entries() and the checks it
# calls, cut out of duct-tape/src/memory.c.
set -eu
src=$1/duct-tape/src/memory.c
out=$2
here=$(cd "$(dirname "$0")" && pwd)
{
	grep -h '^#define DTAPE_PRUNE_INTERVAL_NS ' "$src"
	"$here/extract-static.sh" "$src" dtape_map_shared_entry_compare
	grep -h '^RB_PROTOTYPE_SC(static, dtape_map_shared_entry_head,\|^RB_GENERATE(dtape_map_shared_entry_head,' "$src"
	"$here/extract-static.sh" "$src" dtape_map_insert_shared_entry_locked dtape_region_maps_entry dtape_entry_still_mapped \
		dtape_entry_still_mapped_in dtape_map_prune_shared_entries
} > "$out"
