// sensor_sim.h — deterministic simulated sensors for hardware-free tests.
//
// Emits observation envelopes through the same SensorEvent path detectors
// use, driven by a virtual wall clock so TTL/dedup/window scenarios are
// reproducible without cameras, microphones or models.
#ifndef KLLM_SENSOR_SIM_H
#define KLLM_SENSOR_SIM_H

#include "sensor_event.h"
#include "sensor_registry.h"

#define SENSOR_SIM_DEFAULT_START_MS 1700000000000LL

typedef struct {
    long long now_ms;         // virtual wall clock in ms
    unsigned long long seq;   // per-simulator sequence/frame counter
} SensorSim;

void sensor_sim_init(SensorSim *sim, long long start_wall_ms);
void sensor_sim_advance(SensorSim *sim, long long delta_ms);

// Emit one deterministic observation from a registered sensor (by id/alias).
// Muted, disabled and private-zone sensors are refused. The event uses the
// simulator's virtual wall/mono time, increments seq/frame_id and is NOT
// stored in fast memory (the sentinel decides that). Returns 0 on success,
// -1 with err filled otherwise.
int sensor_sim_emit(SensorSim *sim, const SensorRegistry *reg,
                    const char *id_or_alias, const char *modality,
                    const char *type, float confidence, const char *detail,
                    SensorEvent *out, char *err, size_t cap);

#endif // KLLM_SENSOR_SIM_H
