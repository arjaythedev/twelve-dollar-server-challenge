// liburing's SQE builders are inline functions. This file wraps them and owns
// the memory shared with Linux. Scheduling, slot lifetimes and HTTP live in Blood.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <liburing.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

enum { NBUF = 2048, WIDTH = 1024, GROUP = 1 };
struct channel {
    struct io_uring ring;
    struct io_uring_buf_ring *buffers;
    unsigned char *data;
    unsigned first, returned;
};

uint64_t net_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int64_t net_seconds(void) { return time(NULL); }

int net_listen(const char *address, int port) {
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (inet_pton(AF_INET, address, &addr.sin_addr) != 1) return -EINVAL;
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -errno;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof yes) != 0) {
        int err = errno;
        close(s);
        return -err;
    }
    setsockopt(s, IPPROTO_TCP, TCP_DEFER_ACCEPT, &yes, sizeof yes);
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) || listen(s, 65535)) {
        int err = errno;
        close(s);
        return -err;
    }
    // Request/reply traffic can piggyback the ACK on the response. Set
    // this after listen so accepted sockets start in ping-pong mode.
    int immediate = 0;
    setsockopt(s, IPPROTO_TCP, TCP_QUICKACK, &immediate, sizeof immediate);
    return s;
}

unsigned net_slots(void) {
    struct rlimit lim;
    if (getrlimit(RLIMIT_NOFILE, &lim) || lim.rlim_cur < 64) return 0;
    return lim.rlim_cur >= 65535 ? 65535 : (unsigned)lim.rlim_cur;
}

#ifdef TRAIN  // build.sh's instrumented server only: save the profile on SIGTERM
#include <signal.h>
int __llvm_profile_write_file(void);
static void save(int sig) { (void)sig; _exit(__llvm_profile_write_file()); }
__attribute__((constructor)) static void arm(void) { signal(SIGTERM, save); }
#endif

static void die(const char *what, int rc) {
    fprintf(stderr, "%s: %s (%d)\n", what, strerror(-rc), rc);
    exit(1);
}

// Let the kernel fill the buffers returned so far.
static void publish(struct channel *q) {
    if (!q->buffers || !q->returned) return;
    io_uring_buf_ring_advance(q->buffers, q->returned);
    q->returned = 0;
}

static inline struct io_uring_sqe *entry(struct channel *q) {
    struct io_uring_sqe *sqe = io_uring_get_sqe(&q->ring);
    if (sqe) return sqe;
    publish(q);  // the receives submitted here need them
    int rc;
    do rc = io_uring_submit(&q->ring); while (rc == -EINTR);
    if (rc < 0) die("submit", rc);
    sqe = io_uring_get_sqe(&q->ring);
    if (!sqe) die("submission queue full", -ENOSPC);
    return sqe;
}

static void provide(struct channel *q, int first, int count) {
    struct io_uring_sqe *sqe = entry(q);
    io_uring_prep_provide_buffers(sqe, q->data + WIDTH * first, WIDTH, count, GROUP, first);
    sqe->flags = IOSQE_CQE_SKIP_SUCCESS;
    sqe->user_data = 0;
}

// Linux rejects reserved fields that are not zero. Ubuntu 6.8.0-136 and later
// reversed that test (Launchpad 2162843) and reject the zeros instead, so ask
// again with one bit set. Any other kernel refuses the second request too.
static struct io_uring_buf_ring *shared_buffers(struct io_uring *ring) {
    size_t size = NBUF * sizeof(struct io_uring_buf);
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    struct io_uring_buf_reg reg = {
        .ring_addr = (uintptr_t)p, .ring_entries = NBUF, .bgid = GROUP
    };
    int rc = io_uring_register_buf_ring(ring, &reg, 0);
    if (rc == -EINVAL) {
        reg.resv[0] = 1;
        rc = io_uring_register_buf_ring(ring, &reg, 0);
    }
    if (rc) {
        munmap(p, size);
        return NULL;
    }
    io_uring_buf_ring_init(p);
    return p;
}

struct channel *net_open(unsigned slots) {
    struct channel *q = calloc(1, sizeof *q);
    if (!q || !(q->data = calloc(NBUF, WIDTH))) die("ring buffers", -ENOMEM);
    struct io_uring_params p = {
        .flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                 IORING_SETUP_COOP_TASKRUN | IORING_SETUP_CQSIZE |
                 IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SUBMIT_ALL,
        .cq_entries = 16384
    };
    int rc = io_uring_queue_init_params(2048, &q->ring, &p);
    if (rc < 0) die("io_uring_queue_init", rc);
    rc = io_uring_register_files_sparse(&q->ring, slots);
    if (rc < 0) die("register files", rc);
    q->buffers = shared_buffers(&q->ring);
    if (q->buffers) {
        for (int i = 0; i < NBUF; ++i)
            io_uring_buf_ring_add(q->buffers, q->data + i * WIDTH, WIDTH, i, NBUF-1, i);
        io_uring_buf_ring_advance(q->buffers, NBUF);
    } else {
        // Traditional provided buffers have the same multishot receive
        // semantics, at the cost of a submission for every returned run.
        provide(q, 0, NBUF);
    }
    return q;
}

void net_accept(struct channel *q, int fd, uint64_t tag) {
    struct io_uring_sqe *s = entry(q);
    io_uring_prep_accept_direct(s, fd, NULL, NULL, 0, IORING_FILE_INDEX_ALLOC);
    s->user_data = tag;
}

void net_recv(struct channel *q, int slot, uint64_t tag) {
    struct io_uring_sqe *s = entry(q);
    io_uring_prep_recv_multishot(s, slot, NULL, 0, 0);
    s->flags = IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
    s->buf_group = GROUP;
    s->user_data = tag;
}

// The Blood exchange owns this heap buffer until the matching CQE is consumed.
void net_send(struct channel *q, int slot, uint64_t tag, const void *p, size_t n) {
    struct io_uring_sqe *s = entry(q);
    io_uring_prep_send(s, slot, p, n, MSG_NOSIGNAL);
    s->flags = IOSQE_FIXED_FILE;
    s->user_data = tag;
}

void net_close(struct channel *q, int slot, uint64_t tag) {
    // Shutdown wakes a still-armed multishot receive. Submit both SQEs together.
    if (io_uring_sq_space_left(&q->ring) < 2) {
        publish(q);
        int rc = io_uring_submit(&q->ring);
        if (rc < 0) die("submit before close", rc);
    }
    struct io_uring_sqe *s = entry(q);
    io_uring_prep_shutdown(s, slot, SHUT_RDWR);
    s->flags = IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK | IOSQE_CQE_SKIP_SUCCESS;
    s->user_data = tag;
    s = entry(q);
    io_uring_prep_close_direct(s, slot);
    s->user_data = tag + 1;
}

void net_take(struct channel *q, unsigned id, unsigned n, void *p, size_t cap) {
    if (id >= NBUF || n > WIDTH || n > cap) die("bad receive buffer", -EINVAL);
    void *data = q->data + id * WIDTH;
    if (n) memcpy(p, data, n);
    if (q->buffers) {
        io_uring_buf_ring_add(q->buffers, data, WIDTH, id, NBUF-1, q->returned++);
    } else {
        // Legacy provided buffers are normally delivered in address order.
        // Each return describes only a consecutive run of consumed buffers.
        if (q->returned && q->first + q->returned != id) {
            provide(q, q->first, q->returned);
            q->returned = 0;
        }
        if (!q->returned) q->first = id;
        ++q->returned;
    }
}

// Submit outbound writes to every ring before running receive callbacks.
// Keep receive task work out of the outbound phase.
void net_submit(struct channel *q) {
    publish(q);
    if (q->returned) {
        provide(q, q->first, q->returned);
        q->returned = 0;
    }
    unsigned n = io_uring_sq_ready(&q->ring);
    if (!n) return;
    // liburing's normal submit adds GETEVENTS when TASKRUN is set.
    // Publish this single producer's SQ without that flag. Always use
    // the shared head above so a short submission is retried next pass.
    struct io_uring_sq *sq = &q->ring.sq;
    sq->sqe_head = sq->sqe_tail;
    io_uring_smp_store_release(sq->ktail, sq->sqe_tail);
    int rc = io_uring_enter(q->ring.ring_fd, n, 0, 0, NULL);
    if (rc < 0 && rc != -EINTR && rc != -EBUSY && rc != -EAGAIN) die("submit", rc);
}

int net_flush(struct channel *q, unsigned wait_us, unsigned want) {
    if (!wait_us && !(io_uring_smp_load_acquire(q->ring.sq.kflags) &
                       (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW)))
        return io_uring_cq_ready(&q->ring);
    int rc;
    unsigned ready = io_uring_cq_ready(&q->ring);
    if (wait_us && ready < want) {
        struct io_uring_cqe *cqe;
        struct __kernel_timespec ts = { .tv_nsec = (long long)wait_us * 1000 };
        rc = io_uring_submit_and_wait_timeout(&q->ring, &cqe, want, &ts, NULL);
    } else {
        // Run deferred receives without a completion target. A target with a
        // zero timeout makes Linux arm a timer and reschedule on every ring
        // that has fewer events than the target. Linux 6.8 runs all queued
        // work in one call. Later kernels stop after about 20 items, so ask
        // again while that much progress is being made.
        unsigned before;
        do {
            before = ready;
            rc = io_uring_submit_and_get_events(&q->ring);
            ready = io_uring_cq_ready(&q->ring);
        } while (rc >= 0 && ready < want && ready - before >= 16 &&
                 (io_uring_smp_load_acquire(q->ring.sq.kflags) & IORING_SQ_TASKRUN));
    }
    if (rc < 0 && rc != -ETIME && rc != -EINTR && rc != -EBUSY)
        die("io_uring_enter", rc);
    return io_uring_cq_ready(&q->ring);
}

unsigned net_reap(struct channel *q, struct io_uring_cqe *out, size_t cap) {
    struct io_uring_cq *cq = &q->ring.cq;
    unsigned head = *cq->khead, n = io_uring_cq_ready(&q->ring);
    if (n > cap) n = cap;
    if (!n) return 0;
    unsigned offset = head & cq->ring_mask;
    unsigned first = cq->ring_entries - offset;
    if (first > n) first = n;
    memcpy(out, cq->cqes + offset, first * sizeof *out);
    if (first < n) memcpy(out + first, cq->cqes, (n - first) * sizeof *out);
    io_uring_cq_advance(&q->ring, n);
    return n;
}

// The table of connections is larger than the CPU's own caches, and each event
// starts by reading a random entry. Ask for all of them so the waits overlap.
void net_hint(const uint64_t *peers, size_t count, const struct io_uring_cqe *events, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        size_t k = events[i].user_data >> 4 & 0x0fffffff;
        if (k < count) __builtin_prefetch(peers + k);
    }
}
