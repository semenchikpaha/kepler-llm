// kl_atomic.h — one-int atomic helpers for cancellation flags and counters.
//
// C11 <stdatomic.h>/_Atomic is available in GCC and Clang (and MinGW), but
// MSVC's C compiler does not implement C11 atomics. On MSVC use the Win32
// interlocked intrinsics; both backends expose the same tiny API for the
// relaxed int flags/counters used by the queue, session cancel and engine.
#ifndef KLLM_KL_ATOMIC_H
#define KLLM_KL_ATOMIC_H

#if defined(_MSC_VER)
#include <intrin.h>
typedef long KlAtomicInt;
static __forceinline int kl_atomic_load(const KlAtomicInt *p) {
    return (int)_InterlockedCompareExchange((volatile long *)(void *)p, 0, 0);
}
static __forceinline void kl_atomic_store(KlAtomicInt *p, int v) {
    _InterlockedExchange((volatile long *)p, (long)v);
}
static __forceinline void kl_atomic_init(KlAtomicInt *p, int v) {
    _InterlockedExchange((volatile long *)p, (long)v);
}
static __forceinline int kl_atomic_fetch_add(KlAtomicInt *p, int v) {
    return (int)_InterlockedExchangeAdd((volatile long *)p, (long)v);
}
static __forceinline int kl_atomic_fetch_sub(KlAtomicInt *p, int v) {
    return (int)_InterlockedExchangeAdd((volatile long *)p, -(long)v);
}
static __forceinline int kl_atomic_compare_exchange(KlAtomicInt *p,
                                                    int *expected,
                                                    int desired) {
    long prev = _InterlockedCompareExchange((volatile long *)p,
                                            (long)desired, (long)*expected);
    if (prev == (long)*expected) return 1;
    *expected = (int)prev;
    return 0;
}
#else
#include <stdatomic.h>
typedef _Atomic int KlAtomicInt;
static inline int kl_atomic_load(const KlAtomicInt *p) {
    return atomic_load(p);
}
static inline void kl_atomic_store(KlAtomicInt *p, int v) {
    atomic_store(p, v);
}
static inline void kl_atomic_init(KlAtomicInt *p, int v) {
    atomic_init(p, v);
}
static inline int kl_atomic_fetch_add(KlAtomicInt *p, int v) {
    return atomic_fetch_add(p, v);
}
static inline int kl_atomic_fetch_sub(KlAtomicInt *p, int v) {
    return atomic_fetch_sub(p, v);
}
static inline int kl_atomic_compare_exchange(KlAtomicInt *p,
                                             int *expected, int desired) {
    return atomic_compare_exchange_weak(p, expected, desired);
}
#endif

#endif
