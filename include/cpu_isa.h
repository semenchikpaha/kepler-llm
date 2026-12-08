#ifndef CPU_ISA_H
#define CPU_ISA_H

// Host CPU instruction-set level, detected once via CPUID.
//
// This is the selection point for per-ISA kernels: a build may carry several
// target("...") variants of a hot loop, and the dispatcher asks here which one
// the running CPU can execute. Today only the SSE4.1 variants exist; AVX/AVX2/
// AVX-512 are reported so kernels can be added and selected without changing
// call sites, and so `--version`-style diagnostics can say what was chosen.
//
// The value is the highest level the *hardware* supports. A kernel is only
// safe to call if its own compile-time target is at or below this level.
enum qf_isa {
    QF_ISA_SCALAR = 0,   // no SIMD beyond baseline
    QF_ISA_SSE41  = 1,   // SSE4.1 + SSSE3 (maddubs/cvtepi8)
    QF_ISA_AVX    = 2,   // AVX1 (256-bit float, VEX-encoded 128-bit integer)
    QF_ISA_AVX2   = 3,   // AVX2 (256-bit integer) + FMA
    QF_ISA_AVX512F = 4,  // AVX-512 Foundation
};

// Cached hardware level. KLLM_CPU_ISA=sse41|avx|avx2|avx512|scalar caps it,
// for reproducing a lower-tier dispatch on a faster machine.
enum qf_isa qf_isa_detect(void);

const char *qf_isa_name(enum qf_isa isa);

// True when the hardware level is at least `isa`.
int qf_isa_at_least(enum qf_isa isa);

#endif
