// Mach port channels of kqueues, both ends real: libkqueue's src/linux/machport.c (kqchan_channel_client.c) against the base
// and Mach port parts of src/kqchan.cpp and Process::postToKqchan(), with ports, processes and microthreads as stand-ins. Every test runs on
// a channel with an eventfd and on one with a socket pair; a message that arrives twice, never, or changed is a failure.
// Usage: kqchan_channel_test [seconds of the stress test, 2]. BREAK=<n> in run-host.sh breaks one rule of the channel on purpose.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __SANITIZE_THREAD__
#include <sanitizer/tsan_interface.h>
#endif

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreorder"
#include <darlingserver/kqchan.hpp>
#pragma GCC diagnostic pop
#include <darlingserver/rpc.h>
#include "kqchan_channel_client.h"

static std::atomic<int> fails{0};
#define CHECK(c, what) do { bool ok_ = (c); if (!ok_) { std::printf("FAIL %s: %s\n", kind, what); fails++; } } while (0)
static const char* kind = "";
static const char* volatile scenario = "start";
// a scenario that hangs is a failure, too
#define RUN(call, limit) do { scenario = #call; alarm(limit); call; alarm(0); } while (0)
static void hangs(int) {
	char text[200];
	(void)!write(1, text, snprintf(text, sizeof(text), "FAIL %s: %s hangs\n", kind, scenario));
	_exit(1);
}
static bool askForSockets = false;   // the client's request for an eventfd is ignored, as by an old server
static std::atomic<bool> inlineMode{false}; // microthreads run at once, on the thread that schedules them
static std::atomic<int> processesEnded{0};
static bool serverRefuses = false, descriptorLost = false; // what becomes of an open
using Clock = std::chrono::steady_clock;

static void shake() {
	static thread_local std::minstd_rand random(std::hash<std::thread::id>{}(std::this_thread::get_id()));
	if (random() % 4 == 0) {
		std::this_thread::sleep_for(std::chrono::microseconds(random() % 60));
	}
}

// jobs in order on one thread (the server's receive loop) or on some (its microthreads, in any order)
class Jobs {
	std::mutex _mutex;
	std::condition_variable _changed;
	std::deque<std::function<void()>> _jobs;
	int _running = 0;
public:
	explicit Jobs(int threads) {
		for (int i = 0; i < threads; i++) {
			std::thread([this] {
				for (;;) {
					std::unique_lock lock(_mutex);
					_changed.wait(lock, [&] { return !_jobs.empty(); });
					auto job = std::move(_jobs.front());
					_jobs.pop_front();
					_running++;
					lock.unlock();
					shake();
					job();
					job = nullptr;
					lock.lock();
					_running--;
					_changed.notify_all();
				}
			}).detach();
		}
	}
	void add(std::function<void()> job) {
		std::scoped_lock lock(_mutex);
		_jobs.push_back(std::move(job));
		_changed.notify_all();
	}
	bool idle() {
		std::scoped_lock lock(_mutex);
		return _jobs.empty() && _running == 0;
	}
};
static Jobs& receiveLoop() { static auto* jobs = new Jobs(1); return *jobs; }
static Jobs& microthreads() { static auto* jobs = new Jobs(3); return *jobs; }

// a port: a queue of numbers, and the knote that watches it
struct Port {
	std::recursive_mutex mutex; // in inlineMode the server works within sendTo()
	std::deque<uint32_t> queue;
	dtape_kqchan_mach_port* knote = nullptr;
};
struct dtape_kqchan_mach_port {
	Port* port;
	void (*callback)(void*);
	void* context;
};
// run once: after a receive has taken its message and before it writes it; within a modify
static std::function<void()> onFill, onModify;
extern "C" { void (*volatile beforeTake)(void); }
static std::mutex portsMutex;
static std::map<uint32_t, std::unique_ptr<Port>> ports;
static Port& portOf(uint32_t name) {
	std::scoped_lock lock(portsMutex);
	auto& port = ports[name];
	if (!port) {
		port = std::make_unique<Port>();
	}
	return *port;
}
static void sendTo(uint32_t name, uint32_t value) {
	Port& port = portOf(name);
	std::scoped_lock lock(port.mutex);
	port.queue.push_back(value);
	if (port.knote && port.knote->callback) {
		port.knote->callback(port.knote->context);
	}
}
// the port says that it has something, but another receiver is faster
static void falseAlarm(uint32_t name) {
	Port& port = portOf(name);
	std::scoped_lock lock(port.mutex);
	port.knote->callback(port.knote->context);
}
static dtape_kqchan_mach_port_t* dtape_kqchan_mach_port_create(void*, uint32_t name, uint64_t, uint64_t, uint64_t, void (*callback)(void*), void* context) {
	auto* knote = new dtape_kqchan_mach_port{&portOf(name), callback, context};
	std::scoped_lock lock(knote->port->mutex);
	knote->port->knote = knote;
	return knote;
}
static void dtape_kqchan_mach_port_disable_notifications(dtape_kqchan_mach_port_t* knote) {
	std::scoped_lock lock(knote->port->mutex);
	knote->callback = nullptr;
}
static void dtape_kqchan_mach_port_destroy(dtape_kqchan_mach_port_t* knote) {
	{
		std::scoped_lock lock(knote->port->mutex);
		if (knote->port->knote == knote) {
			knote->port->knote = nullptr;
		}
	}
	delete knote;
}
static void dtape_kqchan_mach_port_modify(dtape_kqchan_mach_port_t*, uint64_t, uint64_t, uint64_t) {
	if (onModify) {
		std::exchange(onModify, nullptr)();
	}
}
static bool dtape_kqchan_mach_port_has_events(dtape_kqchan_mach_port_t* knote) {
	std::scoped_lock lock(knote->port->mutex);
	return !knote->port->queue.empty();
}
extern "C" void x86sim_rpcstat_slot(unsigned) {}

namespace DarlingServer {
class Process: public Loggable, public std::enable_shared_from_this<Process> {
public:
	std::shared_mutex _rwlock;
	std::unordered_map<uintptr_t, std::shared_ptr<Kqchan>> _kqchannels;
	void* _dtapeTask = nullptr;
	std::atomic<bool> exec{false};
	std::atomic<bool> memoryGone{false};
	std::atomic<int> eventsWritten{0};
	std::atomic<int> accesses{0};
	std::function<void()> onAnswer; // runs once, when an event is written into a knote

	static std::shared_ptr<Process>& current() { static auto* process = new std::shared_ptr<Process>(std::make_shared<Process>()); return *process; }
	bool readMemory(uintptr_t address, void* to, size_t size) {
		accesses++;
		if (size == 4) {
			*(uint32_t*)to = __atomic_load_n((uint32_t*)address, __ATOMIC_SEQ_CST);
		} else {
			memcpy(to, (void*)address, size);
		}
		return true;
	}
	bool readMemory(uintptr_t address, void* to, size_t size) const { return const_cast<Process*>(this)->readMemory(address, to, size); }
	bool writeMemory(uintptr_t address, const void* from, size_t size) {
		accesses++;
		shake();
		if (size == sizeof(dserver_kqchan_reply_mach_port_read_t)) {
			eventsWritten++;
		}
		if (memoryGone) {
			return false;
		}
		if (size == sizeof(dserver_kqchan_reply_mach_port_read_t) && onAnswer) {
			std::exchange(onAnswer, nullptr)();
		}
		if (size == 4) {
			__atomic_store_n((uint32_t*)address, *(const uint32_t*)from, __ATOMIC_SEQ_CST);
		} else {
			memcpy((void*)address, from, size);
		}
		return true;
	}
	bool isDead() const { return false; }
	bool execPending() const { return exec; }
	pid_t id() const { return 0; }
	void logToStream(Log::Stream& stream) const override { stream << "[process]"; }
	void registerKqchan(std::shared_ptr<Kqchan>);
	void unregisterKqchan(std::shared_ptr<Kqchan>);
	void postToKqchan(const std::vector<uint8_t>& message);
	std::vector<std::shared_ptr<Kqchan>> takeOldImageKqchannelsLocked();
	size_t channels() { std::shared_lock lock(_rwlock); return _kqchannels.size(); }
};

class Thread {
public:
	pid_t nsid;
	explicit Thread(pid_t id): nsid(id) {}
	std::shared_ptr<Process> process() const { return Process::current(); }
	void impersonate(std::shared_ptr<Thread>) {}
	static std::shared_ptr<Thread> currentThread() { return std::make_shared<Thread>(0); }
	static void kernelAsync(std::function<void()> job) {
		if (inlineMode) {
			job();
		} else {
			microthreads().add(std::move(job));
		}
	}
	bool fillMachPortChannel(dtape_kqchan_mach_port_t* knote, dserver_kqchan_reply_mach_port_read_t* reply, uint64_t buffer, uint64_t, bool) {
		uint32_t value;
		{
			std::scoped_lock lock(knote->port->mutex);
			if (knote->port->queue.empty()) {
				return false;
			}
			value = knote->port->queue.front();
			knote->port->queue.pop_front();
		}
		if (onFill) {
			std::exchange(onFill, nullptr)();
		}
		Process::current()->writeMemory(buffer, &value, sizeof(value));
		reply->kev.ext[0] = buffer;
		reply->kev.ext[1] = sizeof(value);
		return true;
	}
};
struct ThreadRegistry {
	std::optional<std::shared_ptr<Thread>> lookupEntryByNSID(pid_t id) { return std::make_shared<Thread>(id); }
};
static ThreadRegistry& threadRegistry() { static ThreadRegistry registry; return registry; }

// the monitors of the channels with sockets, as Server::start() dispatches them
class Server {
public:
	int _epollFD = epoll_create1(EPOLL_CLOEXEC);
	int _wakeupFD = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	std::vector<std::shared_ptr<Monitor>> _monitors, _monitorsWaitingToDie;
	std::mutex _monitorsLock;

	static Server& sharedInstance() {
		static auto* server = new Server();
		return *server;
	}
	Server() {
		std::thread([this] {
			for (;;) {
				struct epoll_event events[16];
				int ready = epoll_wait(_epollFD, events, 16, 5);
				for (int i = 0; i < ready; ++i) {
					std::shared_ptr<Monitor> alive;
					{
						std::scoped_lock lock(_monitorsLock);
						for (const auto& monitor: _monitors) {
							if (monitor.get() == events[i].data.ptr) {
								alive = monitor;
							}
						}
					}
					if (alive) {
						alive->_callback(alive, static_cast<Monitor::Event>(events[i].events & (EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLRDHUP)));
					}
				}
			}
		}).detach();
	}
	void addMonitor(std::shared_ptr<Monitor>);
	void removeMonitor(std::shared_ptr<Monitor>);
};
}; // namespace DarlingServer

DarlingServer::Log::Stream& DarlingServer::Log::Stream::operator<<(const Loggable& loggable) {
	loggable.logToStream(*this);
	return *this;
};

// The thread sanitizer does not see that the two descriptors are one eventfd: what was written before an addition is seen by who
// takes it (takeCount() in kqchan_channel_client.c)
extern "C" { char eventfdOrder; }
static int addTo(int fd, uint64_t count) {
#ifdef __SANITIZE_THREAD__
	__tsan_release(&eventfdOrder);
#endif
	return write(fd, &count, sizeof(count)) == sizeof(count) ? 0 : -1;
}
#define eventfd_write addTo
static int endProcess(pid_t, int) { return ++processesEnded; }
#define kill endProcess
using namespace DarlingServer;
static Log processLog("process");
#include MONITOR_REGISTRATION_INC
#include KQCHAN_INC
#undef kill

// what libsystem_kernel does for the client
extern "C" int _dserver_rpc_kqchan_mach_port_open_4libkqueue(uint32_t port, void* buffer, uint64_t size, uint64_t flags, int* descriptor) {
	// as Call::KqchanMachPortOpen::processCall(); an old server had no second half of the flags
	auto process = Process::current();
	auto channel = std::make_shared<Kqchan::MachPort>(process, port, (uintptr_t)buffer, size, static_cast<uint32_t>(flags), askForSockets ? 0 : static_cast<uint32_t>(flags >> 32));
	if (serverRefuses) {
		return -3; // ESRCH
	}
	*descriptor = channel->setup();
	process->registerKqchan(channel);
	if (descriptorLost) {
		close(*descriptor);
		return -94; // EBADMSG
	}
	return 0;
}
#ifndef OLD_KERNEL_LIBRARY
extern "C" void _dserver_rpc_kqchan_post_4libkqueue(uint32_t channel, const volatile void* state, const void* request, unsigned long size) {
	dserver_rpc_call_kqchan_post_t head = {};
	head.header.number = dserver_callnum_kqchan_post;
	head.channel = channel;
	head.shared_state = (uintptr_t)state;
	std::vector<uint8_t> message(sizeof(head) + size);
	memcpy(message.data(), &head, sizeof(head));
	memcpy(message.data() + sizeof(head), request, size);
	if (inlineMode) {
		Process::current()->postToKqchan(message);
	} else {
		receiveLoop().add([message = std::move(message)] { Process::current()->postToKqchan(message); });
	}
}
#endif
extern "C" int _wait_readable_4libkqueue(int fd, const struct timespec*) {
	struct pollfd wait = { fd, POLLIN, 0 };
	// nobody answers that late: a lost wake-up
	if (poll(&wait, 1, 8000) == 0) {
		std::printf("FAIL %s: an answer never came\n", kind);
		std::fflush(stdout);
		std::_Exit(1);
	}
	return 1;
}

static bool settled(size_t channels) {
	for (int i = 0; i < 4000; i++) {
		if (receiveLoop().idle() && microthreads().idle() && Process::current()->channels() == channels) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return false;
}
static uint32_t nextPort = 1;

// Many ports, senders and waiting threads at once: each message comes once, unchanged, and for EV_DISPATCH in order.
static long stress(double seconds, bool dispatch, int portCount, int receivers) {
	struct kqueue* kq = cl_kqueue();
	std::vector<struct knote*> knotes;
	std::map<struct knote*, int> indexOf;
	uint32_t first = nextPort;
	nextPort += portCount;
	for (int i = 0; i < portCount; i++) {
		knotes.push_back(cl_add(kq, first + i, dispatch));
		indexOf[knotes.back()] = i;
	}
	std::vector<std::atomic<uint32_t>> sent(portCount), received(portCount);
	std::vector<std::vector<uint8_t>> seen(portCount, std::vector<uint8_t>(4000000 / portCount));
	std::atomic<bool> sending{true}, receiving{true};
	std::atomic<long> total{0}, queued{0};
	std::vector<std::thread> threads, waiters;
	for (int s = 0; s < 3; s++) {
		threads.emplace_back([&, s] {
			std::minstd_rand random(s + 1);
			while (sending) {
				if (queued - total > 20 * portCount) {
					std::this_thread::sleep_for(std::chrono::microseconds(50));
					continue;
				}
				// each port has one sender, so its numbers are in order
				int port = (random() % ((portCount + 2 - s) / 3)) * 3 + s;
				for (int burst = random() % 4; burst >= 0 && sent[port] + 1 < seen[port].size(); burst--) {
					queued++;
					sendTo(first + port, ++sent[port]);
				}
				shake();
			}
		});
	}
	for (int r = 0; r < receivers; r++) {
		waiters.emplace_back([&] {
			struct cl_event events[8];
			while (receiving) {
				int n = cl_wait(kq, 20, events, 8);
				for (int i = 0; i < n; i++) {
					int port = indexOf[events[i].knote];
					uint32_t value = events[i].value;
					CHECK(value > 0 && value <= sent[port], "a message that was never sent");
					CHECK(++seen[port][value] == 1, "a message twice");
					if (dispatch) {
						CHECK(received[port] + 1 == value, "messages out of order");
						shake();
						CHECK(*events[i].message == value, "a message was overwritten while its receiver had it");
					}
					received[port]++;
					total++;
					if (dispatch) {
						cl_enable(events[i].knote);
					}
				}
			}
		});
	}
	std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
	sending = false;
	for (auto& thread: threads) {
		thread.join();
	}
	long all = 0;
	for (auto& count: sent) {
		all += count;
	}
	auto last = Clock::now();
	for (long before = total; total < all && Clock::now() - last < std::chrono::seconds(3);) {
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		if (before != total) {
			before = total;
			last = Clock::now();
		}
	}
	CHECK(total == all, "messages are left in ports that nobody was woken for");
	receiving = false;
	for (auto& thread: waiters) {
		thread.join();
	}
	for (auto* knote: knotes) {
		cl_delete(knote, 0);
	}
	CHECK(settled(0), "a channel is left after its knote");
	return total;
}

// What the server adds while the client waits for something else must not be lost: here all of it is there at once.
static void merged() {
	struct kqueue* kq = cl_kqueue();
	struct knote* knote = cl_add(kq, nextPort, 0);
	struct cl_event event;
	CHECK(settled(1), "the channel is there");
	sendTo(nextPort, 1); // nobody waits: a notification
	CHECK(settled(1), "the notification is sent");
	inlineMode = true;
	CHECK(cl_modify(knote) == 0, "a modify works"); // takes the notification and its answer
	CHECK(cl_wait(kq, 0, &event, 1) == 1 && event.value == 1, "the notification taken with a modify's answer brings the message");
	sendTo(nextPort, 2);
	sendTo(nextPort, 3);
	for (uint32_t value = 2; value <= 3; value++) {
		CHECK(cl_wait(kq, 0, &event, 1) == 1 && event.value == value, "each message that is there comes without waiting");
	}
	CHECK(cl_wait(kq, 0, &event, 1) == 0, "no more events than messages");
	// another receiver was faster: the read finds nothing, and nothing is written
	sendTo(nextPort, 9);
	portOf(nextPort).queue.clear();
	int written = Process::current()->eventsWritten;
	CHECK(cl_wait(kq, 0, &event, 1) == 0 && Process::current()->eventsWritten == written, "a read that finds nothing is no event");
	// another waiter finds the event gone
	sendTo(nextPort, 4);
	cl_disable(knote);
	CHECK(cl_wait(kq, 0, &event, 1) == 0, "a disabled knote reports nothing");
	cl_enable(knote);
	CHECK(cl_wait(kq, 0, &event, 1) == 1 && event.value == 4, "it reports what came meanwhile once it is enabled");
	inlineMode = false;
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
	nextPort++;
}

// A message that arrives while a read is answered: its notification is taken with the answer, and a thread that waits
// already has to hear of it.
static void notifiedWithAnswer() {
	struct kqueue* kq = cl_kqueue();
	uint32_t port = nextPort++;
	struct knote* knote = cl_add(kq, port, 1);
	CHECK(settled(1), "the channel is there");
	struct cl_event event;
	for (uint32_t round = 0; round < 300; round++) {
		sendTo(port, 2 * round + 1);
		std::thread sender([&] { shake(); sendTo(port, 2 * round + 2); });
		for (uint32_t i = 1; i <= 2; i++) {
			int n = 0;
			for (auto end = Clock::now() + std::chrono::seconds(3); n == 0 && Clock::now() < end;) {
				n = cl_wait(kq, 100, &event, 1);
			}
			CHECK(n == 1 && event.value == 2 * round + i, "both messages come");
			if (n) {
				cl_enable(knote);
			}
		}
		sender.join();
		if (fails) {
			break;
		}
	}
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

// The same while other threads sleep in the wait already: what the first takes is no longer in the eventfd for them. Whoever gets a
// message here does not wait again before the round is over, so the other has to be woken for the second one.
static void mergedWhileOthersWait() {
	struct kqueue* kq = cl_kqueue();
	uint32_t port = nextPort++;
	struct knote* knote = cl_add(kq, port, 0);
	CHECK(settled(1), "the channel is there");
	Process::current()->exec = true; // no inline events: every message is a notification and a read
	inlineMode = true;
	std::mutex mutex;
	std::condition_variable changed;
	uint32_t round = 0, got = 0;
	std::atomic<bool> done{false};
	std::vector<std::thread> waiters;
	for (int i = 0; i < 2; i++) {
		waiters.emplace_back([&] {
			struct cl_event event;
			while (!done) {
				if (cl_wait(kq, 6000, &event, 1) == 1) {
					std::unique_lock lock(mutex);
					uint32_t mine = round;
					got++;
					changed.notify_all();
					changed.wait(lock, [&] { return round != mine || done; });
				}
			}
		});
	}
	for (uint32_t i = 1; i <= 400 && !fails; i++) {
		Process::current()->onAnswer = [&] { sendTo(port, 2 * i); };
		sendTo(port, 2 * i - 1);
		std::unique_lock lock(mutex);
		bool both = changed.wait_for(lock, std::chrono::seconds(3), [&] { return got == 2; });
		CHECK(both, "a thread that waits is woken for a notification that another took with its answer");
		got = 0;
		round++;
		changed.notify_all();
	}
	done = true;
	Process::current()->onAnswer = nullptr;
	sendTo(port, 1);
	sendTo(port, 1);
	changed.notify_all();
	for (auto& thread: waiters) {
		thread.join();
	}
	inlineMode = false;
	Process::current()->exec = false;
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

// A thread that sleeps in the wait of its own.
struct Sleeper {
	struct kqueue* kq;
	struct cl_event event = {};
	int got = 0;
	std::thread thread;
	explicit Sleeper(struct kqueue* kq): kq(kq), thread([this] { got = cl_wait(this->kq, 2000, &event, 1); }) {
		while (!cl_sleeping(kq)) {
			std::this_thread::yield();
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(3)); // (from the list of waiters into epoll_wait())
	}
	bool gets(uint32_t value) {
		thread.join();
		return got == 1 && event.value == value;
	}
};
static uint32_t hookPort;

// What a thread takes together with the event it returns with is in no descriptor any more: other threads that sleep in the
// wait, or come to it, have to be woken for it. Here nobody else sleeps; whether somebody would be woken is asked instead.
static void othersHear() {
	struct cl_event event;
	// (by socket a notification that comes with a modify's answer stays behind it, or is taken before it as any other)
	for (int way = 0; way < (*kind == 's' ? 2 : 3); way++) {
		struct kqueue* kq = cl_kqueue();
		uint32_t port = hookPort = nextPort++;
		struct knote* knote = cl_add(kq, port, 0);
		CHECK(settled(1), "the channel is there");
		if (way == 0) { // the second message comes while the first one is being taken: a notification with an event
			Sleeper sleeper(kq);
			inlineMode = true;
			beforeTake = [] { sendTo(hookPort, 2); };
			sendTo(port, 1);
			CHECK(sleeper.gets(1), "the first message comes");
			CHECK(cl_wouldWake(kq), "a notification taken with an event wakes another thread");
		} else if (way == 1) { // both come before the thread is back: the server's `wanted`
			Sleeper sleeper(kq);
			inlineMode = true;
			cl_lock(kq);
			sendTo(port, 1);
			sendTo(port, 2);
			cl_unlock(kq);
			CHECK(sleeper.gets(1), "the first message comes");
			CHECK(cl_wouldWake(kq), "an event the server wants to be read wakes another thread");
		} else { // a notification with a modify's answer
			inlineMode = true;
			beforeTake = [] { sendTo(hookPort, 2); };
			CHECK(cl_modify(knote) == 0, "a modify works");
			CHECK(cl_wouldWake(kq), "a notification taken by a modify wakes another thread");
			// the same once it is enabled again: the wake-up of before is used up by then
			cl_disable(knote);
			CHECK(cl_wait(kq, 0, &event, 1) == 0 && !cl_wouldWake(kq), "a disabled knote reports nothing and wakes nobody");
			cl_enable(knote);
			CHECK(cl_wouldWake(kq), "an enabled knote with an event taken before wakes another thread");
		}
		CHECK(cl_wait(kq, 0, &event, 1) == 1 && event.value == 2, "the message comes");
		inlineMode = false;
		cl_delete(knote, 0);
		CHECK(settled(0), "the server drops the channel");
	}
}

// Steps that are taken together are each counted: the client would wait for the missing one for ever.
static void stepsTogether() {
	struct kqueue* kq = cl_kqueue();
	uint32_t port = nextPort++;
	struct knote* knote = cl_add(kq, port, 0);
	CHECK(settled(1), "the channel is there");
	Sleeper sleeper(kq);
	inlineMode = true;
	cl_lock(kq);
	falseAlarm(port);
	sendTo(port, 1);
	cl_unlock(kq);
	CHECK(sleeper.gets(1), "the message after a false alarm comes");
	inlineMode = false;
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

// While the server receives an event for a knote, a modify must not let it receive another one into the same buffer, and a
// deletion must not end: the knote's memory is freed after it.
static void duringReceive() {
	for (int way = 0; way < 2; way++) {
		struct kqueue* kq = cl_kqueue();
		uint32_t port = nextPort++;
		struct knote* knote = cl_add(kq, port, 0);
		CHECK(settled(1), "the channel is there");
		std::atomic<bool> receiving{false}, goOn{false}, deleted{false};
		onFill = [&] {
			receiving = true;
			while (!goOn) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		};
		Sleeper sleeper(kq);
		sendTo(port, 1);
		while (!receiving) {
			std::this_thread::yield();
		}
		if (way == 0) {
			onModify = [&] { sendTo(port, 2); };
			std::thread modifier([&] { cl_modify(knote); });
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			CHECK(portOf(port).queue.size() == 1, "no second message is received over the first");
			goOn = true;
			modifier.join();
			struct cl_event event;
			CHECK(sleeper.gets(1), "the message that was being received comes first");
			CHECK(cl_wait(kq, 2000, &event, 1) == 1 && event.value == 2, "then the one that came meanwhile");
			cl_delete(knote, 0);
		} else {
			std::thread deleter([&] { cl_delete(knote, 0); deleted = true; });
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			CHECK(!deleted, "a deletion waits for the receive");
			goOn = true;
			deleter.join();
			sleeper.thread.join();
		}
		CHECK(settled(0), "the server drops the channel");
	}
}

// The program is replaced while the server receives for it and while a detach waits for that: the server neither writes into the new
// program nor ends it, and the detach leaves alone the new program's channel of the same number.
static void replaced() {
	struct kqueue* kq = cl_kqueue();
	uint32_t port = nextPort++;
	struct knote* knote = cl_add(kq, port, 0);
	CHECK(settled(1), "the channel is there");
	auto process = Process::current();
	const uint32_t number = (uint32_t)process->_kqchannels.begin()->first;
	const int ended = processesEnded, written = process->eventsWritten;
	std::atomic<bool> receiving{false}, goOn{false};
	onFill = [&] {
		receiving = true;
		while (!goOn) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		process->memoryGone = true;
	};
	Sleeper sleeper(kq);
	sendTo(port, 1);
	while (!receiving) {
		std::this_thread::yield();
	}
	std::thread deleter([&] { cl_delete(knote, 0); });
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	{
		std::unique_lock lock(process->_rwlock);
		auto old = process->takeOldImageKqchannelsLocked();
		lock.unlock();
		CHECK(old.size() == 1, "the old program's channel goes");
	}
	int descriptor = -1;
	_dserver_rpc_kqchan_mach_port_open_4libkqueue(nextPort++, nullptr, 0, (uint64_t)number << 32, &descriptor);
	goOn = true;
	deleter.join();
	sleeper.thread.join();
	CHECK(settled(1), "the new program's channel stays");
	CHECK(processesEnded == ended, "the new program is not ended");
	CHECK(process->eventsWritten == written, "nothing is written into it");
	process->memoryGone = false;
	process->unregisterKqchan(process->_kqchannels.begin()->second);
	close(descriptor);

	// the same before its first check-in: the exec is announced, and the memory is another program's already
	knote = cl_add(kq, port = nextPort++, 0);
	CHECK(settled(1), "the channel is there");
	onFill = [&] { process->exec = true; process->memoryGone = true; };
	{
		Sleeper again(kq);
		sendTo(port, 1);
		again.thread.join();
	}
	CHECK(settled(1) && processesEnded == ended, "a program that is replaced right now is not ended");
	process->exec = false;
	process->memoryGone = false;
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

// An open that fails in the client leaves nothing in the server, and one that the server refused ends nobody.
static void failedOpens() {
	struct kqueue* kq = cl_kqueue();
	const int ended = processesEnded;
	descriptorLost = true;
	CHECK(!cl_add(kq, nextPort++, 0), "an open without its descriptor fails");
	descriptorLost = false;
	CHECK(settled(0), "the server drops the channel whose descriptor was lost");
	serverRefuses = true;
	CHECK(!cl_add(kq, nextPort++, 0), "a refused open fails");
	serverRefuses = false;
	CHECK(settled(0) && processesEnded == ended, "nobody is ended for a refused open");
}

// A program that closes the channel's descriptor itself would wait for an answer for ever: it is ended, as with a socket.
static void closedDescriptor() {
	struct kqueue* kq = cl_kqueue();
	struct knote* knote = cl_add(kq, nextPort++, 0);
	CHECK(settled(1), "the channel is there");
	pid_t child = fork();
	if (child == 0) {
		signal(SIGABRT, SIG_DFL);
		signal(SIGALRM, SIG_DFL);
		alarm(3);
		close(cl_descriptor(knote));
		cl_modify(knote);
		_exit(0);
	}
	int status = 0;
	waitpid(child, &status, 0);
	CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "a program without its descriptor is ended");
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

// The entry in the epoll has a pointer to the knote: none may be left, whatever state the knote is deleted in.
static void deleted() {
	for (int state = 0; state < 4; state++) {
		struct kqueue* kq = cl_kqueue();
		uint32_t port = nextPort++;
		struct knote* knote = cl_add(kq, port, state & 1);
		auto channel = Process::current()->_kqchannels.begin()->second;
		if (state & 2) {
			sendTo(port, 1);
			CHECK(settled(1), "the notification is sent");
		}
		if (state & 1) {
			struct cl_event event;
			cl_wait(kq, 20, &event, 1);
			cl_enable(knote);
			cl_disable(knote);
		}
		int copy = cl_has_socket(knote) ? -1 : dup(cl_descriptor(knote)); // as the server has one, for a little longer than the client
		cl_delete(knote, 0);
		CHECK(settled(0), "the server drops the channel");
		int before = Process::current()->accesses;
		sendTo(port, 2);
		CHECK(settled(0), "nothing is under way");
		CHECK(Process::current()->accesses == before, "the server leaves the memory of a deleted knote alone");
		if (copy >= 0) {
			eventfd_write(copy, 1);
		}
		struct epoll_event event;
		for (int i = 0; i < 4 && epoll_wait(cl_epoll(kq), &event, 1, 5) == 1; i++) {
			// the wake-up descriptor is allowed
			CHECK((uintptr_t)event.data.ptr >= (uintptr_t)kq && (uintptr_t)event.data.ptr < (uintptr_t)kq + 4096, "the epoll still has a deleted knote");
		}
		if (copy >= 0) {
			close(copy);
		}
	}
}

// A fork's child frees its copy of the knote: the parent's channel stays as it is.
static void forked() {
	struct kqueue* kq = cl_kqueue();
	uint32_t port = nextPort++;
	struct knote* knote = cl_add(kq, port, 0);
	CHECK(settled(1), "the channel is there");
	sendTo(port, 7);
	CHECK(settled(1), "the notification is sent");
	pid_t child = fork();
	if (child == 0) {
		cl_delete(knote, 1);
		_exit(0);
	}
	int status = -1;
	waitpid(child, &status, 0);
	CHECK(status == 0, "the child frees its copy");
	struct cl_event event;
	CHECK(cl_wait(kq, 1000, &event, 1) == 1 && event.value == 7, "the parent's event is still there");
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

// While an exec is under way the server keeps out of the process; if it fails, nothing was lost.
static void execFails() {
	struct kqueue* kq = cl_kqueue();
	uint32_t port = nextPort++;
	struct knote* knote = cl_add(kq, port, 0);
	CHECK(settled(1), "the channel is there");
	Process::current()->exec = true;
	int before = Process::current()->accesses;
	sendTo(port, 9);
	CHECK(settled(1), "the notification is sent");
	// (a channel with a socket hangs up when the exec succeeds)
	CHECK(cl_has_socket(knote) || Process::current()->accesses == before, "the server keeps out of the process during an exec");
	Process::current()->exec = false;
	struct cl_event event;
	CHECK(cl_wait(kq, 1000, &event, 1) == 1 && event.value == 9, "the message comes");
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

// A request on a channel that is not there, and one that makes no sense, must not leave anybody waiting.
static void badRequests() {
	struct { dserver_rpc_call_kqchan_post_t head; dserver_kqchan_callhdr_t request; } post = {};
	post.head.channel = 12345;
	post.head.shared_state = 8; // somebody waits for the answer
	post.request.number = dserver_kqchan_msgnum_mach_port_read;
	auto bytes = [&] { auto* p = (const uint8_t*)&post; return std::vector<uint8_t>(p, p + sizeof(post)); };
	Process::current()->postToKqchan(bytes());
	CHECK(processesEnded == 1, "a read without a channel ends the process");
	post.request.number = dserver_kqchan_msgnum_mach_port_arm;
	Process::current()->postToKqchan(bytes());
	CHECK(processesEnded == 1, "a late arm does not");
	struct kqueue* kq = cl_kqueue();
	struct knote* knote = cl_add(kq, nextPort++, 0);
	CHECK(settled(1), "the channel is there");
	for (auto& [number, channel]: Process::current()->_kqchannels) {
		post.head.channel = (uint32_t)number;
	}
	uint64_t count = 0;
	(void)!read(cl_descriptor(knote), &count, sizeof(count));
	post.request.number = dserver_kqchan_msgnum_mach_port_arm; // too short
	Process::current()->postToKqchan(bytes());
	CHECK(read(cl_descriptor(knote), &count, sizeof(count)) < 0, "nobody waits for the answer to an arm");
	post.request.number = dserver_kqchan_msgnum_mach_port_read; // too short
	Process::current()->postToKqchan(bytes());
	CHECK(read(cl_descriptor(knote), &count, sizeof(count)) == sizeof(count) && count == DSERVER_KQCHAN_COUNT_FAILED, "a malformed read fails");
	cl_delete(knote, 0);
	CHECK(settled(0), "the server drops the channel");
}

int main(int argc, char** argv) {
	double seconds = argc > 1 && atof(argv[1]) > 0 ? atof(argv[1]) : 2;
	Server::sharedInstance();
	receiveLoop();
	microthreads();
	setvbuf(stdout, nullptr, _IOLBF, 0);
	signal(SIGALRM, hangs);
#ifdef OLD_KERNEL_LIBRARY
	const int first = 1;
#else
	const int first = 0;
#endif
	for (int sockets = first; sockets < 2; sockets++) {
#ifndef OLD_KERNEL_LIBRARY
		askForSockets = sockets;
#endif
		kind = sockets ? "socket" : "eventfd";
		struct kqueue* kq = cl_kqueue();
		struct knote* knote = cl_add(kq, nextPort++, 0);
		CHECK(cl_has_socket(knote) == sockets, "the client sees which kind it got");
		cl_delete(knote, 0);
		CHECK(settled(0), "the server drops the channel");
		if (!sockets) {
			RUN(merged(), 10);
			RUN(badRequests(), 10);
			RUN(mergedWhileOthersWait(), 30);
			RUN(replaced(), 10);
			RUN(failedOpens(), 10);
			RUN(closedDescriptor(), 10);
		}
		RUN(othersHear(), 15);
		RUN(stepsTogether(), 10);
		RUN(duringReceive(), 10);
		RUN(notifiedWithAnswer(), 20);
		RUN(deleted(), 20);
		RUN(forked(), 10);
		RUN(execFails(), 10);
		if (fails) {
			break;
		}
		long dispatched, plain, one;
		RUN(dispatched = stress(seconds, true, 48, 6), seconds + 20);
		RUN(plain = stress(seconds, false, 12, 4), seconds + 20);
		RUN(one = stress(seconds / 2, true, 3, 2), seconds + 20);
		std::printf("%s %s: %ld, %ld and %ld messages\n", fails ? "FAIL" : "PASS", kind, dispatched, plain, one);
	}
	std::fflush(stdout);
	std::_Exit(fails ? 1 : 0);
}
