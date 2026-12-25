// cpu_isa.c — CPUID-backed host ISA detection for kernel dispatch.
#include "cpu_isa.h"
#include <stdlib.h>
#include <string.h>

#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__x86_64__) || defined(__i386__))
#define QF_HAVE_CPU_BUILTINS 1
#else
#define QF_HAVE_CPU_BUILTINS 0
#endif

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define QF_HAVE_MSVC_CPUID 1
#else
#define QF_HAVE_MSVC_CPUID 0
#endif

static enum qf_isa g_level;     // cached; 0 sentinel is a valid level
static int g_ready;

static enum qf_isa parse_cap(const char *s) {
    if (!s || !*s) return (enum qf_isa)-1;
    if (!strcmp(s, "scalar") || !strcmp(s, "0")) return QF_ISA_SCALAR;
    if (!strcmp(s, "sse41") || !strcmp(s, "sse4.1")) return QF_ISA_SSE41;
    if (!strcmp(s, "avx") || !strcmp(s, "avx1")) return QF_ISA_AVX;
    if (!strcmp(s, "avx2")) return QF_ISA_AVX2;
    if (!strcmp(s, "avx512") || !strcmp(s, "avx512f")) return QF_ISA_AVX512F;
    return (enum qf_isa)-1;
}

#if QF_HAVE_MSVC_CPUID
// MSVC has no __builtin_cpu_supports, so probe CPUID directly. AVX-class
// levels also require the OS to save the wider register state (OSXSAVE and
// the matching XCR0 bits); otherwise a kernel that uses YMM/ZMM registers
// would fault even though the silicon supports it.
static enum qf_isa msvc_isa_detect(void) {
    int r[4];
    __cpuid(r, 0);
    int max_leaf = r[0];
    if (max_leaf < 1) return QF_ISA_SCALAR;

    int l1[4];
    __cpuid(l1, 1);
    unsigned ecx = (unsigned)l1[2];
    enum qf_isa lvl = QF_ISA_SCALAR;
    if (ecx & (1u << 9)) lvl = QF_ISA_SSE41;  // SSSE3 is part of the SSE4.1 tier
    // SSE4.1 check: the floor above already implies SSSE3; require both.
    if (!((ecx & (1u << 9)) && (ecx & (1u << 19))))
        lvl = QF_ISA_SCALAR;

    int have_avx = (ecx & (1u << 27)) && (ecx & (1u << 28));  // OSXSAVE + AVX
    unsigned long long xcr0 = have_avx ? _xgetbv(0) : 0;
    int avx_state = have_avx && ((xcr0 & 0x6ull) == 0x6ull);
    if (avx_state) lvl = QF_ISA_AVX;

    if (max_leaf >= 7) {
        int l7[4];
        __cpuidex(l7, 7, 0);
        unsigned ebx = (unsigned)l7[1];
        if (avx_state && (ebx & (1u << 5)) && (ecx & (1u << 12)))
            lvl = QF_ISA_AVX2;  // AVX2 + FMA
        if (avx_state && (xcr0 & 0xE6ull) == 0xE6ull &&
            (ebx & (1u << 16)))
            lvl = QF_ISA_AVX512F;
    }
    return lvl;
}
#endif

enum qf_isa qf_isa_detect(void) {
    if (g_ready) return g_level;
    g_ready = 1;
    enum qf_isa lvl = QF_ISA_SCALAR;
#if QF_HAVE_CPU_BUILTINS
    __builtin_cpu_init();
    if (__builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("ssse3"))
        lvl = QF_ISA_SSE41;
    if (__builtin_cpu_supports("avx"))
        lvl = QF_ISA_AVX;
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma"))
        lvl = QF_ISA_AVX2;
    if (__builtin_cpu_supports("avx512f"))
        lvl = QF_ISA_AVX512F;
#elif QF_HAVE_MSVC_CPUID
    lvl = msvc_isa_detect();
#endif
    enum qf_isa cap = parse_cap(getenv("KLLM_CPU_ISA"));
    if ((int)cap >= 0 && cap < lvl) lvl = cap;
    g_level = lvl;
    return g_level;
}

const char *qf_isa_name(enum qf_isa isa) {
    switch (isa) {
    case QF_ISA_SCALAR:   return "scalar";
    case QF_ISA_SSE41:    return "sse4.1";
    case QF_ISA_AVX:      return "avx";
    case QF_ISA_AVX2:     return "avx2";
    case QF_ISA_AVX512F:  return "avx512f";
    }
    return "unknown";
}

int qf_isa_at_least(enum qf_isa isa) {
    return qf_isa_detect() >= isa;
}
