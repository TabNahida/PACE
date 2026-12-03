#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

// Keep this layout in sync with CALLS in run.py. The single worker writes
// to a shared mapping so the driver can snapshot it before server shutdown.
enum counter
{
    recvfrom_calls, recvmsg_calls, recvmmsg_calls, sendto_calls, sendmsg_calls, sendmmsg_calls,
    epoll_wait_calls, epoll_ctl_calls, timerfd_settime_calls,
    rx_messages, rx_datagrams, rx_gro, rx_bytes, tx_messages, tx_datagrams, tx_gso, tx_bytes,
    rx_gro_datagrams, tx_gso_datagrams, rx_max_datagram, tx_max_datagram, tx_datagrams_over_1472,
    counter_count
};

static uint64_t *counters;

__attribute__((constructor))
static void connect_counters(void)
{
    const char *name = getenv("PACE_BENCH_COUNTERS");
    const size_t length = counter_count * sizeof(*counters);
    int fd = name ? open(name, O_RDWR) : -1;
    if (fd >= 0)
    {
        void *mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (mapping != MAP_FAILED)
        {
            counters = mapping;
            return;
        }
    }
    _exit(125);
}

static void count_message(size_t bytes, const struct msghdr *message, int receiving)
{
    size_t segment = 0;
    if (message)
    {
        for (struct cmsghdr *control = CMSG_FIRSTHDR(message); control;
             control = CMSG_NXTHDR((struct msghdr *)message, control))
        {
            if (control->cmsg_level != SOL_UDP)
            {
                continue;
            }
            if (receiving && control->cmsg_type == UDP_GRO && control->cmsg_len >= CMSG_LEN(sizeof(int)))
            {
                int value = 0;
                memcpy(&value, CMSG_DATA(control), sizeof(value));
                segment = value > 0 ? (size_t)value : 0;
            }
            if (!receiving && control->cmsg_type == UDP_SEGMENT && control->cmsg_len >= CMSG_LEN(sizeof(uint16_t)))
            {
                uint16_t value = 0;
                memcpy(&value, CMSG_DATA(control), sizeof(value));
                segment = value;
            }
        }
    }
    const size_t datagrams = segment && bytes > segment ? (bytes + segment - 1) / segment : 1;
    ++counters[receiving ? rx_messages : tx_messages];
    counters[receiving ? rx_datagrams : tx_datagrams] += datagrams;
    counters[receiving ? rx_bytes : tx_bytes] += bytes;
    if (datagrams > 1)
    {
        ++counters[receiving ? rx_gro : tx_gso];
        counters[receiving ? rx_gro_datagrams : tx_gso_datagrams] += datagrams;
    }
    const size_t largest = datagrams > 1 ? segment : bytes;
    uint64_t *maximum = &counters[receiving ? rx_max_datagram : tx_max_datagram];
    if (largest > *maximum)
    {
        *maximum = largest;
    }
    if (!receiving && largest > 1472)
    {
        counters[tx_datagrams_over_1472] += datagrams > 1 ? bytes / segment + (bytes % segment > 1472) : 1;
    }
}

#define PROBE(result_type, name, prototype, arguments, account) \
    result_type name prototype \
    { \
        static result_type (*original) prototype; \
        if (!original) \
        { \
            original = dlsym(RTLD_NEXT, #name); \
        } \
        ++counters[name##_calls]; \
        result_type result = original arguments; \
        const int error = errno; \
        account; \
        errno = error; \
        return result; \
    }

PROBE(ssize_t, recvfrom, (int fd, void *data, size_t length, int flags, struct sockaddr *peer, socklen_t *peer_len),
      (fd, data, length, flags, peer, peer_len), if (result >= 0) { count_message(result, NULL, 1); })
PROBE(ssize_t, recvmsg, (int fd, struct msghdr *message, int flags), (fd, message, flags),
      if (result >= 0) { count_message(result, message, 1); })
PROBE(int, recvmmsg, (int fd, struct mmsghdr *messages, unsigned int length, int flags, struct timespec *timeout),
      (fd, messages, length, flags, timeout),
      for (int i = 0; i < result; ++i) { count_message(messages[i].msg_len, &messages[i].msg_hdr, 1); })
PROBE(ssize_t, sendto, (int fd, const void *data, size_t length, int flags, const struct sockaddr *peer, socklen_t peer_len),
      (fd, data, length, flags, peer, peer_len), if (result >= 0) { count_message(result, NULL, 0); })
PROBE(ssize_t, sendmsg, (int fd, const struct msghdr *message, int flags), (fd, message, flags),
      if (result >= 0) { count_message(result, message, 0); })
PROBE(int, sendmmsg, (int fd, struct mmsghdr *messages, unsigned int length, int flags),
      (fd, messages, length, flags),
      for (int i = 0; i < result; ++i) { count_message(messages[i].msg_len, &messages[i].msg_hdr, 0); })
PROBE(int, epoll_wait, (int fd, struct epoll_event *events, int length, int timeout), (fd, events, length, timeout), (void)0)
PROBE(int, epoll_ctl, (int fd, int op, int target, struct epoll_event *event), (fd, op, target, event), (void)0)
PROBE(int, timerfd_settime, (int fd, int flags, const struct itimerspec *interval, struct itimerspec *previous),
      (fd, flags, interval, previous), (void)0)
