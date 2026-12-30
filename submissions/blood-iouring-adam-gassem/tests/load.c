// A load generator that follows the challenge's bench/load.js: every user keeps one
// connection and loops GET /feed, think 3-7 s, GET /posts/:id, think 3-8 s, like (15%),
// post (2%), idle 5-15 s.
//
//   gcc -O2 -o load load.c && ./load PORT TOKENS USERS RAMP_S HOLD_S PROCESSES [THINK_SCALE]
//
// THINK_SCALE 0 removes the pauses: every user asks again at once. Latencies are counted
// during the hold only, from the first byte sent to the last byte received.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { FEED, POST, LIKE, CREATE, KINDS };
static const char *names[KINDS] = {"GET /feed", "GET /posts/:id", "POST like", "POST /posts"};
struct user { int fd, next; uint32_t post, need, got; int64_t sent; uint32_t tok; uint8_t kind, busy, up; };
#define SLOTS 65536  // 1 ms each
#define BINS 2048
struct worker {
  int id, n; struct user *u; int slot[SLOTS]; int ep; uint64_t rng;
  uint64_t hist[KINDS][BINS], errors, conn_errors, done; int64_t max;
};
static int port, users, ramp, hold, threads, ntok; static double scale = 1; static char **tok; static int64_t t0;

static int64_t now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000LL + t.tv_nsec / 1000; }
static double rnd(struct worker *w) { w->rng ^= w->rng << 13; w->rng ^= w->rng >> 7; w->rng ^= w->rng << 17; return (w->rng >> 11) * 0x1p-53; }
static int bin(int64_t us) {  // 64 steps per power of two
  if (us < 64) return us < 0 ? 0 : (int)us;
  int e = 63 - __builtin_clzll(us); int b = (e - 5) * 64 + (int)((us >> (e - 6)) & 63); return b < BINS ? b : BINS - 1;
}
static double unbin(int b) { return b < 64 ? b : (double)((64LL + b % 64) << (b / 64 - 1)); }
static void later(struct worker *w, int i, double s) {
  int64_t at = now_us() / 1000 + (int64_t)(s * scale * 1000) + 1; int k = at & (SLOTS - 1); w->u[i].next = w->slot[k]; w->slot[k] = i;
}
static double between(struct worker *w, double a, double b) { return a + rnd(w) * (b - a); }

static int dial(struct worker *w, int i) {
  static uint32_t serial; uint32_t k = serial++ * threads + w->id;
  struct user *u = &w->u[i]; int one = 1;
  u->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0); if (u->fd < 0) return -1;
  setsockopt(u->fd, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &one, sizeof one); setsockopt(u->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000002 + k % 40)}; bind(u->fd, (void *)&a, sizeof a);
  a.sin_addr.s_addr = htonl(0x7f000001); a.sin_port = htons(port);
  if (connect(u->fd, (void *)&a, sizeof a) < 0 && errno != EINPROGRESS) { close(u->fd); return -1; }
  struct epoll_event e = {.events = EPOLLIN | EPOLLOUT | EPOLLET, .data.u32 = i}; return epoll_ctl(w->ep, EPOLL_CTL_ADD, u->fd, &e);
}
static void ask(struct worker *w, int i) {
  struct user *u = &w->u[i]; char b[1024], js[160]; int n;
  const char *h = "Host: 127.0.0.1:3000\r\nUser-Agent: Grafana k6/1.4.0\r\n";
  if (!u->fd) { u->kind = FEED; u->busy = 1; u->sent = now_us(); if (dial(w, i)) { w->conn_errors++; u->fd = 0; u->busy = 0; later(w, i, 1); } return; }
  if (!u->up) return;
  if (u->kind == FEED) n = sprintf(b, "GET /feed HTTP/1.1\r\n%s\r\n", h);
  else if (u->kind == POST) n = sprintf(b, "GET /posts/%u HTTP/1.1\r\n%s\r\n", u->post, h);
  else if (u->kind == LIKE) n = sprintf(b, "POST /posts/%u/like HTTP/1.1\r\n%sContent-Length: 0\r\nAuthorization: Bearer %s\r\nContent-Type: application/json\r\n\r\n", u->post, h, tok[u->tok]);
  else { int m = sprintf(js, "{\"body\":\"golden_ember_%u says hi at 2026-01-01T00:00:00.000Z (VU %u, iter 3)\"}", u->tok + 1, u->tok);
    n = sprintf(b, "POST /posts HTTP/1.1\r\n%sContent-Length: %d\r\nAuthorization: Bearer %s\r\nContent-Type: application/json\r\n\r\n%s", h, m, tok[u->tok], js); }
  u->busy = 1; u->need = u->got = 0; u->sent = now_us();
  if (write(u->fd, b, n) != n) w->errors++;
}
static void next(struct worker *w, int i) {
  struct user *u = &w->u[i]; double wait; int k = u->kind;
  if (k == FEED) { u->kind = POST; wait = between(w, 3, 7); }
  else {
    wait = k == POST ? between(w, 3, 8) : 0; int like = k == POST && rnd(w) < 0.15, make = k != CREATE && !like && rnd(w) < 0.02;
    if (like) u->kind = LIKE; else if (make) u->kind = CREATE; else { u->kind = FEED; wait += between(w, 5, 15); }
  }
  if (scale == 0) ask(w, i); else later(w, i, wait);
}
static void drop(struct worker *w, int i) { struct user *u = &w->u[i]; close(u->fd); if (u->busy) w->errors++; u->fd = 0; u->up = 0; u->busy = 0; later(w, i, 1); }
static void readable(struct worker *w, int i, char *b, int cap) {
  struct user *u = &w->u[i];
  for (;;) {
    int n = read(u->fd, b, cap - 1);
    if (n < 0) { if (errno == EAGAIN) return; drop(w, i); return; }
    if (n == 0) { drop(w, i); return; }
    if (!u->busy) { w->errors++; continue; }
    b[n] = 0;
    if (!u->got) {
      char *e = strstr(b, "\r\n\r\n"), *l = strcasestr(b, "content-length:");
      if (!e || !l) { w->errors++; drop(w, i); return; }
      if (b[9] != '2') w->errors++;
      u->need = (uint32_t)(e + 4 - b) + atoi(l + 15);
    }
    if (u->kind == FEED) {  // one of the posts in the first segment, at random
      int seen = 0; for (char *p = b; (p = strstr(p, "{\"id\":")); p += 6) if (rnd(w) * ++seen < 1) { uint32_t id = strtoul(p + 6, 0, 10); if (p + 20 < b + n) u->post = id; }
    }
    u->got += n;
    if (u->got < u->need) continue;
    if (u->got > u->need) w->errors++;
    int64_t t = now_us(), d = t - u->sent; u->busy = 0; w->done++;
    if (t - t0 > ramp * 1000000LL && t - t0 < (ramp + hold) * 1000000LL) { w->hist[u->kind][bin(d)]++; if (d > w->max) w->max = d; }
    next(w, i); return;  // edge-triggered: nothing else is expected before the next request
  }
}
static void *work(void *arg) {
  struct worker *w = arg; struct epoll_event ev[512]; char *b = malloc(1 << 17); w->ep = epoll_create1(0); int64_t end = t0 + (ramp + hold) * 1000000LL, ms = now_us() / 1000; int started = 0;
  for (int64_t t; (t = now_us()) < end;) {
    int want = ramp ? (int)((double)w->n * (t - t0) / (ramp * 1e6)) : w->n; if (want > w->n) want = w->n;
    for (int k = 0; started < want && k < 200; k++, started++) { if (scale == 0) ask(w, started); else later(w, started, between(w, 0, 5)); }
    for (; ms < t / 1000; ms++) { int i = w->slot[ms & (SLOTS - 1)]; w->slot[ms & (SLOTS - 1)] = -1; while (i >= 0) { int nx = w->u[i].next; ask(w, i); i = nx; } }
    int n = epoll_wait(w->ep, ev, 512, 1);
    for (int k = 0; k < n; k++) {
      int i = ev[k].data.u32; struct user *u = &w->u[i]; if (!u->fd) continue;
      if (!u->up && ev[k].events & (EPOLLERR | EPOLLHUP)) { w->conn_errors++; u->busy = 0; drop(w, i); continue; }
      if (!u->up && ev[k].events & EPOLLOUT) { u->up = 1; struct epoll_event e = {.events = EPOLLIN | EPOLLET, .data.u32 = i}; epoll_ctl(w->ep, EPOLL_CTL_MOD, u->fd, &e); ask(w, i); continue; }
      if (ev[k].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) readable(w, i, b, 1 << 17);
    }
  }
  return 0;
}
static void line(const char *name, uint64_t *h, double secs) {
  uint64_t n = 0, c = 0; for (int i = 0; i < BINS; i++) n += h[i]; double q[4] = {.5, .95, .99, .999}, v[4] = {0}; int k = 0;
  for (int i = 0; i < BINS && n; i++) { c += h[i]; while (k < 4 && c >= q[k] * n) v[k++] = unbin(i) / 1000; }
  printf("%-15s %9lu  %8.0f/s  p50 %8.2f  p95 %8.2f  p99 %8.2f  p99.9 %8.2f ms\n", name, n, n / secs, v[0], v[1], v[2], v[3]);
}
int main(int c, char **v) {
  if (c < 7) return 1;
  port = atoi(v[1]); users = atoi(v[3]); ramp = atoi(v[4]); hold = atoi(v[5]); threads = atoi(v[6]); if (c > 7) scale = atof(v[7]);
  struct rlimit rl; getrlimit(RLIMIT_NOFILE, &rl); rl.rlim_cur = rl.rlim_max; setrlimit(RLIMIT_NOFILE, &rl);
  FILE *f = fopen(v[2], "r"); char l[2048]; tok = malloc(sizeof *tok * 20000); while (ntok < 20000 && fgets(l, sizeof l, f)) { l[strcspn(l, "\n")] = 0; tok[ntok++] = strdup(l); }
  struct worker *w = mmap(0, threads * sizeof *w, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0); t0 = now_us();
  for (int i = 0; i < threads; i++) {
    w[i].id = i; w[i].n = users / threads; w[i].u = calloc(w[i].n, sizeof(struct user)); w[i].rng = 88172645463325252ull + i * 7919; memset(w[i].slot, 255, sizeof w[i].slot);
    for (int k = 0; k < w[i].n; k++) { w[i].u[k].tok = (uint32_t)(k * threads + i) % ntok; w[i].u[k].post = 1 + k; }
  }
  for (int i = 0; i < threads; i++) if (!fork()) { work(&w[i]); _exit(0); }
  uint64_t all[BINS] = {0}, per[KINDS][BINS] = {{0}}, e = 0, ce = 0; int64_t max = 0;
  while (wait(0) > 0) {}
  for (int i = 0; i < threads; i++) { e += w[i].errors; ce += w[i].conn_errors; if (w[i].max > max) max = w[i].max;
    for (int k = 0; k < KINDS; k++) for (int b = 0; b < BINS; b++) per[k][b] += w[i].hist[k][b], all[b] += w[i].hist[k][b]; }
  for (int k = 0; k < KINDS; k++) line(names[k], per[k], hold);
  line("all", all, hold);
  uint64_t n = 0, half = 0, one = 0; for (int b = 0; b < BINS; b++) { n += all[b]; if (unbin(b) >= 500000) half += all[b]; if (unbin(b) >= 1000000) one += all[b]; }
  printf("over 500 ms: %.3f%%, over 1 s: %.3f%%\n", 100.0 * half / (n ? n : 1), 100.0 * one / (n ? n : 1));
  printf("max %.1f ms, %lu request errors, %lu connection errors\n", max / 1000.0, e, ce);
}
