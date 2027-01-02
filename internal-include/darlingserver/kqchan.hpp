#ifndef _DARLINGSERVER_KQCHAN_HPP_
#define _DARLINGSERVER_KQCHAN_HPP_

#include <atomic>
#include <memory>
#include <optional>
#include <list>

#include <darlingserver/monitor.hpp>
#include <darlingserver/message.hpp>
#include <darlingserver/duct-tape.h>
#include <darlingserver/rpc-supplement.h>
#include <darlingserver/logging.hpp>

#define NOTE_EXIT        0x80000000U
#define NOTE_FORK        0x40000000U
#define NOTE_EXEC        0x20000000U
#define NOTE_REAP        0x10000000U
#define NOTE_SIGNAL      0x08000000U
#define NOTE_EXITSTATUS  0x04000000U
#define NOTE_EXIT_DETAIL 0x02000000U
#define NOTE_TRACK       0x00000001U
#define NOTE_TRACKERR    0x00000002U
#define NOTE_CHILD       0x00000004U
#define NOTE_PDATAMASK   0x000fffffU
#define NOTE_PCTRLMASK  (~(NOTE_PDATAMASK))

namespace DarlingServer {
	class Process;
	class Thread;

	class Kqchan: public Loggable {
		friend class DarlingServer::Process;

	protected:
		uint64_t _debugID;
		std::weak_ptr<DarlingServer::Process> _process;
		std::shared_ptr<FD> _socket;
		std::shared_ptr<Monitor> _monitor;
		// one slot: the peer, a libkqueue filter, sends a request and waits for its reply
		MessageQueue _inbox{1};
		MessageQueue _outbox;
		bool _canSend = false;
		std::mutex _notificationMutex;
		bool _canSendNotification = true;
		bool _deferNotification = false;
		bool _notificationDeferred = false; // one is to be sent when the deferral ends
		std::mutex _sendingMutex;
		uint64_t _notificationCount = 0;
		// one-shot timer that calls _sendQueued() again after ENOBUFS or ENOMEM (see MessageQueue::retryTimeoutMs());
		// made the first time it is needed, guarded by _sendingMutex
		std::shared_ptr<FD> _retryTimer;
		std::shared_ptr<Monitor> _retryMonitor;
		bool _monitoringStopped = false; // see _stopMonitoring(); guarded by _sendingMutex

		Kqchan(std::shared_ptr<DarlingServer::Process> process);

		virtual uintptr_t _idForProcess() const;

		virtual void _processMessages();

		virtual std::shared_ptr<Kqchan> sharedFromRoot();

		virtual void _pushNotification();
		void _sendNotification();
		void _sendDeferredNotification();

		/**
		 * Sends the outbox until it is empty or the socket refuses a message. When the socket refused with ENOBUFS
		 * or ENOMEM it arms the retry timer: those errors promise no writable event, so without the timer the
		 * client would wait for ever for what is left in the outbox.
		 */
		void _sendQueued();
		void _armSendRetry(int milliseconds);

		// the peer is gone: stop watching the socket and the retry timer
		void _stopMonitoring(std::shared_ptr<Monitor> socketMonitor);

	public:
		virtual ~Kqchan();

		virtual int setup();

		void logToStream(Log::Stream& stream) const;

		class MachPort;
		class Process;
	};


	/**
	 * A Mach port knote of a process's kqueue, served over a socket pair with libkqueue's machport filter
	 * (src/external/libkqueue/src/linux/machport.c), which must match it; or without a socket, for a client that asked for it
	 * (see dserver_kqchan_mach_port_block_t): the same requests come through post(), and _signal() says the same as the
	 * messages do.
	 *
	 * - notification: sent (at most one outstanding) when the port has a message; the peer's epoll sees the socket
	 *   readable. A read or a modify lets the next one be sent.
	 * - read: the peer reads the notification, then sends a read request and gets the event as the reply. By the time
	 *   it reads, another thread of the peer may have consumed the notification; it then drops the event rather than
	 *   wait, and the next notification brings it.
	 * - modify: the peer sends the new receive buffer and flags and waits for the reply. A notification sent before
	 *   the request arrives ahead of the reply, and the peer skips it; so with the reply we check for events again and
	 *   send a new notification after the reply (`_deferNotification`) if the port still has a message.
	 */
	class Kqchan::MachPort: public Kqchan, public std::enable_shared_from_this<MachPort> {
	private:
		uint32_t _port;
		uint64_t _receiveBuffer;
		uint64_t _receiveBufferSize;
		uint64_t _savedFilterFlags;
		dtape_kqchan_mach_port_t* _dtapeKqchan = nullptr;
		// the duct-taped kqchan's notification context: a notifier can still be running when we're destroyed, so it
		// gets a weak reference to us, freed once the duct-taped kqchan is gone
		std::weak_ptr<MachPort>* _notifyContext = nullptr;

		// inline delivery state (see dserver_kqchan_msgnum_mach_port_arm); guarded by _notificationMutex
		bool _armed = false; // the client has sent an arm message
		bool _awaitingRead = false; // no further events until the client reads the next one
		uint32_t _lastArming = 0; // the client's `armed` value when we last processed the knote inline
		bool _detached = false;
		bool _detachReplyPending = false;
		uint32_t _memoryOperations = 0; // microthreads that may access the client's memory for this channel
		uint64_t _sharedState = 0;
		// a channel without a socket: the client's number for it, and our descriptor of the eventfd
		uint32_t _number = 0;
		FD _wake;
		std::atomic<bool> _imageGone{false};
		uint64_t _defaultBuffer = 0;
		uint64_t _defaultBufferSize = 0;
		uint32_t _sequence = 0;

		void _modify(uint64_t receiveBuffer, uint64_t receiveBufferSize, uint64_t savedFilterFlags, pid_t nstid);
		void _read(uint64_t defaultBuffer, uint64_t defaultBufferSize, pid_t nstid, bool stackData);
		void _arm(uint64_t sharedState, uint64_t defaultBuffer, uint64_t defaultBufferSize, pid_t nstid);
		void _detach();

		void _notify();
		void _processInline();
		void _finishMemoryOperation(bool reopen, bool awaitRead);

		void _request(const dserver_kqchan_callhdr_t* request, size_t size);
		void _signal(uint64_t count);
		void _answerRead(const dserver_kqchan_reply_mach_port_read_t& reply);
		void _answerDetach();
		virtual void _pushNotification();

		virtual void _processMessages();

		/**
		 * This method is used to check for events in an async, lock-safe manner.
		 * This is because the caller may be holding a lock on the kqchan or may even be outside a microthread,
		 * so the actual check needs to be scheduled in a kernel microthread.
		 */
		void _checkForEventsAsync();
		std::function<void()> _checkForEventsAsyncFactory();

	protected:
		virtual uintptr_t _idForProcess() const;

		virtual std::shared_ptr<Kqchan> sharedFromRoot();

	public:
		/** `number`: for a channel without a socket, the client's number for it; 0 for one with a socket. */
		MachPort(std::shared_ptr<DarlingServer::Process> process, uint32_t port, uint64_t receiveBuffer, uint64_t receiveBufferSize, uint64_t savedFilterFlags, uint32_t number);
		~MachPort();

		MachPort(const MachPort&) = delete;
		MachPort& operator=(const MachPort&) = delete;

		MachPort(MachPort&&) = delete;
		MachPort& operator=(MachPort&&) = delete;

		virtual int setup();

		/** A request of the client, on a channel without a socket. */
		void post(uint64_t sharedState, const void* request, size_t size);

		/** The program was replaced: its memory, and its channel's numbers, are another program's now. */
		void imageGone();
	};

	class Kqchan::Process: public Kqchan, public std::enable_shared_from_this<Process> {
		friend class DarlingServer::Process;

	private:
		// some events can be coalesced, but ones like NOTE_FORK and NOTE_EXIT can't be sent in a single event
		struct Event {
		public:
			uint32_t events;
			int64_t data;
			std::shared_ptr<Process> newKqchan;
		};

		pid_t _nspid;
		uint32_t _flags;
		std::mutex _mutex;
		std::list<Event> _events;
		std::weak_ptr<DarlingServer::Process> _targetProcess;
		bool _attached = false;
		bool _ready = false; // its socket is set up: events can be announced

		void _modify(uint32_t flags);
		void _read();

		void _notify(uint32_t event, int64_t data);

		virtual void _processMessages();

		/**
		 * See Kqchan::MachPort::_checkForEventsAsync(); this does the same thing for process kqchannels.
		 */
		void _checkForEventsAsync();
		std::function<void()> _checkForEventsAsyncFactory();

	protected:
		virtual uintptr_t _idForProcess() const;

		virtual std::shared_ptr<Kqchan> sharedFromRoot();

	public:
		Process(std::shared_ptr<DarlingServer::Process> process, pid_t nspid, uint32_t flags);
		~Process();

		Process(const Process&) = delete;
		Process& operator=(const Process&) = delete;

		Process(Process&&) = delete;
		Process& operator=(Process&&) = delete;

		virtual int setup();

		virtual void logToStream(Log::Stream& stream) const;
	};
};

#endif // _DARLINGSERVER_KQCHAN_HPP_
