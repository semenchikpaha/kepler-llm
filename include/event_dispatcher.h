// event_dispatcher.h — deterministic event router for the daemon runtime.
//
// Incoming events (sensor escalations, camera observations, reminders, user
// questions, background jobs, remote requests) are classified once, assigned
// a risk level and either handled on a model-free fast path or queued as a
// bounded autonomous agent task. Safety-critical categories can never be
// downgraded from the deterministic fast path.
//
// The module is pure: side effects (agent queue enqueue, fast-path action)
// are injected through EventDispatcherOps, so classification, cooldown and
// budget envelopes are testable without a model or hardware. The daemon wires
// ops to its queue and speech/notification hooks.
#ifndef KLLM_EVENT_DISPATCHER_H
#define KLLM_EVENT_DISPATCHER_H

#include <stddef.h>

#define EVENT_DISPATCH_TASK_ID_MAX 48
#define EVENT_DISPATCH_REASON_MAX 96
#define EVENT_DISPATCH_PROMPT_MAX 2048
#define EVENT_DISPATCH_TASK_KEY_MAX 96
#define EVENT_DISPATCH_COOLDOWN_SLOTS 32
#define EVENT_DISPATCH_AUTONOMOUS_POLICY_MAX 24

typedef enum {
    EVENT_SRC_SENSOR = 0,
    EVENT_SRC_CAMERA,
    EVENT_SRC_REMINDER,
    EVENT_SRC_QUEUE,
    EVENT_SRC_USER,
    EVENT_SRC_REMOTE
} EventSource;

typedef enum {
    EVENT_CLASS_QUESTION = 0,
    EVENT_CLASS_COMMAND,      // stop / quieter fast command
    EVENT_CLASS_REMINDER,
    EVENT_CLASS_DANGER,       // safety-critical smoke/fire/water/fall/intrusion
    EVENT_CLASS_CAMERA,
    EVENT_CLASS_BACKGROUND,
    EVENT_CLASS_REMOTE
} EventClass;

typedef enum {
    DISPATCH_DROP = 0,        // ignored (disabled agent path or policy block)
    DISPATCH_FAST_RECORD,     // record only, no model
    DISPATCH_FAST_NOTIFY,     // deterministic reminder/notification
    DISPATCH_FAST_SAFETY,     // deterministic safety action, never an agent task
    DISPATCH_FAST_STOP,       // stop/quieter command
    DISPATCH_AGENT,           // enqueue bounded autonomous agent task
    DISPATCH_CONFIRM          // requires explicit user confirmation first
} DispatchAction;

typedef enum {
    DISPATCH_RISK_READ = 0,
    DISPATCH_RISK_WRITE,
    DISPATCH_RISK_REMOTE
} DispatchRisk;

typedef struct {
    int max_steps;
    int max_substeps;
    int max_model_requests;
    int max_tool_calls;
    long long max_ms;
} DispatchBudget;

typedef struct {
    int agent_enabled;         // default 1: non-safety escalations may queue a task
    int max_steps;             // default 4
    int max_substeps;          // default 8
    int max_model_requests;    // default 4
    int max_tool_calls;        // default 6
    long long max_ms;          // default 120000
    long long cooldown_ms;     // per event key, default 30000
} EventDispatcherConfig;

typedef struct {
    EventSource source;
    const char *type;          // event type / sentinel category
    const char *zone;
    const char *sensor_id;
    const char *text;          // concise detail/message
    int safety_critical;       // 1 for smoke/fire/water/fall/intrusion
    float confidence;
    long long wall_ms;
} DispatchEvent;

typedef struct {
    EventClass cls;
    DispatchAction action;
    DispatchRisk risk;
    int requires_confirmation;
    int agent_enabled;
    DispatchBudget budget;
    char reason[EVENT_DISPATCH_REASON_MAX];
} DispatchPlan;

typedef struct {
    DispatchPlan plan;
    long long queue_id;        // queue task id when action was DISPATCH_AGENT
    char task_id[EVENT_DISPATCH_TASK_ID_MAX];
    int suppressed;            // 1 when cooldown suppressed an agent task
    int fast_invoked;          // 1 when the fast-path callback ran
} DispatchResult;

typedef struct {
    int (*enqueue_agent)(void *ctx, const char *task_id, const char *prompt,
                         const DispatchBudget *budget,
                         long long *queue_id_out, char *err, size_t cap);
    int (*on_fast_path)(void *ctx, const DispatchPlan *plan,
                        const DispatchEvent *ev);
} EventDispatcherOps;

typedef struct {
    char key[EVENT_DISPATCH_TASK_KEY_MAX];
    long long last_ms;
} EventDispatchCooldown;

typedef struct {
    EventDispatcherConfig cfg;
    EventDispatcherOps ops;
    void *ops_ctx;
    unsigned long long seq;
    EventDispatchCooldown cooldown[EVENT_DISPATCH_COOLDOWN_SLOTS];
    int ncooldown;
} EventDispatcher;

// Defaults: agent_enabled=1, max_steps=4, max_substeps=8, max_model_requests=4,
// max_tool_calls=6, max_ms=120000, cooldown_ms=30000.
void event_dispatcher_config_default(EventDispatcherConfig *cfg);

// Initialize with defaults (config may be NULL) and cleared cooldown/sequence.
void event_dispatcher_init(EventDispatcher *d, const EventDispatcherConfig *cfg,
                           const EventDispatcherOps *ops, void *ops_ctx);

// Read optional daemon overrides from the environment:
// KEPLER_DAEMON_AGENT_TASKS=0|off disables agent tasks, and
// KEPLER_DAEMON_AGENT_STEPS=N clamps 1..8. Returns 1 when disabled.
int event_dispatcher_config_from_env(EventDispatcherConfig *cfg);

const char *event_class_name(EventClass c);
const char *dispatch_action_name(DispatchAction a);
const char *dispatch_risk_name(DispatchRisk r);

// Pure classification. Never consults cooldown/ops. Safety-critical categories
// always map to EVENT_CLASS_DANGER + DISPATCH_FAST_SAFETY. The risk is WRITE for
// state-changing/robot-like safety actions, REMOTE for remote/external
// requests (DISPATCH_CONFIRM), and READ for local investigation.
int event_dispatcher_plan(const EventDispatcher *d, const DispatchEvent *ev,
                          DispatchPlan *plan, char *err, size_t cap);

// Build the bounded autonomous agent prompt for an EVENT_... plan. Returns the
// number of bytes written or -1.
int event_dispatcher_build_prompt(const DispatchEvent *ev,
                                  const DispatchPlan *plan, char *out,
                                  size_t cap);

// Classify and execute: agent plans call ops->enqueue_agent with the policy
// prompt and budget (deduplicated by event key inside the cooldown window);
// fast paths call ops->on_fast_path when present; DISPATCH_CONFIRM and DROP do
// not invoke either. Returns 0 on success, -1 with err filled (enqueue failure
// or invalid arguments). `now_ms <= 0` uses 0 for cooldown ordering.
int event_dispatcher_dispatch(EventDispatcher *d, const DispatchEvent *ev,
                              long long now_ms, DispatchResult *res, char *err,
                              size_t cap);

// Reset cooldown bookkeeping (tests / daemon reload).
void event_dispatcher_reset(EventDispatcher *d);

// Strict autonomous policy rules: destructive/external actions are denied while
// read-only local tools stay available; anything not listed still asks.
// Returns the rule count written to `out`.
int event_dispatcher_autonomous_policy(const char **out, int max);

#endif // KLLM_EVENT_DISPATCHER_H
