// idle_gate.c — see idle_gate.h. A mutex/condvar quiet-period gate.
#include "idle_gate.h"

#include "kl_platform.h"
#include <stdlib.h>
#include "clocksub.h"

struct IdlePrewarmGate {
    KlMutex *mu;
    KlCond  *cv;
    long long quiet_ms;
    long long last_end_ms;     // CLOCK_MONOTONIC stamp of the last end
    int       fg;              // active foreground requests
    int       stopped;
};

static long long add_ms(long long base, long long delta) {
    if (delta <= 0) return base;
    if (base > (long long)1 << 60) return base;
    long long sum = base + delta;
    return sum < base ? base : sum;
}

IdlePrewarmGate *idle_gate_new(long long quiet_ms) {
    if (quiet_ms < 0) quiet_ms = 0;
    IdlePrewarmGate *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->mu = kl_mutex_new();
    g->cv = kl_cond_new();
    if (!g->mu || !g->cv) {
        kl_mutex_free(g->mu);
        kl_cond_free(g->cv);
        free(g);
        return NULL;
    }
    g->quiet_ms = quiet_ms;
    g->last_end_ms = kllm_mono_ms();
    return g;
}

void idle_gate_free(IdlePrewarmGate *g) {
    if (!g) return;
    kl_cond_free(g->cv);
    kl_mutex_free(g->mu);
    free(g);
}

void idle_gate_foreground_begin(IdlePrewarmGate *g) {
    if (!g) return;
    kl_mutex_lock(g->mu);
    g->fg++;
    kl_cond_broadcast(g->cv);
    kl_mutex_unlock(g->mu);
}

void idle_gate_foreground_end(IdlePrewarmGate *g) {
    if (!g) return;
    kl_mutex_lock(g->mu);
    if (g->fg > 0 && --g->fg == 0) g->last_end_ms = kllm_mono_ms();
    kl_cond_broadcast(g->cv);
    kl_mutex_unlock(g->mu);
}

static int open_locked(const IdlePrewarmGate *g, long long now) {
    return !g->stopped && g->fg == 0 &&
           now >= add_ms(g->last_end_ms, g->quiet_ms);
}

int idle_gate_open(IdlePrewarmGate *g) {
    if (!g) return 0;
    kl_mutex_lock(g->mu);
    int o = open_locked(g, kllm_mono_ms());
    kl_mutex_unlock(g->mu);
    return o;
}

int idle_gate_busy(IdlePrewarmGate *g) {
    if (!g) return 0;
    kl_mutex_lock(g->mu);
    int b = g->fg > 0;
    kl_mutex_unlock(g->mu);
    return b;
}

long long idle_gate_remaining_ms(IdlePrewarmGate *g) {
    if (!g) return 0;
    kl_mutex_lock(g->mu);
    long long now = kllm_mono_ms();
    long long rem;
    if (g->fg > 0) rem = -1;
    else {
        long long at = add_ms(g->last_end_ms, g->quiet_ms);
        rem = at > now ? at - now : 0;
    }
    kl_mutex_unlock(g->mu);
    return rem;
}

int idle_gate_wait(IdlePrewarmGate *g, long long wait_ms) {
    if (!g) return 0;
    kl_mutex_lock(g->mu);
    long long deadline = wait_ms < 0 ? -1 : add_ms(kllm_mono_ms(), wait_ms);
    for (;;) {
        if (g->stopped) { kl_mutex_unlock(g->mu); return 0; }
        long long now = kllm_mono_ms();
        if (open_locked(g, now)) { kl_mutex_unlock(g->mu); return 1; }
        if (deadline >= 0 && now >= deadline) {
            kl_mutex_unlock(g->mu);
            return 0;
        }
        if (g->fg > 0) {
            if (deadline < 0) kl_cond_wait(g->cv, g->mu);
            else kl_cond_wait_until(g->cv, g->mu, deadline);
        } else {
            long long at = add_ms(g->last_end_ms, g->quiet_ms);
            if (deadline >= 0 && deadline < at) at = deadline;
            kl_cond_wait_until(g->cv, g->mu, at);
        }
    }
}

void idle_gate_stop(IdlePrewarmGate *g) {
    if (!g) return;
    kl_mutex_lock(g->mu);
    g->stopped = 1;
    kl_cond_broadcast(g->cv);
    kl_mutex_unlock(g->mu);
}

int idle_gate_stopped(IdlePrewarmGate *g) {
    if (!g) return 1;
    kl_mutex_lock(g->mu);
    int s = g->stopped;
    kl_mutex_unlock(g->mu);
    return s;
}
