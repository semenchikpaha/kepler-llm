// par.c — persistent parallel-for pool (see par.h).
#include "par.h"
#include "kl_compat.h"
#include "kl_platform.h"
#include <stdint.h>
#include <stdlib.h>

#define PAR_MAX 8

static KlThread      *g_th[PAR_MAX];
static KlMutex       *g_mu;
static KlCond        *g_cv;
static KlMutex       *g_run_mu;
static int            g_once;
static int            g_nthr;
static int            g_started;
static int            g_stop;
static unsigned       g_gen, g_seen[PAR_MAX];
static int            g_done;
static int            g_n;
static void         (*g_fn)(void *, int);
static void          *g_arg;
static KL_THREAD_LOCAL int g_tid;

static int par_cpu_count(void) {
    long n = kl_platform_cpu_count();
    if (n > PAR_MAX) n = PAR_MAX;
    return (int)n;
}

static int par_want_threads(void) {
    int n = par_cpu_count();
    const char *e = getenv("KLLM_THREADS");
    if (e && *e) {
        n = atoi(e);
        if (n < 1) n = 1;
        if (n > PAR_MAX) n = PAR_MAX;
    }
    return n;
}

static void *par_worker(void *arg) {
    int id = (int)(intptr_t)arg;
    g_tid = id;
    kl_mutex_lock(g_mu);
    for (;;) {
        while (!g_stop && g_gen == g_seen[id])
            kl_cond_wait(g_cv, g_mu);
        if (g_stop) break;
        g_seen[id] = g_gen;
        int n = g_n;
        void (*fn)(void *, int) = g_fn;
        void *a = g_arg;
        int nthr = g_nthr;
        kl_mutex_unlock(g_mu);
        for (int i = id; i < n; i += nthr)
            fn(a, i);
        kl_mutex_lock(g_mu);
        if (++g_done == g_nthr - 1)
            kl_cond_broadcast(g_cv);
    }
    kl_mutex_unlock(g_mu);
    return NULL;
}

static void par_init(void) {
    if (g_started) return;
    g_started = 1;
    g_mu = kl_mutex_new();
    g_cv = kl_cond_new();
    g_run_mu = kl_mutex_new();
    if (!g_mu || !g_cv || !g_run_mu) { g_nthr = 1; return; }
    g_nthr = par_want_threads();
    if (g_nthr <= 1) return;
    for (int i = 1; i < g_nthr; i++) {
        g_seen[i] = 0;
        g_th[i] = kl_thread_start(par_worker, (void *)(intptr_t)i, NULL, 0);
        if (!g_th[i])
            g_nthr = i;                 // keep only the workers that started
    }
    if (g_nthr < 1) g_nthr = 1;
}

int par_threads(void) {
    kl_once(&g_once, par_init);
    return g_nthr;
}

int par_tid(void) { return g_tid; }

void par_run(int n, void (*fn)(void *, int), void *arg) {
    if (n <= 0) return;
    int nthr = par_threads();
    if (nthr <= 1 || n == 1) {
        kl_mutex_lock(g_run_mu);
        g_tid = 0;
        for (int i = 0; i < n; i++) fn(arg, i);
        kl_mutex_unlock(g_run_mu);
        return;
    }
    // The worker pool has one global job slot, so concurrent callers (for
    // example VAD on the UI thread and streaming ASR on a worker thread)
    // must run one parallel-for at a time.
    kl_mutex_lock(g_run_mu);
    kl_mutex_lock(g_mu);
    g_n = n; g_fn = fn; g_arg = arg;
    g_done = 0;
    g_gen++;
    kl_cond_broadcast(g_cv);
    kl_mutex_unlock(g_mu);

    g_tid = 0;
    for (int i = 0; i < n; i += nthr)
        fn(arg, i);

    kl_mutex_lock(g_mu);
    while (g_done != nthr - 1)
        kl_cond_wait(g_cv, g_mu);
    kl_mutex_unlock(g_mu);
    kl_mutex_unlock(g_run_mu);
}
