// kepler.h — public C API of libkepler.
//
// This is the header embedders should include. It pulls in the two other
// public headers (runtime.h for the engine, sampler.h for token selection)
// and adds the library/version entry points.
//
// Stage 0: one Runtime is one model plus one session. The model/session/
// device split and a stable ABI arrive in stage 1; until then treat this
// header as source-compatible, not ABI-frozen.
#ifndef KEPLER_H
#define KEPLER_H

#include <stddef.h>
#include <stdint.h>

#include "sampler.h"
#include "runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

// Encoded as MAJOR*10000 + MINOR*100 + PATCH. Bumped on any ABI change.
#define KEPLER_API_VERSION 0

// Human-readable library version, e.g. "0.1.0".
const char *kepler_version(void);

// Same as the KEPLER_API_VERSION macro, for callers that only have the .so.
int kepler_api_version(void);

#ifdef __cplusplus
}
#endif

#endif // KEPLER_H
