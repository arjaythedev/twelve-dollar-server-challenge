/* A load generator for the feed server: the challenge's script (feed, 3-7 s,
   a post, 3-8 s, 15% a like, 2% a post, 5-15 s) on one keep-alive connection
   per user, over epoll. `scale` divides every pause, so few connections make
   the request rate of many.
   load PORT USERS SECONDS SCALE TOKENS [CLIENT_ADDRESSES] [RAMP_SECONDS]
   bench/run.sh starts it. */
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
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { FEED, POST, LIKE, CREATE, KINDS };
typedef struct { int fd, step, kind, got, need; long pick; double due, sent; char head[512]; int head_size; int next; } user;
static user *users;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static uint64_t seed = 88172645463325252ull;
static double rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (seed >> 11) * (1.0 / 9007199254740992.0); }
#define WHEEL 65536
#define TICK 0.001
static int wheel[WHEEL];
static double epoch, scale;
static char **tokens; static int token_count;
/* Shared by the processes that the users are spread over. */
typedef struct { unsigned hist[KINDS][100000]; /* 0.1 ms */ long bad, broken, waiting; } counts;
static counts *all_counts;
#define hist all_counts->hist
#define bad all_counts->bad
#define broken all_counts->broken
#define add(x) __atomic_fetch_add(&(x), 1, __ATOMIC_RELAXED)
static int ep, port, addresses;
static double measure_from;
static void at(int u, double when) { long t = (long)((when - epoch) / TICK) + 1; users[u].due = when; int *w = &wheel[t % WHEEL]; users[u].next = *w; *w = u; }
static void dial(int u) {
	user *x = &users[u];
	x->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (x->fd < 0) { perror("socket"); exit(1); }
	int one = 1; setsockopt(x->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	int small = 4096; setsockopt(x->fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
	struct sockaddr_in me = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001 + (u + getpid()) % addresses)}, to = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(0x7f000001)};
	setsockopt(x->fd, IPPROTO_IP, 24 /* IP_BIND_ADDRESS_NO_PORT */, &one, sizeof one);
	if (addresses > 1) bind(x->fd, (void *)&me, sizeof me);
	connect(x->fd, (void *)&to, sizeof to);
	struct epoll_event e = {.events = EPOLLIN | EPOLLRDHUP | EPOLLET, .data.u32 = u};
	epoll_ctl(ep, EPOLL_CTL_ADD, x->fd, &e);
}
static void fire(int u) {
	user *x = &users[u];
	char q[2048]; int n;
	const char *t = tokens[(u + (long)(rnd() * 1000)) % token_count];
	if (x->fd < 0) { if (x->sent == 0) x->sent = now(); dial(u); at(u, now() + 0.05); return; }
	switch (x->kind) {
	case FEED: n = sprintf(q, "GET /feed HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: Grafana k6/1.4.0\r\n\r\n", port); break;
	case POST: n = sprintf(q, "GET /posts/%ld HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: Grafana k6/1.4.0\r\n\r\n", x->pick, port); break;
	case LIKE: n = sprintf(q, "POST /posts/%ld/like HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: Grafana k6/1.4.0\r\nContent-Length: 0\r\nAuthorization: Bearer %s\r\nContent-Type: application/json\r\n\r\n", x->pick, port, t); break;
	default: { char b[256]; int m = sprintf(b, "{\"body\":\"load test post number %d from a virtual user, %f\"}", u, now());
		n = sprintf(q, "POST /posts HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: Grafana k6/1.4.0\r\nContent-Length: %d\r\nAuthorization: Bearer %s\r\nContent-Type: application/json\r\n\r\n%s", port, m, t, b); }
	}
	/* A request counts from its first try, before the connection stands. */
	x->got = 0; x->need = 0; x->head_size = 0; if (x->sent == 0) x->sent = now();
	if (send(x->fd, q, n, MSG_NOSIGNAL) != n) {
		if (errno == EAGAIN || errno == ENOTCONN) { at(u, now() + 0.01); return; }
		add(broken); close(x->fd); x->fd = -1; at(u, now() + 0.1);
	}
}
static void advance(int u) {
	user *x = &users[u]; double t = now(), wait = 0;
	int kind = x->kind;
	if (t > measure_from) { long h = (long)((t - x->sent) * 10000); add(hist[kind][h > 99999 ? 99999 : h]); }
	x->sent = 0;
	if (kind == FEED) { wait = 3 + 4 * rnd(); x->kind = POST; }
	else if (kind == POST) {
		wait = 3 + 5 * rnd();
		if (rnd() < .15) x->kind = LIKE; else if (rnd() < .02) x->kind = CREATE; else { x->kind = FEED; wait += 5 + 10 * rnd(); }
	} else if (kind == LIKE && rnd() < .02) x->kind = CREATE;
	else { x->kind = FEED; wait = 5 + 10 * rnd(); }
	at(u, now() + wait / scale);
}
static char trash[1 << 20];
static void readable(int u) {
	user *x = &users[u];
	for (;;) {
		ssize_t n = recv(x->fd, trash, sizeof trash - 1, 0);
		if (n < 0 && errno == EAGAIN) return;
		if (n <= 0) { add(broken); close(x->fd); x->fd = -1; x->kind = FEED; x->sent = 0; at(u, now() + 0.1); return; }
		if (!x->got) {
			trash[n] = 0;
			char *end = strstr(trash, "\r\n\r\n"), *len = strstr(trash, "Content-Length:");
			if (!end || !len) { fprintf(stderr, "short head\n"); exit(1); }
			x->need = (int)(end + 4 - trash) + (int)strtol(len + 15, NULL, 10);
			if (memcmp(trash + 9, "20", 2)) { if (add(bad) < 5) fprintf(stderr, "%d %.200s\n", x->kind, trash); }
			if (x->kind == FEED) { long top = strtol(strstr(end, "\"id\":") + 5, NULL, 10); x->pick = top - (long)(rnd() * 20); }
		}
		x->got += n;
		if (x->got == x->need) { advance(u); return; }
		if (x->got > x->need) { fprintf(stderr, "too many bytes\n"); exit(1); }
	}
}
int main(int c, char **v) {
	port = atoi(v[1]); int n = atoi(v[2]); double seconds = atof(v[3]); scale = atof(v[4]);
	addresses = c > 6 ? atoi(v[6]) : 1; double ramp = c > 7 ? atof(v[7]) : 5;
	struct rlimit l; getrlimit(RLIMIT_NOFILE, &l); l.rlim_cur = l.rlim_max; setrlimit(RLIMIT_NOFILE, &l);
	FILE *f = fopen(v[5], "r"); static char all[8 << 20]; size_t size = fread(all, 1, sizeof all - 1, f); all[size] = 0;
	tokens = malloc(30000 * sizeof *tokens);
	for (char *p = all; (p = strstr(p, "\"token\":\"")) && token_count < 30000;) { p += 9; char *e = strchr(p, '"'); *e = 0; tokens[token_count++] = p; p = e + 1; }
	all_counts = mmap(NULL, sizeof *all_counts, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int each = (int)l.rlim_cur - 100, parts = (n + each - 1) / each, part = 0, every = n;
	while (part < parts - 1 && fork()) part++;
	n = (part + 1) * (long)every / parts - part * (long)every / parts;
	users = calloc(n, sizeof *users); ep = epoll_create1(0); epoch = now(); measure_from = epoch + ramp + 2;
	seed ^= (uint64_t)getpid() << 32;
	for (int i = 0; i < WHEEL; i++) wheel[i] = -1;
	for (int i = 0; i < n; i++) { users[i].fd = -1; users[i].pick = 1; at(i, epoch + ramp * i / n); }
	double end = epoch + ramp + 2 + seconds; long tick = 0; double last = epoch;
	struct epoll_event e[1024];
	while (now() < end) {
		int k = epoll_wait(ep, e, 1024, 1);
		for (int i = 0; i < k; i++) readable(e[i].data.u32);
		long t = (long)((now() - epoch) / TICK);
		if (now() - last > 1) last = now();
		for (; tick < t; tick++) {
			int u = wheel[tick % WHEEL]; wheel[tick % WHEEL] = -1;
			while (u >= 0) { int next = users[u].next; if (users[u].due > epoch + (tick + 1) * TICK) at(u, users[u].due); else fire(u); u = next; }
		}
	}
	/* Without these, a server that ignores some users would look fast. */
	for (int i = 0; i < n; i++) if (users[i].sent > 0 && now() - users[i].sent > 1) add(all_counts->waiting);
	if (part < parts - 1) return 0;
	while (wait(NULL) > 0) {}
	static const char *names[] = {"feed", "post", "like", "create"}; long all_done = 0; static unsigned total[100000];
	for (int k = 0; k <= KINDS; k++) {
		unsigned *h = k < KINDS ? hist[k] : total; long count = 0; for (int i = 0; i < 100000; i++) { count += h[i]; if (k < KINDS) total[i] += h[i]; }
		double q[] = {.5, .95, .99, .999, 1}; printf("%-7s%9ld", k < KINDS ? names[k] : "all", count);
		for (int j = 0; j < 5; j++) { long s = 0; int i = 0; while (i < 99999 && (s += h[i]) < count * q[j]) i++; printf("  p%g %.1f", q[j] * 100, i / 10.0); }
		puts(" ms"); if (k < KINDS) all_done += count;
	}
	printf("%.0f requests/s, %ld not 2xx, %ld broken connections, %ld users waiting for more than 1 s at the end\n", all_done / seconds, bad, broken, all_counts->waiting);
}
