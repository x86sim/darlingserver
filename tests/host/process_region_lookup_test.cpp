// A lookup of an address that no region covers (the normal case when a caller walks the address space) must be
// answered by PROCMAP_QUERY alone, without reading the `/proc/<pid>/maps` text: that read costs time in proportion
// to the number of mappings and is paid on the server's call loop. Without PROCMAP_QUERY, a snapshot of every mapping
// comes from one reading of the text and describes each mapping as a lookup of its address does.
//
// Process::_queryRegion(), Process::memoryRegionInfo() and Process::memoryRegionsSnapshot() are the real ones, cut out
// of src/process.cpp by tests/host/extract-static.sh into the file named by REGION_LOOKUP_INC; the helpers they call
// come from the same file (PROCESS_MAPS_INC), and Process itself and the log are stand-ins. The process looked up is
// this one.
// The bytes the lookups read from procfs are taken from `rchar` in /proc/self/io.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "procmap-query.h"

static std::atomic<bool> procmapQueryUnsupported(false);
#include REGION_CONSTS_INC
#include PROCESS_MAPS_INC

struct NullBuf : std::streambuf { int overflow(int c) override { return c; } };
static NullBuf nullBuf;
static std::ostream nullStream(&nullBuf);
static struct {
	int endLog = 0;
	std::ostream& warning() const { return nullStream; }
} processLog;

namespace DarlingServer {
	// the blocking work runs right on the calling thread here, as it does in the server outside a microthread;
	// the count tells which lookups hand their work to it
	class Thread {
	public:
		static inline int blockingRuns = 0;
		static void runBlocking(std::function<void()> fn) {
			++blockingRuns;
			fn();
		}
	};

	class Process: public std::enable_shared_from_this<Process> {
	public:
		struct MemoryRegionInfo {
			uintptr_t startAddress;
			uint64_t pageCount;
			int protection;
			uint64_t mapOffset;
			uint64_t device;
			uint64_t inode;
			bool shared;
			bool anonShared;
		};

		Process(): _pid(getpid()) {}
		~Process() {
			if (_mapsFd >= 0) {
				close(_mapsFd);
			}
		}

		MemoryRegionInfo memoryRegionInfo(uintptr_t address) const;
		uintptr_t getNextRegion(uintptr_t address) const;
		std::optional<std::vector<MemoryRegionInfo>> memoryRegionsSnapshot() const;

	private:
		pid_t _pid;
		mutable std::mutex _mapsMutex;
		mutable int _mapsFd = -1;
		bool isDead() const { return false; }
		enum class RegionQuery { found, absent, unavailable };
		RegionQuery _queryRegion(uintptr_t address, bool coveringOrNext, uintptr_t& start, uintptr_t& end, int& protection, bool& shared, uint64_t& offset, uint64_t* device = nullptr, uint64_t* inode = nullptr, bool* anonShared = nullptr) const;
		friend std::ostream& operator<<(std::ostream& out, const Process&) { return out << "process"; }
	};
}

#include REGION_LOOKUP_INC

static int fails;
#define CHECK(c, what) do { int ok_ = (c); std::printf("%s %s\n", ok_ ? "PASS" : "FAIL", what); if (!ok_) fails++; } while (0)

static long long procReadBytes() {
	std::ifstream io("/proc/self/io");
	std::string key;
	long long value;
	while (io >> key >> value) {
		if (key == "rchar:") {
			return value;
		}
	}
	return -1;
}

struct Region {
	uintptr_t start;
	uintptr_t end;
};

static std::vector<Region> ownRegions() {
	std::vector<Region> regions;
	std::ifstream file("/proc/self/maps");
	std::string line;
	while (std::getline(file, line)) {
		uintptr_t start = 0, end = 0, offset = 0;
		char perms[8];
		if (parseMapsLine(line, start, end, perms, offset) && line.find("[vsyscall]") == std::string::npos) {
			regions.push_back({start, end});
		}
	}
	return regions;
}

static bool isEfault(const DarlingServer::Process& process, uintptr_t address) {
	try {
		process.memoryRegionInfo(address);
	} catch (const std::system_error& error) {
		return error.code().value() == EFAULT;
	}
	return false;
}

int main() {
	const long page = sysconf(_SC_PAGESIZE);
	const size_t pairs = 8000;

	// `pairs` single-page mappings with a one-page hole after each
	char* area = (char*)mmap(nullptr, 2 * pairs * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(area != MAP_FAILED, "[setup] map the area");
	std::vector<uintptr_t> holes;
	for (size_t i = 0; i < pairs; i++) {
		char* hole = area + (2 * i + 1) * page;
		if (munmap(hole, page) != 0) {
			std::printf("FAIL [setup] unmap page %zu\n", i);
			return 1;
		}
		holes.push_back((uintptr_t)hole);
	}
	auto regions = ownRegions();
	std::printf("setup: %zu mappings, %zu holes\n", regions.size(), holes.size());
	CHECK(regions.size() > pairs, "[setup] the process has thousands of mappings");

	auto processReference = std::make_shared<DarlingServer::Process>();
	const DarlingServer::Process& process = *processReference;
	using DarlingServer::Thread;

	// the snapshot of every mapping: only without PROCMAP_QUERY, from one reading of the text (any kernel can run this)
	{
		int runsBefore = Thread::blockingRuns;
		CHECK(!process.memoryRegionsSnapshot(), "no snapshot while PROCMAP_QUERY has not been found missing (a lookup per address is cheap)");
		CHECK(Thread::blockingRuns == runsBefore, "... and nothing is read for it");

		// a shared anonymous mapping and a memfd mapping, as the server's memory entries are
		char* anon = (char*)mmap(nullptr, 3 * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		int memfd = memfd_create("region-lookup-test", MFD_CLOEXEC);
		CHECK(anon != MAP_FAILED && memfd >= 0 && ftruncate(memfd, 4 * page) == 0, "[setup] map shared memory");
		char* shared = (char*)mmap(nullptr, 2 * page, PROT_READ, MAP_SHARED, memfd, 2 * page);
		struct stat memfdStat;
		CHECK(shared != MAP_FAILED && fstat(memfd, &memfdStat) == 0, "[setup] map the memfd");

		procmapQueryUnsupported = true;
		runsBefore = Thread::blockingRuns;
		auto snapshot = process.memoryRegionsSnapshot();
		CHECK(snapshot.has_value(), "without PROCMAP_QUERY there is a snapshot");
		CHECK(Thread::blockingRuns == runsBefore + 1, "... read through runBlocking() once");
		bool sorted = snapshot && !snapshot->empty();
		size_t areaPages = 0;
		const DarlingServer::Process::MemoryRegionInfo* anonInfo = nullptr;
		const DarlingServer::Process::MemoryRegionInfo* memfdInfo = nullptr;
		for (size_t i = 0; snapshot && i < snapshot->size(); i++) {
			const auto& info = (*snapshot)[i];
			if (i > 0) {
				const auto& previous = (*snapshot)[i - 1];
				sorted &= previous.startAddress + previous.pageCount * page <= info.startAddress;
			}
			// (the first page of the area may have merged with a mapping before it)
			if (info.startAddress > (uintptr_t)area && info.startAddress < (uintptr_t)area + 2 * pairs * page) {
				areaPages += info.pageCount == 1 && (info.startAddress - (uintptr_t)area) % (2 * page) == 0;
			}
			if (info.startAddress == (uintptr_t)anon) {
				anonInfo = &info;
			}
			if (info.startAddress == (uintptr_t)shared) {
				memfdInfo = &info;
			}
		}
		CHECK(sorted, "the snapshot lists the mappings in address order, without overlaps");
		CHECK(areaPages == pairs - 1, "the snapshot lists every mapping of the area");
		CHECK(anonInfo && anonInfo->pageCount == 3 && anonInfo->shared && anonInfo->anonShared,
			"a shared anonymous mapping is shared and anonymous in the snapshot");
		CHECK(memfdInfo && memfdInfo->pageCount == 2 && memfdInfo->shared && !memfdInfo->anonShared &&
			memfdInfo->inode == (uint64_t)memfdStat.st_ino && memfdInfo->mapOffset == 2 * (uint64_t)page &&
			memfdInfo->protection == PROT_READ, "a memfd mapping has its inode, offset and protection in the snapshot");

		// (mappings of the area, which cannot merge with others, and the two shared ones)
		bool sameAsLookup = snapshot.has_value();
		for (size_t i = 0; snapshot && i < snapshot->size(); i++) {
			const auto& info = (*snapshot)[i];
			bool inArea = info.startAddress > (uintptr_t)area && info.startAddress < (uintptr_t)area + 2 * pairs * page;
			if (!(inArea && i % 53 == 0) && &info != anonInfo && &info != memfdInfo) {
				continue;
			}
			auto lookedUp = process.memoryRegionInfo(info.startAddress);
			sameAsLookup &= lookedUp.startAddress == info.startAddress && lookedUp.pageCount == info.pageCount &&
				lookedUp.protection == info.protection && lookedUp.mapOffset == info.mapOffset &&
				lookedUp.device == info.device && lookedUp.inode == info.inode && lookedUp.shared == info.shared &&
				lookedUp.anonShared == info.anonShared;
		}
		CHECK(sameAsLookup, "each mapping in the snapshot is described as a lookup of its address describes it");
		procmapQueryUnsupported = false;

		munmap(shared, 2 * page);
		close(memfd);
		munmap(anon, 3 * page);
	}
	{
		int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
		struct procmap_query query;
		int error = procmapQuery(fd, (uintptr_t)area, 0, query);
		close(fd);
		if (error == ENOTTY || error == EINVAL) {
			std::printf("SKIP the running kernel has no PROCMAP_QUERY\n");
			return 0;
		}
	}

	// every mapped address is reported as the text of /proc/self/maps lists it
	bool sameAsText = true;
	size_t checked = 0;
	regions = ownRegions(); // (the checks above allocated memory)
	for (const auto& region: regions) {
		if (checked++ % 7 != 0) {
			continue;
		}
		for (uintptr_t address: {region.start, region.end - 1}) {
			auto info = process.memoryRegionInfo(address);
			if (info.startAddress != region.start || info.pageCount != (region.end - region.start) / page) {
				std::printf("  mismatch at %#lx: start %#lx pages %lu\n", (unsigned long)address, (unsigned long)info.startAddress, (unsigned long)info.pageCount);
				sameAsText = false;
			}
		}
	}
	CHECK(sameAsText, "a mapped address is reported with its region's start and size");

	// an address in a hole is EFAULT, as before
	CHECK(isEfault(process, holes[0]) && isEfault(process, holes[holes.size() / 2]) && isEfault(process, holes.back()),
		"an address in a hole is reported as EFAULT");

	// ... and is answered without reading the maps text
	const long long before = procReadBytes();
	if (before < 0) {
		std::printf("SKIP /proc/self/io is not readable: cannot count the bytes read\n");
	} else {
		const size_t lookups = 400;
		const int runsBefore = Thread::blockingRuns;
		auto t0 = std::chrono::steady_clock::now();
		bool allEfault = true;
		for (size_t i = 0; i < lookups; i++) {
			allEfault &= isEfault(process, holes[(i * 19) % holes.size()]);
		}
		auto t1 = std::chrono::steady_clock::now();
		const long long readBytes = procReadBytes() - before;
		std::printf("hole lookups: %zu in %.1f ms (%.1f us each), %lld bytes read from procfs\n", lookups,
			std::chrono::duration<double, std::milli>(t1 - t0).count(),
			std::chrono::duration<double, std::micro>(t1 - t0).count() / lookups, readBytes);
		CHECK(allEfault, "every hole lookup is EFAULT");
		CHECK(readBytes < 4096, "hole lookups read no maps text");
		CHECK(Thread::blockingRuns == runsBefore, "hole lookups answered by PROCMAP_QUERY are not handed to runBlocking()");
	}

	// where PROCMAP_QUERY is not available, the text still answers (found and not found)
	procmapQueryUnsupported = true;
	int runsBefore = Thread::blockingRuns;
	bool textSame = true;
	for (size_t i = 0; i < regions.size(); i += 97) {
		auto info = process.memoryRegionInfo(regions[i].start);
		textSame &= info.startAddress == regions[i].start && info.pageCount == (regions[i].end - regions[i].start) / page;
	}
	CHECK(textSame, "without PROCMAP_QUERY a mapped address is still found in the text");
	CHECK(Thread::blockingRuns > runsBefore, "the maps text is read through runBlocking()");
	CHECK(isEfault(process, holes[1]), "without PROCMAP_QUERY a hole is still EFAULT");
	procmapQueryUnsupported = false;

	// an address in the top half of the address space is looked up in the text too (the gate area is only there)
	{
		const long long beforeGate = procReadBytes();
		CHECK(isEfault(process, (uintptr_t)1 << 63), "an address in the top half that nothing maps is EFAULT");
		if (beforeGate >= 0) {
			CHECK(procReadBytes() - beforeGate > 4096, "an address in the top half is still looked up in the maps text");
		}
	}

	// the next region after a hole comes from PROCMAP_QUERY; past the last region, from the text, through runBlocking()
	runsBefore = Thread::blockingRuns;
	CHECK(process.getNextRegion(holes[0]) == holes[0] + page, "the region after a hole is the next mapping");
	CHECK(Thread::blockingRuns == runsBefore, "a next-region lookup answered by PROCMAP_QUERY is not handed to runBlocking()");
	{
		uintptr_t textNext = 0;
		std::ifstream file("/proc/self/maps");
		std::string line;
		while (std::getline(file, line)) {
			uintptr_t start = 0, end = 0, offset = 0;
			char perms[8];
			if (parseMapsLine(line, start, end, perms, offset) && start > regions.back().start) {
				textNext = start;
				break;
			}
		}
		CHECK(process.getNextRegion(regions.back().start) == textNext, "past the last region, the text answers");
		CHECK(Thread::blockingRuns > runsBefore, "the next-region text lookup is handed to runBlocking()");
	}

	std::printf("%s\n", fails ? "FAILED" : "all checks passed");
	return fails ? 1 : 0;
}
