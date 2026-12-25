# Memory entries of regions a process has hardly used

Host-only test, no darlingserver build needed. From the repository root:

```sh
bash tests/run-host.sh memory_entry_fill
```

`mach_make_memory_entry_64()` and a shared `mach_vm_remap()` of a process's own memory copy the region into a memfd first.
JavaScriptCore reserves 512 MB for the code it generates and maps it a second time, to write through one mapping and run
through the other, before it has used any of it. The copy leaves holes for zero pages, but it read the whole region to
find them, and reading an untouched page makes the kernel put a zero page there. That is 131,000 page faults for each region,
with every other call of the phone waiting.

`Process::findUsedMemory()` asks `/proc/<pid>/pagemap` which pages were ever used, and `x86sim_fill_memfd()` reads only those.
This holds for private anonymous memory alone: a page of a file or of shared memory has contents before the process touches
it, so those regions are read as a whole, as before. So is every region when the pagemap can't be read.

The test cuts both functions out of the sources and runs them on this process: a 512 MB region with a few used pages (at
the edges of the scanned blocks too) is copied exactly, with fewer than 2000 page faults and one page of the memfd for each
used page; a region used throughout, one never used, a private and a shared mapping of a file, read-only memory, and a
pagemap that can't be read give the same bytes as the region.
