#include "transport.h"

#if defined(__linux__)

#include <liburing.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>

namespace winnow {
namespace {

using Id = std::uint16_t;
constexpr Id none = UINT16_MAX;
constexpr unsigned rings = 6, max_files = 56 * 1024;
constexpr unsigned accept_window = 8, batch = 128;
constexpr unsigned buffers = 1024, block = 2048, group = 1;
constexpr unsigned cancel_bit = 1u << 16;
constexpr int sweep_ms = 50;
static_assert(max_files < none);

volatile sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }

std::int64_t milliseconds() {
    using namespace std::chrono;
    return duration_cast<std::chrono::milliseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Ring;
struct Request {
    Exchange exchange;
    Ring* ring;
    std::size_t sent;
    Id id;
};

enum class Op : unsigned char { accept, receive, send, shutdown, close };
enum class State : unsigned char { quiet, posted, cancelling, one_left };

// The only userspace storage for an idle connection. Each slot is also a
// node in the free list, the submission FIFO or the receive retry FIFO.
struct Slot {
    std::unique_ptr<Request> request;
    std::uint32_t since = 0;
    Id next = none;
    Op op = Op::accept;
    State state = State::quiet;
};

struct Ring {
    io_uring q{};
    bool opened = false;
    io_uring_buf_ring* provided = nullptr;
    std::unique_ptr<char[]> data;
    std::unique_ptr<Slot[]> slots;
    struct Queue { Id first = none, last = none; };
    Queue ready, starved;
    Id free = 0;
    unsigned returned = 0;
    unsigned size = 0, cursor = 0, accepting = 0, outstanding = 0;
    std::int64_t resume_accept = 0;

    ~Ring() {
        if (provided) io_uring_free_buf_ring(&q, provided, buffers, group);
        if (opened) io_uring_queue_exit(&q);
    }

    void provide(unsigned id, int offset = 0) {
        io_uring_buf_ring_add(provided, data.get() + id * block, block,
                              static_cast<unsigned short>(id),
                              io_uring_buf_ring_mask(buffers), offset);
    }

    bool init(unsigned count) {
        // 6.8 needs contiguous pages for the kernel rings. On a fragmented
        // host retry with smaller queues, keeping the same descriptor table.
        for (unsigned depth : {1024u, 256u}) {
            io_uring_params p{};
            p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_SUBMIT_ALL |
                      IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG |
                      IORING_SETUP_CQSIZE;
            p.cq_entries = 8 * depth;
            int rc = io_uring_queue_init_params(depth, &q, &p);
            if (rc == -ENOMEM) continue;
            if (rc < 0) return false;
            opened = true;
            if (!(p.features & IORING_FEAT_NODROP)) return false;
            break;
        }
        if (!opened || io_uring_register_files_sparse(&q, count) < 0) return false;
        int err = 0;
        provided = io_uring_setup_buf_ring(&q, buffers, group, 0, &err);
        data.reset(new (std::nothrow) char[buffers * block]);
        slots.reset(new (std::nothrow) Slot[count]);
        if (!provided || !data || !slots) return false;
        for (unsigned i = 0; i < buffers; ++i) provide(i, static_cast<int>(i));
        io_uring_buf_ring_advance(provided, buffers);
        size = count;
        for (unsigned i = 1; i < size; ++i) slots[i - 1].next = static_cast<Id>(i);
        return true;
    }

    void push(Queue& list, Id id) {
        slots[id].next = none;
        if (list.first == none) list.first = id;
        else slots[list.last].next = id;
        list.last = id;
    }

    void enqueue(Id id, Op op) {
        slots[id].op = op;
        push(ready, id);
    }

    void retry_reads() {
        // After a burst, replaying every ENOBUFS at once can exhaust the
        // same buffers repeatedly. Pace retries by returns until the CQ
        // drains, then allow fresh batches even if no new buffers arrive.
        unsigned quota = returned;
        if (io_uring_cq_ready(&q) < buffers / 2 && !io_uring_cq_has_overflow(&q))
            quota = batch;
        while (starved.first != none && quota) {
            Id id = starved.first;
            starved.first = slots[id].next;
            enqueue(id, Op::receive);
            --quota;
        }
    }

    void release(Id id) {
        slots[id].next = free;
        free = id;
    }

    // Reserve the target *before* accepting. A slot never has two accepts,
    // and cannot be assigned again until CLOSE_DIRECT has completed.
    void refill(std::int64_t now) {
        if (now < resume_accept) return;
        while (free != none && accepting < accept_window) {
            Id id = free;
            free = slots[id].next;
            ++accepting;
            enqueue(id, Op::accept);
        }
    }

    void prepare(int listener, bool stopping) {
        if (stopping) starved = {};
        if (starved.first != none) retry_reads();
        returned = 0;
        while (ready.first != none) {
            Id id = ready.first;
            Slot& s = slots[id];
            if (stopping && s.op != Op::send) {
                ready.first = s.next;
                continue;
            }
            io_uring_sqe* sqe = io_uring_get_sqe(&q);
            if (!sqe) break;  // Unprepared requests remain in FIFO order.
            ready.first = s.next;
            switch (s.op) {
            case Op::accept:
                io_uring_prep_accept_direct(sqe, listener, nullptr, nullptr, 0, id);
                break;
            case Op::receive:
                io_uring_prep_recv(sqe, id, nullptr, block, 0);
                sqe->flags |= IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT;
                sqe->buf_group = group;
                // Leave the shared buffers available while the socket sleeps.
                if (!s.request) sqe->ioprio |= IORING_RECVSEND_POLL_FIRST;
                break;
            case Op::send: {
                const auto& out = s.request->exchange.output;
                auto off = s.request->sent;
                io_uring_prep_send(sqe, id, out.data() + off,
                                   std::min<std::size_t>(out.size() - off, 1u << 30),
                                   MSG_NOSIGNAL);
                sqe->flags |= IOSQE_FIXED_FILE;
                break;
            }
            case Op::shutdown:
                // On 6.8 old fixed-file requests can delay the final fput.
                // Send the FIN now, independent of other idle connections.
                io_uring_prep_shutdown(sqe, id, SHUT_RDWR);
                sqe->flags |= IOSQE_FIXED_FILE;
                break;
            case Op::close:
                io_uring_prep_close_direct(sqe, id);
                break;
            }
            io_uring_sqe_set_data64(sqe, id);
            s.state = State::posted;
            ++outstanding;
        }
    }

    bool cancel(Id id) {
        auto* sqe = io_uring_get_sqe(&q);
        if (!sqe) return false;
        io_uring_prep_cancel64(sqe, id, 0);
        io_uring_sqe_set_data64(sqe, cancel_bit | id);
        slots[id].state = State::cancelling;
        ++outstanding;
        return true;
    }

    void expire(std::uint32_t now) {
        // Scan a slice, without a timer allocation per connection. Never
        // cancel pending transactions: the handler still owns their replies.
        unsigned quota = batch;
        for (unsigned i = 0; i < std::min(1024u, size) && quota; ++i) {
            Slot& s = slots[cursor];
            if (s.state == State::posted && (s.op == Op::receive || s.op == Op::send)
                && now - s.since >= (s.request ? 30u : 120u)) {
                if (!cancel(static_cast<Id>(cursor))) break;
                --quota;
            }
            if (++cursor == size) cursor = 0;
        }
    }

    bool submit() {
        // liburing also drives deferred task work and flushes overflow here.
        // With NODROP, koverflow only increments if a CQE was actually lost.
        int n = io_uring_submit(&q);
        if (IO_URING_READ_ONCE(*q.cq.koverflow)) return false;
        // liburing retains the unconsumed tail, including short submissions.
        return n >= 0 || n == -EINTR || n == -EBUSY || n == -EAGAIN;
    }

    bool busy() const {
        return ready.first != none || starved.first != none ||
               io_uring_sq_ready(&q) || io_uring_cq_ready(&q) ||
               (IO_URING_READ_ONCE(*q.sq.kflags) & (IORING_SQ_CQ_OVERFLOW | IORING_SQ_TASKRUN));
    }

    // Cancel by id in bounded batches. Do not free send payloads or receive
    // storage until both the original operations and cancels have completed.
    bool drain() {
        auto deadline = milliseconds() + 5000;
        unsigned pos = 0;
        while (outstanding) {
            io_uring_cqe* events[batch];
            unsigned n = io_uring_peek_batch_cqe(&q, events, batch);
            for (unsigned i = 0; i < n; ++i) {
                auto key = events[i]->user_data;
                unsigned index = static_cast<Id>(key);
                Slot& s = slots[index];
                if (!(key & cancel_bit)) {
                    s.state = State::quiet;
                } else if (events[i]->res < 0 && s.state == State::cancelling) {
                    // A target in transition may not yet be cancellable.
                    s.state = State::posted;
                    pos = std::min(pos, index);
                }
            }
            io_uring_cq_advance(&q, n);
            outstanding -= n;
            if (!outstanding) break;
            unsigned issued = 0;
            // Each new cancel can cause two CQEs, even on an idle ring.
            while (pos < size && issued < batch / 2 && io_uring_cq_ready(&q) < batch) {
                Slot& s = slots[pos];
                if (s.state == State::posted && s.op != Op::close && s.op != Op::shutdown) {
                    if (!cancel(static_cast<Id>(pos))) break;
                    ++issued;
                }
                ++pos;
            }
            if (!submit() || milliseconds() >= deadline) return false;
            if (!issued && !io_uring_sq_ready(&q) && !io_uring_cq_ready(&q)) {
                pollfd fd{q.ring_fd, POLLIN, 0};
                ::poll(&fd, 1, 10);
            }
        }
        return true;
    }
};

struct Server {
    Handler& app;
    int listener;
    std::array<Ring, rings> ring{};
    std::array<pollfd, rings> fds{};
    std::array<std::unique_ptr<Request>, 256> cache{};
    unsigned cached = 0, sending = 0;
    std::int64_t now = 0;
    bool stopping = false;

    bool init() {
        rlimit limit{};
        if (getrlimit(RLIMIT_NOFILE, &limit) || !limit.rlim_cur) return false;
        // Linux checks the size of each registered table against the soft
        // limit. Only the listener and ring fds use the normal fd table here.
        unsigned n = static_cast<unsigned>(std::min<rlim_t>(limit.rlim_cur, max_files));
        for (unsigned i = 0; i < rings; ++i) {
            if (!ring[i].init(n)) return false;
            fds[i] = {ring[i].q.ring_fd, POLLIN, 0};
        }
        return true;
    }

    std::uint32_t seconds() const { return static_cast<std::uint32_t>(now / 1000); }

    void recycle(Slot& s) {
        if (!s.request) return;
        Exchange& e = s.request->exchange;
        if (cached < cache.size() && e.input.capacity() <= 4096 && e.output.capacity() <= 16384) {
            e.input.clear();
            e.output.clear();
            e.close = false;
            e.sent_continue = false;
            cache[cached++] = std::move(s.request);
        } else {
            s.request.reset();
        }
    }

    void disconnect(Ring& r, Id id) {
        recycle(r.slots[id]);
        r.enqueue(id, Op::shutdown);
    }

    void reply(Request& w) {
        w.sent = 0;
        w.ring->slots[w.id].since = seconds();
        ++sending;
        w.ring->enqueue(w.id, Op::send);
    }

    void pump(bool force) {
        // Consume the entire span before invoking the handler again.
        for (Exchange* e : app.pump(force)) reply(*static_cast<Request*>(e->slot));
    }

    void serve(Request& w) {
        switch (app.serve(w.exchange)) {
        case Next::read:    w.ring->enqueue(w.id, Op::receive); break;
        case Next::reply:   reply(w); break;
        case Next::pending: break;  // Only pump() may restart this slot.
        }
    }

    void complete(Ring& r, const io_uring_cqe& cqe) {
        Id id = static_cast<Id>(cqe.user_data);
        Slot& s = r.slots[id];
        int n = cqe.res;
        bool cancelled = s.state != State::posted;
        if (cqe.flags & IORING_CQE_F_BUFFER) {
            unsigned bid = cqe.flags >> IORING_CQE_BUFFER_SHIFT;
            if (n > 0 && !cancelled && !stopping) {
                if (!s.request) {
                    if (cached) s.request = std::move(cache[--cached]);
                    else s.request.reset(new (std::nothrow) Request{});
                    if (s.request) {
                        s.request->exchange.slot = s.request.get();
                        s.request->ring = &r;
                        s.request->id = id;
                        s.since = seconds();
                    }
                }
                if (s.request) s.request->exchange.input.append(r.data.get() + bid * block, n);
            }
            // Return even on EOF/error or a cancellation race.
            r.provide(bid);
            io_uring_buf_ring_advance(r.provided, 1);
            ++r.returned;
        }
        if (cancelled) {
            // The target and the cancel CQE may appear in either order.
            if (s.state == State::cancelling) {
                if ((cqe.user_data & cancel_bit) && n < 0) {
                    s.state = State::posted;
                    s.since = seconds();
                } else {
                    s.state = State::one_left;
                }
                return;
            }
            s.state = State::quiet;
            if (s.op == Op::send) --sending;
            disconnect(r, id);
            return;
        }
        s.state = State::quiet;
        if (stopping && s.op != Op::send) return;
        switch (s.op) {
        case Op::accept:
            --r.accepting;
            if (n < 0) {
                r.release(id);
                if (n != -EAGAIN && n != -EINTR && n != -ECONNABORTED)
                    r.resume_accept = now + sweep_ms;
                break;
            }
            s.since = seconds();
            r.enqueue(id, Op::receive);
            break;
        case Op::receive:
            if (n == -ENOBUFS) {
                r.push(r.starved, id);
            } else if (n == -EINTR || n == -EAGAIN) {
                r.enqueue(id, Op::receive);
            } else if (n <= 0 || !s.request || !(cqe.flags & IORING_CQE_F_BUFFER)) {
                disconnect(r, id);
            } else {
                serve(*s.request);
            }
            break;
        case Op::send: {
            Request& w = *s.request;
            Exchange& e = w.exchange;
            if (n > 0) w.sent += static_cast<unsigned>(n);
            if (n == -EAGAIN || n == -EINTR || (n > 0 && w.sent < e.output.size())) {
                r.enqueue(id, Op::send);
                break;
            }
            --sending;
            if (stopping) break;
            if (n <= 0 || e.close) {
                disconnect(r, id);
            } else {
                s.since = seconds();
                if (e.input.empty()) {
                    recycle(s);
                    r.enqueue(id, Op::receive);
                } else {
                    e.output.clear();
                    // Retain input and parser state across 100 Continue, or
                    // parse a pipelined request after the preceding reply.
                    serve(w);
                }
            }
            break;
        }
        case Op::shutdown:
            r.enqueue(id, Op::close);
            break;
        case Op::close:
            if (n < 0 && n != -EBADF) r.enqueue(id, Op::close);
            else r.release(id);
            break;
        }
    }

    bool loop() {
        std::int64_t sweep = 0, deadline = 0;
        unsigned offset = 0;
        for (;;) {
            now = milliseconds();
            if (interrupted && !stopping) {
                stopping = true;
                deadline = now + 500;
                pump(true);
            }
            if (stopping && (!sending || now >= deadline)) return true;
            // Bound work per ring and rotate which ring goes first.
            bool pumped = false;
            for (unsigned j = 0; j < rings; ++j) {
                Ring& r = ring[(offset + j) % rings];
                io_uring_cqe* events[batch];
                unsigned n = io_uring_peek_batch_cqe(&r.q, events, batch);
                for (unsigned i = 0; i < n; ++i) complete(r, *events[i]);
                if (n) {
                    // Account at the same boundary as CQ consumption, so
                    // drain() can also handle an exception partway through.
                    io_uring_cq_advance(&r.q, n);
                    r.outstanding -= n;
                    if (!stopping) pump(false);
                    pumped = true;
                }
            }
            offset = (offset + 1) % rings;
            if (!pumped && !stopping) pump(false);
            now = milliseconds();
            for (Ring& r : ring) {
                if (!stopping) r.refill(now);
                r.prepare(listener, stopping);
                if (!stopping && now >= sweep) r.expire(seconds());
                if (!r.submit()) return false;
            }
            if (now >= sweep) sweep = now + sweep_ms;
            if (std::any_of(ring.begin(), ring.end(), [](const Ring& r) { return r.busy(); }))
                continue;
            int wait = stopping ? 10 : app.timeout_ms();
            if (wait == 0) continue;
            if (wait < 0 || wait > sweep_ms) wait = sweep_ms;
            int n = ::poll(fds.data(), fds.size(), wait);
            if (n < 0 && errno != EINTR) return false;
            if (n > 0) {
                for (const auto& fd : fds)
                    if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
            }
        }
    }
};

} // namespace

bool run_uring(int listener, Handler& app) {
    Server server{app, listener};
    if (!server.init()) return false;
    struct sigaction action{}, old_term{}, old_int{};
    interrupted = 0;
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, &old_term)) return false;
    if (sigaction(SIGINT, &action, &old_int)) {
        sigaction(SIGTERM, &old_term, nullptr);
        return false;
    }
    std::exception_ptr failure;
    try {
        if (!server.loop()) {
            if (!server.stopping) server.pump(true);
            throw std::runtime_error("io_uring dispatch failed");
        }
    } catch (...) {
        failure = std::current_exception();
    }
    for (Ring& r : server.ring) {
        if (!r.drain()) {
            // A failed kernel drain cannot prove that buffers are safe to free.
            std::fputs("io_uring drain failed\n", stderr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    sigaction(SIGINT, &old_int, nullptr);
    sigaction(SIGTERM, &old_term, nullptr);
    if (failure) std::rethrow_exception(failure);
    return true;
}

} // namespace winnow

#endif
