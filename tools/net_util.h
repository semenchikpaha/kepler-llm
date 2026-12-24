// net_util.h — small loopback socket helpers shared by the local frontends.
#ifndef KEPLER_NET_UTIL_H
#define KEPLER_NET_UTIL_H

#include "kl_platform.h"

static inline int ku_port_free(int port) {
    if (port <= 0 || port > 65535) return 0;
    KlSocket s = KL_SOCKET_INVALID;
    char err[128];
    if (kl_socket_tcp_listen(&s, "127.0.0.1", port, 1, NULL, err,
                             sizeof err) != 0)
        return 0;
    kl_socket_close(s);
    return 1;
}

static inline int ku_pick_port(int start) {
    for (int p = start; p < start + 200; p++)
        if (ku_port_free(p)) return p;
    return -1;
}

// A client that opens a connection and dribbles bytes must not pin the
// accept loop forever. Reads (header + body) time out at 30 s; writes get a
// longer budget so a slow reader can still drain a streamed answer.
static inline void ku_sock_timeouts(KlSocket fd) {
    (void)kl_socket_set_timeouts(fd, 30000, 60000, NULL, 0);
}

#endif
