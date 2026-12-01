// SPDX-License-Identifier: GPL-2.0-only
/*
 * Per-process TCP congestion-control selector for user-space experiments.
 *
 * Usage:
 *   FORCE_CC=veloce LD_PRELOAD=./libforce_tcp_cc.so command ...
 *
 * Every IPv4/IPv6 TCP stream socket created by the process receives the
 * requested TCP_CONGESTION value.  This avoids changing the host-wide sysctl
 * and requires no privilege when the algorithm is in
 * tcp_allowed_congestion_control.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static int (*real_socket_fn)(int, int, int);
static pthread_once_t init_once = PTHREAD_ONCE_INIT;
static const char *requested_cc;
static int log_success;

static void
initialize(void)
{
    real_socket_fn = dlsym(RTLD_NEXT, "socket");
    requested_cc = getenv("FORCE_CC");
    log_success = getenv("FORCE_CC_LOG") != NULL;
}

int
socket(int domain, int type, int protocol)
{
    int fd;

    pthread_once(&init_once, initialize);
    if (!real_socket_fn)
    {
        errno = ENOSYS;
        return -1;
    }

    fd = real_socket_fn(domain, type, protocol);
    if (fd < 0 || !requested_cc || requested_cc[0] == '\0')
    {
        return fd;
    }

    if ((domain == AF_INET || domain == AF_INET6) &&
        ((type & 0xf) == SOCK_STREAM) && /* Linux SOCK_TYPE_MASK */
        (protocol == 0 || protocol == IPPROTO_TCP))
    {
        if (setsockopt(fd,
                       IPPROTO_TCP,
                       TCP_CONGESTION,
                       requested_cc,
                       (socklen_t)(strlen(requested_cc) + 1)) != 0)
        {
            fprintf(stderr,
                    "force_tcp_cc: failed to set fd=%d to %s: %s\n",
                    fd,
                    requested_cc,
                    strerror(errno));
        }
        else if (log_success)
        {
            char active[64] = {0};
            socklen_t active_len = sizeof(active);

            if (getsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, active, &active_len) == 0)
            {
                fprintf(stderr, "force_tcp_cc: fd=%d active=%s\n", fd, active);
            }
        }
    }

    return fd;
}
