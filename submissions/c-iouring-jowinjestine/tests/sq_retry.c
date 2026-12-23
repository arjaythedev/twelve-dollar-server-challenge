/* Model only the kernel's submission head. Exercise the production enter paths
 * deterministically, including short accepts and interrupted system calls. */
#include "uring.h"
#include <assert.h>
#include <limits.h>
#include <stdarg.h>

static unsigned head, tail, expected_count;
static int result;

long __wrap_syscall(long op, ...) {
  assert(op == __NR_io_uring_enter);
  va_list args;
  va_start(args, op);
  int fd = va_arg(args, int);
  unsigned count = va_arg(args, unsigned);
  va_end(args);
  assert(fd == 7 && count == expected_count);
  assert(count == tail - head); /* published before entering */
  if (result < 0) {
    errno = -result;
    return -1;
  }
  assert((unsigned)result <= count);
  head += (unsigned)result;
  return result;
}

static void enter(struct ring *r, unsigned count, int accepted, uint64_t timeout) {
  expected_count = count;
  result = accepted;
  assert(ring_pending_submit(r) == count);
  assert(ring_enter(r, 0, timeout) == accepted);
}

int main(void) {
  struct ring r = {.fd = 7, .sq_head = &head, .sq_tail = &tail};
  head = tail = r.sq_pushed = UINT_MAX - 2;
  r.sq_local = head + 5;           /* five new SQEs across wrap */
  enter(&r, 5, 2, 0);
  enter(&r, 3, -EINTR, 1000);      /* an interrupted retry consumes none */
  r.sq_local += 2;                 /* append behind the three still pending */
  enter(&r, 5, 5, 0);
  enter(&r, 0, 0, 1000);           /* fully consumed, pure wait */
  r.sq_local++;
  enter(&r, 1, -EAGAIN, 0);        /* first submit consumes none */
  enter(&r, 1, 1, 0);              /* retry without any new SQEs */
  assert(ring_pending_submit(&r) == 0 && r.sq_retry_enters == 3);
  puts("SQ retry accounting passed");
  return 0;
}
