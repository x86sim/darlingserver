// Sends messages of many sizes to a port of its own and compares what arrives: the server takes a message out of the
// sender's memory in one or two reads, depending on its size. Each message ends where the mapped memory ends, so a read
// past the size the sender gave fails the send; one that is really cut off there must fail with
// MACH_SEND_INVALID_DATA, and the ones too small for a header, or for the descriptor count they claim, with
// MACH_SEND_MSG_TOO_SMALL. Each message names a reply port: without one, Darling's libsystem_kernel keeps a message of up
// to 236 bytes to a port of the same task in the task's shared queue (mach_sq.c), and the server never reads it. Prints
// PASS or the first difference.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define AREA (256 * 1024)

static mach_port_t port;

static mach_msg_header_t* message_at_end(char* end, mach_msg_size_t size, unsigned seed) {
	unsigned char* bytes = (unsigned char*)(end - size);
	for (mach_msg_size_t i = 0; i < size; ++i) {
		bytes[i] = (unsigned char)(seed + i * 7 + (i >> 8));
	}
	mach_msg_header_t* header = (mach_msg_header_t*)bytes;
	header->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MAKE_SEND);
	header->msgh_size = size;
	header->msgh_remote_port = port;
	header->msgh_local_port = port; // so that it goes through the server
	header->msgh_voucher_port = MACH_PORT_NULL;
	header->msgh_id = (mach_msg_id_t)(0x5e4d0000 + seed);
	return header;
}

static kern_return_t send(mach_msg_header_t* header, mach_msg_size_t size) {
	return mach_msg(header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, size, 0, MACH_PORT_NULL, 1000, MACH_PORT_NULL);
}

static int expect(const char* what, mach_msg_size_t size, kern_return_t got, kern_return_t want) {
	if (got != want) {
		printf("FAIL: %s, size %u: %#x, not %#x\n", what, size, got, want);
	}
	return got != want;
}

int main(void) {
	static char received[AREA + sizeof(mach_msg_max_trailer_t)] __attribute__((aligned(8)));
	const size_t page = (size_t)getpagesize();
	char* area = mmap(NULL, AREA + page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (area == MAP_FAILED || munmap(area + AREA, page) != 0 ||
	    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) {
		perror("setup");
		return 2;
	}
	char* end = area + AREA;

	const mach_msg_size_t large[] = { 4092, 4096, 4100, 16384, 65536 + 4, 200000 };
	unsigned count = 0;
	for (mach_msg_size_t size = sizeof(mach_msg_header_t);; ) {
		mach_msg_header_t* header = message_at_end(end, size, count);
		if (expect("send", size, send(header, size), MACH_MSG_SUCCESS)) {
			return 1;
		}
		mach_msg_header_t* reply = (mach_msg_header_t*)received;
		if (expect("receive", size, mach_msg(reply, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(received), port, 1000, MACH_PORT_NULL), MACH_MSG_SUCCESS)) {
			return 1;
		}
		if (reply->msgh_size != size || reply->msgh_id != header->msgh_id ||
		    memcmp(reply + 1, header + 1, size - sizeof(*header)) != 0) {
			printf("FAIL: size %u arrived as %u bytes, id %#x, or with another body\n", size, reply->msgh_size, (unsigned)reply->msgh_id);
			return 1;
		}
		mach_msg_destroy(reply); // the send right to the reply port
		++count;
		if (size < 4092) {
			size += 4;
		} else {
			unsigned next = 0;
			while (next < sizeof(large) / sizeof(large[0]) && large[next] <= size) {
				++next;
			}
			if (next == sizeof(large) / sizeof(large[0])) {
				break;
			}
			size = large[next];
		}
	}

	// the last bytes of the size the sender gives are not mapped
	const mach_msg_size_t cut[] = { sizeof(mach_msg_header_t) + 4, 64, 1024, 2048, 2052, 4096, 16384 };
	for (unsigned i = 0; i < sizeof(cut) / sizeof(cut[0]); ++i) {
		if (expect("cut off", cut[i], send(message_at_end(end, cut[i] - 4, i), cut[i]), MACH_SEND_INVALID_DATA)) {
			return 1;
		}
	}

	mach_msg_header_t* header = message_at_end(end, sizeof(*header), 0);
	if (expect("less than a header", sizeof(*header) - 4, send(header, sizeof(*header) - 4), MACH_SEND_MSG_TOO_SMALL) ||
	    expect("no whole word", sizeof(*header) + 2, send(header, sizeof(*header) + 2), MACH_SEND_MSG_TOO_SMALL)) {
		return 1;
	}
	// (not at the end of the memory: libsystem_kernel itself may look for the count)
	header = message_at_end(end - 64, sizeof(*header), 0);
	header->msgh_bits |= MACH_MSGH_BITS_COMPLEX;
	if (expect("complex without a descriptor count", sizeof(*header), send(header, sizeof(*header)), MACH_SEND_MSG_TOO_SMALL)) {
		return 1;
	}

	printf("PASS: %u sizes arrived whole\n", count);
	return 0;
}
