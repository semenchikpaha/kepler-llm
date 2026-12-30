// deliberator.h — deterministic policy layer above the sentinel (the third
// processing level in §15.8).
//
// The sentinel hands over a frozen escalation window; the deliberator decides
// what to do:
//   - user found (person in the window or a fresh matching presence hint):
//     announce through the nearest speaker and open a direct microphone for
//     a follow-up dialogue;
//   - user not found: announce through every available speaker and notify the
//     configured contact (call + message).
//
// Speakers and microphones are looked up in the sensor registry by kind
// ("speaker", "mic") and zone, respecting the same mute/private kill-switches
// as capture. Actual TTS, microphone capture and call/message delivery are
// injected through DeliberatorHooks so the policy is testable without
// hardware and can be driven by the daemon or a local simulator alike.
#ifndef KLLM_DELIBERATOR_H
#define KLLM_DELIBERATOR_H

#include "presence.h"
#include "sentinel.h"
#include "sensor_registry.h"

#define DELIBERATOR_TARGET_MAX   96
#define DELIBERATOR_NAME_MAX     PRESENCE_NAME_MAX
#define DELIBERATOR_USER_ZONE_MAX SENSOR_ZONE_MAX
#define DELIBERATOR_MESSAGE_MAX  512
#define DELIBERATOR_SPEAKERS_MAX SENSOR_MAX

typedef enum {
    DELIB_SPEAK_NONE = 0,
    DELIB_SPEAK_NEAREST = 1,
    DELIB_SPEAK_ALL = 2
} DeliberatorSpeakerScope;

typedef enum {
    DELIB_USER_NONE = 0,
    DELIB_USER_WINDOW = 1,   // person/face event inside the escalation window
    DELIB_USER_PRESENCE = 2  // fresh camera/voice presence snapshot
} DeliberatorUserSource;

typedef struct {
    char owner_name[DELIBERATOR_NAME_MAX];   // empty = any person counts
    char contact_target[DELIBERATOR_TARGET_MAX]; // default "owner"
    int mic_capture_sec;                     // default 8
    float user_confidence;                   // default 0.4
    int require_owner_match;                 // 1 = only owner_name counts
} DeliberatorPolicy;

typedef struct {
    char escalation_id[SENTINEL_ESC_ID_MAX];
    int notify;                             // 0 = ignore, 1 = act
    int severity;
    char category[SENTINEL_CATEGORY_MAX];
    int user_found;
    DeliberatorUserSource user_source;
    char user_name[DELIBERATOR_NAME_MAX];
    char user_zone[DELIBERATOR_USER_ZONE_MAX];
    DeliberatorSpeakerScope speaker_scope;
    char speaker[DELIBERATOR_NAME_MAX];      // nearest speaker alias (if any)
    char speakers[DELIBERATOR_SPEAKERS_MAX][DELIBERATOR_NAME_MAX];
    int nspeakers;
    int mic_capture;
    char mic[DELIBERATOR_NAME_MAX];
    char mic_zone[DELIBERATOR_USER_ZONE_MAX];
    int mic_seconds;
    int contact_call;
    int contact_message;
    char contact_target[DELIBERATOR_TARGET_MAX];
    char message[DELIBERATOR_MESSAGE_MAX];
    int model_used;                         // 1 when model advice was applied
} DeliberatorDecision;

// Optional model-backed review (large deliberator model). `notify` is -1
// when the advisor leaves the deterministic decision unchanged, else 0/1.
// Routing (speakers, mic, contact target) is always deterministic. For
// safety-critical categories the advisor cannot suppress the alert or remove
// the deterministic message: notify stays 1 and a model message is appended.
typedef struct {
    int notify;
    char message[DELIBERATOR_MESSAGE_MAX];
} DeliberatorModelAdvice;

typedef int (*DeliberatorModelFn)(const SensorRegistry *reg,
                                  const SentinelEscalation *esc,
                                  const PresenceSnapshot *presence,
                                  const DeliberatorDecision *base,
                                  void *ctx,
                                  DeliberatorModelAdvice *advice);

// Injected side effects. Each returns 0 on success and <0 on failure.
typedef struct {
    int (*speak)(const char *speaker, const char *text, void *ctx);
    int (*capture_mic)(const char *mic, int seconds, void *ctx);
    int (*notify)(int is_call, const char *target, const char *text,
                  void *ctx);
} DeliberatorHooks;

typedef struct {
    int spoken;
    int mic_started;
    int messages;
    int calls;
    int failures;
    char error[192];
} DeliberatorReport;

void deliberator_policy_default(DeliberatorPolicy *p);

// Pure decision: inspect the escalation window and optional presence snapshot
// (may be NULL) and fill a deterministic action plan. `now_ms` is used for
// presence freshness (<=0 uses the wall clock). Returns 0 on success, -1 on
// invalid arguments with err filled.
int deliberator_decide(const SensorRegistry *reg,
                       const SentinelEscalation *esc,
                       const PresenceSnapshot *presence, long long now_ms,
                       const DeliberatorPolicy *policy,
                       DeliberatorDecision *out, char *err, size_t cap);

int deliberator_decide_ex(const SensorRegistry *reg,
                          const SentinelEscalation *esc,
                          const PresenceSnapshot *presence, long long now_ms,
                          const DeliberatorPolicy *policy,
                          DeliberatorModelFn model, void *model_ctx,
                          DeliberatorDecision *out, char *err, size_t cap);

// Decide and run hooks: speaks the message to selected speakers, opens the
// direct microphone when a user is present, and sends call/message otherwise.
// Hooks may be NULL; missing hooks are counted as neither success nor failure
// (the decision still records what should happen). Returns 0 when every
// present hook succeeded, -1 on failure with report->error filled.
int deliberator_execute(const SensorRegistry *reg,
                        const SentinelEscalation *esc,
                        const PresenceSnapshot *presence, long long now_ms,
                        const DeliberatorPolicy *policy,
                        const DeliberatorHooks *hooks, void *ctx,
                        DeliberatorDecision *decision, DeliberatorReport *report,
                        char *err, size_t cap);

int deliberator_execute_ex(const SensorRegistry *reg,
                           const SentinelEscalation *esc,
                           const PresenceSnapshot *presence, long long now_ms,
                           const DeliberatorPolicy *policy,
                           DeliberatorModelFn model, void *model_ctx,
                           const DeliberatorHooks *hooks, void *ctx,
                           DeliberatorDecision *decision,
                           DeliberatorReport *report, char *err, size_t cap);

// One concise source-tagged line describing an escalation window, suitable for
// a deliberator prompt. Returns 1 when written, 0 when empty, -1 on error.
int deliberator_escalation_note(const SensorRegistry *reg,
                                const SentinelEscalation *esc, char *out,
                                size_t cap);

#endif // KLLM_DELIBERATOR_H
