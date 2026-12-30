// agent_tools_internal.h — private seam between the local file/shell tools
// (agent_tools.c), the screenshot backend (agent_shot.c) and the native
// desktop helpers (agent_desktop.c).
#ifndef KLLM_AGENT_TOOLS_INTERNAL_H
#define KLLM_AGENT_TOOLS_INTERNAL_H
#include <signal.h>
#include <stddef.h>
#include "perception_engine.h"

// Frontend Ctrl-C flag owned by agent_tools.c.
volatile sig_atomic_t *agent_tools_interrupt_flag(void);

// Screenshot tool backend (agent_shot.c); called by agent_tool_run().
int agent_tool_screenshot(const char *args, char **out);

// On-demand camera frame tool (agent_camera.c): one fresh BMP via the
// existing view_image/VLM marker path, removed at turn end.
int agent_tool_view_camera(const char *args, char **out);
void agent_camera_cleanup_ephemeral(void);
char *agent_camera_scrub_markers(const char *text);
void agent_camera_reset_state(void);
char *agent_camera_rooms_listing(void);
// Compact face/person hint from a camera frame (NULL when face models or the
// camera-faces switch are unavailable). ex() uses a caller backend for tests.
char *agent_camera_face_hint(const unsigned char *rgb, int w, int h);
char *agent_camera_face_hint_ex(const PerceptionBackend *be,
                                const unsigned char *rgb, int w, int h);

// Shared device registry (agent_devices.c): cameras, microphones, speakers,
// sensors, switches. KEPLER_DEVICES is the authoritative registry; without it
// KEPLER_CAMERAS stays a camera-only alias map and a single default camera is
// synthesized from KEPLER_VIDEO_SRC. Model-facing names are aliases only:
// sources/paths/URLs are never returned in listings or errors.
#define AGENT_DEVICE_MAX        32
#define AGENT_DEVICE_ALIAS_MAX  64
#define AGENT_DEVICE_SOURCE_MAX 512
#define AGENT_DEVICE_ROOM_MAX   64
#define AGENT_DEVICE_CAPS_MAX   128
#define AGENT_DEVICE_LABEL_MAX  96

typedef struct {
    char alias[AGENT_DEVICE_ALIAS_MAX];
    char kind[16];
    char source[AGENT_DEVICE_SOURCE_MAX];
    char room[AGENT_DEVICE_ROOM_MAX];
    char caps[AGENT_DEVICE_CAPS_MAX];
    char label[AGENT_DEVICE_LABEL_MAX];
} AgentDevice;

// Normalize an alias the same way for every device kind (lowercase ASCII and
// Cyrillic, drop spaces/underscores/dashes).
void agent_device_norm(const char *in, char *out, size_t cap);
// Default source for the implicit camera when neither KEPLER_DEVICES nor
// KEPLER_CAMERAS is set: KEPLER_VIDEO_SRC, else a readable /dev/video0 on
// POSIX, else synthetic.
int agent_devices_default_video_source(char *out, size_t cap);
const char *agent_devices_default_camera_source(char *buf, size_t cap);
// Load all configured devices. Returns the count (0 when an explicit registry
// is invalid or nothing is configured).
int agent_devices_load(AgentDevice *out, int max);
// Load only devices of `kind` (e.g. "camera", "mic", "speaker").
int agent_devices_load_kind(AgentDevice *out, int max, const char *kind);
// Find a device of `kind` (NULL matches any kind) by alias/room. Empty name
// picks "default" or the only device of that kind. Returns index or -1.
int agent_device_find(const AgentDevice *devs, int n, const char *kind,
                      const char *name);
// Comma-joined aliases of one kind (source-free, for model-facing text).
void agent_device_aliases(const AgentDevice *devs, int n, const char *kind,
                          char *out, size_t cap);
// Compact source-free registry line for the system prompt ("" when only the
// implicit single default camera exists).
char *agent_devices_prompt_listing(void);

int agent_tool_list_devices(const char *args, char **out);
int agent_tool_listen_mic(const char *args, char **out);
int agent_tool_speak(const char *args, char **out);

// Full-screen capture primitives also used by the active-window and
// voice-context paths.
int agent_capture_desktop(const char *path);
int agent_capture_url(const char *url, const char *path);
#if defined(_WIN32)
int agent_capture_windows(const char *path, int active);
#endif

// Native desktop helpers (agent_desktop.c).
int agent_desktop_active_window(char **out);
int agent_desktop_capture_active(const char *path, int *fell_back, char **err);
int agent_desktop_clipboard_read(char **out);
int agent_desktop_clipboard_write(const char *text, char **err);
int agent_desktop_type_text(const char *text, char **err);
int agent_desktop_press_key(const char *key, char **err);
int agent_desktop_mouse(const char *action, int x, int y, const char *button,
                        int amount, char **err);
int agent_desktop_open(const char *target, char **err);
int agent_desktop_volume(const char *action, int percent, int step,
                         char **out, char **err);
int agent_desktop_player(const char *action, char **out, char **err);
int agent_desktop_brightness(const char *action, int percent, int step,
                             char **out, char **err);
int agent_desktop_notify(const char *title, const char *body, char **err);
int agent_desktop_window(const char *action, const char *match,
                         char **out, char **err);

// Read-only native system facts (agent_sysinfo.c).
int agent_system_info(char **out);

// Read-only inspection command (agent_check.c): argv without a shell, strict
// program/git-subcommand allowlist, no file writes.
int agent_check_command(const char *command, char **out);
// Same validation without executing: 1 when the command is provably a
// check_command-style read-only inspection (used to classify run_command).
int agent_check_command_read_only(const char *command);

// Text-file editing, undo snapshots and journals (agent_edit.c).
// edit_file accepts old/new exact replacement or a unified diff patch.
int agent_edit_file(const char *args, char **out);
// undo_edit restores a recorded edit by id, path or latest undoable entry.
int agent_edit_undo(const char *args, char **out);
// change_log lists recent changes (and the action audit with audit=true).
int agent_edit_log(const char *args, char **out);
// Append a side-effect audit event; best-effort (returns 0 or -1).
int agent_edit_record_audit(const char *tool, const char *summary,
                            const char *resource, int ok);
// Same, recording the execution call_id next to the result.
int agent_edit_record_audit_call(const char *tool, const char *summary,
                                 const char *resource, const char *call_id,
                                 int ok);
// Same, with an optional short detail string (shell exit/cwd/env/output
// fingerprints). Written as JSON "detail" only when non-empty.
int agent_edit_record_audit_detail(const char *tool, const char *summary,
                                   const char *resource, const char *call_id,
                                   int ok, const char *detail);
// Append a non-undoable write_file/write_doc/write_report change entry.
int agent_edit_note_write(const char *tool, const char *path, long long bytes);

// Read-only recursive path search (agent_search.c).
int agent_find_files(const char *path, const char *query, int limit,
                     char **out);
int agent_search_text(const char *path, const char *query, int limit,
                      char **out);
// Protected personal stores (persons/faces/voices/memory/graph/presence,
// passphrase file): direct file tools and read-only commands must not touch
// them. is_sensitive: path is inside/equals a store; reaches_sensitive: also
// true for an ancestor directory whose traversal would reach a store.
int agent_path_is_sensitive(const char *path);
int agent_path_reaches_sensitive(const char *path);

// Native read-only CSV/TSV query (agent_table.c): streaming ingest with
// auto delimiter/header, cleanup, where/sort/group aggregates and metrics.
int agent_table_query(const char *path, const char *sheet,
                      const char *delimiter, int header,
                      const char *where_expr, const char *sort_col, int desc,
                      const char *group_by, const char *agg, int limit,
                      int offset, char **out);

// Shared native zlib/Deflate decoder (agent_pdf_read.c), also used by xlsx
// ingest. Returns 0 on success; err is set to a concrete message on failure.
int agent_zlib_inflate(const unsigned char *src, size_t n,
                       unsigned char **out, size_t *outn, char **err);

// Native .xlsx reader (agent_xlsx.c): first worksheet or named sheet to CSV
// rows, with shared/inline strings and XML entity decoding. Returns 0 and
// malloc'd csv/sheet name on success.
int agent_xlsx_sheet_csv(const char *path, const char *want_sheet,
                         char **csv_out, size_t *len_out,
                         char **sheet_out, char **err);

// Read-only web fetch, search and readable-text extraction (agent_web.c).
int agent_web_canonical_url(const char *in, char **out);
int agent_web_canonical_query(const char *in, char **out);
int agent_web_fetch(const char *url, int max_chars, int offline, char **out);
int agent_web_search(const char *query, int limit, int offline, char **out);

// Native Chrome DevTools Protocol page reader (agent_browser.c).
int agent_browser_read_page(int tab, int max_chars, int max_links,
                            int main_text, int show_logs, char **out);
int agent_browser_action(int tab, const char *action, const char *url,
                         const char *selector, const char *value, char **out);

// Native document writer (agent_docs.c): Markdown-lite to html/docx,
// CSV to xlsx, plus txt/md/csv/json passthrough.
int agent_doc_write(const char *path, const char *format, const char *title,
                    const char *content, char **out, char **err);

// Structured report templates (agent_report.c): builds Markdown-lite from
// report/brief/memo/slides templates plus numbered sources and delegates to
// the native document writers above.
typedef struct {
    const char *path;
    const char *format;
    const char *template_name;
    const char *title;
    const char *subtitle;
    const char *summary;
    const char *content;
    const char *author;
    const char *date;
    const char *to;
    const char *lang;
    const char *sources_json;   // raw JSON array value (or NULL)
} AgentReportSpec;
int agent_report_write(const AgentReportSpec *spec, char **out, char **err);

// Native PDF text extraction (agent_pdf_read.c): returns allocated UTF-8 text
// or a concrete error for encrypted, malformed or image-only PDFs.
int agent_pdf_extract(const unsigned char *data, size_t n, char **out,
                      char **err);

// Built-in local long-term memory (agent_memory.c): durable facts and
// preferences with versions, scopes, tags, TTL and local lexical search.
#define AGENT_MEMORY_IMPORT_MAX (4 * 1024 * 1024)

typedef struct {
    int entries;    // non-expired entries in the snapshot
    int added;      // new entries written (all entries in replace mode)
    int updated;    // existing entries rewritten by a merge
    int unchanged;  // existing entries identical to the snapshot
    int expired;    // expired snapshot entries skipped
} AgentMemoryImportStats;

#define AGENT_MEMORY_MAX_CANDIDATES 16

typedef struct {
    char *key;      // proposed memory key (stable for profile rules/hash)
    char *content;  // normalized sentence to save as the fact
    char *scope;    // resolved scope (default "global")
    char *tags;     // resolved tags (default "auto" / "auto,profile")
    char *source;   // rule that produced it: explicit/name/location/...
} AgentMemoryCandidate;

int agent_memory_save(const char *key, const char *content, const char *scope,
                      const char *tags, long long ttl, char **out,
                      char **err);
// 1 when a non-expired entry with this scope+key exists, 0 when absent, -1 on
// store error (err filled). Used by episode consolidation to stay idempotent.
int agent_memory_has(const char *key, const char *scope, char **err);
// Speaker-scoped variants: `speaker` is an optional voice identity (NULL/empty
// stores a shared entry). Recall with a speaker returns that person's entries
// plus, when include_global is set, unscoped entries in the global scope.
int agent_memory_save_speaker(const char *key, const char *content,
                              const char *scope, const char *tags,
                              const char *speaker, long long ttl,
                              char **out, char **err);
int agent_memory_recall_speaker(const char *query, const char *scope,
                                const char *tag, const char *speaker,
                                int include_global, int limit, int history,
                                char **out, char **err);
int agent_memory_forget_speaker(const char *key, const char *scope,
                                const char *speaker, int all, char **out,
                                char **err);
int agent_memory_rename_speaker(const char *old_speaker,
                                const char *new_speaker, int *moved_out,
                                char **err);
struct PersonBook;
int agent_memory_sync_person_ids(struct PersonBook *pb, int *updated_out,
                                char **err);
int agent_memory_extract(const char *text, const char *scope,
                         const char *tags, AgentMemoryCandidate **cands,
                         int *ncands, char **err);
int agent_memory_profile_name(const char *content, char *out, size_t cap);
void agent_memory_candidates_free(AgentMemoryCandidate *cands, int ncands);
int agent_memory_recall(const char *query, const char *scope, const char *tag,
                        int limit, int history, char **out, char **err);
int agent_memory_forget(const char *key, const char *scope, int all,
                        char **out, char **err);
int agent_memory_path(char **out, char **err);
int agent_memory_convert_atrest(int encrypt, int *changed, char **err);
int agent_graph_convert_atrest(int encrypt, int *changed, char **err);
int agent_memory_export(const char *query, const char *scope, const char *tag,
                        int limit, char **out, char **err);
int agent_memory_import(const char *json, size_t len, int replace,
                        AgentMemoryImportStats *stats, char **out, char **err);

// Built-in local schedule/reminders (agent_schedule.c): persistent reminders
// with an optional repeat interval, catch-up collapsing and a bounded audit
// log of fired notifications.
#define AGENT_SCHEDULE_MAX_JOBS 500
#define AGENT_SCHEDULE_MAX_TITLE 128
#define AGENT_SCHEDULE_MAX_MESSAGE 4096
#define AGENT_SCHEDULE_MAX_EVERY (10LL * 365 * 24 * 3600)
#define AGENT_SCHEDULE_MAX_CRON 128
#define AGENT_SCHEDULE_MAX_WATCH 4096
#define AGENT_SCHEDULE_MAX_WEB 2048
#define AGENT_SCHEDULE_MAX_EVENT 64
#define AGENT_SCHEDULE_MAX_SPEAKER 64
#define AGENT_SCHEDULE_DEFER_TTL 1800LL

typedef struct {
    int fired;          // reminders delivered (or logged) this run
    int notified;       // notify-send completed successfully
    int notify_failed;  // notify-send missing or failed; reminder still logged
    int spoken;         // optional announce callback accepted/played
    int speak_failed;   // optional announce callback unavailable or failed
    int deferred;       // speaker-targeted reminders held for an absent addressee
    int expired;        // deferred reminders dropped after the TTL elapsed
    long long missed;   // missed repeat occurrences collapsed into one firing
    long long next_due; // earliest remaining due time after the run (0 = none)
} AgentScheduleRunStats;

// Optional per-reminder voice hook for agent_schedule_run_ex(). Return 0 when
// announced/queued, 1 when voice output is unavailable and 2 on failure;
// `err` is a short reason for nonzero returns. Announcement failures are
// non-fatal and never suppress notification, history or the reminder update.
typedef int (*AgentScheduleAnnounceFn)(const char *title, const char *message,
                                      char *err, size_t errcap, void *ctx);

int agent_schedule_add(const char *title, const char *message, long long due,
                       long long every, long long now, long long *id_out,
                       int json, char **out, char **err);
int agent_schedule_add_cron(const char *title, const char *message,
                            const char *cron, long long now,
                            long long *id_out, int json, char **out,
                            char **err);
int agent_schedule_add_watch(const char *title, const char *message,
                             const char *watch, long long now,
                             long long *id_out, int json, char **out,
                             char **err);
int agent_schedule_add_web(const char *title, const char *message,
                           const char *url, long long now,
                           long long *id_out, int json, char **out,
                           char **err);
int agent_schedule_add_event(const char *title, const char *message,
                             const char *event, long long now,
                             long long *id_out, int json, char **out,
                             char **err);

// Speaker-targeted variants: when `speaker` is non-empty the reminder is only
// announced while that identity is present in the fresh presence snapshot;
// otherwise delivery is deferred (one-shot) or skipped until the addressee
// appears. Empty/NULL speaker behaves exactly like the untargeted calls above.
int agent_schedule_add_speaker(const char *title, const char *message,
                               const char *speaker, long long due,
                               long long every, long long now,
                               long long *id_out, int json, char **out,
                               char **err);
int agent_schedule_add_cron_speaker(const char *title, const char *message,
                                    const char *cron, const char *speaker,
                                    long long now, long long *id_out, int json,
                                    char **out, char **err);
int agent_schedule_add_watch_speaker(const char *title, const char *message,
                                     const char *watch, const char *speaker,
                                     long long now, long long *id_out, int json,
                                     char **out, char **err);
int agent_schedule_add_web_speaker(const char *title, const char *message,
                                   const char *url, const char *speaker,
                                   long long now, long long *id_out, int json,
                                   char **out, char **err);
int agent_schedule_add_event_speaker(const char *title, const char *message,
                                     const char *event, const char *speaker,
                                     long long now, long long *id_out,
                                     int json, char **out, char **err);
int agent_schedule_list(long long now, int limit, int history, int json,
                        char **out, char **err);
int agent_schedule_cancel(long long id, int json, char **out, char **err);
int agent_schedule_run(long long now, AgentScheduleRunStats *stats, int json,
                       char **out, char **err);
int agent_schedule_run_ex(long long now, AgentScheduleRunStats *stats, int json,
                          AgentScheduleAnnounceFn announce, void *announce_ctx,
                          char **out, char **err);
int agent_schedule_next(long long *due_out, char **err);
int agent_schedule_log(int limit, int json, char **out, char **err);
int agent_schedule_path(char **out, char **err);
int agent_schedule_convert_atrest(int encrypt, int *changed, char **err);
// Exclusive non-blocking daemon lock; returns the held token or NULL.
void *agent_schedule_daemon_lock(char **err);

// Read-only snapshot used by the visual planner (tools + `kepler planner`).
// All strings are owned copies; free with agent_schedule_snapshot_free().
typedef struct {
    long long id;
    char *title;
    char *message;
    long long due;
    long long every;
    char *cron;
    char *watch;
    char *web;
    char *event;
    char *event_sig;
    char *speaker;
    long long defer_until;
    long long created;
    long long updated;
    long long last_fired;
    long long fired;
} AgentScheduleJobInfo;

typedef struct {
    long long at;
    long long id;
    char *title;
    char *message;
    long long due;
    long long next;
    long long missed;
    char *watch;
    char *web;
    char *event;
    char *speaker;
    char notify[16];
    char *error;
} AgentScheduleHistInfo;

typedef struct {
    AgentScheduleJobInfo *jobs;
    int njobs;
    AgentScheduleHistInfo *history;
    int nhistory;
} AgentScheduleSnapshot;

int agent_schedule_snapshot(long long now, int history_limit,
                            AgentScheduleSnapshot *out, char **err);
void agent_schedule_snapshot_free(AgentScheduleSnapshot *s);

// Persistent local task queue (agent_queue.c): argv commands without a shell,
// bounded output tails, per-attempt timeouts, retry backoff, crash recovery
// and a single-worker lock. Stored in local JSONL under
// $KEPLER_QUEUE_DIR / $XDG_DATA_HOME/kepler/queue / ~/.local/share/kepler/queue.
#define AGENT_QUEUE_MAX_TASKS 500
#define AGENT_QUEUE_MAX_ARGS 64
#define AGENT_QUEUE_MAX_ARG 4096
#define AGENT_QUEUE_MAX_CMD 16384
#define AGENT_QUEUE_MAX_ATTEMPTS 20
#define AGENT_QUEUE_MAX_TIMEOUT 86400LL
#define AGENT_QUEUE_MAX_OUTPUT (64 * 1024)
#define AGENT_QUEUE_MAX_DUE (10LL * 365 * 24 * 3600)
#define AGENT_QUEUE_MAX_PROMPT 4096
#define AGENT_QUEUE_MAX_STEPS 100
#define AGENT_QUEUE_DEFAULT_STEPS 20
#define AGENT_QUEUE_MAX_POLICY 32
#define AGENT_QUEUE_MAX_POLICY_RULE 511
#define AGENT_QUEUE_MAX_MODEL 512
#define AGENT_QUEUE_MAX_TOKEN_LIMIT 1048576

typedef struct {
    const char *prompt;
    const char *mode;                   // "agent" (default) or "plan"
    int max_steps;                      // 0 = default, 1..AGENT_QUEUE_MAX_STEPS
    const char *const *policy;          // "tool pattern allow|ask|deny" rules
    int npolicy;
    int allow_tools;
    int auto_approve;
    const char *model;                  // optional explicit model path
    int ctx;                            // optional context size (0 = default)
    int npred;                          // optional max new tokens (0 = default)
    const char *task_id;                // stable child task id (default task-<id>)
    const char *parent_session;         // journal path or session id (optional)
} AgentQueueAgentSpec;

typedef struct {
    int ran;            // tasks executed this run
    int succeeded;      // finished with exit status 0
    int retried;        // failed attempts rescheduled for retry
    int failed;         // exhausted attempts or recovered failed
    int cancelled;      // result discarded because the task disappeared
    int recovered;      // stale \"running\" tasks recovered after a crash
    long long next_due; // earliest pending due time after the run (0 = none)
} AgentQueueRunStats;

int agent_queue_add(char *const *argv, int argc, long long due,
                    int max_attempts, long long timeout, long long now,
                    long long *id_out, int json, char **out, char **err);
int agent_queue_add_agent(const AgentQueueAgentSpec *spec, long long due,
                          int max_attempts, long long timeout, long long now,
                          long long *id_out, int json, char **out, char **err);
// Synchronous subagent run for the run_subagent tool: insert the agent task
// already marked running (so no background worker can pick it up), execute it
// to completion now and return its compact task_result envelope JSON. The full
// child transcript stays in the child journal; no task_result record is
// appended to the parent journal (the tool result already carries it).
int agent_queue_run_subagent(const AgentQueueAgentSpec *spec,
                             long long timeout, long long now,
                             long long *id_out, char **result_json,
                             char **err);
int agent_queue_list(int limit, const char *status_filter, long long now,
                     int json, char **out, char **err);
int agent_queue_show(long long id, int json, char **out, char **err);
int agent_queue_cancel(long long id, int json, char **out, char **err);
int agent_queue_clear(int json, char **out, char **err);
int agent_queue_path(char **out, char **err);
int agent_queue_convert_atrest(int encrypt, int *changed, char **err);
int agent_queue_run(long long now, int max_tasks, int json,
                    AgentQueueRunStats *stats, char **out, char **err);
// Same as agent_queue_run when the caller already holds worker.lock from
// agent_queue_worker_lock() for the whole worker lifetime (daemon loop).
int agent_queue_run_locked(long long now, int max_tasks, int json,
                           AgentQueueRunStats *stats, char **out, char **err);
// Exclusive non-blocking queue worker lock; returns the held token or NULL.
void *agent_queue_worker_lock(char **err);
// Optional graceful-shutdown flag polled while a task child is running: when
// set, the child group is terminated (SIGTERM then SIGKILL) and the task is
// left pending with its attempt not consumed. Pass NULL to clear.
void agent_queue_set_cancel_flag(const volatile sig_atomic_t *flag);
// Cancel the currently running synchronous subagent (`run_subagent`): its
// child process group is terminated and its result becomes "cancelled".
void agent_queue_cancel_subagent(void);

// Read-only snapshot used by the visual planner (tools + `kepler planner`).
typedef struct {
    long long id;
    int agent;
    char *label;
    char *status;
    char *task_id;
    char *parent_session;
    char *journal;
    char *summary;
    char *spoken_answer;
    long long due;
    int attempts;
    int max_attempts;
    int exit_code;
    long long timeout;
    char *error;
    long long created;
    long long updated;
    long long last_run;
    long long started;
    long long finished;
} AgentQueueTaskInfo;

typedef struct {
    AgentQueueTaskInfo *tasks;
    int ntasks;
} AgentQueueSnapshot;

int agent_queue_snapshot(long long now, const char *status_filter,
                         AgentQueueSnapshot *out, char **err);
void agent_queue_snapshot_free(AgentQueueSnapshot *s);

// Self-contained HTML dashboard for the visual planner: month calendar of
// upcoming reminders plus trigger, queue and history panels. Returns an
// allocated HTML document (UTF-8) or an error.
typedef struct {
    int interactive;            // inline search/filter script (static and served)
    int served;                 // action forms, month links and live refresh
    unsigned long long revision; // state hash embedded for live refresh
    const char *csrf;           // hidden form token (served mode)
    const char *notice;         // optional flash message, HTML-escaped
    int notice_is_error;        // style the flash message as an error
} AgentPlannerOptions;

char *agent_planner_render_html(long long now, int year, int month,
                                const AgentScheduleSnapshot *sched,
                                const AgentQueueSnapshot *queue, char **err);
char *agent_planner_render_html_ex(long long now, int year, int month,
                                   const AgentScheduleSnapshot *sched,
                                   const AgentQueueSnapshot *queue,
                                   const AgentPlannerOptions *opts,
                                   char **err);

// Native process table and signalling (agent_processes.c).
int agent_list_processes(int limit, char **out);
int agent_kill_process(long pid, const char *signal_name, char **out, char **err);

#endif
