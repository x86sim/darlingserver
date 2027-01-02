# A Mach port channel on an eventfd

Today every EVFILT_MACHPORT knote has a SOCK_SEQPACKET pair to darlingserver: 5,284 bytes of kernel memory with both
epoll entries, 1,700 to 2,800 of them in a phone. An eventfd that both sides hold, in the client's epoll only: 649.
Semantics stay those of the socket channel (v1); only what carries the messages changes (v2).

## Who owns what

| Thing | Owner | The other side |
|---|---|---|
| the port, its queue, the server's knote, `Kqchan::MachPort` | server | - |
| the eventfd: one open file, made by the server (O_NONBLOCK, CLOEXEC), a descriptor on each side | both | the file goes with the last descriptor |
| the count in it | the server only adds, the client only reads (which takes all) | |
| the shared block in the knote (`armed`, `sequence`, `wanted`, `thread`, and new: `event`) | client's memory | the server writes `sequence`, `wanted`, `event` with process_vm_writev, between "arm" and its answer to "detach" |
| the channel's id, 31 bits, never used twice in a process | client | the server finds the channel by (process, id) |

## Messages

Client to server: one datagram on the thread's own server socket, `dserver_callnum_kqchan_post` (one way, like push_reply):
{id, address of the shared block, the same request struct as in v1}. The server runs the same `_arm/_modify/_read/_detach`.

Server to client: first the payload, if there is one, into `event` (write 1), then an addition to the eventfd (write 2). The count
has a field for each kind, so additions that merge lose nothing:

| bits | kind | payload | at most outstanding |
|---|---|---|---|
| 0-7 | answer to the request | read: kevent and code | 1 (requests are made under the kqueue's lock, one at a time) |
| 8-15 | answer: the request failed | - | 1 |
| 16-23 | a processed inline event | kevent, MORE | 1 (one per `armed` value; the client arms anew only after it took all up to `sequence`) |
| 24-31 | notification: "the port has something, read" | - | 1 (`_canSendNotification`; a modify does not open it again, as the client skips nothing) |
| 32-39 | answer: the read found nothing | - | 1 |
| 40-63 | inline processings finished (processed, none, or not done) | - | one per step of `sequence` |

One `event` slot is enough: a read is sent only after `mp_quiesce` (armed = 0 and all up to `sequence` taken), and with
armed = 0 the server processes nothing inline.

## No wake-up is lost

- The server writes the payload before it adds. The client reads the count before the payload. Both are system calls on one
  file, so who sees the count sees the payload.
- The epoll entry is level-triggered: the descriptor stays readable until someone takes the count. An addition after the take
  makes it readable again. An addition before it is part of what was taken, in its own field.
- What a thread takes together with the event it returns with, or while it waits for an answer, goes into the knote's flags
  (MP_PENDING_READ, pending events) and is in no descriptor any more. Threads that sleep in epoll_wait() would not hear of it. So
  after every copyout (`linux_machport_after_copyout`), and after a modify and an enable, the kqueue's wake descriptor is raised
  if an enabled knote has work. (The channel with a socket needs this, too: the server's `wanted` is in no socket.)
- A take that finds nothing (another thread was faster) is a dropped event, as in v1.
- The client counts finished processings (`consumed`) against `sequence`; the server adds one for every step of its own counter,
  also when it could not write `sequence`, so the two cannot drift apart.

## Cases

- **Level, EV_CLEAR, EV_DISPATCH, EV_DISABLE.** As today: the filter is level-triggered and EV_CLEAR changes nothing for it. A disabled
  knote is out of the epoll; the count stays and makes it ready at once when it is added again (checked on this kernel).
- **The knote is deleted while another thread waits.** With a socket, closing took the entry out of the epoll. An eventfd that the
  server still holds stays in it, with a pointer to a freed knote (checked: it does). So a delete always does
  EPOLL_CTL_DEL, also for a disabled knote (ENOENT is fine), then "detach", waits for its answer, and closes. An epoll_wait that
  returned the knote before is handled as today (KNFL_KNOTE_DELETED, knotes are freed only when nobody is in the kqueue).
- **Detach.** Always sent in v2 (v1 only when armed: there the hang-up told the server). The server answers when no operation of its
  own touches the client's memory any more, also when an inline event is being received, then drops the channel: that one, not
  whichever has its number by then. After the answer it writes nothing.
- **An open that fails in the client.** At the descriptor limit the answer comes without its descriptor, and the server has a channel
  that nobody knows. The client sends a detach without an address of a shared block, which has no answer and does nothing for a number that does not
  exist. It does so only once this server has given it an eventfd: an older one would answer the unknown call.
- **Fork.** The child has the descriptor too, closes it, sends nothing and never reads it: the parent's count is untouched. The
  child is another process to the server, so a stray post with the parent's id finds no channel.
- **Exec.** CLOEXEC closes the client's descriptor, but the server gets no hang-up, and the next image numbers its channels from 1 again.
  (a) From the announcement of an exec until it is known to have failed the server starts nothing inline and adds only
  "notification", which is right if the exec fails. (b) The new image's first check-in takes the old channels out and marks them
  (`imageGone()`): a receive that was suspended meanwhile then neither writes its event nor ends the process, and neither
  does one whose write fails while an exec is announced. (The receive's own copy of the message can still go to an old address, as it can with a
  socket.) (c) After the exec of a Linux program (a) stays on until the process ends.
- **The process dies in the middle.** As today: `notifyDead()` drops its channels; a write into it fails and is ignored.
- **A thread dies or is interrupted in the middle of a request.** As today: the wait goes on after a signal (EINTR); signals and
  server-to-client calls reach a thread in this wait as they reach one in recv().
- **The server dies.** In the modes with a PID namespace everything dies with it. In non-root mode only launchd does (PR_SET_PDEATHSIG): other
  programs sleep on, also those that a socket's hang-up would have ended through a failed kevent. Programs that waited in mach_msg() or any
  other call to the server did so before, too. Nothing simple ends them: they are not the server's children, and no descriptor they all watch
  closes with it.
- **The program closes the channel's descriptor, or puts another file on its number.** Every error of the read but EAGAIN and EINTR ends the
  program; with a socket the failed call did.
- **The program clears O_NONBLOCK.** It is a flag of the open file, so it holds for the server's descriptor, too. An addition then blocks once the
  count would pass 2^64 - 2: a program that fills the count itself can stop the server, and with it its own container. Accepted: what runs in a container can
  end it in simpler ways.
- **A request that names no channel, or is malformed.** Would leave the client waiting. v1 closed the channel and the client aborted. v2:
  answer "failed" if the channel is known, else end the process and say so in the log, as for a call that throws.
- **The payload cannot be written** though the process lives: the message is gone; the process is ended, as above.

## Old and new together

- A new client asks for v2 with its id in the upper half of `saved_filter_flags` (64 bits, of which 32 are used). An old server drops
  these bits (`kn_sfflags` has 32) and answers with a socket.
- A new server gives a socket to who does not ask, an eventfd to who does.
- What came back says which it is: a socket or not (one fstat when the knote is made). The client keeps v1 for that.
- A post is sent only on a channel that came as an eventfd, so no old server ever gets one.

## Tests

`tests/run-host.sh kqchan_channel` runs libkqueue's real src/linux/machport.c against the real channel code of src/kqchan.cpp, on both kinds of
channel: many ports, senders and waiting threads, merged additions, a notification taken with a read's answer while others sleep, deletion in every
state, fork, exec, bad requests. `BREAK=1` to `10` breaks one rule each (tests/host/kqchan-break.sh), and the test must fail.
`call_kqchan_post` sends a request through the real `Call::callFromMessage()`. In a phone: x86sim's tests/arm64/portstress.
