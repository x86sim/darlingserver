// A thread moves to the ledger of its new voucher before the old voucher is let go of: the thread does not hold the
// ledger it points at, its voucher does. (When a swap still billed CPU time, one that came after the release wrote into
// memory that was someone else's by then; the server died later, anywhere it used its heap.)
#include <cstdint>
#include <cstdio>

typedef int kern_return_t;
typedef uint32_t mach_port_name_t;
struct ledger { bool alive = true; };
typedef ledger* ledger_t;
struct ipc_voucher { int refs = 1; ledger bill; };
typedef ipc_voucher* ipc_voucher_t;
struct task { int itk_space; };
struct thread { struct task* task; ipc_voucher_t ith_voucher; mach_port_name_t ith_voucher_name; ledger_t t_bankledger; };
typedef thread* thread_t;

#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_INVALID_RIGHT 17
#define MACH_PORT_NULL 0u
#define MACH_PORT_DEAD (~0u)
#define THREAD_NULL ((thread_t)nullptr)
#define LEDGER_NULL ((ledger_t)nullptr)
#define IPC_VOUCHER_NULL ((ipc_voucher_t)nullptr)

static int failures = 0;
static void check(bool ok, const char* what) {
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	failures += !ok;
}

static task selfTask;
static thread self { &selfTask, nullptr, 0, nullptr };
static mach_port_name_t endedName = MACH_PORT_DEAD;
static ipc_voucher named;
static bool danglingLedger = false;

static thread_t current_thread() { return &self; }
static void thread_lock(thread_t) {}
static void thread_unlock(thread_t) {}
static void thread_mtx_lock(thread_t) {}
static void thread_mtx_unlock(thread_t) {}
static void dtape_sq_name_ended(int, mach_port_name_t name) { endedName = name; }
static void dtape_sq_voucher_set(mach_port_name_t) {}
static void ipc_voucher_reference(ipc_voucher_t v) { if (v) ++v->refs; }
static void ipc_voucher_release(ipc_voucher_t v) {
	if (v && --v->refs == 0) {
		v->bill.alive = false;
		danglingLedger |= self.t_bankledger == &v->bill;
	}
}
static ipc_voucher_t convert_port_name_to_voucher(mach_port_name_t) { ipc_voucher_reference(&named); return &named; }
static kern_return_t bank_get_bank_ledger_thread_group_and_persona(ipc_voucher_t v, ledger_t* l, void*, void*) {
	*l = &v->bill;
	return KERN_SUCCESS;
}

#include "voucher_ledger.inc"

int main() {
	// the thread takes over the only reference of each voucher
	ipc_voucher first, second;
	thread_set_mach_voucher(current_thread(), &first);
	ipc_voucher_release(&first);
	thread_set_mach_voucher(current_thread(), &second);
	ipc_voucher_release(&second);
	check(!first.bill.alive, "thread_set_mach_voucher: the old voucher is released");
	check(self.t_bankledger == &second.bill, "thread_set_mach_voucher: the thread has the new voucher's ledger");
	check(!danglingLedger, "thread_set_mach_voucher: and had it before the old voucher was released");

	danglingLedger = false;
	thread_set_voucher_name(1);
	check(!second.bill.alive, "thread_set_voucher_name: the old voucher is released");
	check(!danglingLedger, "thread_set_voucher_name: the thread had the new voucher's ledger by then");
	check(self.ith_voucher == &named && self.ith_voucher_name == 1 && self.t_bankledger == &named.bill, "the thread has the new voucher and its ledger");

	ipc_voucher third;
	thread_set_mach_voucher(current_thread(), &third);
	check(endedName == 1, "thread_set_mach_voucher: the thread's own record of the name it set is out of date");
	return failures != 0;
}
