// kepler.c — library identity. The real work lives in runtime.c and the
// model/GPU sources; this file only exists so a loader can verify which
// libkepler it opened without creating a model first.
#include "kepler.h"

#ifndef KEPLER_VERSION
#define KEPLER_VERSION "0.1.0"
#endif

const char *kepler_version(void) { return KEPLER_VERSION; }

int kepler_api_version(void) { return KEPLER_API_VERSION; }
