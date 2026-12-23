/**
 * This file is part of Darling.
 *
 * Copyright (C) 2021 Darling developers
 *
 * Darling is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Darling is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Darling.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef _DARLINGSERVER_SERVER_HPP_
#define _DARLINGSERVER_SERVER_HPP_

#include <string>
#include <sys/epoll.h>
#include <thread>
#include <atomic>

#include <darlingserver/message.hpp>
#include <darlingserver/workers.hpp>
#include <darlingserver/call.hpp>
#include <darlingserver/registry.hpp>
#include <darlingserver/utility.hpp>
#include <darlingserver/monitor.hpp>

namespace DarlingServer {
	// throws when a socket at this path cannot be bound, because it does not fit in sockaddr_un::sun_path
	void checkSocketPathLength(const std::string& path);

	// NOTE: server instances MUST be created with `new` rather than as a normal local/stack variable
	class Server {
		friend class Monitor;

	private:
		int _listenerSocket;
		std::string _prefix;
		std::string _socketPath;
		int _epollFD;
		MessageQueue _inbox;
		MessageQueue _outbox;
		WorkQueue<std::shared_ptr<Thread>> _workQueue;
		bool _canRead = false;
		bool _canWrite = true;
		bool _listenerWriteInterest = false;
		int _wakeupFD;
		// x86Sim: what the eventfd is armed with now, and whether it fired since (the loop re-arms only then)
		uint32_t _wakeupEvents = 0;
		bool _wakeupFired = true;
		// x86Sim: the main loop looks for work without sleeping (epoll_wait with a zero timeout) for _spinNs after the
		// last call came in, as the next call of a busy client mostly comes within a few microseconds: sleeping and being
		// woken for it cost about 2 us of a ~5 us call. Default 20 us (about 0.5-1% of a core on an idle phone);
		// DSERVER_SPIN_US in darlingserver's environment sets it (0: always sleep, as before).
		uint64_t _spinNs = 0;
		uint64_t _lastCallNs = 0;

		uint64_t _startNs = 0;
		// set by the SIGUSR1 handler (see `requestStateDump`), acted on by the main loop; the eventfd is written
		// from the handler, so it is kept where the handler can read it without a lock
		static inline std::atomic<bool> _stateDumpRequested{false};
		static inline std::atomic<int> _stateDumpWakeFD{-1};
		void _dumpState();
		int _timerFD;
		uint64_t _currentTimerDeadline = 0;
		std::mutex _timerLock;
		std::vector<std::shared_ptr<Monitor>> _monitors;
		std::vector<std::shared_ptr<Monitor>> _monitorsWaitingToDie;
		std::mutex _monitorsLock;

		void _worker(std::shared_ptr<Thread> thread);
		// the epoll thread only: whether the listener is watched for room to write
		void _setListenerWriteInterest(bool interested);
		void _dropMonitorThatThrew(std::shared_ptr<Monitor> monitor, const char* what);

		friend struct ::DTapeHooks;

	public:
		Server(std::string prefix);
		~Server();

		Server(const Server&) = delete;
		Server& operator=(const Server&) = delete;
		Server(Server&&) = delete;
		Server& operator=(Server&&) = delete;

		void start();

		/**
		 * CLOCK_MONOTONIC in nanoseconds. Shared with Thread, which stamps a call's start time with it.
		 */
		static uint64_t monotonicNs();


		void monitorProcess(std::shared_ptr<Process> process);

		std::string prefix() const;

		static Server& sharedInstance();

		void scheduleThread(std::shared_ptr<Thread> thread);
		void dispatchRingCall(std::shared_ptr<Thread> thread);

		// x86Sim: the epoll thread runs the microthreads itself (DSERVER_INLINE, default on with one worker)
		bool inlineWork() const { return _workQueue.isInline(); };
		size_t drainWork() { return _workQueue.drain(); };

		void addMonitor(std::shared_ptr<Monitor> monitor);
		void removeMonitor(std::shared_ptr<Monitor> monitor);

		void sendMessage(Message&& message);

		/**
		 * Asks the main loop to log the state of every thread. Async-signal-safe: it stores an atomic and writes an eventfd.
		 */
		static void requestStateDump();

		/**
		 * Inbound messages dropped because `Call::callFromMessage` threw (main loop only; read it from there).
		 */
		static uint64_t unroutableDropCount();
	};
};

#endif // _DARLINGSERVER_SERVER_HPP_
