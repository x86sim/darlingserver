// The client of kqchan_channel_test.cpp: libkqueue's real src/linux/machport.c in a small kqueue that calls it in the order
// kevent() does (src/common/kevent.c, src/linux/platform.c).
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <darlingserver/rpc-supplement.h>
#include "kqchan_channel_client.h"

#define EVFILT_MACHPORT (-8)
#define EVFILT_DROP 0
#define EV_DELETE 0x2
#define EV_DISABLE 0x8
#define EV_ONESHOT 0x10
#define EV_DISPATCH 0x80
#define EV_DISPATCH2 0x180
#define MACH_MSG_SUCCESS 0
#define MACH_RCV_MSG 2
#define MACH_RCV_LARGE 4
#define MACH_RCV_TOO_LARGE 0x10004004
#define KNFL_KNOTE_DELETED 0x10
#define KNFL_LATE_EVENT 0x20
#define KNFL_LATE_DELETE_ACK 0x40
#define THREAD_ID ((int)syscall(SYS_gettid))
#define dbg_printf(...) ((void)0)
#define dbg_puts(...) ((void)0)
#define dbg_perror(...) ((void)0)
#define weak_import weak

struct kevent64_s { uint64_t ident; int16_t filter; uint16_t flags; uint32_t fflags; int64_t data; uint64_t udata; uint64_t ext[2]; };
struct kevent_qos_s { uint64_t ext[4]; };
struct kevent_data_area { uintptr_t base; size_t remaining; bool stack; };
struct linux_machport_event;
#include "state.inc"
struct kqueue;
struct filter { int16_t kf_id; void* init; void* destroy; void* copyout; void* create; void* modify; void* del; void* enable; void* disable; struct kqueue* kf_kqueue; int kf_epfd; };
struct knote {
	struct kevent64_s kev;
	int kn_flags;
	struct { uint32_t events; } data;
	struct kqueue* kn_kq;
	int kn_epollfd;
	struct { int kn_dupfd; } kdata;
	struct linux_machport_state kn_mp;
};
struct kqueue {
	int kq_id;
	LIST_HEAD(, knote) kq_machports;
	LIST_HEAD(, linux_machport_waiter) kq_mp_waiters;
	int kq_mp_wakefd, kq_mp_wake_raised;
	pthread_mutex_t lock;
	struct filter filt;
};
static __thread struct epoll_event events[64];
static struct epoll_event* linux_kevent_epevt(void) { return events; }
static int filter_epfd(struct filter* f) { return f->kf_epfd; }
static int kq_internal_fd(int fd) { return fd; }
static int __close_for_kqueue(int fd) { return close(fd); }
static void knote_retain(struct knote* kn) { (void)kn; }
static void knote_release(struct knote* kn) { (void)kn; }
static void kevent_int_to_64(const struct kevent64_s* a, struct kevent64_s* b) { *b = *a; }
void linux_machport_buffer_free(void*);
int linux_machport_deliverable(struct knote*);
extern int _dserver_rpc_kqchan_mach_port_open_4libkqueue(uint32_t, void*, uint64_t, uint64_t, int*);
#ifndef OLD_KERNEL_LIBRARY
extern void _dserver_rpc_kqchan_post_4libkqueue(uint32_t, const volatile void*, const void*, unsigned long);
#else
extern void _dserver_rpc_kqchan_post_4libkqueue(uint32_t, const volatile void*, const void*, unsigned long) __attribute__((weak));
#endif
extern int _wait_readable_4libkqueue(int, const struct timespec*);
extern char eventfdOrder;
extern void __tsan_acquire(void*);
// runs once, right before the client takes what the server has sent
extern void (*volatile beforeTake)(void);
static void runBeforeTake(void) {
	void (*hook)(void) = beforeTake;
	if (hook) {
		beforeTake = NULL;
		hook();
	}
}
static ssize_t takeMessage(int fd, void* to, size_t size, int flags) {
	runBeforeTake();
	return recv(fd, to, size, flags);
}
static struct kqueue* wakeOf; // (its wake-up descriptor is read, too)
static ssize_t takeCount(int fd, void* to, size_t size) {
	if (!wakeOf || fd != cl_wakeDescriptor(wakeOf)) {
		runBeforeTake();
	}
	ssize_t r = read(fd, to, size);
#ifdef __SANITIZE_THREAD__
	if (r > 0) {
		__tsan_acquire(&eventfdOrder);
	}
#endif
	return r;
}
#define read takeCount
#define recv takeMessage
#include "machport.c"
#undef read
#undef recv

int cl_wakeDescriptor(const struct kqueue* kq) { return kq->kq_mp_wakefd; }
void cl_lock(struct kqueue* kq) { pthread_mutex_lock(&kq->lock); }
void cl_unlock(struct kqueue* kq) { pthread_mutex_unlock(&kq->lock); }

int cl_sleeping(struct kqueue* kq) {
	struct linux_machport_waiter* waiter;
	int n = 0;
	pthread_mutex_lock(&kq->lock);
	LIST_FOREACH(waiter, &kq->kq_mp_waiters, entries) {
		n++;
	}
	pthread_mutex_unlock(&kq->lock);
	return n;
}

int cl_wouldWake(const struct kqueue* kq) {
	struct epoll_event event;
	return epoll_wait(kq->kq_id, &event, 1, 0) == 1;
}

struct kqueue* cl_kqueue(void) {
	struct kqueue* kq = calloc(1, sizeof(*kq));
	kq->kq_id = epoll_create1(EPOLL_CLOEXEC);
	kq->kq_mp_wakefd = -1;
	LIST_INIT(&kq->kq_machports);
	LIST_INIT(&kq->kq_mp_waiters);
	pthread_mutex_init(&kq->lock, NULL);
	kq->filt.kf_kqueue = kq;
	kq->filt.kf_epfd = kq->kq_id;
	wakeOf = kq;
	return kq;
}

struct knote* cl_add(struct kqueue* kq, uint32_t port, int dispatch) {
	struct knote* kn = calloc(1, sizeof(*kn));
	kn->kev.ident = port;
	kn->kev.filter = EVFILT_MACHPORT;
	kn->kev.flags = dispatch ? EV_DISPATCH : 0;
	kn->kev.fflags = MACH_RCV_MSG;
	kn->kn_kq = kq;
	pthread_mutex_lock(&kq->lock);
	int r = evfilt_machport_knote_create(&kq->filt, kn);
	pthread_mutex_unlock(&kq->lock);
	return r < 0 ? NULL : kn;
}

int cl_has_socket(const struct knote* kn) { return kn->kn_mp.channel == 0; }
int cl_descriptor(const struct knote* kn) { return kn->kdata.kn_dupfd; }
int cl_epoll(const struct kqueue* kq) { return kq->kq_id; }

void cl_enable(struct knote* kn) {
	pthread_mutex_lock(&kn->kn_kq->lock);
	kn->kev.flags &= ~EV_DISABLE;
	evfilt_machport_knote_enable(&kn->kn_kq->filt, kn);
	pthread_mutex_unlock(&kn->kn_kq->lock);
}

static void disable(struct knote* kn) {
	kn->kev.flags |= EV_DISABLE;
	evfilt_machport_knote_disable(&kn->kn_kq->filt, kn);
}

void cl_disable(struct knote* kn) {
	pthread_mutex_lock(&kn->kn_kq->lock);
	disable(kn);
	pthread_mutex_unlock(&kn->kn_kq->lock);
}

int cl_modify(struct knote* kn) {
	struct kevent64_s kev = kn->kev;
	pthread_mutex_lock(&kn->kn_kq->lock);
	int r = evfilt_machport_knote_modify(&kn->kn_kq->filt, kn, &kev);
	pthread_mutex_unlock(&kn->kn_kq->lock);
	return r;
}

// the knote's memory is freed: whoever still writes or reads it is caught by the sanitizer
void cl_delete(struct knote* kn, int inForkedChild) {
	struct kqueue* kq = kn->kn_kq;
	pthread_mutex_lock(&kq->lock);
	int id = kq->kq_id;
	if (inForkedChild) {
		kq->kq_id = -1;
	}
	evfilt_machport_knote_delete(&kq->filt, kn);
	kq->kq_id = id;
	while (kn->kn_mp.pending != NULL) {
		free(mp_pop_event(kn));
	}
	if (kn->kn_mp.flags & MP_LISTED) {
		mp_unlist(kn);
	}
	pthread_mutex_unlock(&kq->lock);
	linux_machport_buffer_free(kn->kn_mp.buffer);
	free(kn);
}

int cl_wait(struct kqueue* kq, int timeoutMs, struct cl_event* out, int room) {
	pthread_mutex_lock(&kq->lock);
	if (linux_machport_wait_enter(kq)) {
		timeoutMs = 0;
	}
	pthread_mutex_unlock(&kq->lock);
	int n = epoll_wait(kq->kq_id, events, room, timeoutMs);
	pthread_mutex_lock(&kq->lock);
	n = linux_machport_wait_exit(kq, n < 0 ? 0 : n, room);
	int got = 0;
	for (int i = 0; i < n; i++) {
		struct knote* kn = events[i].data.ptr;
		struct kevent64_s ev;
		if (kn->kev.flags & EV_DISABLE) {
			continue;
		}
		if (linux_machport_copyout_qos(&ev, kn, &events[i], NULL, NULL) < 0) {
			abort();
		}
		if (ev.filter == EVFILT_DROP) {
			continue;
		}
		out[got].knote = kn;
		out[got].message = (const uint32_t*)(uintptr_t)ev.ext[0];
		out[got].value = *out[got].message;
		got++;
		if (kn->kev.flags & EV_DISPATCH) {
			disable(kn);
		}
	}
	linux_machport_after_copyout(kq);
	pthread_mutex_unlock(&kq->lock);
	return got;
}
