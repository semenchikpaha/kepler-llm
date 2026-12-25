// kl_queue.c — see kl_queue.h.
#include "kl_queue.h"

#include "kl_platform.h"
#include <stdlib.h>
#include <string.h>
#include "clocksub.h"

// Re-check cancellation at least this often even if nobody calls wake().
#define QUEUE_SLICE_MS 250

struct KlQueue {
    KlMutex *mu;
    KlCond  *cv;
    KlQueueNode    *head, *tail;
    int             active;      // slot held by someone
    int             waiters;     // linked nodes not including the holder
};

// Called with mu held. The node may be anywhere: its owner gives up while
// waiters ahead of it are still queued.
static void unlink_node(KlQueue *q, KlQueueNode *node) {
    KlQueueNode *prev = NULL, *cur = q->head;
    while (cur && cur != node) { prev = cur; cur = cur->next; }
    if (!cur) return;
    if (prev) prev->next = cur->next;
    else      q->head = cur->next;
    if (q->tail == cur) q->tail = prev;
    node->next = NULL;
    node->queued = 0;
}

KlQueue *kl_queue_new(void) {
    KlQueue *q = calloc(1, sizeof *q);
    if (!q) return NULL;
    q->mu = kl_mutex_new();
    q->cv = kl_cond_new();
    if (!q->mu || !q->cv) {
        kl_mutex_free(q->mu);
        kl_cond_free(q->cv);
        free(q);
        return NULL;
    }
    return q;
}

void kl_queue_free(KlQueue *q) {
    if (!q) return;
    kl_cond_free(q->cv);
    kl_mutex_free(q->mu);
    free(q);
}

int kl_queue_acquire(KlQueue *q, KlQueueNode *node,
                     long long deadline_ms, const KlAtomicInt *cancel) {
    if (!q || !node) return KLQ_EINVAL;
    node->next = NULL;
    node->granted = 0;
    node->queued = 0;

    kl_mutex_lock(q->mu);
    if (cancel && kl_atomic_load(cancel)) {
        kl_mutex_unlock(q->mu);
        return KLQ_CANCELED;
    }
    if (deadline_ms && kllm_mono_ms() >= deadline_ms) {
        kl_mutex_unlock(q->mu);
        return KLQ_TIMEOUT;
    }

    node->queued = 1;
    if (q->tail) q->tail->next = node; else q->head = node;
    q->tail = node;
    q->waiters++;

    // Idle queue: take the slot without a round trip through the condvar.
    if (!q->active) {
        q->head = node->next;
        if (!q->head) q->tail = NULL;
        node->next = NULL;
        node->queued = 0;
        node->granted = 1;
        q->active = 1;
        q->waiters--;
        kl_mutex_unlock(q->mu);
        return KLQ_OK;
    }

    for (;;) {
        if (node->granted) {
            q->waiters--;
            kl_mutex_unlock(q->mu);
            return KLQ_OK;
        }
        if (cancel && kl_atomic_load(cancel)) {
            unlink_node(q, node);
            q->waiters--;
            kl_mutex_unlock(q->mu);
            return KLQ_CANCELED;
        }
        long long now = kllm_mono_ms();
        if (deadline_ms && now >= deadline_ms) {
            unlink_node(q, node);
            q->waiters--;
            kl_mutex_unlock(q->mu);
            return KLQ_TIMEOUT;
        }
        long long slice = QUEUE_SLICE_MS;
        if (deadline_ms && deadline_ms - now < slice) slice = deadline_ms - now;
        kl_cond_wait_until(q->cv, q->mu, now + slice);
    }
}

void kl_queue_release(KlQueue *q) {
    if (!q) return;
    kl_mutex_lock(q->mu);
    if (q->head) {
        KlQueueNode *n = q->head;
        q->head = n->next;
        if (!q->head) q->tail = NULL;
        n->next = NULL;
        n->queued = 0;
        n->granted = 1;          // ownership passes directly to the next waiter
        kl_cond_broadcast(q->cv);
    } else {
        q->active = 0;
    }
    kl_mutex_unlock(q->mu);
}

void kl_queue_wake(KlQueue *q) {
    if (!q) return;
    kl_mutex_lock(q->mu);
    kl_cond_broadcast(q->cv);
    kl_mutex_unlock(q->mu);
}

int kl_queue_waiters(KlQueue *q) {
    if (!q) return 0;
    kl_mutex_lock(q->mu);
    int n = q->waiters;
    kl_mutex_unlock(q->mu);
    return n;
}
