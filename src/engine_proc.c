// engine_proc.c — local worker lifecycle on top of engine_client.
#include "engine_proc.h"
#include "engine_rpc.h"
#include "kl_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg);
}

static int ping_once(EngineClient *c, int timeout_ms, char *err, size_t errcap) {
    KlSocket fd = engine_client_fd(c);
    if (fd == KL_SOCKET_INVALID) {
        set_err(err, errcap, "engine_proc: worker connection is closed");
        return -1;
    }
    char serr[128] = "";
    if (kl_socket_set_timeout(fd, timeout_ms, serr, sizeof serr) != 0) {
        if (err && errcap) snprintf(err, errcap, "engine_proc: %s", serr);
        return -1;
    }
    int rc = engine_client_ping(c, err, errcap);
    (void)kl_socket_set_timeout(fd, 0, NULL, 0);
    return rc;
}

static char *env_entry(const char *key, const char *val) {
    size_t klen = strlen(key), vlen = strlen(val);
    char *e = malloc(klen + vlen + 2);
    if (!e) return NULL;
    memcpy(e, key, klen);
    e[klen] = '=';
    memcpy(e + klen + 1, val, vlen + 1);
    return e;
}

EngineProc *engine_proc_spawn(const char *worker_exe, int ready_timeout_ms,
                              char *err, size_t errcap) {
    return engine_proc_spawn_dev(worker_exe, -1, ready_timeout_ms, err, errcap);
}

EngineProc *engine_proc_spawn_dev(const char *worker_exe, int device,
                                  int ready_timeout_ms,
                                  char *err, size_t errcap) {
    return engine_proc_spawn_cfg(worker_exe, device, NULL, NULL,
                                 ready_timeout_ms, err, errcap);
}

EngineProc *engine_proc_spawn_cfg(const char *worker_exe, int device,
                                  const char *devices, const char *split,
                                  int ready_timeout_ms,
                                  char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!worker_exe || !*worker_exe) {
        set_err(err, errcap, "engine_proc: worker path is empty");
        return NULL;
    }
    // Placement is owned by the supervisor: never let a stray parent
    // KLLM_DEVICES/KLLM_SPLIT leak into a plain replica, and never let a
    // parent KLLM_DEVICE pin a layer-split group to one card.
    const char *unset[4];
    int nunset = 0;
    unset[nunset++] = "KLLM_DEVICES";
    unset[nunset++] = "KLLM_SPLIT";
    const char *set[4];
    int nset = 0;
    char devarg[16];
    char *env_devs = NULL, *env_split = NULL, *env_dev = NULL;
    if (devices && *devices) {
        unset[nunset++] = "KLLM_DEVICE";
        env_devs = env_entry("KLLM_DEVICES", devices);
        if (!env_devs) goto oom;
        set[nset++] = env_devs;
        if (split && *split) {
            env_split = env_entry("KLLM_SPLIT", split);
            if (!env_split) goto oom;
            set[nset++] = env_split;
        }
    } else if (device >= 0) {
        snprintf(devarg, sizeof devarg, "%d", device);
        env_dev = env_entry("KLLM_DEVICE", devarg);
        if (!env_dev) goto oom;
        set[nset++] = env_dev;
    }
    unset[nunset] = NULL;
    set[nset] = NULL;
    const char *argv[] = { worker_exe, NULL };
    KlChildSpec spec = {
        .argv = argv,
        .socket_arg = "--fd",
        .env_set = nset ? set : NULL,
        .env_unset = unset,
    };
    KlSocket parent = KL_SOCKET_INVALID;
    KlChild *child = kl_child_spawn_socket(&spec, &parent, err, errcap);
    free(env_devs);
    free(env_split);
    free(env_dev);
    if (!child) return NULL;
    EngineClient *c = engine_client_new(parent);
    if (!c) {
        kl_socket_close(parent);
        kl_child_terminate(child, 1);
        (void)kl_child_wait(child, 1000);
        kl_child_free(child);
        set_err(err, errcap, "engine_proc: out of memory");
        return NULL;
    }
    if (ping_once(c, ready_timeout_ms > 0 ? ready_timeout_ms : 5000,
                  err, errcap)) {
        engine_client_close(c);
        kl_child_terminate(child, 1);
        (void)kl_child_wait(child, 1000);
        kl_child_free(child);
        return NULL;
    }
    EngineProc *p = calloc(1, sizeof *p);
    if (!p) {
        engine_client_close(c);
        kl_child_terminate(child, 1);
        (void)kl_child_wait(child, 1000);
        kl_child_free(child);
        set_err(err, errcap, "engine_proc: out of memory");
        return NULL;
    }
    p->pid = kl_child_pid(child);
    p->child = child;
    p->client = c;
    return p;
oom:
    free(env_devs);
    free(env_split);
    free(env_dev);
    set_err(err, errcap, "engine_proc: out of memory");
    return NULL;
}

int engine_proc_stop(EngineProc *p, int grace_ms) {
    if (!p) return -1;
    if (p->client) {
        engine_client_close(p->client);
        p->client = NULL;
    }
    if (!p->child) return 0;
    if (grace_ms < 0) grace_ms = 0;
    int r = kl_child_wait(p->child, grace_ms ? grace_ms : 1);
    if (r == 1) {
        kl_child_free(p->child);
        p->child = NULL;
        return 0;
    }
    if (r < 0) {
        kl_child_free(p->child);
        p->child = NULL;
        return -1;
    }
    kl_child_terminate(p->child, 0);
    r = kl_child_wait(p->child, 1000);
    if (r == 1) {
        kl_child_free(p->child);
        p->child = NULL;
        return 0;
    }
    if (r < 0) {
        kl_child_free(p->child);
        p->child = NULL;
        return -1;
    }
    kl_child_terminate(p->child, 1);
    r = kl_child_wait(p->child, -1);
    kl_child_free(p->child);
    p->child = NULL;
    return r == 1 ? 0 : -1;
}

void engine_proc_free(EngineProc *p) {
    if (!p) return;
    if (p->client) engine_client_close(p->client);
    kl_child_free(p->child);
    free(p);
}
