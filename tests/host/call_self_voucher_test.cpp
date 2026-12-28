// The voucher a thread has set since its last call comes behind the call (DSERVER_CALL_SELF_VOUCHER_FLAG). It is taken off
// before anything looks at the call's number and size. Body of Call::callFromMessage is the real one (extracted from
// src/call.cpp); the types are stand-ins.
#include <cstring>
#include "call_stubs.hpp"
#include CALL_FROM_MESSAGE_INC

using namespace DarlingServer;
static int fails;
#define CHECK(c, what) do { int ok_ = (c); std::printf("%s %s\n", ok_ ? "PASS" : "FAIL", what); if (!ok_) fails++; } while (0)

static std::shared_ptr<SigprocessCall> send(uint32_t flag, const uint32_t* voucher, size_t size = sizeof(dserver_rpc_call_sigprocess_t)) {
	dserver_rpc_call_sigprocess_t call;
	std::memset(&call, 0, sizeof(call));
	call.header.number = static_cast<decltype(call.header.number)>(dserver_callnum_sigprocess | flag);
	call.header.pid = call.header.tid = 100;
	call.body.linux_signal_number = 11;
	call.body.has_exception_state = true;

	Message m;
	m.bytes.resize(size + (voucher ? sizeof(*voucher) : 0));
	std::memcpy(m.bytes.data(), &call, std::min(size, sizeof(call)));
	if (voucher)
		std::memcpy(m.bytes.data() + size, voucher, sizeof(*voucher));
	m.kernelPid = 500; m.addr = "sender";
	try {
		Call::callFromMessage(std::move(m));
	} catch (const std::exception&) {
		return nullptr;
	}
	auto thread = threads.m.begin()->second;
	auto result = std::dynamic_pointer_cast<SigprocessCall>(thread->_pendingCall);
	thread->_pendingCall = nullptr;
	return result;
}

int main(int, char**) {
	procs.m.clear(); threads.m.clear();
	const uint32_t name = 0x530f, none = 0;

	auto plain = send(0, nullptr);
	CHECK(plain && !plain->_selfVoucher, "a call without a voucher sets none");
	auto with = send(DSERVER_CALL_SELF_VOUCHER_FLAG, &name);
	CHECK(with && with->_selfVoucher == name, "a call has the voucher that came with it");
	CHECK(with && with->call.header.number == dserver_callnum_sigprocess && with->call.body.linux_signal_number == 11 && with->call.body.has_exception_state,
		"... and is the call it would be without");
	auto without = send(DSERVER_CALL_SELF_VOUCHER_FLAG, &none);
	CHECK(without && without->_selfVoucher && *without->_selfVoucher == 0, "\"no voucher\" is one to set too");
	auto legacy = send(DSERVER_CALL_SELF_VOUCHER_FLAG, &name, offsetof(dserver_rpc_call_sigprocess_t, body.exception_fault_address));
	CHECK(legacy && legacy->_selfVoucher == name && !legacy->call.body.has_exception_state, "a call's size is told without the voucher");
	CHECK(!send(DSERVER_CALL_SELF_VOUCHER_FLAG, nullptr, sizeof(dserver_rpc_callhdr_t)), "a header alone has no voucher");

	std::printf("%s (%d failures)\n", fails ? "FAILED" : "OK", fails);
	return fails != 0;
}
