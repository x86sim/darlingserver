#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct kqueue;
struct knote;
struct cl_event {
	struct knote* knote;
	const uint32_t* message; // in the knote's buffer: the caller's until it enables the knote again (EV_DISPATCH)
	uint32_t value;          // what it said when it was copied out
};
struct kqueue* cl_kqueue(void);
struct knote* cl_add(struct kqueue* kq, uint32_t port, int dispatch);
int cl_has_socket(const struct knote* kn);
int cl_descriptor(const struct knote* kn);
int cl_epoll(const struct kqueue* kq);
int cl_wakeDescriptor(const struct kqueue* kq);
void cl_lock(struct kqueue* kq); // no thread comes back from its wait meanwhile
void cl_unlock(struct kqueue* kq);
int cl_sleeping(struct kqueue* kq); // how many threads are in a wait
int cl_wouldWake(const struct kqueue* kq); // whether a thread that sleeps in a wait would be woken now
void cl_enable(struct knote* kn);
void cl_disable(struct knote* kn);
int cl_modify(struct knote* kn);
void cl_delete(struct knote* kn, int inForkedChild);
int cl_wait(struct kqueue* kq, int timeoutMs, struct cl_event* out, int room);
#ifdef __cplusplus
}
#endif
