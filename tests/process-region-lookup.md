# Memory region lookup of an unmapped address

Host-only test, no darlingserver build needed. From the repository root:

```sh
tests/run-host.sh process_region_lookup   # a lookup of an address no region covers reads no maps text
```

A caller that walks a task's regions (`mach_vm_region` and its relatives) asks for the address where the
previous region ended, which is often in a hole. The lookup must be answered by PROCMAP_QUERY alone: reading the
`/proc/<pid>/maps` text to confirm "not mapped" costs time in proportion to the number of mappings, and the
server's call loop waits for it.

The test cuts `Process::_queryRegion()` and `Process::memoryRegionInfo()` out of `src/process.cpp`
(`tests/host/extract-static.sh`), with the maps helpers they call, and runs them against a stand-in `Process` that
looks up the test process itself, after it maps thousands of regions separated by holes. It checks that
mapped addresses are reported with their region's start and size, that holes are EFAULT, and, from `rchar` in
`/proc/self/io`, that 400 hole lookups read no maps text. It then marks PROCMAP_QUERY unsupported and checks that
the text still answers (found and not found), and that an address in the top half of the address space, where
the x86_64 gate area lives and PROCMAP_QUERY reports nothing, is still looked up in the text.

Before any of that, on every kernel, it checks `Process::memoryRegionsSnapshot()`, which the prune of shared memory
entries uses where PROCMAP_QUERY is missing (see `shared-entry-prune.md`): with PROCMAP_QUERY there is no snapshot and
nothing is read; without it, one reading of the text, through runBlocking(), lists every mapping in address order, a
shared anonymous mapping as shared and anonymous, a memfd mapping with its inode, offset and protection, and each
mapping as `memoryRegionInfo()` of its address describes it.

It prints the time per hole lookup (about 2 us with 8000 mappings; reading the maps text took about 4250 us).

Kernels before Linux 6.11 have no PROCMAP_QUERY: the test prints SKIP there, after the snapshot checks. Without
`/proc/self/io` the byte count is skipped.
