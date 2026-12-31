#include <stdbool.h>
#include <zane_ffi.h>

/* The program's reach to TCP clients: a listener, the io_uring rings that
   serve its connections, and the responses being written. */
typedef struct net_server net_server;
extern net_server net_here;

/* 0, or the errno of the step that failed. */
int32_t net_listen(net_server *n, const char *host, int32_t port);

/* Hands queued work to the kernel and gives how many events there are. `wait`
   is 0 to return at once, 1 to gather completions until 10 ms after the last
   call, and 2 to sleep up to 100 ms while no client sends anything. An event's bytes stay valid until the
   next poll. */
int64_t net_poll(net_server *n, int32_t wait);
int32_t net_event_kind(const net_server *n, int64_t i);
int64_t net_event_connection(const net_server *n, int64_t i);
zane_bytes net_event_bytes(const net_server *n, int64_t i);

/* One response is written at a time, into memory the kernel sends from. */
void net_begin(net_server *n, zane_bytes head);
void net_put(net_server *n, zane_bytes text);
void net_slice(net_server *n, zane_bytes text, int64_t from, int64_t count);
void net_byte(net_server *n, uint8_t byte);
void net_number(net_server *n, int64_t value);
void net_restart(net_server *n);
void net_finish(net_server *n, int64_t connection);
void net_close(net_server *n, int64_t connection);

int64_t net_pin_code(net_server *n);
int64_t net_milliseconds(const net_server *n);
int64_t net_unix_seconds(const net_server *n);
