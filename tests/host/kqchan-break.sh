#!/bin/sh
# Usage: kqchan-break.sh <n> <kqchan.inc> <machport.c>
# Breaks one rule of the channel without a socket, to show that kqchan_channel_test notices.
set -eu
server=$2 client=$3
change() { # <file> <python expression on s>
	python3 - "$1" "$2" <<'P'
import sys
s = open(sys.argv[1]).read(); t = eval(sys.argv[2])
sys.exit("kqchan-break: nothing changed") if s == t else open(sys.argv[1], "w").write(t)
P
}
case $1 in
	1) # a notification taken with something else is forgotten
		change "$client" 's.replace("COUNT_NOTIFY))\n        kn->kn_mp.flags |= MP_PENDING_READ;", "COUNT_NOTIFY))\n        ;")' ;;
	2) # steps taken together are one
		change "$client" 's.replace("kn->kn_mp.consumed += (uint32_t) (count / DSERVER_KQCHAN_COUNT_STEP);", "kn->kn_mp.consumed += (count / DSERVER_KQCHAN_COUNT_STEP) != 0;")' ;;
	3) # threads that wait are not told of what was taken together with an event
		change "$client" 's.replace("        if (kn->kn_mp.flags & MP_MORE)\n            mp_arm(kn);\n        wake |= mp_has_work(kn);", "        if (!(kn->kn_mp.flags & MP_MORE))\n            continue;\n        mp_arm(kn);\n        wake |= mp_has_work(kn);")' ;;
	4) # a deleted knote stays in the epoll
		change "$client" 's.replace("if (kn->kn_mp.channel != 0 && !forked) {\n        if (epoll_ctl(kn->kn_epollfd, EPOLL_CTL_DEL, kn->kdata.kn_dupfd, NULL) < 0 && errno != ENOENT)", "if (kn->kn_mp.channel != 0 && !forked) {\n        if (0)")' ;;
	5) # the count of a read comes before its event
		change "$server" 's.replace("		auto process = _process.lock();\n		bool written", "		_signal(DSERVER_KQCHAN_COUNT_ANSWER);\n		auto process = _process.lock();\n		bool written").replace("		_signal(written ? DSERVER_KQCHAN_COUNT_ANSWER : DSERVER_KQCHAN_COUNT_FAILED);\n", "		(void)written;\n")' ;;
	6) # a step that came to nothing is not counted
		change "$server" 's.replace("		count = DSERVER_KQCHAN_COUNT_STEP;\n", "")' ;;
	7) # the server keeps the channel after a detach
		change "$server" 's.replace("process->unregisterKqchan(shared_from_this());", "")' ;;
	8) # the server looks into a process that execs
		change "$server" 's.replace("(!proc || proc->execPending()) ? 0", "(!proc) ? 0").replace("(_number && (!proc || proc->execPending()))", "(_number && !proc)")' ;;
	9) # the child of a fork treats the channel as its own
		change "$client" 's.replace("int forked = (kn->kn_kq->kq_id < 0);", "int forked = 0;")' ;;
	10) # the server adds nothing for a notification
		change "$server" 's.replace("		_signal(DSERVER_KQCHAN_COUNT_NOTIFY);\n", "").replace("count |= DSERVER_KQCHAN_COUNT_NOTIFY;", "")' ;;
	11) # the client forgets that the port had more
		change "$client" 's.replace("if (event->header.code & DSERVER_KQCHAN_MACH_PORT_MORE)", "if (0)")' ;;
	12) # a detach is answered while the server receives
		change "$server" 's.replace("		if (_memoryOperations == 0) {\n			reply = true;", "		if (true) {\n			reply = true;")' ;;
	13) # the server receives twice for one wait
		change "$server" 's.replace("						_lastArming = arming;", "")' ;;
	14) # an enabled knote with an event taken before wakes nobody
		change "$client" 's.replace("    if (mp_has_work(kn))\n        mp_wake_raise(kn->kn_kq);\n	return (0);", "	return (0);")' ;;
	15) # nor does one whose modify took a notification
		change "$client" 's.replace("	if (mp_has_work(kn) && mp_enabled(kn))\n		mp_wake_raise(kn->kn_kq);", "")' ;;
	16) # the count of an inline event comes before the event
		change "$server" 's.replace("			} else if (proc->writeMemory(", "			} else if (_signal(DSERVER_KQCHAN_COUNT_PROCESSED | count), count = 0, proc->writeMemory(").replace("				count |= DSERVER_KQCHAN_COUNT_PROCESSED;\n", "")' ;;
	17) # a detach takes whatever channel has the number
		change "$server" 's.replace("if (it != _kqchannels.end() && it->second == kqchan) {", "if (it != _kqchannels.end()) {")' ;;
	18) # the server writes into the next program
		change "$server" 's.replace("			if (_imageGone) {\n", "			if (false) {\n")' ;;
	19) # and ends it when it cannot
		change "$server" 's.replace("!proc->isDead() && !proc->execPending() && !_imageGone", "!proc->isDead()")' ;;
	20) # an open that failed in the client stays in the server
		change "$client" 's.replace("if (channel != 0 && known) {", "if (0) {")' ;;
	21) # the client goes on without its descriptor
		change "$client" 's.replace("        abort();\n    }\n\n    if (DSERVER", "        return (0);\n    }\n\n    if (DSERVER")' ;;
	22) # a modify lets the server receive a second event over the first (the channel with a socket)
		change "$server" 's.replace("		if (_memoryOperations == 0) {\n			_canSendNotification = true;\n		}\n		_deferNotification", "		_canSendNotification = true;\n		_deferNotification")' ;;
	*) echo "kqchan-break: no break $1" >&2; exit 2 ;;
esac
