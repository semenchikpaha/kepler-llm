// test_event_dispatcher — deterministic event router: class/risk/action plan,
// safety fast path invariant, cooldown dedup, bounded agent prompt/budget,
// remote confirmation, env overrides and autonomous policy rules.
#include "event_dispatcher.h"
#include "kl_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int ok, const char *what) {
    printf("%-64s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

typedef struct {
    int enqueues;
    int fast_calls;
    DispatchAction last_fast;
    char prompt[EVENT_DISPATCH_PROMPT_MAX];
    char task_id[EVENT_DISPATCH_TASK_ID_MAX];
    DispatchBudget budget;
    long long next_qid;
    int enqueue_fail;
    int fast_fail;
} FakeOps;

static int fake_enqueue(void *ctx, const char *task_id, const char *prompt,
                        const DispatchBudget *budget, long long *qid_out,
                        char *err, size_t cap) {
    FakeOps *f = (FakeOps *)ctx;
    if (f->enqueue_fail) {
        if (err && cap) snprintf(err, cap, "fake enqueue refused");
        return -1;
    }
    f->enqueues++;
    snprintf(f->task_id, sizeof f->task_id, "%s", task_id ? task_id : "");
    snprintf(f->prompt, sizeof f->prompt, "%s", prompt ? prompt : "");
    f->budget = *budget;
    f->next_qid = f->next_qid ? f->next_qid + 1 : 41;
    if (qid_out) *qid_out = f->next_qid;
    return 0;
}

static int fake_fast(void *ctx, const DispatchPlan *plan,
                     const DispatchEvent *ev) {
    (void)ev;
    FakeOps *f = (FakeOps *)ctx;
    if (f->fast_fail) return -1;
    f->fast_calls++;
    f->last_fast = plan->action;
    return 0;
}

static DispatchEvent base_event(EventSource src, const char *type,
                                const char *text) {
    DispatchEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.source = src;
    ev.type = type;
    ev.text = text;
    ev.zone = "hall";
    ev.sensor_id = "s-hall";
    ev.confidence = 0.9f;
    ev.wall_ms = 1800000000000LL;
    return ev;
}

int main(void) {
    FakeOps fake;
    memset(&fake, 0, sizeof fake);
    EventDispatcherOps ops = { fake_enqueue, fake_fast };
    EventDispatcher d;
    EventDispatcherConfig cfg;
    event_dispatcher_config_default(&cfg);
    check(cfg.agent_enabled == 1 && cfg.max_steps == 4 &&
              cfg.max_substeps == 8 && cfg.max_model_requests == 4 &&
              cfg.max_tool_calls == 6 && cfg.max_ms == 120000 &&
              cfg.cooldown_ms == 30000,
          "default dispatcher config has bounded agent budget");
    event_dispatcher_init(&d, &cfg, &ops, &fake);

    char err[192] = "";
    DispatchPlan plan;
    DispatchEvent ev = base_event(EVENT_SRC_SENSOR, "smoke", "kitchen smoke");
    ev.safety_critical = 1;
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_DANGER &&
              plan.action == DISPATCH_FAST_SAFETY &&
              plan.risk == DISPATCH_RISK_WRITE,
          "safety event maps to deterministic DANGER fast path");
    DispatchResult res;
    check(event_dispatcher_dispatch(&d, &ev, 1000, &res, err, sizeof err) == 0 &&
              res.plan.action == DISPATCH_FAST_SAFETY &&
              res.fast_invoked == 1 && fake.fast_calls == 1 &&
              fake.enqueues == 0 && fake.last_fast == DISPATCH_FAST_SAFETY,
          "safety fast path runs callback and never enqueues an agent task");
    // Even with agent_enabled=0 safety stays fast safety.
    EventDispatcher d_off;
    EventDispatcherConfig off = cfg;
    off.agent_enabled = 0;
    FakeOps fake_off;
    memset(&fake_off, 0, sizeof fake_off);
    EventDispatcherOps ops_off = { fake_enqueue, fake_fast };
    event_dispatcher_init(&d_off, &off, &ops_off, &fake_off);
    check(event_dispatcher_plan(&d_off, &ev, &plan, err, sizeof err) == 0 &&
              plan.action == DISPATCH_FAST_SAFETY,
          "disabling agent tasks never downgrades safety events");
    check(event_dispatcher_dispatch(&d_off, &ev, 1000, &res, err,
                                    sizeof err) == 0 &&
              fake_off.enqueues == 0 && fake_off.fast_calls == 1,
          "disabled dispatcher still fast-paths safety");

    ev = base_event(EVENT_SRC_USER, "command", "  Стоп, тише пожалуйста");
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_COMMAND &&
              plan.action == DISPATCH_FAST_STOP &&
              plan.risk == DISPATCH_RISK_READ,
          "stop/quieter command maps to the fast path");
    ev = base_event(EVENT_SRC_REMINDER, "reminder", "drink water");
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_REMINDER &&
              plan.action == DISPATCH_FAST_NOTIFY,
          "reminder remains a deterministic fast-path notification");
    ev = base_event(EVENT_SRC_CAMERA, "face_recognized", "Alice owner");
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_CAMERA &&
              plan.action == DISPATCH_FAST_RECORD &&
              plan.risk == DISPATCH_RISK_READ,
          "camera observation is recorded without a model task");
    ev = base_event(EVENT_SRC_SENSOR, "person_entered", "track=4");
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_CAMERA &&
              plan.action == DISPATCH_FAST_RECORD,
          "person sensor event routes to the camera fast path");
    ev = base_event(EVENT_SRC_REMOTE, "remote_action", "unlock door");
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_REMOTE &&
              plan.action == DISPATCH_CONFIRM && plan.requires_confirmation &&
              plan.risk == DISPATCH_RISK_REMOTE,
          "remote action requires explicit confirmation");
    fake.fast_calls = 0;
    check(event_dispatcher_dispatch(&d, &ev, 2000, &res, err, sizeof err) == 0 &&
              res.plan.action == DISPATCH_CONFIRM && res.fast_invoked == 0 &&
              fake.fast_calls == 0 && fake.enqueues == 0,
          "remote confirmation is not executed automatically");

    ev = base_event(EVENT_SRC_SENSOR, "sound_anomaly", "loud bang in hall");
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_BACKGROUND &&
              plan.action == DISPATCH_AGENT &&
              plan.risk == DISPATCH_RISK_READ &&
              plan.budget.max_steps == 4 &&
              plan.budget.max_model_requests == 4 &&
              plan.budget.max_ms == 120000,
          "non-safety sound anomaly queues a bounded investigation task");
    fake.enqueues = 0;
    check(event_dispatcher_dispatch(&d, &ev, 3000, &res, err, sizeof err) == 0 &&
              fake.enqueues == 1 && res.queue_id == 41 &&
              !res.suppressed && res.task_id[0] &&
              !strncmp(res.task_id, "disp-", 5),
          "agent event enqueues through ops with queue id and task id");
    check(strstr(fake.prompt, "Autonomous event") != NULL &&
              strstr(fake.prompt, "class=background") != NULL &&
              strstr(fake.prompt, "source=sensor") != NULL &&
              strstr(fake.prompt, "type=sound_anomaly") != NULL &&
              strstr(fake.prompt, "sensor=s-hall") != NULL &&
              strstr(fake.prompt, "zone=hall") != NULL &&
              strstr(fake.prompt, "loud bang in hall") != NULL &&
              strstr(fake.prompt, "steps=4") != NULL,
          "autonomous prompt carries class/source/detail/sensor/zone/budget");
    check(fake.budget.max_steps == 4 &&
              fake.budget.max_substeps == 8 &&
              fake.budget.max_model_requests == 4 &&
              fake.budget.max_tool_calls == 6 &&
              fake.budget.max_ms == 120000,
          "enqueue receives the full budget envelope");
    check(event_dispatcher_dispatch(&d, &ev, 4000, &res, err, sizeof err) == 0 &&
              res.suppressed && res.queue_id == 0 && fake.enqueues == 1,
          "duplicate agent event is suppressed inside the cooldown");
    check(event_dispatcher_dispatch(&d, &ev, 3000 + 30000, &res, err,
                                    sizeof err) == 0 &&
              !res.suppressed && fake.enqueues == 2 && res.queue_id == 42,
          "agent event is allowed again after the cooldown");

    ev = base_event(EVENT_SRC_USER, "question", "what is on my screen?");
    check(event_dispatcher_plan(&d, &ev, &plan, err, sizeof err) == 0 &&
              plan.cls == EVENT_CLASS_QUESTION &&
              plan.action == DISPATCH_AGENT,
          "user question is routed to an agent task");
    check(event_dispatcher_plan(&d_off, &ev, &plan, err, sizeof err) == 0 &&
              plan.action == DISPATCH_FAST_RECORD,
          "disabled agent tasks fall back to a record-only fast path");
    fake.enqueues = 0;
    check(event_dispatcher_dispatch(&d_off, &ev, 5000, &res, err,
                                    sizeof err) == 0 &&
              fake_off.fast_calls == 2 && fake_off.enqueues == 0,
          "disabled dispatcher records user question without enqueue");

    // Prompt truncation and enqueue/fast errors.
    char small[32];
    ev = base_event(EVENT_SRC_SENSOR, "sound_anomaly", "loud bang");
    event_dispatcher_plan(&d, &ev, &plan, err, sizeof err);
    check(event_dispatcher_build_prompt(&ev, &plan, small, sizeof small) < 0,
          "prompt builder refuses a buffer that would truncate");
    fake.enqueue_fail = 1;
    ev = base_event(EVENT_SRC_USER, "question", "unique question");
    check(event_dispatcher_dispatch(&d, &ev, 9000, &res, err, sizeof err) < 0 &&
              strstr(err, "fake enqueue refused") != NULL,
          "enqueue failure propagates the error");
    fake.enqueue_fail = 0;
    fake.fast_fail = 1;
    ev = base_event(EVENT_SRC_REMINDER, "reminder", "x");
    check(event_dispatcher_dispatch(&d, &ev, 9000, &res, err, sizeof err) < 0 &&
              strstr(err, "fast-path action failed") != NULL,
          "fast-path failure propagates the error");
    fake.fast_fail = 0;

    // Env config.
    kl_env_set("KEPLER_DAEMON_AGENT_TASKS", NULL);
    kl_env_set("KEPLER_DAEMON_AGENT_STEPS", NULL);
    EventDispatcherConfig ecfg;
    event_dispatcher_config_default(&ecfg);
    check(event_dispatcher_config_from_env(&ecfg) == 0 && ecfg.agent_enabled &&
              ecfg.max_steps == 4,
          "env config defaults keep agent enabled with 4 steps");
    kl_env_set("KEPLER_DAEMON_AGENT_TASKS", "off");
    kl_env_set("KEPLER_DAEMON_AGENT_STEPS", "7");
    event_dispatcher_config_default(&ecfg);
    check(event_dispatcher_config_from_env(&ecfg) == 1 && !ecfg.agent_enabled &&
              ecfg.max_steps == 7,
          "env overrides disable agents and clamp steps 1..8");
    kl_env_set("KEPLER_DAEMON_AGENT_TASKS", NULL);
    kl_env_set("KEPLER_DAEMON_AGENT_STEPS", "99");
    event_dispatcher_config_default(&ecfg);
    check(event_dispatcher_config_from_env(&ecfg) == 0 && ecfg.agent_enabled &&
              ecfg.max_steps == 4,
          "out-of-range step override is ignored");
    kl_env_set("KEPLER_DAEMON_AGENT_STEPS", NULL);

    // Strict autonomous policy.
    const char *rules[EVENT_DISPATCH_AUTONOMOUS_POLICY_MAX];
    int nr = event_dispatcher_autonomous_policy(rules,
                                                EVENT_DISPATCH_AUTONOMOUS_POLICY_MAX);
    int has_shell_deny = 0, has_write_deny = 0, has_camera_allow = 0;
    for (int i = 0; i < nr; i++) {
        if (!strcmp(rules[i], "run_command * deny")) has_shell_deny = 1;
        if (!strcmp(rules[i], "write_file * deny")) has_write_deny = 1;
        if (!strcmp(rules[i], "view_camera * allow")) has_camera_allow = 1;
    }
    check(nr >= 10 && nr <= EVENT_DISPATCH_AUTONOMOUS_POLICY_MAX &&
              has_shell_deny && has_write_deny && has_camera_allow,
          "autonomous policy denies shell/writes and keeps local camera read");
    check(!strcmp(dispatch_action_name(DISPATCH_AGENT), "agent") &&
              !strcmp(dispatch_risk_name(DISPATCH_RISK_REMOTE), "remote") &&
              !strcmp(event_class_name(EVENT_CLASS_DANGER), "danger"),
          "plan/result enums have stable names");

    event_dispatcher_reset(&d);
    check(d.ncooldown == 0 && d.seq == 0, "reset clears cooldown and sequence");

    if (fails) printf("test_event_dispatcher: FAILED (%d)\n", fails);
    else puts("test_event_dispatcher: OK");
    return fails ? 1 : 0;
}
