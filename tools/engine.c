// engine.c — resident HTTP front-end that loads a model on demand.
//
// `kepler serve start` runs this in the background. It owns the public port
// and stays idle until an Ollama-style request arrives; then it picks the
// model out of the JSON body, starts tools/serve for it, and proxies the
// request through. One model is resident at a time (the GPU is 2 GB), the
// previous one is unloaded before the next load, and an idle model is dropped
// after --idle seconds.
//
//   engine [--host H] [--port N] [--ctx N] [--idle SEC] [--config F]
//
// Control-plane endpoints are answered here: /api/version, /api/tags,
// /api/ps and the local management API under /api/kepler/:
//   GET  /api/kepler/status                  engine/model state snapshot
//   POST /api/kepler/load     {"model":...}  load (or switch to) a model
//   POST /api/kepler/unload   [{"model":...}] unload the model, keep engine
//   POST /api/kepler/default  {"model":...}  change the default model
// Every connection runs in its own detached thread, so status and control
// requests stay responsive while a model is loading or generating.
#include "kl_atomic.h"
#include "kl_platform.h"
#include "clocksub.h"
#include "kl_util.h"
#include "net_util.h"
#include "config.h"
#include "model_dir.h"
#include <ctype.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static KeplerConfig g_kc;
static KlSocket g_srv = KL_SOCKET_INVALID;
static volatile sig_atomic_t g_done;

// g_ctl_mtx serialises model lifecycle (load/unload/idle stop). The status
// snapshot is under g_state_mtx and is never held across a load or a proxy
// request, so /api/kepler/status answers while the GPU is busy.
static KlMutex *g_ctl_mtx;
static KlMutex *g_state_mtx;
static KlMutex *g_models_mtx;
static KlCond *g_state_cv;
static int g_sync_once;
static void eng_sync_init(void) {
    g_ctl_mtx = kl_mutex_new();
    g_state_mtx = kl_mutex_new();
    g_models_mtx = kl_mutex_new();
    g_state_cv = kl_cond_new();
}
static KlMutex *ctl_mtx(void) { kl_once(&g_sync_once, eng_sync_init); return g_ctl_mtx; }
static KlMutex *state_mtx(void) { kl_once(&g_sync_once, eng_sync_init); return g_state_mtx; }
static KlMutex *models_mtx(void) { kl_once(&g_sync_once, eng_sync_init); return g_models_mtx; }
static KlCond *state_cv(void) { kl_once(&g_sync_once, eng_sync_init); return g_state_cv; }

enum { ENG_IDLE = 0, ENG_LOADING, ENG_READY };

// Backend replicas. Each resident model owns `g_want_workers` full `serve`
// children and requests for it go to the least busy replica. The scheduler
// keeps up to `g_max_models` resident models: a new model evicts the oldest
// idle one when the pool is full, requests queue while their model loads, and
// a busy model is never unloaded under an active generation.
#define ENG_MAX_WORKERS 8
#define ENG_MAX_MODELS  4
typedef struct {
    long  pid;
    int   port;
    int   active;               // proxied requests currently on this worker
} EngWorker;

typedef struct {
    int       used;
    int       state;            // ENG_LOADING or ENG_READY
    int       ctx;
    EngWorker workers[ENG_MAX_WORKERS];
    int       nworkers;
    int       active;           // proxied requests in flight on this model
    time_t    expire;           // 0 = never unload
    time_t    loaded_at;
    time_t    last_used;
    uint64_t  load_t0;
    long long last_load_ms;
    char      path[1024];
} EngModel;

static EngModel g_res[ENG_MAX_MODELS];
static int   g_want_workers = 1;  // configured replica count per model
static int   g_max_models = 2;    // resident model slots
static int   g_devices[ENG_MAX_WORKERS];
static int   g_ndevices;
// Layer-split group: one worker spans all listed devices (KLLM_DEVICES) with
// optional explicit layer cuts (KLLM_SPLIT). Empty when replicas are used.
static char  g_group_devices[96];
static char  g_group_split[64];
static int   g_idle = 300;
static char  g_default_model[512];
static KlAtomicInt g_cancel_load;

static char g_host[64];
static char g_reg[600];
static char g_runs[600];

static void run_file_of(const char *model_path, char *out, size_t cap) {
    char name[256];
    model_name_of_path(model_path, name, sizeof name);
    snprintf(out, cap, "%s/%s.json", g_runs, name);
}

static void child_registry_write(const char *model) {
    if (!g_runs[0] || !model || !*model) return;
    int child = 0, port = 0, count = 0;
    time_t started = 0;
    kl_mutex_lock(state_mtx());
    for (int i = 0; i < ENG_MAX_MODELS; i++) {
        if (!g_res[i].used || strcmp(g_res[i].path, model)) continue;
        child = g_res[i].nworkers > 0 ? (int)g_res[i].workers[0].pid : 0;
        port = g_res[i].nworkers > 0 ? g_res[i].workers[0].port : 0;
        count = g_res[i].nworkers;
        started = g_res[i].loaded_at ? g_res[i].loaded_at : time(NULL);
        break;
    }
    kl_mutex_unlock(state_mtx());
    if (child <= 0) return;
    char path[1200], name[256];
    run_file_of(model, path, sizeof path);
    model_name_of_path(model, name, sizeof name);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "name=%s\nmodel=%s\nlog=%s/engine.log\npid=%d\nport=%d\nworkers=%d\n"
               "started=%lld\nproc_start=%llu\nowner=engine\n",
            name, model, g_runs, child, port, count, (long long)started,
            kl_process_start_id(child));
    fclose(f);
}

static void child_registry_remove(const char *model) {
    if (!g_runs[0] || !model || !*model) return;
    char path[1200];
    run_file_of(model, path, sizeof path);
    kl_file_remove(path, NULL, 0);
}

static void handle_signal(int s) { (void)s; g_done = 1; }

static uint64_t now_ms(void) {
    return (uint64_t)kl_platform_mono_ms();
}

// Best-effort sd_notify(3) without linking libsystemd: send one datagram to
// $NOTIFY_SOCKET (filesystem or "@abstract" path). No socket is a no-op.
static int sd_notify_send(const char *state, char *err, size_t cap) {
    const char *sock = getenv("NOTIFY_SOCKET");
    if (!sock || !*sock) return 0;
    return kl_socket_local_dgram_send(sock, state, strlen(state), err, cap);
}

// How long a backend `serve` gets to finish its current request/load and free
// the GPU after SIGTERM. SIGKILL is only a last resort for a wedged process;
// an idle backend exits well before this. KLLM_ENGINE_STOP_GRACE_SEC overrides
// it (seconds, clamped to 1..600).
static int backend_stop_grace_ms(void) {
    int sec = 30;
    const char *v = getenv("KLLM_ENGINE_STOP_GRACE_SEC");
    if (v && *v) {
        char *end = NULL;
        long x = strtol(v, &end, 10);
        if (end != v && x >= 1 && x <= 600) sec = (int)x;
    }
    return sec * 1000;
}

// --------------------------------------------------------------- utilities

static void bprintf(char *b, size_t cap, size_t *n, const char *fmt, ...) {
    if (*n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(b + *n, cap - *n, fmt, ap);
    va_end(ap);
    if (r > 0) {
        *n += (size_t)r;
        if (*n >= cap) *n = cap - 1;
    }
}

static int send_all(KlSocket fd, const char *p, size_t n) {
    while (n) {
        long w = kl_socket_write(fd, p, n, NULL, 0);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int http_reply(KlSocket fd, int code, const char *status, const char *body) {
    char head[256];
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
        "Connection: close\r\n\r\n", code, status, strlen(body));
    if (send_all(fd, head, (size_t)n)) return -1;
    return send_all(fd, body, strlen(body));
}

static void json_esc(char *dst, size_t cap, const char *src) {
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && n + 7 < cap; p++) {
        if (*p == '"' || *p == '\\') { dst[n++] = '\\'; dst[n++] = (char)*p; }
        else if (*p == '\n') { dst[n++] = '\\'; dst[n++] = 'n'; }
        else if (*p < 0x20) { n += (size_t)snprintf(dst + n, cap - n, "\\u%04x", *p); }
        else dst[n++] = (char)*p;
    }
    dst[n] = 0;
}

// Escaped quoted JSON string, or `null` when s is empty/NULL.
static void jstr(char *dst, size_t cap, const char *s) {
    if (!s || !*s) { snprintf(dst, cap, "null"); return; }
    char e[2200];
    json_esc(e, sizeof e, s);
    snprintf(dst, cap, "\"%s\"", e);
}

static void reply_error_json(KlSocket fd, int code, const char *status, const char *msg) {
    char e[1200], b[1400];
    json_esc(e, sizeof e, msg);
    snprintf(b, sizeof b, "{\"error\":\"%s\"}\n", e);
    http_reply(fd, code, status, b);
}

static int wait_readable(KlSocket fd, long long deadline) {
    for (;;) {
        long long left = deadline - (long long)now_ms();
        if (left <= 0) return 0;
        KlSocketPoll p = { fd, KL_SOCKET_POLL_READ, 0 };
        int wait = left > 1000 ? 1000 : (int)left;
        int pr = kl_socket_poll(&p, 1, wait, NULL, 0);
        if (pr < 0) return -1;
        if (pr == 0) {
            if (g_done) return -1;
            continue;
        }
        if (p.revents & KL_SOCKET_POLL_ERR) {
            if (p.revents & KL_SOCKET_POLL_READ) return 1;
            return -1;
        }
        if (p.revents & (KL_SOCKET_POLL_READ | KL_SOCKET_POLL_HUP)) return 1;
    }
}

static int read_header(KlSocket fd, char *buf, int cap) {
    int n = 0;
    long long deadline = (long long)now_ms() + 30 * 1000;
    while (n < cap - 1) {
        if (wait_readable(fd, deadline) <= 0) return -1;
        long r = kl_socket_read(fd, buf + n, 1, NULL, 0);
        if (r <= 0) return -1;
        n++;
        if (n >= 4 && !memcmp(buf + n - 4, "\r\n\r\n", 4)) { buf[n] = 0; return n; }
    }
    buf[cap - 1] = 0;
    return -1;
}

// Returns method (0 GET, 1 POST, -1 other) and copies the request target.
static int parse_req_line(const char *head, int *method, char *target, size_t cap) {
    const char *sp1 = strchr(head, ' ');
    if (!sp1) return -1;
    if (!strncmp(head, "GET ", 4)) *method = 0;
    else if (!strncmp(head, "POST ", 5)) *method = 1;
    else *method = -1;
    const char *t = sp1 + 1, *sp2 = strchr(t, ' ');
    if (!sp2) return -1;
    size_t n = (size_t)(sp2 - t);
    if (n >= cap) n = cap - 1;
    memcpy(target, t, n); target[n] = 0;
    return 0;
}

static const char *header_value(const char *head, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    const char *p = head;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol == p) break;
        if (!strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ') v++;
            size_t n = (size_t)(eol - v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n); out[n] = 0;
            return out;
        }
        p = eol + 2;
    }
    return NULL;
}

static long content_length(const char *head) {
    char v[32];
    if (!header_value(head, "Content-Length", v, sizeof v)) return 0;
    return atol(v);
}

static int read_body(KlSocket fd, char **out, size_t *outlen, long len) {
    if (len <= 0) { *out = NULL; *outlen = 0; return 0; }
    if (len > (64 << 20)) return -1;
    char *b = malloc((size_t)len + 1);
    if (!b) return -1;
    size_t got = 0;
    long long deadline = (long long)now_ms() + 120 * 1000;
    while (got < (size_t)len) {
        if (wait_readable(fd, deadline) <= 0) { free(b); return -1; }
        long r = kl_socket_read(fd, b + got, (size_t)len - got, NULL, 0);
        if (r <= 0) { free(b); return -1; }
        got += (size_t)r;
    }
    b[len] = 0;
    *out = b; *outlen = (size_t)len;
    return 0;
}

static KlSocket connect_local(int port) {
    KlSocket fd = KL_SOCKET_INVALID;
    if (kl_socket_tcp_connect(&fd, "127.0.0.1", port, 2000, NULL, 0) != 0)
        return KL_SOCKET_INVALID;
    return fd;
}

// --------------------------------------------------------------- model dir

static ModelEntry g_ent[256];
static int g_nent;

static void scan_models(void) {
    g_nent = model_scan_dir(g_kc.model_dir, g_ent, 256);
}

// A client-supplied path is only accepted if it resolves inside model_dir.
// Without this, "model": "/etc/passwd" made the engine open (and try to parse)
// any readable file on the host.
static int path_under_model_dir(const char *path, char *out, size_t cap) {
    char dir[4096], real[4096];
    if (!g_kc.model_dir[0] ||
        kl_path_real(g_kc.model_dir, dir, sizeof dir) != 0) return -1;
    if (kl_path_real(path, real, sizeof real) != 0) return -1;
    size_t dl = strlen(dir);
    if (strncmp(real, dir, dl) != 0) return -1;
    if (real[dl] != '/' && real[dl] != 0) return -1;
    if (strlen(real) >= cap) return -1;
    snprintf(out, cap, "%s", real);
    return 0;
}

// Resolve a client-supplied model name to a path. Returns 0 on success.
static int resolve_model(const char *want, char *out, size_t cap) {
    if (want && strchr(want, '/'))
        return path_under_model_dir(want, out, cap);
    char def[512];
    kl_mutex_lock(state_mtx());
    snprintf(def, sizeof def, "%s", g_default_model);
    kl_mutex_unlock(state_mtx());

    kl_mutex_lock(models_mtx());
    scan_models();
    int rc = -1;
    if (want && *want) {
        // Entries come from readdir, but a symlink inside model_dir can still
        // point outside it, so re-check the resolved path.
        for (int i = 0; i < g_nent; i++)
            if (!strcmp(g_ent[i].name, want)) {
                rc = path_under_model_dir(g_ent[i].path, out, cap);
                goto done;
            }
        int hits = 0, first = -1;
        for (int i = 0; i < g_nent; i++)
            if (kl_ci_contains(g_ent[i].name, want)) { hits++; if (first < 0) first = i; }
        if (hits == 1) rc = path_under_model_dir(g_ent[first].path, out, cap);
        goto done;
    }
    if (def[0]) {
        if (kl_file_readable(def)) { snprintf(out, cap, "%s", def); rc = 0; goto done; }
        for (int i = 0; i < g_nent; i++)
            if (!strcmp(g_ent[i].name, def)) {
                rc = path_under_model_dir(g_ent[i].path, out, cap);
                goto done;
            }
    }
done:
    kl_mutex_unlock(models_mtx());
    return rc;
}

// Extract "model": "..." from a JSON body (first occurrence).
static int json_model(const char *body, size_t len, char *out, size_t cap) {
    if (!body) return 0;
    const char *end = body + len;
    for (const char *p = body; p + 7 < end; p++) {
        if (memcmp(p, "\"model\"", 7)) continue;
        const char *q = p + 7;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q >= end || *q != ':') continue;
        q++;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q >= end || *q != '"') continue;
        q++;
        size_t n = 0;
        while (q < end && *q != '"' && n + 1 < cap) {
            if (*q == '\\' && q + 1 < end) q++;
            out[n++] = *q++;
        }
        out[n] = 0;
        return n > 0;
    }
    return 0;
}

// Extract an integer field such as "ctx": 2048 from a JSON body.
static int json_int_field(const char *body, size_t len, const char *key, int *out) {
    if (!body || !key) return 0;
    char pat[64];
    int pl = snprintf(pat, sizeof pat, "\"%s\"", key);
    if (pl <= 0 || pl >= (int)sizeof pat) return 0;
    const char *end = body + len;
    for (const char *p = body; p + pl < end; p++) {
        if (memcmp(p, pat, (size_t)pl)) continue;
        const char *q = p + pl;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q >= end || *q != ':') continue;
        q++;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q >= end || !isdigit((unsigned char)*q)) return 0;
        char *e = NULL;
        long v = strtol(q, &e, 10);
        if (e == q || v <= 0 || v > INT_MAX) return 0;
        *out = (int)v;
        return 1;
    }
    return 0;
}

// Parses "keep_alive": 300 | "5m" | "1h" | -1 (seconds; -1 = keep forever).
static int json_keep_alive(const char *body, size_t len, long *out) {
    if (!body) return 0;
    const char *end = body + len;
    for (const char *p = body; p + 12 < end; p++) {
        if (memcmp(p, "\"keep_alive\"", 12)) continue;
        const char *q = p + 12;
        while (q < end && (*q == ' ' || *q == ':')) q++;
        if (q >= end) return 0;
        int neg = 0;
        if (*q == '-') { neg = 1; q++; }
        if (*q == '"') {
            q++;
            long v = 0;
            while (q < end && isdigit((unsigned char)*q)) v = v * 10 + (*q++ - '0');
            long mul = 1;
            if (q < end) {
                if (*q == 'm') mul = 60;
                else if (*q == 'h') mul = 3600;
                else if (*q == 's') mul = 1;
            }
            *out = neg ? -v : v * mul;
            return 1;
        }
        if (isdigit((unsigned char)*q)) {
            long v = 0;
            while (q < end && isdigit((unsigned char)*q)) v = v * 10 + (*q++ - '0');
            *out = neg ? -v : v;
            return 1;
        }
        return 0;
    }
    return 0;
}

// --------------------------------------------------------------- backend

typedef struct {
    int state;
    int active;
    int child;
    int port;
    int nworkers;
    int worker_pids[ENG_MAX_WORKERS];
    int worker_ports[ENG_MAX_WORKERS];
    int worker_active[ENG_MAX_WORKERS];
    time_t expire;
    time_t loaded_at;
    uint64_t load_t0;
    long long last_load_ms;
    char path[1024];
    char default_model[512];
    int resident;
} EngSnap;

typedef struct {
    char path[1024];
    int state;
    int active;
    time_t expire;
    time_t loaded_at;
    int nworkers;
} ResRow;

// Copy the resident model table for lock-free JSON formatting.
static int res_snapshot(ResRow *out, int max) {
    int n = 0;
    kl_mutex_lock(state_mtx());
    for (int i = 0; i < ENG_MAX_MODELS && n < max; i++) {
        if (!g_res[i].used) continue;
        snprintf(out[n].path, sizeof out[n].path, "%s", g_res[i].path);
        out[n].state = g_res[i].state;
        out[n].active = g_res[i].active;
        out[n].expire = g_res[i].expire;
        out[n].loaded_at = g_res[i].loaded_at;
        out[n].nworkers = g_res[i].nworkers;
        n++;
    }
    kl_mutex_unlock(state_mtx());
    return n;
}

static EngModel *res_find_locked(const char *path) {
    for (int i = 0; i < ENG_MAX_MODELS; i++)
        if (g_res[i].used && !strcmp(g_res[i].path, path)) return &g_res[i];
    return NULL;
}

static EngModel *res_free_locked(void) {
    for (int i = 0; i < ENG_MAX_MODELS; i++)
        if (!g_res[i].used) return &g_res[i];
    return NULL;
}

static void snap_get(EngSnap *s) {
    memset(s, 0, sizeof *s);
    kl_mutex_lock(state_mtx());
    int best = -1;
    for (int i = 0; i < ENG_MAX_MODELS; i++) {
        if (!g_res[i].used) continue;
        s->resident++;
        s->active += g_res[i].active;
        if (best < 0 || g_res[i].last_used >= g_res[best].last_used) best = i;
    }
    if (best >= 0) {
        EngModel *m = &g_res[best];
        s->state = m->state;
        s->child = m->nworkers > 0 ? (int)m->workers[0].pid : 0;
        s->port = m->nworkers > 0 ? m->workers[0].port : 0;
        s->nworkers = m->nworkers;
        for (int i = 0; i < m->nworkers && i < ENG_MAX_WORKERS; i++) {
            s->worker_pids[i] = (int)m->workers[i].pid;
            s->worker_ports[i] = m->workers[i].port;
            s->worker_active[i] = m->workers[i].active;
        }
        s->expire = m->expire;
        s->loaded_at = m->loaded_at;
        s->load_t0 = m->load_t0;
        s->last_load_ms = m->last_load_ms;
        snprintf(s->path, sizeof s->path, "%s", m->path);
    }
    snprintf(s->default_model, sizeof s->default_model, "%s", g_default_model);
    kl_mutex_unlock(state_mtx());
}

// Send SIGTERM to every backend at once, wait up to the shared grace period,
// then force only the stubborn ones with SIGKILL (logged). Caller holds
// g_ctl_mtx. Already-reaped children are treated as stopped.
static void stop_pids(long *pids, int n) {
    if (n <= 0) return;
    int reaped[ENG_MAX_WORKERS] = {0};
    int left = 0;
    for (int i = 0; i < n; i++) {
        if (pids[i] > 0) { kl_process_terminate(pids[i], 0); left++; }
        else reaped[i] = 1;
    }
    uint64_t t0 = now_ms();
    int grace_ms = backend_stop_grace_ms();
    while (left > 0 && now_ms() - t0 < (uint64_t)grace_ms) {
        for (int i = 0; i < n; i++) {
            if (reaped[i]) continue;
            if (kl_process_try_wait(pids[i], NULL) == 1) {
                reaped[i] = 1;
                left--;
            }
        }
        if (left > 0) kl_sleep_ms(100);
    }
    for (int i = 0; i < n; i++) {
        if (reaped[i]) continue;
        fprintf(stderr, "engine: backend pid %ld did not stop in %d ms; forcing\n",
                pids[i], grace_ms);
        kl_process_terminate(pids[i], 1);
        kl_process_wait_pid(pids[i], NULL);
    }
}

static void stop_workers(const EngWorker *w, int n) {
    long pids[ENG_MAX_WORKERS];
    int np = 0;
    for (int i = 0; i < n && i < ENG_MAX_WORKERS; i++)
        if (w[i].pid > 0) pids[np++] = w[i].pid;
    stop_pids(pids, np);
}

// Remove one resident slot (caller holds g_ctl_mtx) and stop its workers.
static int res_unload_locked(EngModel *m) {
    EngWorker w[ENG_MAX_WORKERS];
    int n = 0;
    char path[1024] = "";
    kl_mutex_lock(state_mtx());
    n = m->nworkers;
    for (int i = 0; i < n && i < ENG_MAX_WORKERS; i++) w[i] = m->workers[i];
    snprintf(path, sizeof path, "%s", m->path);
    memset(m, 0, sizeof *m);
    kl_cond_broadcast(state_cv());
    kl_mutex_unlock(state_mtx());
    child_registry_remove(path);
    stop_workers(w, n);
    return 0;
}

// Evict the oldest idle ready model. Caller holds g_ctl_mtx.
static int evict_oldest_idle(void) {
    int best = -1;
    time_t oldest = 0;
    kl_mutex_lock(state_mtx());
    for (int i = 0; i < ENG_MAX_MODELS; i++) {
        if (!g_res[i].used || g_res[i].state != ENG_READY || g_res[i].active > 0)
            continue;
        if (best < 0 || g_res[i].last_used < oldest) {
            best = i;
            oldest = g_res[i].last_used;
        }
    }
    char path[1024] = "";
    if (best >= 0) snprintf(path, sizeof path, "%s", g_res[best].path);
    kl_mutex_unlock(state_mtx());
    if (best < 0) return 0;
    fprintf(stderr, "engine: evicting idle model %s\n", path);
    kl_mutex_lock(state_mtx());
    EngModel *m = &g_res[best];
    if (!m->used || m->state != ENG_READY || m->active > 0) {
        kl_mutex_unlock(state_mtx());
        return 0;
    }
    EngWorker w[ENG_MAX_WORKERS];
    int n = m->nworkers;
    for (int i = 0; i < n && i < ENG_MAX_WORKERS; i++) w[i] = m->workers[i];
    memset(m, 0, sizeof *m);
    kl_cond_broadcast(state_cv());
    kl_mutex_unlock(state_mtx());
    child_registry_remove(path);
    stop_workers(w, n);
    return 1;
}

static int child_ready(int port) {
    KlSocket fd = connect_local(port);
    if (fd == KL_SOCKET_INVALID) return 0;
    kl_socket_close(fd);
    return 1;
}

// Small probe request on a freshly started worker: the main thread closes a
// probe connection without reading, so the worker's access log would say
// "client-gone" for every loaded model. The probe also nudges the device
// through one forward pass. Its raw "hi" prompt has no chat template, so it
// never touches the on-disk prefix cache (the chat's own warmup fills that).
static void warm_worker_briefly(int port) {
    KlSocket fd = connect_local(port);
    if (fd == KL_SOCKET_INVALID) return;
    const char *body_s = "{\"prompt\":\"hi\",\"n_predict\":1,\"temperature\":0,"
                         "\"stream\":false,\"cache_prompt\":true,\"id_slot\":0}";
    size_t n = strlen(body_s);
    char head[256];
    int hl = snprintf(head, sizeof head,
                      "POST /completion HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                      "Connection: close\r\n\r\n", n);
    if (send_all(fd, head, (size_t)hl) || send_all(fd, body_s, n)) {
        kl_socket_close(fd);
        return;
    }
    char buf[1024];
    while (kl_socket_read(fd, buf, sizeof buf, NULL, 0) > 0) {}
    kl_socket_close(fd);
}

static char g_self_exe[1024];
static char g_self_dir[1024];

// Pick a free port near the engine port that is not already assigned to an
// earlier replica in this batch or to another resident model.
static int pick_worker_port(const int *used, int nused) {
    int start = g_kc.port + 1;
    for (int p = start; p < start + 400; p++) {
        int clash = 0;
        for (int j = 0; j < nused; j++) if (used[j] == p) { clash = 1; break; }
        if (!clash) {
            kl_mutex_lock(state_mtx());
            for (int i = 0; i < ENG_MAX_MODELS && !clash; i++) {
                if (!g_res[i].used) continue;
                for (int k = 0; k < g_res[i].nworkers; k++)
                    if (g_res[i].workers[k].port == p) { clash = 1; break; }
            }
            kl_mutex_unlock(state_mtx());
        }
        if (!clash && ku_port_free(p)) return p;
    }
    return -1;
}

// Start g_want_workers tools/serve replicas for `path` in the reserved slot
// `m`; returns 0 when every worker answers, -1 otherwise (started children
// are stopped and the slot is released). Caller holds g_ctl_mtx.
static int backend_start(EngModel *m, const char *path, int ctx) {
    int group = g_group_devices[0] != 0;
    int want = group ? 1 : g_want_workers;
    if (want < 1) want = 1;
    if (want > ENG_MAX_WORKERS) want = ENG_MAX_WORKERS;

    char bin[1200], ctx_s[16];
    if (kl_platform_exe_sibling(g_self_exe, "serve", bin, sizeof bin) != 0) {
        fprintf(stderr, "engine: cannot locate serve executable\n");
        return -1;
    }
    snprintf(ctx_s, sizeof ctx_s, "%d", ctx);

    long pids[ENG_MAX_WORKERS];
    int ports[ENG_MAX_WORKERS];
    int np = 0;
    uint64_t t0 = now_ms();
    for (int i = 0; i < want; i++) {
        int port = pick_worker_port(ports, np);
        if (port < 0) {
            fprintf(stderr, "engine: no free backend port near %d\n", g_kc.port);
            goto fail;
        }
        char port_s[16];
        snprintf(port_s, sizeof port_s, "%d", port);
        const char *env_set[6];
        int ne = 0;
        if (kc_backend_cpu(&g_kc)) env_set[ne++] = "KLLM_CPU=1";
        const char *env_unset[4] = { NULL, NULL, NULL, NULL };
        int nu = 0;
        char device_env[32] = "";
        char group_env[128] = "";
        char split_env[96] = "";
        if (group) {
            snprintf(group_env, sizeof group_env, "KLLM_DEVICES=%s",
                     g_group_devices);
            env_set[ne++] = group_env;
            if (g_group_split[0]) {
                snprintf(split_env, sizeof split_env, "KLLM_SPLIT=%s",
                         g_group_split);
                env_set[ne++] = split_env;
            }
            // A group worker must not inherit a single-card pin or stale cuts.
            env_unset[nu++] = "KLLM_DEVICE";
            env_unset[nu++] = "KLLM_SPLIT";
        } else if (g_ndevices > 0) {
            snprintf(device_env, sizeof device_env, "KLLM_DEVICE=%d",
                     g_devices[i % g_ndevices]);
            env_set[ne++] = device_env;
            env_unset[nu++] = "KLLM_DEVICES";
            env_unset[nu++] = "KLLM_SPLIT";
        }
        env_set[ne] = NULL;
        char *args[] = { bin, "--model", (char *)path, "--port", port_s,
                         "--ctx", ctx_s, NULL };
        KlProcSpec pspec = { 0 };
        pspec.argv = (const char *const *)args;
        pspec.env_set = ne ? env_set : NULL;
        pspec.env_unset = env_unset[0] ? env_unset : NULL;
        pspec.close_extra_fds = 1;
        long pid = 0;
        char eerr[160] = "";
        if (kl_process_start(&pspec, &pid, eerr, sizeof eerr) != 0) {
            fprintf(stderr, "engine: cannot start backend %d: %s\n", i,
                    eerr[0] ? eerr : "unknown error");
            goto fail;
        }
        pids[np] = pid;
        ports[np] = port;
        np++;
    }

    kl_mutex_lock(state_mtx());
    for (int i = 0; i < np; i++) {
        m->workers[i].pid = pids[i];
        m->workers[i].port = ports[i];
        m->workers[i].active = 0;
    }
    m->nworkers = np;
    m->state = ENG_LOADING;
    m->load_t0 = now_ms();
    m->loaded_at = 0;
    m->expire = 0;
    kl_cond_broadcast(state_cv());
    kl_mutex_unlock(state_mtx());

    if (group)
        fprintf(stderr, "engine: loading %s (%d ctx) as layer-split group [%s]%s%s, first :%d (pid %ld)\n",
                path, ctx, g_group_devices,
                g_group_split[0] ? " cuts " : "",
                g_group_split[0] ? g_group_split : "", ports[0], pids[0]);
    else
        fprintf(stderr, "engine: loading %s (%d ctx) with %d worker(s), first :%d (pid %ld)\n",
                path, ctx, np, ports[0], pids[0]);
    int ready[ENG_MAX_WORKERS] = {0};
    int nready = 0;
    int cancelled = 0;
    int failed = 0;
    while (now_ms() - t0 < 180000) {
        if (kl_atomic_load(&g_cancel_load) || g_done) { cancelled = 1; break; }
        for (int i = 0; i < np; i++) {
            if (ready[i]) continue;
            int st;
            if (kl_process_try_wait(pids[i], &st) == 1) {
                fprintf(stderr, "engine: serve worker %d for %s exited during load (pid %ld)\n",
                        i, path, pids[i]);
                failed = 1;
                break;
            }
            if (child_ready(ports[i])) { ready[i] = 1; nready++; }
        }
        if (failed) break;
        if (nready == np) {
            long long ms = (long long)(now_ms() - t0);
            kl_mutex_lock(state_mtx());
            m->state = ENG_READY;
            m->loaded_at = time(NULL);
            m->last_used = m->loaded_at;
            m->last_load_ms = ms;
            m->expire = g_idle > 0 ? time(NULL) + g_idle : 0;
            kl_cond_broadcast(state_cv());
            kl_mutex_unlock(state_mtx());
            fprintf(stderr, "engine: loaded %s with %d worker(s) (first :%d, pid %ld, %.1fs)\n",
                    path, np, ports[0], pids[0], (double)ms / 1000.0);
            child_registry_write(path);
            warm_worker_briefly(ports[0]);
            return 0;
        }
        kl_sleep_ms(100);
    }
    if (cancelled) fprintf(stderr, "engine: load cancelled for %s\n", path);
    stop_pids(pids, np);
    kl_mutex_lock(state_mtx());
    memset(m, 0, sizeof *m);
    kl_cond_broadcast(state_cv());
    kl_mutex_unlock(state_mtx());
    return -1;

fail:
    stop_pids(pids, np);
    kl_mutex_lock(state_mtx());
    memset(m, 0, sizeof *m);
    kl_cond_broadcast(state_cv());
    kl_mutex_unlock(state_mtx());
    return -1;
}

// Load `path` if it is not resident yet. Other resident models are kept when
// there is a free slot and they are evicted oldest-idle-first only when the
// pool is full or when the new model does not fit alongside them (VRAM/RAM
// budget is enforced by the backend, so a failed load triggers one eviction
// retry if an idle model is available). Caller holds g_ctl_mtx.
static int load_model_locked(const char *path, int ctx, char *err, size_t errcap) {
    kl_mutex_lock(state_mtx());
    EngModel *exist = res_find_locked(path);
    if (exist && exist->state == ENG_READY) {
        if (g_idle > 0) exist->expire = time(NULL) + g_idle;
        exist->last_used = time(NULL);
        kl_mutex_unlock(state_mtx());
        return 0;
    }
    if (exist && exist->state == ENG_LOADING) {
        kl_mutex_unlock(state_mtx());
        snprintf(err, errcap, "model is already loading");
        return -1;
    }
    kl_mutex_unlock(state_mtx());

    int retried = 0;
    for (;;) {
        if (kl_atomic_load(&g_cancel_load) || g_done) {
            snprintf(err, errcap, "load cancelled");
            return -1;
        }
        int count = 0, has_idle = 0;
        kl_mutex_lock(state_mtx());
        for (int i = 0; i < ENG_MAX_MODELS; i++) {
            if (!g_res[i].used) continue;
            count++;
            if (g_res[i].state == ENG_READY && g_res[i].active == 0)
                has_idle = 1;
        }
        kl_mutex_unlock(state_mtx());
        if (count >= g_max_models) {
            if (!evict_oldest_idle()) {
                snprintf(err, errcap,
                         "model pool is full (%d resident, all busy)", count);
                return -1;
            }
        }
        kl_mutex_lock(state_mtx());
        EngModel *m = res_free_locked();
        if (!m) {
            kl_mutex_unlock(state_mtx());
            snprintf(err, errcap, "model pool is full");
            return -1;
        }
        memset(m, 0, sizeof *m);
        m->used = 1;
        m->state = ENG_LOADING;
        m->ctx = ctx;
        m->last_used = time(NULL);
        m->load_t0 = now_ms();
        snprintf(m->path, sizeof m->path, "%s", path);
        kl_cond_broadcast(state_cv());
        kl_mutex_unlock(state_mtx());

        if (backend_start(m, path, ctx) == 0)
            return 0;
        if (kl_atomic_load(&g_cancel_load) || g_done) {
            snprintf(err, errcap, "load cancelled");
            return -1;
        }
        if (!retried && has_idle && evict_oldest_idle()) {
            retried = 1;
            continue;
        }
        snprintf(err, errcap, "failed to load %s", path);
        return -1;
    }
}

// Reserve a ready worker for one request on `path`; waits while the model is
// being loaded by another connection instead of failing immediately.
static int model_acquire(const char *path, int *out_port, char *err, size_t errcap) {
    for (;;) {
        kl_mutex_lock(state_mtx());
        EngModel *m = res_find_locked(path);
        if (m && m->state == ENG_READY && m->nworkers > 0) {
            int best = -1;
            for (int i = 0; i < m->nworkers; i++)
                if (best < 0 || m->workers[i].active < m->workers[best].active)
                    best = i;
            if (best >= 0) {
                m->workers[best].active++;
                m->active++;
                m->last_used = time(NULL);
                *out_port = m->workers[best].port;
                kl_mutex_unlock(state_mtx());
                return 0;
            }
        }
        if (m && m->state == ENG_LOADING) {
            kl_cond_wait_until(state_cv(), state_mtx(), kl_platform_mono_ms() + 500);
            kl_mutex_unlock(state_mtx());
            if (g_done) {
                snprintf(err, errcap, "engine stopping");
                return -1;
            }
            continue;
        }
        kl_mutex_unlock(state_mtx());

        kl_mutex_lock(ctl_mtx());
        kl_mutex_lock(state_mtx());
        m = res_find_locked(path);
        int ready = m && m->state == ENG_READY;
        int loading = m && m->state == ENG_LOADING;
        int ctx = m ? m->ctx : 0;
        kl_mutex_unlock(state_mtx());
        if (ready || loading) {
            kl_mutex_unlock(ctl_mtx());
            continue;
        }
        if (ctx <= 1) ctx = g_kc.ctx;
        int rc = load_model_locked(path, ctx, err, errcap);
        kl_mutex_unlock(ctl_mtx());
        if (rc) return -1;
    }
}

// Release the replica identified by `port` after its proxied request ends.
static void backend_release(int port, const char *resolved) {
    kl_mutex_lock(state_mtx());
    EngModel *m = res_find_locked(resolved);
    if (m) {
        for (int i = 0; i < m->nworkers; i++) {
            if (m->workers[i].port == port) {
                if (m->workers[i].active > 0) m->workers[i].active--;
                break;
            }
        }
        if (m->active > 0) m->active--;
        m->last_used = time(NULL);
        if (g_idle > 0 && m->state == ENG_READY && m->active == 0)
            m->expire = time(NULL) + g_idle;
        kl_cond_broadcast(state_cv());
    }
    kl_mutex_unlock(state_mtx());
}

static void set_expire_for(const char *path, int have_ka, long ka) {
    kl_mutex_lock(state_mtx());
    EngModel *m = res_find_locked(path);
    if (m && m->state == ENG_READY) {
        if (have_ka) {
            if (ka < 0) m->expire = 0;
            else if (ka == 0) m->expire = time(NULL);
            else m->expire = time(NULL) + ka;
        } else if (g_idle > 0) {
            m->expire = time(NULL) + g_idle;
        }
        kl_cond_broadcast(state_cv());
    }
    kl_mutex_unlock(state_mtx());
}

// --------------------------------------------------------------- proxying

static int proxy(KlSocket cfd, int method, const char *target, const char *body,
                 size_t blen, int bport) {
    KlSocket bfd = connect_local(bport);
    if (bfd == KL_SOCKET_INVALID)
        return http_reply(cfd, 502, "Bad Gateway", "{\"error\":\"backend down\"}\n");
    char head[4096];
    int n = snprintf(head, sizeof head,
        "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n",
        method ? "POST" : "GET", target, blen);
    if (send_all(bfd, head, (size_t)n) || (blen && send_all(bfd, body, blen))) {
        kl_socket_close(bfd);
        return http_reply(cfd, 502, "Bad Gateway", "{\"error\":\"backend write failed\"}\n");
    }

    int rc = 0;
    char buf[16384];
    for (;;) {
        KlSocketPoll p[2] = {
            { bfd, KL_SOCKET_POLL_READ, 0 },
            { cfd, KL_SOCKET_POLL_READ, 0 },
        };
        int pr = kl_socket_poll(p, 2, 500, NULL, 0);
        if (pr < 0) { rc = -1; break; }
        if (g_done) { rc = -1; break; }
        if (p[0].revents & (KL_SOCKET_POLL_READ | KL_SOCKET_POLL_HUP |
                            KL_SOCKET_POLL_ERR)) {
            long r = kl_socket_read(bfd, buf, sizeof buf, NULL, 0);
            if (r <= 0) { if (r < 0) rc = -1; break; }
            if (send_all(cfd, buf, (size_t)r)) { rc = -1; break; }
        }
        if (p[1].revents & (KL_SOCKET_POLL_HUP | KL_SOCKET_POLL_ERR)) {
            rc = -1; break;
        }
    }
    kl_socket_close(bfd);
    return rc;
}

// --------------------------------------------------------------- control API

static void tags_json(KlSocket fd) {
    kl_mutex_lock(models_mtx());
    scan_models();
    size_t cap = 256 + (size_t)g_nent * 512, n = 0;
    char *b = malloc(cap);
    if (!b) {
        kl_mutex_unlock(models_mtx());
        http_reply(fd, 500, "Error", "{\"error\":\"oom\"}\n");
        return;
    }
    bprintf(b, cap, &n, "{\"models\":[");
    for (int i = 0; i < g_nent; i++) {
        char nm[600];
        json_esc(nm, sizeof nm, g_ent[i].name);
        bprintf(b, cap, &n, "%s{\"name\":\"%s\",\"model\":\"%s\",\"size\":%llu}",
                i ? "," : "", nm, nm, g_ent[i].size);
    }
    bprintf(b, cap, &n, "]}\n");
    kl_mutex_unlock(models_mtx());
    http_reply(fd, 200, "OK", b);
    free(b);
}

static void ps_json(KlSocket fd) {
    ResRow rows[ENG_MAX_MODELS];
    int nr = res_snapshot(rows, ENG_MAX_MODELS);
    size_t cap = 512 + (size_t)ENG_MAX_MODELS * 1600, n = 0;
    char *b = malloc(cap);
    if (!b) { http_reply(fd, 500, "Error", "{\"error\":\"oom\"}\n"); return; }
    bprintf(b, cap, &n, "{\"models\":[");
    for (int i = 0; i < nr; i++) {
        char name[300] = "";
        model_name_of_path(rows[i].path, name, sizeof name);
        char nm[700], pj[2200], exp[64] = "never";
        json_esc(nm, sizeof nm, name);
        json_esc(pj, sizeof pj, rows[i].path);
        if (rows[i].state == ENG_READY && rows[i].expire > 0) {
            struct tm tmv;
            kl_time_utc(rows[i].expire, &tmv);
            strftime(exp, sizeof exp, "%Y-%m-%dT%H:%M:%SZ", &tmv);
        }
        const char *st = rows[i].state == ENG_LOADING ? "loading" : "ready";
        bprintf(b, cap, &n,
                "%s{\"name\":\"%s\",\"model\":\"%s\",\"path\":\"%s\","
                "\"size_vram\":0,\"active_requests\":%d,\"workers\":%d,"
                "\"expires_at\":\"%s\",\"state\":\"%s\"}",
                i ? "," : "", nm, nm, pj, rows[i].active, rows[i].nworkers,
                rows[i].state == ENG_READY ? exp : "loading", st);
    }
    bprintf(b, cap, &n, "]}\n");
    http_reply(fd, 200, "OK", b);
    free(b);
}

static void status_json(KlSocket fd) {
    EngSnap s;
    snap_get(&s);
    const char *st = s.state == ENG_LOADING ? "loading" :
                     s.state == ENG_READY ? "ready" : "idle";
    char name[300] = "";
    if (s.path[0]) model_name_of_path(s.path, name, sizeof name);
    char dname[300] = "";
    if (s.default_model[0]) model_name_of_path(s.default_model, dname, sizeof dname);

    char mj[2300], pj[2300], dj[1200], dnj[700], hj[300], mdj[1200];
    jstr(mj, sizeof mj, name);
    jstr(pj, sizeof pj, s.path);
    jstr(dj, sizeof dj, s.default_model);
    jstr(dnj, sizeof dnj, dname);
    jstr(hj, sizeof hj, g_host);
    jstr(mdj, sizeof mdj, g_kc.model_dir);

    size_t cap = 32768, n = 0;
    char *b = malloc(cap);
    if (!b) { http_reply(fd, 500, "Error", "{\"error\":\"oom\"}\n"); return; }
    long long elapsed = 0;
    if (s.state == ENG_LOADING && s.load_t0) elapsed = (long long)(now_ms() - s.load_t0);
    char exp[32] = "null", loaded[32] = "null";
    if (s.state == ENG_READY && s.expire > 0) snprintf(exp, sizeof exp, "%lld", (long long)s.expire);
    if (s.state == ENG_READY && s.loaded_at > 0) snprintf(loaded, sizeof loaded, "%lld", (long long)s.loaded_at);
    char wpids[512] = "", wports[512] = "", wact[512] = "";
    for (int i = 0; i < s.nworkers && i < ENG_MAX_WORKERS; i++) {
        char one[64];
        snprintf(one, sizeof one, "%s%d", i ? "," : "", s.worker_pids[i]);
        strncat(wpids, one, sizeof wpids - strlen(wpids) - 1);
        snprintf(one, sizeof one, "%s%d", i ? "," : "", s.worker_ports[i]);
        strncat(wports, one, sizeof wports - strlen(wports) - 1);
        snprintf(one, sizeof one, "%s%d", i ? "," : "", s.worker_active[i]);
        strncat(wact, one, sizeof wact - strlen(wact) - 1);
    }
    bprintf(b, cap, &n,
        "{\"engine\":\"running\",\"pid\":%d,\"port\":%d,\"host\":%s,"
        "\"state\":\"%s\",\"model\":%s,\"model_path\":%s,"
        "\"model_dir\":%s,\"default_model\":%s,\"default_name\":%s,"
        "\"ctx\":%d,\"idle_sec\":%d,\"expires_at\":%s,\"loaded_at\":%s,"
        "\"load_elapsed_ms\":%lld,\"last_load_ms\":%lld,\"active_requests\":%d,"
        "\"backend_pid\":%d,\"backend_port\":%d,"
        "\"workers\":%d,\"pool_workers\":%d,"
        "\"worker_pids\":[%s],\"worker_ports\":[%s],\"worker_active\":[%s],"
        "\"resident_models\":%d,\"max_models\":%d,\"models\":[",
        (int)kl_process_id(), g_kc.port, hj, st, mj, pj, mdj, dj, dnj,
        g_kc.ctx, g_idle, exp, loaded, elapsed, s.last_load_ms, s.active,
        s.child, s.port, s.nworkers, g_want_workers, wpids, wports, wact,
        s.resident, g_max_models);
    ResRow rows[ENG_MAX_MODELS];
    int nr = res_snapshot(rows, ENG_MAX_MODELS);
    for (int i = 0; i < nr; i++) {
        char rname[300] = "", rnj[700], rpj[2200], rexp[32] = "null", rload[32] = "null";
        model_name_of_path(rows[i].path, rname, sizeof rname);
        jstr(rnj, sizeof rnj, rname);
        jstr(rpj, sizeof rpj, rows[i].path);
        if (rows[i].state == ENG_READY && rows[i].expire > 0)
            snprintf(rexp, sizeof rexp, "%lld", (long long)rows[i].expire);
        if (rows[i].state == ENG_READY && rows[i].loaded_at > 0)
            snprintf(rload, sizeof rload, "%lld", (long long)rows[i].loaded_at);
        bprintf(b, cap, &n,
                "%s{\"name\":%s,\"path\":%s,\"state\":\"%s\",\"active_requests\":%d,"
                "\"workers\":%d,\"expires_at\":%s,\"loaded_at\":%s}",
                i ? "," : "", rnj, rpj,
                rows[i].state == ENG_LOADING ? "loading" : "ready",
                rows[i].active, rows[i].nworkers, rexp, rload);
    }
    bprintf(b, cap, &n, "]}\n");
    http_reply(fd, 200, "OK", b);
    free(b);
}

// POST /api/kepler/load — load a model now (switching from the current one).
static void handle_kepler_load(KlSocket c, const char *body, size_t blen) {
    char want[512] = "", resolved[1024] = "";
    if (!json_model(body, blen, want, sizeof want)) {
        reply_error_json(c, 400, "Bad Request", "model is required");
        return;
    }
    if (resolve_model(want, resolved, sizeof resolved)) {
        char msg[700];
        snprintf(msg, sizeof msg, "model '%s' not found in %s", want, g_kc.model_dir);
        reply_error_json(c, 404, "Not Found", msg);
        return;
    }
    int want_ctx = 0;
    json_int_field(body, blen, "ctx", &want_ctx);
    // A new explicit load cancels an older load still in progress.
    kl_atomic_store(&g_cancel_load, 1);
    kl_mutex_lock(ctl_mtx());
    kl_atomic_store(&g_cancel_load, 0);
    int ctx = want_ctx > 1 ? want_ctx : g_kc.ctx;
    if (want_ctx > 1) g_kc.ctx = want_ctx;
    char err[1024] = "";
    if (load_model_locked(resolved, ctx, err, sizeof err)) {
        kl_mutex_unlock(ctl_mtx());
        reply_error_json(c, 500, "Error", err);
        return;
    }
    long long lms = 0;
    kl_mutex_lock(state_mtx());
    EngModel *m = res_find_locked(resolved);
    if (m) lms = m->last_load_ms;
    kl_mutex_unlock(state_mtx());
    kl_mutex_unlock(ctl_mtx());
    char name[300];
    model_name_of_path(resolved, name, sizeof name);
    char nj[700], pj[2200], b[4096];
    json_esc(nj, sizeof nj, name);
    json_esc(pj, sizeof pj, resolved);
    snprintf(b, sizeof b,
             "{\"status\":\"loaded\",\"model\":\"%s\",\"name\":\"%s\",\"path\":\"%s\",\"load_ms\":%lld}\n",
             nj, nj, pj, lms);
    http_reply(c, 200, "OK", b);
}

// POST /api/kepler/unload — drop one resident model (or all when no model is
// named) but keep the engine up.
static void handle_kepler_unload(KlSocket c, const char *body, size_t blen) {
    char want[512] = "", resolved[1024] = "";
    if (json_model(body, blen, want, sizeof want) &&
        resolve_model(want, resolved, sizeof resolved)) {
        char msg[700];
        snprintf(msg, sizeof msg, "model '%s' not found in %s", want, g_kc.model_dir);
        reply_error_json(c, 404, "Not Found", msg);
        return;
    }
    // Cancel an in-progress load instead of waiting for it to finish first.
    kl_atomic_store(&g_cancel_load, 1);
    kl_mutex_lock(ctl_mtx());
    kl_atomic_store(&g_cancel_load, 0);
    int resident = 0, found = 0;
    char first_path[1024] = "";
    kl_mutex_lock(state_mtx());
    for (int i = 0; i < ENG_MAX_MODELS; i++) {
        if (!g_res[i].used) continue;
        if (!resident) snprintf(first_path, sizeof first_path, "%s", g_res[i].path);
        resident++;
        if (want[0] && !strcmp(g_res[i].path, resolved)) found = 1;
    }
    kl_mutex_unlock(state_mtx());
    if (!resident) {
        kl_mutex_unlock(ctl_mtx());
        http_reply(c, 200, "OK", "{\"status\":\"not_loaded\",\"model\":null}\n");
        return;
    }
    if (want[0] && !found) {
        char loaded[300], e1[700], e2[600], b[1500];
        model_name_of_path(first_path, loaded, sizeof loaded);
        json_esc(e1, sizeof e1, want);
        json_esc(e2, sizeof e2, loaded);
        snprintf(b, sizeof b, "{\"error\":\"model '%s' is not loaded (loaded: '%s')\"}\n",
                 e1, e2);
        kl_mutex_unlock(ctl_mtx());
        http_reply(c, 409, "Conflict", b);
        return;
    }
    char name[300] = "", path[1024] = "";
    for (;;) {
        EngModel *m = NULL;
        kl_mutex_lock(state_mtx());
        for (int i = 0; i < ENG_MAX_MODELS; i++) {
            if (!g_res[i].used) continue;
            if (want[0] && strcmp(g_res[i].path, resolved)) continue;
            m = &g_res[i];
            break;
        }
        if (m) {
            snprintf(path, sizeof path, "%s", m->path);
            model_name_of_path(m->path, name, sizeof name);
            fprintf(stderr, "engine: unloading %s on request\n", m->path);
        }
        kl_mutex_unlock(state_mtx());
        if (!m) break;
        res_unload_locked(m);
        if (want[0]) break;
    }
    kl_mutex_unlock(ctl_mtx());
    char nj[700], pj[2200], b[4096];
    json_esc(nj, sizeof nj, name);
    json_esc(pj, sizeof pj, path);
    snprintf(b, sizeof b, "{\"status\":\"unloaded\",\"model\":\"%s\",\"name\":\"%s\",\"path\":\"%s\"}\n",
             nj, nj, pj);
    http_reply(c, 200, "OK", b);
}

// POST /api/kepler/default — switch what an empty model field resolves to.
static void handle_kepler_default(KlSocket c, const char *body, size_t blen) {
    char want[512] = "", resolved[1024] = "";
    if (!json_model(body, blen, want, sizeof want)) {
        reply_error_json(c, 400, "Bad Request", "model is required");
        return;
    }
    if (resolve_model(want, resolved, sizeof resolved)) {
        char msg[700];
        snprintf(msg, sizeof msg, "model '%s' not found in %s", want, g_kc.model_dir);
        reply_error_json(c, 404, "Not Found", msg);
        return;
    }
    kl_mutex_lock(state_mtx());
    snprintf(g_default_model, sizeof g_default_model, "%s", resolved);
    kl_mutex_unlock(state_mtx());
    char name[300], nj[700], pj[2200], b[4096];
    model_name_of_path(resolved, name, sizeof name);
    json_esc(nj, sizeof nj, name);
    json_esc(pj, sizeof pj, resolved);
    snprintf(b, sizeof b, "{\"status\":\"ok\",\"default\":\"%s\",\"name\":\"%s\"}\n", pj, nj);
    http_reply(c, 200, "OK", b);
}

// --------------------------------------------------------------- registry

static void write_registry(void) {
    if (!g_reg[0]) return;
    FILE *f = fopen(g_reg, "w");
    if (!f) return;
    long me = kl_process_id();
    fprintf(f, "pid=%ld\nhost=%s\nport=%d\nstarted=%lld\nproc_start=%llu\n", me, g_host,
            g_kc.port, (long long)time(NULL), kl_process_start_id(me));
    fclose(f);
}

// --------------------------------------------------------------- compat API

static void props_json(KlSocket fd) {
    EngSnap s;
    snap_get(&s);
    const char *path = NULL;
    if (s.state == ENG_READY && s.path[0]) path = s.path;
    else if (s.default_model[0]) path = s.default_model;
    else path = g_kc.model;
    char name[300] = "";
    if (path && *path) model_name_of_path(path, name, sizeof name);
    int ctx = g_kc.ctx > 0 ? g_kc.ctx : 8192;
    char pj[2300], nj[700], mdj[1200], b[4096];
    jstr(pj, sizeof pj, path ? path : "");
    jstr(nj, sizeof nj, name);
    jstr(mdj, sizeof mdj, g_kc.model_dir);
    snprintf(b, sizeof b,
             "{\"n_ctx\":%d,\"model_path\":%s,\"model_alias\":%s,"
             "\"model_dir\":%s,"
             "\"default_generation_settings\":{\"n_ctx\":%d},\"total_slots\":1}\n",
             ctx, pj, nj, mdj, ctx);
    http_reply(fd, 200, "OK", b);
}

// Stop every resident model's workers. Caller holds g_ctl_mtx or is exiting.
static void backend_stop_all(void) {
    for (;;) {
        EngModel *m = NULL;
        kl_mutex_lock(state_mtx());
        for (int i = 0; i < ENG_MAX_MODELS; i++)
            if (g_res[i].used) { m = &g_res[i]; break; }
        kl_mutex_unlock(state_mtx());
        if (!m) break;
        res_unload_locked(m);
    }
}

// Resolve and load the model for one proxied request, then stream the reply.
// Caller has already parsed the request body.
static void proxy_with_model(KlSocket c, int method, const char *target,
                             const char *body, size_t blen, const char *want,
                             int update_keepalive) {
    char resolved[1024] = "";
    if (resolve_model(want, resolved, sizeof resolved)) {
        char msg[700];
        snprintf(msg, sizeof msg, "model '%s' not found in %s", want, g_kc.model_dir);
        reply_error_json(c, 404, "Not Found", msg);
        return;
    }
    char err[1024] = "";
    int bport = 0;
    if (model_acquire(resolved, &bport, err, sizeof err)) {
        reply_error_json(c, 500, "Error", err);
        return;
    }
    proxy(c, method, target, body, blen, bport);
    backend_release(bport, resolved);
    if (update_keepalive) {
        long ka = 0;
        if (json_keep_alive(body, blen, &ka))
            set_expire_for(resolved, 1, ka);
        else
            set_expire_for(resolved, 0, 0);
    }
}

// --------------------------------------------------------------- clients

typedef struct { KlSocket fd; } ClientArg;

static void *client_thread(void *arg) {
    ClientArg *ca = arg;
    KlSocket c = ca->fd;
    free(ca);
    ku_sock_timeouts(c);

    char head[8192], target[1024];
    if (read_header(c, head, sizeof head) < 0) { kl_socket_close(c); return NULL; }
    int method;
    if (parse_req_line(head, &method, target, sizeof target) < 0) {
        kl_socket_close(c);
        return NULL;
    }
    long cl = content_length(head);
    char *body = NULL; size_t blen = 0;
    if (read_body(c, &body, &blen, cl) < 0) { kl_socket_close(c); return NULL; }

    char *q = strchr(target, '?');
    char path[1024];
    snprintf(path, sizeof path, "%s", target);
    if (q) path[q - target] = 0;

    if (!strcmp(path, "/api/version") && method == 0) {
        http_reply(c, 200, "OK", "{\"version\":\"0.0.1\"}\n");
    } else if (!strcmp(path, "/api/tags") && method == 0) {
        tags_json(c);
    } else if (!strcmp(path, "/api/ps") && method == 0) {
        ps_json(c);
    } else if (!strcmp(path, "/api/kepler/status") && method == 0) {
        status_json(c);
    } else if (!strcmp(path, "/api/kepler/load") && method == 1) {
        handle_kepler_load(c, body, blen);
    } else if (!strcmp(path, "/api/kepler/unload") && method == 1) {
        handle_kepler_unload(c, body, blen);
    } else if (!strcmp(path, "/api/kepler/default") && method == 1) {
        handle_kepler_default(c, body, blen);
    } else if (!strcmp(path, "/props") && method == 0) {
        props_json(c);
    } else if ((!strcmp(path, "/tokenize") || !strcmp(path, "/completion") ||
                !strcmp(path, "/api/kepler/snapshot/save") ||
                !strcmp(path, "/api/kepler/snapshot/load")) && method == 1) {
        char want[512] = "";
        json_model(body, blen, want, sizeof want);
        proxy_with_model(c, method, target, body, blen, want, 0);
    } else if (!strcmp(path, "/api/show")) {
        char want[512] = "", resolved[1024] = "";
        json_model(body, blen, want, sizeof want);
        if (resolve_model(want, resolved, sizeof resolved)) {
            char msg[700];
            snprintf(msg, sizeof msg, "model '%s' not found in %s", want, g_kc.model_dir);
            reply_error_json(c, 404, "Not Found", msg);
        } else {
            KcPlan pl;
            if (kc_plan_meta(resolved, &g_kc, &pl)) {
                http_reply(c, 500, "Error", "{\"error\":\"cannot read the GGUF header\"}\n");
            } else {
                char b[1024];
                snprintf(b, sizeof b,
                    "{\"model\":\"%s\",\"details\":{\"format\":\"gguf\",\"family\":\"%s\","
                    "\"families\":[\"%s\"]},\"model_info\":{\"general.architecture\":\"%s\","
                    "\"context_length\":%d,\"block_count\":%d,\"embedding_length\":%d},"
                    "\"size\":%llu,\"kepler\":{\"weights_bytes\":%llu,\"kv_bytes\":%llu,"
                    "\"state_bytes\":%llu,\"weights_mb\":%llu}}\n",
                    pl.path, pl.arch, pl.arch, pl.arch, g_kc.ctx, pl.n_layer, pl.n_embd,
                    pl.file_bytes, pl.weight_bytes, pl.kv_bytes, pl.state_bytes,
                    pl.weight_bytes >> 20);
                http_reply(c, 200, "OK", b);
            }
        }
    } else if ((!strcmp(path, "/api/generate") || !strcmp(path, "/api/chat") ||
                !strcmp(path, "/api/embed") || !strcmp(path, "/api/embeddings") ||
                !strcmp(path, "/v1/embeddings")) && method >= 0) {
        char want[512] = "";
        json_model(body, blen, want, sizeof want);
        proxy_with_model(c, method, target, body, blen, want, 1);
    } else {
        http_reply(c, 404, "Not Found", "{\"error\":\"not found\"}\n");
    }
    free(body);
    kl_socket_close(c);
    return NULL;
}

// --------------------------------------------------------------- main

static KlSocket listen_on(const char *host, int port) {
    const char *bindhost = (host && !strcmp(host, "0.0.0.0"))
                               ? "0.0.0.0" : "127.0.0.1";
    KlSocket s = KL_SOCKET_INVALID;
    if (kl_socket_tcp_listen(&s, bindhost, port, 16, NULL, NULL, 0) != 0)
        return KL_SOCKET_INVALID;
    return s;
}

// Unload every resident model whose idle deadline passed and has no active
// requests. Only one eviction pass at a time; trylock keeps the poll loop
// non-blocking.
static int try_idle_unload(void) {
    if (kl_mutex_trylock(ctl_mtx())) return 0;
    int yes = 0;
    for (;;) {
        EngModel *pick = NULL;
        time_t now = time(NULL);
        kl_mutex_lock(state_mtx());
        for (int i = 0; i < ENG_MAX_MODELS; i++) {
            EngModel *m = &g_res[i];
            if (!m->used || m->state != ENG_READY || m->active > 0) continue;
            if (!m->expire || now < m->expire) continue;
            pick = m;
            break;
        }
        kl_mutex_unlock(state_mtx());
        if (!pick) break;
        char path[1024];
        snprintf(path, sizeof path, "%s", pick->path);
        fprintf(stderr, "engine: idle, unloading %s\n", path);
        res_unload_locked(pick);
        yes = 1;
    }
    kl_mutex_unlock(ctl_mtx());
    return yes;
}

// Parse a comma-separated CUDA device list ("0,1,0"). Returns the count, 0
// for an empty string, or -1 on malformed input / too many entries.
// Comma-separated strictly positive integers (layer boundaries, KLLM_SPLIT).
static int valid_split_list(const char *s) {
    if (!s || !*s) return 0;
    const char *p = s;
    for (;;) {
        if (*p < '0' || *p > '9') return 0;
        const char *d = p;
        while (*p >= '0' && *p <= '9') p++;
        if (p - d > 6) return 0;
        long v = strtol(d, NULL, 10);
        if (v <= 0) return 0;
        if (*p == ',') {
            p++;
            if (!*p) return 0;
            continue;
        }
        return *p == 0;
    }
}

static int parse_device_list(const char *text, int *out, int max) {
    if (!text || !*text) return 0;
    const char *p = text;
    int n = 0;
    for (;;) {
        if (*p < '0' || *p > '9') return -1;
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p || v < 0 || v > 1023 || n >= max) return -1;
        out[n++] = (int)v;
        if (*end == ',') {
            p = end + 1;
            if (!*p) return -1;
            continue;
        }
        if (*end == 0) break;
        return -1;
    }
    return n;
}

int main(int argc, char **argv) {
    kc_defaults(&g_kc);
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--config") && i + 1 < argc) kl_env_set("KEPLER_CONFIG", argv[++i]);
    kc_load_default(&g_kc);
    kc_export_kv(&g_kc);
    snprintf(g_default_model, sizeof g_default_model, "%s", g_kc.model);

    snprintf(g_host, sizeof g_host, "%s", g_kc.host);
    int workers_set = 0;
    const char *ew = getenv("KEPLER_ENGINE_WORKERS");
    if (ew && *ew) {
        char *e = NULL;
        long v = strtol(ew, &e, 10);
        if (e == ew || *e || v < 1 || v > ENG_MAX_WORKERS) {
            fprintf(stderr, "engine: KEPLER_ENGINE_WORKERS must be 1..%d\n", ENG_MAX_WORKERS);
            return 1;
        }
        g_want_workers = (int)v;
        workers_set = 1;
    }
    const char *ed = getenv("KEPLER_ENGINE_DEVICES");
    if (ed && *ed) {
        int n = parse_device_list(ed, g_devices, ENG_MAX_WORKERS);
        if (n <= 0) {
            fprintf(stderr, "engine: KEPLER_ENGINE_DEVICES must be a comma-separated device list\n");
            return 1;
        }
        g_ndevices = n;
        if (!workers_set) g_want_workers = n;
    }
    const char *egd = getenv("KEPLER_ENGINE_GROUP_DEVICES");
    if (egd && *egd) {
        int tmp[ENG_MAX_WORKERS];
        if (parse_device_list(egd, tmp, ENG_MAX_WORKERS) < 2) {
            fprintf(stderr, "engine: KEPLER_ENGINE_GROUP_DEVICES must list at least two CUDA devices\n");
            return 1;
        }
        snprintf(g_group_devices, sizeof g_group_devices, "%s", egd);
    }
    const char *egs = getenv("KEPLER_ENGINE_GROUP_SPLIT");
    if (egs && *egs) {
        if (!valid_split_list(egs)) {
            fprintf(stderr, "engine: KEPLER_ENGINE_GROUP_SPLIT must be a comma-separated list of layer counts\n");
            return 1;
        }
        snprintf(g_group_split, sizeof g_group_split, "%s", egs);
    }
    const char *emm = getenv("KEPLER_ENGINE_MAX_MODELS");
    if (emm && *emm) {
        char *e = NULL;
        long v = strtol(emm, &e, 10);
        if (e != emm && !*e && v >= 1 && v <= ENG_MAX_MODELS) g_max_models = (int)v;
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printf("usage: engine [--host H] [--port N] [--ctx N] [--idle SEC]"
                   " [--max-models N] [--workers N] [--devices LIST]"
                   " [--group-devices LIST] [--split LIST]"
                   " [--config F]\n");
            return 0;
        }
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) snprintf(g_host, sizeof g_host, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) g_kc.port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ctx") && i + 1 < argc) g_kc.ctx = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--idle") && i + 1 < argc) g_idle = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-models") && i + 1 < argc) {
            char *e = NULL;
            long v = strtol(argv[++i], &e, 10);
            if (e == argv[i] || *e || v < 1 || v > ENG_MAX_MODELS) {
                fprintf(stderr, "engine: --max-models must be 1..%d\n", ENG_MAX_MODELS);
                return 1;
            }
            g_max_models = (int)v;
        }
        else if (!strcmp(argv[i], "--workers") && i + 1 < argc) {
            char *e = NULL;
            long v = strtol(argv[++i], &e, 10);
            if (e == argv[i] || *e || v < 1 || v > ENG_MAX_WORKERS) {
                fprintf(stderr, "engine: --workers must be 1..%d\n", ENG_MAX_WORKERS);
                return 1;
            }
            g_want_workers = (int)v;
            workers_set = 1;
        } else if (!strcmp(argv[i], "--devices") && i + 1 < argc) {
            int n = parse_device_list(argv[++i], g_devices, ENG_MAX_WORKERS);
            if (n <= 0) {
                fprintf(stderr, "engine: --devices must be a comma-separated device list\n");
                return 1;
            }
            g_ndevices = n;
            if (!workers_set) g_want_workers = n;
        } else if (!strcmp(argv[i], "--group-devices") && i + 1 < argc) {
            int tmp[ENG_MAX_WORKERS];
            const char *gl = argv[++i];
            int n = parse_device_list(gl, tmp, ENG_MAX_WORKERS);
            if (n < 2) {
                fprintf(stderr, "engine: --group-devices needs at least two CUDA devices\n");
                return 1;
            }
            snprintf(g_group_devices, sizeof g_group_devices, "%s", gl);
        } else if (!strcmp(argv[i], "--split") && i + 1 < argc) {
            const char *sl = argv[++i];
            if (!valid_split_list(sl)) {
                fprintf(stderr, "engine: --split must be a comma-separated list of layer counts\n");
                return 1;
            }
            snprintf(g_group_split, sizeof g_group_split, "%s", sl);
        }
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) i++;
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) { /* handled by kepler */ i++; }
        else { fprintf(stderr, "engine: unknown arg %s\n", argv[i]); return 1; }
    }

    if (g_group_devices[0]) {
        if (g_ndevices > 0) {
            fprintf(stderr, "engine: --group-devices cannot be combined with --devices\n");
            return 1;
        }
        if (g_want_workers > 1) {
            fprintf(stderr, "engine: --group-devices uses one group worker; do not combine with --workers > 1\n");
            return 1;
        }
        g_want_workers = 1;
    } else if (g_group_split[0]) {
        fprintf(stderr, "engine: --split requires --group-devices\n");
        return 1;
    }

    if (kl_platform_self_exe(g_self_exe, sizeof g_self_exe) != 0) {
        fprintf(stderr, "engine: cannot locate my executable\n");
        return 1;
    }
    char dir[1024];
    if (kl_path_dirname(g_self_exe, dir, sizeof dir) != 0 ||
        !strcmp(dir, ".")) {
        fprintf(stderr, "engine: bad executable path\n");
        return 1;
    }
    snprintf(g_self_dir, sizeof g_self_dir, "%s", dir);

    char data[1024];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", data,
                            sizeof data) != 0)
        snprintf(data, sizeof data, "%s/.local/share/kepler", kl_home());
    snprintf(g_reg, sizeof g_reg, "%s/engine.json", data);
    snprintf(g_runs, sizeof g_runs, "%s/runs", data);
    kl_mkdir_p(g_runs);

    kl_signal_ignore_pipe();
    (void)kl_signal_set_stop(handle_signal);

    g_srv = listen_on(g_host, g_kc.port);
    if (g_srv == KL_SOCKET_INVALID) {
        fprintf(stderr, "engine: cannot listen on %s:%d\n", g_host, g_kc.port);
        return 1;
    }
    write_registry();
    char grp_msg[128] = "";
    if (g_group_devices[0])
        snprintf(grp_msg, sizeof grp_msg, " (group %s)", g_group_devices);
    fprintf(stderr, "engine: listening on %s:%d, model dir %s, idle %ds, workers %d%s, max models %d\n",
            g_host, g_kc.port, g_kc.model_dir, g_idle, g_want_workers,
            grp_msg, g_max_models);
    if (getenv("NOTIFY_SOCKET")) {
        char nerr[256] = "";
        if (sd_notify_send("READY=1", nerr, sizeof nerr) != 0)
            fprintf(stderr, "engine: cannot notify systemd: %s\n",
                    nerr[0] ? nerr : "send failed");
    }

    while (!g_done) {
        KlSocketPoll pfd = { g_srv, KL_SOCKET_POLL_READ, 0 };
        int pr = kl_socket_poll(&pfd, 1, 500, NULL, 0);
        if (pr < 0) break;
        if (g_done) break;
        if (pr == 0) { try_idle_unload(); continue; }
        if (!(pfd.revents & KL_SOCKET_POLL_READ)) continue;
        KlSocket c = KL_SOCKET_INVALID;
        if (kl_socket_accept(g_srv, &c, NULL, 0) != 0) continue;
        ClientArg *ca = malloc(sizeof *ca);
        if (!ca) { kl_socket_close(c); continue; }
        ca->fd = c;
        KlThread *th = kl_thread_start(client_thread, ca, NULL, 0);
        if (!th) {
            free(ca);
            kl_socket_close(c);
            continue;
        }
        kl_thread_detach(th);
    }

    sd_notify_send("STOPPING=1", NULL, 0);
    if (g_reg[0]) kl_file_remove(g_reg, NULL, 0);
    kl_socket_close(g_srv);
    kl_atomic_store(&g_cancel_load, 1);
    kl_mutex_lock(ctl_mtx());
    backend_stop_all();
    kl_mutex_unlock(ctl_mtx());
    fprintf(stderr, "engine: stopped\n");
    return 0;
}
