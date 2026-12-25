// kl_compat.h — compiler compatibility shim (GCC/Clang and MSVC).
//
// Keep GNU-only spellings out of the portable sources. MSVC defines
// _MSC_VER but not __GNUC__; the MSVC build force-includes this header so
// the CRT aliases (strdup, strcasecmp, M_PI, ...) are available everywhere
// without touching call sites. GCC/Clang builds include it explicitly from
// the files that need the KL_* macros.
#ifndef KLLM_KL_COMPAT_H
#define KLLM_KL_COMPAT_H

#if defined(_MSC_VER)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _CRT_NONSTDC_NO_DEPRECATE
#define _CRT_NONSTDC_NO_DEPRECATE
#endif
#ifndef _CRT_NONSTDC_NO_WARNINGS
#define _CRT_NONSTDC_NO_WARNINGS
#endif
#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef strdup
#define strdup _strdup
#endif
#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
#endif

#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if defined(_MSC_VER)
#define KL_ALIGN(n) __declspec(align(n))
#define KL_NOINLINE __declspec(noinline)
#define KL_ALWAYS_INLINE __forceinline
#define KL_THREAD_LOCAL __declspec(thread)
#define KL_NO_VECTORIZE
#elif defined(__GNUC__) || defined(__clang__)
#define KL_ALIGN(n) __attribute__((aligned(n)))
#define KL_NOINLINE __attribute__((noinline))
#define KL_ALWAYS_INLINE inline __attribute__((always_inline))
#define KL_THREAD_LOCAL _Thread_local
#if defined(__clang__)
#define KL_NO_VECTORIZE
#else
#define KL_NO_VECTORIZE __attribute__((optimize("no-tree-vectorize")))
#endif
#else
#define KL_ALIGN(n)
#define KL_NOINLINE
#define KL_ALWAYS_INLINE inline
#define KL_THREAD_LOCAL _Thread_local
#define KL_NO_VECTORIZE
#endif

#endif
