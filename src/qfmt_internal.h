// qfmt_internal.h — shared SIMD macros and host-dispatch helpers for
// qfmt.c (repack/row code) and qfmt_gemv.c (CPU GEMV).
#ifndef QFMT_INTERNAL_H
#define QFMT_INTERNAL_H
#include "qfmt.h"
#include "cpu_isa.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#if defined(__x86_64__) || defined(__i386__) || \
    (defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86)))
#include <immintrin.h>
#define QF_HAVE_SIMD 1
// The hot dots are pinned to an explicit target so a binary built with
// -mavx2 (for a newer host) still keeps a version that runs on an older one.
// Under an AVX build the target includes AVX: GCC then emits VEX-encoded
// 128-bit integer ops (same lane width, fewer register moves), which is
// bit-identical to the SSE4.1 encoding. A 256-bit integer kernel needs AVX2
// and is added separately; -mavx must not be mistaken for it.
#if defined(_MSC_VER)
// MSVC has no per-function target attribute; SSE4.1/SSSE3 intrinsics are
// emitted directly and dispatch guards them behind qf_isa_detect().
#define QF_SSE41
#elif defined(__AVX__)
#define QF_SSE41 __attribute__((target("avx,sse4.1")))
#else
#define QF_SSE41 __attribute__((target("sse4.1")))
#endif
#if defined(__AVX2__)
#define QF_HAVE_AVX2 1
#else
#define QF_HAVE_AVX2 0
#endif
// The 256-bit integer dot always carries its own target, independent of the
// build flags: a baseline (-msse4.1) binary still contains the AVX2 kernel and
// picks it only when CPUID says the host has AVX2+FMA. `make avx2` merely
// shifts the default code generation; it is not required for the kernel.
// Note: no "fma" in the target. The scalar affine terms must round exactly
// like the SSE kernel, and an FMA-capable target lets GCC contract
// `acc -= 8*s*sum` differently in the single and batched loops, which broke the
// bitwise gate between them on AVX2 hosts.
#if (defined(__GNUC__) || defined(__clang__))
#define QF_AVX2 __attribute__((target("avx2")))
#define QF_HAVE_AVX2_KERNEL 1
#define QF_AVX1 __attribute__((target("avx")))
#define QF_HAVE_AVX1_KERNEL 1
#define QF_AVX1_INLINE __attribute__((target("avx")))
#elif defined(_MSC_VER)
// MSVC has no per-function target attribute. Keep the AVX1/AVX2 kernels in
// out-of-line noinline functions so VEX instructions can never be inlined
// into the SSE2 dispatcher; the runtime qf_host_avx*() guards still decide
// which one runs. The force-inlined batch template is only called from the
// noinline AVX1 wrapper, so it needs no attribute of its own.
#define QF_AVX2 __declspec(noinline)
#define QF_HAVE_AVX2_KERNEL 1
#define QF_AVX1 __declspec(noinline)
#define QF_HAVE_AVX1_KERNEL 1
#define QF_AVX1_INLINE
#else
#define QF_AVX2
#define QF_HAVE_AVX2_KERNEL 0
#define QF_AVX1
#define QF_HAVE_AVX1_KERNEL 0
#define QF_AVX1_INLINE
#endif
#if defined(__AVX__)
#define QF_HAVE_AVX 1
#define QF_AVX __attribute__((target("avx,sse4.1")))
#else
#define QF_HAVE_AVX 0
#define QF_AVX
#endif
#else
#define QF_HAVE_SIMD 0
#define QF_HAVE_AVX 0
#define QF_HAVE_AVX2 0
#define QF_HAVE_AVX2_KERNEL 0
#define QF_HAVE_AVX1_KERNEL 0
#define QF_SSE41
#define QF_AVX
#define QF_AVX2
#define QF_AVX1
#define QF_AVX1_INLINE
#endif

#if QF_HAVE_SIMD
int qf_host_simd(void);
int qf_host_avx2(void);
int qf_host_avx1(void);
#endif

#endif
