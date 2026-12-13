#pragma once
#include <cstdint>
#include <span>
#include <string>
namespace winnow {
// Allocate this only for an active request. Keep the address stable until
// its last byte is sent or the connection is gone. It can be recycled.
struct Exchange {
    std::string input;   // network appends bytes, application consumes first HTTP message
    std::string output;  // full HTTP/1.1 response, including headers
    bool close = false;
    bool sent_continue = false;
    void* slot = nullptr; // for the transport, never touched by the handler
};
enum class Next : unsigned char { read, reply, pending };
struct Handler {
    // On read append more data. On reply send output and honor close.
    // On pending no further I/O on that connection until pump returns it.
    virtual Next serve(Exchange&) = 0;
    // Check at least once per dispatch iteration or every 128 completions.
    // Flush when the deadline is reached, or when forced for shutdown.
    // The returned span is valid only until the next handler call.
    virtual std::span<Exchange*> pump(bool force = false) = 0;
    // -1 no pending commits, 0 due now, >0 maximum wait in milliseconds.
    virtual int timeout_ms() const = 0;
    virtual ~Handler() = default;
};
// Caller owns the nonblocking listening socket. Return false only on
// unsupported/failed setup, before any client has been accepted. Caller
// supplies a fallback. SIGPIPE is already ignored. Run one thread.
#if defined(__linux__)
bool run_uring(int listener, Handler& app);
#endif
} // namespace winnow
