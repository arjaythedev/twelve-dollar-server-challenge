/* The operating-system calls the checked code needs (trusted C; contract in src/types/td.h). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "../types/td.h"

uint64_t os_raise_nofile(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl)) return 1024;
    rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
    getrlimit(RLIMIT_NOFILE, &rl);
    return rl.rlim_cur;
}

int os_listen(const char *host, int port, int count, int defer, int quickack, int *fds, int cap) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct addrinfo hints, *res = 0;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        if (getaddrinfo(host, 0, &hints, &res) || !res) { fprintf(stderr, "listen: bad host %s\n", host); return -1; }
        sa.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    if (count > cap) count = cap;
    for (int i = 0; i < count; i++) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) { perror("socket"); return -1; }
        int one = 1, zero = 0;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (defer > 0) setsockopt(fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &defer, sizeof defer);
        if (bind(fd, (struct sockaddr *)&sa, sizeof sa)) { fprintf(stderr, "bind %s:%d: %s\n", host, port, strerror(errno)); return -1; }
        if (listen(fd, 65535)) { perror("listen"); return -1; }
        /* TCP_QUICKACK off on the listener (after listen()); accepted sockets inherit it, so a connection's first
        ** request is acknowledged by its response instead of by a bare ACK of its own. */
        if (!quickack) setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &zero, sizeof zero);
        fds[i] = fd;
    }
    return count;
}

int64_t os_env_int(const char *name, int64_t dflt) {
    const char *v = getenv(name);
    if (!v || !*v) return dflt;
    char *end = 0;
    long long x = strtoll(v, &end, 10);
    return (end && !*end && x >= 0) ? (int64_t)x : dflt;
}

uint64_t os_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

uint64_t os_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

int64_t os_unix(void) { return (int64_t)time(0); }

void os_timestamp(uint8_t *out) {
    static time_t last = -1;
    static char day[20];
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    if (t.tv_sec != last) {
        struct tm tm;
        gmtime_r(&t.tv_sec, &tm);
        strftime(day, sizeof day, "%Y-%m-%dT%H:%M:%S", &tm);
        last = t.tv_sec;
    }
    memcpy(out, day, 19);
    unsigned ms = (unsigned)(t.tv_nsec / 1000000);
    out[19] = '.';
    out[20] = (uint8_t)('0' + ms / 100);
    out[21] = (uint8_t)('0' + ms / 10 % 10);
    out[22] = (uint8_t)('0' + ms % 10);
    out[23] = 'Z';
}

/* With no swap, reclaim at the memory wall can only take file-backed pages, and the loop would stall on major faults
** reading its own code back from disk. The binary is small (the server and SQLite, ~2 MB): its mapped pages and libc's
** are locked, executable segments first, within RLIMIT_MEMLOCK. */
void os_lock_code(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    size_t locked = 0;
    for (int pass = 0; pass < 2; pass++) {
        rewind(f);
        while (fgets(line, sizeof line, f)) {
            unsigned long a, b;
            char perms[8], path[256] = "";
            if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &a, &b, perms, path) < 3) continue;
            if (path[0] != '/' || perms[1] == 'w') continue;
            if ((perms[2] == 'x') != (pass == 0)) continue;
            if (mlock((void *)a, b - a) == 0) locked += b - a;
        }
    }
    fclose(f);
    fprintf(stderr, "locked %zu KB of code and read-only data\n", locked >> 10);
}

void os_usleep(uint32_t us) { usleep(us); }

int64_t os_free_bytes(const char *path) {
    struct statvfs s;
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) { if (slash == dir) slash[1] = 0; else *slash = 0; } else snprintf(dir, sizeof dir, ".");
    if (statvfs(dir, &s)) return -1;
    return (int64_t)s.f_bavail * (int64_t)s.f_frsize;
}

void os_log(const char *msg) { fprintf(stderr, "%s\n", msg); }
void os_log_int(const char *msg, int64_t v) { fprintf(stderr, "%s %lld\n", msg, (long long)v); }
