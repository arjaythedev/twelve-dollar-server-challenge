/* io_uring without liburing (trusted C, see src/types/td.h for the contract): io_uring_setup / io_uring_enter /
** io_uring_register through syscall(2), the rings mmapped, submission entries written in place. One thread owns every
** ring (SINGLE_ISSUER | DEFER_TASKRUN: completion work runs only when that thread enters the ring). Ported from the
** author's fsharp-uring-delneg Ring.fs. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/io_uring.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../types/td.h"

#ifndef IORING_SETUP_DEFER_TASKRUN
#error "linux/io_uring.h too old (needs 6.1+)"
#endif

#define MAXR 16

struct ring {
    int fd;
    uint32_t sq_entries, sq_mask, cq_mask;
    _Atomic uint32_t *sq_head, *sq_tail, *sq_flags, *cq_head, *cq_tail;
    uint32_t *cq_overflow;
    struct io_uring_sqe *sqes;
    struct io_uring_cqe *cqes;
    uint32_t tail, published;
    /* provided buffers */
    uint8_t *bufmem;
    struct io_uring_buf_ring *br;
    uint16_t br_tail, br_mask;
    int mode; /* 1, 2: buffer ring; 0: legacy PROVIDE_BUFFERS */
    uint32_t nbufs, bufsz;
    /* response buffers the kernel is sending, by slot */
    struct obuf **inflight;
    uint32_t slots;
    struct io_uring_getevents_arg arg;
    struct __kernel_timespec ts;
    uint64_t sink;
};

static struct ring R[MAXR];

static long sys_setup(unsigned n, struct io_uring_params *p) { return syscall(__NR_io_uring_setup, n, p); }
static long sys_enter(int fd, unsigned sub, unsigned wait, unsigned flags, void *arg, size_t sz) {
    return syscall(__NR_io_uring_enter, fd, sub, wait, flags, arg, sz);
}
static long sys_register(int fd, unsigned op, void *arg, unsigned n) { return syscall(__NR_io_uring_register, fd, op, arg, n); }

static struct io_uring_sqe *sqe(struct ring *r) {
    uint32_t head = atomic_load_explicit(r->sq_head, memory_order_acquire);
    /* full: submit, and if the kernel takes none (it is busy posting completions), give it a moment; never write over
    ** an entry it hasn't read */
    for (int tries = 0; r->tail - head >= r->sq_entries; tries++) {
        if (tries == 2000) {
            fprintf(stderr, "io_uring: submission queue stuck full\n");
            abort();
        }
        if (tries) usleep(500);
        ur_enter((int)(r - R), 0, 0);
        head = atomic_load_explicit(r->sq_head, memory_order_acquire);
    }
    struct io_uring_sqe *s = &r->sqes[r->tail & r->sq_mask];
    memset(s, 0, sizeof *s);
    r->tail++;
    return s;
}

static void provide(struct ring *r, uint32_t first, uint32_t count) {
    struct io_uring_sqe *s = sqe(r);
    s->opcode = IORING_OP_PROVIDE_BUFFERS;
    s->flags = IOSQE_CQE_SKIP_SUCCESS;
    s->fd = (int)count;
    s->off = first;
    s->addr = (uint64_t)(uintptr_t)(r->bufmem + (size_t)first * r->bufsz);
    s->len = r->bufsz;
    s->buf_group = 0;
    s->user_data = 0; /* type 0: ignored */
}

static void recycle(struct ring *r, uint32_t bid) {
    if (r->mode == 0) { provide(r, bid, 1); return; }
    struct io_uring_buf *b = &r->br->bufs[r->br_tail & r->br_mask];
    b->addr = (uint64_t)(uintptr_t)(r->bufmem + (size_t)bid * r->bufsz);
    b->len = r->bufsz;
    b->bid = (uint16_t)bid;
    r->br_tail++;
}

int ur_init(int k, uint32_t slots, uint32_t nbufs, uint32_t bufsz, uint32_t cq_entries) {
    if (k < 0 || k >= MAXR || (nbufs & (nbufs - 1)) || nbufs > 32768) return -EINVAL;
    struct ring *r = &R[k];
    memset(r, 0, sizeof *r);
    struct io_uring_params p;
    long fd = -1;
    /* newer kernels charge ring memory to RLIMIT_MEMLOCK: the completion queue halves until it fits */
    for (uint32_t cq = cq_entries; cq >= 4096; cq /= 2) {
        memset(&p, 0, sizeof p);
        p.cq_entries = cq;
        p.flags = IORING_SETUP_CQSIZE | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_COOP_TASKRUN |
                  IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
        fd = sys_setup(4096, &p);
        if (fd >= 0) break;
    }
    if (fd < 0) return -errno;
    if (!(p.features & IORING_FEAT_SINGLE_MMAP) || !(p.features & IORING_FEAT_EXT_ARG)) { close((int)fd); return -ENOSYS; }
    r->fd = (int)fd;
    size_t sqsz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
    size_t cqsz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
    size_t sz = sqsz > cqsz ? sqsz : cqsz;
    uint8_t *m = mmap(0, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, r->fd, IORING_OFF_SQ_RING);
    if (m == MAP_FAILED) return -errno;
    r->sqes = mmap(0, p.sq_entries * sizeof(struct io_uring_sqe), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                   r->fd, IORING_OFF_SQES);
    if (r->sqes == MAP_FAILED) return -errno;
    r->sq_entries = p.sq_entries;
    r->sq_head = (_Atomic uint32_t *)(m + p.sq_off.head);
    r->sq_tail = (_Atomic uint32_t *)(m + p.sq_off.tail);
    r->sq_mask = *(uint32_t *)(m + p.sq_off.ring_mask);
    r->sq_flags = (_Atomic uint32_t *)(m + p.sq_off.flags);
    uint32_t *arr = (uint32_t *)(m + p.sq_off.array);
    for (uint32_t i = 0; i < p.sq_entries; i++) arr[i] = i;
    r->cq_head = (_Atomic uint32_t *)(m + p.cq_off.head);
    r->cq_tail = (_Atomic uint32_t *)(m + p.cq_off.tail);
    r->cq_mask = *(uint32_t *)(m + p.cq_off.ring_mask);
    r->cq_overflow = (uint32_t *)(m + p.cq_off.overflow);
    r->cqes = (struct io_uring_cqe *)(m + p.cq_off.cqes);
    r->tail = r->published = atomic_load_explicit(r->sq_tail, memory_order_relaxed);
    r->arg.ts = (uint64_t)(uintptr_t)&r->ts;

    /* the fixed-file table, sparse: accepts allocate a free slot */
    struct io_uring_rsrc_register reg;
    memset(&reg, 0, sizeof reg);
    reg.nr = slots;
    reg.flags = IORING_RSRC_REGISTER_SPARSE;
    if (sys_register(r->fd, IORING_REGISTER_FILES2, &reg, sizeof reg) < 0) return -errno;
    r->slots = slots;
    r->inflight = calloc(slots, sizeof *r->inflight);
    if (!r->inflight) return -ENOMEM;

    /* receive buffers: a provided-buffer ring, or the legacy PROVIDE_BUFFERS */
    r->nbufs = nbufs;
    r->bufsz = bufsz;
    r->bufmem = mmap(0, (size_t)nbufs * bufsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r->bufmem == MAP_FAILED) return -ENOMEM;
    size_t brsz = (size_t)nbufs * sizeof(struct io_uring_buf);
    r->br = mmap(0, brsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r->br == MAP_FAILED) return -ENOMEM;
    r->br_mask = (uint16_t)(nbufs - 1);
    struct io_uring_buf_reg br;
    memset(&br, 0, sizeof br);
    br.ring_addr = (uint64_t)(uintptr_t)r->br;
    br.ring_entries = nbufs;
    br.bgid = 0;
    /* Ubuntu's 6.8.0-1xx kernels carry an inverted check in io_register_pbuf_ring and refuse zeroed reserved words
    ** (Launchpad #2162843): a refused registration is retried once with resv[0] = 1. */
    if (sys_register(r->fd, IORING_REGISTER_PBUF_RING, &br, 1) == 0) r->mode = 1;
    else {
        br.resv[0] = 1;
        r->mode = sys_register(r->fd, IORING_REGISTER_PBUF_RING, &br, 1) == 0 ? 2 : 0;
    }
    if (r->mode) {
        for (uint32_t b = 0; b < nbufs; b++) recycle(r, b);
        ur_publish(k);
    } else provide(r, 0, nbufs);
    return 0;
}

int ur_buf_mode(int k) { return R[k].mode; }

void ur_publish(int k) {
    struct ring *r = &R[k];
    if (r->mode) atomic_store_explicit((_Atomic uint16_t *)&r->br->tail, r->br_tail, memory_order_release);
}

int ur_enter(int k, uint32_t wait, int64_t timeout_ns) {
    struct ring *r = &R[k];
    atomic_store_explicit(r->sq_tail, r->tail, memory_order_release);
    uint32_t n = r->tail - r->published;
    r->published = r->tail;
    long rc;
    if (wait == 0 || timeout_ns <= 0) rc = sys_enter(r->fd, n, wait, IORING_ENTER_GETEVENTS, 0, 0);
    else {
        r->ts.tv_sec = timeout_ns / 1000000000;
        r->ts.tv_nsec = timeout_ns % 1000000000;
        rc = sys_enter(r->fd, n, wait, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &r->arg, sizeof r->arg);
    }
    return rc < 0 ? -errno : (int)rc;
}

uint32_t ur_cq_ready(int k) {
    struct ring *r = &R[k];
    return atomic_load_explicit(r->cq_tail, memory_order_acquire) - atomic_load_explicit(r->cq_head, memory_order_relaxed);
}

int ur_has_work(int k) {
    struct ring *r = &R[k];
    return r->tail != r->published || (atomic_load_explicit(r->sq_flags, memory_order_relaxed) & IORING_SQ_TASKRUN) ||
           ur_cq_ready(k) > 0;
}

uint32_t ur_cq_dropped(int k) { return *(volatile uint32_t *)R[k].cq_overflow; }

uint32_t ur_reap(int k, struct cqe *out, uint32_t n) {
    struct ring *r = &R[k];
    uint32_t head = atomic_load_explicit(r->cq_head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(r->cq_tail, memory_order_acquire);
    uint32_t i = 0;
    while (head != tail && i < n) {
        struct io_uring_cqe *c = &r->cqes[head & r->cq_mask];
        out[i].ud = c->user_data;
        out[i].res = c->res;
        out[i].flags = c->flags;
        i++;
        head++;
    }
    atomic_store_explicit(r->cq_head, head, memory_order_release);
    return i;
}

void ur_accept(int k, int lfd, uint64_t ud) {
    struct io_uring_sqe *s = sqe(&R[k]);
    s->opcode = IORING_OP_ACCEPT;
    s->ioprio = IORING_ACCEPT_MULTISHOT;
    s->fd = lfd;
    s->user_data = ud;
    s->file_index = IORING_FILE_INDEX_ALLOC;
}

void ur_cancel(int k, uint64_t target, uint64_t ud) {
    struct io_uring_sqe *s = sqe(&R[k]);
    s->opcode = IORING_OP_ASYNC_CANCEL;
    s->flags = IOSQE_CQE_SKIP_SUCCESS;
    s->fd = -1;
    s->addr = target;
    s->user_data = ud;
}

void ur_recv(int k, uint32_t slot, uint64_t ud) {
    struct io_uring_sqe *s = sqe(&R[k]);
    s->opcode = IORING_OP_RECV;
    s->flags = IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
    s->ioprio = IORING_RECV_MULTISHOT;
    s->fd = (int)slot;
    s->buf_group = 0;
    s->user_data = ud;
}

void ur_close(int k, uint32_t slot, int shutdown_first, uint64_t ud_shutdown, uint64_t ud_close) {
    struct ring *r = &R[k];
    if (shutdown_first) {
        struct io_uring_sqe *s = sqe(r);
        s->opcode = IORING_OP_SHUTDOWN;
        s->flags = IOSQE_FIXED_FILE | IOSQE_IO_HARDLINK | IOSQE_CQE_SKIP_SUCCESS;
        s->fd = (int)slot;
        s->len = 2; /* SHUT_RDWR */
        s->user_data = ud_shutdown;
    }
    struct io_uring_sqe *c = sqe(r);
    c->opcode = IORING_OP_CLOSE;
    c->file_index = slot + 1;
    c->user_data = ud_close;
}

void ur_read_efd(int k, int fd, uint64_t ud) {
    struct ring *r = &R[k];
    struct io_uring_sqe *s = sqe(r);
    s->opcode = IORING_OP_READ;
    s->fd = fd;
    s->off = (uint64_t)-1;
    s->addr = (uint64_t)(uintptr_t)&r->sink;
    s->len = 8;
    s->user_data = ud;
}

uint32_t ur_take(int k, uint32_t bid, uint32_t len, uint8_t *dst, uint32_t cap) {
    struct ring *r = &R[k];
    if (bid >= r->nbufs) return 0;
    uint32_t n = 0;
    if (len <= cap && len <= r->bufsz) {
        memcpy(dst, r->bufmem + (size_t)bid * r->bufsz, len);
        n = len;
    }
    recycle(r, bid);
    return n;
}

void ur_recycle(int k, uint32_t bid) {
    if (bid < R[k].nbufs) recycle(&R[k], bid);
}

void ur_send(int k, uint32_t slot, struct obuf *b, uint64_t ud) {
    struct ring *r = &R[k];
    if (slot >= r->slots || r->inflight[slot]) {
        fprintf(stderr, "ur_send: slot %u busy\n", slot);
        abort(); /* the checked side keeps one send per slot */
    }
    r->inflight[slot] = b;
    struct io_uring_sqe *s = sqe(r);
    s->opcode = IORING_OP_SEND;
    s->flags = IOSQE_FIXED_FILE;
    s->fd = (int)slot;
    s->addr = (uint64_t)(uintptr_t)(b->p + b->start);
    s->len = b->end - b->start;
    s->msg_flags = MSG_NOSIGNAL;
    s->user_data = ud;
}

struct obuf *ur_sent(int k, uint32_t slot) {
    struct ring *r = &R[k];
    if (slot >= r->slots) return 0;
    struct obuf *b = r->inflight[slot];
    r->inflight[slot] = 0;
    return b;
}
