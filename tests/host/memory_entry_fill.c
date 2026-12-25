// The C side of memory_entry_fill_test.cpp: the real x86sim_zero_page() and x86sim_fill_memfd() with stand-ins for what they use
#define _GNU_SOURCE
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/uio.h>
#include <unistd.h>

typedef int kern_return_t;
#define KERN_SUCCESS 0
#define KERN_INVALID_ADDRESS 1
#define KERN_RESOURCE_SHORTAGE 6
enum { dtape_memory_protection_read = 1, dtape_memory_protection_write = 2 };
typedef struct { uint64_t inode; int protection; bool shared; } dtape_memory_region_info_t;
struct task { void* context; };
typedef struct { struct task* dtape_task; } *vm_map_t;

bool test_find_used_memory(void* context, uintptr_t start, uintptr_t end, uintptr_t* used_start, uintptr_t* used_end);
static const struct { bool (*task_find_used_memory)(void*, uintptr_t, uintptr_t, uintptr_t*, uintptr_t*); } hooks = { test_find_used_memory }, *dtape_hooks = &hooks;
static kern_return_t copyinmap(vm_map_t map, uintptr_t from, void* to, size_t size) {
	struct iovec local = { to, size }, remote = { (void*)from, size };
	(void)map;
	return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
}
#include MEMORY_ENTRY_FILL_INC

int test_fill(uintptr_t start, int fd, uint64_t offset, size_t size, bool shared, uint64_t inode, bool writable) {
	struct task task = { NULL };
	__typeof__(*(vm_map_t)0) map = { &task };
	dtape_memory_region_info_t region = { inode, dtape_memory_protection_read | (writable ? dtape_memory_protection_write : 0), shared };
	return x86sim_fill_memfd(&map, start, fd, offset, size, &region);
}
