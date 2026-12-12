#define main challenge_server_main
#include "../src/server.c"
#undef main
#undef NDEBUG
#include <assert.h>

int main(void) {
  char path[]="/tmp/wal-reclaim-XXXXXX";
  int fd=mkstemp(path); assert(fd>=0); unlink(path);
  assert(ftruncate(fd,1<<20)==0);
  unsigned char salt[8]={1,2,3,4,5,6,7,8};
  assert(pwrite(fd,salt,8,16)==8);
  struct ck_thread t={0}; t.wal_fd=fd;
  wal_reclaim(&t,200,100);
  assert(t.wal_evicted==((32+100LL*4120)&~4095LL));
  uint64_t calls=atomic_load(&wal_reclaim_calls);
  wal_reclaim(&t,200,100); assert(atomic_load(&wal_reclaim_calls)==calls);
  wal_reclaim(&t,200,140); assert(t.wal_evicted==((32+140LL*4120)&~4095LL));
  salt[0]++; assert(pwrite(fd,salt,8,16)==8);
  wal_reclaim(&t,200,10); /* new salt resets despite same log size */
  assert(t.wal_evicted==((32+10LL*4120)&~4095LL));
  calls=atomic_load(&wal_reclaim_calls); wal_reclaim_on=0;
  wal_reclaim(&t,200,150); assert(atomic_load(&wal_reclaim_calls)==calls);
  wal_reclaim_on=1;
  wal_reclaim(&t,10,11); assert(atomic_load(&wal_reclaim_calls)==calls);
  close(fd);
  puts("WAL reclaim: complete-page boundaries, monotonic prefix, salt restart and control passed");
  return 0;
}
