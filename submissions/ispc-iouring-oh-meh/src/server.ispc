// The server: one thread, one event loop over several io_uring rings.
//
// A pass reaps every ring and answers reads from committed SQLite state. Nearby writes
// share a transaction across passes. No write reply leaves before COMMIT, and pipelined
// replies stay behind their write's placeholder.
#include "bytes.isph"
#include "http.isph"
#include "json.isph"
#include "jwt.isph"
#include "db.isph"
#include "feed.isph"
#include "response.isph"

struct Cqe { int32 res; uint32 flags; uint64 user_data; };

// The rings (shim.c). The shim deals with a full submission queue itself: it flushes and
// retries once before it reports a failure.
extern "C" Text sh_env(Text name);
extern "C" u32 sh_table_size();
extern "C" i32 sh_init(u32 sq_entries, u32 table, u32 nbufs, u32 bufsize);
extern "C" i32 sh_ring_open(i32 ring);
extern "C" i32 sh_ring_enable_efd(i32 ring);
extern "C" Text sh_buf(i32 ring, u32 buf);
extern "C" void sh_buf_return(i32 ring, u32 buf);
extern "C" i32 sh_buf_flush(i32 ring, i32 spare);
extern "C" i32 sh_listen(Text host, i32 port, i32 backlog);
extern "C" i32 sh_submit(i32 ring);
extern "C" void sh_wait(i32 timeout_ms);
extern "C" i32 sh_wait_one(i32 ring);
extern "C" i32 sh_wait_one_batch(i32 ring, u32 want, u32 timeout_us);
extern "C" void sh_settle(u32 sleep_us);
extern "C" u32 sh_reap(i32 ring, uniform Cqe *uniform out, u32 most);
extern "C" i32 sh_prep_accept(i32 ring, i32 lfd, u64 user_data);
extern "C" i32 sh_prep_recv(i32 ring, i32 slot, u64 user_data);
extern "C" i32 sh_prep_send(i32 ring, i32 slot, Text p, u32 n, u64 user_data);
extern "C" i32 sh_prep_close(i32 ring, i32 slot, u64 shutdown_user_data, u64 user_data);
extern "C" i64 sh_unix_time();
extern "C" i64 sh_mem_available_kb();
extern "C" i64 sh_lock_code(uniform int32 *uniform binary_ok);
extern "C" i32 sh_checkpointer_start(Text path, i32 interval_ms);

#define CQE_F_BUFFER 1
#define CQE_F_MORE 2
#define CQE_BUFFER_SHIFT 16
#define EINTR (-4)
#define EAGAIN (-11)
#define ENOBUFS (-105)

// A connection's id is its ring and its slot in that ring's file table, laid out as in
// user_data: op(4) | ring(4) | life(24) | slot(32). The 4-bit ring field is why MAX_RINGS
// is 16 here and in shim.c.
#define ID(ring, slot) (((u64)(ring) << 56) | (u64)(slot))
#define ID_BITS 0x0F000000FFFFFFFFull
#define RING(id) ((i32)((id) >> 56))
#define SLOT(id) ((u32)(id))
#define LIFE_MASK 0xFFFFFF
#define OP_ACCEPT 1
#define OP_RECV 2
#define OP_SEND 3
#define OP_CLOSE 4
#define OP_SHUTDOWN 5  // the shutdown linked before a close; its completion is ignored

#define MAX_RINGS 16
#define SQ_ENTRIES 4096
#define NBUFS 2048
#define BUFSIZE 512
#define CQ_BATCH 4096
// Receives a ring handles in one pass. Under a backlog the rest wait their turn in
// `arrived`, so that accepts, commits and finished sends still come round often.
#define PASS_RECVS 1024
// How long a ring keeps its spare buffers in use after a receive last found none.
#define SPARE_SECS 2
// Receives a ring may arm again in a pass that gave the kernel fewer buffers than this.
#define REARM_MIN 256
#define TARGET_CONNS 1000000
// The largest request the parser takes, and the receive that completed it.
#define PARTIAL_MAX ((i64)MAX_HEAD + MAX_BODY + BUFSIZE)
#define SCRATCH_CHUNK 1048576
// Enough that connections arriving during one long pass do not overflow the listen queue.
#define ACCEPT_DEPTH 1024
#define LISTEN_BACKLOG 4096
// Accepting pauses below MEM_PAUSE_KB of MemAvailable and resumes above MEM_RESUME_KB; the
// gap keeps it from flapping while the kernel reclaims.
#define MEM_PAUSE_KB ((i64)160 * 1024)
#define MEM_RESUME_KB ((i64)256 * 1024)
// Batch formation: after a pass that handled at least BUSY_MIN completions, the next wait
// asks for BATCH_WANT completions or BATCH_US, so one wake-up (and its BEGIN/COMMIT and
// submits) is shared by more requests. Costs up to BATCH_US of latency only while busy.
#define BUSY_MIN 8
#define BATCH_WANT 32
#define BATCH_US 250
// While writes are held for a WAL restart the wait is bounded, so the hold ends
// (backfilled, or expired) even if no completion arrives to wake the loop.
#define HOLD_POLL_MS 2
// A sparse write goes straight through. Under load, share the next commit until this much
// time since the previous commit, or one full batch.
#define WRITE_WINDOW_MS 5
#define WRITE_BATCH 64
#define CHECKPOINT_MS 250

// connection flags
#define F_OPEN CH(1)
#define F_SENDING CH(2)
#define F_CLOSE_AFTER CH(4)
#define F_CLOSING CH(8)

// Everything the loop knows about one connection, in 40 bytes.
struct Conn {
  Text send;  // the bytes of the send in flight, and the arena that holds them
  u32 send_n;
  u32 send_arena;
  u32 partial;  // index + 1 of the buffer holding the start of a request that spans receives
  u32 q_head;   // queue node index + 1; 0 means empty
  u32 q_tail;
  u32 life;  // bumped on accept and on close, so a completion for an earlier use of the slot is recognized
  u8 flags;
};

VEC(Cqes, Cqe)

struct Ring {
  // By slot. The memory is zeroed and lazily backed, and the kernel hands out the lowest free
  // slot, so what is used follows the number of connections and not the table's size.
  uniform Conn *uniform conns;
  i64 live;
  i64 accepts;  // outstanding
  Cqes arrived;  // receives reaped and not handled yet, in order from `next` on; empty but for a backlog
  i64 next;
  // Receives to arm again, oldest first, as their user_data: a connection that has gone
  // since is recognized by its life.
  U64s rearm;
  i64 spare_until;  // Unix time until which the kernel also gets the ring's spare buffers
};

enum NodeState {
  READY,
  WAITING,  // a write's placeholder: its response is built after COMMIT
  ORPHAN    // a placeholder whose connection went away before the write resolved
};
// A response waiting behind the connection's send in flight.
struct Node {
  Resp resp;
  u32 next;  // node index + 1; 0 means none
  uniform NodeState state;
};
VEC(Nodes, Node)

// A write that waits for the next group commit, and what it did once it has run.
struct Write {
  u64 id;
  u32 node;  // the response-queue placeholder reserved at parse time
  flag is_like;
  i64 user_id;
  i64 post_id;  // for a post, set when it has run; -1 if it failed
  uniform Liked liked;
  // A post's trimmed body and the token's username, in scratch.
  Text body;
  i64 body_n;
  Text name;
  i64 name_n;
  uint8 created[CREATED_N];
};
VEC(Writes, Write)

// The start of a request that spans receives.
struct Partial { Bytes p; i64 n; i64 cap; };
VEC(Partials, Partial)

struct Server {
  Jwt jwt;
  i32 lfd;
  i64 table;  // slots per ring
  i32 max_rings;
  i32 nrings;  // opened so far
  Ring rings[MAX_RINGS];
  i32 accept_ring;
  flag accept_paused;
  i64 accepts;  // always the sum of the rings' `accepts`
  Nodes nodes;
  U32s free_nodes;
  Writes writes;
  U64s close_retry;  // connections whose close could not get its two submission entries
  Partials partials;
  U32s free_partials;
  // A bump allocator for bodies and usernames, which outlive the receive buffer.
  U64s scratch;  // the chunks' addresses
  i64 scratch_chunk;
  i64 scratch_used;
  uint8 body[MAX_BODY + SLACK];  // where a post's body is unescaped
  i64 start_ms;
  i64 now;  // Unix time as of this batch
  i64 last_tick;
  flag epoll_only;
  flag efd0_ready;
  // the constant responses
  Resp not_found, bad_id, post_missing, missing_token, bad_token, bad_payload, bad_json, body_required, body_long,
      internal, bad_request, too_large, degraded;
};
static uniform Server srv;

FNI uniform Conn *uniform conn(u64 id) { return &srv.rings[RING(id)].conns[SLOT(id)]; }
FNI u64 tag(u64 op, u64 id, u32 life) { return (op << 60) | id | ((u64)(life & LIFE_MASK) << 32); }

// ---- accepting

FN flag open_ring() {
  if (sh_ring_open(srv.nrings) != 0) return false;
  srv.rings[srv.nrings].conns = (uniform Conn *uniform)sh_alloc(srv.table * sizeof(uniform Conn));
  srv.nrings++;
  return true;
}

FNI i64 ring_free(i32 ring) { return srv.table - srv.rings[ring].live - srv.rings[ring].accepts; }

// Picks the ring to accept on: the next one in order, else the one with most free slots.
FN flag next_accept_ring() {
  i32 next = srv.accept_ring + 1;
  if (next < srv.max_rings) {
    if (next < srv.nrings || open_ring()) {
      srv.accept_ring = next;
      return true;
    }
    sh_log(LOG_RING, 0, 0, 0, 0);
  }
  i64 best = 0;
  for (i32 r = 0; r < srv.nrings; r++) {
    if (ring_free(r) > best) {
      srv.accept_ring = r;
      best = ring_free(r);
    }
  }
  return best > 0;
}

// Keeps up to ACCEPT_DEPTH one-shot accepts outstanding, never more than the accept ring
// has free slots; moves to another ring when it is full.
FN void pump_accepts() {
  while (!srv.accept_paused && srv.accepts < ACCEPT_DEPTH) {
    if (ring_free(srv.accept_ring) == 0) {
      if (!next_accept_ring()) {
        sh_log(LOG_FULL, 0, 0, 0, 0);
        srv.accept_paused = true;
      }
      continue;
    }
    i32 ring = srv.accept_ring;
    if (sh_prep_accept(ring, srv.lfd, tag(OP_ACCEPT, ID(ring, 0), 0)) != 0) return;
    srv.accepts++;
    srv.rings[ring].accepts++;
  }
}

// ---- connections

// Appends a queue node for a connection and returns its index.
FN u32 enqueue(u64 id, const uniform Node &node) {
  u32 index = (u32)srv.nodes.n;
  if (srv.free_nodes.n > 0) {
    index = srv.free_nodes.p[--srv.free_nodes.n];
    srv.nodes.p[index] = node;
  } else {
    push(srv.nodes, node);
  }
  uniform Conn *uniform c = conn(id);
  if (c->q_tail == 0) c->q_head = index + 1;
  else srv.nodes.p[c->q_tail - 1].next = index + 1;
  c->q_tail = index + 1;
  return index;
}

// Drops everything queued for a connection that is going away. A placeholder still waiting
// for its write is not freed: run_writes owns it until it has resolved the write, and sees
// the orphan mark then.
FN void drop_queue(u64 id) {
  uniform Conn *uniform c = conn(id);
  u32 link = c->q_head;
  while (link != 0) {
    uniform Node *uniform node = &srv.nodes.p[link - 1];
    u32 next = node->next;
    if (node->state == WAITING) {
      node->state = ORPHAN;
    } else {
      release(node->resp.arena);
      push(srv.free_nodes, link - 1);
    }
    link = next;
  }
  c->q_head = 0;
  c->q_tail = 0;
}

// Closes the connection, now or as soon as it can be done. From here on it takes no more
// requests: F_CLOSE_AFTER stays set whatever happens next.
FN void close_conn(u64 id) {
  uniform Conn *uniform c = conn(id);
  c->flags |= F_CLOSE_AFTER;
  // While a send is in flight the kernel still reads its bytes. Its completion closes the
  // connection (on_send), so the arena is not given back before then.
  if ((c->flags & (F_CLOSING | F_SENDING)) != 0) return;
  if (sh_prep_close(RING(id), (i32)SLOT(id), tag(OP_SHUTDOWN, id, c->life), tag(OP_CLOSE, id, c->life)) != 0) {
    push(srv.close_retry, id);  // no room even after a submit: try again at the end of the batch
    return;
  }
  c->flags |= F_CLOSING;
}

// Ends a connection that cannot go on (a receive or send could not be queued, or a send
// failed): nothing more is read, what is queued is dropped, and it closes once no send is
// in flight.
FN void give_up(u64 id) {
  drop_queue(id);
  close_conn(id);
}

FN void arm_recv(u64 id) {
  // No submission entry even after a submit: without a receive the connection would never
  // be heard from again, so it is closed.
  if (sh_prep_recv(RING(id), (i32)SLOT(id), tag(OP_RECV, id, conn(id)->life)) != 0) give_up(id);
}

FN void start_send(u64 id, const uniform Resp &r) {
  uniform Conn *uniform c = conn(id);
  c->send = r.p;
  c->send_n = r.n;
  c->send_arena = r.arena;
  // The bytes are a constant response or lie in an arena that send_arena keeps from being
  // reused until this send's completion arrives.
  if (sh_prep_send(RING(id), (i32)SLOT(id), r.p, r.n, tag(OP_SEND, id, c->life)) != 0) {
    // No completion will come for a send that was never queued.
    c->flags &= ~F_SENDING;
    release(r.arena);
    give_up(id);
    return;
  }
  c->flags |= F_SENDING;
}

// Queues a response for a connection: sends now if nothing is ahead of it, else appends
// (pipelined requests are answered in order, one send in flight).
FN void respond(u64 id, const uniform Resp &r, flag close) {
  uniform Conn *uniform c = conn(id);
  if ((c->flags & F_CLOSING) != 0) {
    release(r.arena);  // a close is already on its way; nothing more goes out
    return;
  }
  if (close) c->flags |= F_CLOSE_AFTER;
  if ((c->flags & F_SENDING) == 0 && c->q_head == 0) {
    start_send(id, r);
  } else {
    uniform Node node = { r, 0, READY };
    enqueue(id, node);
  }
}

// Sends what is next on an idle connection, or closes it if it was only waiting to finish.
FN void advance(u64 id) {
  uniform Conn *uniform c = conn(id);
  if ((c->flags & F_CLOSING) != 0) {
    drop_queue(id);
    return;
  }
  if (c->q_head == 0) {
    if ((c->flags & F_CLOSE_AFTER) != 0) close_conn(id);
    return;
  }
  u32 index = c->q_head - 1;
  const uniform Node node = srv.nodes.p[index];
  if (node.state != READY) return;  // a write still waiting for its commit
  c->q_head = node.next;
  if (node.next == 0) c->q_tail = 0;
  push(srv.free_nodes, index);
  start_send(id, node.resp);
}

// ---- request handling

// The id text in "/posts/<id>" followed by `suffix`, if the path has that shape: its length,
// else -1.
FN i64 id_text(Text path, i64 n, Text suffix, i64 suffix_n) {
  i64 len = n - T_PATH_POST_N - suffix_n;
  if (len <= 0 || !same(path, T_PATH_POST, T_PATH_POST_N) || !same(path + n - suffix_n, suffix, suffix_n)) return -1;
  return find(path, T_PATH_POST_N, T_PATH_POST_N + len, CH_SLASH) < T_PATH_POST_N + len ? -1 : len;
}

// Finishes a response body, or falls back to the 500 if it could not be built.
FN void respond_body(u64 id, i32 status, const uniform Out &o, flag ok, flag close) {
  if (ok && !o.full) respond(id, end_body(o, status), close);
  else respond(id, srv.internal, close);
}

FN void on_get(u64 id, const uniform Req &r) {
  if (IS(r.path, r.path_n, T_PATH_FEED)) {
    uniform Out o = begin_body(FEED_MAX);
    flag ok = put_feed(o);
    respond_body(id, 200, o, ok, r.close);
    return;
  }
  i64 digits = id_text(r.path, r.path_n, T_PATH_POST, 0);
  if (digits > 0) {
    i64 post_id = parse_pos_int(r.path + T_PATH_POST_N, digits);
    if (post_id <= 0) {
      respond(id, srv.bad_id, r.close);
      return;
    }
    uniform Out o = begin_body(POST_MAX);
    uniform Found found = put_post(o, post_id);
    if (found == MISSING) respond(id, srv.post_missing, r.close);
    else respond_body(id, 200, o, found == FOUND, r.close);
    return;
  }
  if (IS(r.path, r.path_n, T_PATH_HEALTH)) {
    if (run(db.health) != SQLITE_ROW) {
      respond(id, srv.degraded, r.close);
      return;
    }
    uniform Out o = begin_body(SMALL_MAX);
    PUT(o, T_HEALTH);
    put_int(o, (sh_now_ms() - srv.start_ms) / 1000);
    put(o, CH_RBRACE);
    respond_body(id, 200, o, true, r.close);
    return;
  }
  respond(id, srv.not_found, r.close);
}

// Copies n bytes (at most SCRATCH_CHUNK) to where they stay in place until the waiting
// writes have been answered.
FN Text stash(Text p, i64 n) {
  if (srv.scratch.n == 0 || srv.scratch_used + n > SCRATCH_CHUNK) {
    if (srv.scratch.n > 0) srv.scratch_chunk++;
    if (srv.scratch_chunk == srv.scratch.n) push(srv.scratch, (u64)sh_alloc(SCRATCH_CHUNK + SLACK));
    srv.scratch_used = 0;
  }
  Bytes at = (Bytes)srv.scratch.p[srv.scratch_chunk] + srv.scratch_used;
  srv.scratch_used += n;
  memcpy64(at, (void *uniform)p, n);
  return at;
}

FN void on_post(u64 id, const uniform Req &r) {
  i64 digits = id_text(r.path, r.path_n, T_PATH_LIKE, T_PATH_LIKE_N);
  if (digits < 0 && !IS(r.path, r.path_n, T_PATH_POSTS)) {
    respond(id, srv.not_found, r.close);
    return;
  }
  // auth first
  if (r.token == NULL) {
    respond(id, srv.missing_token, r.close);
    return;
  }
  uniform Verdict verdict = jwt_verify(srv.jwt, r.token, r.token_n, srv.now);
  if (verdict != TOKEN_OK) {
    respond(id, verdict == TOKEN_INVALID ? srv.bad_token : srv.bad_payload, r.close);
    return;
  }
  uniform Write w;
  w.id = id;
  w.user_id = srv.jwt.user_id;
  w.is_like = digits > 0;
  if (w.is_like) {
    w.post_id = parse_pos_int(r.path + T_PATH_POST_N, digits);
    if (w.post_id <= 0) {
      respond(id, srv.bad_id, r.close);
      return;
    }
  } else {
    // Validate the body now, then copy it, trimmed, and the token's username to scratch:
    // the received bytes are gone by the time the write runs.
    w.body_n = validate_body(r.body, r.body_n, srv.body);
    if (w.body_n < 0) {
      respond(id, w.body_n == BODY_MALFORMED ? srv.bad_json : w.body_n == BODY_REQUIRED ? srv.body_required : srv.body_long,
              r.close);
      return;
    }
    w.body = stash(srv.body, w.body_n);
    w.name = stash(srv.jwt.name, srv.jwt.name_n);
    w.name_n = srv.jwt.name_n;
  }
  uniform Node node = { srv.internal, 0, WAITING };
  w.node = enqueue(id, node);
  push(srv.writes, w);
  if (r.close) conn(id)->flags |= F_CLOSE_AFTER;
}

// Answers as many complete requests as p[0..n] holds. Returns the bytes consumed, or -1 if
// the connection takes no more requests.
FN i64 consume(u64 id, Text p, i64 n) {
  i64 at = 0;
  uniform Req r;
  while (at < n) {
    uniform Parsed parsed = parse_request(p + at, n - at, r);
    if (parsed == INCOMPLETE) break;
    if (parsed != COMPLETE) {
      respond(id, parsed == BAD ? srv.bad_request : srv.too_large, true);
      return -1;
    }
    if (r.method == GET) on_get(id, r);
    else if (r.method == POST) on_post(id, r);
    else respond(id, srv.not_found, r.close);
    at += r.consumed;
    if ((conn(id)->flags & (F_CLOSE_AFTER | F_CLOSING)) != 0) return -1;
  }
  return at;
}

// Keeps p[0..n] at the end of a connection's partial request, which it may start.
FN void keep_partial(uniform Conn *uniform c, Text p, i64 n) {
  if (c->partial == 0) {
    if (srv.free_partials.n > 0) {
      c->partial = srv.free_partials.p[--srv.free_partials.n] + 1;
    } else {
      uniform Partial none = { NULL, 0, 0 };
      push(srv.partials, none);
      c->partial = (u32)srv.partials.n;
    }
  }
  uniform Partial *uniform b = &srv.partials.p[c->partial - 1];
  if (b->n + n > b->cap) b->p = (Bytes)sh_grow(b->p, &b->cap, b->n + n, 1);
  memcpy64(b->p + b->n, (void *uniform)p, n);
  b->n += n;
}
FN void drop_partial(uniform Conn *uniform c) {
  if (c->partial == 0) return;
  uniform Partial none = { NULL, 0, 0 };
  sh_free(srv.partials.p[c->partial - 1].p);
  srv.partials.p[c->partial - 1] = none;
  push(srv.free_partials, c->partial - 1);
  c->partial = 0;
}

// The n received bytes at p. They are parsed where they are, unless a request spans receives.
FN void on_bytes(u64 id, Text p, i64 n) {
  uniform Conn *uniform c = conn(id);
  if (c->partial == 0) {
    i64 used = consume(id, p, n);
    if (used >= 0 && used < n) keep_partial(c, p + used, n - used);
    return;
  }
  // Continue a request that spans receives: append, then parse the whole.
  keep_partial(c, p, n);
  const uniform Partial b = srv.partials.p[c->partial - 1];
  if (b.n > PARTIAL_MAX) {
    respond(id, srv.too_large, true);
    return;
  }
  i64 used = consume(id, b.p, b.n);
  if (used == b.n) {
    drop_partial(c);
  } else if (used > 0) {
    memmove64(b.p, b.p + used, b.n - used);
    srv.partials.p[c->partial - 1].n = b.n - used;
  }
}

FN void on_recv(u64 id, i32 res, u32 flags) {
  uniform Conn *uniform c = conn(id);
  uniform Ring *uniform ring = &srv.rings[RING(id)];
  const flag has_buf = (flags & CQE_F_BUFFER) != 0;
  // A later receive must not reparse a retained fragment or execute another request while
  // a terminal reply is waiting to be sent.
  const flag open = (c->flags & (F_OPEN | F_CLOSING | F_CLOSE_AFTER)) == F_OPEN;
  if (open && has_buf && res > 0) on_bytes(id, sh_buf(RING(id), flags >> CQE_BUFFER_SHIFT), res);
  if (has_buf) sh_buf_return(RING(id), flags >> CQE_BUFFER_SHIFT);
  if (!open) return;
  if (has_buf && res > 0) {
    // A connection that is closing by now is told apart when its turn to be armed comes.
    if ((flags & CQE_F_MORE) == 0) push(ring->rearm, tag(OP_RECV, id, c->life));
  } else if (res == ENOBUFS) {
    push(ring->rearm, tag(OP_RECV, id, c->life));
    ring->spare_until = srv.now + SPARE_SECS;
  } else if ((c->flags & F_SENDING) != 0 || c->q_head != 0) {
    // EOF or an error: let anything queued (including writes waiting for their commit) go
    // out first, then close.
    c->flags |= F_CLOSE_AFTER;
  } else {
    close_conn(id);
  }
}

// Hands the ring's buffers back, then arms receives that ended, oldest first and no more than
// the kernel was given buffers: with none left each would only fail again, several times for
// every answer once tens of thousands wait. Returns whether some are left.
FN flag rearm(i32 r) {
  uniform Ring *uniform ring = &srv.rings[r];
  i64 given = sh_buf_flush(r, srv.now < ring->spare_until ? 1 : 0);
  i64 room = min64(max64(given, REARM_MIN), ring->rearm.n);
  for (i64 k = 0; k < room; k++) {
    u64 user_data = ring->rearm.p[k];
    u64 id = user_data & ID_BITS;
    uniform Conn *uniform c = conn(id);
    if (tag(OP_RECV, id, c->life) == user_data && (c->flags & (F_OPEN | F_CLOSING | F_CLOSE_AFTER)) == F_OPEN) arm_recv(id);
  }
  drop_front(ring->rearm, room);
  return ring->rearm.n > 0;
}

FN void on_accept(i32 r, i32 res) {
  srv.accepts--;
  srv.rings[r].accepts--;
  if (res < 0) {
    if (res != EAGAIN) sh_log(LOG_ACCEPT, res, r, 0, 0);
    return;
  }
  if (res >= srv.table) {
    sh_log(LOG_SLOT, res, 0, 0, 0);
    return;
  }
  u64 id = ID(r, res);
  uniform Conn *uniform c = conn(id);
  c->flags = F_OPEN;
  c->life++;
  srv.rings[r].live++;
  arm_recv(id);
}

FN void on_send(u64 id, i32 res) {
  uniform Conn *uniform c = conn(id);
  if ((c->flags & F_OPEN) == 0 || (c->flags & F_SENDING) == 0) return;
  if (res >= 0 && (u32)res < c->send_n) {
    // A short send: the rest is inside the same response.
    uniform Resp rest = { c->send + res, c->send_n - (u32)res, c->send_arena };
    start_send(id, rest);
    return;
  }
  release(c->send_arena);
  c->flags &= ~F_SENDING;
  if (res < 0) give_up(id);
  else advance(id);
}

FN void on_close(u64 id) {
  uniform Conn *uniform c = conn(id);
  drop_queue(id);
  drop_partial(c);
  c->flags = 0;
  c->life++;
  srv.rings[RING(id)].live--;
}

// ---- the write phase

// The response to a committed write.
FN uniform Resp write_reply(const uniform Write &w) {
  if (w.is_like) {
    if (w.liked == LIKED_MISSING) return srv.post_missing;
    if (w.liked == LIKED_FAILED) return srv.internal;
    uniform Out o = begin_body(SMALL_MAX);
    if (w.liked == LIKED_NEW) PUT(o, T_LIKED_NEW);
    else PUT(o, T_LIKED_AGAIN);
    put_int(o, w.post_id);
    put(o, CH_RBRACE);
    return end_body(o, w.liked == LIKED_NEW ? 201 : 200);
  }
  if (w.post_id < 0) return srv.internal;
  uniform Out o = begin_body(CREATE_MAX);
  PUT(o, T_POST);
  PUT(o, T_ID);
  put_int(o, w.post_id);
  put_text_columns(o, w.body, w.body_n, w.created, CREATED_N);
  put_json(o, w.name, w.name_n);
  PUT(o, T_LIKES);
  put(o, CH_0);
  put(o, CH_RBRACE);
  put(o, CH_RBRACE);
  if (o.full) return srv.internal;
  return end_body(o, 201);
}

// Runs the waiting writes in one transaction, commits, and only then answers them.
FN void run_writes() {
  close_cursors();
  for (i64 i = 0; i < srv.writes.n; i++) {
    uniform Write *uniform w = &srv.writes.p[i];
    if (w->is_like) w->liked = insert_like(w->user_id, w->post_id);
    else w->post_id = insert_post(w->user_id, w->body, w->body_n, w->created);
  }
  flag committed = db_commit();
  for (i64 i = 0; i < srv.writes.n; i++) {
    const uniform Write *uniform w = &srv.writes.p[i];
    uniform Node *uniform node = &srv.nodes.p[w->node];
    if (node->state == ORPHAN) {
      // The connection dropped its queue (close, send error) since the parse; the write
      // still ran, but nobody is waiting for the response.
      push(srv.free_nodes, w->node);
      continue;
    }
    if (committed) node->resp = write_reply(*w);  // else the 500 it was made with
    node->state = READY;
    if ((conn(w->id)->flags & (F_SENDING | F_CLOSING)) == 0) advance(w->id);
  }
  srv.writes.n = 0;
}

// ---- the loop

FN void dispatch(const uniform Cqe &e) {
  u64 op = e.user_data >> 60;
  u64 id = e.user_data & ID_BITS;
  if (op == OP_ACCEPT) {
    on_accept(RING(id), e.res);
    return;
  }
  if (op != OP_RECV && op != OP_SEND && op != OP_CLOSE) return;
  if ((conn(id)->life & LIFE_MASK) != ((u32)(e.user_data >> 32) & LIFE_MASK)) {
    // a completion for an earlier use of this slot
    if (op == OP_RECV && (e.flags & CQE_F_BUFFER) != 0) sh_buf_return(RING(id), e.flags >> CQE_BUFFER_SHIFT);
    return;
  }
  if (op == OP_RECV) on_recv(id, e.res, e.flags);
  else if (op == OP_SEND) on_send(id, e.res);
  else on_close(id);
}

// Whether a completion brings something from a client. Only these may wait: a finished send
// or close frees memory, and a receive that found no buffer has to be armed again.
FNI flag is_arrival(const uniform Cqe &e) { return e.user_data >> 60 == OP_RECV && e.res != ENOBUFS; }

// Handles what has completed on a ring. Returns how much that was, and sets `more` if
// receives are left for the next pass.
FN i64 serve_ring(i32 r, uniform Cqe *uniform cq, uniform bool &more) {
  uniform Ring *uniform ring = &srv.rings[r];
  i64 handled = 0;
  while (true) {
    i64 n = sh_reap(r, cq, CQ_BATCH);
    handled += n;
    flag direct = n <= PASS_RECVS && ring->arrived.n == 0;
    for (i64 i = 0; i < n; i++) {
      if (direct || !is_arrival(cq[i])) dispatch(cq[i]);
      else push(ring->arrived, cq[i]);
    }
    if (n < CQ_BATCH) break;
  }
  // The oldest waiting receives, up to a pass's share.
  i64 end = min64(ring->next + PASS_RECVS, ring->arrived.n);
  for (i64 k = ring->next; k < end; k++) dispatch(ring->arrived.p[k]);
  ring->next = end;
  if (end < ring->arrived.n) more = true;
  // At least half is done: keep only the rest, so the list does not grow without end.
  if (end * 2 >= ring->arrived.n) {
    drop_front(ring->arrived, end);
    ring->next = 0;
  }
  return handled;
}

// Once a second: checks free memory, and every minute logs how the WAL has been kept short
// (restarts should do it all).
FN void tick() {
  i64 t = sh_now_ms();
  if (t - srv.last_tick < 1000) return;
  if ((t - srv.start_ms) / 60000 != (srv.last_tick - srv.start_ms) / 60000)
    sh_log(LOG_WAL, db.holds, db.restarts, db.holds_expired, db.truncates);
  srv.last_tick = t;
  i64 kb = sh_mem_available_kb();
  if (srv.accept_paused) {
    // Stay on the current ring while it has room; another opens only when it is full.
    if ((kb == 0 || kb > MEM_RESUME_KB) && (ring_free(srv.accept_ring) > 0 || next_accept_ring())) {
      srv.accept_paused = false;
      pump_accepts();
    }
  } else if (kb != 0 && kb < MEM_PAUSE_KB) {
    sh_log(LOG_MEMORY, 0, 0, 0, 0);
    srv.accept_paused = true;
  }
}

// Submits what is queued and waits for completions, `timeout_ms` at most if it is not 0.
// Does not wait if the last pass left `more` to do.
FN void wait(flag busy, flag more, i64 timeout_ms) {
  if (srv.nrings == 1 && !srv.epoll_only && !srv.accept_paused) {
    // One ring and nothing paused: submit and wait in a single enter.
    i32 rc;
    if (more) rc = sh_wait_one_batch(0, 1, 0);
    else if (busy) rc = sh_wait_one_batch(0, BATCH_WANT, BATCH_US);
    else if (timeout_ms > 0) rc = sh_wait_one_batch(0, 1, (u32)(timeout_ms * 1000));
    else rc = sh_wait_one(0);
    if (rc < 0 && rc != EAGAIN && rc != EINTR) {
      sh_log(LOG_WAIT, rc, 0, 0, 0);
      srv.epoll_only = true;
    }
    return;
  }
  // Otherwise submit each ring, then epoll on their eventfds. The first ring's is registered
  // before the submits: what they complete must signal it, or epoll sleeps on it.
  if (!srv.efd0_ready) {
    srv.efd0_ready = sh_ring_enable_efd(0) == 0;
    if (!srv.efd0_ready) sh_log(LOG_EVENTFD, 0, 0, 0, 0);
  }
  for (i32 r = 0; r < srv.nrings; r++) sh_submit(r);
  if (more) {
    sh_settle(0);
    return;
  }
  sh_wait(timeout_ms > 0 ? (i32)timeout_ms : srv.efd0_ready ? 1000 : 100);
  sh_settle(busy ? BATCH_US : 0);
}

FN void serve() {
  uniform Cqe *uniform cq = (uniform Cqe *uniform)sh_alloc(CQ_BATCH * sizeof(uniform Cqe));
  flag busy = false, more = false;
  i64 next_commit = 0;
  pump_accepts();
  while (true) {
    // An otherwise idle connection must still get its queued reply. Keep the normal busy
    // wait when it is shorter than the deadline.
    i64 timeout_ms = 0;
    if (db.writes_held) timeout_ms = HOLD_POLL_MS;
    else if (srv.writes.n > 0) timeout_ms = max64(next_commit - sh_now_ms(), 1);
    else if (srv.close_retry.n > 0) timeout_ms = 1;  // such a close produces no completion to wake on
    wait(busy, more, timeout_ms);
    srv.now = sh_unix_time();
    release_hold();
    // held writes keep their names and bodies in scratch across batches
    if (srv.writes.n == 0) {
      srv.scratch_chunk = 0;
      srv.scratch_used = 0;
    }
    i64 handled = 0;
    more = false;
    for (i32 r = 0; r < srv.nrings; r++) handled += serve_ring(r, cq, more);
    busy = handled >= BUSY_MIN;
    if (db.writes_held || srv.writes.n == 0) {
      db_commit();
    } else if (srv.writes.n >= WRITE_BATCH || sh_now_ms() >= next_commit) {
      run_writes();
      next_commit = sh_now_ms() + WRITE_WINDOW_MS;
    }
    // Otherwise the read transaction stays open until this bounded group commits. Only
    // this loop writes to the database.

    for (i32 r = 0; r < srv.nrings; r++)
      if (rearm(r)) more = true;
    // A close that still finds no room is queued again for the next pass.
    i64 retries = srv.close_retry.n;
    for (i64 k = 0; k < retries; k++)
      if ((conn(srv.close_retry.p[k])->flags & F_OPEN) != 0) close_conn(srv.close_retry.p[k]);
    drop_front(srv.close_retry, retries);
    pump_accepts();
    tick();
  }
}

// ---- startup

extern "C" u64 strlen(Text s);
FN Text env_or(Text name, Text otherwise) {
  Text v = sh_env(name);
  return v == NULL ? otherwise : v;
}
// An override for tests, if it is set to a number: a tiny WAL threshold makes holds happen
// after a few writes, a tiny table makes rings fill after a few connections, and few buffers
// make receives run out of them. Never set on the benchmark box.
FN i64 override_or(Text name, i64 otherwise) {
  Text v = sh_env(name);
  i64 n = v == NULL ? -1 : parse_uint(v, strlen(v));
  return n < 0 ? otherwise : n;
}

FN void start() {
  Text port_text = env_or(ENV_PORT, DEF_PORT);
  i64 port = parse_uint(port_text, strlen(port_text));
  if (port < 1 || port > 65535) sh_die(DIE_PORT);
  Text path = sh_env(ENV_SQLITE_PATH);
  if (path == NULL || path[0] == 0) sh_die(DIE_PATH);
  Text secret = env_or(ENV_JWT_SECRET, DEF_SECRET);
  jwt_init(srv.jwt, secret, strlen(secret));
  srv.not_found = CONST_RESP(404, T_NOT_FOUND);
  srv.bad_id = CONST_RESP(400, T_BAD_ID);
  srv.post_missing = CONST_RESP(404, T_POST_MISSING);
  srv.missing_token = CONST_RESP(401, T_MISSING_TOKEN);
  srv.bad_token = CONST_RESP(401, T_BAD_TOKEN);
  srv.bad_payload = CONST_RESP(401, T_BAD_PAYLOAD);
  srv.bad_json = CONST_RESP(400, T_BAD_JSON);
  srv.body_required = CONST_RESP(400, T_BODY_REQUIRED);
  srv.body_long = CONST_RESP(400, T_BODY_LONG);
  srv.internal = CONST_RESP(500, T_INTERNAL);
  srv.bad_request = CONST_RESP(400, T_BAD_REQUEST);
  srv.too_large = CONST_RESP(413, T_TOO_LARGE);
  srv.degraded = CONST_RESP(503, T_DEGRADED);
  db_open(path, override_or(ENV_WAL_HOLD, WAL_HOLD_FRAMES));

  srv.table = override_or(ENV_TABLE, sh_table_size());
  if (srv.table <= 0) sh_die(DIE_LIMIT);
  srv.max_rings = (i32)min64((TARGET_CONNS + srv.table - 1) / srv.table, MAX_RINGS);
  if (sh_init(SQ_ENTRIES, (u32)srv.table, (u32)override_or(ENV_NBUFS, NBUFS), BUFSIZE) < 0) sh_die(DIE_RING);
  srv.lfd = sh_listen(env_or(ENV_HOST, DEF_HOST), (i32)port, LISTEN_BACKLOG);
  if (srv.lfd < 0) sh_die(DIE_LISTEN);
  if (!open_ring()) sh_die(DIE_RING);
  srv.start_ms = srv.last_tick = sh_now_ms();
  srv.now = sh_unix_time();
  if (sh_checkpointer_start(path, CHECKPOINT_MS) != 0) sh_die(DIE_CHECKPOINTER);
  uniform int32 whole = 0;
  i64 locked = sh_lock_code(&whole);
  sh_log(LOG_LOCKED, locked / 1024, whole, 0, 0);
  sh_log(LOG_LISTENING, port, srv.table, srv.max_rings, db.tail_ok ? 1 : 0);
  serve();
}

extern "C" uniform int main() {
  unmasked { start(); }
  return 1;
}
