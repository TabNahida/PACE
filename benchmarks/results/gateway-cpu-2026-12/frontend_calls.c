#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

// These counters count attempts, including EAGAIN. The driver maps a fresh file for
// each serving process and samples it on either side of the load generator barrier.
static _Atomic uint64_t *counts;
enum { ACCEPT, ACCEPT4, CONNECT, RECV, SEND, SENDMSG, EPOLL_CTL, EPOLL_WAIT, COUNT };

#define COUNT_CALL(index, result, name, signature, arguments) \
    static result (*real_##name) signature;                   \
    result name signature                                    \
    {                                                        \
        atomic_fetch_add_explicit(&counts[index], 1, memory_order_relaxed); \
        return real_##name arguments;                        \
    }

COUNT_CALL(ACCEPT, int, accept, (int fd, struct sockaddr *peer, socklen_t *length), (fd, peer, length))
COUNT_CALL(ACCEPT4, int, accept4, (int fd, struct sockaddr *peer, socklen_t *length, int flags), (fd, peer, length, flags))
COUNT_CALL(CONNECT, int, connect, (int fd, const struct sockaddr *peer, socklen_t length), (fd, peer, length))
COUNT_CALL(RECV, ssize_t, recv, (int fd, void *bytes, size_t size, int flags), (fd, bytes, size, flags))
COUNT_CALL(SEND, ssize_t, send, (int fd, const void *bytes, size_t size, int flags), (fd, bytes, size, flags))
COUNT_CALL(SENDMSG, ssize_t, sendmsg, (int fd, const struct msghdr *message, int flags), (fd, message, flags))
COUNT_CALL(EPOLL_CTL, int, epoll_ctl, (int epoll, int op, int fd, struct epoll_event *event), (epoll, op, fd, event))
COUNT_CALL(EPOLL_WAIT, int, epoll_wait, (int epoll, struct epoll_event *events, int size, int timeout),
           (epoll, events, size, timeout))

__attribute__((constructor))
static void open_counters(void)
{
    int file = open(getenv("PACE_GATEWAY_COUNTERS"), O_RDWR | O_CLOEXEC);
    if (file < 0)
    {
        _exit(126);
    }
    counts = mmap(NULL, COUNT * sizeof(*counts), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    close(file);
    if (counts == MAP_FAILED)
    {
        _exit(126);
    }
    real_accept = dlsym(RTLD_NEXT, "accept");
    real_accept4 = dlsym(RTLD_NEXT, "accept4");
    real_connect = dlsym(RTLD_NEXT, "connect");
    real_recv = dlsym(RTLD_NEXT, "recv");
    real_send = dlsym(RTLD_NEXT, "send");
    real_sendmsg = dlsym(RTLD_NEXT, "sendmsg");
    real_epoll_ctl = dlsym(RTLD_NEXT, "epoll_ctl");
    real_epoll_wait = dlsym(RTLD_NEXT, "epoll_wait");
}
