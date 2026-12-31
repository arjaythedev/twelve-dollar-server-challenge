/* io_uring plumbing for a one-thread HTTP server: descriptor tables, accepts,
   receives into provided buffers, sends from pooled chunks, and closes. What
   a request means, and what to answer, is the Zane program's business.

   Every accepted socket is a direct descriptor, a slot of a ring's file
   table. A table holds at most RLIMIT_NOFILE sockets, so the server adds a
   ring when the last one is nearly full. A connection's number is its ring
   times 65536 plus its slot. */
#define _GNU_SOURCE
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/io_uring.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MAX_RINGS 32
#define SQ_SIZE 4096u
#define CQ_SIZE 32768u
#define SLOT_BITS 16
/* A listen queue holds at most net.core.somaxconn (4,096 by default)
   connections, so eight listeners on the port hold eight times as many
   through a ramp or a slow pass. */
#define LISTENERS 8
#define ACCEPTS 512
/* A GET is some 150 bytes and a POST with its token some 550. */
#define BUFFER_SIZE 1024u
#define BUFFERS 2048u
/* Polls return at least this far apart, so that each finds many requests and
   the cost of waking up is shared among them. Clients may wait 500 ms, and a
   server too busy to keep the pace never sleeps. */
#define PACE_NS 10000000
/* Responses are written one after another into chunks, each free again once
   the kernel has sent all of them. No response reaches RESPONSE_ROOM: a feed
   of 20 posts of 500 characters, each escaped as six bytes, is 65 KB; one of
   4-byte characters is smaller still. */
#define CHUNK_SIZE (512u << 10)
#define RESPONSE_ROOM (96u << 10)
#define SPARE_CHUNKS 4
#define LENGTH_DIGITS 6

enum { OP_ACCEPT = 1, OP_RECEIVE, OP_SEND, OP_SHUTDOWN, OP_CLOSE };
enum { EVENT_DATA = 1, EVENT_SENT = 2, EVENT_ENDED = 3, EVENT_FAILED = 4, EVENT_CLOSED = 5 };

typedef struct chunk {
	struct chunk *next;
	uint32_t used, sending;
	uint8_t bytes[];
} chunk;

typedef struct {
	chunk *out;
	uint32_t length;
	uint16_t life; /* tells a slot's later connections from its earlier ones */
	bool open, closing;
} connection;

typedef struct {
	int fd;
	unsigned *sq_head, *sq_tail, sq_mask, sq_entries, queued;
	unsigned *cq_head, *cq_tail, cq_mask;
	struct io_uring_sqe *sqes;
	struct io_uring_cqe *cqes;
	struct io_uring_buf_ring *buffer_ring;
	uint8_t *buffers;
	uint16_t buffer_tail;
	connection *connections;
	unsigned open, accepting[LISTENERS];
	bool full;
	/* Connections whose receive ended because no buffer was free: the life
	   and the slot of each. */
	uint32_t *starved;
	unsigned starved_head, starved_count;
} ring;

typedef struct {
	int32_t kind;
	uint32_t connection;
	const uint8_t *data;
	uint32_t size;
	uint16_t buffer;
} event;

struct net_server {
	ring rings[MAX_RINGS];
	int ring_count, accepting;
	unsigned slots;
	int listeners[LISTENERS];
	event *events;
	int64_t event_count, event_room;
	chunk *chunk, *spare;
	int spares;
	uint32_t start, body;
	bool overflow;
	bool idle;
	time_t retry_ring;
	int64_t last_poll;
};
net_server net_here;

static uint64_t tag(int op, unsigned life, uint32_t where) { return (uint64_t)op << 56 | (uint64_t)life << 32 | where; }

/* ---- Submitting ---- */

static int enter(ring *r, unsigned complete, unsigned flags, long wait_ns) {
	struct __kernel_timespec ts = {.tv_sec = 0, .tv_nsec = wait_ns};
	struct io_uring_getevents_arg arg = {.ts = (uint64_t)(uintptr_t)&ts};
	__atomic_store_n(r->sq_tail, *r->sq_tail + r->queued, __ATOMIC_RELEASE);
	r->queued = 0;
	unsigned submit = *r->sq_tail - __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	return (int)syscall(__NR_io_uring_enter, r->fd, submit, complete, flags | IORING_ENTER_EXT_ARG, &arg, sizeof arg);
}

static unsigned room(const ring *r) {
	return r->sq_entries - (*r->sq_tail + r->queued - __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE));
}

/* Makes room for `count` entries, so that a linked pair is never split. */
static void reserve(ring *r, unsigned count) {
	for (int tries = 0; room(r) < count; tries++) {
		enter(r, 0, 0, 0);
		if (tries == 1000) {
			fprintf(stderr, "net: the kernel takes no more submissions\n");
			abort();
		}
	}
}

static struct io_uring_sqe *entry(ring *r) {
	struct io_uring_sqe *s = &r->sqes[(*r->sq_tail + r->queued++) & r->sq_mask];
	memset(s, 0, sizeof *s);
	return s;
}

static void arm_accept(net_server *n, ring *r, int listener) {
	reserve(r, 1);
	struct io_uring_sqe *s = entry(r);
	s->opcode = IORING_OP_ACCEPT;
	s->fd = n->listeners[listener];
	s->file_index = IORING_FILE_INDEX_ALLOC;
	s->user_data = tag(OP_ACCEPT, 0, (uint32_t)listener);
	r->accepting[listener]++;
}

static void arm_receive(ring *r, uint32_t slot) {
	reserve(r, 1);
	struct io_uring_sqe *s = entry(r);
	s->opcode = IORING_OP_RECV;
	s->flags = IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
	s->ioprio = IORING_RECV_MULTISHOT;
	s->fd = (int)slot;
	s->user_data = tag(OP_RECEIVE, r->connections[slot].life, slot);
}

/* ---- Rings ---- */

static void give_buffer(ring *r, uint16_t id) {
	struct io_uring_buf *b = &r->buffer_ring->bufs[r->buffer_tail++ & (BUFFERS - 1)];
	b->addr = (uint64_t)(uintptr_t)(r->buffers + (size_t)id * BUFFER_SIZE);
	b->len = BUFFER_SIZE;
	b->bid = id;
}

static void show_buffers(ring *r) { __atomic_store_n(&r->buffer_ring->tail, r->buffer_tail, __ATOMIC_RELEASE); }

static void *map(size_t size, int fd, off_t offset) {
	int flags = fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED | MAP_POPULATE;
	void *at = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, fd, offset);
	return at == MAP_FAILED ? NULL : at;
}

static int open_ring(net_server *n) {
	ring *r = &n->rings[n->ring_count];
	memset(r, 0, sizeof *r);
	struct io_uring_params p = {.cq_entries = CQ_SIZE};
	p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQSIZE | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_CLAMP;
	r->fd = (int)syscall(__NR_io_uring_setup, SQ_SIZE, &p);
	if (r->fd < 0) return errno;
	size_t sq_size = p.sq_off.array + p.sq_entries * sizeof(unsigned);
	size_t cq_size = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	uint8_t *rings = map(sq_size > cq_size ? sq_size : cq_size, r->fd, IORING_OFF_SQ_RING);
	r->sqes = map(p.sq_entries * sizeof(struct io_uring_sqe), r->fd, IORING_OFF_SQES);
	/* Pages of these are only taken once they are used. */
	r->buffer_ring = map(BUFFERS * sizeof(struct io_uring_buf), -1, 0);
	r->buffers = map((size_t)BUFFERS * BUFFER_SIZE, -1, 0);
	r->connections = map(n->slots * sizeof(connection), -1, 0);
	r->starved = map(n->slots * sizeof(uint32_t), -1, 0);
	int error = rings && r->sqes && r->buffer_ring && r->buffers && r->connections && r->starved ? 0 : ENOMEM;
	if (!error) {
		struct io_uring_rsrc_register files = {.nr = n->slots, .flags = IORING_RSRC_REGISTER_SPARSE};
		if (syscall(__NR_io_uring_register, r->fd, IORING_REGISTER_FILES2, &files, sizeof files) < 0) error = errno;
	}
	if (!error) {
		/* Ubuntu's 6.8.0-136 and later refuse a registration whose reserved
		   words are zero (Launchpad 2162843), so a refused one is tried once
		   more with a word set, which every other kernel refuses. */
		struct io_uring_buf_reg reg = {.ring_addr = (uint64_t)(uintptr_t)r->buffer_ring, .ring_entries = BUFFERS};
		long done = syscall(__NR_io_uring_register, r->fd, IORING_REGISTER_PBUF_RING, &reg, 1);
		if (done < 0 && errno == EINVAL) {
			reg.resv[0] = 1;
			done = syscall(__NR_io_uring_register, r->fd, IORING_REGISTER_PBUF_RING, &reg, 1);
		}
		if (done < 0) error = errno;
	}
	if (error) {
		/* Closing the ring frees what it registered; the maps are left to the
		   next attempt's failure or success, which is rare enough. */
		close(r->fd);
		return error;
	}
	r->sq_head = (unsigned *)(rings + p.sq_off.head);
	r->sq_tail = (unsigned *)(rings + p.sq_off.tail);
	r->sq_mask = *(unsigned *)(rings + p.sq_off.ring_mask);
	r->sq_entries = p.sq_entries;
	r->cq_head = (unsigned *)(rings + p.cq_off.head);
	r->cq_tail = (unsigned *)(rings + p.cq_off.tail);
	r->cq_mask = *(unsigned *)(rings + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *)(rings + p.cq_off.cqes);
	unsigned *array = (unsigned *)(rings + p.sq_off.array);
	for (unsigned i = 0; i < p.sq_entries; i++) array[i] = i;
	for (unsigned i = 0; i < BUFFERS; i++) give_buffer(r, (uint16_t)i);
	show_buffers(r);
	n->ring_count++;
	return 0;
}

static unsigned accepts_per_listener(const net_server *n) {
	unsigned most = n->slots / 16 / LISTENERS;
	if (most > ACCEPTS / LISTENERS) most = ACCEPTS / LISTENERS;
	return most ? most : 1;
}

/* Accepting leaves a ring while more slots are free than accepts are in
   flight: one that finds the table full has already taken its connection off
   the listen queue and drops it. */
static unsigned margin(const net_server *n) { return accepts_per_listener(n) * LISTENERS + 64; }

static void keep_accepting(net_server *n) {
	ring *r = &n->rings[n->accepting];
	if (r->full) {
		int next = 0;
		while (next < n->ring_count && n->rings[next].full) next++;
		if (next == n->ring_count) {
			time_t now = time(NULL);
			if (next == MAX_RINGS || now < n->retry_ring) return;
			int error = open_ring(n);
			if (error) {
				fprintf(stderr, "net: cannot add a ring: %s\n", strerror(error));
				n->retry_ring = now + 1;
				return;
			}
		}
		n->accepting = next;
		r = &n->rings[next];
	}
	for (int i = 0; i < LISTENERS; i++)
		while (r->accepting[i] < accepts_per_listener(n)) arm_accept(n, r, i);
}

/* ---- Listening ---- */

static int listener(struct in_addr ip, int port, int *out) {
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) return errno;
	int one = 1;
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr = ip};
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one) < 0 ||
	    /* Accepted sockets inherit it. */
	    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 65535) < 0) {
		int error = errno;
		close(fd);
		return error;
	}
	/* Accepted sockets inherit both. The kernel acknowledges a request together
	   with its response instead of in a segment of its own, as long as the
	   response follows within 40 ms. And a receive window for a few requests
	   is enough. */
	int off = 0, window = 16384;
	setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &off, sizeof off);
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &window, sizeof window);
	*out = fd;
	return 0;
}

int32_t net_listen(net_server *n, const char *host, int32_t port) {
	struct in_addr ip;
	if (inet_pton(AF_INET, host, &ip) != 1) return EINVAL;
	signal(SIGPIPE, SIG_IGN);
	struct rlimit limit;
	if (getrlimit(RLIMIT_NOFILE, &limit) < 0) return errno;
	limit.rlim_cur = limit.rlim_max;
	setrlimit(RLIMIT_NOFILE, &limit);
	getrlimit(RLIMIT_NOFILE, &limit);
	n->slots = limit.rlim_cur > 1u << SLOT_BITS ? 1u << SLOT_BITS : (unsigned)limit.rlim_cur;
	n->event_room = 1 << 16;
	n->events = malloc((size_t)n->event_room * sizeof *n->events);
	if (!n->events) return ENOMEM;
	int error = open_ring(n);
	for (int i = 0; i < LISTENERS && !error; i++) error = listener(ip, port, &n->listeners[i]);
	if (!error) keep_accepting(n);
	return error;
}

/* ---- Completions ---- */

static event *add_event(net_server *n, int kind, int index, uint32_t slot) {
	if (n->event_count == n->event_room) {
		event *more = realloc(n->events, (size_t)n->event_room * 2 * sizeof *more);
		if (!more) abort();
		n->events = more;
		n->event_room *= 2;
	}
	event *e = &n->events[n->event_count++];
	*e = (event){.kind = kind, .connection = (uint32_t)index << SLOT_BITS | slot};
	return e;
}

static void release(net_server *n, connection *c) {
	chunk *k = c->out;
	c->out = NULL;
	if (!k || --k->sending || k == n->chunk) return;
	if (n->spares == SPARE_CHUNKS) {
		free(k);
		return;
	}
	k->next = n->spare;
	n->spare = k;
	n->spares++;
}

static void starve(net_server *n, ring *r, uint32_t slot) {
	r->starved[(r->starved_head + r->starved_count++) % n->slots] = (uint32_t)r->connections[slot].life << SLOT_BITS | slot;
}

static void received(net_server *n, int index, const struct io_uring_cqe *q, uint32_t slot, connection *c) {
	ring *r = &n->rings[index];
	bool current = c->open && !c->closing && c->life == (uint16_t)(q->user_data >> 32);
	bool buffered = q->flags & IORING_CQE_F_BUFFER;
	uint16_t id = (uint16_t)(q->flags >> IORING_CQE_BUFFER_SHIFT);
	if (!current || q->res <= 0) {
		if (buffered) give_buffer(r, id);
		if (!current) return;
		/* Arming every starved receive at once would only starve them again,
		   so they wait in line for buffers. */
		if (q->res == -ENOBUFS) starve(n, r, slot);
		else add_event(n, EVENT_ENDED, index, slot);
		return;
	}
	event *e = add_event(n, EVENT_DATA, index, slot);
	e->data = r->buffers + (size_t)id * BUFFER_SIZE;
	e->size = (uint32_t)q->res;
	e->buffer = id;
	if (!(q->flags & IORING_CQE_F_MORE)) starve(n, r, slot);
}

static void complete(net_server *n, int index, const struct io_uring_cqe *q) {
	ring *r = &n->rings[index];
	uint32_t slot = (uint32_t)q->user_data;
	switch (q->user_data >> 56) {
	case OP_ACCEPT:
		r->accepting[slot]--;
		if (q->res >= 0) {
			connection *c = &r->connections[q->res];
			*c = (connection){.life = (uint16_t)(c->life + 1), .open = true};
			arm_receive(r, (uint32_t)q->res);
			if (++r->open + margin(n) >= n->slots) r->full = true;
		} else if (q->res == -ENFILE) {
			r->full = true;
		}
		break;
	case OP_RECEIVE:
		received(n, index, q, slot, &r->connections[slot]);
		break;
	case OP_SEND: {
		connection *c = &r->connections[slot];
		if (!c->out) break;
		bool whole = q->res == (int32_t)c->length;
		release(n, c);
		if (!c->closing) add_event(n, whole ? EVENT_SENT : EVENT_FAILED, index, slot);
		break;
	}
	case OP_CLOSE: {
		connection *c = &r->connections[slot];
		if (!c->open) break;
		c->open = false;
		r->open--;
		if (r->full && r->open + 2 * margin(n) < n->slots) r->full = false;
		add_event(n, EVENT_CLOSED, index, slot);
		break;
	}
	default:
		break;
	}
}

static void harvest(net_server *n, int index) {
	ring *r = &n->rings[index];
	unsigned head = *r->cq_head, tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	while (head != tail) complete(n, index, &r->cqes[head++ & r->cq_mask]);
	__atomic_store_n(r->cq_head, head, __ATOMIC_RELEASE);
}

static bool feed_starved(net_server *n, ring *r) {
	/* Half the buffers, so that the receives still armed find some too. */
	for (unsigned i = 0; i < BUFFERS / 2 && r->starved_count; i++) {
		uint32_t next = r->starved[r->starved_head], slot = next & ((1u << SLOT_BITS) - 1);
		r->starved_head = (r->starved_head + 1) % n->slots;
		r->starved_count--;
		connection *c = &r->connections[slot];
		if (c->open && !c->closing && c->life == next >> SLOT_BITS) arm_receive(r, slot);
	}
	return r->starved_count > 0;
}

static int64_t nanoseconds(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int64_t net_poll(net_server *n, int32_t wait) {
	for (int64_t i = 0; i < n->event_count; i++) {
		event *e = &n->events[i];
		if (e->kind == EVENT_DATA) give_buffer(&n->rings[e->connection >> SLOT_BITS], e->buffer);
	}
	n->event_count = 0;
	keep_accepting(n);
	for (int i = 0; i < n->ring_count; i++) {
		show_buffers(&n->rings[i]);
		if (feed_starved(n, &n->rings[i])) wait = 0;
	}
	/* Completions are only posted inside an enter that asks for events, and
	   newer kernels post at most a few more of them than it asks for. The
	   first ring goes last and waits, so that nothing queued on the others
	   sits behind the wait. */
	for (int i = n->ring_count - 1; i >= 0; i--) {
		if (i > 0 || !wait) enter(&n->rings[i], 4096, IORING_ENTER_GETEVENTS, 0);
		/* With nothing going on, one completion ends the wait. */
		else if (wait > 1 && n->idle && n->ring_count == 1) enter(&n->rings[i], 1, IORING_ENTER_GETEVENTS, 100000000);
		else {
			int64_t left = n->last_poll + PACE_NS - nanoseconds();
			enter(&n->rings[i], CQ_SIZE / 4, IORING_ENTER_GETEVENTS, left > 0 && left < PACE_NS ? left : 0);
		}
	}
	n->last_poll = nanoseconds();
	for (int i = 0; i < n->ring_count; i++) harvest(n, i);
	n->idle = n->event_count == 0;
	return n->event_count;
}

int32_t net_event_kind(const net_server *n, int64_t i) { return i >= 1 && i <= n->event_count ? n->events[i - 1].kind : 0; }
int64_t net_event_connection(const net_server *n, int64_t i) { return i >= 1 && i <= n->event_count ? n->events[i - 1].connection : 0; }
zane_bytes net_event_bytes(const net_server *n, int64_t i) {
	if (i < 1 || i > n->event_count || n->events[i - 1].kind != EVENT_DATA) return (zane_bytes){0};
	return (zane_bytes){n->events[i - 1].data, n->events[i - 1].size};
}

/* ---- Responses ---- */

static uint8_t *space(net_server *n, size_t size) {
	/* `begin` left RESPONSE_ROOM, and a response past it becomes an error. */
	if (n->overflow || n->chunk->used - n->start + size > RESPONSE_ROOM) {
		n->overflow = true;
		return NULL;
	}
	uint8_t *at = n->chunk->bytes + n->chunk->used;
	n->chunk->used += (uint32_t)size;
	return at;
}

/* Most pieces of a response are short, and two moves that overlap are quicker
   than a call of `memcpy`. */
static void copy(uint8_t *to, const uint8_t *from, size_t size) {
	if (size > 32 || size < 4) {
		memcpy(to, from, size);
	} else if (size > 16) {
		memcpy(to, from, 16);
		memcpy(to + size - 16, from + size - 16, 16);
	} else if (size > 8) {
		memcpy(to, from, 8);
		memcpy(to + size - 8, from + size - 8, 8);
	} else {
		memcpy(to, from, 4);
		memcpy(to + size - 4, from + size - 4, 4);
	}
}

void net_put(net_server *n, zane_bytes text) {
	uint8_t *at = space(n, text.size);
	if (at) copy(at, text.data, text.size);
}

void net_slice(net_server *n, zane_bytes text, int64_t from, int64_t count) {
	if (count <= 0) return;
	if (from < 1 || (uint64_t)count > text.size || (uint64_t)(from - 1) > text.size - (uint64_t)count) {
		n->overflow = true;
		return;
	}
	uint8_t *at = space(n, (size_t)count);
	if (at) copy(at, text.data + from - 1, (size_t)count);
}

void net_byte(net_server *n, uint8_t byte) {
	uint8_t *at = space(n, 1);
	if (at) *at = byte;
}

static int digits(uint64_t value, uint8_t out[20]) {
	int at = 20;
	do out[--at] = (uint8_t)('0' + value % 10);
	while (value /= 10);
	return at;
}

void net_number(net_server *n, int64_t value) {
	uint8_t text[20];
	if (value < 0) net_byte(n, '-');
	int at = digits(value < 0 ? -(uint64_t)value : (uint64_t)value, text);
	uint8_t *to = space(n, (size_t)(20 - at));
	/* A loop, since the moves of `copy` would wait for the digits' stores. */
	if (to) for (int i = at; i < 20; i++) to[i - at] = text[i];
}

/* Starts a response whose head is all but the length of the body. */
void net_begin(net_server *n, zane_bytes head) {
	if (n->chunk && !n->chunk->sending) {
		n->chunk->used = 0;
	} else if (!n->chunk || n->chunk->used + RESPONSE_ROOM > CHUNK_SIZE) {
		if (n->spare) {
			n->chunk = n->spare;
			n->spare = n->spare->next;
			n->spares--;
		} else {
			n->chunk = malloc(sizeof(chunk) + CHUNK_SIZE);
			if (!n->chunk) abort();
		}
		n->chunk->used = n->chunk->sending = 0;
	}
	n->start = n->chunk->used;
	n->overflow = false;
	net_put(n, head);
	net_put(n, (zane_bytes){(const uint8_t *)"Content-Length:       \r\n\r\n", 26});
	n->body = n->chunk->used;
}

/* Drops the response being written. */
void net_restart(net_server *n) { n->chunk->used = n->start; }

/* Fills in the length and sends the response. */
void net_finish(net_server *n, int64_t where) {
	ring *r = &n->rings[where >> SLOT_BITS];
	uint32_t slot = (uint32_t)where & ((1u << SLOT_BITS) - 1);
	connection *c = &r->connections[slot];
	if (n->overflow) {
		net_restart(n);
		net_begin(n, (zane_bytes){(const uint8_t *)"HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\n", 68});
		net_put(n, (zane_bytes){(const uint8_t *)"{\"error\":\"internal server error\"}", 33});
	}
	if (!c->open || c->closing || c->out) {
		net_restart(n);
		return;
	}
	uint8_t text[20];
	int at = digits(n->chunk->used - n->body, text);
	/* The head ends in six spaces, a line break and the blank line. */
	memcpy(n->chunk->bytes + n->body - 4 - (20 - at), text + at, (size_t)(20 - at));
	c->out = n->chunk;
	c->length = n->chunk->used - n->start;
	n->chunk->sending++;
	reserve(r, 1);
	struct io_uring_sqe *s = entry(r);
	s->opcode = IORING_OP_SEND;
	s->flags = IOSQE_FIXED_FILE;
	s->fd = (int)slot;
	s->addr = (uint64_t)(uintptr_t)(n->chunk->bytes + n->start);
	s->len = c->length;
	/* The kernel sends the rest itself when the socket takes only a part. */
	s->msg_flags = MSG_NOSIGNAL | MSG_WAITALL;
	s->user_data = tag(OP_SEND, c->life, slot);
}

/* The shutdown ends the receive, and a send, that may still be in flight; the
   close then frees the slot. */
void net_close(net_server *n, int64_t where) {
	ring *r = &n->rings[where >> SLOT_BITS];
	uint32_t slot = (uint32_t)where & ((1u << SLOT_BITS) - 1);
	connection *c = &r->connections[slot];
	if (!c->open || c->closing) return;
	c->closing = true;
	reserve(r, 2);
	struct io_uring_sqe *s = entry(r);
	s->opcode = IORING_OP_SHUTDOWN;
	s->flags = IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK;
	s->fd = (int)slot;
	s->len = SHUT_RDWR;
	s->user_data = tag(OP_SHUTDOWN, c->life, slot);
	s = entry(r);
	s->opcode = IORING_OP_CLOSE;
	s->file_index = slot + 1;
	s->user_data = tag(OP_CLOSE, c->life, slot);
}

/* ---- The process ---- */

/* `strtoul` would tie the program to the C library of 2024 and later. */
static unsigned long hex(const char *at, const char **end) {
	unsigned long value = 0;
	for (;; at++) {
		if (*at >= '0' && *at <= '9') value = value * 16 + (unsigned long)(*at - '0');
		else if (*at >= 'a' && *at <= 'f') value = value * 16 + (unsigned long)(*at - 'a') + 10;
		else break;
	}
	*end = at;
	return value;
}

/* Locks the program's code and constants in memory, as far as RLIMIT_MEMLOCK
   goes: with no swap, a machine short of memory drops them first, and every
   page read back from disk then stalls all connections. Gives the bytes
   locked. */
int64_t net_pin_code(net_server *n) {
	(void)n;
	char program[512], line[1024];
	ssize_t length = readlink("/proc/self/exe", program, sizeof program - 1);
	FILE *maps = fopen("/proc/self/maps", "r");
	int64_t locked = 0;
	if (length > 0 && maps) {
		program[length] = 0;
		while (fgets(line, sizeof line, maps)) {
			/* from-to access offset device inode path */
			char *path = strchr(line, '/');
			const char *next;
			unsigned long from = hex(line, &next), to = hex(next + 1, &next);
			if (!path) continue;
			path[strcspn(path, "\n")] = 0;
			if (strcmp(path, program) == 0 && next[2] != 'w' && mlock((void *)from, to - from) == 0) locked += (int64_t)(to - from);
		}
	}
	if (maps) fclose(maps);
	return locked;
}

int64_t net_milliseconds(const net_server *n) {
	(void)n;
	return nanoseconds() / 1000000;
}
int64_t net_unix_seconds(const net_server *n) {
	(void)n;
	return (int64_t)time(NULL);
}
