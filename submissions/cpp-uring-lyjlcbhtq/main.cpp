#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#endif
#include "transport.h"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>
#include <unordered_map>
#include <vector>

namespace winnow {
std::unique_ptr<Handler> make_handler(const char* path,const char* secret);

namespace {
volatile std::sig_atomic_t stopping=0;
void stop(int) { stopping=1; }
#ifdef _WIN32
using Socket=SOCKET;
constexpr Socket invalid=INVALID_SOCKET;
struct Sockets {
    WSADATA data{};
    Sockets() {
        if (WSAStartup(MAKEWORD(2,2),&data)) throw std::runtime_error("WSAStartup failed");
    }
    ~Sockets() { WSACleanup(); }
};
void release(Socket fd) { closesocket(fd); }
bool nonblocking(Socket fd) {
    u_long enabled=1;
    return ioctlsocket(fd,FIONBIO,&enabled)==0;
}
bool retry() {
    int e=WSAGetLastError();
    return e==WSAEWOULDBLOCK || e==WSAEINTR;
}
#else
using Socket=int;
constexpr Socket invalid=-1;
void release(Socket fd) { ::close(fd); }
bool nonblocking(Socket fd) {
    int flags=fcntl(fd,F_GETFL,0);
    return flags>=0 && fcntl(fd,F_SETFL,flags|O_NONBLOCK)==0;
}
bool retry() { return errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR; }
#endif
struct Owner {
    Socket fd;
    explicit Owner(Socket s) : fd(s) {}
    Owner(const Owner&)=delete;
    Owner& operator=(const Owner&)=delete;
    ~Owner() { if (fd!=invalid) release(fd); }
};
bool option(Socket s,int level,int opt) {
    int on=1;
    return setsockopt(s,level,opt,reinterpret_cast<const char*>(&on),sizeof(on))==0;
}

struct Client : Owner {
    Exchange exchange;
    std::size_t offset=0;
    Next want=Next::read;
    explicit Client(Socket s) : Owner(s) { exchange.slot=this; }
};

// Portable fallback. A pending transaction owns its client until pump().
// Linux one-shot readiness and the Windows poll set both omit such clients.
class Loop {
    Handler& app;
    Socket listen_fd;
    std::unordered_map<Socket,std::unique_ptr<Client>> clients;
#ifdef _WIN32
    std::vector<WSAPOLLFD> watch;
#else
    Owner poller{epoll_create1(EPOLL_CLOEXEC)};
#endif
    void arm(Client& c,bool fresh=false) {
#ifndef _WIN32
        if (c.want==Next::pending) return;
        epoll_event ev{};
        ev.data.fd=c.fd;
        ev.events=(c.want==Next::read ? EPOLLIN : EPOLLOUT) | EPOLLONESHOT;
        if (epoll_ctl(poller.fd,fresh ? EPOLL_CTL_ADD : EPOLL_CTL_MOD,c.fd,&ev)<0)
            clients.erase(c.fd);
#else
        (void)c; (void)fresh;
#endif
    }
    void accept_ready() {
        for (unsigned i=0;i<64;++i) {
            Socket fd=::accept(listen_fd,nullptr,nullptr);
            if (fd==invalid) break;
            if (!nonblocking(fd) || !option(fd,IPPROTO_TCP,TCP_NODELAY)) {
                release(fd);
                continue;
            }
            auto& client=clients[fd];
            client=std::make_unique<Client>(fd);
            arm(*client,true);
        }
    }
    bool drive(Client& c) {
        auto& x=c.exchange;
        if (c.want==Next::read) {
            char buf[8192];
            auto rc=::recv(c.fd,buf,sizeof(buf),0);
            if (rc<0) return retry();
            if (!rc) return false;
            x.input.append(buf,std::size_t(rc));
            c.want=app.serve(x);
        }
        if (c.want==Next::reply) {
            auto rc=::send(c.fd,x.output.data()+c.offset,int(x.output.size()-c.offset),0);
            if (rc<0) return retry();
            if (!rc) return false;
            c.offset+=std::size_t(rc);
            if (c.offset!=x.output.size()) return true;
            if (x.close) return false;
            c.offset=0;
            x.output.clear();
            if (x.output.capacity()>8192) std::string().swap(x.output);
            if (x.input.empty() && x.input.capacity()>4096) std::string().swap(x.input);
            c.want=x.input.empty() ? Next::read : app.serve(x);
        }
        return true;
    }
    void event(Socket fd) {
        if (fd==listen_fd) {
            accept_ready();
            return;
        }
        auto it=clients.find(fd);
        if (it==clients.end() || it->second->want==Next::pending) return;
        auto& c=*it->second;
        if (drive(c)) arm(c);
        else clients.erase(it);
    }
    void flush() {
        for (auto* x:app.pump()) {
            auto& c=*static_cast<Client*>(x->slot);
            c.want=Next::reply;
            arm(c);
        }
    }
public:
    Loop(Socket fd,Handler& handler) : app(handler),listen_fd(fd) {}
    void run() {
        std::signal(SIGINT,stop);
        std::signal(SIGTERM,stop);
#ifdef _WIN32
        std::fprintf(stderr,"Transport: WSAPoll\n");
#else
        std::fprintf(stderr,"Transport: epoll\n");
        epoll_event listener{};
        listener.data.fd=listen_fd;
        listener.events=EPOLLIN;
        if (epoll_ctl(poller.fd,EPOLL_CTL_ADD,listen_fd,&listener)<0)
            throw std::runtime_error("epoll setup failed");
#endif
        while (!stopping) {
            flush();
            int timeout=app.timeout_ms();
            if (timeout<0) timeout=500;
#ifdef _WIN32
            watch.clear();
            watch.push_back({listen_fd,POLLRDNORM,0});
            for (auto& [fd,c]:clients) {
                if (c->want==Next::pending) continue;
                short flags=static_cast<short>(c->want==Next::read ? POLLRDNORM : POLLWRNORM);
                watch.push_back({fd,flags,0});
            }
            int n=WSAPoll(watch.data(),ULONG(watch.size()),timeout);
            if (n<0 && !retry()) throw std::runtime_error("WSAPoll failed");
            if (n>0) {
                unsigned count=0;
                for (auto& item:watch) {
                    if (!item.revents) continue;
                    event(item.fd);
                    if (++count%128==0) flush();
                }
            }
#else
            epoll_event active[128];
            int n=epoll_wait(poller.fd,active,128,timeout);
            if (n<0 && errno!=EINTR) throw std::runtime_error("epoll_wait failed");
            for (int i=0;i<n;++i) event(active[i].data.fd);
#endif
        }
        app.pump(true);
    }
};

const char* env(const char* name) {
    auto v=std::getenv(name);
    if (!v || !*v) throw std::runtime_error(name);
    return v;
}
int start() {
#ifdef _WIN32
    Sockets session;
#else
    std::signal(SIGPIPE,SIG_IGN);
#endif
    auto port=env("PORT");
    auto end=port+std::strlen(port);
    unsigned value=0;
    auto parsed=std::from_chars(port,end,value);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end || !value || value>65535)
        throw std::runtime_error("invalid PORT");
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_port=htons(static_cast<unsigned short>(value));
    if (inet_pton(AF_INET,env("HOST"),&addr.sin_addr)!=1)
        throw std::runtime_error("HOST must be an IPv4 address");

    Owner listener(::socket(AF_INET,SOCK_STREAM,IPPROTO_TCP));
    auto fd=listener.fd;
    if (fd==invalid || !nonblocking(fd) || !option(fd,IPPROTO_TCP,TCP_NODELAY))
        throw std::runtime_error("socket setup failed");
#ifndef _WIN32
    if (!option(fd,SOL_SOCKET,SO_REUSEADDR)) throw std::runtime_error("SO_REUSEADDR failed");
#endif
    if (::bind(fd,reinterpret_cast<const sockaddr*>(&addr),sizeof(addr))<0 ||
        ::listen(fd,4096)<0)
        throw std::runtime_error("listen failed");
    auto app=make_handler(env("SQLITE_PATH"),env("JWT_SECRET"));
#if defined(__linux__) && !defined(WINNOW_EPOLL)
    if (run_uring(fd,*app)) return 0;
#endif
    Loop(fd,*app).run();
    return 0;
}
} // namespace
} // namespace winnow

int main() {
    try { return winnow::start(); }
    catch (const std::exception& e) {
        std::fprintf(stderr,"Winnow startup/runtime error: %s\n",e.what());
        return 1;
    }
}
