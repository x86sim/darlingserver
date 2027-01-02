// The frozen copies darlingserver keeps (large out-of-line data and copies of memory entries) go once nobody maps them, and
// stay while somebody does, so that the next receiver of the same bytes shares their pages.
//
// The functions are the real ones, cut out of duct-tape/src/memory.c by tests/host/extract-static.sh into the file named by
// FROZEN_COPIES_INC; the lock and the clock are stand-ins.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define LINUX_O_RDONLY O_RDONLY
#define LINUX_O_CLOEXEC O_CLOEXEC

typedef struct dtape_mutex { bool held; } dtape_mutex_t;
static dtape_mutex_t frozen_lock;
static bool dtape_mutex_try_lock(dtape_mutex_t* mutex) { return !mutex->held && (mutex->held = true); }
static void dtape_mutex_lock(dtape_mutex_t* mutex) { mutex->held = true; }
static void dtape_mutex_unlock(dtape_mutex_t* mutex) { mutex->held = false; }

// the sending task is this process
typedef void* vm_map_t;
#define KERN_SUCCESS 0
#define X86SIM_MSTAT(slot)
static uint64_t compared_bytes;
static int copyinmap(vm_map_t map, uintptr_t from, void* to, size_t size) {
	(void)map;
	compared_bytes += size;
	memcpy(to, (const void*)from, size);
	return KERN_SUCCESS;
}

static uint64_t clock_ns = 1000;
static uint64_t mach_absolute_time(void) { return clock_ns; }

static bool no_leases;
#define fcntl(fd, cmd, arg) ((cmd) == F_SETLEASE && no_leases ? -1 : fcntl(fd, cmd, arg))

#include FROZEN_COPIES_INC

#define SIZE (1 << 20)
static uint8_t data[SIZE];

static int failures;
static void check(bool ok, const char* what) {
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	failures += !ok;
}
static int kept(void) {
	int n = 0;
	for (int i = 0; i < X86SIM_FROZEN_MAX; i++) {
		n += x86sim_frozen[i].used != 0;
	}
	return n;
}
static ino_t inode(int fd) {
	struct stat st;
	return fstat(fd, &st) == 0 ? st.st_ino : 0;
}
static void sweep_later(void) {
	clock_ns += X86SIM_FROZEN_KEEP_NS + 1000;
	x86sim_frozen_sweep(clock_ns);
}

int main(void) {
	// a receiver in another process: maps the copy as a task does, closes the descriptor, writes to its memory
	memset(data, 1, SIZE);
	int fd = x86sim_frozen_fd(data, SIZE);
	ino_t first = inode(fd);
	int end[2], ready[2];
	if (fd < 0 || pipe(end) || pipe(ready)) {
		return 1;
	}
	pid_t receiver = fork();
	if (receiver == 0) {
		close(end[1]);
		for (int i = 0; i < X86SIM_FROZEN_MAX; i++) {
			if (x86sim_frozen[i].used) {
				close(x86sim_frozen[i].fd);
			}
		}
		uint8_t* m = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		close(fd);
		if (m == MAP_FAILED) {
			_exit(1);
		}
		m[0] = 9;
		char c = 0;
		if (write(ready[1], &c, 1) != 1 || read(end[0], &c, 1) != 0) {
			_exit(1);
		}
		_exit(m[0] == 9 && m[SIZE - 1] == 1 ? 0 : 1);
	}
	close(fd);
	close(end[0]);
	char c;
	check(read(ready[0], &c, 1) == 1, "a receiver maps the copy private and writes to it");

	// an older version that nobody maps
	memset(data, 2, SIZE);
	close(x86sim_frozen_fd(data, SIZE));
	x86sim_frozen_sweep(clock_ns);
	check(kept() == 2, "a copy asked for lately stays, mapped or not");
	frozen_lock.held = true;
	sweep_later();
	check(kept() == 2, "nothing goes while another thread has the copies");
	frozen_lock.held = false;
	sweep_later();
	check(kept() == 1, "a copy that nobody maps goes");

	for (int i = 0; i < 20; i++) {
		memset(data, 100 + i, SIZE);
		close(x86sim_frozen_fd(data, SIZE));
	}
	memset(data, 1, SIZE);
	fd = x86sim_frozen_fd(data, SIZE);
	check(inode(fd) == first, "the one a receiver maps stays, whatever else was copied: the same bytes get the same pages");
	sweep_later();
	check(kept() == 1, "it stays while its descriptor is on the way to a receiver");
	close(fd);

	close(end[1]);
	int status = 1;
	waitpid(receiver, &status, 0);
	check(status == 0, "the receiver's own write and the copy's bytes were both there to the end");
	sweep_later();
	check(kept() == 0 && x86sim_frozen_slots == X86SIM_FROZEN_MAX, "the copy goes after its last receiver");

	// a sender of ever new large messages that nobody keeps: the last 8 stay, not all it sent in the last 10 s
	for (int i = 0; i < 40; i++) {
		memset(data, 100 + i, SIZE);
		close(x86sim_frozen_fd(data, SIZE));
	}
	check(kept() == 8, "of copies that nobody maps only the last 8 are kept, however fast they come");

	// many mapped ones of one size that differ only near the end, where the fingerprint does not look
	int held[30];
	memset(data, 3, SIZE);
	for (int i = 0; i < 30; i++) {
		data[SIZE - 5000] = (uint8_t)(50 + i);
		held[i] = x86sim_frozen_fd(data, SIZE);
	}
	check(kept() >= 30, "copies that are mapped all stay");
	data[SIZE - 5000] = 200;
	compared_bytes = 0;
	check(x86sim_frozen_match(NULL, (uintptr_t)data, SIZE) < 0 && compared_bytes <= 8ull * SIZE, "a send is compared with no more than 8 copies of its size");
	data[SIZE - 5000] = (uint8_t)(50 + 29);
	fd = x86sim_frozen_match(NULL, (uintptr_t)data, SIZE);
	check(fd >= 0 && inode(fd) == inode(held[29]), "and still finds the one sent last");
	close(fd);
	for (int i = 0; i < 30; i++) {
		close(held[i]);
	}
	sweep_later();
	check(kept() == 0, "they all go once nobody maps them");

	// a kernel without leases cannot say who maps a copy: no more than 8 are kept
	x86sim_frozen_slots = 0;
	no_leases = true;
	for (int i = 0; i < 20; i++) {
		memset(data, 100 + i, SIZE);
		close(x86sim_frozen_fd(data, SIZE));
	}
	sweep_later();
	check(kept() == 8, "without leases the last 8 stay, as before");

	printf("%s\n", failures ? "FAILED" : "all checks passed");
	return failures ? 1 : 0;
}
