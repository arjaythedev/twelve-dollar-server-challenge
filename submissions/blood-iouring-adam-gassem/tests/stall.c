// Preloaded into a server to act as a disk that stalls: a write to the log or a sync that
// starts in the first STALL_MS of every PERIOD_MS waits until that part is over.
//   gcc -O2 -shared -fPIC -o stall.so stall.c
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static void stall(void) {
  static int64_t len, period; struct timespec t;
  if (!period) { len = atoll(getenv("STALL_MS") ?: "2000"); period = atoll(getenv("PERIOD_MS") ?: "6000"); }
  clock_gettime(CLOCK_MONOTONIC, &t); int64_t at = (t.tv_sec * 1000 + t.tv_nsec / 1000000) % period;
  if (at < len) usleep((useconds_t)(len - at) * 1000);
}
static int is_log(int fd) {
  static signed char kind[1024]; if (fd < 0 || fd >= 1024) return 0;
  if (!kind[fd]) { char l[64], p[PATH_MAX]; snprintf(l, sizeof l, "/proc/self/fd/%d", fd); ssize_t n = readlink(l, p, sizeof p - 1); p[n > 0 ? n : 0] = 0; kind[fd] = n > 4 && !strcmp(p + n - 4, "-wal") ? 1 : -1; }
  return kind[fd] > 0;
}
#define REAL(name) static __typeof__(name) *real; if (!real) real = dlsym(RTLD_NEXT, #name)
ssize_t pwrite64(int fd, const void *b, size_t n, off64_t o) { REAL(pwrite64); if (is_log(fd)) stall(); return real(fd, b, n, o); }
ssize_t pwrite(int fd, const void *b, size_t n, off_t o) { REAL(pwrite); if (is_log(fd)) stall(); return real(fd, b, n, o); }
int fsync(int fd) { REAL(fsync); stall(); return real(fd); }
int fdatasync(int fd) { REAL(fdatasync); stall(); return real(fd); }
