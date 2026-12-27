/* Build-time training for the stock storage object. No server, sockets,
 * real seed, secrets or production database. Only the scratch DB in argv[1].
 * The checkpoint connection runs between commits for deterministic counts. */
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "workload.h"

typedef struct TdScan TdScan;
extern TdScan *td_batch_open(sqlite3 *);
extern int td_batch_json(TdScan *,int,sqlite3_int64,unsigned char *,unsigned int);
extern void td_batch_close(TdScan *);
extern int td_vfs_install(void);
extern int td_io_start(sqlite3 *,int);
extern void td_io_counts(unsigned long long *);
extern void td_commit_begin(void);
extern void td_commit_end(void);
extern void __gcov_reset(void);

static sqlite3 *db, *worker;
static int reads, writes, checkpoints, log_frames;
static unsigned long long bytes;
static void check(int rc) {
    if(rc!=SQLITE_OK){
        fprintf(stderr,"storage training failed (%d): %s\n",rc,sqlite3_errstr(rc));
        exit(1);
    }
}
#define REQUIRE(expr) do { if(!(expr)){ \
    fprintf(stderr,"training check failed at %d: %s\n",__LINE__,#expr); exit(2); \
} } while(0)
static sqlite3 *open_db(const char *path){
    sqlite3 *c=NULL;
    check(sqlite3_open_v2(path,&c,SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE|
                          SQLITE_OPEN_NOMUTEX,"td-stock"));
    REQUIRE(td_io_start(c,0)==1);
    check(sqlite3_exec(c,"PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
                         "PRAGMA mmap_size=0; PRAGMA wal_autocheckpoint=0;",0,0,0));
    return c;
}
static void sql(const char *s){ check(sqlite3_exec(db,s,0,0,0)); }
static sqlite3_stmt *prepare(const char *s){
    sqlite3_stmt *stmt=NULL;
    check(sqlite3_prepare_v2(db,s,-1,&stmt,NULL));
    return stmt;
}
static void run(sqlite3_stmt *stmt){
    REQUIRE(sqlite3_step(stmt)==SQLITE_DONE);
    check(sqlite3_reset(stmt));
}
static void seed(const char *path){
    db=open_db(path);
    sql(schema);
    sql("PRAGMA foreign_keys=ON; BEGIN;"
        "WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<50000)"
        " INSERT INTO users SELECT i,printf('sample_%05d',i),'2024-01-01T00:00:00.000Z' FROM n;"
        "WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<120000)"
        " INSERT INTO posts SELECT i,1+(i*739)%50000,printf('a note about %d with some more text to make a varied length body %d',i,i%37),"
        " '2024-06-01T00:00:00.000Z' FROM n;"
        "INSERT INTO likes SELECT user_id,id,'2024-06-02T00:00:00.000Z' FROM posts WHERE id<=115000;"
        "COMMIT; ANALYZE; PRAGMA wal_checkpoint(TRUNCATE);");
    check(sqlite3_close(db));
    db=NULL;
}
static int wal_hook(void *p,sqlite3 *c,const char *name,int frames){
    (void)p;(void)c;(void)name;
    log_frames=frames;
    return SQLITE_OK;
}
static void checkpoint(void){
    int frames=-1, copied=-1;
    check(sqlite3_wal_checkpoint_v2(worker,"main",SQLITE_CHECKPOINT_PASSIVE,&frames,&copied));
    REQUIRE(frames>0 && copied==frames);
    log_frames=0;
    checkpoints++;
}
static void read_group(sqlite3_stmt *begin,sqlite3_stmt *guard,sqlite3_stmt *end,
                       int top,int count,int k){
    unsigned char out[5120];
    run(begin);
    REQUIRE(sqlite3_step(guard)==SQLITE_ROW);
    check(sqlite3_reset(guard));
    TdScan *scan=td_batch_open(db);
    REQUIRE(scan!=NULL);
    for(int j=0;j<count;j++){
        int id=top-800-(k*349+j*71)%1500;
        int n=td_batch_json(scan,1,0,out,sizeof out);
        REQUIRE(n>0 && n<=(int)sizeof out);
        bytes+=n;
        n=td_batch_json(scan,0,id,out,384);
        REQUIRE(n>0 && n<=384);
        bytes+=n;
        reads+=2;
    }
    td_batch_close(scan);
    run(end);
}
static void fallback(sqlite3_stmt *stmt,int count){
    int rc,n=0;
    while((rc=sqlite3_step(stmt))==SQLITE_ROW){
        REQUIRE(sqlite3_column_int64(stmt,0)>0);
        for(int i=1;i<=3;i++) REQUIRE(sqlite3_column_text(stmt,i)!=NULL);
        REQUIRE(sqlite3_column_int64(stmt,4)>=0);
        n++;
    }
    REQUIRE(rc==SQLITE_DONE && n==count);
    check(sqlite3_reset(stmt));
}
int main(int argc,char **argv){
    REQUIRE(argc==2);
    check(td_vfs_install());
    seed(argv[1]);
    db=open_db(argv[1]);
    sql("PRAGMA foreign_keys=ON; PRAGMA cache_size=-61440;"
        "SELECT total(user_id+post_id) FROM likes INDEXED BY sqlite_autoindex_likes_1;"
        "SELECT count(user_id) FROM posts INDEXED BY posts_user_id_idx;"
        "SELECT total(length(created_at)) FROM users NOT INDEXED;"
        "SELECT total(length(body)) FROM (SELECT body FROM posts ORDER BY created_at DESC,id DESC LIMIT 200);");
    worker=open_db(argv[1]);
    check(sqlite3_exec(worker,"PRAGMA cache_size=16; SELECT count(*) FROM sqlite_schema",0,0,0));
    sqlite3_wal_hook(db,wal_hook,NULL);
    unsigned long long io[6];
    td_io_counts(io);
    /* Seed population and warmup should not choose the hot code layout. */
    __gcov_reset();
    sqlite3_stmt *begin=prepare("BEGIN DEFERRED"), *end=prepare("COMMIT");
    sqlite3_stmt *guard=prepare("SELECT 1 FROM main.sqlite_schema LIMIT 1");
    sqlite3_stmt *post=prepare("INSERT INTO posts(user_id,body,created_at) VALUES(?1,?2,?3)");
    sqlite3_stmt *like=prepare("INSERT INTO likes(user_id,post_id,created_at) VALUES(?1,?2,?3)"
                               " ON CONFLICT(user_id,post_id) DO NOTHING");
    sqlite3_stmt *stamp=prepare("SELECT strftime('%Y-%m-%dT%H:%M:%fZ','now')");
    sqlite3_stmt *ordered=prepare(feed_sql), *tail=prepare(tail_sql), *item=prepare(item_sql);
    int top=120000;
    for(int i=0;i<512;i++){
        /* A few short passes mixed with bounded full ones. Each cycle
         * performs 200 read pairs, 30 likes and four new posts. */
        static const int groups[]={4,32,72,92};
        for(int g=0;g<4;g++) read_group(begin,guard,end,top,groups[g],4*i+g);
        if(i%32==0){
            fallback(ordered,20);
            fallback(tail,20);
            check(sqlite3_bind_int(item,1,top-1200));
            fallback(item,1);
        }
        sql("BEGIN IMMEDIATE");
        REQUIRE(sqlite3_step(stamp)==SQLITE_ROW);
        const unsigned char *ts=sqlite3_column_text(stamp,0);
        REQUIRE(ts && sqlite3_column_bytes(stamp,0)==24);
        check(sqlite3_bind_text(post,3,(const char*)ts,24,SQLITE_TRANSIENT));
        check(sqlite3_bind_text(like,3,(const char*)ts,24,SQLITE_TRANSIENT));
        for(int j=0;j<34;j++){
            sqlite3_stmt *st=(j<30)?like:post;
            check(sqlite3_bind_int(st,1,1+(i*673+j*307)%20000));
            if(j<30){
                check(sqlite3_bind_int(st,2,top-1900-(i*137+j*71)%2600));
            }else{
                char text[112];
                int n=snprintf(text,sizeof text,"A post from a sample writer at %s with sequence number %d",ts,++top);
                REQUIRE(n>0 && n<(int)sizeof text);
                check(sqlite3_bind_text(st,2,text,n,SQLITE_TRANSIENT));
            }
            run(st);
            writes++;
        }
        check(sqlite3_reset(stamp));
        td_commit_begin();
        int rc=sqlite3_exec(db,"COMMIT",0,0,0);
        td_commit_end();
        check(rc);
        if(log_frames>=12000) checkpoint();
    }
    if(log_frames) checkpoint();
    td_io_counts(io);
    REQUIRE(reads==204800 && writes==17408 && bytes>0);
    REQUIRE(checkpoints>1 && io[0]>io[1] && io[1]>0 && io[2]>0);
    fprintf(stderr,"PGO reads=%d writes=%d frames=%llu WAL_writes=%llu checkpoints=%d db_pages=%llu\n",
            reads,writes,io[0],io[1],checkpoints,io[2]);
    sqlite3_stmt *all[]={begin,end,guard,post,like,stamp,ordered,tail,item};
    for(size_t i=0;i<sizeof(all)/sizeof(*all);i++) check(sqlite3_finalize(all[i]));
    check(sqlite3_close(worker));
    check(sqlite3_close(db));
    return 0;
}
