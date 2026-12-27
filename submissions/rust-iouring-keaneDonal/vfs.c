/* A non-default Unix VFS for the two private connections. All bytes, locks,
 * shared memory, syncs and recovery still go through SQLite's Unix methods.
 * A short write is returned to SQLite, never retried as a successful commit. */
#define TD_STRIDE (4096 + 24)
#define TD_CAPACITY (30 * TD_STRIDE)

typedef struct TdSpan { i64 lo, hi; } TdSpan;
typedef struct TdFile {
  sqlite3_file file;
  sqlite3_file *inner;
  int fd, copying;
  TdSpan active, recent, older;
  unsigned char *buf;
  int used, last;
  i64 start;
} TdFile;

static sqlite3_vfs td_vfs, *td_base;
static const sqlite3_io_methods td_methods;
static _Thread_local unsigned long long td_counts[6];
static _Thread_local void (*td_kick)(void *);
static _Thread_local void *td_arg;
static _Thread_local int td_committing;
static _Thread_local TdFile *td_pending;

void td_io_counts(unsigned long long *out){
  memcpy(out,td_counts,sizeof(td_counts));
  memset(td_counts,0,sizeof(td_counts));
}
void td_io_kick(void (*fn)(void *),void *arg){
  td_kick=fn;
  td_arg=arg;
}
void td_commit_begin(void){
  if(td_pending || td_committing) abort();
  td_committing=1;
}
void td_commit_end(void){
  /* A different WAL layout must never cause us to acknowledge unwritten data. */
  if(td_pending || !td_committing) abort();
  td_committing=0;
}

static int td_flush(TdFile *f){
  if(!f->used) return SQLITE_OK;
  int n=f->used;
  f->used=f->last=0;
  td_pending=0;
  td_counts[1]++;
  return f->inner->pMethods->xWrite(f->inner,f->buf,n,f->start);
}

/* Only collect adjacent 4 KiB frames while the sole writer is in COMMIT.
 * The database-size word in the final header is nonzero. Its page write
 * drains the whole batch before the WAL index can publish the commit.
 * Spills, WAL initialization, split pages and in-place rewrites pass through. */
static int td_wal_write(TdFile *f,const void *p,int n,i64 off){
  int rc;
  if(f->used && (off!=f->start+f->used || n>TD_CAPACITY-f->used)){
    if((rc=td_flush(f))!=SQLITE_OK) return rc;
  }
  if(td_committing && off>=32 && n==24 && (off-32)%TD_STRIDE==0
     && f->used%TD_STRIDE==0 && (!td_pending || td_pending==f)){
    const u8 *h=p;
    if(!f->used) f->start=off;
    td_pending=f;
    f->last=(h[4]|h[5]|h[6]|h[7])!=0;
    memcpy(f->buf+f->used,p,24);
    f->used+=24;
    return SQLITE_OK;
  }
  if(f->used%TD_STRIDE==24 && n==4096){
    memcpy(f->buf+f->used,p,4096);
    f->used+=4096;
    td_counts[0]++;
    return f->last || f->used==TD_CAPACITY ? td_flush(f) : SQLITE_OK;
  }
  if((rc=td_flush(f))!=SQLITE_OK) return rc;
  return f->inner->pMethods->xWrite(f->inner,p,n,off);
}

/* Pipelined checkpoint hints. Never defer a main database write. The
 * CKPT_DONE return value is ignored by SQLite, so it cannot flush data.
 * Only advise completed older ranges. Leave the last two ranges cached. */
static int td_hint(TdFile *f,TdSpan s,unsigned flags){
  if(f->fd<0 || s.hi<=s.lo) return SQLITE_OK;
  if(sync_file_range(f->fd,s.lo,s.hi-s.lo,flags)==0) return SQLITE_OK;
  if(errno==ENOSPC || errno==EDQUOT) return SQLITE_FULL;
  if(errno==EINVAL || errno==ENOSYS || errno==EOPNOTSUPP || errno==EPERM){
    f->fd=-1;
    return SQLITE_OK;
  }
  return SQLITE_IOERR_FSYNC;
}
static int td_roll(TdFile *f){
  if(td_kick) td_kick(td_arg);
  int rc=td_hint(f,f->active,SYNC_FILE_RANGE_WRITE);
  if(rc) return rc;
  if(f->older.hi && f->fd>=0){
    rc=td_hint(f,f->older,SYNC_FILE_RANGE_WAIT_BEFORE);
    if(rc) return rc;
    if(f->fd>=0 && posix_fadvise(f->fd,f->older.lo,f->older.hi-f->older.lo,
                                 POSIX_FADV_DONTNEED)==0) td_counts[5]++;
  }
  td_counts[4]++;
  f->older=f->recent;
  f->recent=f->active;
  f->active=(TdSpan){0};
  return SQLITE_OK;
}

#define TD_INNER TdFile *f=(TdFile*)file; sqlite3_file *raw=f->inner
#define TD_BARRIER do { int rc_=td_flush(f); if(rc_) return rc_; } while(0)
static int td_write(sqlite3_file *file,const void *p,int n,i64 off){
  TD_INNER;
  if(f->buf) return td_wal_write(f,p,n,off);
  int rc=raw->pMethods->xWrite(raw,p,n,off);
  if(rc || !f->copying) return rc;
  td_counts[2]++;
  td_counts[3]++;
  if(f->active.hi && (off<f->active.hi || off-f->active.hi>(2<<20))){
    if((rc=td_roll(f))!=SQLITE_OK) return rc;
  }
  if(!f->active.hi) f->active.lo=off;
  f->active.hi=off+n;
  return f->active.hi-f->active.lo >= (1<<20) ? td_roll(f) : SQLITE_OK;
}
static int td_control(sqlite3_file *file,int op,void *arg){
  TD_INNER; TD_BARRIER;
  if(op==SQLITE_FCNTL_CKPT_START){
    f->active=f->recent=f->older=(TdSpan){0};
    f->copying=1;
  }
  if(op==SQLITE_FCNTL_CKPT_DONE) f->copying=0;
  return raw->pMethods->xFileControl(raw,op,arg);
}
static int td_close(sqlite3_file *file){
  TD_INNER;
  int rc=td_flush(f);
  int closed=raw->pMethods->xClose(raw);
  sqlite3_free(f->buf);
  file->pMethods=0;
  return rc ? rc : closed;
}
static int td_read(sqlite3_file *file,void *p,int n,i64 off){
  TD_INNER; TD_BARRIER; return raw->pMethods->xRead(raw,p,n,off);
}
static int td_sync(sqlite3_file *file,int flags){
  TD_INNER; TD_BARRIER; return raw->pMethods->xSync(raw,flags);
}
static int td_truncate(sqlite3_file *file,i64 n){
  TD_INNER; TD_BARRIER; return raw->pMethods->xTruncate(raw,n);
}
static int td_size(sqlite3_file *file,i64 *n){
  TD_INNER; TD_BARRIER; return raw->pMethods->xFileSize(raw,n);
}
static int td_lock(sqlite3_file *file,int n){
  TD_INNER; TD_BARRIER; return raw->pMethods->xLock(raw,n);
}
static int td_unlock(sqlite3_file *file,int n){
  TD_INNER; TD_BARRIER; return raw->pMethods->xUnlock(raw,n);
}
static int td_reserved(sqlite3_file *file,int *p){
  TD_INNER; return raw->pMethods->xCheckReservedLock(raw,p);
}
static int td_sector(sqlite3_file *file){
  TD_INNER; return raw->pMethods->xSectorSize(raw);
}
static int td_device(sqlite3_file *file){
  TD_INNER; return raw->pMethods->xDeviceCharacteristics(raw);
}
static int td_map(sqlite3_file *file,int i,int n,int ext,void volatile **pp){
  TD_INNER; return raw->pMethods->xShmMap(raw,i,n,ext,pp);
}
static int td_shm_lock(sqlite3_file *file,int i,int n,int flags){
  TD_INNER; return raw->pMethods->xShmLock(raw,i,n,flags);
}
static void td_barrier(sqlite3_file *file){
  TD_INNER; raw->pMethods->xShmBarrier(raw);
}
static int td_unmap(sqlite3_file *file,int del){
  TD_INNER; return raw->pMethods->xShmUnmap(raw,del);
}
static int td_fetch_page(sqlite3_file *file,i64 off,int n,void **p){
  TD_INNER; TD_BARRIER; return raw->pMethods->xFetch(raw,off,n,p);
}
static int td_unfetch(sqlite3_file *file,i64 off,void *p){
  TD_INNER; return raw->pMethods->xUnfetch(raw,off,p);
}
static const sqlite3_io_methods td_methods={
  3,td_close,td_read,td_write,td_truncate,td_sync,td_size,td_lock,td_unlock,
  td_reserved,td_control,td_sector,td_device,td_map,td_shm_lock,td_barrier,
  td_unmap,td_fetch_page,td_unfetch
};
/* WAL locks and shared memory are handled on the main file. SQLite opens
 * the WAL itself with nolockIoMethods and no xShmMap. Do not advertise
 * extra methods on the wrapper for that handle. */
static const sqlite3_io_methods td_wal_methods={
  1,td_close,td_read,td_write,td_truncate,td_sync,td_size,td_lock,td_unlock,
  td_reserved,td_control,td_sector,td_device
};
#undef TD_INNER
#undef TD_BARRIER

static int td_open(sqlite3_vfs *v,const char *name,sqlite3_file *file,int flags,int *out){
  (void)v;
  if(!(flags&(SQLITE_OPEN_WAL|SQLITE_OPEN_MAIN_DB)))
    return td_base->xOpen(td_base,name,file,flags,out);
  TdFile *f=(TdFile*)file;
  memset(f,0,sizeof(*f));
  f->inner=(sqlite3_file*)(f+1);
  int rc=td_base->xOpen(td_base,name,f->inner,flags,out);
  if(rc!=SQLITE_OK){
    if(f->inner->pMethods) f->inner->pMethods->xClose(f->inner);
    return rc;
  }
  /* Pinned Linux Unix VFS only. Borrow its descriptor for advisory calls.
   * Opening and closing a second main-db fd can lose process-wide locks. */
  int wal=(flags & SQLITE_OPEN_WAL)!=0;
  if(f->inner->pMethods!=(wal ? &nolockIoMethods : &posixIoMethods)){
    f->inner->pMethods->xClose(f->inner);
    return SQLITE_CANTOPEN;
  }
  f->fd=wal ? -1 : ((unixFile*)f->inner)->h;
  if(wal){
    f->buf=sqlite3_malloc(TD_CAPACITY);
    if(!f->buf){
      f->inner->pMethods->xClose(f->inner);
      return SQLITE_NOMEM;
    }
  }
  file->pMethods=wal ? &td_wal_methods : &td_methods;
  return SQLITE_OK;
}
int td_vfs_install(void){
  td_base=sqlite3_vfs_find("unix");
  if(!td_base) return SQLITE_ERROR;
  td_vfs=*td_base;
  td_vfs.zName="td-stock";
  td_vfs.pNext=0;
  td_vfs.szOsFile+=sizeof(TdFile);
  td_vfs.xOpen=td_open;
  return sqlite3_vfs_register(&td_vfs,0);
}
int td_io_start(sqlite3 *db,int release){
  sqlite3_file *file=0;
  if(sqlite3_file_control(db,"main",SQLITE_FCNTL_FILE_POINTER,&file)!=SQLITE_OK
     || !file || file->pMethods!=&td_methods) return 0;
  TdFile *f=(TdFile*)file;
  if(release && f->fd>=0) (void)posix_fadvise(f->fd,0,0,POSIX_FADV_DONTNEED);
  return 1;
}
