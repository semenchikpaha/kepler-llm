// agent_task.c — see agent_task.h. Durable task state lives in <journal>.task:
// one atomically replaced (temp+fsync+rename, 0600) JSON object. The state
// machine is explicit so a crashed or resumed turn can never jump straight to
// success, and the request/call ledgers reject stale or repeated work.
#include "agent_task.h"
#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AT_FILE_MAX (2u * 1024u * 1024u)

static const char *const STATE_NAMES[] = {
    "planning", "running", "pausing", "paused", "awaiting_input",
    "interrupted", "succeeded", "failed", "stopped"
};
static const char *const CALL_NAMES[] = {
    "started", "ok", "failed", "uncertain"
};

const char *agent_task_state_name(AgentTaskState s) {
    if ((int)s < 0 || (size_t)s >= sizeof STATE_NAMES / sizeof STATE_NAMES[0])
        return "unknown";
    return STATE_NAMES[s];
}

int agent_task_state_parse(const char *name, AgentTaskState *out) {
    if (!name || !out) return -1;
    for (size_t i = 0; i < sizeof STATE_NAMES / sizeof STATE_NAMES[0]; i++) {
        if (!strcmp(name, STATE_NAMES[i])) {
            *out = (AgentTaskState)i;
            return 0;
        }
    }
    return -1;
}

static const char *call_state_name(int s) {
    if (s < 0 || s > AT_CS_UNCERTAIN) return "uncertain";
    return CALL_NAMES[s];
}

static int call_state_parse(const char *name, int *out) {
    if (!name || !out) return -1;
    for (int i = 0; i <= AT_CS_UNCERTAIN; i++) {
        if (!strcmp(name, CALL_NAMES[i])) {
            *out = i;
            return 0;
        }
    }
    return -1;
}

int agent_task_transition_allowed(AgentTaskState from, AgentTaskState to) {
    if ((int)from < 0 || from > AT_STOPPED || (int)to < 0 || to > AT_STOPPED)
        return 0;
    if (from == to) return 0;
    switch (from) {
    case AT_PLANNING:
        return to == AT_RUNNING || to == AT_PAUSED || to == AT_STOPPED ||
               to == AT_FAILED || to == AT_INTERRUPTED;
    case AT_RUNNING:
        return to == AT_PAUSING || to == AT_PAUSED || to == AT_AWAITING_INPUT ||
               to == AT_INTERRUPTED || to == AT_SUCCEEDED || to == AT_FAILED ||
               to == AT_STOPPED;
    case AT_PAUSING:
        return to == AT_PAUSED || to == AT_INTERRUPTED || to == AT_FAILED ||
               to == AT_STOPPED;
    case AT_PAUSED:
        return to == AT_RUNNING || to == AT_INTERRUPTED || to == AT_FAILED ||
               to == AT_STOPPED;
    case AT_AWAITING_INPUT:
        return to == AT_RUNNING || to == AT_PAUSED || to == AT_INTERRUPTED ||
               to == AT_FAILED || to == AT_STOPPED;
    case AT_INTERRUPTED:
        return to == AT_RUNNING || to == AT_FAILED || to == AT_STOPPED;
    case AT_SUCCEEDED:
    case AT_FAILED:
    case AT_STOPPED:
        return 0;
    }
    return 0;
}

int agent_task_transition(AgentTask *t, AgentTaskState to) {
    if (!t || !agent_task_transition_allowed((AgentTaskState)t->state, to))
        return -1;
    t->state = (int)to;
    t->updated = (long long)time(NULL);
    return 0;
}

static long long next_task_id(void) {
    static long long last = 0;
    long long now = (long long)time(NULL) * 1000;
    if (now <= last) now = last + 1;
    last = now;
    return now;
}

void agent_task_init(AgentTask *t, const char *objective) {
    if (!t) return;
    memset(t, 0, sizeof *t);
    t->id = next_task_id();
    t->state = AT_PLANNING;
    t->created = t->updated = (long long)time(NULL);
    if (objective)
        snprintf(t->objective, sizeof t->objective, "%s", objective);
}

static int task_path(const char *journal, char *out, size_t cap) {
    if (!journal || !*journal) return -1;
    int n = snprintf(out, cap, "%s.task", journal);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static int task_mkdir_parent(const char *path) {
    char dir[1024];
    if (strlen(path) >= sizeof dir) return -1;
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = NULL;
    for (char *p = dir; *p; p++)
        if (*p == '/' || *p == '\\') slash = p;
    if (!slash) return 0;
    if (slash == dir) slash[1] = 0;
    else *slash = 0;
    if (!dir[0]) return 0;
    kl_mkdir_p(dir);
    return 0;
}

static int buf_str(KlBuf *b, const char *key, const char *val) {
    if (kl_buf_c(b, ',') || kl_json_quote(b, key) || kl_buf_c(b, ':') ||
        kl_json_quote(b, val ? val : ""))
        return -1;
    return 0;
}

static int buf_ll(KlBuf *b, const char *key, long long val) {
    return kl_buf_c(b, ',') || kl_json_quote(b, key) ||
           kl_buf_addf(b, ":%lld", val);
}

int agent_task_save(const char *journal, const AgentTask *t) {
    if (!t) return -1;
    char path[1200];
    if (task_path(journal, path, sizeof path) != 0) return -1;
    task_mkdir_parent(path);
    KlBuf b = {0};
    int rc = -1;
    if (kl_buf_c(&b, '{') ||
        kl_json_quote(&b, "version") || kl_buf_s(&b, ":1") ||
        buf_ll(&b, "id", t->id) ||
        buf_str(&b, "state", agent_task_state_name((AgentTaskState)t->state)) ||
        buf_ll(&b, "created", t->created) ||
        buf_ll(&b, "updated", t->updated) ||
        buf_ll(&b, "steps", t->steps) ||
        buf_ll(&b, "max_steps", t->max_steps) ||
        buf_ll(&b, "substeps", t->substeps) ||
        buf_ll(&b, "max_substeps", t->max_substeps) ||
        buf_ll(&b, "model_requests", t->model_requests) ||
        buf_ll(&b, "max_model_requests", t->max_model_requests) ||
        buf_ll(&b, "request_seq", t->request_seq) ||
        buf_ll(&b, "active_request", t->active_request) ||
        buf_ll(&b, "last_accepted", t->last_accepted) ||
        buf_ll(&b, "call_seq", t->call_seq) ||
        buf_str(&b, "objective", t->objective) ||
        buf_str(&b, "last_error", t->last_error) ||
        kl_buf_s(&b, ",\"calls\":["))
        goto done;
    int n = t->ncalls;
    if (n < 0) n = 0;
    if (n > AGENT_TASK_MAX_CALLS) n = AGENT_TASK_MAX_CALLS;
    for (int i = 0; i < n; i++) {
        const AgentTaskCall *c = &t->calls[i];
        if (i && kl_buf_c(&b, ',')) goto done;
        if (kl_buf_c(&b, '{') ||
            kl_json_quote(&b, "call_id") || kl_buf_c(&b, ':') ||
            kl_json_quote(&b, c->call_id) ||
            kl_buf_s(&b, ",\"tool\":") || kl_json_quote(&b, c->tool) ||
            kl_buf_s(&b, ",\"digest\":") || kl_json_quote(&b, c->digest) ||
            kl_buf_s(&b, ",\"state\":") ||
            kl_json_quote(&b, call_state_name(c->state)) ||
            kl_buf_addf(&b, ",\"updated\":%lld", c->updated) ||
            kl_buf_c(&b, '}'))
            goto done;
    }
    if (kl_buf_c(&b, ']') || kl_buf_c(&b, '}')) goto done;
    char werr[200] = "";
    rc = kl_write_file_atomic_bytes(path, b.p ? b.p : "{}", b.n, 0600,
                                    werr, sizeof werr);
done:
    kl_buf_free(&b);
    return rc;
}

static int get_ll(KlJsonCur obj, const char *key, long long *out) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return -1;
    kl_json_ws(&v);
    if (v.p < v.e && *v.p == '"') return -1;
    *out = kl_json_ll(v);
    return 0;
}

static int get_str(KlJsonCur obj, const char *key, char *out, size_t cap) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return -1;
    char *s = kl_json_str(&v);
    if (!s) return -1;
    int rc = strlen(s) < cap ? 0 : -1;
    if (rc == 0) snprintf(out, cap, "%s", s);
    free(s);
    return rc;
}

int agent_task_load(const char *journal, AgentTask *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    char path[1200];
    if (task_path(journal, path, sizeof path) != 0) return -1;
    char *buf = NULL;
    size_t len = 0;
    char rerr[200] = "";
    int rc = kl_file_read_all(path, AT_FILE_MAX, 1, &buf, &len, rerr,
                              sizeof rerr);
    if (rc == -2) return 0;
    if (rc != 0 || !buf) return -1;
    KlJsonCur root = { buf, buf + len };
    kl_json_ws(&root);
    if (root.p >= root.e || *root.p != '{') { free(buf); return -1; }

    long long id = 0, created = 0, updated = 0, steps = 0, max_steps = 0;
    long long substeps = 0, max_substeps = 0, mreq = 0, max_mreq = 0;
    long long request_seq = 0, active_request = 0, last_accepted = 0;
    long long call_seq = 0;
    char state_buf[32] = "", objective[AGENT_TASK_OBJECTIVE] = "";
    char last_error[AGENT_TASK_ERROR] = "";
    if (get_ll(root, "id", &id) || get_str(root, "state", state_buf,
                                           sizeof state_buf) ||
        get_ll(root, "created", &created) ||
        get_ll(root, "updated", &updated) ||
        get_ll(root, "steps", &steps) ||
        get_ll(root, "max_steps", &max_steps) ||
        get_ll(root, "substeps", &substeps) ||
        get_ll(root, "max_substeps", &max_substeps) ||
        get_ll(root, "model_requests", &mreq) ||
        get_ll(root, "max_model_requests", &max_mreq) ||
        get_ll(root, "request_seq", &request_seq) ||
        get_ll(root, "active_request", &active_request) ||
        get_ll(root, "last_accepted", &last_accepted) ||
        get_ll(root, "call_seq", &call_seq) ||
        get_str(root, "objective", objective, sizeof objective) ||
        get_str(root, "last_error", last_error, sizeof last_error)) {
        free(buf);
        return -1;
    }
    AgentTaskState st;
    if (agent_task_state_parse(state_buf, &st) != 0 ||
        steps < 0 || max_steps < 0 || substeps < 0 || max_substeps < 0 ||
        mreq < 0 || max_mreq < 0 || request_seq < 0 || active_request < 0 ||
        last_accepted < 0 || call_seq < 0) {
        free(buf);
        return -1;
    }
    out->id = id;
    out->state = (int)st;
    out->created = created;
    out->updated = updated;
    out->steps = (int)steps;
    out->max_steps = (int)max_steps;
    out->substeps = (int)substeps;
    out->max_substeps = (int)max_substeps;
    out->model_requests = (int)mreq;
    out->max_model_requests = (int)max_mreq;
    out->request_seq = request_seq;
    out->active_request = active_request;
    out->last_accepted = last_accepted;
    out->call_seq = call_seq;
    snprintf(out->objective, sizeof out->objective, "%s", objective);
    snprintf(out->last_error, sizeof out->last_error, "%s", last_error);

    KlJsonCur carr;
    if (kl_json_member(root, "calls", &carr)) {
        kl_json_ws(&carr);
        if (carr.p >= carr.e || *carr.p != '[') { free(buf); return -1; }
        KlJsonCur elem;
        int ar;
        while ((ar = kl_json_arr_next(&carr, &elem)) == 1) {
            if (out->ncalls >= AGENT_TASK_MAX_CALLS) { free(buf); return -1; }
            AgentTaskCall c;
            memset(&c, 0, sizeof c);
            long long cup = 0;
            char cs[24] = "";
            if (get_str(elem, "call_id", c.call_id, sizeof c.call_id) ||
                get_str(elem, "tool", c.tool, sizeof c.tool) ||
                get_str(elem, "digest", c.digest, sizeof c.digest) ||
                get_str(elem, "state", cs, sizeof cs) ||
                call_state_parse(cs, &c.state) != 0 ||
                get_ll(elem, "updated", &cup) != 0) {
                free(buf);
                return -1;
            }
            c.updated = cup;
            out->calls[out->ncalls++] = c;
        }
        if (ar < 0) { free(buf); return -1; }
    }
    free(buf);
    (void)agent_task_recover(out);
    return 1;
}

int agent_task_clear(const char *journal) {
    char path[1200];
    if (task_path(journal, path, sizeof path) != 0) return -1;
    if (kl_file_remove(path, NULL, 0) == 0) return 0;
    return kl_file_exists(path) ? -1 : 0;
}

int agent_task_recover(AgentTask *t) {
    if (!t) return 0;
    int changed = 0;
    long long now = (long long)time(NULL);
    if ((t->state == AT_RUNNING || t->state == AT_PAUSING)) {
        t->state = AT_INTERRUPTED;
        changed++;
    }
    if (t->active_request != 0) {
        t->active_request = 0;
        changed++;
    }
    int n = t->ncalls;
    if (n < 0) n = 0;
    if (n > AGENT_TASK_MAX_CALLS) n = AGENT_TASK_MAX_CALLS;
    for (int i = 0; i < n; i++) {
        if (t->calls[i].state == AT_CS_STARTED) {
            t->calls[i].state = AT_CS_UNCERTAIN;
            t->calls[i].updated = now;
            changed++;
        }
    }
    if (changed) t->updated = now;
    return changed;
}

static int task_active(const AgentTask *t) {
    return t && (t->state == AT_PLANNING || t->state == AT_RUNNING);
}

long long agent_task_begin_request(AgentTask *t) {
    if (!t) return 0;
    if (t->max_model_requests > 0 &&
        t->model_requests >= t->max_model_requests) {
        snprintf(t->last_error, sizeof t->last_error,
                 "model request budget exhausted");
        t->updated = (long long)time(NULL);
        return 0;
    }
    if (t->request_seq < 0) t->request_seq = 0;
    t->request_seq++;
    t->model_requests++;
    t->active_request = t->request_seq;
    t->updated = (long long)time(NULL);
    return t->request_seq;
}

int agent_task_accept_response(AgentTask *t, long long request_id) {
    if (!t) return AT_RESP_MISMATCH;
    if (!task_active(t)) return AT_RESP_INACTIVE;
    if (request_id <= 0) return AT_RESP_MISMATCH;
    if (request_id == t->last_accepted) return AT_RESP_DUPLICATE;
    if (t->active_request == 0) return AT_RESP_INACTIVE;
    if (request_id == t->active_request) {
        t->last_accepted = request_id;
        t->active_request = 0;
        t->updated = (long long)time(NULL);
        return AT_RESP_OK;
    }
    if (request_id < t->active_request ||
        request_id <= t->last_accepted)
        return AT_RESP_STALE;
    return AT_RESP_MISMATCH;
}

int agent_task_abort_request(AgentTask *t, long long request_id) {
    if (!t || request_id <= 0) return -1;
    if (t->active_request != request_id) return -1;
    t->active_request = 0;
    t->updated = (long long)time(NULL);
    return 0;
}

static int take_counter(AgentTask *t, int *used, int max, const char *what) {
    if (!t || !used) return -1;
    if (max > 0 && *used >= max) {
        snprintf(t->last_error, sizeof t->last_error, "%s budget exhausted",
                 what);
        t->updated = (long long)time(NULL);
        return -1;
    }
    (*used)++;
    t->updated = (long long)time(NULL);
    return 0;
}

int agent_task_take_step(AgentTask *t) {
    return t ? take_counter(t, &t->steps, t->max_steps, "step") : -1;
}

int agent_task_take_substep(AgentTask *t) {
    return t ? take_counter(t, &t->substeps, t->max_substeps, "substep") : -1;
}

static AgentTaskCall *find_call(AgentTask *t, const char *call_id) {
    if (!t || !call_id) return NULL;
    for (int i = 0; i < t->ncalls && i < AGENT_TASK_MAX_CALLS; i++)
        if (!strcmp(t->calls[i].call_id, call_id)) return &t->calls[i];
    return NULL;
}

static void trunc_copy(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    snprintf(dst, cap, "%s", src ? src : "");
}

int agent_task_call_begin(AgentTask *t, const char *call_id, const char *tool,
                          const char *digest) {
    if (!t || !call_id || !*call_id || !tool || !*tool ||
        !digest || !*digest)
        return -1;
    char cid[AGENT_TASK_CALL_ID], tl[AGENT_TASK_TOOL], dg[AGENT_TASK_HASH];
    trunc_copy(cid, sizeof cid, call_id);
    trunc_copy(tl, sizeof tl, tool);
    trunc_copy(dg, sizeof dg, digest);
    AgentTaskCall *e = find_call(t, cid);
    if (e) {
        if (strcmp(e->tool, tl) || strcmp(e->digest, dg))
            return AT_CALL_CONFLICT;
        if (e->state == AT_CS_STARTED) {
            e->state = AT_CS_UNCERTAIN;
            e->updated = t->updated = (long long)time(NULL);
            return AT_CALL_UNCERTAIN;
        }
        if (e->state == AT_CS_UNCERTAIN) return AT_CALL_UNCERTAIN;
        return AT_CALL_DONE;
    }
    for (int i = 0; i < t->ncalls && i < AGENT_TASK_MAX_CALLS; i++) {
        AgentTaskCall *c = &t->calls[i];
        if (c->state == AT_CS_UNCERTAIN && !strcmp(c->tool, tl) &&
            !strcmp(c->digest, dg))
            return AT_CALL_UNCERTAIN;
    }
    if (t->ncalls < 0 || t->ncalls >= AGENT_TASK_MAX_CALLS)
        return AT_CALL_FULL;
    AgentTaskCall *c = &t->calls[t->ncalls++];
    memset(c, 0, sizeof *c);
    trunc_copy(c->call_id, sizeof c->call_id, cid);
    trunc_copy(c->tool, sizeof c->tool, tl);
    trunc_copy(c->digest, sizeof c->digest, dg);
    c->state = AT_CS_STARTED;
    c->updated = (long long)time(NULL);
    t->call_seq++;
    t->updated = c->updated;
    return AT_CALL_NEW;
}

void agent_task_call_finish(AgentTask *t, const char *call_id, int ok) {
    if (!t || !call_id || !*call_id) return;
    char cid[AGENT_TASK_CALL_ID];
    trunc_copy(cid, sizeof cid, call_id);
    AgentTaskCall *e = find_call(t, cid);
    if (!e) return;
    e->state = ok ? AT_CS_OK : AT_CS_FAILED;
    e->updated = t->updated = (long long)time(NULL);
}

void agent_task_call_uncertain(AgentTask *t, const char *call_id,
                               const char *tool, const char *digest) {
    if (!t || !call_id || !*call_id) return;
    char cid[AGENT_TASK_CALL_ID];
    trunc_copy(cid, sizeof cid, call_id);
    AgentTaskCall *e = find_call(t, cid);
    long long now = (long long)time(NULL);
    if (e) {
        if (tool && *tool && !e->tool[0])
            trunc_copy(e->tool, sizeof e->tool, tool);
        if (digest && *digest && !e->digest[0])
            trunc_copy(e->digest, sizeof e->digest, digest);
        e->state = AT_CS_UNCERTAIN;
        e->updated = t->updated = now;
        return;
    }
    char tl[AGENT_TASK_TOOL], dg[AGENT_TASK_HASH];
    trunc_copy(tl, sizeof tl, tool);
    trunc_copy(dg, sizeof dg, digest);
    if (tl[0] && dg[0] && agent_task_uncertain_match(t, tl, dg))
        return;
    if (t->ncalls < 0 || t->ncalls >= AGENT_TASK_MAX_CALLS) return;
    AgentTaskCall *c = &t->calls[t->ncalls++];
    memset(c, 0, sizeof *c);
    trunc_copy(c->call_id, sizeof c->call_id, cid);
    trunc_copy(c->tool, sizeof c->tool, tl);
    trunc_copy(c->digest, sizeof c->digest, dg);
    c->state = AT_CS_UNCERTAIN;
    c->updated = now;
    t->call_seq++;
    t->updated = now;
}

const char *agent_task_uncertain_match(const AgentTask *t, const char *tool,
                                       const char *digest) {
    if (!t || !tool || !digest) return NULL;
    for (int i = 0; i < t->ncalls && i < AGENT_TASK_MAX_CALLS; i++) {
        const AgentTaskCall *c = &t->calls[i];
        if (c->state == AT_CS_UNCERTAIN && !strcmp(c->tool, tool) &&
            !strcmp(c->digest, digest))
            return c->call_id;
    }
    return NULL;
}

int agent_task_uncertain_count(const AgentTask *t) {
    if (!t) return 0;
    int n = 0;
    for (int i = 0; i < t->ncalls && i < AGENT_TASK_MAX_CALLS; i++)
        if (t->calls[i].state == AT_CS_UNCERTAIN) n++;
    return n;
}
