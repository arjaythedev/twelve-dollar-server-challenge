// PGO training client: mixed keep-alive HTTP load on loopback (no external tools needed).
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {
uint64_t now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}
uint32_t rng_state = 0x12345678u;
uint32_t rnd() {
  uint32_t x = rng_state;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  rng_state = x;
  return x;
}
struct Conn {
  int fd = -1;
  std::string in, out;
  int64_t post_id = 500000;
  bool pending_feed = false;
  bool want_out = false;
  bool connecting = false;
};
struct Client {
  std::string host, token;
  int port;
  int ep;
  std::vector<Conn> conns;

  bool connect_one(Conn& c) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_in a {};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, host.c_str(), &a.sin_addr);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int r = connect(fd, reinterpret_cast<struct sockaddr*>(&a), sizeof a);
    c.fd = fd;
    c.connecting = (r != 0);
    struct epoll_event ev {};
    ev.events = EPOLLIN | (c.connecting ? EPOLLOUT : 0);
    ev.data.u32 = static_cast<uint32_t>(&c - conns.data());
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    if (!c.connecting) next_request(c, 0);
    return true;
  }
  void set_out(Conn& c) {
    struct epoll_event ev {};
    ev.events = EPOLLIN | (c.out.empty() ? 0 : EPOLLOUT);
    ev.data.u32 = static_cast<uint32_t>(&c - conns.data());
    epoll_ctl(ep, EPOLL_CTL_MOD, c.fd, &ev);
    c.want_out = !c.out.empty();
  }
  void next_request(Conn& c, int seq) {
    uint32_t r = rnd() % 1000;
    char buf[1024];
    c.pending_feed = false;
    if (r < 460) {
      c.pending_feed = true;
      snprintf(buf, sizeof buf, "GET /feed HTTP/1.1\r\nHost: bench\r\n\r\n");
      c.out += buf;
    } else if (r < 920) {
      snprintf(buf, sizeof buf,
               "GET /posts/%lld HTTP/1.1\r\nHost: bench\r\n\r\n",
               static_cast<long long>(c.post_id));
      c.out += buf;
    } else if (r < 990) {
      snprintf(buf, sizeof buf,
               "POST /posts/%lld/like HTTP/1.1\r\nHost: bench\r\nAuthorization: Bearer %s\r\n"
               "Content-Length: 0\r\n\r\n",
               static_cast<long long>(c.post_id), token.c_str());
      c.out += buf;
    } else {
      bool heavy = (rnd() & 7) == 0;
      int body_len = heavy ? 320 : 90;
      std::string body = "{\"body\":\"pgo trainer ";
      for (int i = 0; i < body_len; i++) body.push_back(static_cast<char>('a' + (rnd() % 26)));
      body += "\"}";
      snprintf(buf, sizeof buf,
               "POST /posts HTTP/1.1\r\nHost: bench\r\nAuthorization: Bearer %s\r\n"
               "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
               token.c_str(), body.size());
      c.out += buf;
      c.out += body;
    }
    (void)seq;
  }
  void drive_parse(Conn& c) {
    for (;;) {
      size_t he = c.in.find("\r\n\r\n");
      if (he == std::string::npos) return;
      size_t clen = 0;
      size_t p = c.in.find("Content-Length:");
      if (p != std::string::npos && p < he) {
        clen = static_cast<size_t>(strtoul(c.in.c_str() + p + 15, nullptr, 10));
      }
      if (c.in.size() < he + 4 + clen) return;
      std::string body = c.in.substr(he + 4, clen);
      c.in.erase(0, he + 4 + clen);
      if (c.pending_feed) {
        size_t q = body.find("\"id\":");
        if (q != std::string::npos) c.post_id = strtoll(body.c_str() + q + 5, nullptr, 10);
        c.pending_feed = false;
      }
      next_request(c, 0);
      flush(c);
    }
  }
  void flush(Conn& c) {
    while (!c.out.empty()) {
      ssize_t n = send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
      if (n > 0) c.out.erase(0, static_cast<size_t>(n));
      else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      else { c.out.clear(); break; }
    }
    set_out(c);
  }
};
}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: train <host> <port> <token> [duration_ms] [conns]\n");
    return 2;
  }
  Client cl;
  cl.host = argv[1];
  cl.port = atoi(argv[2]);
  cl.token = argv[3];
  uint64_t dur = argc > 4 ? strtoull(argv[4], nullptr, 10) : 6000;
  int nconn = argc > 5 ? atoi(argv[5]) : 64;
  cl.ep = epoll_create1(EPOLL_CLOEXEC);
  cl.conns.resize(static_cast<size_t>(nconn));
  for (auto& c : cl.conns) {
    if (!cl.connect_one(c)) return 3;
  }
  uint64_t t0 = now_ms();
  uint64_t end = t0 + dur;
  struct epoll_event evs[256];
  uint64_t requests = 0;
  while (now_ms() < end) {
    int n = epoll_wait(cl.ep, evs, 256, 20);
    for (int i = 0; i < n; i++) {
      Conn& c = cl.conns[evs[i].data.u32];
      uint32_t e = evs[i].events;
      if (c.connecting && (e & (EPOLLOUT | EPOLLERR | EPOLLHUP))) {
        c.connecting = false;
        cl.next_request(c, 0);
        cl.flush(c);
        continue;
      }
      if (e & EPOLLOUT) cl.flush(c);
      if (e & EPOLLIN) {
        char buf[16384];
        for (;;) {
          ssize_t r = recv(c.fd, buf, sizeof buf, 0);
          if (r > 0) { c.in.append(buf, static_cast<size_t>(r)); }
          else if (r == 0) { c.in.clear(); break; }
          else break;
        }
        while (c.in.find("\r\n\r\n") != std::string::npos) {
          size_t he = c.in.find("\r\n\r\n");
          size_t p = c.in.find("Content-Length:");
          size_t clen = 0;
          if (p != std::string::npos && p < he)
            clen = static_cast<size_t>(strtoul(c.in.c_str() + p + 15, nullptr, 10));
          if (c.in.size() < he + 4 + clen) break;
          std::string body = c.in.substr(he + 4, clen);
          c.in.erase(0, he + 4 + clen);
          requests++;
          if (c.pending_feed) {
            size_t q = body.find("\"id\":");
            if (q != std::string::npos) c.post_id = strtoll(body.c_str() + q + 5, nullptr, 10);
            c.pending_feed = false;
          }
          cl.next_request(c, 0);
        }
        cl.flush(c);
      }
      if (e & (EPOLLERR | EPOLLHUP)) {
        c.in.clear();
      }
    }
  }
  printf("train: %llu requests in %llu ms\n", (unsigned long long)requests,
         (unsigned long long)(now_ms() - t0));
  return 0;
}
