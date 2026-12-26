// agent_task.h — durable agent-task state, budgets, request freshness and
// uncertain mutating-call ledger. Backed by <journal>.task (atomic 0600 JSON).
#ifndef KLLM_AGENT_TASK_H
#define KLLM_AGENT_TASK_H

#define AGENT_TASK_MAX_CALLS   64
#define AGENT_TASK_CALL_ID     64
#define AGENT_TASK_TOOL        48
#define AGENT_TASK_HASH        33
#define AGENT_TASK_OBJECTIVE   1024
#define AGENT_TASK_ERROR       256

typedef enum {
    AT_PLANNING = 0,
    AT_RUNNING,
    AT_PAUSING,
    AT_PAUSED,
    AT_AWAITING_INPUT,
    AT_INTERRUPTED,
    AT_SUCCEEDED,
    AT_FAILED,
    AT_STOPPED
} AgentTaskState;

typedef enum {
    AT_CS_STARTED = 0,
    AT_CS_OK,
    AT_CS_FAILED,
    AT_CS_UNCERTAIN
} AgentTaskCallState;

typedef struct {
    char call_id[AGENT_TASK_CALL_ID];
    char tool[AGENT_TASK_TOOL];
    char digest[AGENT_TASK_HASH];
    int state;                  // AgentTaskCallState
    long long updated;
} AgentTaskCall;

typedef struct {
    long long id;
    int state;                  // AgentTaskState
    long long created, updated;
    int steps, max_steps;                       // 0 max = unlimited
    int substeps, max_substeps;
    int model_requests, max_model_requests;
    long long request_seq;      // last request id handed out
    long long active_request;   // outstanding request id, 0 when none
    long long last_accepted;    // last accepted response id
    long long call_seq;
    char objective[AGENT_TASK_OBJECTIVE];
    char last_error[AGENT_TASK_ERROR];
    int ncalls;
    AgentTaskCall calls[AGENT_TASK_MAX_CALLS];
} AgentTask;

// State helpers. Transition validation is explicit; terminal states have no
// outgoing transitions.
const char *agent_task_state_name(AgentTaskState s);
int agent_task_state_parse(const char *name, AgentTaskState *out);
int agent_task_transition_allowed(AgentTaskState from, AgentTaskState to);
int agent_task_transition(AgentTask *t, AgentTaskState to);

// Initialise a fresh PLANNING task; id/created/updated are filled in.
void agent_task_init(AgentTask *t, const char *objective);
// Load <journal>.task: 1 loaded, 0 missing, -1 unreadable/invalid. A loaded
// task is run through agent_task_recover() in memory.
int agent_task_load(const char *journal, AgentTask *out);
int agent_task_save(const char *journal, const AgentTask *t);
int agent_task_clear(const char *journal);

// Crash recovery: RUNNING/PAUSING -> INTERRUPTED, active request cleared so a
// late answer cannot be accepted, STARTED calls -> UNCERTAIN. Returns the
// number of recovered transitions/entries (0 when nothing changed).
int agent_task_recover(AgentTask *t);

// Model request/response freshness. begin returns a positive request id, or
// 0 when max_model_requests is exhausted (the started attempt still counts;
// failures and retries consume the shared budget). accept validates the id
// without consuming budget twice.
#define AT_RESP_OK          1
#define AT_RESP_STALE       0
#define AT_RESP_DUPLICATE  -1
#define AT_RESP_MISMATCH   -2
#define AT_RESP_INACTIVE   -3
long long agent_task_begin_request(AgentTask *t);
int agent_task_accept_response(AgentTask *t, long long request_id);
int agent_task_abort_request(AgentTask *t, long long request_id);

// Budgets persist across resume. Return 0 when taken, -1 when exhausted
// (last_error is set; the task is not silently marked succeeded).
int agent_task_take_step(AgentTask *t);
int agent_task_take_substep(AgentTask *t);

// Mutating-call ledger. begin: 0 new entry (caller must execute and then
// finish/uncertain), 1 already finished (never repeat), 2 uncertain or same
// tool+digest already uncertain (refuse and reconcile), 3 call_id conflict,
// -1 full/invalid.
#define AT_CALL_NEW        0
#define AT_CALL_DONE       1
#define AT_CALL_UNCERTAIN  2
#define AT_CALL_CONFLICT   3
#define AT_CALL_FULL      -1
int agent_task_call_begin(AgentTask *t, const char *call_id, const char *tool,
                          const char *digest);
void agent_task_call_finish(AgentTask *t, const char *call_id, int ok);
void agent_task_call_uncertain(AgentTask *t, const char *call_id,
                               const char *tool, const char *digest);
// Returns the call_id of an UNCERTAIN entry for this tool+digest, or NULL.
const char *agent_task_uncertain_match(const AgentTask *t, const char *tool,
                                       const char *digest);
int agent_task_uncertain_count(const AgentTask *t);

#endif
