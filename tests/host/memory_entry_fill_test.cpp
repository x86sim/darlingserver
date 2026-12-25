// The copy of a region into the memfd of a memory entry must not read the pages of a process's own memory that it never
// used: reading one puts a zero page into the process (a page fault each, 131,000 for 512 MB).
//
// x86sim_zero_page() and x86sim_fill_memfd() are the real ones, cut out of duct-tape/src/memory.c by
// tests/host/extract-static.sh and built as C (memory_entry_fill.c, MEMORY_ENTRY_FILL_INC);
// Process::findUsedMemory() is the real one from src/process.cpp (FIND_USED_INC), with a stand-in Process. The process
// that is read is this one.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace DarlingServer {
	class Process {
	public:
		pid_t id() const { return getpid(); }
		bool findUsedMemory(uintptr_t start, uintptr_t end, uintptr_t& usedStart, uintptr_t& usedEnd) const;
	};
}
#include FIND_USED_INC

static bool pagemapWorks = true;
extern "C" bool test_find_used_memory(void*, uintptr_t start, uintptr_t end, uintptr_t* usedStart, uintptr_t* usedEnd) {
	return pagemapWorks && DarlingServer::Process().findUsedMemory(start, end, *usedStart, *usedEnd);
}
extern "C" int test_fill(uintptr_t start, int fd, uint64_t offset, size_t size, bool shared, uint64_t inode, bool writable);

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL: %s (line %d)\n", #c, __LINE__); exit(1); } } while (0)
static constexpr size_t page = 4096;

static long faults() {
	rusage u;
	getrusage(RUSAGE_SELF, &u);
	return u.ru_minflt;
}
static uint8_t* map(size_t size, int prot = PROT_READ | PROT_WRITE, int flags = MAP_PRIVATE | MAP_ANONYMOUS, int fd = -1) {
	void* p = mmap(nullptr, size, prot, flags | MAP_NORESERVE, fd, 0);
	CHECK(p != MAP_FAILED);
	madvise(p, size, MADV_NOHUGEPAGE);   // (a fault for each page, whatever the host's setting is)
	return static_cast<uint8_t*>(p);
}
struct Copy {
	int fd;
	long faults;
	long pages;   // that the memfd got
};
static Copy fill(const uint8_t* from, size_t size, bool shared = false, uint64_t inode = 0, bool writable = true) {
	Copy c;
	c.fd = memfd_create("copy", MFD_CLOEXEC);
	CHECK(c.fd >= 0 && ftruncate(c.fd, size) == 0);
	const long before = faults();
	CHECK(test_fill(reinterpret_cast<uintptr_t>(from), c.fd, 0, size, shared, inode, writable) == 0);
	c.faults = faults() - before;
	struct stat st;
	CHECK(fstat(c.fd, &st) == 0);
	c.pages = st.st_blocks / 8;
	return c;
}
static void checkSame(const Copy& c, size_t at, const uint8_t* bytes, size_t size) {
	std::vector<uint8_t> got(size);
	CHECK(pread(c.fd, got.data(), size, at) == static_cast<ssize_t>(size));
	CHECK(memcmp(got.data(), bytes, size) == 0);
}

int main() {
	// a large region with a few used pages: all of them are copied, and the others are not touched
	const size_t large = 512ul << 20;
	uint8_t* m = map(large);
	const std::vector<size_t> used = {0, 1, 63, 64, 65, 200, 511, 512, 513, 4096, 5000, large / page - 1};
	for (size_t p : used) {
		memset(m + p * page, int(p % 251 + 1), page);
	}
	Copy c = fill(m, large);
	printf("%ld page faults and %ld pages for 512 MB with %zu used pages\n", c.faults, c.pages, used.size());
	for (size_t p : used) {
		checkSame(c, p * page, m + p * page, page);
	}
	CHECK(c.pages == static_cast<long>(used.size()));
	CHECK(c.faults < 2000);

	// the same when the kernel doesn't tell: read as a whole
	pagemapWorks = false;
	Copy whole = fill(m, 64ul << 20);
	pagemapWorks = true;
	checkSame(whole, 0, m, 520 * page);
	CHECK(whole.pages == 11);
	munmap(m, large);

	// used throughout, and a region that ends in the middle of the scanned entries
	const size_t small = 700 * page;
	m = map(small);
	for (size_t i = 0; i < small; ++i) {
		m[i] = uint8_t(i * 31 + i / 4096);
	}
	checkSame(fill(m, small), 0, m, small);
	// never used at all
	uint8_t* empty = map(small);
	CHECK(fill(empty, small).pages == 0);

	// memory that others may have written, or that comes from a file, has contents this process never touched: it is read
	int fd = memfd_create("file", MFD_CLOEXEC);
	CHECK(fd >= 0 && write(fd, m, small) == static_cast<ssize_t>(small));
	struct stat st;
	CHECK(fstat(fd, &st) == 0);
	uint8_t* file = map(small, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd);
	checkSame(fill(file, small, false, st.st_ino), 0, m, small);
	uint8_t* shared = map(small, PROT_READ | PROT_WRITE, MAP_SHARED, fd);
	checkSame(fill(shared, small, true, st.st_ino), 0, m, small);
	// so is memory that isn't writable (the kernel's own mappings have no inode either)
	CHECK(mprotect(m, small, PROT_READ) == 0);
	checkSame(fill(m, small, false, 0, false), 0, m, small);

	puts("memory_entry_fill: ok");
	return 0;
}
