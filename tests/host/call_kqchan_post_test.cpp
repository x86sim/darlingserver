// A request on a kqueue channel without a socket comes as a message of its own number and has no reply: it reaches the process it came
// from, and nothing else happens to the thread that sent it, which goes on to its next call.
// Body of Call::callFromMessage is the real one (extracted from src/call.cpp); the types are stand-ins.
#include "call_stubs.hpp"
#include CALL_FROM_MESSAGE_INC

using namespace DarlingServer;
static int fails;
#define CHECK(c, what) do { int ok_ = (c); std::printf("%s %s\n", ok_ ? "PASS" : "FAIL", what); if (!ok_) fails++; } while (0)

int main(int, char**) {
	auto process = std::make_shared<Process>(500, 100, Process::Architecture::x86_64, -1);
	procs.m[100] = process;
	auto thread = std::make_shared<Thread>(process, 101, nullptr);
	threads.m[101] = thread;

	Message message;
	message.bytes.resize(96);
	auto header = reinterpret_cast<dserver_rpc_callhdr_t*>(message.bytes.data());
	header->number = dserver_callnum_kqchan_post;
	header->pid = 100;
	header->tid = 101;
	message.bytes.back() = 'x';
	message.kernelPid = 500;
	message.addr = "sender";

	std::shared_ptr<Call> result;
	bool threw = false;
	try { result = Call::callFromMessage(std::move(message)); } catch (const std::exception&) { threw = true; }
	CHECK(!threw && process->posted.size() == 96 && process->posted.back() == 'x', "the whole request reaches its process");
	CHECK(result == nullptr && thread->_pendingCall == nullptr, "the thread gets no call");
	CHECK(Server::sharedInstance().sent.empty(), "and no reply");

	std::printf("%s (%d failures)\n", fails ? "FAILED" : "OK", fails);
	return fails != 0;
}
