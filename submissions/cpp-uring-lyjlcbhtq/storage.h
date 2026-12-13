#pragma once
#include "read_api.h"
#include "wire.h"
#include <atomic>
#include <memory>
#include <stdexcept>
#include <thread>

namespace winnow {
struct SqlError : std::runtime_error {
    explicit SqlError(sqlite3* db) : std::runtime_error(db ? sqlite3_errmsg(db) : "open failed") {}
};

struct Statement {
    sqlite3_stmt* raw=nullptr;
    Statement(sqlite3* db,const char* sql) {
        if (sqlite3_prepare_v3(db,sql,-1,SQLITE_PREPARE_PERSISTENT,&raw,nullptr)!=SQLITE_OK)
            throw SqlError(db);
    }
    Statement(const Statement&)=delete;
    Statement& operator=(const Statement&)=delete;
    ~Statement() { sqlite3_finalize(raw); }
};

// Bound strings are borrowed only within Run, never beyond a request.
struct Run {
    sqlite3_stmt* p;
    explicit Run(Statement& s) : p(s.raw) {}
    Run(const Run&)=delete;
    Run& operator=(const Run&)=delete;
    ~Run() {
        sqlite3_reset(p);
        sqlite3_clear_bindings(p);
    }
    bool bind(int pos,std::int64_t value) {
        return sqlite3_bind_int64(p,pos,value)==SQLITE_OK;
    }
    bool bind(int pos,View value) {
        return sqlite3_bind_text(p,pos,value.data(),int(value.size()),SQLITE_STATIC)==SQLITE_OK;
    }
    int step() { return sqlite3_step(p); }
    sqlite3_int64 integer(int i) const { return sqlite3_column_int64(p,i); }
    View str(int i) const {
        auto v=sqlite3_column_text(p,i);
        return v ? View(reinterpret_cast<const char*>(v),std::size_t(sqlite3_column_bytes(p,i))) : View{};
    }
};

class Connection {
    struct Close { void operator()(sqlite3* db) const { sqlite3_close_v2(db); } };
    std::unique_ptr<sqlite3,Close> handle;
public:
    explicit Connection(const char* path, bool writer=true) {
        sqlite3* db=nullptr;
        int rc=sqlite3_open_v2(path,&db,SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX,nullptr);
        handle.reset(db);
        if (rc!=SQLITE_OK) throw SqlError(db);
        sqlite3_busy_timeout(db,100);
        {
            Statement mode(db,"PRAGMA journal_mode=WAL");
            Run read(mode);
            if (read.step()!=SQLITE_ROW || !matches(read.str(0),"wal")) throw SqlError(db);
        }
        if (sqlite3_exec(db,"PRAGMA synchronous=NORMAL;PRAGMA foreign_keys=ON;",
                         nullptr,nullptr,nullptr)!=SQLITE_OK)
            throw SqlError(db);
        if (writer && sqlite3_exec(db,
                "PRAGMA cache_size=-106496;PRAGMA mmap_size=268435456;",
                nullptr,nullptr,nullptr)!=SQLITE_OK)
            throw SqlError(db);
    }
    operator sqlite3*() const { return handle.get(); }
};

// Keep checkpoint I/O out of the event loop. The second connection only
// runs PASSIVE checkpoints. It never executes a request or sees its rows.
class Checkpointer {
    Connection worker;
    sqlite3* owner;
    int signaled_at=0;
    std::atomic<bool> requested{false},quitting{false};
    std::thread thread;

    void wake() {
        requested.store(true);
        requested.notify_one();
    }
    static int log(void* obj,sqlite3*,const char*,int pages) {
        auto& self=*static_cast<Checkpointer*>(obj);
        if (pages<self.signaled_at) self.signaled_at=0;
        if (pages-self.signaled_at>=4096) {
            self.signaled_at=pages;
            self.wake();
        }
        return SQLITE_OK;
    }
    void run() {
        for (;;) {
            requested.wait(false);
            requested.store(false);
            if (quitting.load()) return;
            sqlite3_wal_checkpoint_v2(worker,"main",SQLITE_CHECKPOINT_PASSIVE,nullptr,nullptr);
        }
    }
public:
    Checkpointer(sqlite3* db,const char* path)
        : worker(path,false),owner(db),thread(&Checkpointer::run,this) {
        sqlite3_wal_hook(owner,log,this);
    }
    ~Checkpointer() {
        sqlite3_wal_hook(owner,nullptr,nullptr);
        quitting.store(true);
        wake();
        thread.join();
    }
};

constexpr char by_time[]=
    "SELECT p.id,p.body,p.created_at,u.username,"
    "(SELECT count(*) FROM likes l WHERE l.post_id=p.id)"
    " FROM posts p JOIN users u ON u.id=p.user_id"
    " ORDER BY p.created_at DESC,p.id DESC LIMIT 20";
constexpr char by_id[]=
    "SELECT p.id,p.body,p.created_at,u.username,"
    "(SELECT count(*) FROM likes l WHERE l.post_id=p.id)"
    " FROM posts p JOIN users u ON u.id=p.user_id WHERE p.id=?1";

struct Store {
    Connection db;
    Checkpointer checkpoints;
    Statement health,gate,feed,one,post,like,exists,begin,commit,rollback;
    std::unique_ptr<WinnowPlan,decltype(&winnow_free)> plan;
    explicit Store(const char* path)
        : db(path),checkpoints(db,path),
          health(db,"SELECT 1"),
          gate(db,"SELECT 1 FROM posts LIMIT 1"),
          feed(db,by_time),one(db,by_id),
          post(db,"INSERT INTO posts(user_id,body) VALUES(?1,?2) RETURNING id,created_at"),
          like(db,"INSERT INTO likes(user_id,post_id) SELECT ?1,?2"
                  " WHERE EXISTS(SELECT 1 FROM posts WHERE id=?2)"
                  " ON CONFLICT(user_id,post_id) DO NOTHING"),
          exists(db,"SELECT 1 FROM posts WHERE id=?1"),
          begin(db,"BEGIN IMMEDIATE"),commit(db,"COMMIT"),rollback(db,"ROLLBACK"),
#if defined(WINNOW_PORTABLE_SQL)
          plan(nullptr,winnow_free) {}
#else
          plan(winnow_plan(db),winnow_free) {}
#endif
};
} // namespace winnow
