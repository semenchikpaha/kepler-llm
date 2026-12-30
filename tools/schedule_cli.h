// schedule_cli.h — `kepler schedule` and `kepler daemon` frontends.
//
// The reminder store, repeat/catch-up logic and notification delivery live
// in agent_schedule.c. This module parses argv, formats human/JSON results
// and runs the foreground daemon loop around agent_schedule_run().
#ifndef KLLM_SCHEDULE_CLI_H
#define KLLM_SCHEDULE_CLI_H

#include "perception_engine.h"
#include "sensor_ingest.h"
#include "sensor_model.h"
#include "schedule_speak.h"

// `kepler schedule <subcommand> ...`; argv[0] is the subcommand.
// `json` comes from the global --json flag. Returns a process exit code.
int schedule_cmd(int argc, char **argv, int json);

// `kepler daemon [--interval SEC] [--speak] [--camera] [--json]`; foreground
// loop. `camera_backend` overrides the perception backend for tests; NULL
// opens the installed YuNet/SFace heads.
int schedule_daemon_cmd_ex(int argc, char **argv, int json,
                           const PerceptionBackend *camera_backend);
int schedule_daemon_cmd(int argc, char **argv, int json);

// Callback invoked for every escalated event after the deliberator ran.
typedef void (*DaemonSensorSinkFn)(const SensorIngestOutcome *out, void *ctx);

// One daemon-owned sensor tick (`kepler daemon --sensors`): drain detector
// events from the inbox through sentinel -> deliberator (model advisors +
// hooks), purge expired fast events and consolidate old ones into long-term
// memory episodes. `speakq` feeds the native TTS queue; when `hooks` is NULL
// the real daemon hooks (TTS, microphone capture, desktop notifications) are
// used. `model` NULL initializes advisors from the environment. Returns 0 on
// success, -1 with *err set (must be freed) on store errors.
int schedule_daemon_sensors_tick_ex(long long now_ms, SchedSpeakQueue *speakq,
                                    const SensorModel *model,
                                    const DeliberatorHooks *hooks, void *hooks_ctx,
                                    DaemonSensorSinkFn sink, void *sink_ctx,
                                    SensorIngestBatch *batch, char **err);
int schedule_daemon_sensors_tick(long long now_ms, char **err);

// `kepler planner [--month YYYY-MM] [--out FILE] [--open] [--json]`;
// self-contained HTML dashboard of reminders, triggers, queue and history.
int planner_cmd(int argc, char **argv, int json);

#endif // KLLM_SCHEDULE_CLI_H
