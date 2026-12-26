// test_agent_task — durable task state, transitions, request freshness,
// budgets and the uncertain mutating-call ledger.
#include "agent_task.h"
#include "kl_platform.h"
#include "kl_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static void check(int cond, const char *what) {
    printf("%-66s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}
static int has(const char *s, const char *sub) {
    return s && strstr(s, sub) != NULL;
}

int main(void) {
    char tmp[1024] = "", terr[200] = "";
    if (kl_temp_dir_create("agent-task-test", tmp, sizeof tmp, terr,
                           sizeof terr) != 0) {
        printf("agent task: cannot create temp dir: %s\n", terr);
        return 1;
    }
    char journal[1200];
    snprintf(journal, sizeof journal, "%s/turn.jsonl", tmp);
    char j2[1200];
    snprintf(j2, sizeof j2, "%s/other.jsonl", tmp);

    AgentTask t;
    agent_task_init(&t, "summarize the report");
    check(t.state == AT_PLANNING && t.id > 0 && t.created > 0 &&
          t.updated > 0 && !strcmp(t.objective, "summarize the report") &&
          t.max_steps == 0 && t.max_model_requests == 0,
          "task: init creates a fresh planning task");
    check(!strcmp(agent_task_state_name(AT_PLANNING), "planning") &&
          !strcmp(agent_task_state_name(AT_AWAITING_INPUT),
                  "awaiting_input") &&
          !strcmp(agent_task_state_name(AT_INTERRUPTED), "interrupted"),
          "task: state names round-trip the schema");
    AgentTaskState ps;
    check(agent_task_state_parse("running", &ps) == 0 && ps == AT_RUNNING &&
          agent_task_state_parse("bogus", &ps) != 0,
          "task: state parse accepts known names and rejects unknown");

    check(agent_task_transition_allowed(AT_PLANNING, AT_RUNNING) &&
          agent_task_transition_allowed(AT_RUNNING, AT_AWAITING_INPUT) &&
          agent_task_transition_allowed(AT_INTERRUPTED, AT_RUNNING) &&
          !agent_task_transition_allowed(AT_RUNNING, AT_PLANNING) &&
          !agent_task_transition_allowed(AT_SUCCEEDED, AT_RUNNING) &&
          !agent_task_transition_allowed(AT_FAILED, AT_RUNNING) &&
          !agent_task_transition_allowed(AT_STOPPED, AT_SUCCEEDED) &&
          !agent_task_transition_allowed(AT_PAUSED, AT_SUCCEEDED),
          "task: transition table rejects illegal hops and terminal exits");
    check(agent_task_transition(&t, AT_PLANNING) != 0 &&
          t.state == AT_PLANNING,
          "task: transition to the same state is rejected");
    check(agent_task_transition(&t, AT_RUNNING) == 0 &&
          t.state == AT_RUNNING,
          "task: planning -> running succeeds");

    // Save/load round-trip, missing and corrupt files.
    check(agent_task_load(journal, &t) == 0,
          "task: missing task file returns 0");
    AgentTask a;
    agent_task_init(&a, "do the thing");
    a.max_steps = 5;
    a.steps = 2;
    a.max_substeps = 9;
    a.substeps = 4;
    a.max_model_requests = 7;
    a.model_requests = 3;
    a.request_seq = 3;
    a.last_accepted = 3;
    a.call_seq = 1;
    snprintf(a.last_error, sizeof a.last_error, "none yet");
    check(agent_task_save(journal, &a) == 0,
          "task: save writes the store atomically");
    AgentTask b;
    memset(&b, 0x5a, sizeof b);
    check(agent_task_load(journal, &b) == 1 && b.id == a.id &&
          b.state == AT_PLANNING && b.max_steps == 5 && b.steps == 2 &&
          b.max_substeps == 9 && b.substeps == 4 &&
          b.max_model_requests == 7 && b.model_requests == 3 &&
          b.request_seq == 3 && b.last_accepted == 3 &&
          !strcmp(b.objective, "do the thing") &&
          !strcmp(b.last_error, "none yet"),
          "task: load restores objective, budgets and counters");
    char tpath[1300];
    snprintf(tpath, sizeof tpath, "%s.task", journal);
    KlFileInfo fi;
    check(kl_file_info(tpath, &fi) == 0 && fi.size > 0 && fi.regular,
          "task: store file is written as a regular file");

    // Simulate a crash mid-run: a saved RUNNING task with an outstanding
    // request and a STARTED mutating call recovers to INTERRUPTED/UNCERTAIN.
    AgentTask crashed;
    agent_task_init(&crashed, "crashed objective");
    check(agent_task_transition(&crashed, AT_RUNNING) == 0,
          "task: crashed fixture enters RUNNING");
    long long rid = agent_task_begin_request(&crashed);
    check(rid > 0, "task: request id allocated");
    check(agent_task_call_begin(&crashed, "turn1-round1-call1", "write_file",
                                "digest-abc") == AT_CALL_NEW,
          "task: started call recorded before execution");
    check(agent_task_save(journal, &crashed) == 0,
          "task: saved mid-run state");
    AgentTask rec;
    check(agent_task_load(journal, &rec) == 1 &&
          rec.state == AT_INTERRUPTED && rec.active_request == 0 &&
          rec.ncalls == 1 &&
          rec.calls[0].state == AT_CS_UNCERTAIN &&
          agent_task_uncertain_count(&rec) == 1 &&
          !strcmp(agent_task_uncertain_match(&rec, "write_file",
                                             "digest-abc"),
                  "turn1-round1-call1"),
          "task: load recovers RUNNING -> INTERRUPTED and STARTED -> UNCERTAIN");
    check(agent_task_recover(&rec) == 0,
          "task: second recovery is a no-op");
    check(agent_task_accept_response(&rec, rid) == AT_RESP_INACTIVE,
          "task: recovered stale request cannot be accepted");

    // Request freshness.
    AgentTask r;
    agent_task_init(&r, "requests");
    agent_task_transition(&r, AT_RUNNING);
    check(agent_task_accept_response(&r, 1) == AT_RESP_INACTIVE,
          "task: response with no outstanding request is inactive");
    long long r1 = agent_task_begin_request(&r);
    long long r2 = agent_task_begin_request(&r);
    check(r1 == 1 && r2 == 2 && r.model_requests == 2,
          "task: begin allocates increasing request ids");
    check(agent_task_accept_response(&r, r1) == AT_RESP_STALE &&
          r.active_request == r2 && r.last_accepted == 0,
          "task: older response is rejected as stale without clearing active");
    check(agent_task_accept_response(&r, 99) == AT_RESP_MISMATCH &&
          r.active_request == r2,
          "task: unknown future response is a mismatch");
    check(agent_task_accept_response(&r, r2) == AT_RESP_OK &&
          r.active_request == 0 && r.last_accepted == r2,
          "task: current response is accepted once");
    check(agent_task_accept_response(&r, r2) == AT_RESP_DUPLICATE,
          "task: duplicate response is rejected and not consumed twice");
    long long r3 = agent_task_begin_request(&r);
    check(agent_task_abort_request(&r, r3) == 0 && r.active_request == 0 &&
          agent_task_abort_request(&r, r3) != 0 &&
          agent_task_accept_response(&r, r3) == AT_RESP_INACTIVE,
          "task: abort clears the matching outstanding request only");
    long long r4 = agent_task_begin_request(&r);
    check(r4 > r3 && agent_task_accept_response(&r, r3) == AT_RESP_STALE,
          "task: aborted request is stale once a newer one is outstanding");
    AgentTask stopped = r;
    agent_task_transition(&stopped, AT_STOPPED);
    check(agent_task_accept_response(&stopped, r4) == AT_RESP_INACTIVE,
          "task: terminal state rejects every response");

    // Budgets persist through save/load and never mark success by default.
    AgentTask bud;
    agent_task_init(&bud, "budgets");
    agent_task_transition(&bud, AT_RUNNING);
    bud.max_steps = 2;
    bud.max_substeps = 1;
    bud.max_model_requests = 2;
    check(agent_task_take_step(&bud) == 0 && agent_task_take_step(&bud) == 0 &&
          agent_task_take_step(&bud) != 0 && bud.steps == 2 &&
          has(bud.last_error, "step budget exhausted") &&
          bud.state == AT_RUNNING,
          "task: step budget rejects excess work without faking success");
    check(agent_task_take_substep(&bud) == 0 &&
          agent_task_take_substep(&bud) != 0 &&
          has(bud.last_error, "substep budget exhausted"),
          "task: substep budget rejects excess work");
    long long m1 = agent_task_begin_request(&bud);
    agent_task_abort_request(&bud, m1);
    long long m2 = agent_task_begin_request(&bud);
    check(m1 > 0 && m2 > 0 && agent_task_begin_request(&bud) == 0 &&
          bud.model_requests == 2 &&
          has(bud.last_error, "model request budget exhausted"),
          "task: failed requests count against the shared model budget");
    check(agent_task_save(journal, &bud) == 0,
          "task: save budgets after exhaustion");
    AgentTask bud2;
    check(agent_task_load(journal, &bud2) == 1 && bud2.steps == 2 &&
          bud2.max_steps == 2 && bud2.substeps == 1 &&
          bud2.model_requests == 2 && bud2.max_model_requests == 2 &&
          agent_task_take_step(&bud2) != 0 &&
          agent_task_begin_request(&bud2) == 0,
          "task: exhausted budgets stay exhausted across resume");

    // Mutating-call ledger.
    AgentTask c;
    agent_task_init(&c, "calls");
    agent_task_transition(&c, AT_RUNNING);
    check(agent_task_call_begin(&c, "c1", "edit_file", "d1") == AT_CALL_NEW &&
          c.ncalls == 1 && c.calls[0].state == AT_CS_STARTED,
          "task: ledger records a new started call");
    check(agent_task_call_begin(&c, "c1", "edit_file", "d1") ==
          AT_CALL_UNCERTAIN && c.calls[0].state == AT_CS_UNCERTAIN &&
          agent_task_uncertain_count(&c) == 1,
          "task: re-begin of a started call becomes uncertain");
    check(agent_task_call_begin(&c, "c2", "edit_file", "d1") ==
          AT_CALL_UNCERTAIN && c.ncalls == 1,
          "task: same tool+digest under a new call_id is refused as uncertain");
    check(agent_task_call_begin(&c, "c1", "write_file", "d1") ==
          AT_CALL_CONFLICT &&
          agent_task_call_begin(&c, "c1", "edit_file", "d2") ==
          AT_CALL_CONFLICT,
          "task: call_id reuse with different tool or digest conflicts");
    agent_task_call_finish(&c, "c1", 1);
    check(c.calls[0].state == AT_CS_OK &&
          agent_task_call_begin(&c, "c1", "edit_file", "d1") == AT_CALL_DONE &&
          agent_task_begin_request(&c) > 0,
          "task: finished call is never executed twice");

    AgentTask d;
    agent_task_init(&d, "calls2");
    agent_task_transition(&d, AT_RUNNING);
    check(agent_task_call_begin(&d, "k1", "run_command", "cmd-1") ==
          AT_CALL_NEW,
          "task: second ledger starts a call");
    agent_task_call_finish(&d, "k1", 0);
    check(d.calls[0].state == AT_CS_FAILED &&
          agent_task_call_begin(&d, "k1", "run_command", "cmd-1") ==
          AT_CALL_DONE &&
          agent_task_call_begin(&d, "k2", "run_command", "cmd-1") ==
          AT_CALL_NEW,
          "task: failed call stays finished; a new call_id may retry");
    agent_task_call_uncertain(&d, "k2", "run_command", "cmd-1");
    check(d.calls[1].state == AT_CS_UNCERTAIN &&
          !strcmp(agent_task_uncertain_match(&d, "run_command", "cmd-1"),
                  "k2") && agent_task_uncertain_count(&d) == 1,
          "task: explicit uncertain outcome blocks a blind retry");
    agent_task_call_uncertain(&d, "k3", "run_command", "cmd-1");
    check(d.ncalls == 2, "task: uncertain retry does not add a duplicate row");
    agent_task_call_uncertain(&d, "k4", "delete_file", "d9");
    check(d.ncalls == 3 && d.calls[2].state == AT_CS_UNCERTAIN &&
          !strcmp(agent_task_uncertain_match(&d, "delete_file", "d9"), "k4"),
          "task: uncertain outcome for an unseen call_id is appended");

    AgentTask saved = d;
    check(agent_task_save(j2, &saved) == 0, "task: save ledger");
    AgentTask ld;
    check(agent_task_load(j2, &ld) == 1 && ld.ncalls == 3 &&
          ld.call_seq == 3 &&
          ld.calls[1].state == AT_CS_UNCERTAIN &&
          !strcmp(ld.calls[2].call_id, "k4") &&
          !strcmp(agent_task_uncertain_match(&ld, "run_command", "cmd-1"),
                  "k2"),
          "task: ledger survives save/load with uncertain entries intact");

    AgentTask full;
    agent_task_init(&full, "full");
    agent_task_transition(&full, AT_RUNNING);
    int rc = AT_CALL_NEW;
    for (int i = 0; i < AGENT_TASK_MAX_CALLS; i++) {
        char cid[32], dg[32];
        snprintf(cid, sizeof cid, "call-%d", i);
        snprintf(dg, sizeof dg, "dg-%d", i);
        rc = agent_task_call_begin(&full, cid, "tool", dg);
        if (rc != AT_CALL_NEW) break;
    }
    check(rc == AT_CALL_NEW && full.ncalls == AGENT_TASK_MAX_CALLS &&
          agent_task_call_begin(&full, "overflow", "tool", "overflow-dg") ==
          AT_CALL_FULL,
          "task: ledger has a hard capacity and reports full");
    check(agent_task_call_begin(&full, "", "tool", "dg") == -1 &&
          agent_task_call_begin(&full, "x", "", "dg") == -1 &&
          agent_task_call_begin(&full, "x", "tool", "") == -1,
          "task: ledger rejects empty call_id/tool/digest");
    // Corrupt or truncated files are rejected, and clear removes the store.
    char badpath[1300];
    snprintf(badpath, sizeof badpath, "%s.task", j2);
    char *werr = NULL;
    size_t wn = 0;
    werr = strdup("{\"id\":1,\"state\":\"running\"");
    wn = strlen(werr);
    check(kl_write_file_atomic_bytes(badpath, werr, wn, 0600, terr,
                                     sizeof terr) == 0 &&
          agent_task_load(j2, &ld) == -1,
          "task: truncated JSON is rejected");
    free(werr);
    check(agent_task_clear(j2) == 0 && agent_task_load(j2, &ld) == 0 &&
          agent_task_clear(j2) == 0,
          "task: clear removes the store and is idempotent");

    snprintf(tpath, sizeof tpath, "%s/turn.jsonl.task", tmp);
    kl_file_remove(tpath, NULL, 0);
    kl_dir_remove(tmp, NULL, 0);
    printf("agent task: %s (%d failures)\n",
           failures ? "FAILED" : "all checks passed", failures);
    return failures ? 1 : 0;
}
