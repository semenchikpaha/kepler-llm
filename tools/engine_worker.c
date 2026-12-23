// engine_worker.c (tool) — internal engine worker listening on a Unix socket.
//
// The supervisor/chat spawns this process for model isolation later; it is
// not part of the installed user-facing CLI yet. One connection is served,
// then the process exits.
#include "engine_worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *path = NULL;
    int have_fd = 0;
    KlSocket inherited_fd = KL_SOCKET_INVALID;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--listen") && i + 1 < argc) path = argv[++i];
        else if (!strcmp(argv[i], "--fd") && i + 1 < argc) {
            char *end = NULL;
            unsigned long long v = strtoull(argv[++i], &end, 10);
            if (!end || *end || end == argv[i]) {
                fprintf(stderr, "engine_worker: bad --fd\n");
                return 2;
            }
            inherited_fd = (KlSocket)v;
            have_fd = 1;
        } else {
            fprintf(stderr, "usage: %s --listen /path/to/socket | --fd N\n",
                    argv[0]);
            return 2;
        }
    }
    if (have_fd) {
        char err[512];
        int rc = engine_worker_serve(inherited_fd, err, sizeof err);
        if (rc) fprintf(stderr, "engine_worker: %s\n", err);
        kl_socket_close(inherited_fd);
        return rc ? 1 : 0;
    }
    if (!path || !*path) {
        fprintf(stderr, "usage: %s --listen /path/to/socket | --fd N\n", argv[0]);
        return 2;
    }
    KlSocket lfd = KL_SOCKET_INVALID;
    char lerr[256] = "";
    if (kl_socket_local_listen(&lfd, path, 1, lerr, sizeof lerr) != 0) {
        fprintf(stderr, "engine_worker: %s\n", lerr);
        return 1;
    }
    KlSocket fd = KL_SOCKET_INVALID;
    char aerr[256] = "";
    if (kl_socket_accept(lfd, &fd, aerr, sizeof aerr) != 0) {
        fprintf(stderr, "engine_worker: %s\n", aerr);
        kl_socket_close(lfd);
        remove(path);
        return 1;
    }
    char err[512];
    int rc = engine_worker_serve(fd, err, sizeof err);
    if (rc) fprintf(stderr, "engine_worker: %s\n", err);
    kl_socket_close(fd);
    kl_socket_close(lfd);
    remove(path);
    return rc ? 1 : 0;
}
