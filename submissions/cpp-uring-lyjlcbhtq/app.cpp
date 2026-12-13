#include "auth.h"
#include "storage.h"
#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

namespace winnow {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto commit_delay=4ms;
constexpr std::size_t max_queue=192, max_writes=32;

void render(std::string& to,sqlite3_int64 id,View body,View date,View author,sqlite3_int64 likes) {
    to+="{\"id\":";
    number(to,id);
    to+=",\"body\":";
    quote(to,body);
    to+=",\"created_at\":";
    quote(to,date);
    to+=",\"author\":";
    quote(to,author);
    to+=",\"like_count\":";
    number(to,likes);
    to+='}';
}
struct Rows {
    std::string& to;
    std::size_t count=0;
    void append(sqlite3_int64 id,View body,View date,View name,sqlite3_int64 likes) {
        if (count++) to+=',';
        render(to,id,body,date,name,likes);
    }
    static void emit(void* object,sqlite3_int64 id,
                     const unsigned char* body,int nb,const unsigned char* date,int nd,
                     const unsigned char* name,int nn,sqlite3_int64 likes) {
        auto s=[](const unsigned char* p,int n) {
            return View(reinterpret_cast<const char*>(p),std::size_t(n));
        };
        static_cast<Rows*>(object)->append(id,s(body,nb),s(date,nd),s(name,nn),likes);
    }
};

inline Next failure(Exchange& x) {
    return error(x,500,"internal server error");
}
class App final : public Handler {
    Verifier verify;
    Store sql;
    Clock::time_point started=Clock::now(), deadline{};
    std::vector<Exchange*> waiting,ready;
    std::size_t writes=0;
    bool active=false,broken=false;

    Next health(Exchange& x) {
        Run check(sql.health);
        if (check.step()!=SQLITE_ROW || check.integer(0)!=1) {
            Response r(x,503);
            r.bytes+="{\"status\":\"degraded\",\"db\":\"unreachable\",\"error\":\"SELECT 1 failed\"}";
            r.finish();
        } else {
            Response r(x,200);
            r.bytes+="{\"status\":\"ok\",\"db\":\"ok\",\"uptime_s\":";
            number(r.bytes,std::chrono::duration_cast<std::chrono::seconds>(Clock::now()-started).count());
            r.bytes+='}';
            r.finish();
        }
        return Next::reply;
    }

    bool fast_read(Rows& rows,std::int64_t id) {
        if (!sql.plan) return false;
        // Never keep a cursor or read snapshot across HTTP reads. Within a
        // batch, BEGIN IMMEDIATE already holds the required transaction.
        if (active)
            return winnow_read(sql.plan.get(),id,&rows,Rows::emit)==SQLITE_OK;
        Run gate(sql.gate);
        return gate.step()==SQLITE_ROW &&
               winnow_read(sql.plan.get(),id,&rows,Rows::emit)==SQLITE_OK;
    }
    bool fallback_read(Rows& rows,std::int64_t id) {
        Run query(id ? sql.one : sql.feed);
        if (id && !query.bind(1,id)) return false;
        int rc;
        while ((rc=query.step())==SQLITE_ROW)
            rows.append(query.integer(0),query.str(1),query.str(2),query.str(3),query.integer(4));
        return rc==SQLITE_DONE;
    }
    Next read(Exchange& x,std::int64_t id) {
        Response r(x,200);
        if (!id && r.bytes.capacity()<4096) r.bytes.reserve(4096);
        r.bytes+=id ? "{\"post\":" : "{\"posts\":[";
        auto mark=r.bytes.size();
        Rows rows{r.bytes};
        bool fast=fast_read(rows,id);
#if defined(WINNOW_DIAGNOSTICS)
        std::fprintf(stderr,"read=%s %s\n",id ? "one" : "feed",fast ? "cursor" : "sql");
#endif
        if (!fast) {
            r.bytes.resize(mark);
            rows.count=0;
            if (!fallback_read(rows,id)) return failure(x);
        }
        if (id && !rows.count) return error(x,404,"post not found");
        r.bytes+=id ? "}" : "]}";
        r.finish();
        return Next::reply;
    }

    bool begin() {
        if (!active) {
            if (Run(sql.begin).step()!=SQLITE_DONE) return false;
            deadline=Clock::now()+commit_delay;
            active=true;
        }
        ++writes;
        return true;
    }
    Next create(Exchange& x,View input,const Identity& user) {
        Json data(input);
        if (!data.root()) return error(x,400,"malformed JSON body");
        auto [body,length]=trimmed(text_of(yyjson_obj_get(data.root(),"body")));
        if (!length) return error(x,400,"body is required");
        if (length>500) return error(x,400,"body must be at most 500 characters");
        if (!begin()) return failure(x);
        Run insert(sql.post);
        if (!insert.bind(1,user.user) || !insert.bind(2,body) || insert.step()!=SQLITE_ROW)
            return failure(x);
        Response r(x,201);
        r.bytes+="{\"post\":";
        render(r.bytes,insert.integer(0),body,insert.str(1),user.name,0);
        if (insert.step()!=SQLITE_DONE) return failure(x);
        r.bytes+='}';
        r.finish();
        return Next::reply;
    }
    Next like(Exchange& x,std::int64_t id,const Identity& user) {
        if (!begin()) return failure(x);
        Run insert(sql.like);
        if (!insert.bind(1,user.user) || !insert.bind(2,id) || insert.step()!=SQLITE_DONE)
            return failure(x);
        bool repeated=sqlite3_changes(sql.db)==0;
        if (repeated) {
            Run query(sql.exists);
            if (!query.bind(1,id)) return failure(x);
            int rc=query.step();
            if (rc==SQLITE_DONE) return error(x,404,"post not found");
            if (rc!=SQLITE_ROW) return failure(x);
        }
        Response r(x,repeated ? 200 : 201);
        r.bytes+="{\"liked\":true,\"already_liked\":";
        r.bytes+=repeated ? "true" : "false";
        r.bytes+=",\"post_id\":";
        number(r.bytes,id);
        r.bytes+='}';
        r.finish();
        return Next::reply;
    }

    Next route(Exchange& x,const Request& r) {
        View path=r.path;
        constexpr View prefix="/posts/",suffix="/like";
        std::int64_t id=0;
        if (r.method=="GET") {
            if (path=="/health") return health(x);
            if (path=="/feed") return read(x,0);
            if (path.starts_with(prefix)) {
                View arg=path.substr(prefix.size());
                if (!arg.empty() && arg.find('/')==View::npos) {
                    if (!positive(arg,id)) return error(x,400,"invalid post id");
                    return read(x,id);
                }
            }
        } else if (r.method=="POST") {
            bool post=path=="/posts";
            View arg;
            if (!post) {
                if (!path.starts_with(prefix) || !path.ends_with(suffix) ||
                    path.size()<=prefix.size()+suffix.size())
                    return error(x,404,"not found");
                arg=path.substr(prefix.size(),path.size()-prefix.size()-suffix.size());
                if (arg.find('/')!=View::npos) return error(x,404,"not found");
            }
            Identity user;
            switch (verify.check(r.bearer,user)) {
                case Auth::missing: return error(x,401,"missing bearer token");
                case Auth::bad: return error(x,401,"invalid or expired token");
                case Auth::payload: return error(x,401,"invalid token payload");
                case Auth::valid: break;
            }
            if (post) return create(x,r.body,user);
            if (!positive(arg,id)) return error(x,400,"invalid post id");
            return like(x,id,user);
        }
        return error(x,404,"not found");
    }
public:
    App(const char* path,const char* secret) : verify(secret),sql(path) {
        waiting.reserve(max_queue*2);
        ready.reserve(max_queue*2);
        std::fprintf(stderr,"Winnow: SQLite %s, WAL/NORMAL, %s\n",
            sqlite3_libversion(),sql.plan ? "cursor + SQL fallback" : "prepared SQL");
    }
    Next serve(Exchange& x) override {
        Request req;
        auto frame=decode(x.input,req);
        if (frame==Frame::more) {
            if (!req.expect || x.sent_continue) return Next::read;
            x.sent_continue=true;
            x.output="HTTP/1.1 100 Continue\r\n\r\n";
            return Next::reply;
        }
        x.sent_continue=false;
        if (frame!=Frame::complete) {
            x.close=true;
            if (frame==Frame::too_large) return error(x,413,"request too large");
            if (frame==Frame::expectation) return error(x,417,"expectation failed");
            return error(x,400,"bad request");
        }
        x.close=req.close;
        auto result=broken ? failure(x) : route(x,req);
        x.input.erase(0,req.consumed);
        if (!active) return result;
        // This includes reads which could have observed earlier writes.
        // A SQLite error can roll back a transaction automatically.
        if (sqlite3_get_autocommit(sql.db)) broken=true;
        waiting.push_back(&x);
        return Next::pending;
    }
    std::span<Exchange*> pump(bool force=false) override {
        if (!active || (!force && timeout_ms()>0)) return {};
        bool ok=!broken && Run(sql.commit).step()==SQLITE_DONE;
        if (!ok) {
            if (!sqlite3_get_autocommit(sql.db) && Run(sql.rollback).step()!=SQLITE_DONE)
                throw SqlError(sql.db);
            for (auto* x:waiting) failure(*x);
        }
        active=broken=false;
        writes=0;
        ready.clear();
        ready.swap(waiting);
        return ready;
    }
    int timeout_ms() const override {
        if (!active) return -1;
        if (writes>=max_writes || waiting.size()>=max_queue || broken) return 0;
        auto now=Clock::now();
        if (now>=deadline) return 0;
        return int(std::chrono::ceil<std::chrono::milliseconds>(deadline-now).count());
    }
};
} // namespace

std::unique_ptr<Handler> make_handler(const char* path,const char* secret) {
    return std::make_unique<App>(path,secret);
}
} // namespace winnow
