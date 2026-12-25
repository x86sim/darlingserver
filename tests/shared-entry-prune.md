# Pruning shared entries without the entry lock held across lookups

Host-only test, no darlingserver build needed. From the repository root:

```sh
tests/run-host.sh shared_entry_prune   # the mappings are read once per prune, without the entry lock held
```

`dtape_map_prune_shared_entries()` drops the shared entries of a map whose memfd the process no longer maps at the
entry's address. On a kernel without PROCMAP_QUERY (before Linux 6.11) a lookup of one address reads the whole
`/proc/<pid>/maps` text through `Thread::runBlocking()`, and the prune used to make up to two lookups per entry with
`shared_entry_lock` held. backboardd has a few hundred entries and about a thousand mappings: each prune held the lock
for 100-500 ms, every few seconds, and every `mach_vm_map` of a memory entry into backboardd (CoreAnimation's render
server decoding a shared buffer) waited for it to insert its own entry. The prune now asks the
`task_snapshot_memory_regions` hook for every mapping from one reading of the text, with the lock released, and checks
the entries against that snapshot. An entry inserted while the mappings were read may not be in the snapshot yet: its
generation is newer than the one the prune recorded before it released the lock, and the prune keeps it. Where the
hook gives no snapshot (PROCMAP_QUERY makes each lookup one ioctl), each entry is looked up as before. The entries that
go are destroyed after the lock is released: the last reference to a memfd closes it, and the kernel frees its pages
then (about 1 ms an entry for backboardd's buffers, 55 ms for a prune that dropped 56).

The test cuts `dtape_map_insert_shared_entry_locked()`, `dtape_map_prune_shared_entries()` and the checks it calls out
of `duct-tape/src/memory.c` (`tests/host/shared-entry-prune-inc.sh`) and builds them as C, with XNU's `<libkern/tree.h>`,
against a stand-in map, lock and hooks. The process's mappings are a table. It checks:

- with a snapshot, an entry still mapped at either end stays, and an entry below the first mapping, at the end of a
  mapping, over private memory, another memfd, another offset of its memfd, a mapping that does not reach it or a hole
  goes and releases its memfd;
- the mappings are read once, with no lookup per entry, the entry lock is not held while they are read, and the entries
  that go are destroyed after it is released;
- an entry inserted while the mappings are read stays, and the next prune drops it once it is unmapped; an entry that
  another thread removed meanwhile is not touched (AddressSanitizer would see it);
- a prune within `DTAPE_PRUNE_INTERVAL_NS` of the last one reads nothing;
- without a snapshot, and with no hook at all, each entry is looked up and the same entries stay and go;
- with no mappings left, every entry goes.

On the revision before (343928b), with `dtape_entry_still_mapped()` extracted in place of the snapshot check, the
checks of the snapshot reading fail: each entry is looked up and destroyed with the entry lock held, and the entry
inserted during the reading is not there.

`tests/run-host.sh process_region_lookup` checks `Process::memoryRegionsSnapshot()`, the server side of the hook.
