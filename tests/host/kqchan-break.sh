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
	2) # the count is read as bits
		change "$client" 's.replace("DSERVER_KQCHAN_COUNTED(count, DSERVER_KQCHAN_COUNT_NOTIFY)", "(count & DSERVER_KQCHAN_COUNT_NOTIFY)")' ;;
	3) # a thread that waits is not told of a notification taken with a read's answer
		change "$client" 's.replace("if (kn->kn_mp.channel != 0 && mp_has_work(kn) && mp_enabled(kn))", "if (0)")' ;;
	4) # a deleted knote stays in the epoll
		change "$client" 's.replace("if (kn->kn_mp.channel != 0 && !forked) {\n        if (epoll_ctl(kn->kn_epollfd, EPOLL_CTL_DEL, kn->kdata.kn_dupfd, NULL) < 0 && errno != ENOENT)", "if (kn->kn_mp.channel != 0 && !forked) {\n        if (0)")' ;;
	5) # the count comes before the event
		change "$server" 's.replace("		auto process = _process.lock();\n		bool written", "		_signal(DSERVER_KQCHAN_COUNT_ANSWER);\n		auto process = _process.lock();\n		bool written").replace("		_signal(written ? DSERVER_KQCHAN_COUNT_ANSWER : DSERVER_KQCHAN_COUNT_FAILED);\n", "		(void)written;\n")' ;;
	6) # a step that came to nothing is not counted
		change "$server" 's.replace("		count = DSERVER_KQCHAN_COUNT_STEP;\n", "")' ;;
	7) # the server keeps the channel after a detach
		change "$server" 's.replace("process->unregisterKqchan(shared_from_this());", "")' ;;
	8) # the server looks into a process that execs
		change "$server" 's.replace("proc->execPending()", "false")' ;;
	9) # the child of a fork treats the channel as its own
		change "$client" 's.replace("int forked = (kn->kn_kq->kq_id < 0);", "int forked = 0;")' ;;
	10) # the server adds nothing for a notification
		change "$server" 's.replace("		_signal(DSERVER_KQCHAN_COUNT_NOTIFY);\n", "").replace("count |= DSERVER_KQCHAN_COUNT_NOTIFY;", "")' ;;
	*) echo "kqchan-break: no break $1" >&2; exit 2 ;;
esac
