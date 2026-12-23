/* Fault/order tests for the checkpoint VFS; no live database is opened. */
#define main challenge_server_main
#include "../src/server.c"
#undef main
#undef NDEBUG
#include <assert.h>

static unsigned char disk[1 << 20];
static int nwrites, nsyncs, fail_write;
static int fake_write(sqlite3_file *f, const void *p, int n, sqlite3_int64 off) {
  (void)f;
  if (fail_write) return SQLITE_IOERR_WRITE;
  assert(off >= 0 && off + n <= sizeof disk);
  memcpy(disk + off, p, (size_t)n); nwrites++;
  return SQLITE_OK;
}
static int fake_read(sqlite3_file *f, void *p, int n, sqlite3_int64 off) {
  (void)f; memcpy(p, disk + off, (size_t)n); return SQLITE_OK;
}
static int fake_sync(sqlite3_file *f, int flags) { (void)f; (void)flags; nsyncs++; return SQLITE_OK; }
static int fake_control(sqlite3_file *f, int op, void *arg) { (void)f; (void)op; (void)arg; return SQLITE_OK; }
static const sqlite3_io_methods fake_methods = {.iVersion=3,.xWrite=fake_write,.xRead=fake_read,.xSync=fake_sync,.xFileControl=fake_control};

int main(void) {
  sqlite3_file real = {.pMethods=&fake_methods};
  struct wfile f = {0};
  f.real = &real; f.is_main = 1; f.base.pMethods = &wf_methods;
  CS.active = 1; CS.fd = -1;
  unsigned char page[4096], out[4096]; memset(page, 0x5a, sizeof page);
  for (int i=0;i<31;i++) assert(wf_write(&f.base,page,sizeof page,(sqlite3_int64)i*4096)==SQLITE_OK);
  assert(nwrites==1 && f.len==0); /* 31 contiguous pages -> one 124 KiB write */
  assert(wf_write(&f.base,page,sizeof page,31*4096)==SQLITE_OK && f.len==4096);
  assert(wf_read(&f.base,out,sizeof out,31*4096)==SQLITE_OK && !memcmp(page,out,sizeof page));
  assert(nwrites==2 && f.len==0); /* read flushes first */
  assert(wf_write(&f.base,page,sizeof page,32*4096)==SQLITE_OK);
  assert(wf_sync(&f.base,0)==SQLITE_OK && nsyncs==1 && f.len==0);
  fail_write=1;
  assert(wf_write(&f.base,page,sizeof page,33*4096)==SQLITE_OK);
  assert(wf_sync(&f.base,0)==SQLITE_IOERR_WRITE && nsyncs==1);
  assert(wf_write(&f.base,page,sizeof page,34*4096)==SQLITE_IOERR_WRITE);
  fail_write=0; f.ck_error=0; /* next checkpoint can retry */
  assert(wf_write(&f.base,page,sizeof page,33*4096)==SQLITE_OK);
  assert(wf_file_control(&f.base,SQLITE_FCNTL_CKPT_DONE,NULL)==SQLITE_OK && f.len==0);
  checkpoint_stream=0; nwrites=0;
  assert(wf_write(&f.base,page,sizeof page,0)==SQLITE_OK && nwrites==1 && f.len==0);
  sqlite3_free(f.buf);
  puts("checkpoint VFS: coalescing, read/sync/done flush, IO-error propagation, retry and control passed");
  return 0;
}
