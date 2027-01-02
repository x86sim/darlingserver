#include <darlingserver/duct-tape/stubs.h>
#include <darlingserver/duct-tape/memory.h>
#include <darlingserver/duct-tape/task.h>
#include <darlingserver/duct-tape/hooks.internal.h>
#include <darlingserver/duct-tape/thread.h>
#include <darlingserver/duct-tape/log.h>

#include <kern/zalloc.h>
#include <kern/kalloc.h>
#include <vm/vm_kern.h>
#include <ipc/ipc_object.h> // x86Sim: dtape_entry_copy_fd
#include <ipc/ipc_space.h>
#include <kern/task.h>

#include <stdlib.h>
#include <sys/errno.h>

#include <mach_debug/mach_debug.h>

struct zone {
	const char* name;
	vm_size_t size;
};

// stub
struct kalloc_heap KHEAP_DEFAULT[1];
// stub
struct kalloc_heap KHEAP_DATA_BUFFERS[1];
// stub (x86Sim: used by host_create_mach_voucher_trap)
struct kalloc_heap KHEAP_TEMP[1];

// stub
vm_size_t kalloc_max_prerounded = 0;

void* calloc(size_t count, size_t size);
#if defined(__ANDROID__)
static inline void* darling_aligned_alloc(size_t alignment, size_t size) {
	void* ptr = NULL;
	if (alignment < sizeof(void*)) {
		alignment = sizeof(void*);
	}
	if (posix_memalign(&ptr, alignment, size) != 0) {
		return NULL;
	}
	return ptr;
}
#define aligned_alloc darling_aligned_alloc
#else
void* aligned_alloc(size_t alignment, size_t size);
#endif

void* mmap(void* addr, size_t length, int prot, int flags, int fd, long int offset);
int munmap(void* addr, size_t length);
long sysconf(int name);

int memfd_create(const char *name, unsigned int flags);

int close(int fd);
int dup(int fd); // x86Sim: dtape_memfd_for_region
int ftruncate(int fd, off_t length);
long pwrite(int fd, const void* buf, size_t count, off_t offset); // x86Sim: x86sim_fill_memfd (ssize_t)
int fstat(int fd, void* buf); // x86Sim: x86_64 struct stat, only st_ino is read
int open(const char* path, int flags, ...);
int snprintf(char* buffer, size_t size, const char* format, ...);

#define LINUX_O_RDONLY 0
#define LINUX_O_CLOEXEC 02000000

// x86Sim: all shared descriptors, to look them up by inode
// x86Sim: hashed by inode (see dtape_map_shared_descriptor_find_inode)
#define DTAPE_DESC_BUCKETS 1024
static dtape_map_shared_descriptor_t* all_descriptors[DTAPE_DESC_BUCKETS];
#define DTAPE_DESC_BUCKET(inode) (&all_descriptors[((inode) * 0x9E3779B97F4A7C15ull) >> 54])
static dtape_mutex_t all_descriptors_lock;
// x86Sim: frozen snapshots for copy=TRUE vm_maps of large memory entries (see mach_vm_map_external)
static dtape_mutex_t frozen_lock;
#define X86SIM_FROZEN_MAX 64
static struct { int fd; uint64_t size, fp, used; } x86sim_frozen[X86SIM_FROZEN_MAX]; // used: when, 0: a free slot
static int x86sim_frozen_slots; // how many are used, decided at the first copy
static void x86sim_frozen_sweep(uint64_t now);
static int x86sim_frozen_fd(const uint8_t* src, uint64_t size);
static int x86sim_frozen_match(vm_map_t map, uintptr_t start, uint64_t size);
static bool x86sim_frozen_enabled(void);

#define MAP_ANONYMOUS 0x20
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02

#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4

#define MAP_FAILED ((void*)-1)

#define _SC_PAGESIZE 30

#define MFD_CLOEXEC 0x1

// x86Sim (issue #39): memfds of guest memory are sealed F_SEAL_SHRINK, so that mtlvk can export their pages as a
// dma-buf through /dev/udmabuf (UDMABUF_CREATE refuses a memfd without that seal with EINVAL) and import that on
// amdgpu, where RADV refuses a host-pointer import of shmem pages (libdrm asks USERPTR_ANONONLY). Each is sized once
// by ftruncate and never shrinks. F_SEAL_WRITE stays off: udmabuf refuses it, and the guest writes these pages.
#define MFD_ALLOW_SEALING 0x2
#define F_ADD_SEALS 1033
#define F_SETLEASE 1024
#define F_WRLCK 1
#define F_UNLCK 2
#define F_SEAL_SEAL 0x0001
#define F_SEAL_SHRINK 0x0002
int fcntl(int fd, int cmd, ...);

static int x86sim_memfd(const char* name, off_t size) {
	int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0) {
		return -1;
	}
	if (ftruncate(fd, size) < 0) {
		close(fd);
		return -1;
	}
	// a seal refused (an old kernel) costs only the udmabuf import
	fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_SEAL);
	return fd;
}

// a read-only descriptor of the same object, an open of its own
static int x86sim_reopen_readonly(int memfd) {
	char path[sizeof("/proc/self/fd/2147483647")];
	snprintf(path, sizeof(path), "/proc/self/fd/%d", memfd);
	return open(path, LINUX_O_RDONLY | LINUX_O_CLOEXEC);
}

// x86Sim: every vm_map, for dtape_memory_sweep_tick (a map is unlinked before it is destroyed)
extern void x86sim_rpcstat_slot(unsigned slot);
static struct _vm_map* all_maps;
static struct _vm_map* sweep_cursor;
static dtape_mutex_t all_maps_lock;

void dtape_memory_init(void) {
	dtape_mutex_init(&all_descriptors_lock);
	dtape_mutex_init(&frozen_lock);
	dtape_mutex_init(&all_maps_lock);

};

static uint64_t dtape_byte_count_to_page_count_round_up(uint64_t byte_count) {
	return (byte_count + (sysconf(_SC_PAGESIZE) - 1)) / sysconf(_SC_PAGESIZE);
};

static uint64_t dtape_byte_count_to_page_count_round_down(uint64_t byte_count) {
	return byte_count / sysconf(_SC_PAGESIZE);
};

static int dtape_map_shared_entry_compare(dtape_map_shared_entry_t* first, dtape_map_shared_entry_t* second) {
	if (first->address < second->address) {
		return -1;
	} else if (first->address > second->address) {
		return 1;
	} else {
		return 0;
	}
};

RB_PROTOTYPE_SC(static, dtape_map_shared_entry_head, dtape_map_shared_entry, link, dtape_map_shared_entry_compare);
RB_GENERATE(dtape_map_shared_entry_head, dtape_map_shared_entry, link, dtape_map_shared_entry_compare);

vm_map_t dtape_vm_map_create(struct dtape_task* task) {
	vm_map_t map = malloc(sizeof(struct _vm_map));
	if (!map) {
		return map;
	}

	os_ref_init(&map->map_refcnt, NULL);

	map->max_offset = MACH_VM_MAX_ADDRESS;
	map->dtape_page_shift = __builtin_ctzl(sysconf(_SC_PAGESIZE));

	map->dtape_task = task;

	RB_INIT(&map->shared_entries);
	map->max_entry_size = 0;
	map->last_prune_ns = 0;
	map->shared_entry_generation = 0;
	dtape_mutex_init(&map->shared_entry_lock);

	dtape_mutex_lock(&all_maps_lock);
	map->all_next = all_maps;
	map->all_prev = &all_maps;
	if (all_maps) {
		all_maps->all_prev = &map->all_next;
	}
	all_maps = map;
	dtape_mutex_unlock(&all_maps_lock);

	return map;
};

static dtape_map_shared_descriptor_t* dtape_map_shared_descriptor_create(int memfd, uint64_t size) {
	dtape_map_shared_descriptor_t* desc = malloc(sizeof(dtape_map_shared_descriptor_t));
	if (!desc) {
		return NULL;
	}

	os_ref_init(&desc->refcount, NULL);

	desc->memfd = memfd;
	desc->size = size;
	desc->pieces = NULL;
	desc->piece_count = 0;

	// x86Sim: register by inode (x86_64 glibc struct stat: st_ino at offset 8)
	uint64_t st[18];
	desc->inode = fstat(memfd, st) == 0 ? st[1] : 0;
	dtape_mutex_lock(&all_descriptors_lock);
	dtape_map_shared_descriptor_t** bucket = DTAPE_DESC_BUCKET(desc->inode);
	desc->all_next = *bucket;
	desc->all_prev = bucket;
	if (*bucket) {
		(*bucket)->all_prev = &desc->all_next;
	}
	*bucket = desc;
	dtape_mutex_unlock(&all_descriptors_lock);

	return desc;
};

// x86Sim: the descriptor whose memfd has this inode (retained), if any
static dtape_map_shared_descriptor_t* dtape_map_shared_descriptor_find_inode(uint64_t inode) {
	dtape_map_shared_descriptor_t* found = NULL;
	if (inode == 0) {
		return NULL;
	}
	dtape_mutex_lock(&all_descriptors_lock);
	for (dtape_map_shared_descriptor_t* desc = *DTAPE_DESC_BUCKET(inode); desc; desc = desc->all_next) {
		if (desc->inode == inode && os_ref_get_count(&desc->refcount) > 0) {
			os_ref_retain(&desc->refcount);
			found = desc;
			break;
		}
	}
	dtape_mutex_unlock(&all_descriptors_lock);
	return found;
};

static void dtape_map_shared_descriptor_retain(dtape_map_shared_descriptor_t* desc) {
	os_ref_retain(&desc->refcount);
};

static void dtape_map_shared_descriptor_release(dtape_map_shared_descriptor_t* desc) {
	dtape_mutex_lock(&all_descriptors_lock);
	if (os_ref_release(&desc->refcount) != 0) {
		dtape_mutex_unlock(&all_descriptors_lock);
		return;
	}
	*desc->all_prev = desc->all_next;
	if (desc->all_next) {
		desc->all_next->all_prev = desc->all_prev;
	}
	dtape_mutex_unlock(&all_descriptors_lock);

	close(desc->memfd);
	for (uint32_t i = 0; i < desc->piece_count; ++i) {
		dtape_map_shared_descriptor_release(desc->pieces[i].desc);
	}
	free(desc->pieces);
	free(desc);
};

static dtape_map_shared_entry_t* dtape_map_shared_entry_create(uint64_t address, uint64_t size, uint64_t page_offset, dtape_map_shared_descriptor_t* descriptor) {
	dtape_map_shared_entry_t* shared_entry = malloc(sizeof(dtape_map_shared_entry_t));
	if (!shared_entry) {
		return NULL;
	}

	shared_entry->address = address;
	shared_entry->size = size;
	shared_entry->page_offset = page_offset;
	shared_entry->descriptor = descriptor;
	shared_entry->generation = 0;

	dtape_map_shared_descriptor_retain(descriptor);

	return shared_entry;
};

static void dtape_map_shared_entry_destroy(dtape_map_shared_entry_t* shared_entry) {
	dtape_map_shared_descriptor_release(shared_entry->descriptor);
	free(shared_entry);
};

static void dtape_map_insert_shared_entry_locked(dtape_map_t* map, dtape_map_shared_entry_t* shared_entry) {
	if (shared_entry->size > map->max_entry_size) {
		map->max_entry_size = shared_entry->size;
	}
	shared_entry->generation = ++map->shared_entry_generation;
	dtape_map_shared_entry_t* replaced = RB_INSERT(dtape_map_shared_entry_head, &map->shared_entries, shared_entry);
	if (replaced) {
		// the task mapped the new entry's object over the one that was mapped at this address
		RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, replaced);
		dtape_map_shared_entry_destroy(replaced);
		RB_INSERT(dtape_map_shared_entry_head, &map->shared_entries, shared_entry);
	}
};

// x86Sim: the first entry that may overlap a range starting at `address` (no entry starting before
// address - max_entry_size reaches it); walk on with RB_NEXT while entry->address < end
static dtape_map_shared_entry_t* dtape_map_first_overlap_candidate(dtape_map_t* map, uint64_t address) {
	dtape_map_shared_entry_t key;
	key.address = address > map->max_entry_size ? address - map->max_entry_size : 0;
	return RB_NFIND(dtape_map_shared_entry_head, &map->shared_entries, &key);
};

// x86Sim: like RB_FOREACH_SAFE, over the entries that may overlap [start, start + size) only
#define DTAPE_FOREACH_OVERLAP_SAFE(entry, tmp, map, start, size) \
	for ((entry) = dtape_map_first_overlap_candidate((map), (start)); \
		(entry) && (entry)->address < (start) + (size) && \
		(((tmp) = RB_NEXT(dtape_map_shared_entry_head, &(map)->shared_entries, (entry))), 1); \
		(entry) = (tmp))

static void dtape_map_insert_shared_entry(dtape_map_t* map, dtape_map_shared_entry_t* shared_entry) {
	dtape_mutex_lock(&map->shared_entry_lock);
	dtape_map_insert_shared_entry_locked(map, shared_entry);
	dtape_mutex_unlock(&map->shared_entry_lock);
};

// A forked task maps what its parent maps, so it starts with the parent's entries: a memory entry it makes of an
// inherited shared range shares the parent's object. (x86Sim: no sweep of the parent first, as upstream does: stale
// entries are checked when a range is shared and pruned in the background, see dtape_map_prune_shared_entries.)
bool dtape_vm_map_inherit_shared_entries(vm_map_t map, vm_map_t parent_map) {
	dtape_map_shared_entry_t* parent_entry;
	bool success = true;

	if (!parent_map) {
		return true;
	}

	dtape_mutex_lock(&parent_map->shared_entry_lock);
	RB_FOREACH(parent_entry, dtape_map_shared_entry_head, &parent_map->shared_entries) {
		dtape_map_shared_entry_t* entry = dtape_map_shared_entry_create(parent_entry->address,
			parent_entry->size, parent_entry->page_offset, parent_entry->descriptor);
		if (!entry) {
			success = false;
			break;
		}
		dtape_map_insert_shared_entry_locked(map, entry);
	}
	dtape_mutex_unlock(&parent_map->shared_entry_lock);

	return success;
};

int dtape_task_register_shared_memory(dtape_task_t* task, int fd, uint64_t address, uint64_t size) {
	const uint64_t page_size = sysconf(_SC_PAGESIZE);
	vm_map_t map = task->xnu_task.map;
	dtape_map_shared_descriptor_t* descriptor;
	dtape_map_shared_entry_t* entry;
	dtape_map_shared_entry_t* entry_old;
	dtape_map_shared_entry_t* tmp;

	if (fd < 0) {
		return EBADF;
	}
	if (size == 0 || (address & (page_size - 1)) != 0 ||
		(size & (page_size - 1)) != 0 || address + size < address) {
		close(fd);
		return EINVAL;
	}

	// x86Sim: sealed as x86sim_memfd's are, so that mtlvk can import the pages (MTLSimDriver's MTLBuffers are such
	// mappings). libsystem_kernel creates the memfd with MFD_ALLOW_SEALING; a seal refused costs only that import.
	fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_SEAL);

	descriptor = dtape_map_shared_descriptor_create(fd, size);
	if (!descriptor) {
		close(fd);
		return ENOMEM;
	}
	entry = dtape_map_shared_entry_create(address, size, 0, descriptor);
	dtape_map_shared_descriptor_release(descriptor);
	if (!entry) {
		return ENOMEM;
	}

	// the new mapping replaced whatever was mapped there (MAP_FIXED), entries of earlier objects included
	dtape_mutex_lock(&map->shared_entry_lock);
	DTAPE_FOREACH_OVERLAP_SAFE(entry_old, tmp, map, address, size) {
		if (entry_old->address + entry_old->size <= address || entry_old->address >= address + size) {
			continue;
		}
		RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, entry_old);
		dtape_map_shared_entry_destroy(entry_old);
	}
	dtape_map_insert_shared_entry_locked(map, entry);
	dtape_mutex_unlock(&map->shared_entry_lock);
	return 0;
};

/**
 * Returns entries in-order.
 * If the number of entries returned is equal to the space provided and the address of the last entry returned still falls
 * within the target region, there may be additional entries intersecting the region. You can call this function again with
 * the address just after the last entry to continue searching.
 */
static size_t dtape_map_find_shared_entries_locked(dtape_map_t* map, uint64_t address, uint64_t size, dtape_map_shared_entry_t** out_entries, size_t entry_count) {
	dtape_map_shared_entry_t* entry;
	dtape_map_shared_entry_t* tmp;
	size_t count = 0;

	if (entry_count == 0) {
		return count;
	}

	DTAPE_FOREACH_OVERLAP_SAFE(entry, tmp, map, address, size) {
		// x86Sim: half-open ranges; an entry that merely touches the region does not intersect it
		// (it counted, so a memory entry next to a shared region failed as "partially shared")
		if (entry->address + entry->size <= address || entry->address >= address + size) {
			continue;
		}

		out_entries[count++] = entry;

		if (count == entry_count) {
			break;
		}
	}

	return count;
};

// x86Sim: the process doesn't tell us when it unmaps a shared entry that we remapped, and entries used to be dropped
// only when the process died: every memfd a long-lived process ever shared stayed alive in darlingserver after the
// process freed the memory. After a 10 min boot darlingserver held 1,827 memfds (1.03 GB of shmem), 1,202 of them
// (0.9 GB, mostly IOSurface-sized: 12 MB full-screen buffers, 5-8 MB layers) mapped by no process at all.
// So an entry is dropped once the process no longer maps its memfd at the entry's address: checked with one
// PROCMAP_QUERY per entry, at most every DTAPE_PRUNE_INTERVAL_NS per map, when the map shares something (the only
// time new entries appear). A memfd still referenced by a memory entry port stays (that is a real reference).
#define DTAPE_PRUNE_INTERVAL_NS (2ULL * 1000 * 1000 * 1000)

// whether `info`, the mapping that covers `address`, is still the entry's memfd at the entry's offset
static bool dtape_region_maps_entry(vm_map_t map, const dtape_memory_region_info_t* info, uint64_t address, dtape_map_shared_entry_t* entry) {
	return info->shared && info->inode == entry->descriptor->inode &&
		info->map_offset + (address - info->start_address) == (entry->page_offset << map->dtape_page_shift) + (address - entry->address);
};

static bool dtape_entry_still_mapped(vm_map_t map, uint64_t address, dtape_map_shared_entry_t* entry) {
	dtape_memory_region_info_t info;
	if (!dtape_hooks->task_get_memory_region_info(map->dtape_task->context, address, &info)) {
		return false;
	}
	return dtape_region_maps_entry(map, &info, address, entry);
};

// the same check against a snapshot of the mappings (sorted by address, see task_snapshot_memory_regions)
static bool dtape_entry_still_mapped_in(vm_map_t map, const dtape_memory_region_info_t* regions, size_t count, uint64_t address, dtape_map_shared_entry_t* entry) {
	size_t low = 0, high = count;
	while (low < high) {
		size_t middle = low + (high - low) / 2;
		if (regions[middle].start_address <= address) {
			low = middle + 1;
		} else {
			high = middle;
		}
	}
	if (low == 0) {
		return false;
	}
	const dtape_memory_region_info_t* info = &regions[low - 1];
	if (address >= info->start_address + (info->page_count << map->dtape_page_shift)) {
		return false;
	}
	return dtape_region_maps_entry(map, info, address, entry);
};

// x86Sim: on a kernel without PROCMAP_QUERY (before Linux 6.11) each lookup reads the whole /proc/<pid>/maps text
// off the call loop (Thread::runBlocking), and the prune made up to two lookups per entry with the entry lock held.
// backboardd has a few hundred entries and about a thousand mappings: each of its prunes held the lock for 100-500 ms,
// every few seconds (before #14, a resume from runBlocking() could also wait for an unrelated wakeup, and the lock was
// held for minutes). Every mach_vm_map of a memory entry into the task inserts an entry and waits for that lock, so
// CoreAnimation's render server stopped in Shmem::decode and frames were late. The mappings are now read once per
// prune, without the lock held; an entry inserted after they were read is kept until the next prune.
// Returns whether an entry went.
static bool dtape_map_prune_shared_entries(vm_map_t map) {
	uint64_t now = mach_absolute_time(); // nanoseconds here (_rtc_nanotime_read)
	dtape_mutex_lock(&map->shared_entry_lock);
	if (now - map->last_prune_ns < DTAPE_PRUNE_INTERVAL_NS || !map->dtape_task) {
		dtape_mutex_unlock(&map->shared_entry_lock);
		return false;
	}
	map->last_prune_ns = now;
	uint64_t generation = map->shared_entry_generation;
	dtape_mutex_unlock(&map->shared_entry_lock);

	dtape_memory_region_info_t* regions = NULL;
	size_t region_count = 0;
	bool snapshot = dtape_hooks->task_snapshot_memory_regions &&
		dtape_hooks->task_snapshot_memory_regions(map->dtape_task->context, &regions, &region_count);

	// the entries that go are destroyed once the lock is released: the last reference to a memfd closes it, and the
	// kernel frees its pages then (about 1 ms an entry for backboardd's buffers)
	dtape_map_shared_entry_head_t dead = RB_INITIALIZER(&dead);
	dtape_mutex_lock(&map->shared_entry_lock);
	dtape_map_shared_entry_t* entry;
	dtape_map_shared_entry_t* tmp;
	RB_FOREACH_SAFE(entry, dtape_map_shared_entry_head, &map->shared_entries, tmp) {
		if (snapshot && entry->generation > generation) {
			// inserted after the mappings were read: the snapshot may not show its mapping yet
			continue;
		}
		uint64_t last = entry->address + entry->size - (1ULL << map->dtape_page_shift);
		// kept while either end is still that memfd at that offset (a partial munmap keeps the rest shared)
		bool mapped = snapshot ?
			(dtape_entry_still_mapped_in(map, regions, region_count, entry->address, entry) ||
				(last != entry->address && dtape_entry_still_mapped_in(map, regions, region_count, last, entry))) :
			(dtape_entry_still_mapped(map, entry->address, entry) ||
				(last != entry->address && dtape_entry_still_mapped(map, last, entry)));
		if (mapped) {
			continue;
		}
		RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, entry);
		RB_INSERT(dtape_map_shared_entry_head, &dead, entry);
		x86sim_rpcstat_slot(415); // entries pruned (memory-entry counters, X86SIM_MSTAT below)
	}
	dtape_mutex_unlock(&map->shared_entry_lock);
	free(regions);

	bool any = !RB_EMPTY(&dead);
	RB_FOREACH_SAFE(entry, dtape_map_shared_entry_head, &dead, tmp) {
		RB_REMOVE(dtape_map_shared_entry_head, &dead, entry);
		dtape_map_shared_entry_destroy(entry);
	}
	return any;
};

// x86Sim (RAM 13): a map's entries used to be pruned only when that process shared something again, so a process
// that stopped sharing kept every memfd it had ever shared and since unmapped: on an idle iPhone ~85 MB of
// memory-entry memfds were mapped by no process and referenced by no memory entry port (lsd's 3 store copies, 25 MB;
// iosurfaced's IOSurfaces, 14 MB; extensions that had exited their work), on an idle Vision Pro ~20 MB. Every
// mach_msg ticks this: at most every DTAPE_SWEEP_TICK_NS it prunes the next map of the list of all maps (round
// robin; a map pruned within DTAPE_PRUNE_INTERVAL_NS is skipped by dtape_map_prune_shared_entries itself), so each
// map is checked about every (number of processes that share something x tick). A memfd an entry port, another map or an fd still holds
// keeps its descriptor reference: only the dead entries go, as on XNU, where the pages go with the last mapping.
#define DTAPE_SWEEP_TICK_NS (200ULL * 1000 * 1000)
void dtape_memory_sweep_tick(void) {
	static uint64_t last_tick;
	uint64_t now = mach_absolute_time();
	uint64_t last = __atomic_load_n(&last_tick, __ATOMIC_RELAXED);
	if (now - last < DTAPE_SWEEP_TICK_NS || !__atomic_compare_exchange_n(&last_tick, &last, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	x86sim_frozen_sweep(now);
	// x86Sim (#207): the prune can suspend this microthread (on a kernel without PROCMAP_QUERY, the region lookup
	// reads /proc/<pid>/maps off the call loop), so the list lock is not held across it: dtape_vm_map_create takes it
	// on the server's main thread, which has no microthread and spins until the lock is free, and the call loop that
	// would resume us is that thread. A reference to the task keeps the map and its process alive instead.
	dtape_task_t* task = NULL;
	dtape_mutex_lock(&all_maps_lock);
	vm_map_t map = sweep_cursor ? sweep_cursor : all_maps;
	// one that shares nothing has nothing to prune (without its lock: an entry seen too late is there the next time round)
	while (map && !__atomic_load_n(&RB_ROOT(&map->shared_entries), __ATOMIC_RELAXED)) {
		map = map->all_next;
	}
	sweep_cursor = map ? map->all_next : NULL;
	if (map) {
		// a task whose last reference is gone is being destroyed: its map leaves the list in a moment
		if (map->dtape_task && os_ref_retain_try(&map->dtape_task->xnu_task.ref_count)) {
			task = map->dtape_task;
		}
	}
	dtape_mutex_unlock(&all_maps_lock);
	if (task) {
		// what one process unmapped, others that had it too mostly unmapped as well (a window's buffers are in the app,
		// the render server, the GPU's process and iosurfaced, and the memory goes with the last entry): the next one at once
		if (dtape_map_prune_shared_entries(map)) {
			__atomic_store_n(&last_tick, 0, __ATOMIC_RELAXED);
		}
		dtape_task_release_borrowed(task);
	}
};

void dtape_vm_map_destroy(vm_map_t map) {
	if (os_ref_release(&map->map_refcnt) != 0) {
		panic("VM map still in-use at destruction");
	}

	dtape_map_shared_entry_t* entry;
	dtape_map_shared_entry_t* tmp;

	// x86Sim: out of the sweep's list first (a sweep holds a reference to the task while it prunes this map)
	dtape_mutex_lock(&all_maps_lock);
	if (sweep_cursor == map) {
		sweep_cursor = map->all_next;
	}
	*map->all_prev = map->all_next;
	if (map->all_next) {
		map->all_next->all_prev = map->all_prev;
	}
	dtape_mutex_unlock(&all_maps_lock);

	dtape_mutex_lock(&map->shared_entry_lock);
	RB_FOREACH_SAFE(entry, dtape_map_shared_entry_head, &map->shared_entries, tmp) {
		RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, entry);
		dtape_map_shared_entry_destroy(entry);
	}
	dtape_mutex_unlock(&map->shared_entry_lock);

	free(map);
};

// A map is part of its task here: it is destroyed with the task (dtape_vm_map_destroy()), and what is done to it goes
// through the task's process. A reference to the map other than the task's own therefore also holds the task, so that
// the task, and the map with it, are destroyed only once every such reference is gone. (On XNU a map outlives its task.)
// Without this, a call holding a map converted from a task port (mach_vm_region from ps, for example) while the task's
// process died found its map destroyed under it.

void vm_map_reference(vm_map_t map) {
	if (map == VM_MAP_NULL) {
		return;
	}
	os_ref_retain(&map->map_refcnt);
	if (map->dtape_task) {
		task_reference(&map->dtape_task->xnu_task);
	}
};

void vm_map_deallocate(vm_map_t map) {
	// the generated Mach server stubs release every converted map, and a port that is not a task port converts to a null one
	if (map == VM_MAP_NULL) {
		return;
	}
	dtape_task_t* task = map->dtape_task;
	os_ref_release_live(&map->map_refcnt);
	if (task) {
		// the last reference to the task destroys it, and the map with it
		task_deallocate(&task->xnu_task);
	}
};

// TODO: zone-based allocations could be optimized to not just use malloc

zone_t zone_create(const char* name, vm_size_t size, zone_create_flags_t flags) {
	zone_t zone = malloc(sizeof(struct zone));
	if (!zone) {
		return ZONE_NULL;
	}
	zone->name = name;
	zone->size = size;
	return zone;
};

void zdestroy(zone_t zone) {
	free(zone);
};

void* zalloc(zone_or_view_t zone_or_view) {
	return malloc(zone_or_view.zov_zone->size);
};

void* zalloc_flags(zone_or_view_t zone_or_view, zalloc_flags_t flags) {
	void* ptr = zalloc(zone_or_view);
	if (!ptr) {
		return ptr;
	}

	if (flags & Z_ZERO) {
		memset(ptr, 0, zone_or_view.zov_zone->size);
	}

	return ptr;
};

void (zfree)(zone_or_view_t zone_or_view, void* elem) {
	free(elem);
};

void zone_id_require(zone_id_t zone_id, vm_size_t elem_size, void* addr) {
	dtape_stub_safe();
};

void zone_require(zone_t zone, void* addr) {
	dtape_stub_safe();
};

zone_t zinit(vm_size_t size, vm_size_t max, vm_size_t alloc, const char* name) {
	return zone_create(name, size, 0);
};

void (kheap_free)(kalloc_heap_t kheap, void* addr, vm_size_t size) {
	free(addr);
};

void (kheap_free_addr)(kalloc_heap_t kheap, void* addr) {
	kheap_free(kheap, addr, 0);
};

void (kfree)(void* addr, vm_size_t size) {
	free(addr);
};

struct kalloc_result kalloc_ext(kalloc_heap_t kheap, vm_size_t req_size, zalloc_flags_t flags, vm_allocation_site_t* site) {
	if (flags & Z_ZERO) {
		return (struct kalloc_result) { .addr = calloc(1, req_size), .size = req_size };
	} else {
		return (struct kalloc_result) { .addr = malloc(req_size), .size = req_size };
	}
};

const char* zone_heap_name(zone_t zone) {
	dtape_stub_safe();
	return "";
};

const char* zone_name(zone_t zone) {
	return zone->name;
};

void* zalloc_permanent(vm_size_t size, vm_offset_t align_mask) {
	size_t power_of_2 = (sizeof(long long) * 8) - __builtin_clzll(align_mask);
	void* memory = aligned_alloc(1 << power_of_2, size);
	if (!memory) {
		return memory;
	}

	memset(memory, 0, sizeof(size));
	return memory;
};

void vm_page_free_reserve(int pages) {
	dtape_stub_safe();
};

kern_return_t kernel_memory_allocate(vm_map_t map, vm_offset_t* addrp, vm_size_t size, vm_offset_t mask, kma_flags_t flags, vm_tag_t tag) {
	void* ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	if (ptr == MAP_FAILED) {
		return KERN_FAILURE;
	}

	*addrp = (vm_offset_t)ptr;
	return KERN_SUCCESS;
};

kern_return_t vm_deallocate(vm_map_t map, vm_offset_t start, vm_size_t size) {
	return munmap((void*)start, size) == 0;
};

kern_return_t vm_allocate_kernel(vm_map_t map, vm_offset_t* addr, vm_size_t size, int flags, vm_tag_t tag) {
	mach_vm_offset_t tmp;
	kern_return_t status = mach_vm_allocate_kernel(map, &tmp, size, flags, tag);
	if (status == KERN_SUCCESS) {
		*addr = tmp;
	}
	return status;
};

kern_return_t kmem_alloc(vm_map_t map, vm_offset_t* addrp, vm_size_t size, vm_tag_t tag) {
	return kernel_memory_allocate(map, addrp, size, 0, 0, tag);
};

void kmem_free(vm_map_t map, vm_offset_t addr, vm_size_t size) {
	vm_deallocate(map, addr, size);
};

kern_return_t copyoutmap(vm_map_t map, void* fromdata, vm_map_address_t toaddr, vm_size_t length) {
	if (map == kernel_map) {
		memmove((void*)toaddr, fromdata, length);
		return KERN_SUCCESS;
	} else {
		return dtape_hooks->task_write_memory(map->dtape_task->context, toaddr, fromdata, length) ? KERN_SUCCESS : KERN_FAILURE;
	}
};

kern_return_t copyinmap(vm_map_t map, vm_map_offset_t fromaddr, void* todata, vm_size_t length) {
	if (map == kernel_map) {
		memmove(todata, (const void*)fromaddr, length);
		return KERN_SUCCESS;
	} else {
		return dtape_hooks->task_read_memory(map->dtape_task->context, fromaddr, todata, length) ? KERN_SUCCESS : KERN_FAILURE;
	}
};

int (copyin)(const user_addr_t user_addr, void* kernel_addr, vm_size_t nbytes) {
	return (copyinmap(current_map(), user_addr, kernel_addr, nbytes) == KERN_SUCCESS) ? 0 : EFAULT;
};

/* explicit destination map (see memory.h). */
int dtape_copyout_on_map(vm_map_t map, const void* kernel_addr, user_addr_t user_addr, vm_size_t nbytes) {
	// it doesn't actually modify kernel_addr
	return (copyoutmap(map, (void*)kernel_addr, user_addr, nbytes) == KERN_SUCCESS) ? 0 : EFAULT;
};

int (copyout)(const void* kernel_addr, user_addr_t user_addr, vm_size_t nbytes) {
	return dtape_copyout_on_map(current_map(), kernel_addr, user_addr, nbytes);
};

#ifndef copyinmsg
int copyinmsg(const user_addr_t user_addr, char* kernel_addr, mach_msg_size_t nbytes) {
	return (copyin)(user_addr, kernel_addr, nbytes);
};
#endif

int dtape_copyoutmsg_on_map(vm_map_t map, const char* kernel_addr, user_addr_t user_addr, mach_msg_size_t nbytes) {
	return dtape_copyout_on_map(map, kernel_addr, user_addr, nbytes);
};

#ifndef copyoutmsg
int copyoutmsg(const char* kernel_addr, user_addr_t user_addr, mach_msg_size_t nbytes) {
	return dtape_copyoutmsg_on_map(current_map(), kernel_addr, user_addr, nbytes);
};
#endif

kern_return_t kmem_suballoc(vm_map_t parent, vm_offset_t* addr, vm_size_t size, boolean_t pageable, int flags, vm_map_kernel_flags_t vmk_flags, vm_tag_t tag, vm_map_t* new_map) {
	// this is enough to satisfy ipc_init
	dtape_stub();
	*new_map = parent;
	return KERN_SUCCESS;
};

boolean_t vm_kernel_map_is_kernel(vm_map_t map) {
	return map == kernel_map || map == ipc_kernel_map;
};

void vm_map_copy_discard(vm_map_copy_t copy) {
	if (copy == VM_MAP_COPY_NULL) {
		return;
	}
	if (copy->dtape_frozen_fd >= 0) {
		close(copy->dtape_frozen_fd);
	}
	free(copy);
};

kern_return_t vm_map_copyin_common(vm_map_t src_map, vm_map_address_t src_addr, vm_map_size_t len, boolean_t src_destroy, boolean_t src_volatile, vm_map_copy_t* copy_result, boolean_t use_maxprot) {
	// XNU only performs a kernel buffer copy when the data is sufficiently small;
	// however, we always perform a kernel buffer copy just to make it easier for ourselves

	// this code has been adapted from vm_map_copyin_kernel_buffer() in osfmk/vm/vm_map.c

	kern_return_t kr;

	// a size that wraps the allocation below (sizeof + len), or a range that wraps the address space: the size comes from
	// the caller (mach_vm_read_overwrite and mach_vm_read_list take 64-bit ones), and the copy into a wrapped allocation
	// would overrun it
	if (len > SIZE_MAX - sizeof(struct vm_map_copy) || src_addr + len < src_addr) {
		return KERN_INVALID_ARGUMENT;
	}

	// x86Sim: a large copy from a task (lsd sends its 8 MB LaunchServices store to every client this way) goes into a
	// frozen memfd, deduplicated by contents, that the receiver maps MAP_PRIVATE (copy-on-write): receivers share pages.
	if (len >= 0x100000 && src_map != kernel_map && x86sim_frozen_enabled()) {
		int fd = x86sim_frozen_match(src_map, src_addr, len);
		void* buf = (fd < 0) ? mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
		if (buf != MAP_FAILED) {
			if (copyinmap(src_map, src_addr, buf, (vm_size_t)len) == KERN_SUCCESS) {
				fd = x86sim_frozen_fd(buf, len);
			}
			munmap(buf, len);
		}
		vm_map_copy_t copy = (fd >= 0) ? malloc(sizeof(struct vm_map_copy)) : NULL;
		if (copy) {
			copy->type = VM_MAP_COPY_KERNEL_BUFFER;
			copy->size = len;
			copy->offset = 0;
			copy->cpy_kdata = NULL;
			copy->dtape_frozen_fd = fd;
			if (src_destroy) {
				vm_map_remove(src_map, vm_map_trunc_page(src_addr, VM_MAP_PAGE_MASK(src_map)), vm_map_round_page(src_addr + len, VM_MAP_PAGE_MASK(src_map)), 0);
			}
			*copy_result = copy;
			return KERN_SUCCESS;
		}
		if (fd >= 0) {
			close(fd);
		}
	}

	vm_map_copy_t copy = malloc(sizeof(struct vm_map_copy) + len);
	if (copy == NULL) {
		return KERN_RESOURCE_SHORTAGE;
	}

	copy->type = VM_MAP_COPY_KERNEL_BUFFER;
	copy->size = len;
	copy->offset = 0;
	copy->cpy_kdata = copy->dtape_copy_data;
	copy->dtape_frozen_fd = -1;

	kr = copyinmap(src_map, src_addr, copy->cpy_kdata, (vm_size_t)len);
	if (kr != KERN_SUCCESS) {
		free(copy);
		// as vm_map_copyin_kernel_buffer() does: a source that cannot be read is an invalid address. macOS 26.7.3 and
		// 10.14.4 answer KERN_INVALID_ADDRESS from mach_vm_read_overwrite() for page zero and for an address
		// with bit 60 set (a Swift async frame pointer). Crash reporters walking a stack end the walk on it;
		// any other error makes them give up the whole report.
		return KERN_INVALID_ADDRESS;
	}

	if (src_destroy) {
		vm_map_remove(src_map, vm_map_trunc_page(src_addr, VM_MAP_PAGE_MASK(src_map)), vm_map_round_page(src_addr + len, VM_MAP_PAGE_MASK(src_map)), 0);
	}

	*copy_result = copy;
	return KERN_SUCCESS;
};

// x86Sim: copyout of a frozen-memfd copy: a MAP_PRIVATE mapping of the memfd at a new address, or over a page-aligned
// range of private anonymous memory (vm_copy/overwrite); anything else gets the bytes written as before.
static kern_return_t x86sim_copyout_frozen(vm_map_t map, vm_map_address_t* addr, vm_map_copy_t copy, vm_map_size_t copy_size, boolean_t overwrite) {
	int fd = copy->dtape_frozen_fd;
	size_t pages = dtape_byte_count_to_page_count_round_up(copy_size);
	size_t rounded = (copy_size + 0xfff) & ~0xfffull;
	if (map == kernel_map) {
		void* p = mmap(overwrite ? (void*)*addr : NULL, rounded, PROT_READ | PROT_WRITE, MAP_PRIVATE | (overwrite ? 0x10 /* MAP_FIXED */ : 0), fd, 0);
		if (p == MAP_FAILED) {
			return KERN_RESOURCE_SHORTAGE;
		}
		*addr = (uintptr_t)p;
		return KERN_SUCCESS;
	}
	if (!overwrite) {
		uintptr_t a = dtape_hooks->task_map_file(map->dtape_task->context, fd, pages, PROT_READ | PROT_WRITE, 0, 0, dtape_memory_flag_private);
		if (!a) {
			return KERN_RESOURCE_SHORTAGE;
		}
		*addr = a;
		return KERN_SUCCESS;
	}
	dtape_memory_region_info_t info;
	if (!(*addr & 0xfff) && !(copy_size & 0xfff) && dtape_hooks->task_get_memory_region_info(map->dtape_task->context, *addr, &info) &&
		!info.shared && info.inode == 0 && info.start_address + (info.page_count << map->dtape_page_shift) >= *addr + copy_size) {
		int prot = 0;
		if (info.protection & dtape_memory_protection_read) prot |= PROT_READ;
		if (info.protection & dtape_memory_protection_write) prot |= PROT_WRITE;
		if (info.protection & dtape_memory_protection_execute) prot |= PROT_EXEC;
		if (dtape_hooks->task_map_file(map->dtape_task->context, fd, pages, prot, *addr, 0, dtape_memory_flag_fixed | dtape_memory_flag_overwrite | dtape_memory_flag_private) == *addr) {
			return KERN_SUCCESS;
		}
	}
	const void* src = mmap(NULL, rounded, PROT_READ, MAP_SHARED, fd, 0);
	if (src == MAP_FAILED) {
		return KERN_RESOURCE_SHORTAGE;
	}
	kern_return_t kr = copyoutmap(map, (void*)src, *addr, (vm_size_t)copy_size);
	munmap((void*)src, rounded);
	return kr;
};

static kern_return_t vm_map_copyout_kernel_buffer(vm_map_t map, vm_map_address_t* addr, vm_map_copy_t copy, vm_map_size_t copy_size, boolean_t overwrite, boolean_t consume_on_success) {
	kern_return_t kr = KERN_SUCCESS;

	if (copy->dtape_frozen_fd >= 0) {
		kr = x86sim_copyout_frozen(map, addr, copy, copy_size, overwrite);
		if (kr == KERN_SUCCESS && consume_on_success) {
			close(copy->dtape_frozen_fd);
			free(copy);
		}
		return kr;
	}

	if (!overwrite) {
		// we need to allocate memory for this copy

		if (map == kernel_map) {
			*addr = (uintptr_t)mmap(NULL, copy_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (*addr == (uintptr_t)MAP_FAILED) {
				return KERN_RESOURCE_SHORTAGE;
			}
		} else {
			// a message being received may have had its region mapped already (see dtape_kmsg_reserve_out_of_line())
			*addr = dtape_thread_take_reserved_region(copy);
			if (*addr == 0) {
				*addr = dtape_hooks->task_allocate_pages(map->dtape_task->context, dtape_byte_count_to_page_count_round_up(copy_size), PROT_READ | PROT_WRITE, 0, 0);
			}
			if (*addr == 0) {
				return KERN_RESOURCE_SHORTAGE;
			}
		}
	}

	if (copyoutmap(map, copy->cpy_kdata, *addr, (vm_size_t)copy_size)) {
		kr = KERN_INVALID_ADDRESS;
	}

	if (kr != KERN_SUCCESS) {
		if (!overwrite) {
			// clean up the space we allocate earlier
			vm_map_remove(map, vm_map_trunc_page(*addr, VM_MAP_PAGE_MASK(map)), vm_map_round_page((*addr + vm_map_round_page(copy_size, VM_MAP_PAGE_MASK(map))), VM_MAP_PAGE_MASK(map)), 0);
			*addr = 0;
		}
	} else {
		// copy was successful
		if (consume_on_success) {
			free(copy);
		}
	}

	return kr;
};

kern_return_t vm_map_copy_overwrite(vm_map_t dst_map, vm_map_offset_t dst_addr, vm_map_copy_t copy, vm_map_size_t copy_size, boolean_t interruptible) {
	if (copy == VM_MAP_COPY_NULL) {
		return KERN_SUCCESS;
	}

	return vm_map_copyout_kernel_buffer(dst_map, &dst_addr, copy, copy->size, TRUE, TRUE);
};

kern_return_t vm_map_copyout_size(vm_map_t dst_map, vm_map_address_t* dst_addr, vm_map_copy_t copy, vm_map_size_t copy_size) {
	if (copy == VM_MAP_COPY_NULL) {
		*dst_addr = 0;
		return KERN_SUCCESS;
	}

	if (copy->size != copy_size) {
		*dst_addr = 0;
		return KERN_FAILURE;
	}

	return vm_map_copyout_kernel_buffer(dst_map, dst_addr, copy, copy_size, FALSE, TRUE);
};

kern_return_t vm_map_copyout(vm_map_t dst_map, vm_map_address_t* dst_addr, vm_map_copy_t copy) {
	return vm_map_copyout_size(dst_map, dst_addr, copy, copy ? copy->size : 0);
};

boolean_t vm_map_copy_validate_size(vm_map_t dst_map, vm_map_copy_t copy, vm_map_size_t* size) {
	if (copy == VM_MAP_COPY_NULL) {
		return FALSE;
	}
	return *size == copy->size;
};

kern_return_t vm_map_remove(vm_map_t map, vm_map_offset_t start, vm_map_offset_t end, boolean_t flags) {
	if (map == kernel_map) {
		if (munmap((void*)start, end - start) < 0) {
			return KERN_FAILURE;
		}
		return KERN_SUCCESS;
	} else {
		if (dtape_hooks->task_free_pages(map->dtape_task->context, start, dtape_byte_count_to_page_count_round_down(end - start)) < 0) {
			return KERN_FAILURE;
		}
		return KERN_SUCCESS;
	}
};

kern_return_t mach_vm_allocate_kernel(vm_map_t map, mach_vm_offset_t* addr, mach_vm_size_t size, int flags, vm_tag_t tag) {
	if (map == kernel_map) {
		vm_offset_t tmp;
		kern_return_t kr = kernel_memory_allocate(map, &tmp, size, VM_MAP_PAGE_MASK(map), flags, tag);
		if (kr == KERN_SUCCESS) {
			*addr = tmp;
		}
		return kr;
	} else {
		// mach_vm_allocate_kernel allocates with default protection
		uintptr_t tmp = dtape_hooks->task_allocate_pages(map->dtape_task->context, dtape_byte_count_to_page_count_round_up(size), PROT_READ | PROT_WRITE, 0, 0);
		if (tmp == 0) {
			return KERN_RESOURCE_SHORTAGE;
		}
		*addr = tmp;
		return KERN_SUCCESS;
	}
};

/*
 * x86Sim: Mach memory entries backed by memfds (shared memory between processes).
 *
 * A named entry holds a dtape_map_shared_descriptor (the memfd) plus an offset/size
 * into it. MAP_MEM_NAMED_CREATE makes a fresh memfd; an entry for an existing range
 * converts that range of the task to a shared mapping of a memfd first (as the
 * shared mach_vm_remap does); a parent entry yields a sub-range of it.
 * mach_vm_map_external maps the memfd into the target task.
 */
#define DT_MAP_MEM_ONLY          0x010000
// x86Sim: memory-entry counters for darlingserver's opt-in rpcstats (call.cpp; slots 400 + n)
extern void x86sim_rpcstat_slot(unsigned slot);
extern void x86sim_rpcstat_add(unsigned slot, unsigned long n);
#define X86SIM_MSTAT(n) x86sim_rpcstat_slot(400 + (n))
#define DT_MAP_MEM_NAMED_CREATE  0x020000
#define DT_MAP_MEM_USE_DATA_ADDR 0x100000
// the VM_PROT_* bits of the protection of a region as the task's memory hooks report it
static vm_prot_t dtape_prot_from_region(int protection) {
	vm_prot_t prot = VM_PROT_NONE;
	if (protection & dtape_memory_protection_read) {
		prot |= VM_PROT_READ;
	}
	if (protection & dtape_memory_protection_write) {
		prot |= VM_PROT_WRITE;
	}
	if (protection & dtape_memory_protection_execute) {
		prot |= VM_PROT_EXECUTE;
	}
	return prot;
};


// x86Sim: whether [start, start + size) of the task holds the same bytes as the memfd at byte_offset
static bool dtape_region_matches_memfd(vm_map_t map, uintptr_t start, size_t size, int memfd, uint64_t byte_offset) {
	static __thread char* buf;
	const size_t chunk = 256 * 1024;
	if (!buf && !(buf = malloc(chunk))) {
		return false;
	}
	uint64_t map_start = byte_offset & ~4095ULL;
	size_t lead = byte_offset - map_start;
	char* src = mmap(NULL, size + lead, PROT_READ, MAP_SHARED, memfd, map_start);
	if (src == MAP_FAILED) {
		return false;
	}
	bool same = true;
	X86SIM_MSTAT(13);
	for (size_t done = 0; done < size && same; done += chunk) {
		size_t n = size - done < chunk ? size - done : chunk;
		if (copyinmap(map, start + done, buf, n) != KERN_SUCCESS || memcmp(buf, src + lead + done, n) != 0) {
			same = false;
		}
	}
	munmap(src, size + lead);
	return same;
};

static kern_return_t dtape_share_region(vm_map_t map, uintptr_t start, size_t size, dtape_map_shared_descriptor_t** out_descriptor, uint64_t* out_byte_offset, vm_prot_t* out_prot);

static vm_named_entry_t dtape_named_entry_for_port(ipc_port_t port) {
	if (!IP_VALID(port) || ip_kotype(port) != IKOT_NAMED_ENTRY) {
		return NULL;
	}
	vm_named_entry_t entry = (vm_named_entry_t) ip_get_kobject(port);
	return entry && entry->dtape_descriptor ? entry : NULL;
};

static kern_return_t dtape_named_entry_create(dtape_map_shared_descriptor_t* descriptor, uint64_t offset, uint64_t size, uint64_t data_offset, vm_prot_t prot, ipc_port_t* out_port) {
	vm_named_entry_t entry = kalloc(sizeof(*entry));
	if (!entry) {
		return KERN_RESOURCE_SHORTAGE;
	}
	bzero(entry, sizeof(*entry));
	named_entry_lock_init(entry);
	entry->offset = offset;
	entry->size = size;
	entry->data_offset = data_offset;
	entry->protection = prot;
	entry->ref_count = 1;
	entry->internal = TRUE;
	dtape_map_shared_descriptor_retain(descriptor);
	entry->dtape_descriptor = descriptor;
	*out_port = ipc_kobject_alloc_port((ipc_kobject_t)entry, IKOT_NAMED_ENTRY, IPC_KOBJECT_ALLOC_MAKE_SEND | IPC_KOBJECT_ALLOC_NSREQUEST);
	return KERN_SUCCESS;
};

static kern_return_t x86sim_make_memory_entry(vm_map_t target_map, memory_object_size_t* size, memory_object_offset_t offset, vm_prot_t permission, ipc_port_t* object_handle, ipc_port_t parent_entry);
static uint64_t x86sim_mstat_us(void);
kern_return_t _mach_make_memory_entry(vm_map_t target_map, memory_object_size_t* size, memory_object_offset_t offset, vm_prot_t permission, ipc_port_t* object_handle, ipc_port_t parent_entry) {
	uint64_t t0 = x86sim_mstat_us();
	kern_return_t kr = x86sim_make_memory_entry(target_map, size, offset, permission, object_handle, parent_entry);
	x86sim_rpcstat_add(420, x86sim_mstat_us() - t0);
	return kr;
};
static kern_return_t x86sim_make_memory_entry(vm_map_t target_map, memory_object_size_t* size, memory_object_offset_t offset, vm_prot_t permission, ipc_port_t* object_handle, ipc_port_t parent_entry) {
	vm_prot_t prot = permission & VM_PROT_ALL;
	dtape_map_shared_descriptor_t* descriptor = NULL;
	uint64_t entry_offset = 0, data_offset = 0, entry_size;
	vm_named_entry_t parent = dtape_named_entry_for_port(parent_entry);
	kern_return_t kr;

	if (permission & DT_MAP_MEM_ONLY) {
		// only changes the cache mode of an existing entry: nothing to do here
		return parent ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
	}

	X86SIM_MSTAT(parent ? 2 : (permission & DT_MAP_MEM_NAMED_CREATE) ? 1 : 0);
	if (parent) {
		// x86Sim (Align 1): as XNU's mach_make_memory_entry_from_parent_entry (osfmk/vm/vm_memory_entry.c): with
		// MAP_MEM_USE_DATA_ADDR the offset is relative to the parent's data address, i.e. parent->data_offset is added
		// first (a sub-entry of an entry whose data starts mid-page pointed that many bytes too early: the Safari 1
		// class of bug), and the bound is the page-rounded end against the parent's size.
		if (permission & DT_MAP_MEM_USE_DATA_ADDR) {
			offset += parent->data_offset;
		}
		uint64_t start = mach_vm_trunc_page(offset);
		if (mach_vm_round_page(offset + *size) > parent->size || offset + *size < offset) {
			return KERN_INVALID_ARGUMENT;
		}
		descriptor = parent->dtape_descriptor;
		dtape_map_shared_descriptor_retain(descriptor);
		entry_offset = parent->offset + start;
		data_offset = (permission & DT_MAP_MEM_USE_DATA_ADDR) ? offset - start : 0;
		entry_size = mach_vm_round_page(offset + *size) - start;
		prot &= parent->protection;
	} else if (permission & DT_MAP_MEM_NAMED_CREATE) {
		entry_size = mach_vm_round_page(*size);
		int memfd = x86sim_memfd("darling-memory-entry", entry_size);
		if (memfd < 0) {
			return KERN_RESOURCE_SHORTAGE;
		}
		descriptor = dtape_map_shared_descriptor_create(memfd, entry_size);
		if (!descriptor) {
			close(memfd);
			return KERN_RESOURCE_SHORTAGE;
		}
	} else {
		// an existing range of target_map, starting at `offset`
		uintptr_t start = mach_vm_trunc_page(offset);
		uintptr_t end = mach_vm_round_page(offset + *size);
		uint64_t byte_offset = 0;
		vm_prot_t region_prot = VM_PROT_NONE;

		kr = dtape_share_region(target_map, start, end - start, &descriptor, &byte_offset, &region_prot);
		if (kr != KERN_SUCCESS) {
			return kr;
		}
		entry_offset = byte_offset;
		entry_size = end - start;
		data_offset = (permission & DT_MAP_MEM_USE_DATA_ADDR) ? offset - start : 0;
		prot &= region_prot | VM_PROT_READ;
	}

	kr = dtape_named_entry_create(descriptor, entry_offset, entry_size, data_offset, prot, object_handle);
	dtape_map_shared_descriptor_release(descriptor);
	if (kr == KERN_SUCCESS) {
		// XNU: user_entry->size - user_entry->data_offset (from the data address to the end of its last page)
		*size = entry_size - data_offset;
	}
	return kr;
};

kern_return_t dtape_thread_reserve_region(vm_map_t map, const void* key, vm_size_t size) {
	dtape_thread_t* thread = dtape_thread_for_xnu_thread(current_thread());
	if (!thread || map == kernel_map) {
		return KERN_INVALID_ARGUMENT;
	}

	for (size_t i = 0; i < thread->reserved_region_count; ++i) {
		if (thread->reserved_regions[i].key == key && thread->reserved_regions[i].size == size) {
			// reserved by an earlier attempt to receive the same message
			return KERN_SUCCESS;
		}
	}

	struct dtape_reserved_region* regions = realloc(thread->reserved_regions, (thread->reserved_region_count + 1) * sizeof(*regions));
	if (!regions) {
		return KERN_RESOURCE_SHORTAGE;
	}
	thread->reserved_regions = regions;

	// an earlier attempt to receive this message may have been interrupted while the memory was being mapped.
	// the client still mapped it; take that memory, so that every attempt gets further even if each one is interrupted
	size_t page_count = dtape_byte_count_to_page_count_round_up(size);
	uintptr_t address = 0;
	if (map->dtape_task == dtape_task_for_thread(thread)) {
		address = dtape_hooks->current_thread_take_stale_mapping(page_count * sysconf(_SC_PAGESIZE));
	}
	if (address == 0) {
		address = dtape_hooks->task_allocate_pages(map->dtape_task->context, page_count, PROT_READ | PROT_WRITE, 0, 0);
	}
	if (address == 0) {
		return KERN_RESOURCE_SHORTAGE;
	}

	regions[thread->reserved_region_count].key = key;
	regions[thread->reserved_region_count].address = address;
	regions[thread->reserved_region_count].size = size;
	++thread->reserved_region_count;
	return KERN_SUCCESS;
};

uintptr_t dtape_thread_take_reserved_region(const void* key) {
	dtape_thread_t* thread = dtape_thread_for_xnu_thread(current_thread());
	if (!thread) {
		return 0;
	}

	for (size_t i = 0; i < thread->reserved_region_count; ++i) {
		if (thread->reserved_regions[i].key == key) {
			uintptr_t address = thread->reserved_regions[i].address;
			thread->reserved_regions[i] = thread->reserved_regions[--thread->reserved_region_count];
			return address;
		}
	}
	return 0;
};

void dtape_thread_release_reserved_regions(dtape_thread_t* thread, vm_map_t map) {
	if (map) {
		for (size_t i = 0; i < thread->reserved_region_count; ++i) {
			uintptr_t address = thread->reserved_regions[i].address;
			vm_map_remove(map, address, vm_map_round_page(address + thread->reserved_regions[i].size, VM_MAP_PAGE_MASK(map)), 0);
		}
	}
	free(thread->reserved_regions);
	thread->reserved_regions = NULL;
	thread->reserved_region_count = 0;
};

void dtape_thread_release_kept_descriptor(dtape_thread_t* thread) {
	dtape_map_shared_descriptor_t* descriptor = thread->kept_descriptor;
	thread->kept_descriptor = NULL;
	if (descriptor) {
		dtape_map_shared_descriptor_release(descriptor);
	}
};

// x86Sim: these three were unsafe stubs that aborted darlingserver (and so every process); WebKit's WebContent process
// calls mach_memory_entry_ownership() for its shared memory (WebCore SharedMemory::setOwnershipOfMemory()).
static bool x86sim_is_named_entry(ipc_port_t entry_port) {
	return IP_VALID(entry_port) && ip_kotype(entry_port) == IKOT_NAMED_ENTRY;
};

kern_return_t mach_memory_entry_access_tracking(ipc_port_t entry_port, int* access_tracking, uint32_t* access_tracking_reads, uint32_t* access_tracking_writes) {
	// as XNU built without VM_OBJECT_ACCESS_TRACKING (release kernels)
	if (!x86sim_is_named_entry(entry_port)) {
		return KERN_INVALID_ARGUMENT;
	}
	return KERN_NOT_SUPPORTED;
};

#ifndef VM_LEDGER_TAG_UNCHANGED
#define VM_LEDGER_TAG_UNCHANGED ((int)-1) // newer SDKs; this tree's imported headers lack it
#endif

kern_return_t mach_memory_entry_ownership(ipc_port_t entry_port, task_t owner, int ledger_tag, int ledger_flags) {
	// XNU moves the object's pages to `owner`'s ledger (footprint accounting). There are no ledgers here: validate as
	// XNU does and succeed.
	if (ledger_flags & ~VM_LEDGER_FLAGS) {
		return KERN_INVALID_ARGUMENT;
	}
	if (!x86sim_is_named_entry(entry_port)) {
		return KERN_INVALID_ARGUMENT;
	}
	// VM_LEDGER_TAG_UNCHANGED (-1, defined in the public <mach/vm_statistics.h> of newer SDKs) keeps the tag and
	// changes only the owner. MetadataUtilities' owned allocations (Spotlight's PlistBytes, searchd) pass it.
	if (ledger_tag != VM_LEDGER_TAG_NONE && ledger_tag != VM_LEDGER_TAG_UNCHANGED && (ledger_tag < 0 || ledger_tag > VM_LEDGER_TAG_MAX)) {
		return KERN_INVALID_ARGUMENT;
	}
	return KERN_SUCCESS;
};

kern_return_t mach_memory_entry_purgable_control(ipc_port_t entry_port, vm_purgable_t control, int* state) {
	// nothing is ever purged here: an entry behaves as purgable memory the system never emptied (nonvolatile)
	if (!x86sim_is_named_entry(entry_port) || !state) {
		return KERN_INVALID_ARGUMENT;
	}
	if (control != VM_PURGABLE_SET_STATE && control != VM_PURGABLE_GET_STATE && control != VM_PURGABLE_SET_STATE_FROM_KERNEL) {
		return KERN_INVALID_ARGUMENT;
	}
	*state = VM_PURGABLE_NONVOLATILE;
	return KERN_SUCCESS;
};

kern_return_t mach_memory_info(host_priv_t host, mach_zone_name_array_t* namesp, mach_msg_type_number_t* namesCntp, mach_zone_info_array_t* infop, mach_msg_type_number_t* infoCntp, mach_memory_info_array_t* memoryInfop, mach_msg_type_number_t* memoryInfoCntp) {
	// guest-reachable through MIG.
	// No zone allocator here; XNU answers this way when its zone info is unavailable to the caller.
	if (host == HOST_NULL) {
		return KERN_INVALID_HOST;
	}
	return KERN_FAILURE;
};

kern_return_t mach_memory_object_memory_entry(host_t host, boolean_t internal, vm_size_t size, vm_prot_t permission, memory_object_t pager, ipc_port_t* entry_handle) {
	// guest-reachable through MIG.
	// There are no pagers (convert_port_to_memory_object() gives none); mach_make_memory_entry_64() makes entries.
	if (host == HOST_NULL) {
		return KERN_INVALID_HOST;
	}
	if (pager != MEMORY_OBJECT_NULL || !internal) {
		return KERN_INVALID_ARGUMENT;
	}
	dtape_stub_safe("anonymous entry without a map");
	return KERN_NOT_SUPPORTED;
};

kern_return_t mach_memory_object_memory_entry_64(host_t host, boolean_t internal, vm_object_offset_t size, vm_prot_t permission, memory_object_t pager, ipc_port_t* entry_handle) {
	// guest-reachable through MIG.
	// There are no pagers (convert_port_to_memory_object() gives none); mach_make_memory_entry_64() makes entries.
	if (host == HOST_NULL) {
		return KERN_INVALID_HOST;
	}
	if (pager != MEMORY_OBJECT_NULL || !internal) {
		return KERN_INVALID_ARGUMENT;
	}
	dtape_stub_safe("anonymous entry without a map");
	return KERN_NOT_SUPPORTED;
};

void pmap_require(pmap_t pmap) {
	dtape_stub_safe();
};

kern_return_t vm_allocate_cpm(host_priv_t host_priv, vm_map_t map, vm_address_t* addr, vm_size_t size, int flags) {
	// guest-reachable through MIG.
	// XNU builds without VM_CPM answer KERN_FAILURE.
	return KERN_FAILURE;
};

kern_return_t vm32_mapped_pages_info(vm_map_t map, page_address_array_t* pages, mach_msg_type_number_t* pages_count) {
	// guest-reachable through MIG.
	// XNU without MACH_VM_DEBUG.
	return KERN_FAILURE;
};

kern_return_t vm32_region_info(vm_map_t map, vm32_offset_t address, vm_info_region_t* regionp, vm_info_object_array_t* objectsp, mach_msg_type_number_t* objectsCntp) {
	// guest-reachable through MIG.
	// XNU without MACH_VM_DEBUG.
	return KERN_FAILURE;
};

kern_return_t vm32_region_info_64(vm_map_t map, vm32_offset_t address, vm_info_region_64_t* regionp, vm_info_object_array_t* objectsp, mach_msg_type_number_t* objectsCntp) {
	// guest-reachable through MIG.
	// XNU without MACH_VM_DEBUG.
	return KERN_FAILURE;
};

memory_object_t convert_port_to_memory_object(mach_port_t port) {
	// called by the mach_memory_object_memory_entry(_64) MIG routines for their pager argument.
	// There are no memory object (pager) ports here.
	return MEMORY_OBJECT_NULL;
};

kern_return_t mach_vm_behavior_set(vm_map_t map, mach_vm_offset_t start, mach_vm_size_t size, vm_behavior_t new_behavior) {
	// guest-reachable through MIG.
	// The hints are only advice (Linux pages them as it likes); accepted after XNU's argument checks.
	if (map == VM_MAP_NULL || start + size < start) {
		return KERN_INVALID_ARGUMENT;
	}
	if (size == 0) {
		return KERN_SUCCESS;
	}
	switch (new_behavior) {
		case VM_BEHAVIOR_DEFAULT: case VM_BEHAVIOR_RANDOM: case VM_BEHAVIOR_SEQUENTIAL: case VM_BEHAVIOR_RSEQNTL:
		case VM_BEHAVIOR_ZERO_WIRED_PAGES: case VM_BEHAVIOR_WILLNEED: case VM_BEHAVIOR_DONTNEED: case VM_BEHAVIOR_FREE:
		case VM_BEHAVIOR_REUSABLE: case VM_BEHAVIOR_REUSE: case VM_BEHAVIOR_CAN_REUSE: case VM_BEHAVIOR_PAGEOUT:
			return KERN_SUCCESS;
		default:
			return KERN_INVALID_ARGUMENT;
	}
};

kern_return_t mach_vm_inherit(vm_map_t map, mach_vm_offset_t start, mach_vm_size_t size, vm_inherit_t new_inheritance) {
	// x86Sim: guest-reachable through MIG; was dtape_stub_unsafe (a guest call aborted darlingserver and every process).
	// Inheritance is not tracked (a Darling fork is a Linux fork: private mappings are copied, shared ones shared);
	// the call succeeds after XNU's argument checks.
	if (map == VM_MAP_NULL || start + size < start || new_inheritance > VM_INHERIT_LAST_VALID) {
		return KERN_INVALID_ARGUMENT;
	}
	return KERN_SUCCESS;
};

kern_return_t mach_vm_machine_attribute(vm_map_t map, mach_vm_address_t addr, mach_vm_size_t size, vm_machine_attribute_t attribute, vm_machine_attribute_val_t* value) {
	// x86Sim: guest-reachable through MIG; was dtape_stub_unsafe (a guest call aborted darlingserver and every process).
	// x86 keeps caches coherent: XNU's pmap_attribute() on Intel answers KERN_INVALID_ARGUMENT for everything but
	// MATTR_CACHE, which needs no work.
	if (map == VM_MAP_NULL || addr + size < addr) {
		return KERN_INVALID_ADDRESS;
	}
	if (attribute == MATTR_CACHE) {
		return KERN_SUCCESS;
	}
	return KERN_INVALID_ARGUMENT;
};

// x86Sim: make [start, start + size) of `map` a shared mapping of a memfd (or find
// the one it already is) and return it with the byte offset of `start` in it
// x86Sim (Idle 1): copies [start, start + size) of `map` into the new memfd `fd` (`size` long, all holes), writing
// only the pages that are not all zero: a hole reads as zeros, so the contents are the same, but the memfd gets no
// page for them. The whole range used to be copied through a mapping of the memfd, so every untouched page of the
// region (zero, no memory in the process) became a page of shmem: on an idle Vision Pro ~390 of the 710 MB of memory
// entries were zero pages (backboardd's 255 MB entry: 192 MB of zeros), charged to the device and in no one's PSS.
static bool x86sim_zero_page(const uint8_t* p, size_t len) {
	const uint64_t* w = (const uint64_t*)p;
	for (size_t k = 0; k < len / 8; k++) {
		if (w[k]) {
			return false;
		}
	}
	for (size_t k = len & ~(size_t)7; k < len; k++) {
		if (p[k]) {
			return false;
		}
	}
	return true;
};
// Of the task's own memory (`region`: private and anonymous) only the pages that were ever used are read. Reading an untouched one
// makes the kernel put a zero page there: 131,000 page faults for each of the 512 MB regions that JavaScriptCore reserves for its
// code and maps a second time (three of them when Safari starts), a third of a second each with every other call waiting.
static kern_return_t x86sim_fill_memfd(vm_map_t map, uintptr_t start, int fd, uint64_t fd_offset, size_t size, const dtape_memory_region_info_t* region) {
	enum { chunk = 256 << 10, page = 4096 };
	// (writable: the kernel's own mappings, such as the vdso, look the same otherwise)
	const bool own = !region->shared && region->inode == 0 && (region->protection & dtape_memory_protection_write);
	size_t used_end = own ? 0 : size;
	uint8_t* buf = malloc(chunk);
	if (!buf) {
		return KERN_RESOURCE_SHORTAGE;
	}
	kern_return_t kr = KERN_SUCCESS;
	for (size_t done = 0, n; done < size && kr == KERN_SUCCESS; done += n) {
		if (done >= used_end) {
			uintptr_t from, to;
			if (!dtape_hooks->task_find_used_memory(map->dtape_task->context, start + done, start + size, &from, &to)) {
				from = start + done;
				to = start + size;
			}
			done = from - start;
			used_end = to - start;
			if (done >= size) {
				break;
			}
		}
		n = used_end - done < chunk ? used_end - done : chunk;
		kr = copyinmap(map, start + done, buf, n);
		size_t i = 0;
		while (i < n && kr == KERN_SUCCESS) {
			size_t len = n - i < page ? n - i : page;
			if (x86sim_zero_page(buf + i, len)) {   // left a hole
				i += len;
				continue;
			}
			size_t j = i + len;   // the run of pages up to the next all-zero one, in one write
			while (j < n) {
				size_t l2 = n - j < page ? n - j : page;
				if (x86sim_zero_page(buf + j, l2)) {
					break;
				}
				j += l2;
			}
			while (i < j) {
				long r = pwrite(fd, buf + i, j - i, (off_t)(fd_offset + done + i));
				if (r <= 0) {
					kr = KERN_RESOURCE_SHORTAGE;
					break;
				}
				i += (size_t)r;
			}
		}
	}
	free(buf);
	return kr;
};

// x86Sim: a range made of several host mappings. A guest page is 16K and a host page 4K, so the 16K unit a guest asks
// for can hold the end of one mapping and the start of another: dyld_sim maps images at 4K-aligned addresses in the
// host range, next to the process's own memory. The whole unit used to be copied into the memfd and mapped over the
// range with the protection of its first page, so the 4K pages of the next image were replaced too: a launching
// app's libsimshim header turned r-- (no longer executable), and an accessibility bundle that dyld_sim was mapping at
// that moment lost its header (unreadable, or the pages from before the map): #231's faults in dyld_sim's loader scan.
// On XNU each page of the range belongs to a single object, and making a memory entry never changes the mappings of
// any other. Here, each piece is copied into the memfd at its offset (holes stay zero); only private anonymous pieces
// (the process's own memory, which the entry is meant to share) are mapped over by the memfd, each with its own
// protection. Mappings of files and of other memfds keep their pages. The entry holds a copy of a file's; a piece of
// another memfd is recorded in desc->pieces, and a mapping of the entry maps that memfd there (x86sim_map_pieces), so
// it shares those pages as on XNU (#439: libchannel's ring, whose data pages are remapped onto a mirror, handed out
// as one entry: the receiver read a stale copy of the data pages and closed the channel).
// *out_remapped says whether any piece now maps the memfd.
static kern_return_t x86sim_share_pieces(vm_map_t map, uintptr_t start, size_t size, dtape_map_shared_descriptor_t* desc, bool snapshot, bool* out_remapped) {
	void* ctx = map->dtape_task->context;
	int memfd = desc->memfd;
	uintptr_t end = start + size;
	uintptr_t at = start;
	*out_remapped = false;
	while (at < end) {
		dtape_memory_region_info_t ri;
		if (!dtape_hooks->task_get_memory_region_info(ctx, at, &ri) || ri.start_address > at) {
			uintptr_t next = dtape_hooks->task_get_next_region(ctx, at);   // a hole: its pages stay zero in the memfd
			if (next <= at || next >= end) {
				break;
			}
			at = next;
			continue;
		}
		uintptr_t piece_end = ri.start_address + (ri.page_count << map->dtape_page_shift);
		if (piece_end <= at) {
			return KERN_FAILURE;
		}
		if (piece_end > end) {
			piece_end = end;
		}
		if (!(ri.protection & dtape_memory_protection_read)) {
			at = piece_end;   // a guard (PROT_NONE): nothing to copy, and it stays as it is
			continue;
		}
		kern_return_t kr = x86sim_fill_memfd(map, at, memfd, at - start, piece_end - at, &ri);
		if (kr != KERN_SUCCESS) {
			return kr;
		}
		X86SIM_MSTAT(16);
		dtape_map_shared_descriptor_t* other = ri.shared ? dtape_map_shared_descriptor_find_inode(ri.inode) : NULL;
		if (other) {
			struct x86sim_entry_piece* p = realloc(desc->pieces, (desc->piece_count + 1) * sizeof(*p));
			if (!p) {
				dtape_map_shared_descriptor_release(other);
				return KERN_RESOURCE_SHORTAGE;
			}
			desc->pieces = p;
			p[desc->piece_count++] = (struct x86sim_entry_piece){ at - start, piece_end - at, ri.map_offset + (at - ri.start_address), other };
		}
		if (!snapshot && !ri.shared && ri.inode == 0) {
			// still the same mapping after the copy (another thread may have mapped something over it meanwhile)
			dtape_memory_region_info_t now;
			if (dtape_hooks->task_get_memory_region_info(ctx, at, &now) && now.start_address == ri.start_address &&
				now.page_count == ri.page_count && !now.shared && now.inode == 0 && now.protection == ri.protection) {
				int prot = 0;
				if (ri.protection & dtape_memory_protection_read) prot |= PROT_READ;
				if (ri.protection & dtape_memory_protection_write) prot |= PROT_WRITE;
				if (ri.protection & dtape_memory_protection_execute) prot |= PROT_EXEC;
				if (dtape_hooks->task_map_file(ctx, memfd, dtape_byte_count_to_page_count_round_up(piece_end - at), prot, at,
						(at - start) >> map->dtape_page_shift, dtape_memory_flag_fixed | dtape_memory_flag_overwrite) != at) {
					return KERN_FAILURE;
				}
				*out_remapped = true;
			}
		}
		at = piece_end;
	}
	return KERN_SUCCESS;
};

static kern_return_t dtape_share_region(vm_map_t map, uintptr_t start, size_t size, dtape_map_shared_descriptor_t** out_descriptor, uint64_t* out_byte_offset, vm_prot_t* out_prot) {
	dtape_memory_region_info_t region_info;
	dtape_map_shared_entry_t* existing[8];
	size_t count;
	int prot = 0;
	vm_prot_t vm_prot = VM_PROT_NONE;

	if (!dtape_hooks->task_get_memory_region_info(map->dtape_task->context, start, &region_info)) {
		return KERN_INVALID_ADDRESS;
	}
	if (region_info.protection & dtape_memory_protection_read) { prot |= PROT_READ; vm_prot |= VM_PROT_READ; }
	if (region_info.protection & dtape_memory_protection_write) { prot |= PROT_WRITE; vm_prot |= VM_PROT_WRITE; }
	if (region_info.protection & dtape_memory_protection_execute) { prot |= PROT_EXEC; vm_prot |= VM_PROT_EXECUTE; }
	*out_prot = vm_prot;

	dtape_map_prune_shared_entries(map);
	dtape_mutex_lock(&map->shared_entry_lock);
	count = dtape_map_find_shared_entries_locked(map, start, size, existing, sizeof(existing) / sizeof(*existing));
	// x86Sim: entries are not dropped on munmap, so an entry may describe memory the process no longer maps
	// (free()+malloc() reused the address): the old memfd's stale contents were handed out again. libxpc
	// sends xpc_data >16 KB as memory entries, so receivers got the previous message's bytes (NSXPC NSData of
	// 16-32 KB; SpringBoard crashed on a nil CHSWidgetExtensionsBox). /proc/<pid>/maps is the truth: a
	// MAP_SHARED mapping of one of our memfds is shared as that memfd (whether or not an entry says so);
	// for private memory, an entry whose memfd no longer holds the same bytes is stale (see below).
	uint64_t region_end = region_info.start_address + (region_info.page_count << map->dtape_page_shift);
	// x86Sim (#439): entries are forgotten below only within the first mapping. In a range of several mappings, the
	// entries of the later ones keep their memfds alive, and x86sim_share_pieces shares those memfds by them.
	uint64_t forget_end = region_end < start + size ? region_end : start + size;
	bool snapshot = false;
	if (region_info.shared && region_end >= start + size) {
		dtape_map_shared_descriptor_t* found = dtape_map_shared_descriptor_find_inode(region_info.inode);
		if (found) {
			uint64_t byte_offset = region_info.map_offset + (start - region_info.start_address);
			dtape_map_shared_entry_t* entry;
			dtape_map_shared_entry_t* tmp;
			DTAPE_FOREACH_OVERLAP_SAFE(entry, tmp, map, start, size) {
				if (entry->address + entry->size <= start || entry->address >= start + size) {
					continue;
				}
				RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, entry);
				dtape_map_shared_entry_destroy(entry);
			}
			entry = dtape_map_shared_entry_create(start, size, byte_offset >> map->dtape_page_shift, found);
			if (entry) {
				dtape_map_insert_shared_entry_locked(map, entry);
			}
			dtape_mutex_unlock(&map->shared_entry_lock);
			X86SIM_MSTAT(3);
			*out_descriptor = found;
			*out_byte_offset = byte_offset;
			return KERN_SUCCESS;
		}
	}
	if (region_info.shared && count != 0) {
		// x86Sim: a MAP_SHARED mapping that is none of our memfds (a file mapping): any entry here is
		// stale (the address was unmapped and reused by another mapping since). iconservicesagent mmaps each
		// icon's .isdata cache file, xpc_shmem_create_readonly()s it and unmaps it, so every icon landed at
		// the same address and SpringBoard got the first icon's bytes for all of them (gray icons). Hand out a
		// snapshot below without touching the process's mapping.
		dtape_map_shared_entry_t* entry;
		dtape_map_shared_entry_t* tmp;
		DTAPE_FOREACH_OVERLAP_SAFE(entry, tmp, map, start, forget_end - start) {
			if (entry->address + entry->size <= start || entry->address >= forget_end) {
				continue;
			}
			RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, entry);
			dtape_map_shared_entry_destroy(entry);
		}
		count = 0;
	}
	if (region_info.shared && !region_info.anon_shared) {
		// x86Sim: and never replace a file mapping by a memfd (writes would no longer reach the file)
		snapshot = true;
	}
	// x86Sim: anonymous shared memory (mmap MAP_SHARED|MAP_ANON) is not a file: it is moved into a memfd like
	// private memory below, so the receiver shares it. With a snapshot, the Metal simulator transport broke: MTLSimDriver
	// allocates every MTLBuffer that way and hands it to the service with xpc_shmem_create, and neither side saw the
	// other's later writes (GPU results never reached the app).
	if (count == 1 && !region_info.shared && existing[0]->address <= start && existing[0]->address + existing[0]->size >= start + size &&
		!dtape_region_matches_memfd(map, start, size, existing[0]->descriptor->memfd, (existing[0]->page_offset << map->dtape_page_shift) + (start - existing[0]->address))) {
		// private memory whose contents differ from the entry's memfd: the entry is stale. (Private memory with
		// the same contents keeps its entry, as before: lsd's 6.5 MB store shows up private again on every send.)
		// Hand out a snapshot of the current contents and leave the process's mapping alone (no remap under a
		// process that may be writing to it).
		RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, existing[0]);
		dtape_map_shared_entry_destroy(existing[0]);
		count = 0;
		snapshot = true;
	}
	if (count == 1 && existing[0]->address <= start && existing[0]->address + existing[0]->size >= start + size) {
		dtape_map_shared_descriptor_retain(existing[0]->descriptor);
		*out_descriptor = existing[0]->descriptor;
		*out_byte_offset = (existing[0]->page_offset << map->dtape_page_shift) + (start - existing[0]->address);
		dtape_mutex_unlock(&map->shared_entry_lock);
		X86SIM_MSTAT(4);
		return KERN_SUCCESS;
	}
	if (count != 0) {
		// x86Sim: the region is partly shared already, or overlaps entries of mappings that
		// were unmapped since (entries are only dropped when the task dies) and whose addresses
		// got reused. Forget those entries and share the region afresh below: the process keeps
		// its pages (copied into the new memfd), only sharing with earlier memory entries of the
		// overlapped part is lost. iconservicesagent's xpc_shmem_create_readonly failed here, and
		// it crashed encoding the NULL shmem object (icons never reached SpringBoard).
		dtape_map_shared_entry_t* entry;
		dtape_map_shared_entry_t* tmp;
		DTAPE_FOREACH_OVERLAP_SAFE(entry, tmp, map, start, forget_end - start) {
			if (entry->address + entry->size <= start || entry->address >= forget_end) {
				continue;
			}
			RB_REMOVE(dtape_map_shared_entry_head, &map->shared_entries, entry);
			dtape_map_shared_entry_destroy(entry);
		}
	}
	dtape_mutex_unlock(&map->shared_entry_lock);

	int memfd = x86sim_memfd("darling-memory-entry", size);
	if (memfd < 0) {
		return KERN_RESOURCE_SHORTAGE;
	}
	dtape_map_shared_descriptor_t* descriptor = dtape_map_shared_descriptor_create(memfd, size);
	if (!descriptor) {
		close(memfd);
		return KERN_RESOURCE_SHORTAGE;
	}

	if (region_end < start + size) {
		// several mappings (see x86sim_share_pieces). No entry is recorded for the range: it would describe the other
		// mappings' pages too, which stay theirs. A later entry of the same range finds the remapped pieces through
		// their memfd (the MAP_SHARED path above) and copies the rest again.
		bool remapped = false;
		// (a file at `start` asks for a snapshot of that file's pages only: x86sim_share_pieces never maps over them)
		kern_return_t kr = x86sim_share_pieces(map, start, size, descriptor, snapshot && !region_info.shared, &remapped);
		X86SIM_MSTAT(remapped ? 5 : 6);
		x86sim_rpcstat_add(411, size >> 10);
		if (kr != KERN_SUCCESS) {
			dtape_map_shared_descriptor_release(descriptor);
			return kr;
		}
		*out_descriptor = descriptor;
		*out_byte_offset = 0;
		return KERN_SUCCESS;
	}

	// same race as in mach_vm_remap_external_shared: writes between the copy and the remap are lost
	kern_return_t kr = x86sim_fill_memfd(map, start, memfd, 0, size, &region_info);
	X86SIM_MSTAT(snapshot ? 6 : 5);
	x86sim_rpcstat_add(411, size >> 10);
	if (kr == KERN_SUCCESS && snapshot) {
		*out_descriptor = descriptor;
		*out_byte_offset = 0;
		return KERN_SUCCESS;
	}
	if (kr == KERN_SUCCESS && dtape_hooks->task_map_file(map->dtape_task->context, memfd, dtape_byte_count_to_page_count_round_up(size), prot, start, 0, dtape_memory_flag_fixed | dtape_memory_flag_overwrite) != start) {
		kr = KERN_FAILURE;
	}
	if (kr == KERN_SUCCESS) {
		dtape_map_shared_entry_t* entry = dtape_map_shared_entry_create(start, size, 0, descriptor);
		if (entry) {
			dtape_map_insert_shared_entry(map, entry);
		}
		*out_descriptor = descriptor;
		*out_byte_offset = 0;
		return KERN_SUCCESS;
	}
	dtape_map_shared_descriptor_release(descriptor);
	return kr;
};

// x86Sim: the memfd behind [address, address + size) of the current task, making the range a shared mapping of
// one first if it isn't (as mach_make_memory_entry does). For Darling processes that hand their memory to a native
// Linux process without copying: spike3/metal's metalhostd passes MTLBuffer pages (xpc_shmem from the app, already
// one of our memfds) to mtlvk, which imports them into Vulkan. *out_offset is the byte offset of `address` in the
// memfd; *out_shared is 0 when the fd only holds a snapshot (file mappings are never replaced by a memfd).
int dtape_memfd_for_region(uint64_t address, uint64_t size, int* out_fd, uint64_t* out_offset, uint32_t* out_shared) {
	vm_map_t map = current_map();
	uintptr_t start = mach_vm_trunc_page(address);
	uintptr_t end = mach_vm_round_page(address + (size ? size : 1));
	dtape_map_shared_descriptor_t* descriptor = NULL;
	uint64_t byte_offset = 0;
	vm_prot_t prot = VM_PROT_NONE;
	dtape_memory_region_info_t region_info;

	if (dtape_share_region(map, start, end - start, &descriptor, &byte_offset, &prot) != KERN_SUCCESS) {
		return -14; // EFAULT
	}
	*out_shared = dtape_hooks->task_get_memory_region_info(map->dtape_task->context, start, &region_info) &&
		region_info.shared && region_info.inode == descriptor->inode;
	int fd = dup(descriptor->memfd);
	dtape_map_shared_descriptor_release(descriptor);
	if (fd < 0) {
		return -24; // EMFILE
	}
	*out_fd = fd;
	*out_offset = byte_offset + (address - start);
	return 0;
};

// x86Sim: a copy=TRUE vm_map of a large memory entry (lsd's 8 MB LaunchServices store, mapped by every LS client, a new
// entry per send) used to write a private copy into each receiver. Instead the bytes go into a frozen memfd that nobody
// ever maps shared or writes, and the receiver maps it MAP_PRIVATE: same snapshot semantics (its own writes stay
// private), but receivers of the same contents share the pages. Snapshots are found by size + a sampled fingerprint and
// verified with a full memcmp, and kept while they are mapped (x86sim_frozen_sweep). Room for many: with 8, other copies pushed
// lsd's store out while it was mapped, and four groups of processes each had their own copy of the same bytes, 23 MB too much.
static bool x86sim_frozen_enabled(void) {
	static int enabled = -1;
	if (enabled < 0) {
		const char* e = getenv("X86SIM_FROZEN_SNAPSHOTS");
		enabled = !(e && *e == '0');
	}
	return enabled;
};
static uint64_t x86sim_frozen_now(void) {
	static uint64_t last; // no two uses at the same time: x86sim_frozen_match goes by their order
	uint64_t now = mach_absolute_time();
	return last = now > last ? now : last + 1;
}
// Kept snapshots that nobody maps any more and nobody asked for lately go: lsd's store changes some ten times in a phone's
// boot, and the 7 old versions, 58 MB, stayed for good. The kept descriptor and the ones handed out are opens of their
// own, which the kernel counts: it grants a write lease only to a file's single open, and a mapping holds the open it
// was made from. Where the kernel grants none even for a file that only we have open, the last 8 stay.
#define X86SIM_FROZEN_KEEP_NS (10ULL * 1000 * 1000 * 1000)
// No more than this many that nobody maps, however fast new ones come, and a send is compared with no more of its size
#define X86SIM_FROZEN_RECENT 8
static bool x86sim_frozen_unmapped(int fd) {
	if (fcntl(fd, F_SETLEASE, F_WRLCK) != 0) {
		return false;
	}
	fcntl(fd, F_SETLEASE, F_UNLCK);
	return true;
}
// The kept snapshot last used before `before`, of `size` bytes (0: of any size), or -1: from the newest to the oldest
static int x86sim_frozen_before(uint64_t before, uint64_t size) {
	int at = -1;
	for (int i = 0; i < x86sim_frozen_slots; i++) {
		if (x86sim_frozen[i].used && x86sim_frozen[i].used < before && (!size || x86sim_frozen[i].size == size) &&
			(at < 0 || x86sim_frozen[i].used > x86sim_frozen[at].used)) {
			at = i;
		}
	}
	return at;
}
static void x86sim_frozen_sweep(uint64_t now) {
	if (!dtape_mutex_try_lock(&frozen_lock)) {
		return; // one is being compared or made: at the next tick
	}
	for (int i = 0; i < x86sim_frozen_slots; i++) {
		if (x86sim_frozen[i].used && now > x86sim_frozen[i].used + X86SIM_FROZEN_KEEP_NS && x86sim_frozen_unmapped(x86sim_frozen[i].fd)) {
			close(x86sim_frozen[i].fd);
			x86sim_frozen[i].used = 0;
		}
	}
	dtape_mutex_unlock(&frozen_lock);
};
// A new descriptor of a frozen memfd holding these `size` bytes (an existing one with the same contents, or a new one), or -1.
static int x86sim_frozen_fd(const uint8_t* src, uint64_t size) {
	uint64_t fp = size * 0x9e3779b97f4a7c15ull;
	for (uint64_t k = 0; k < 256; k++) {
		uint64_t w;
		memcpy(&w, src + ((size - 8) / 255) * k, 8);
		fp = (fp ^ w) * 0x100000001b3ull;
	}
	int result = -1;
	dtape_mutex_lock(&frozen_lock);
	for (int i = x86sim_frozen_before(UINT64_MAX, size), compared = 0; i >= 0 && result < 0 && compared < X86SIM_FROZEN_RECENT;
		i = x86sim_frozen_before(x86sim_frozen[i].used, size)) {
		if (x86sim_frozen[i].fp != fp) {
			continue;
		}
		compared++;
		const void* snap = mmap(NULL, size, PROT_READ, MAP_SHARED, x86sim_frozen[i].fd, 0);
		if (snap != MAP_FAILED) {
			if (memcmp(snap, src, size) == 0) {
				x86sim_frozen[i].used = x86sim_frozen_now();
				result = x86sim_reopen_readonly(x86sim_frozen[i].fd);
			}
			munmap((void*)snap, size);
		}
	}
	if (result < 0) {
		for (int i = x86sim_frozen_before(UINT64_MAX, 0), unmapped = 1; i >= 0; i = x86sim_frozen_before(x86sim_frozen[i].used, 0)) {
			if (x86sim_frozen_unmapped(x86sim_frozen[i].fd) && ++unmapped > X86SIM_FROZEN_RECENT) {
				close(x86sim_frozen[i].fd);
				x86sim_frozen[i].fd = -1;
			}
		}
		int victim = 0;
		for (int i = x86sim_frozen_slots - 1; i >= 0; i--) {
			if (x86sim_frozen[i].fd < 0) {
				x86sim_frozen[i].used = 0; // (only now: the walk goes by it)
			}
			if (x86sim_frozen[i].used <= x86sim_frozen[victim].used) {
				victim = i;
			}
		}
		uint64_t rounded = (size + 0xfff) & ~0xfffull;
		int fd = x86sim_memfd("darling-frozen-copy", rounded);
		void* dst = MAP_FAILED;
		if (fd >= 0) {
			dst = mmap(NULL, rounded, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		}
		if (dst != MAP_FAILED) {
			memcpy(dst, src, size);
			munmap(dst, rounded);
			int kept = x86sim_reopen_readonly(fd);
			if (kept >= 0) {
				if (!x86sim_frozen_slots) {
					x86sim_frozen_slots = x86sim_frozen_unmapped(kept) ? X86SIM_FROZEN_MAX : X86SIM_FROZEN_RECENT;
				}
				if (x86sim_frozen[victim].used) {
					close(x86sim_frozen[victim].fd);
				}
				x86sim_frozen[victim].fd = kept;
				x86sim_frozen[victim].size = size;
				x86sim_frozen[victim].fp = fp;
				x86sim_frozen[victim].used = x86sim_frozen_now();
				result = x86sim_reopen_readonly(kept);
			}
		}
		if (fd >= 0) {
			close(fd);
		}
	}
	dtape_mutex_unlock(&frozen_lock);
	return result;
};
// A new descriptor of the kept snapshot that holds the same bytes as [start, start + size) of the task, or -1. lsd sends its store
// ~40 times in a phone's boot, mostly unchanged: comparing it in pieces takes a third of the time of copying it whole into
// new memory (a page fault per page) to find the same snapshot. The last one used is tried first.
static int x86sim_frozen_match(vm_map_t map, uintptr_t start, uint64_t size) {
	int result = -1;
	dtape_mutex_lock(&frozen_lock);
	uint64_t before = UINT64_MAX;
	for (int compared = 0; result < 0 && compared < X86SIM_FROZEN_RECENT; compared++) {
		int at = x86sim_frozen_before(before, size);
		if (at < 0) {
			break;
		}
		before = x86sim_frozen[at].used;
		if (dtape_region_matches_memfd(map, start, size, x86sim_frozen[at].fd, 0)) {
			x86sim_frozen[at].used = x86sim_frozen_now();
			result = x86sim_reopen_readonly(x86sim_frozen[at].fd);
		}
	}
	dtape_mutex_unlock(&frozen_lock);
	return result;
}
static int x86sim_frozen_snapshot(int memfd, uint64_t offset, uint64_t size) {
	if (!x86sim_frozen_enabled()) {
		return -1;
	}
	const uint8_t* src = mmap(NULL, size, PROT_READ, MAP_SHARED, memfd, offset);
	if (src == MAP_FAILED) {
		return -1;
	}
	int result = x86sim_frozen_fd(src, size);
	munmap((void*)src, size);
	return result;
};

extern int x86sim_rpcstats_on;
static uint64_t x86sim_mstat_us(void) {
	if (!x86sim_rpcstats_on) {
		return 0;
	}
	struct timespec ts;
	clock_gettime(1 /* CLOCK_MONOTONIC */, &ts);
	return ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
};
static kern_return_t x86sim_vm_map_external(vm_map_t target_map, mach_vm_offset_t* address, mach_vm_size_t initial_size, mach_vm_offset_t mask, int flags, ipc_port_t port, vm_object_offset_t offset, boolean_t copy, vm_prot_t cur_protection, vm_prot_t max_protection, vm_inherit_t inheritance);

// x86Sim (#439): the pieces of `desc` that are other memfds (x86sim_share_pieces), within [offset, offset + size). With
// `map`, they are mapped at `addr` (which maps `offset`) from their own memfd; without, their current contents are copied
// into desc's memfd, for a copy of the entry.
// Maps `page_count` pages of `memfd` from `page_offset` into the task. dtape_memory_flag_readonly_backing maps a read-only
// descriptor of the same object: a shared Linux mapping of a writable fd lets mprotect add write access later.
static uintptr_t dtape_task_map_memfd(vm_map_t map, int memfd, uint64_t page_count, int prot, uintptr_t address, uint64_t page_offset, dtape_memory_flags_t flags) {
	if (flags & dtape_memory_flag_readonly_backing) {
		int fd = x86sim_reopen_readonly(memfd);
		if (fd < 0)
			return 0;
		uintptr_t mapped = dtape_hooks->task_map_file(map->dtape_task->context, fd, page_count, prot,
			address, page_offset, flags & ~dtape_memory_flag_readonly_backing);
		close(fd);
		return mapped;
	}
	return dtape_hooks->task_map_file(map->dtape_task->context, memfd, page_count, prot, address, page_offset, flags);
};

static bool x86sim_map_pieces(vm_map_t map, dtape_map_shared_descriptor_t* desc, uint64_t offset, uint64_t size, uintptr_t addr, int prot, dtape_memory_flags_t backing) {
	for (uint32_t i = 0; i < desc->piece_count; ++i) {
		struct x86sim_entry_piece* p = &desc->pieces[i];
		uint64_t lo = p->offset > offset ? p->offset : offset;
		uint64_t hi = p->offset + p->size < offset + size ? p->offset + p->size : offset + size;
		if (lo >= hi) {
			continue;
		}
		uint64_t src = p->src_offset + (lo - p->offset);
		if (map) {
			if (dtape_task_map_memfd(map, p->desc->memfd, dtape_byte_count_to_page_count_round_up(hi - lo), prot, addr + (lo - offset),
					src >> map->dtape_page_shift, dtape_memory_flag_fixed | dtape_memory_flag_overwrite | backing) != addr + (lo - offset)) {
				return false;
			}
			continue;
		}
		void* m = mmap(NULL, hi - lo, PROT_READ, MAP_SHARED, p->desc->memfd, src);
		if (m == MAP_FAILED) {
			return false;
		}
		long r = pwrite(desc->memfd, m, hi - lo, lo);
		munmap(m, hi - lo);
		if (r != (long)(hi - lo)) {
			return false;
		}
	}
	return true;
};

// x86Sim: a copy=TRUE mach_vm_map of the memory entry `entry_name` into the calling task, done by the caller itself
// (libsystem_kernel's mach_vm_map; RPC x86sim_entry_copy_fd): returns a dup of the entry's memfd, the byte offset and
// size of the pages the mapping covers and what VM_FLAGS_RETURN_DATA_ADDR adds to the address, exactly as
// mach_vm_map_external's copy path below computes them. The caller allocates private memory and preads the pages:
// the same snapshot of the current contents, but without the S2C mmap into the caller and the copy's page faults
// taken from here. -EAGAIN for anything else (frozen snapshots, not a memfd entry): the caller uses the MIG routine.
int dtape_entry_copy_fd(uint32_t entry_name, uint64_t offset, uint64_t size, int32_t flags, int* out_fd, uint64_t* out_file_offset, uint64_t* out_map_size, uint64_t* out_data_adjust) {
	ipc_port_t port = IP_NULL;
	if (size == 0 || ipc_object_copyin(current_task()->itk_space, entry_name, MACH_MSG_TYPE_COPY_SEND, (ipc_object_t*)&port, 0, NULL, IPC_OBJECT_COPYIN_FLAGS_ALLOW_IMMOVABLE_SEND) != KERN_SUCCESS) {
		return -11; // EAGAIN
	}
	int result = -11;
	vm_named_entry_t entry = dtape_named_entry_for_port(port);
	if (entry) {
		uint64_t data_offset = offset + ((flags & VM_FLAGS_RETURN_DATA_ADDR) ? entry->data_offset : 0);
		uint64_t page_offset = mach_vm_trunc_page(data_offset);
		uint64_t map_size = mach_vm_round_page(data_offset - page_offset + size);
		if (page_offset + map_size > entry->size && page_offset < entry->size) {
			map_size = mach_vm_round_page(entry->size - page_offset);
		}
		if (page_offset + map_size <= entry->size && !(map_size >= 0x40000 && x86sim_frozen_enabled()) &&
			x86sim_map_pieces(NULL, entry->dtape_descriptor, entry->offset + page_offset, map_size, 0, 0, 0)) {
			int fd = dup(((dtape_map_shared_descriptor_t*)entry->dtape_descriptor)->memfd);
			if (fd >= 0) {
				*out_fd = fd;
				*out_file_offset = entry->offset + page_offset;
				*out_map_size = map_size;
				*out_data_adjust = (flags & VM_FLAGS_RETURN_DATA_ADDR) ? data_offset - page_offset : 0;
				X86SIM_MSTAT(14);
				result = 0;
			}
		}
	}
	ipc_port_release_send(port);
	return result;
};
kern_return_t mach_vm_map_external(vm_map_t target_map, mach_vm_offset_t* address, mach_vm_size_t initial_size, mach_vm_offset_t mask, int flags, ipc_port_t port, vm_object_offset_t offset, boolean_t copy, vm_prot_t cur_protection, vm_prot_t max_protection, vm_inherit_t inheritance) {
	uint64_t t0 = x86sim_mstat_us();
	kern_return_t kr = x86sim_vm_map_external(target_map, address, initial_size, mask, flags, port, offset, copy, cur_protection, max_protection, inheritance);
	if (IP_VALID(port)) x86sim_rpcstat_add(421, x86sim_mstat_us() - t0);
	return kr;
};
static kern_return_t x86sim_vm_map_external(vm_map_t target_map, mach_vm_offset_t* address, mach_vm_size_t initial_size, mach_vm_offset_t mask, int flags, ipc_port_t port, vm_object_offset_t offset, boolean_t copy, vm_prot_t cur_protection, vm_prot_t max_protection, vm_inherit_t inheritance) {
	// x86Sim: was a stub that returned success without mapping anything
	int prot = 0;
	dtape_memory_flags_t memflags = 0;
	uintptr_t hint = (flags & VM_FLAGS_ANYWHERE) ? 0 : *address;
	size_t size = mach_vm_round_page(initial_size);
	uintptr_t addr;

	if (cur_protection & VM_PROT_READ) prot |= PROT_READ;
	if (cur_protection & VM_PROT_WRITE) prot |= PROT_WRITE;
	if (cur_protection & VM_PROT_EXECUTE) prot |= PROT_EXEC;
	if (!(flags & VM_FLAGS_ANYWHERE)) memflags |= dtape_memory_flag_fixed;
	if (flags & VM_FLAGS_OVERWRITE) memflags |= dtape_memory_flag_overwrite;

	// VM_FLAGS_TPRO is otherwise accepted and has no further effect: the mapping stays as requested.
	if ((flags & VM_FLAGS_TPRO) &&
	    ((max_protection & (VM_PROT_READ | VM_PROT_WRITE)) != (VM_PROT_READ | VM_PROT_WRITE) || !(cur_protection & VM_PROT_READ))) {
		return KERN_PROTECTION_FAILURE;
	}
	// a size whose page-rounded end overflows, and a fixed address that is not aligned to the mask, as XNU refuses them
	if (initial_size > UINT64_MAX - PAGE_MASK - (offset & PAGE_MASK)) {
		return KERN_INVALID_ARGUMENT;
	}
	if (!(flags & VM_FLAGS_ANYWHERE) && (mach_vm_trunc_page(*address) & mask) != 0) {
		return KERN_NO_SPACE;
	}
	// as XNU below a task's __PAGEZERO; the hooks also return 0 for failure, so page 0 would stay mapped
	if (!(flags & VM_FLAGS_ANYWHERE) && *address < (uint64_t)sysconf(_SC_PAGESIZE)) {
		return KERN_INVALID_ADDRESS;
	}

	if (!IP_VALID(port)) {
		// anonymous memory, like mach_vm_allocate
		addr = dtape_hooks->task_allocate_pages(target_map->dtape_task->context, dtape_byte_count_to_page_count_round_up(size), prot, hint, memflags);
		if (!addr) {
			return KERN_NO_SPACE;
		}
		*address = addr;
		return KERN_SUCCESS;
	}

	vm_named_entry_t entry = dtape_named_entry_for_port(port);
	if (!entry) {
		dtape_log_error("mach_vm_map with an unsupported memory object");
		return KERN_INVALID_OBJECT;
	}
	dtape_map_shared_descriptor_t* descriptor = entry->dtape_descriptor;
	// x86Sim: the mapping covers the data's offset in its first page too. With VM_FLAGS_RETURN_DATA_ADDR, `offset` is
	// relative to the entry's data address (entry->data_offset into its first page), as in XNU's vm_map_enter_mem_object;
	// the size was round_page(initial_size) alone, so data that starts mid-page and crosses a page boundary lost its
	// last page: WebContent faulted hashing a 0xc4e-byte string at data offset 0x3c8 of an XPC shmem (google.com search box).
	uint64_t data_offset = offset + ((flags & VM_FLAGS_RETURN_DATA_ADDR) ? entry->data_offset : 0);
	uint64_t page_offset = mach_vm_trunc_page(data_offset);
	uint64_t file_offset = entry->offset + page_offset;
	size = mach_vm_round_page(data_offset - page_offset + initial_size);
	if (page_offset + size > entry->size) {
		if (page_offset >= entry->size) {
			return KERN_INVALID_ARGUMENT;
		}
		size = mach_vm_round_page(entry->size - page_offset);
	}

	if (copy && !x86sim_map_pieces(NULL, descriptor, file_offset, size, 0, 0, 0)) {
		return KERN_FAILURE;
	}
	int frozen_fd = (copy && size >= 0x40000) ? x86sim_frozen_snapshot(descriptor->memfd, file_offset, size) : -1;
	X86SIM_MSTAT(frozen_fd >= 0 ? 7 : copy ? 8 : 9);
	if (frozen_fd >= 0) {
		addr = dtape_hooks->task_map_file(target_map->dtape_task->context, frozen_fd, dtape_byte_count_to_page_count_round_up(size), prot, hint, 0, memflags | dtape_memory_flag_private);
		close(frozen_fd);
		if (!addr) {
			return KERN_NO_SPACE;
		}
	} else if (copy) {
		// private copy of the current contents
		addr = dtape_hooks->task_allocate_pages(target_map->dtape_task->context, dtape_byte_count_to_page_count_round_up(size), prot | PROT_WRITE, hint, memflags);
		if (!addr) {
			return KERN_NO_SPACE;
		}
		uint64_t xt0 = x86sim_mstat_us();
		void* src = mmap(NULL, size, PROT_READ, MAP_SHARED, descriptor->memfd, file_offset);
		if (src == MAP_FAILED) {
			return KERN_FAILURE;
		}
		uint64_t xt1 = x86sim_mstat_us();
		kern_return_t kr = copyoutmap(target_map, src, addr, size);
		uint64_t xt2 = x86sim_mstat_us();
		munmap(src, size);
		uint64_t xt3 = x86sim_mstat_us();
		x86sim_rpcstat_add(422, xt2 - xt1);
		x86sim_rpcstat_add(423, (xt1 - xt0) + (xt3 - xt2));
		x86sim_rpcstat_add(412, size >> 10);
		if (kr != KERN_SUCCESS) {
			return kr;
		}
		// writable only while the contents were put in, then the protection asked for
		if (!(prot & PROT_WRITE) &&
		    dtape_hooks->task_change_protection(target_map->dtape_task->context, addr, dtape_byte_count_to_page_count_round_up(size), prot, false) != 0) {
			dtape_hooks->task_free_pages(target_map->dtape_task->context, addr, dtape_byte_count_to_page_count_round_up(size));
			return KERN_FAILURE;
		}
	} else {
		// a mapping whose maximum protection has no write can't be made writable later (upstream 63d70c2)
		dtape_memory_flags_t backing = (max_protection & VM_PROT_WRITE) ? dtape_memory_flag_none : dtape_memory_flag_readonly_backing;
		addr = dtape_task_map_memfd(target_map, descriptor->memfd, dtape_byte_count_to_page_count_round_up(size), prot, hint, file_offset >> target_map->dtape_page_shift, memflags | backing);
		if (!addr) {
			return KERN_NO_SPACE;
		}
		if (!x86sim_map_pieces(target_map, descriptor, file_offset, size, addr, prot, backing)) {
			dtape_hooks->task_free_pages(target_map->dtape_task->context, addr, dtape_byte_count_to_page_count_round_up(size));
			return KERN_FAILURE;
		}
		dtape_map_shared_entry_t* shared = dtape_map_shared_entry_create(addr, size, file_offset >> target_map->dtape_page_shift, descriptor);
		if (shared) {
			dtape_map_insert_shared_entry(target_map, shared);
		}
	}

	*address = addr;
	if (flags & VM_FLAGS_RETURN_DATA_ADDR) {
		*address += data_offset - page_offset;
	}
	return KERN_SUCCESS;
};

kern_return_t mach_vm_msync(vm_map_t map, mach_vm_offset_t address, mach_vm_size_t size, vm_sync_t sync_flags) {
	if (map == VM_MAP_NULL) {
		// the port did not name a task whose memory the caller may look at
		return KERN_INVALID_ARGUMENT;
	}

	int linux_flags = 0;

	// TODO: give the Linux bits names/macros

	if (sync_flags & VM_SYNC_ASYNCHRONOUS) {
		linux_flags |= 1 << 0;
	}

	if (sync_flags & VM_SYNC_SYNCHRONOUS) {
		linux_flags |= 1 << 2;
	}

	if (sync_flags & VM_SYNC_INVALIDATE) {
		linux_flags |= 1 << 1;
	}

	if (!dtape_hooks->task_sync_memory(map->dtape_task->context, address, size, linux_flags)) {
		return KERN_FAILURE;
	}

	return KERN_SUCCESS;
};

kern_return_t mach_vm_page_info(vm_map_t map, mach_vm_address_t address, vm_page_info_flavor_t flavor, vm_page_info_t info, mach_msg_type_number_t* count) {
	// x86Sim: guest-reachable through MIG; was dtape_stub_unsafe (a guest call aborted darlingserver and every process).
	// Request checks as XNU's vm_map_page_range_info_internal() (after VibeDarling/darlingserver c45659f/91e0041);
	// the answer matches mach_vm_page_query() here: a resident page with one reference, no object.
	if (map == VM_MAP_NULL || !count) {
		return KERN_INVALID_ARGUMENT;
	}
	switch (flavor) {
		case VM_PAGE_INFO_BASIC:
			// XNU also accepts one int less (the structure was once unpadded)
			if (*count != VM_PAGE_INFO_BASIC_COUNT && *count != VM_PAGE_INFO_BASIC_COUNT - 1) {
				return KERN_INVALID_ARGUMENT;
			}
			break;
		default:
			return KERN_INVALID_ARGUMENT;
	}
	vm_page_info_basic_t basic = (vm_page_info_basic_t)info;
	memset(basic, 0, *count * sizeof(int));
	basic->disposition = VM_PAGE_QUERY_PAGE_PRESENT;
	basic->ref_count = 1;
	return KERN_SUCCESS;
};

kern_return_t mach_vm_page_query(vm_map_t map, mach_vm_offset_t offset, int* disposition, int* ref_count) {
	// x86Sim: as mach_vm_page_range_query: resident (debuggers ask; the unsafe stub aborted darlingserver)
	*disposition = 0x1; // VM_PAGE_QUERY_PAGE_PRESENT
	*ref_count = 1;
	return KERN_SUCCESS;
};

// x86Sim: debugserver (LLDB's qMemoryRegionInfo dirty-pages) calls this for every region; the unsafe stub aborted
// darlingserver and with it the whole container. Linux doesn't tell us per-page residency of another process cheaply,
// so every page is reported present (VM_PAGE_QUERY_PAGE_PRESENT), which is what a resident, non-purgeable mapping is.
kern_return_t mach_vm_page_range_query(vm_map_t map, mach_vm_offset_t address, mach_vm_size_t size, mach_vm_address_t dispositions_addr, mach_vm_size_t* dispositions_count) {
	if (!dispositions_count) return KERN_INVALID_ARGUMENT;
	mach_vm_size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
	if (pages > *dispositions_count) pages = *dispositions_count;
	int present = 0x1; // VM_PAGE_QUERY_PAGE_PRESENT
	for (mach_vm_size_t i = 0; i < pages; i++) {
		if ((copyout)(&present, dispositions_addr + i * sizeof(int), sizeof(int)) != 0)
			return KERN_INVALID_ADDRESS;
	}
	*dispositions_count = pages;
	return KERN_SUCCESS;
};

kern_return_t mach_vm_protect(vm_map_t map, mach_vm_offset_t start, mach_vm_size_t size, boolean_t set_maximum, vm_prot_t new_protection) {
	if (map == VM_MAP_NULL) {
		// the port did not name a task whose memory the caller may look at
		return KERN_INVALID_ARGUMENT;
	}

	// XNU's vm_map_protect with set_maximum only lowers (current &= new max) and never grants a
	// right; this set the current protection to the new maximum (vm_protect(t, a, n, TRUE, VM_PROT_ALL) made a guard
	// page RWX). There is no maximum on Linux and the current protection of another task isn't known here cheaply:
	// a maximum that is everything changes nothing, anything else is left as is (the in-process trap does it exactly).
	if (set_maximum) {
		return KERN_SUCCESS;
	}

	int prot = 0;

	// the task's pages are the host's (the map's page size), which on arm64 can be smaller than XNU's (PAGE_SIZE):
	// rounding to XNU's would change the protection of the task's neighbouring pages as well
	uintptr_t end_memaddr = vm_map_round_page(start + size, VM_MAP_PAGE_MASK(map));
	uintptr_t start_memaddr = vm_map_trunc_page(start, VM_MAP_PAGE_MASK(map));
	size_t protect_size = end_memaddr - start_memaddr;

	if (new_protection & VM_PROT_READ) {
		prot |= PROT_READ;
	}
	if (new_protection & VM_PROT_WRITE) {
		prot |= PROT_WRITE;
	}
	if (new_protection & VM_PROT_EXECUTE) {
		prot |= PROT_EXEC;
	}

	// Another task applies the protection itself: one of its threads does it for darlingserver, and goes on running
	// code meanwhile (its way back from that request), as its other threads may; on macOS, the kernel applies it. A
	// debugger that makes code writable to plant or remove a breakpoint, and executable again afterwards, would take
	// away the execute permission of code the task runs before the debugger is done, which it cannot survive. So
	// pages of another task that are executable now stay executable; the write permission is what the debugger needs.
	const bool keep_executable = map != current_map();

	int error = dtape_hooks->task_change_protection(map->dtape_task->context, start_memaddr, dtape_byte_count_to_page_count_round_up(protect_size), prot, keep_executable);
	if (error == 3 /* Linux ESRCH */) {
		// the task died (also while the call was under way): what a message to a dead task's port gets on macOS
		return MACH_SEND_INVALID_DEST;
	}
	if (error == 13 /* Linux EACCES */) {
		return KERN_PROTECTION_FAILURE;
	}
	if (error != 0) {
		return KERN_FAILURE;
	}

	return KERN_SUCCESS;
};

kern_return_t mach_vm_purgable_control(vm_map_t map, mach_vm_offset_t address, vm_purgable_t control, int* state) {
	// the MIG path (another task's map, or the trap's fallback) aborted darlingserver and with it
	// every process. Same answer as the in-process trap (libsystem_kernel mach_traps.c): nothing is ever purged here.
	if (!state && control != VM_PURGABLE_PURGE_ALL) {
		return KERN_INVALID_ARGUMENT;
	}
	switch (control) {
		case VM_PURGABLE_SET_STATE:
		case VM_PURGABLE_GET_STATE:
			*state = VM_PURGABLE_NONVOLATILE;
			return KERN_SUCCESS;
		case VM_PURGABLE_PURGE_ALL:
			return KERN_SUCCESS;
		default:
			return KERN_INVALID_ARGUMENT;
	}
};

kern_return_t mach_vm_read_list(vm_map_t map, mach_vm_read_entry_t data_list, natural_t count) {
	// guest-reachable through MIG (also vm32 read_list). XNU's own body
	// (xnu://7195.141.2/osfmk/vm/vm_user.c) on our vm_map_copyin / vm_map_copyout.
	mach_msg_type_number_t i;
	kern_return_t error;
	vm_map_copy_t copy;

	if (map == VM_MAP_NULL || count > VM_MAP_ENTRY_MAX) {
		return KERN_INVALID_ARGUMENT;
	}

	error = KERN_SUCCESS;
	for (i = 0; i < count; i++) {
		vm_map_address_t map_addr = (vm_map_address_t)(data_list[i].address);
		vm_map_size_t map_size = (vm_map_size_t)(data_list[i].size);

		if (map_size != 0) {
			error = vm_map_copyin(map, map_addr, map_size, FALSE, &copy);
			if (KERN_SUCCESS == error) {
				error = vm_map_copyout(current_task()->map, &map_addr, copy);
				if (KERN_SUCCESS == error) {
					data_list[i].address = map_addr;
					continue;
				}
				vm_map_copy_discard(copy);
			}
		}
		data_list[i].address = (mach_vm_address_t)0;
		data_list[i].size = (mach_vm_size_t)0;
	}
	return error;
};

// x86Sim: mach_vm_region/mach_vm_region_recurse for all of XNU's flavors (they used to abort the whole server for
// anything but BASIC_INFO(_64) and the short submap info). Everything comes from /proc/<pid>/maps of the target
// process (via the task_get_memory_region_info/task_get_next_region hooks); object/page statistics are not available
// and are approximated (pages_resident = region size, ref_count 1, no submaps).
static kern_return_t dtape_region_lookup(vm_map_t map, mach_vm_offset_t* address, mach_vm_size_t* size, dtape_memory_region_info_t* region_info) {
	uintptr_t addr_to_check = *address;

	if (!map || !map->dtape_task) {
		return KERN_INVALID_ARGUMENT;
	}

	if (!dtape_hooks->task_get_memory_region_info(map->dtape_task->context, addr_to_check, region_info)) {
		addr_to_check = dtape_hooks->task_get_next_region(map->dtape_task->context, addr_to_check);
		if (addr_to_check == 0) {
			return KERN_INVALID_ADDRESS; // XNU: no region at or above the address
		}
		if (!dtape_hooks->task_get_memory_region_info(map->dtape_task->context, addr_to_check, region_info)) {
			return KERN_INVALID_ADDRESS;
		}
	}

	// the Linux-only regions at the very top ([vsyscall]) are not part of the Darwin address space
	if (region_info->start_address >= 0x800000000000ULL) {
		return KERN_INVALID_ADDRESS;
	}

	*address = region_info->start_address;
	*size = region_info->page_count * sysconf(_SC_PAGESIZE);
	return KERN_SUCCESS;
};

static vm_prot_t dtape_region_prot(const dtape_memory_region_info_t* region_info, bool lldb_hack) {
	vm_prot_t prot = 0;
	if (region_info->protection & dtape_memory_protection_read)
		prot |= VM_PROT_READ;
	if (region_info->protection & dtape_memory_protection_write)
		prot |= VM_PROT_WRITE;
	if (region_info->protection & dtape_memory_protection_execute) {
		// This is a special hack for LLDB. For processes started as suspended, with two RX segments.
		// However, in order to avoid failures, they are actually mapped as RWX and are to be changed to RX later by dyld.
		if (lldb_hack)
			prot = VM_PROT_EXECUTE | VM_PROT_READ;
		else
			prot |= VM_PROT_EXECUTE;
	}
	return prot;
};

kern_return_t mach_vm_region(vm_map_t map, mach_vm_offset_t* address, mach_vm_size_t* size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t* count, mach_port_t* object_name) {
	if (map == VM_MAP_NULL) {
		// the port did not name a task whose memory the caller may look at
		return KERN_INVALID_ARGUMENT;
	}

	kern_return_t kr;
	dtape_memory_region_info_t region_info;
	mach_msg_type_number_t needed;

	if (object_name)
		*object_name = IP_NULL;

	switch (flavor) {
		case VM_REGION_BASIC_INFO_64: needed = VM_REGION_BASIC_INFO_COUNT_64; break;
		case VM_REGION_BASIC_INFO: needed = VM_REGION_BASIC_INFO_COUNT; break;
		case VM_REGION_EXTENDED_INFO: needed = VM_REGION_EXTENDED_INFO_COUNT; break;
		case VM_REGION_EXTENDED_INFO__legacy: needed = VM_REGION_EXTENDED_INFO_COUNT__legacy; break;
		case VM_REGION_TOP_INFO: needed = VM_REGION_TOP_INFO_COUNT; break;
		default: return KERN_INVALID_ARGUMENT;
	}
	if (*count < needed)
		return KERN_INVALID_ARGUMENT;

	kr = dtape_region_lookup(map, address, size, &region_info);
	if (kr != KERN_SUCCESS)
		return kr;

	unsigned int pages = (unsigned int)region_info.page_count;
	unsigned char share_mode = region_info.shared ? SM_SHARED : (region_info.inode ? SM_COW : SM_PRIVATE);

	switch (flavor) {
		case VM_REGION_BASIC_INFO_64: {
			vm_region_basic_info_64_t out = (vm_region_basic_info_64_t)info;
			memset(out, 0, sizeof(*out));
			out->protection = dtape_region_prot(&region_info, true);
			out->offset = region_info.map_offset;
			out->shared = region_info.shared;
			out->behavior = VM_BEHAVIOR_DEFAULT;
			out->inheritance = region_info.shared ? VM_INHERIT_SHARE : VM_INHERIT_COPY;
			out->max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
			break;
		}
		case VM_REGION_BASIC_INFO: {
			vm_region_basic_info_t out = (vm_region_basic_info_t)info;
			memset(out, 0, sizeof(*out));
			out->protection = dtape_region_prot(&region_info, true);
			out->offset = (uint32_t)region_info.map_offset;
			out->shared = region_info.shared;
			out->behavior = VM_BEHAVIOR_DEFAULT;
			out->inheritance = region_info.shared ? VM_INHERIT_SHARE : VM_INHERIT_COPY;
			out->max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
			break;
		}
		case VM_REGION_EXTENDED_INFO:
		case VM_REGION_EXTENDED_INFO__legacy: {
			vm_region_extended_info_t out = (vm_region_extended_info_t)info;
			memset(out, 0, needed * sizeof(natural_t));
			out->protection = dtape_region_prot(&region_info, false);
			out->pages_resident = pages;
			out->pages_dirtied = (region_info.protection & dtape_memory_protection_write) ? pages : 0;
			out->ref_count = 1;
			out->external_pager = region_info.inode ? 1 : 0;
			out->share_mode = share_mode;
			break;
		}
		case VM_REGION_TOP_INFO: {
			vm_region_top_info_t out = (vm_region_top_info_t)info;
			memset(out, 0, sizeof(*out));
			out->obj_id = (unsigned int)(region_info.inode ? region_info.inode : (region_info.start_address >> 12));
			out->ref_count = 1;
			if (region_info.shared)
				out->shared_pages_resident = pages;
			else
				out->private_pages_resident = pages;
			out->share_mode = share_mode;
			break;
		}
	}

	*count = needed;
	return KERN_SUCCESS;
};

kern_return_t mach_vm_region_recurse(vm_map_t map, mach_vm_address_t* address, mach_vm_size_t* size, uint32_t* depth, vm_region_recurse_info_t info, mach_msg_type_number_t* infoCnt) {
	if (map == VM_MAP_NULL) {
		// the port did not name a task whose memory the caller may look at
		return KERN_INVALID_ARGUMENT;
	}

	kern_return_t kr;
	dtape_memory_region_info_t region_info;
	mach_msg_type_number_t cnt = *infoCnt;

	if (cnt < VM_REGION_SUBMAP_SHORT_INFO_COUNT_64)
		return KERN_INVALID_ARGUMENT;

	kr = dtape_region_lookup(map, address, size, &region_info);
	if (kr != KERN_SUCCESS)
		return kr;

	// no submaps here (the shared cache is an ordinary mapping), so the depth is always 0
	if (depth != NULL)
		*depth = 0;

	unsigned int pages = (unsigned int)region_info.page_count;
	vm_prot_t prot = dtape_region_prot(&region_info, false);
	unsigned char share_mode = region_info.shared ? SM_SHARED : (region_info.inode ? SM_COW : SM_PRIVATE);
	unsigned int obj_id = (unsigned int)(region_info.inode ? region_info.inode : (region_info.start_address >> 12));

	if (cnt == VM_REGION_SUBMAP_SHORT_INFO_COUNT_64) {
		vm_region_submap_short_info_64_t out = (vm_region_submap_short_info_64_t)info;
		memset(out, 0, sizeof(*out));
		out->protection = prot;
		out->max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
		out->inheritance = region_info.shared ? VM_INHERIT_SHARE : VM_INHERIT_COPY;
		out->offset = region_info.map_offset;
		out->ref_count = 1;
		out->external_pager = region_info.inode ? 1 : 0;
		out->share_mode = share_mode;
		out->behavior = VM_BEHAVIOR_DEFAULT;
		out->object_id = obj_id;
	} else {
		// full info; V0/V1/V2 are prefixes of the same structure
		vm_region_submap_info_data_64_t full;
		mach_msg_type_number_t out_cnt;

		if (cnt >= VM_REGION_SUBMAP_INFO_V2_COUNT_64)
			out_cnt = VM_REGION_SUBMAP_INFO_V2_COUNT_64;
		else if (cnt >= VM_REGION_SUBMAP_INFO_V1_COUNT_64)
			out_cnt = VM_REGION_SUBMAP_INFO_V1_COUNT_64;
		else if (cnt >= VM_REGION_SUBMAP_INFO_V0_COUNT_64)
			out_cnt = VM_REGION_SUBMAP_INFO_V0_COUNT_64;
		else
			return KERN_INVALID_ARGUMENT;

		memset(&full, 0, sizeof(full));
		full.protection = prot;
		full.max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
		full.inheritance = region_info.shared ? VM_INHERIT_SHARE : VM_INHERIT_COPY;
		full.offset = region_info.map_offset;
		full.pages_resident = pages;
		full.pages_dirtied = (region_info.protection & dtape_memory_protection_write) ? pages : 0;
		full.ref_count = 1;
		full.external_pager = region_info.inode ? 1 : 0;
		full.share_mode = share_mode;
		full.behavior = VM_BEHAVIOR_DEFAULT;
		full.object_id = obj_id;
		full.object_id_full = obj_id;

		memcpy(info, &full, out_cnt * sizeof(natural_t));
		*infoCnt = out_cnt;
	}

	return KERN_SUCCESS;
};

// x86Sim: shared (copy = FALSE) remap, rewritten on dtape_share_region. The original ignored the target address
// and flags (it always mapped anywhere and returned that address) and aborted ("Cannot complexly remap existing
// shared regions yet") when the source was partly shared already. SwiftUI's AttributeGraph grows its arena with
// mmap(4x size) + vm_remap(&new, old size, VM_FLAGS_OVERWRITE, old) and keeps using `new` as the base: the old
// pages landed elsewhere, the new region's head was unmapped, and every app with SwiftUI (Settings search) crashed
// in AG::data::table::alloc_page on the second grow. Now the target honours VM_FLAGS_ANYWHERE/FIXED/OVERWRITE.
static void x86sim_replace_target_entry(vm_map_t target_map, uintptr_t addr, size_t size, uint64_t page_offset, dtape_map_shared_descriptor_t* descriptor) {
	dtape_map_shared_entry_t* target_shared_entry = dtape_map_shared_entry_create(addr, size, page_offset, descriptor);
	if (!target_shared_entry) {
		return;
	}
	dtape_mutex_lock(&target_map->shared_entry_lock);
	dtape_map_shared_entry_t* entry;
	dtape_map_shared_entry_t* tmp;
	DTAPE_FOREACH_OVERLAP_SAFE(entry, tmp, target_map, addr, size) {
		if (entry->address + entry->size <= addr || entry->address >= addr + size) {
			continue;
		}
		RB_REMOVE(dtape_map_shared_entry_head, &target_map->shared_entries, entry);
		dtape_map_shared_entry_destroy(entry);
	}
	dtape_map_insert_shared_entry_locked(target_map, target_shared_entry);
	dtape_mutex_unlock(&target_map->shared_entry_lock);
};

static kern_return_t mach_vm_remap_external_shared_pieces(vm_map_t target_map, mach_vm_offset_t* address, mach_vm_size_t size, int flags, vm_map_t src_map, mach_vm_offset_t memory_address, vm_prot_t* cur_protection, vm_prot_t* max_protection) {
	// the task's pages are the host's (the map's page size), which on arm64 can be smaller than XNU's (PAGE_SIZE):
	// rounding to XNU's would share, and replace, the task's neighbouring pages as well
	uintptr_t end_memaddr = vm_map_round_page(memory_address + size, VM_MAP_PAGE_MASK(src_map));
	uintptr_t start_memaddr = vm_map_trunc_page(memory_address, VM_MAP_PAGE_MASK(src_map));
	size_t map_size = end_memaddr - start_memaddr;
	uintptr_t base = 0;
	vm_prot_t all_prot = VM_PROT_ALL;
	uintptr_t at = start_memaddr;

	while (at < end_memaddr) {
		dtape_memory_region_info_t ri;
		if (!dtape_hooks->task_get_memory_region_info(src_map->dtape_task->context, at, &ri) || ri.start_address > at) {
			return KERN_INVALID_ADDRESS;
		}
		uintptr_t piece_end = ri.start_address + (ri.page_count << src_map->dtape_page_shift);
		if (piece_end > end_memaddr || piece_end <= at) {
			piece_end = end_memaddr;
		}
		size_t piece = piece_end - at;
		dtape_map_shared_descriptor_t* descriptor = NULL;
		uint64_t byte_offset = 0;
		vm_prot_t vm_prot = VM_PROT_NONE;
		kern_return_t kr = dtape_share_region(src_map, at, piece, &descriptor, &byte_offset, &vm_prot);
		if (kr != KERN_SUCCESS) {
			return kr;
		}
		int prot = 0;
		if (vm_prot & VM_PROT_READ) prot |= PROT_READ;
		if (vm_prot & VM_PROT_WRITE) prot |= PROT_WRITE;
		if (vm_prot & VM_PROT_EXECUTE) prot |= PROT_EXEC;
		all_prot &= vm_prot;

		dtape_memory_flags_t memflags = dtape_memory_flag_none;
		uintptr_t hint = 0;
		size_t pages = dtape_byte_count_to_page_count_round_up(piece);
		if (base) {
			memflags = dtape_memory_flag_fixed | dtape_memory_flag_overwrite;
			hint = base + (at - start_memaddr);
		} else {
			// the first piece places the whole range (its mapping covers map_size; later pieces overwrite the rest)
			pages = dtape_byte_count_to_page_count_round_up(map_size);
			if (!(flags & VM_FLAGS_ANYWHERE)) {
				memflags |= dtape_memory_flag_fixed;
				hint = vm_map_trunc_page(*address, VM_MAP_PAGE_MASK(target_map));
			}
			if (flags & VM_FLAGS_OVERWRITE) {
				memflags |= dtape_memory_flag_overwrite;
			}
		}
		uintptr_t got = dtape_hooks->task_map_file(target_map->dtape_task->context, descriptor->memfd, pages, prot, hint, byte_offset >> target_map->dtape_page_shift, memflags);
		if (!got || (hint && got != hint)) {
			dtape_map_shared_descriptor_release(descriptor);
			if (!base) {
				return (flags & VM_FLAGS_ANYWHERE) ? KERN_RESOURCE_SHORTAGE : KERN_NO_SPACE;
			}
			return KERN_FAILURE;
		}
		if (!base) {
			base = got;
		}
		x86sim_replace_target_entry(target_map, got, piece, byte_offset >> target_map->dtape_page_shift, descriptor);
		dtape_map_shared_descriptor_release(descriptor);
		at = piece_end;
	}

	{
		static int logged = 0;
		if (logged < 64) {
			logged++;
			dtape_log_error("x86sim: piecewise shared remap %#lx+%#lx -> %#lx (pid %d)", (unsigned long)start_memaddr, (unsigned long)map_size, (unsigned long)base, src_map->dtape_task ? (int)src_map->dtape_task->saved_pid : -1);
		}
	}
	*max_protection = VM_PROT_ALL;
	*cur_protection = all_prot;
	*address = base;
	if (flags & VM_FLAGS_RETURN_DATA_ADDR) {
		*address += memory_address - start_memaddr;
	}
	return KERN_SUCCESS;
};

static kern_return_t mach_vm_remap_external_shared(vm_map_t target_map, mach_vm_offset_t* address, mach_vm_size_t size, mach_vm_offset_t mask, int flags, vm_map_t src_map, mach_vm_offset_t memory_address, vm_prot_t* cur_protection, vm_prot_t* max_protection, vm_inherit_t inheritance) {
	// the task's pages are the host's (the map's page size), which on arm64 can be smaller than XNU's (PAGE_SIZE):
	// rounding to XNU's would share, and replace, the task's neighbouring pages as well
	uintptr_t end_memaddr = vm_map_round_page(memory_address + size, VM_MAP_PAGE_MASK(src_map));
	uintptr_t start_memaddr = vm_map_trunc_page(memory_address, VM_MAP_PAGE_MASK(src_map));
	size_t map_size = end_memaddr - start_memaddr;
	dtape_map_shared_descriptor_t* descriptor = NULL;
	uint64_t byte_offset = 0;
	vm_prot_t vm_prot = VM_PROT_NONE;
	int prot = 0;

	// x86Sim (Speed 36): a source made of several mappings (AttributeGraph's second growth: the first growth's
	// destination is the old table's memfd followed by fresh anonymous pages) is remapped piece by piece, each piece
	// shared as it is: memfd pieces keep their memfd, so every earlier alias (the old table, still used through
	// pointers computed before a rule ran) keeps sharing pages with the new range, as on XNU.
	{
		dtape_memory_region_info_t ri;
		if (dtape_hooks->task_get_memory_region_info(src_map->dtape_task->context, start_memaddr, &ri) &&
			ri.start_address + (ri.page_count << src_map->dtape_page_shift) < end_memaddr) {
			return mach_vm_remap_external_shared_pieces(target_map, address, size, flags, src_map, memory_address, cur_protection, max_protection);
		}
	}
	kern_return_t kr = dtape_share_region(src_map, start_memaddr, map_size, &descriptor, &byte_offset, &vm_prot);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	if (vm_prot & VM_PROT_READ) prot |= PROT_READ;
	if (vm_prot & VM_PROT_WRITE) prot |= PROT_WRITE;
	if (vm_prot & VM_PROT_EXECUTE) prot |= PROT_EXEC;

	dtape_memory_flags_t memflags = dtape_memory_flag_none;
	uintptr_t hint = 0;
	if (!(flags & VM_FLAGS_ANYWHERE)) {
		memflags |= dtape_memory_flag_fixed;
		hint = vm_map_trunc_page(*address, VM_MAP_PAGE_MASK(target_map));
	}
	if (flags & VM_FLAGS_OVERWRITE) {
		memflags |= dtape_memory_flag_overwrite;
	}

	uintptr_t target_addr = dtape_hooks->task_map_file(target_map->dtape_task->context, descriptor->memfd, dtape_byte_count_to_page_count_round_up(map_size), prot, hint, byte_offset >> target_map->dtape_page_shift, memflags);
	if (!target_addr || (hint && target_addr != hint)) {
		dtape_map_shared_descriptor_release(descriptor);
		return (flags & VM_FLAGS_ANYWHERE) ? KERN_RESOURCE_SHORTAGE : KERN_NO_SPACE;
	}

	dtape_map_shared_entry_t* target_shared_entry = dtape_map_shared_entry_create(target_addr, map_size, byte_offset >> target_map->dtape_page_shift, descriptor);
	if (target_shared_entry) {
		// x86Sim: a remap over the target's own range replaces whatever entries described it
		dtape_mutex_lock(&target_map->shared_entry_lock);
		dtape_map_shared_entry_t* entry;
		dtape_map_shared_entry_t* tmp;
		DTAPE_FOREACH_OVERLAP_SAFE(entry, tmp, target_map, target_addr, map_size) {
			if (entry->address + entry->size <= target_addr || entry->address >= target_addr + map_size) {
				continue;
			}
			RB_REMOVE(dtape_map_shared_entry_head, &target_map->shared_entries, entry);
			dtape_map_shared_entry_destroy(entry);
		}
		dtape_map_insert_shared_entry_locked(target_map, target_shared_entry);
		dtape_mutex_unlock(&target_map->shared_entry_lock);
	}
	dtape_map_shared_descriptor_release(descriptor);

	*max_protection = VM_PROT_ALL;
	*cur_protection = vm_prot;
	*address = target_addr;
	if (flags & VM_FLAGS_RETURN_DATA_ADDR) {
		*address += memory_address - start_memaddr;
	}
	return KERN_SUCCESS;
};

kern_return_t mach_vm_remap_external(vm_map_t target_map, mach_vm_offset_t* address, mach_vm_size_t size, mach_vm_offset_t mask, int flags, vm_map_t src_map, mach_vm_offset_t memory_address, boolean_t copy, vm_prot_t* cur_protection, vm_prot_t* max_protection, vm_inherit_t inheritance) {
	kern_return_t kr = KERN_SUCCESS;
	vm_map_copy_t mem_copy = NULL;
	vm_map_address_t addr = 0;
	bool dealloc = false;

	// a port that is not a task port converts to a null map
	if (target_map == VM_MAP_NULL || src_map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	if (size == 0 || memory_address > UINTPTR_MAX - VM_MAP_PAGE_MASK(src_map) ||
			size > UINTPTR_MAX - VM_MAP_PAGE_MASK(src_map) - memory_address) {
		return KERN_INVALID_ARGUMENT;
	}

	// page 0 is refused as in mach_vm_map_external(), after the argument checks, as in XNU
	if (!(flags & VM_FLAGS_ANYWHERE) && *address < (uint64_t)sysconf(_SC_PAGESIZE)) {
		return KERN_INVALID_ADDRESS;
	}

	if (!copy) {
		return mach_vm_remap_external_shared(target_map, address, size, mask, flags, src_map, memory_address, cur_protection, max_protection, inheritance);
	}

	kr = vm_map_copyin(src_map, memory_address, size, FALSE, &mem_copy);
	if (kr != KERN_SUCCESS) {
		goto out;
	}

	dtape_memory_flags_t memflags = 0;
	if (!(flags & VM_FLAGS_ANYWHERE)) {
		memflags |= dtape_memory_flag_fixed;
	}
	if (flags & VM_FLAGS_OVERWRITE) {
		memflags |= dtape_memory_flag_overwrite;
	}

	// read the source region's protection BEFORE allocating the
	// destination. A fixed-overwrite copy can remap a page onto itself, so the
	// allocation below would replace the source's protection with rwx and a
	// later query would read rwx. The source must be one region spanning the
	// whole copied range; otherwise the copy keeps the old rwx/report-rw
	// behaviour. See the protection step after the copy.
	const uintptr_t src_page = (uintptr_t) sysconf(_SC_PAGESIZE);
	dtape_memory_region_info_t src_region;
	vm_prot_t src_prot = VM_PROT_NONE;
	bool src_uniform = size != 0 &&
	    dtape_hooks->task_get_memory_region_info(src_map->dtape_task->context, (uintptr_t) memory_address, &src_region) &&
	    src_region.start_address <= (uintptr_t) memory_address &&
	    src_region.start_address + src_region.page_count * src_page >= (uintptr_t) memory_address + size;
	if (src_uniform)
		src_prot = dtape_prot_from_region(src_region.protection);

	int prot = PROT_READ | PROT_WRITE;

	// TODO: properly determine when to make memory executable by looking at the protection of the source region;
	//       for now, we just always make it executable for compatibility with libobjc's trampolines
	prot |= PROT_EXEC;

	addr = dtape_hooks->task_allocate_pages(target_map->dtape_task->context, dtape_byte_count_to_page_count_round_up(size), prot, (flags & VM_FLAGS_ANYWHERE) ? 0 : *address, memflags);
	if (!addr) {
		kr = KERN_RESOURCE_SHORTAGE;
		goto out;
	}

	dealloc = true;

	kr = vm_map_copy_overwrite(target_map, addr, mem_copy, mem_copy->size, TRUE);
	if (kr != KERN_SUCCESS) {
		goto out;
	}

	dealloc = false;

	// a successful copy-out consumes the copy
	mem_copy = NULL;

	// XNU's copy keeps the source's current protection and
	// reports it as cur_protection, with the full maximum (measured on macOS
	// 15: a copy of r-x __TEXT comes back cur r-x, max rwx). The destination
	// was allocated rwx so the data could be written; tighten it to the
	// source's protection, captured above before the allocation. Only the
	// single uniform-region source is handled (libobjc's block trampolines
	// copy an r-x template and only execute it; mach_vm_read-style copies take
	// one segment). The protection is applied to exactly the destination
	// allocation [addr, addr + round_up(size)), never beyond it. Anything else
	// (a split source, an unreadable region, a failed change) keeps the old
	// behaviour: left rwx, reported rw.
	{
		const size_t dest_pages = dtape_byte_count_to_page_count_round_up(size);
		bool uniform = src_uniform;
		if (uniform) {
			int linux_prot = ((src_prot & VM_PROT_READ) ? PROT_READ : 0) |
			    ((src_prot & VM_PROT_WRITE) ? PROT_WRITE : 0) |
			    ((src_prot & VM_PROT_EXECUTE) ? PROT_EXEC : 0);
			if (linux_prot != (PROT_READ | PROT_WRITE | PROT_EXEC) &&
			    dtape_hooks->task_change_protection(target_map->dtape_task->context, addr, dest_pages, linux_prot, false) != 0)
				uniform = false; /* could not tighten: fall back, leave it rwx */
		}
		*max_protection = VM_PROT_ALL;
		*cur_protection = uniform ? src_prot : (VM_PROT_READ | VM_PROT_WRITE);
	}
	*address = addr;

out:
	if (mem_copy) {
		vm_map_copy_discard(mem_copy);
	}
	if (dealloc) {
		dtape_hooks->task_free_pages(target_map->dtape_task->context, addr, dtape_byte_count_to_page_count_round_up(size));
	}
	return kr;
};

// Code copied from xnu/osfmk/vm/vm_user.c
kern_return_t mach_vm_remap_new_external(vm_map_t target_map, mach_vm_offset_t* address, mach_vm_size_t size, mach_vm_offset_t mask, int flags, mach_port_t src_tport, mach_vm_offset_t memory_address, boolean_t copy, vm_prot_t* cur_protection, vm_prot_t* max_protection, vm_inherit_t inheritance) {
	vm_tag_t tag;
	vm_map_offset_t         map_addr;
	kern_return_t           kr;
	vm_map_t src_map;

	flags |= VM_FLAGS_RETURN_DATA_ADDR;
	VM_GET_FLAGS_ALIAS(flags, tag);

	/* filter out any kernel-only flags */
	if (flags & ~VM_FLAGS_USER_REMAP) {
		return KERN_INVALID_ARGUMENT;
	}

	if (target_map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	if ((*cur_protection & ~VM_PROT_ALL) ||
	    (*max_protection & ~VM_PROT_ALL) ||
	    (*cur_protection & *max_protection) != *cur_protection) {
		return KERN_INVALID_ARGUMENT;
	}
	if ((*max_protection & (VM_PROT_WRITE | VM_PROT_EXECUTE)) ==
	    (VM_PROT_WRITE | VM_PROT_EXECUTE)) {
		/*
		 * XXX FBDP TODO
		 * enforce target's "wx" policies
		 */
		return KERN_PROTECTION_FAILURE;
	}

	if (copy || *max_protection == VM_PROT_READ || *max_protection == VM_PROT_NONE) {
		src_map = convert_port_to_map_read(src_tport);
	} else {
		src_map = convert_port_to_map(src_tport);
	}

	if (src_map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	map_addr = (vm_map_offset_t)*address;

	// I wasn't able to find an reimplementation of vm_map_remap in darlingserver,
	// so we will use mach_vm_remap_external for the time being.
	kr = mach_vm_remap_external(target_map,
	    &map_addr,
	    size,
	    mask,
	    flags,
	    src_map,
	    memory_address,
	    copy,
	    cur_protection,    /* IN/OUT */
	    max_protection,    /* IN/OUT */
	    inheritance);

	*address = map_addr;
	vm_map_deallocate(src_map);

	if (kr == KERN_SUCCESS) {
		ipc_port_release_send(src_tport);  /* consume on success */
	}
	return kr;
};

kern_return_t mach_vm_wire_external(host_priv_t host_priv, vm_map_t map, mach_vm_offset_t start, mach_vm_size_t size, vm_prot_t access) {
	// guest-reachable through MIG.
	// Nothing is paged out of a guest's processes in a way they could notice, so wiring is accepted (as
	// vm_map_wire_kernel and vm32__task_wire here) after XNU's checks.
	if (host_priv == HOST_PRIV_NULL) {
		return KERN_INVALID_HOST;
	}
	if (map == VM_MAP_NULL || (access & ~VM_PROT_ALL) != 0 || start + size < start) {
		return KERN_INVALID_ARGUMENT;
	}
	return KERN_SUCCESS;
};

kern_return_t mach_zone_force_gc(host_t host) {
	// guest-reachable through MIG.
	if (host == HOST_NULL) {
		return KERN_INVALID_HOST;
	}
	return KERN_SUCCESS;
};

kern_return_t mach_zone_get_btlog_records(host_priv_t host, mach_zone_name_t name, zone_btrecord_array_t* recsp, mach_msg_type_number_t* recsCntp) {
	dtape_stub_safe();
	return KERN_FAILURE;
};

kern_return_t mach_zone_get_zlog_zones(host_priv_t host, mach_zone_name_array_t* namesp, mach_msg_type_number_t* namesCntp) {
	dtape_stub_safe();
	return KERN_FAILURE;
};

kern_return_t mach_zone_info(host_priv_t host, mach_zone_name_array_t* namesp, mach_msg_type_number_t* namesCntp, mach_zone_info_array_t* infop, mach_msg_type_number_t* infoCntp) {
	// guest-reachable through MIG.
	// No zone allocator to describe.
	if (host == HOST_NULL) {
		return KERN_INVALID_HOST;
	}
	return KERN_FAILURE;
};

kern_return_t mach_zone_info_for_largest_zone(host_priv_t host, mach_zone_name_t* namep, mach_zone_info_t* infop) {
	// guest-reachable through MIG.
	// No zone allocator to describe.
	if (host == HOST_NULL) {
		return KERN_INVALID_HOST;
	}
	return KERN_FAILURE;
};

kern_return_t mach_zone_info_for_zone(host_priv_t host, mach_zone_name_t name, mach_zone_info_t* infop) {
	// guest-reachable through MIG.
	// No zone allocator to describe.
	if (host == HOST_NULL) {
		return KERN_INVALID_HOST;
	}
	return KERN_FAILURE;
};

kern_return_t vm_map_page_query_internal(vm_map_t target_map, vm_map_offset_t offset, int* disposition, int* ref_count) {
	// x86Sim: reached from vm32 map_page_query (MIG); was dtape_stub_unsafe. Same answer as mach_vm_page_query().
	return mach_vm_page_query(target_map, offset, disposition, ref_count);
};

kern_return_t vm_map_purgable_control(vm_map_t map, vm_map_offset_t address, vm_purgable_t control, int* state) {
	// reached from vm32 purgable_control (MIG). Same answer as mach_vm_purgable_control().
	return mach_vm_purgable_control(map, address, control, state);
};

kern_return_t vm_map_region(vm_map_t map, vm_map_offset_t* address, vm_map_size_t* size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t* count, mach_port_t* object_name) {
	// x86Sim: vm_region/vm_region_64 MIG routines (were an abort)
	return mach_vm_region(map, address, size, flavor, info, count, object_name);
};

kern_return_t vm_map_region_recurse_64(vm_map_t map, vm_map_offset_t* address, vm_map_size_t* size, natural_t* nesting_depth, vm_region_submap_info_64_t submap_info, mach_msg_type_number_t* count) {
	// x86Sim: vm_region_recurse(_64) MIG routines (were an abort)
	return mach_vm_region_recurse(map, address, size, nesting_depth, (vm_region_recurse_info_t)submap_info, count);
};

kern_return_t vm_map_unwire(vm_map_t map, vm_map_offset_t start, vm_map_offset_t end, boolean_t user_wire) {
	dtape_stub_safe();
	return KERN_SUCCESS;
};

kern_return_t vm_map_wire_kernel(vm_map_t map, vm_map_offset_t start, vm_map_offset_t end, vm_prot_t caller_prot, vm_tag_t tag, boolean_t user_wire) {
	dtape_stub_safe();
	return KERN_SUCCESS;
};

kern_return_t vm32__task_wire(vm_map_t map, boolean_t must_wire) {
	dtape_stub_safe();
	return KERN_SUCCESS;
};

kern_return_t vm32__map_exec_lockdown(vm_map_t map) {
	// guest-reachable through MIG.
	// Nothing to lock down: accepted, as XNU does for a valid map.
	if (map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	return KERN_SUCCESS;
};

// <copied from="xnu://7195.141.2/osfmk/vm/vm_user.c">

/*
 *	mach_vm_allocate allocates "zero fill" memory in the specfied
 *	map.
 */
kern_return_t
mach_vm_allocate_external(
	vm_map_t                map,
	mach_vm_offset_t        *addr,
	mach_vm_size_t  size,
	int                     flags)
{
	vm_tag_t tag;

	VM_GET_FLAGS_ALIAS(flags, tag);
	return mach_vm_allocate_kernel(map, addr, size, flags, tag);
}

/*
 *	vm_wire -
 *	Specify that the range of the virtual address space
 *	of the target task must not cause page faults for
 *	the indicated accesses.
 *
 *	[ To unwire the pages, specify VM_PROT_NONE. ]
 */
kern_return_t
vm_wire(
	host_priv_t             host_priv,
	vm_map_t                map,
	vm_offset_t             start,
	vm_size_t               size,
	vm_prot_t               access)
{
	kern_return_t           rc;

	if (host_priv == HOST_PRIV_NULL) {
		return KERN_INVALID_HOST;
	}

	if (map == VM_MAP_NULL) {
		return KERN_INVALID_TASK;
	}

	if ((access & ~VM_PROT_ALL) || (start + size < start)) {
		return KERN_INVALID_ARGUMENT;
	}

	if (size == 0) {
		rc = KERN_SUCCESS;
	} else if (access != VM_PROT_NONE) {
		rc = vm_map_wire_kernel(map,
		    vm_map_trunc_page(start,
		    VM_MAP_PAGE_MASK(map)),
		    vm_map_round_page(start + size,
		    VM_MAP_PAGE_MASK(map)),
		    access, VM_KERN_MEMORY_OSFMK,
		    TRUE);
	} else {
		rc = vm_map_unwire(map,
		    vm_map_trunc_page(start,
		    VM_MAP_PAGE_MASK(map)),
		    vm_map_round_page(start + size,
		    VM_MAP_PAGE_MASK(map)),
		    TRUE);
	}
	return rc;
}

/*
 *	mach_vm_deallocate -
 *	deallocates the specified range of addresses in the
 *	specified address map.
 */
kern_return_t
mach_vm_deallocate(
	vm_map_t                map,
	mach_vm_offset_t        start,
	mach_vm_size_t  size)
{
	if ((map == VM_MAP_NULL) || (start + size < start)) {
		return KERN_INVALID_ARGUMENT;
	}

	if (size == (mach_vm_offset_t) 0) {
		return KERN_SUCCESS;
	}

	return vm_map_remove(map,
	           vm_map_trunc_page(start,
	           VM_MAP_PAGE_MASK(map)),
	           vm_map_round_page(start + size,
	           VM_MAP_PAGE_MASK(map)),
	           VM_MAP_REMOVE_NO_FLAGS);
}

/*
 * mach_vm_copy -
 * Overwrite one range of the specified map with the contents of
 * another range within that same map (i.e. both address ranges
 * are "over there").
 */
kern_return_t
mach_vm_copy(
	vm_map_t                map,
	mach_vm_address_t       source_address,
	mach_vm_size_t  size,
	mach_vm_address_t       dest_address)
{
	vm_map_copy_t copy;
	kern_return_t kr;

	if (map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	kr = vm_map_copyin(map, (vm_map_address_t)source_address,
	    (vm_map_size_t)size, FALSE, &copy);

	if (KERN_SUCCESS == kr) {
		if (copy) {
			assertf(copy->size == (vm_map_size_t) size, "Req size: 0x%llx, Copy size: 0x%llx\n", (uint64_t) size, (uint64_t) copy->size);
		}

		kr = vm_map_copy_overwrite(map,
		    (vm_map_address_t)dest_address,
		    copy, (vm_map_size_t) size, FALSE /* interruptible XXX */);

		if (KERN_SUCCESS != kr) {
			vm_map_copy_discard(copy);
		}
	}
	return kr;
}

/*
 * mach_vm_read -
 * Read/copy a range from one address space and return it to the caller.
 *
 * It is assumed that the address for the returned memory is selected by
 * the IPC implementation as part of receiving the reply to this call.
 * If IPC isn't used, the caller must deal with the vm_map_copy_t object
 * that gets returned.
 *
 * JMM - because of mach_msg_type_number_t, this call is limited to a
 * single 4GB region at this time.
 *
 */
kern_return_t
mach_vm_read(
	vm_map_t                map,
	mach_vm_address_t       addr,
	mach_vm_size_t  size,
	pointer_t               *data,
	mach_msg_type_number_t  *data_size)
{
	kern_return_t   error;
	vm_map_copy_t   ipc_address;

	if (map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	if ((mach_msg_type_number_t) size != size) {
		return KERN_INVALID_ARGUMENT;
	}

	error = vm_map_copyin(map,
	    (vm_map_address_t)addr,
	    (vm_map_size_t)size,
	    FALSE,              /* src_destroy */
	    &ipc_address);

	if (KERN_SUCCESS == error) {
		*data = (pointer_t) ipc_address;
		*data_size = (mach_msg_type_number_t) size;
		assert(*data_size == size);
	}
	return error;
}

/*
 * mach_vm_read_overwrite -
 * Overwrite a range of the current map with data from the specified
 * map/address range.
 *
 * In making an assumption that the current thread is local, it is
 * no longer cluster-safe without a fully supportive local proxy
 * thread/task (but we don't support cluster's anymore so this is moot).
 */

kern_return_t
mach_vm_read_overwrite(
	vm_map_t                map,
	mach_vm_address_t       address,
	mach_vm_size_t  size,
	mach_vm_address_t       data,
	mach_vm_size_t  *data_size)
{
	kern_return_t   error;
	vm_map_copy_t   copy;

	if (map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	error = vm_map_copyin(map, (vm_map_address_t)address,
	    (vm_map_size_t)size, FALSE, &copy);

	if (KERN_SUCCESS == error) {
		if (copy) {
			assertf(copy->size == (vm_map_size_t) size, "Req size: 0x%llx, Copy size: 0x%llx\n", (uint64_t) size, (uint64_t) copy->size);
		}

		error = vm_map_copy_overwrite(current_thread()->map,
		    (vm_map_address_t)data,
		    copy, (vm_map_size_t) size, FALSE);
		if (KERN_SUCCESS == error) {
			*data_size = size;
			return error;
		}
		vm_map_copy_discard(copy);
	}
	return error;
}

/*
 * mach_vm_write -
 * Overwrite the specified address range with the data provided
 * (from the current map).
 */
kern_return_t
mach_vm_write(
	vm_map_t                        map,
	mach_vm_address_t               address,
	pointer_t                       data,
	mach_msg_type_number_t          size)
{
	if (map == VM_MAP_NULL) {
		return KERN_INVALID_ARGUMENT;
	}

	return vm_map_copy_overwrite(map, (vm_map_address_t)address,
	           (vm_map_copy_t) data, size, FALSE /* interruptible XXX */);
}

/*
 * mach_destroy_memory_entry:
 *
 * Drops a reference on a memory entry and destroys the memory entry if
 * there are no more references on it.
 * NOTE: This routine should not be called to destroy a memory entry from the
 * kernel, as it will not release the Mach port associated with the memory
 * entry.  The proper way to destroy a memory entry in the kernel is to
 * call mach_memort_entry_port_release() to release the kernel's send-right on
 * the memory entry's port.  When the last send right is released, the memory
 * entry will be destroyed via ipc_kobject_destroy().
 */
void
mach_destroy_memory_entry(
	ipc_port_t      port)
{
	vm_named_entry_t        named_entry;
#if MACH_ASSERT
	assert(ip_kotype(port) == IKOT_NAMED_ENTRY);
#endif /* MACH_ASSERT */
	named_entry = (vm_named_entry_t) ip_get_kobject(port);

	named_entry_lock(named_entry);
	named_entry->ref_count -= 1;

	if (named_entry->ref_count == 0) {
		X86SIM_MSTAT(10);
		if (named_entry->dtape_descriptor) {
			// x86Sim: memfd-backed entry
			dtape_map_shared_descriptor_release(named_entry->dtape_descriptor);
			named_entry->dtape_descriptor = NULL;
		} else if (named_entry->is_sub_map) {
			vm_map_deallocate(named_entry->backing.map);
		} else if (named_entry->is_copy) {
			vm_map_copy_discard(named_entry->backing.copy);
		} else if (named_entry->is_object) {
#ifndef __DARLING__
			assert(named_entry->backing.copy->cpy_hdr.nentries == 1);
#endif // __DARLING__
			vm_map_copy_discard(named_entry->backing.copy);
		} else {
			assert(named_entry->backing.copy == VM_MAP_COPY_NULL);
		}

		named_entry_unlock(named_entry);
		named_entry_lock_destroy(named_entry);

#if VM_NAMED_ENTRY_LIST
		lck_mtx_lock_spin(&vm_named_entry_list_lock_data);
		queue_remove(&vm_named_entry_list, named_entry,
		    vm_named_entry_t, named_entry_list);
		assert(vm_named_entry_count > 0);
		vm_named_entry_count--;
		lck_mtx_unlock(&vm_named_entry_list_lock_data);
#endif /* VM_NAMED_ENTRY_LIST */

		kfree(named_entry, sizeof(struct vm_named_entry));
	} else {
		named_entry_unlock(named_entry);
	}
}

// </copied>

// <copied from="xnu://7195.141.2/osfmk/vm/vm_map.c">

void
vm_map_read_deallocate(
	vm_map_read_t      map)
{
	vm_map_deallocate((vm_map_t)map);
}

/*
 *	Routine:	convert_port_entry_to_map
 *	Purpose:
 *		Convert from a port specifying an entry or a task
 *		to a map. Doesn't consume the port ref; produces a map ref,
 *		which may be null.  Unlike convert_port_to_map, the
 *		port may be task or a named entry backed.
 *	Conditions:
 *		Nothing locked.
 */


vm_map_t
convert_port_entry_to_map(
	ipc_port_t      port)
{
	vm_map_t map;
	vm_named_entry_t        named_entry;
	uint32_t        try_failed_count = 0;

	if (IP_VALID(port) && (ip_kotype(port) == IKOT_NAMED_ENTRY)) {
		while (TRUE) {
			ip_lock(port);
			if (ip_active(port) && (ip_kotype(port)
			    == IKOT_NAMED_ENTRY)) {
				named_entry =
				    (vm_named_entry_t) ip_get_kobject(port);
				if (!(lck_mtx_try_lock(&(named_entry)->Lock))) {
					ip_unlock(port);

					try_failed_count++;
					mutex_pause(try_failed_count);
					continue;
				}
				named_entry->ref_count++;
				lck_mtx_unlock(&(named_entry)->Lock);
				ip_unlock(port);
				if ((named_entry->is_sub_map) &&
				    (named_entry->protection
				    & VM_PROT_WRITE)) {
					map = named_entry->backing.map;
#ifndef __DARLING__
					if (map->pmap != PMAP_NULL) {
						if (map->pmap == kernel_pmap) {
							panic("userspace has access "
							    "to a kernel map %p", map);
						}
						pmap_require(map->pmap);
					}
#endif // __DARLING__
				} else {
					mach_destroy_memory_entry(port);
					return VM_MAP_NULL;
				}
				vm_map_reference(map);
				mach_destroy_memory_entry(port);
				break;
			} else {
				return VM_MAP_NULL;
			}
		}
	} else {
		map = convert_port_to_map(port);
	}

	return map;
}

// </copied>
