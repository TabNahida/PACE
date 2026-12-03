#define _GNU_SOURCE
#include <dlfcn.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

// The loopback probe runs both peers on one thread. Count libc call attempts,
// including EAGAIN, and successful UDP transmissions by payload length.
static uint64_t sizes[65536];

static void sent(size_t bytes, const struct msghdr *message)
{
    uint16_t segment = 0;
    if (message)
    {
        for (struct cmsghdr *control = CMSG_FIRSTHDR(message); control;
             control = CMSG_NXTHDR((struct msghdr *)message, control))
        {
            if (control->cmsg_level == SOL_UDP && control->cmsg_type == UDP_SEGMENT &&
                control->cmsg_len >= CMSG_LEN(sizeof(segment)))
            {
                memcpy(&segment, CMSG_DATA(control), sizeof(segment));
                break;
            }
        }
    }
    if (segment && bytes > segment)
    {
        sizes[segment] += bytes / segment;
        bytes %= segment;
        if (bytes == 0)
        {
            return;
        }
    }
    ++sizes[bytes];
}

#define PROBE(result_type, name, prototype, arguments, account) \
    static uint64_t name##_calls; \
    result_type name prototype \
    { \
        static result_type (*original) prototype; \
        if (!original) \
        { \
            original = dlsym(RTLD_NEXT, #name); \
        } \
        ++name##_calls; \
        result_type result = original arguments; \
        account; \
        return result; \
    }

PROBE(ssize_t, sendto, (int fd, const void *data, size_t length, int flags, const struct sockaddr *peer, socklen_t peer_len),
      (fd, data, length, flags, peer, peer_len), if (result >= 0) { sent(result, NULL); })
PROBE(ssize_t, sendmsg, (int fd, const struct msghdr *message, int flags),
      (fd, message, flags), if (result >= 0) { sent(result, message); })
PROBE(int, sendmmsg, (int fd, struct mmsghdr *messages, unsigned int length, int flags),
      (fd, messages, length, flags), for (int i = 0; i < result; ++i) { sent(messages[i].msg_len, &messages[i].msg_hdr); })
PROBE(ssize_t, recvfrom, (int fd, void *data, size_t length, int flags, struct sockaddr *peer, socklen_t *peer_len),
      (fd, data, length, flags, peer, peer_len), (void)0)
PROBE(ssize_t, recvmsg, (int fd, struct msghdr *message, int flags), (fd, message, flags), (void)0)
PROBE(int, recvmmsg, (int fd, struct mmsghdr *messages, unsigned int length, int flags, struct timespec *timeout),
      (fd, messages, length, flags, timeout), (void)0)
PROBE(int, epoll_wait, (int fd, struct epoll_event *events, int length, int timeout),
      (fd, events, length, timeout), (void)0)
PROBE(int, epoll_ctl, (int fd, int op, int target, struct epoll_event *event), (fd, op, target, event), (void)0)
PROBE(int, timerfd_settime, (int fd, int flags, const struct itimerspec *interval, struct itimerspec *previous),
      (fd, flags, interval, previous), (void)0)

__attribute__((destructor))
static void report(void)
{
    const char *names[] = {
        "sendto", "sendmsg", "sendmmsg", "recvfrom", "recvmsg", "recvmmsg",
        "epoll_wait", "epoll_ctl", "timerfd_settime",
    };
    const uint64_t calls[] = {
        sendto_calls, sendmsg_calls, sendmmsg_calls, recvfrom_calls, recvmsg_calls, recvmmsg_calls,
        epoll_wait_calls, epoll_ctl_calls, timerfd_settime_calls,
    };
    fprintf(stderr, "kind,name_or_bytes,count\n");
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i)
    {
        fprintf(stderr, "syscall,%s,%lu\n", names[i], (unsigned long)calls[i]);
    }
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
    {
        if (sizes[i])
        {
            fprintf(stderr, "datagram,%zu,%lu\n", i, (unsigned long)sizes[i]);
        }
    }
}
