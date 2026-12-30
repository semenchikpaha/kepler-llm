// sensor_sim.c — see include/sensor_sim.h.
#include "sensor_sim.h"

#include <stdio.h>
#include <string.h>

void sensor_sim_init(SensorSim *sim, long long start_wall_ms) {
    if (!sim) return;
    sim->now_ms = start_wall_ms > 0 ? start_wall_ms
                                    : SENSOR_SIM_DEFAULT_START_MS;
    sim->seq = 0;
}

void sensor_sim_advance(SensorSim *sim, long long delta_ms) {
    if (!sim || delta_ms <= 0) return;
    sim->now_ms += delta_ms;
}

int sensor_sim_emit(SensorSim *sim, const SensorRegistry *reg,
                    const char *id_or_alias, const char *modality,
                    const char *type, float confidence, const char *detail,
                    SensorEvent *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!sim || !reg || !out || !id_or_alias || !*id_or_alias || !type ||
        !*type) {
        if (err) snprintf(err, cap, "invalid simulator arguments");
        return -1;
    }
    int idx = sensor_find(reg, id_or_alias);
    if (idx < 0) {
        if (err) snprintf(err, cap, "unknown simulated sensor %s", id_or_alias);
        return -1;
    }
    const SensorInfo *s = &reg->sensors[idx];
    if (sensor_is_muted(s, s->zone)) {
        if (err) snprintf(err, cap, "sensor %s is muted or in a private zone",
                          s->alias);
        return -1;
    }
    sensor_event_init(out, s, modality, type, confidence);
    out->wall_ms = sim->now_ms;
    out->mono_ms = sim->now_ms;
    out->seq = ++sim->seq;
    out->frame_id = sim->seq;
    if (detail && *detail)
        snprintf(out->detail, sizeof out->detail, "%s", detail);
    return 0;
}
