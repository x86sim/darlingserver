// A map's shared entries are pruned against the process's mappings without the entry lock held while the mappings are
// read: on a kernel without PROCMAP_QUERY each reading is the whole /proc/<pid>/maps text, and every mach_vm_map of a
// memory entry into the task waits for that lock to insert its entry. The prune reads the mappings once (the
// task_snapshot_memory_regions hook) and checks every entry against that reading; an entry inserted while the mappings
// were read is kept. Where the hook has no snapshot (PROCMAP_QUERY is there), each entry is looked up as before.
//
// dtape_map_insert_shared_entry_locked(), dtape_map_prune_shared_entries() and the checks it calls are the real ones,
// cut out of duct-tape/src/memory.c by tests/host/extract-static.sh into the file named by SHARED_ENTRY_PRUNE_INC;
// the map, its task, the lock and the hooks are stand-ins, and the process's mappings are a table.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libkern/tree.h>
#include <darlingserver/duct-tape/types.h>

#define PAGE_SHIFT 12
#define PAGE (1ULL << PAGE_SHIFT)

typedef struct dtape_mutex { bool held; } dtape_mutex_t;

typedef struct dtape_map_shared_descriptor {
	uint64_t inode;
	int refs;
} dtape_map_shared_descriptor_t;

typedef struct dtape_map_shared_entry {
	RB_ENTRY(dtape_map_shared_entry) link;
	uint64_t address;
	uint64_t size;
	uint64_t page_offset;
	dtape_map_shared_descriptor_t* descriptor;
	uint64_t generation;
} dtape_map_shared_entry_t;

typedef RB_HEAD(dtape_map_shared_entry_head, dtape_map_shared_entry) dtape_map_shared_entry_head_t;

struct dtape_task { void* context; };

struct _vm_map {
	uint32_t dtape_page_shift;
	struct dtape_task* dtape_task;
	dtape_map_shared_entry_head_t shared_entries;
	dtape_mutex_t shared_entry_lock;
	uint64_t max_entry_size;
	uint64_t last_prune_ns;
	uint64_t shared_entry_generation;
};
typedef struct _vm_map* vm_map_t;
typedef struct _vm_map dtape_map_t;

static int failures;
static void check(bool ok, const char* what) {
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	failures += !ok;
}

static uint64_t clock_ns = 10ULL * 1000 * 1000 * 1000;
static uint64_t mach_absolute_time(void) { return clock_ns; }

static struct _vm_map test_map;

static void dtape_mutex_lock(dtape_mutex_t* mutex) {
	if (mutex->held) {
		printf("FAIL: the entry lock is taken twice\n");
		exit(1);
	}
	mutex->held = true;
}
static void dtape_mutex_unlock(dtape_mutex_t* mutex) {
	if (!mutex->held) {
		printf("FAIL: the entry lock is released but not held\n");
		exit(1);
	}
	mutex->held = false;
}

static int destroyed, destroyed_under_lock;
static bool pruning;
static void dtape_map_shared_entry_destroy(dtape_map_shared_entry_t* entry) {
	entry->descriptor->refs--;
	destroyed++;
	destroyed_under_lock += pruning && test_map.shared_entry_lock.held;
	free(entry);
}
static void x86sim_rpcstat_slot(unsigned slot) { (void)slot; }

// the process's mappings, sorted by address
static dtape_memory_region_info_t mappings[16];
static size_t mapping_count;
static void map_region(uint64_t start, uint64_t pages, uint64_t inode, uint64_t offset) {
	mappings[mapping_count++] = (dtape_memory_region_info_t){
		.start_address = start, .page_count = pages, .map_offset = offset, .inode = inode,
		.protection = dtape_memory_protection_read | dtape_memory_protection_write, .shared = inode != 0,
	};
}

static bool snapshot_available = true;
static int snapshots, lookups, reads_under_lock;
static void (*while_reading)(void);

static bool region_info(void* task_context, uintptr_t address, dtape_memory_region_info_t* info) {
	(void)task_context;
	lookups++;
	reads_under_lock += test_map.shared_entry_lock.held;
	for (size_t i = 0; i < mapping_count; i++) {
		if (address >= mappings[i].start_address && address < mappings[i].start_address + (mappings[i].page_count << PAGE_SHIFT)) {
			*info = mappings[i];
			return true;
		}
	}
	return false;
}
static bool snapshot_regions(void* task_context, dtape_memory_region_info_t** out_regions, size_t* out_count) {
	(void)task_context;
	if (!snapshot_available) {
		return false;
	}
	snapshots++;
	reads_under_lock += test_map.shared_entry_lock.held;
	*out_regions = malloc((mapping_count ? mapping_count : 1) * sizeof(**out_regions));
	memcpy(*out_regions, mappings, mapping_count * sizeof(**out_regions));
	*out_count = mapping_count;
	if (while_reading) {
		while_reading();
	}
	return true;
}
static struct {
	bool (*task_get_memory_region_info)(void*, uintptr_t, dtape_memory_region_info_t*);
	bool (*task_snapshot_memory_regions)(void*, dtape_memory_region_info_t**, size_t*);
} hooks = { region_info, snapshot_regions }, *dtape_hooks = &hooks;

#include SHARED_ENTRY_PRUNE_INC

static dtape_map_shared_descriptor_t memfd_a = { .inode = 101 }, memfd_b = { .inode = 102 };

static dtape_map_shared_entry_t* insert(uint64_t address, uint64_t pages, uint64_t page_offset, dtape_map_shared_descriptor_t* descriptor) {
	dtape_map_shared_entry_t* entry = calloc(1, sizeof(*entry));
	entry->address = address;
	entry->size = pages << PAGE_SHIFT;
	entry->page_offset = page_offset;
	entry->descriptor = descriptor;
	descriptor->refs++;
	dtape_mutex_lock(&test_map.shared_entry_lock);
	dtape_map_insert_shared_entry_locked(&test_map, entry);
	dtape_mutex_unlock(&test_map.shared_entry_lock);
	return entry;
}
static bool has_entry(uint64_t address) {
	dtape_map_shared_entry_t key = { .address = address };
	return RB_FIND(dtape_map_shared_entry_head, &test_map.shared_entries, &key) != NULL;
}

// while the prune reads the mappings, another thread maps memfd_b at 0x90000 and inserts its entry, and the entry at
// 0x10000 goes (its range was shared afresh)
static void map_during_read(void) {
	map_region(0x90000, 2, memfd_b.inode, 0);
	insert(0x90000, 2, 0, &memfd_b);
	dtape_map_shared_entry_t key = { .address = 0x10000 };
	dtape_mutex_lock(&test_map.shared_entry_lock);
	dtape_map_shared_entry_t* entry = RB_FIND(dtape_map_shared_entry_head, &test_map.shared_entries, &key);
	RB_REMOVE(dtape_map_shared_entry_head, &test_map.shared_entries, entry);
	pruning = false; // (that thread destroys it under the lock)
	dtape_map_shared_entry_destroy(entry);
	pruning = true;
	dtape_mutex_unlock(&test_map.shared_entry_lock);
}

// the mappings and entries of each round: one entry per way an entry stays or goes
static void set_up(void) {
	dtape_map_shared_entry_t* entry;
	dtape_map_shared_entry_t* tmp;
	RB_FOREACH_SAFE(entry, dtape_map_shared_entry_head, &test_map.shared_entries, tmp) {
		RB_REMOVE(dtape_map_shared_entry_head, &test_map.shared_entries, entry);
		dtape_map_shared_entry_destroy(entry);
	}
	mapping_count = 0;
	destroyed = destroyed_under_lock = snapshots = lookups = reads_under_lock = 0;
	while_reading = NULL;
	clock_ns += 10ULL * 1000 * 1000 * 1000;

	map_region(0x10000, 4, memfd_a.inode, 0);           // 0x10000: memfd_a from offset 0
	map_region(0x20000, 1, 0, 0);                       // 0x20000: private memory now
	map_region(0x33000, 1, memfd_a.inode, 3 * PAGE);    // 0x30000: the first 3 pages were unmapped
	map_region(0x40000, 2, memfd_b.inode, 0);           // 0x40000: another memfd now
	map_region(0x50000, 2, memfd_a.inode, 8 * PAGE);    // 0x50000: memfd_a, at another offset now
	map_region(0x61000, 1, memfd_a.inode, 1 * PAGE);    // 0x60000: only the page after the entry is mapped
	// 0x70000: nothing maps it

	insert(0x1000, 1, 0, &memfd_a);   // gone: below the first mapping
	insert(0x10000, 4, 0, &memfd_a);  // still mapped
	insert(0x14000, 1, 4, &memfd_a);  // gone: starts where the mapping of 0x10000 ends (memfd_a would be at offset 4 there)
	insert(0x20000, 1, 0, &memfd_a);  // gone: private memory
	insert(0x30000, 4, 0, &memfd_a);  // kept: its last page is still memfd_a at that offset
	insert(0x40000, 2, 0, &memfd_a);  // gone: another memfd
	insert(0x50000, 2, 0, &memfd_a);  // gone: another offset
	insert(0x60000, 1, 0, &memfd_a);  // gone: the mapping after it does not cover it
	insert(0x70000, 3, 0, &memfd_a);  // gone: unmapped
}

static void check_round(const char* how) {
	char what[160];
	snprintf(what, sizeof(what), "%s: entries still mapped at either end stay", how);
	check(has_entry(0x10000) && has_entry(0x30000), what);
	snprintf(what, sizeof(what), "%s: entries of private memory, another memfd, another offset or a hole go", how);
	check(!has_entry(0x1000) && !has_entry(0x14000) && !has_entry(0x20000) && !has_entry(0x40000) && !has_entry(0x50000) &&
		!has_entry(0x60000) && !has_entry(0x70000), what);
	snprintf(what, sizeof(what), "%s: the entries that go release their memfd", how);
	check(destroyed == 7 && memfd_a.refs == 2, what);
}

int main(void) {
	test_map.dtape_page_shift = PAGE_SHIFT;
	static struct dtape_task task;
	test_map.dtape_task = &task;
	RB_INIT(&test_map.shared_entries);

	// with a snapshot of the mappings
	set_up();
	while_reading = map_during_read;
	pruning = true;
	dtape_map_prune_shared_entries(&test_map);
	pruning = false;
	check(has_entry(0x30000) && !has_entry(0x10000), "snapshot: an entry that went while the mappings were read is not looked at");
	check(!has_entry(0x1000) && !has_entry(0x14000) && !has_entry(0x20000) && !has_entry(0x40000) && !has_entry(0x50000) &&
		!has_entry(0x60000) && !has_entry(0x70000), "snapshot: entries of private memory, another memfd, another offset or a hole go");
	check(destroyed == 8 && memfd_a.refs == 1 && memfd_b.refs == 1, "snapshot: the entries that go release their memfd");
	check(snapshots == 1 && lookups == 0, "snapshot: the mappings are read once, with no lookup per entry");
	check(reads_under_lock == 0, "snapshot: the entry lock is not held while the mappings are read");
	check(destroyed_under_lock == 0, "snapshot: the entries that go are destroyed after the entry lock is released");
	check(has_entry(0x90000), "snapshot: an entry inserted while the mappings were read stays");
	check(!test_map.shared_entry_lock.held, "snapshot: the entry lock is released");

	// a second prune within DTAPE_PRUNE_INTERVAL_NS reads nothing
	snapshots = lookups = 0;
	clock_ns += DTAPE_PRUNE_INTERVAL_NS / 2;
	dtape_map_prune_shared_entries(&test_map);
	check(snapshots == 0 && lookups == 0, "a prune within the interval reads nothing");

	// the entry inserted during the last reading is checked by the next prune
	clock_ns += DTAPE_PRUNE_INTERVAL_NS;
	while_reading = NULL;
	mapping_count--;
	dtape_map_prune_shared_entries(&test_map);
	check(!has_entry(0x90000), "the next prune drops that entry once it is unmapped");

	// without a snapshot (PROCMAP_QUERY makes a lookup per address cheap): one lookup per end, as before
	set_up();
	snapshot_available = false;
	dtape_map_prune_shared_entries(&test_map);
	check_round("lookups");
	check(snapshots == 0 && lookups >= 9, "lookups: each entry is looked up");
	snapshot_available = true;

	// a server without the hook looks each entry up
	set_up();
	hooks.task_snapshot_memory_regions = NULL;
	dtape_map_prune_shared_entries(&test_map);
	check_round("no hook");
	hooks.task_snapshot_memory_regions = snapshot_regions;

	// a process with no mappings at all: every entry goes
	set_up();
	mapping_count = 0;
	dtape_map_prune_shared_entries(&test_map);
	check(RB_EMPTY(&test_map.shared_entries) && destroyed == 9, "no mappings: every entry goes");

	printf("%s\n", failures ? "FAILED" : "all checks passed");
	return failures ? 1 : 0;
}
