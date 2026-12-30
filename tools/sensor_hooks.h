// sensor_hooks.h — real side-effect hooks for the deliberator inside the
// daemon: native TTS speech queue, background microphone capture and desktop
// notifications.
//
// The policy layer (deliberator.h) stays hardware-free and testable; this
// module binds its three hooks to the daemon's speech queue, audio_capture and
// agent_desktop_notify. Call/Message notifications both go through the desktop
// notifier until a telephony backend is configured; the target is preserved in
// the notification text so the user sees who the alert was for.
#ifndef KLLM_SENSOR_HOOKS_H
#define KLLM_SENSOR_HOOKS_H

#include "deliberator.h"
#include "schedule_speak.h"

typedef struct {
    SchedSpeakQueue *speakq; // NULL: speak on a detached one-shot worker
} SensorHooksCtx;

// Fill `hooks` with the real implementations and `ctx` with the speech queue.
void sensor_hooks_init(DeliberatorHooks *hooks, SensorHooksCtx *ctx,
                       SchedSpeakQueue *speakq);

int sensor_hook_speak(const char *speaker, const char *text, void *ctx);
int sensor_hook_capture_mic(const char *mic, int seconds, void *ctx);
int sensor_hook_notify(int is_call, const char *target, const char *text,
                       void *ctx);

#endif // KLLM_SENSOR_HOOKS_H
