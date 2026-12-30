// agent_tools.c — local tools and argument parsing for the interactive chat.
// This is frontend code: it links into tools/chat and its test, not libkepler.
#include "kl_platform.h"
#include "agent_tools.h"
#include "agent_graph.h"
#include "agent_tools_internal.h"
#include "agent_shell.h"
#include "calc.h"
#include "clocksub.h"
#include "kl_json.h"
#include "kl_util.h"
#include "session_search.h"
#include "sensor_policy.h"
#include "voice_profile.h"
#include "person_store.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define READ_MAX_BYTES  (48 * 1024)
#define READ_MAX_LINES  2000
#define LIST_MAX_ENTRIES 300
#define LIST_MAX_BYTES   (16 * 1024)
#define WRITE_MAX_BYTES (1024 * 1024)
#define RUN_MAX_BYTES   (64 * 1024)
#define RUN_TIMEOUT_MS  30000

static KlMutex *g_journal_mtx;
static int g_journal_mtx_once;
static void journal_mtx_init(void) { g_journal_mtx = kl_mutex_new(); }
static KlMutex *journal_mtx(void) {
    kl_once(&g_journal_mtx_once, journal_mtx_init);
    return g_journal_mtx;
}
static char *g_journal_path;

void agent_tools_set_journal(const char *path) {
    char *copy = path && *path ? strdup(path) : NULL;
    if (path && *path && !copy) return;
    kl_mutex_lock(journal_mtx());
    free(g_journal_path);
    g_journal_path = copy;
    kl_mutex_unlock(journal_mtx());
}

static int tool_sensitive_deny(const char *path, char **out) {
    if (!agent_path_is_sensitive(path)) return 0;
    *out = kl_asprintf("ERROR: %s is part of a protected personal data store; "
                       "direct file access is not allowed (use the person/"
                       "memory tools).", path);
    return 1;
}

static char *journal_path_dup(void) {
    kl_mutex_lock(journal_mtx());
    char *copy = g_journal_path ? strdup(g_journal_path) : NULL;
    kl_mutex_unlock(journal_mtx());
    return copy;
}

// Active speaker identity for voice turns. Protected because the async TUI
// worker may run a turn while capture state is updated on the main thread.
static KlMutex *g_speaker_mtx;
static int g_speaker_mtx_once;
static void speaker_mtx_init(void) { g_speaker_mtx = kl_mutex_new(); }
static KlMutex *speaker_mtx(void) {
    kl_once(&g_speaker_mtx_once, speaker_mtx_init);
    return g_speaker_mtx;
}
static char g_active_speaker[VP_NAME_MAX];
static char g_active_role[VP_ROLE_MAX];

void agent_tools_set_active_speaker(const char *name, const char *role) {
    KlMutex *mu = speaker_mtx();
    if (!mu) return;
    kl_mutex_lock(mu);
    if (name && *name) {
        snprintf(g_active_speaker, sizeof g_active_speaker, "%.60s", name);
        snprintf(g_active_role, sizeof g_active_role, "%.15s",
                 role && *role ? role : "member");
    } else {
        g_active_speaker[0] = 0;
        g_active_role[0] = 0;
    }
    kl_mutex_unlock(mu);
}

const char *agent_tools_active_speaker(void) {
    static _Thread_local char copy[VP_NAME_MAX];
    KlMutex *mu = speaker_mtx();
    copy[0] = 0;
    if (!mu) return copy;
    kl_mutex_lock(mu);
    memcpy(copy, g_active_speaker, sizeof copy);
    kl_mutex_unlock(mu);
    copy[sizeof copy - 1] = 0;
    return copy;
}

const char *agent_tools_active_speaker_role(void) {
    static _Thread_local char copy[VP_ROLE_MAX];
    KlMutex *mu = speaker_mtx();
    copy[0] = 0;
    if (!mu) return copy;
    kl_mutex_lock(mu);
    memcpy(copy, g_active_role, sizeof copy);
    kl_mutex_unlock(mu);
    copy[sizeof copy - 1] = 0;
    return copy;
}

// Effective speaker for a memory tool call: explicit non-empty argument wins,
// otherwise the active voice speaker (if any). Returns a malloc'd string or
// NULL (legacy shared/global call).
static char *tool_mem_speaker(const char *args) {
    char *s = agent_arg_dup(args, "speaker");
    if (s) {
        char *p = s;
        while (*p && isspace((unsigned char)*p)) p++;
        char *e = p + strlen(p);
        while (e > p && isspace((unsigned char)e[-1])) e--;
        *e = 0;
        if (p != s) memmove(s, p, (size_t)(e - p) + 1);
        // An explicit empty speaker means shared/global even when a voice
        // identity is active; return it so callers can tell it from absent.
        return s;
    }
    const char *active = agent_tools_active_speaker();
    return active && *active ? strdup(active) : NULL;
}

// Expand tool paths: ~/... and the desktop aliases (Desktop/..., Рабочий
// стол/... and ~/Desktop/...) resolve to real directories.
int agent_tool_expand_path(const char *in, char *out, size_t cap) {
    if (!in) in = "";
    char home[PATH_MAX];
    if (kl_platform_home_dir(home, sizeof home) != 0) home[0] = 0;
    char desk[PATH_MAX];
    int have_desk = agent_desktop_dir(desk, sizeof desk) == 0;
    if (home[0] && !strcmp(in, "~")) {
        if (snprintf(out, cap, "%s", home) >= (int)cap) return -1;
        return 0;
    }
    if (home[0] && !strncmp(in, "~/", 2)) {
        const char *rest = in + 2;
        if (have_desk && (!strncmp(rest, "Desktop", 7) &&
                          (rest[7] == 0 || rest[7] == '/'))) {
            if (snprintf(out, cap, "%s%s", desk, rest + 7) >= (int)cap) return -1;
            return 0;
        }
        {
            static const char ru_desk[] = "Рабочий стол";
            size_t rl = sizeof ru_desk - 1;
            if (have_desk && !strncmp(rest, ru_desk, rl) &&
                (rest[rl] == 0 || rest[rl] == '/')) {
                if (snprintf(out, cap, "%s%s", desk, rest + rl) >= (int)cap) return -1;
                return 0;
            }
        }
        if (snprintf(out, cap, "%s/%s", home, rest) >= (int)cap) return -1;
        return 0;
    }
    if (have_desk) {
        const char *rest = NULL;
        if (!strncasecmp(in, "Desktop", 7) && (in[7] == 0 || in[7] == '/'))
            rest = in + 7;
        else if (!strncmp(in, "Рабочий стол", strlen("Рабочий стол")) &&
                 (in[strlen("Рабочий стол")] == 0 || in[strlen("Рабочий стол")] == '/'))
            rest = in + strlen("Рабочий стол");
        if (rest) {
            if (snprintf(out, cap, "%s%s", desk, rest) >= (int)cap) return -1;
            return 0;
        }
    }
    if (snprintf(out, cap, "%s", in) >= (int)cap) return -1;
    return 0;
}

// ---- tool declarations -----------------------------------------------------

static const ChatTool g_agent[] = {
    { "read_file",
      "Read text/PDF lines (scanned pages OCR/vision).",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"offset\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"path\"]}" },
    { "list_dir",
      "List directory (default cwd).",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}" },
    { "view_image",
      "View image (PNG/JPEG/BMP/WebP/GIF) with vision.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}" },
    { "view_camera",
      "Capture camera frames for vision (needs approval; ephemeral). device/room alias, frames 1-4, interval_ms.",
      "{\"type\":\"object\",\"properties\":{\"device\":{\"type\":\"string\"},\"room\":{\"type\":\"string\"},\"frames\":{\"type\":\"integer\"},\"interval_ms\":{\"type\":\"integer\"}}}" },
    { "list_devices",
      "List cameras/microphones/speakers/sensors/switches by kind/room; sources hidden.",
      "{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\"},\"room\":{\"type\":\"string\"}}}" },
    { "listen_mic",
      "Record 1-15s from microphone alias (default system), local ASR transcript; audio discarded (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"device\":{\"type\":\"string\"},\"seconds\":{\"type\":\"integer\"}}}" },
    { "speak",
      "Speak text aloud through a speaker alias (default = system output) with local TTS (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"device\":{\"type\":\"string\"},\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}" },
    { "find_files",
      "Find paths whose name contains substring (case-insensitive).",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"query\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"query\"]}" },
    { "search_text",
      "Search text files for substring; returns path:line: text.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"query\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"query\"]}" },
    { "table_query",
      "CSV/TSV/XLSX filter/sort/group with metrics.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"sheet\":{\"type\":\"string\"},\"delimiter\":{\"type\":\"string\"},\"header\":{\"type\":\"boolean\"},\"where\":{\"type\":\"string\"},\"sort\":{\"type\":\"string\"},\"desc\":{\"type\":\"boolean\"},\"group_by\":{\"type\":\"string\"},\"agg\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"},\"offset\":{\"type\":\"integer\"}},\"required\":[\"path\"]}" },
    { "fetch_url",
      "Fetch http(s) URL as text (read-only); offline reads cache. Use after web_search for live facts. Leave max_chars at the 8000 default (or raise it) for forecast/news/table pages; small values cut off the answer below banners and navigation.",
      "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"},\"max_chars\":{\"type\":\"integer\"},\"offline\":{\"type\":\"boolean\"}},\"required\":[\"url\"]}" },
    { "web_search",
      "Live web search (DuckDuckGo, read-only); offline searches cache. Use FIRST for weather, news, prices, current events; include the requested date in the query and always fetch_url the best result for details.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"},\"offline\":{\"type\":\"boolean\"}},\"required\":[\"query\"]}" },
    { "read_page",
      "Read open Chromium tab text/links; main=true main text, errors=true console errors (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"tab\":{\"type\":\"integer\"},\"max_chars\":{\"type\":\"integer\"},\"max_links\":{\"type\":\"integer\"},\"main\":{\"type\":\"boolean\"},\"errors\":{\"type\":\"boolean\"}}}" },
    { "browser_action",
      "Control Chromium tab: navigate/reload/back/forward/click/fill (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"tab\":{\"type\":\"integer\"},\"action\":{\"type\":\"string\"},\"url\":{\"type\":\"string\"},\"selector\":{\"type\":\"string\"},\"value\":{\"type\":\"string\"}},\"required\":[\"action\"]}" },
    { "memory_save",
      "Save durable memory; same scope+key keeps history. Optional speaker scopes entry (default active speaker). Profile: tags \"profile\" (and \"media\" for evidence with path in content) (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\"},\"tags\":{\"type\":\"string\"},\"speaker\":{\"type\":\"string\"},\"ttl\":{\"type\":\"integer\"}},\"required\":[\"key\",\"content\"]}" },
    { "memory_recall",
      "Search/list durable memory; omit query to list. With an active voice speaker returns their entries plus shared global ones.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\"},\"tag\":{\"type\":\"string\"},\"speaker\":{\"type\":\"string\"},\"include_global\":{\"type\":\"boolean\"},\"limit\":{\"type\":\"integer\"},\"history\":{\"type\":\"boolean\"}}}" },
    { "memory_forget",
      "Delete memory by key/scope or all=true (needs approval). Scoped to the active speaker unless speaker is given.",
      "{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\"},\"speaker\":{\"type\":\"string\"},\"all\":{\"type\":\"boolean\"}}}" },
    { "person_lookup",
      "Read person profiles (id/name/role/status/aliases/notes) by name or id; omit name to list.",
      "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}}}" },
    { "enroll_speaker",
      "Enroll or name the current voice speaker. Unrecognized voices already get a provisional guest-N profile from their voice; calling this with their real name renames/promotes that profile and migrates their facts (otherwise it enrolls recent speech phrases). Confirm name and role with the user first; the first person becomes owner, others join as member/guest and ownership changes only via transfer_owner (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"},\"role\":{\"type\":\"string\"}},\"required\":[\"name\"]}" },
    { "transfer_owner",
      "Explicitly transfer the primary owner voice role from the current owner to another enrolled speaker (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"from\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"}},\"required\":[\"from\",\"to\"]}" },
    { "memory_extract",
      "Suggest memory candidates from text (does not save; show to user).",
      "{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\"},\"tags\":{\"type\":\"string\"}},\"required\":[\"text\"]}" },
    { "session_search",
      "Search/list past chat journal records (BM25; scope current/all) including compacted originals; filter by session, role, person, tool and time; paginate with offset.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\"},\"session\":{\"type\":\"string\"},\"role\":{\"type\":\"string\"},\"person\":{\"type\":\"string\"},\"tool\":{\"type\":\"string\"},\"since\":{\"type\":\"integer\"},\"until\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"},\"offset\":{\"type\":\"integer\"},\"snippet_chars\":{\"type\":\"integer\"}}}" },
    { "session_read",
      "Read full journal records by session and record or offset/limit.",
      "{\"type\":\"object\",\"properties\":{\"session\":{\"type\":\"string\"},\"record\":{\"type\":\"integer\"},\"offset\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}}}" },
    { "graph_query",
      "Graph search; read-only.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"},\"entity\":{\"type\":\"string\"},\"rel\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}}}" },
    { "graph_link",
      "Graph link/forget; approval.",
      "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"from\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"},\"rel\":{\"type\":\"string\"},\"from_type\":{\"type\":\"string\"},\"to_type\":{\"type\":\"string\"},\"source\":{\"type\":\"string\"},\"confidence\":{\"type\":\"number\"},\"note\":{\"type\":\"string\"},\"entity\":{\"type\":\"string\"}}}" },
    { "schedule_add",
      "Schedule reminder: one trigger in/at/cron/watch/web/event, repeat every; in/at with every; optional speaker targets it at that enrolled person (default active speaker; use \"all\" for everyone); needs approval.",
      "{\"type\":\"object\",\"properties\":{\"message\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"in\":{\"type\":\"integer\"},\"at\":{\"type\":\"integer\"},\"every\":{\"type\":\"integer\"},\"cron\":{\"type\":\"string\"},\"watch\":{\"type\":\"string\"},\"web\":{\"type\":\"string\"},\"event\":{\"type\":\"string\"},\"speaker\":{\"type\":\"string\"}},\"required\":[\"message\"]}" },
    { "schedule_list",
      "List scheduled reminders; history=true includes fired.",
      "{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"},\"history\":{\"type\":\"boolean\"}}}" },
    { "schedule_cancel",
      "Cancel reminder by id (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"}},\"required\":[\"id\"]}" },
    { "queue_list",
      "List background tasks (pending/running first).",
      "{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"},\"status\":{\"type\":\"string\"}}}" },
    { "queue_add",
      "Queue headless agent task in a child session (needs approval); optional mode=agent|plan, due in/at, policy rules.",
      "{\"type\":\"object\",\"properties\":{\"prompt\":{\"type\":\"string\"},\"mode\":{\"type\":\"string\"},\"in\":{\"type\":\"integer\"},\"at\":{\"type\":\"integer\"},\"max_steps\":{\"type\":\"integer\"},\"attempts\":{\"type\":\"integer\"},\"timeout\":{\"type\":\"integer\"},\"policy\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"allow_tools\":{\"type\":\"boolean\"},\"auto\":{\"type\":\"boolean\"},\"model\":{\"type\":\"string\"},\"ctx\":{\"type\":\"integer\"},\"npred\":{\"type\":\"integer\"},\"task_id\":{\"type\":\"string\"},\"parent_session\":{\"type\":\"string\"}},\"required\":[\"prompt\"]}" },
    { "queue_cancel",
      "Cancel task by id (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"}},\"required\":[\"id\"]}" },
    { "run_subagent",
      "Run a subagent in a child session and return its compact report (summary, findings, sources, artifacts, open_questions, actions, error); the full transcript stays in the child journal for session_search/session_read. Up to 4 per round run in parallel; nested spawning is disabled. role templates: research (default, read-only web/files/session search), files (edit files/docs, optional run_command with allow_tools), camera (view_camera/view_image), devices (list_devices/listen_mic/speak/view_camera), general (agent defaults, mutations need allow_tools). Needs approval.",
      "{\"type\":\"object\",\"properties\":{\"prompt\":{\"type\":\"string\"},\"role\":{\"type\":\"string\"},\"max_steps\":{\"type\":\"integer\"},\"timeout\":{\"type\":\"integer\"},\"allow_tools\":{\"type\":\"boolean\"},\"model\":{\"type\":\"string\"},\"ctx\":{\"type\":\"integer\"},\"npred\":{\"type\":\"integer\"}},\"required\":[\"prompt\"]}" },
    { "write_file",
      "Write text file at absolute path; refuses to overwrite an image.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}" },
    { "write_doc",
      "Write txt/md/csv/json/html/docx/xlsx/pptx/pdf from Markdown or CSV.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"format\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"path\",\"content\"]}" },
    { "write_report",
      "Write report/brief/memo/slides with numbered sources (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"format\":{\"type\":\"string\"},\"template\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"subtitle\":{\"type\":\"string\"},\"summary\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"},\"sources\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"author\":{\"type\":\"string\"},\"date\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"},\"lang\":{\"type\":\"string\"}},\"required\":[\"path\",\"title\"]}" },
    { "edit_file",
      "Edit an existing text file: exact old/new replacement or unified diff patch; undoable (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"old\":{\"type\":\"string\"},\"new\":{\"type\":\"string\"},\"patch\":{\"type\":\"string\"},\"replace_all\":{\"type\":\"boolean\"}},\"required\":[\"path\"]}" },
    { "undo_edit",
      "Undo a recorded edit_file change by id or path, or the latest; refuses if the file changed since (needs approval).",
      "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"},\"path\":{\"type\":\"string\"},\"force\":{\"type\":\"boolean\"}}}" },
    { "change_log",
      "List recent file changes (edit_file/write/undo); audit=true adds the action audit; optional path and limit.",
      "{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"},\"path\":{\"type\":\"string\"},\"audit\":{\"type\":\"boolean\"}}}" },
    { "run_command",
#if defined(_WIN32)
      "Run shell command with cmd.exe /c (no persistent shell on Windows).",
#else
      "Run shell command in a persistent shell: cwd/env persist across calls; timeout/interrupt restarts it. Not a TTY (no interactive programs).",
#endif
      "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"}},\"required\":[\"command\"]}" },
    { "check_command",
      "Run read-only inspect command (git/ls/stat/etc.; no shell metacharacters).",
      "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"}},\"required\":[\"command\"]}" },
    { "calculate",
      "Evaluate math with units, dates and currencies safely (no code execution).",
      "{\"type\":\"object\",\"properties\":{\"expression\":{\"type\":\"string\"}},\"required\":[\"expression\"]}" },
    { "screenshot",
      "Screenshot desktop/active window or render URL, then view it.",
      "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"target\":{\"type\":\"string\"}}}" },
    { "open",
      "Open URL or path in default app.",
      "{\"type\":\"object\",\"properties\":{\"target\":{\"type\":\"string\"}},\"required\":[\"target\"]}" },
    { "volume",
      "Audio volume: get/set/up/down/mute/unmute/toggle (percent/step).",
      "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"percent\":{\"type\":\"integer\"},\"step\":{\"type\":\"integer\"}}}" },
    { "player",
      "Media player: status/play/pause/play-pause/next/previous/stop.",
      "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"}}}" },
    { "brightness",
      "Screen brightness: get/set/up/down (percent/step).",
      "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"percent\":{\"type\":\"integer\"},\"step\":{\"type\":\"integer\"}}}" },
    { "notify",
      "Show desktop notification.",
      "{\"type\":\"object\",\"properties\":{\"title\":{\"type\":\"string\"},\"body\":{\"type\":\"string\"}},\"required\":[\"body\"]}" },
    { "system_info",
      "Read host system facts (OS, CPU, RAM, disk, time).",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "list_processes",
      "List processes by memory.",
      "{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"}}}" },
    { "kill_process",
      "Signal process PID (signal term default or kill).",
      "{\"type\":\"object\",\"properties\":{\"pid\":{\"type\":\"integer\"},\"signal\":{\"type\":\"string\"}},\"required\":[\"pid\"]}" },
    { "list_windows",
      "List open windows.",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "window",
      "Window: list/focus/next/prev/close (match title/class).",
      "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"match\":{\"type\":\"string\"}}}" },
    { "active_window",
      "Describe focused window.",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "clipboard_read",
      "Read clipboard.",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "clipboard_write",
      "Write clipboard.",
      "{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}" },
    { "type_text",
      "Type text into focused window.",
      "{\"type\":\"object\",\"properties\":{\"text\":{\"type\":\"string\"}},\"required\":[\"text\"]}" },
    { "press_key",
      "Press key/combo in focused window (e.g. ctrl+l).",
      "{\"type\":\"object\",\"properties\":{\"key\":{\"type\":\"string\"}},\"required\":[\"key\"]}" },
    { "mouse",
      "Mouse: click/double_click/move/scroll.",
      "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\"},\"x\":{\"type\":\"integer\"},\"y\":{\"type\":\"integer\"},\"button\":{\"type\":\"string\"},\"amount\":{\"type\":\"integer\"}}}" },
    { "sensor_policy_get",
      "Read sensor/sentinel/deliberator/episode policy and allowed safety overrides.",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "sensor_policy_set",
      "Edit sensor policy (needs approval): validated structured fields; cannot downgrade smoke/fire/water/fall/intrusion.",
      "{\"type\":\"object\",\"properties\":{\"min_confidence\":{\"type\":\"number\"},\"dedup_window_sec\":{\"type\":\"integer\"},\"neighbor_window_sec\":{\"type\":\"integer\"},\"fast_ttl_sec\":{\"type\":\"integer\"},\"owner_name\":{\"type\":\"string\"},\"contact_target\":{\"type\":\"string\"},\"mic_capture_sec\":{\"type\":\"integer\"},\"user_confidence\":{\"type\":\"number\"},\"require_owner_match\":{\"type\":\"boolean\"},\"episode_window_sec\":{\"type\":\"integer\"},\"episode_min_age_sec\":{\"type\":\"integer\"},\"episode_scope\":{\"type\":\"string\"},\"category_actions\":{\"type\":\"string\"},\"clear_category_actions\":{\"type\":\"string\"},\"reset\":{\"type\":\"string\"}}}" },
};

// Tools that only read: local files, the web, memory, reminders, system
// facts and the clipboard. Plan mode exposes exactly these. Anything that
// writes, runs or controls the desktop stays out, including screenshot (it
// saves a PNG) and the mixed read/change tools (volume, player, brightness,
// window).
static int tool_read_only(const char *name) {
    static const char *const names[] = {
        "read_file", "list_dir", "view_image", "list_devices", "find_files",
        "search_text", "table_query",
        "fetch_url", "web_search", "read_page", "memory_recall",
        "person_lookup", "memory_extract", "session_search", "session_read",
        "graph_query",
        "schedule_list", "queue_list", "check_command", "calculate", "system_info",
        "list_processes", "list_windows", "active_window",
        "clipboard_read", "change_log", "sensor_policy_get",
    };
    if (!name) return 0;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!strcmp(name, names[i])) return 1;
    return 0;
}

AgentToolSet agent_tools(int plan) {
    static const int total = (int)(sizeof g_agent / sizeof g_agent[0]);
    if (!plan) {
        AgentToolSet s = { g_agent, total };
        return s;
    }
    static ChatTool ro[sizeof g_agent / sizeof g_agent[0]];
    static int nro = -1;
    if (nro < 0) {
        int k = 0;
        for (int i = 0; i < total; i++)
            if (tool_read_only(g_agent[i].name)) ro[k++] = g_agent[i];
        nro = k;
    }
    AgentToolSet s = { ro, nro };
    return s;
}

// Tools a call may use without asking by default. Pure read-only inspection
// tools qualify, as does screenshot (existing behaviour); sensitive reads
// (read_page, clipboard_read) keep asking, and mixed tools are handled per
// call below. Anything not listed (including unknown/MCP names) counts as
// mutating and asks.
static int tool_default_allow(const char *name) {
    if (!name) return 0;
    if (!strcmp(name, "clipboard_read") || !strcmp(name, "read_page"))
        return 0;
    return tool_read_only(name) || !strcmp(name, "screenshot");
}

int agent_tool_needs_approval(const char *name) {
    return !tool_default_allow(name);
}

int agent_tool_is_audited(const char *name) {
    if (!name) return 0;
    return agent_tool_needs_approval(name) || !strcmp(name, "check_command");
}

// ---- JSON arguments --------------------------------------------------------

// Return the start of the value for top-level key `key`, or NULL.
static const char *find_key(const char *json, const char *key) {
    if (!json || !key) return NULL;
    size_t kl = strlen(key);
    const char *p = json;
    while ((p = strchr(p, '"')) != NULL) {
        const char *k = ++p;
        // Skip one JSON string.
        while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
        if (!*p) return NULL;
        if ((size_t)(p - k) == kl && !memcmp(k, key, kl)) {
            const char *q = p + 1;
            while (*q == ' ' || *q == '\t' || *q == '\n') q++;
            if (*q != ':') { p++; continue; }
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\n') q++;
            return q;
        }
        p++;
    }
    return NULL;
}

// Decode one JSON string starting at '"'. Appends into a growing buffer.
static char *decode_string(const char *v) {
    if (!v || *v != '"') return NULL;
    v++;
    size_t cap = 64, n = 0;
    char *s = malloc(cap);
    if (!s) return NULL;
    while (*v && *v != '"') {
        unsigned char c = (unsigned char)*v++;
        char tmp[4];
        size_t tn = 1;
        tmp[0] = (char)c;
        if (c == '\\' && *v) {
            char e = *v++;
            switch (e) {
            case 'n': tmp[0] = '\n'; break;
            case 'r': tmp[0] = '\r'; break;
            case 't': tmp[0] = '\t'; break;
            case 'b': tmp[0] = '\b'; break;
            case 'f': tmp[0] = '\f'; break;
            case '\\': tmp[0] = '\\'; break;
            case '"': tmp[0] = '"'; break;
            case '/': tmp[0] = '/'; break;
            case 'u':
                if (isxdigit((unsigned char)v[0]) && isxdigit((unsigned char)v[1]) &&
                    isxdigit((unsigned char)v[2]) && isxdigit((unsigned char)v[3])) {
                    unsigned cp;
                    if (kl_hex4(v, &cp)) cp = 0xFFFD;
                    v += 4;
                    tn = kl_utf8_put(tmp, cp);
                } else {
                    tmp[0] = '?';
                }
                break;
            default: tmp[0] = e; break;
            }
        }
        if (n + tn + 1 > cap) {
            cap = (n + tn + 1) * 2;
            char *p = realloc(s, cap);
            if (!p) { free(s); return NULL; }
            s = p;
        }
        memcpy(s + n, tmp, tn);
        n += tn;
    }
    if (*v != '"') { free(s); return NULL; }
    s[n] = 0;
    return s;
}

char *agent_arg_dup(const char *json, const char *key) {
    const char *v = find_key(json, key);
    if (!v) return NULL;
    if (*v == '"') return decode_string(v);
    // Bare number / literal: copy up to the object separator.
    const char *e = v;
    while (*e && *e != ',' && *e != '}' && *e != '\n' && *e != '\r') e++;
    while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
    return kl_asprintf("%.*s", (int)(e - v), v);
}

int agent_arg_str(const char *json, const char *key, char *out, size_t cap) {
    char *s = agent_arg_dup(json, key);
    if (!s) return -1;
    size_t n = strlen(s);
    if (n + 1 > cap) { free(s); return -1; }
    memcpy(out, s, n + 1);
    free(s);
    return 0;
}

int agent_arg_int(const char *json, const char *key, int def) {
    char *s = agent_arg_dup(json, key);
    if (!s) return def;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    int ok = end && end != s;
    free(s);
    return ok ? (int)v : def;
}

// ---- output helpers --------------------------------------------------------

static int tool_arg_bool(const char *args, const char *key, int def);

static char *tool_arg_trimmed_dup(const char *args, const char *key) {
    char *s = agent_arg_dup(args, key);
    if (!s) return NULL;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    char *e = p + strlen(p);
    while (e > p && isspace((unsigned char)e[-1])) e--;
    *e = 0;
    if (p != s) memmove(s, p, (size_t)(e - p) + 1);
    return s;
}

// Optional integer as long long: 0 parsed, 1 missing, -1 malformed/out of range.
static int tool_arg_ll(const char *args, const char *key, long long *out) {
    char *s = agent_arg_dup(args, key);
    if (!s) return 1;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    int ok = end != s && *end == 0 && errno != ERANGE;
    free(s);
    if (!ok) return -1;
    *out = v;
    return 0;
}

static char *tool_mem_ident(const char *args) {
    char *key = tool_arg_trimmed_dup(args, "key");
    char *scope = tool_arg_trimmed_dup(args, "scope");
    char *speaker = tool_mem_speaker(args);
    if (!scope || !*scope) {
        free(scope);
        scope = strdup("global");
    }
    char *r;
    if (key && *key) {
        if (speaker && *speaker)
            r = kl_asprintf("%s/%s@%s", scope ? scope : "global", key,
                            speaker);
        else
            r = kl_asprintf("%s/%s", scope ? scope : "global", key);
    } else {
        r = strdup("*");
    }
    free(key);
    free(scope);
    free(speaker);
    return r;
}

char *agent_tool_summary(const char *name, const char *args) {
    if (!name) return strdup("(unnamed tool)");
    if (!strcmp(name, "read_file")) {
        char path[512];
        if (agent_arg_str(args, "path", path, sizeof path) == 0)
            return kl_asprintf("read_file(%s)", path);
    } else if (!strcmp(name, "list_dir")) {
        char path[512];
        if (agent_arg_str(args, "path", path, sizeof path) == 0)
            return kl_asprintf("list_dir(%s)", path);
        return strdup("list_dir(.)");
    } else if (!strcmp(name, "table_query")) {
        char path[512];
        if (agent_arg_str(args, "path", path, sizeof path) == 0)
            return kl_asprintf("table_query(%s)", path);
    } else if (!strcmp(name, "find_files") || !strcmp(name, "search_text")) {
        char path[512] = ".", query[256] = "";
        if (agent_arg_str(args, "path", path, sizeof path) != 0 || !path[0])
            snprintf(path, sizeof path, ".");
        agent_arg_str(args, "query", query, sizeof query);
        return kl_asprintf("%s(%s, \"%s\")", name, path, query);
    } else if (!strcmp(name, "fetch_url")) {
        char url[240];
        if (agent_arg_str(args, "url", url, sizeof url) == 0 && url[0])
            return kl_asprintf("fetch_url(%s)", url);
    } else if (!strcmp(name, "web_search")) {
        char *query = agent_arg_dup(args, "query");
        char *canon = NULL;
        if (query && agent_web_canonical_query(query, &canon) == 0 && canon) {
            char *r = kl_asprintf("web_search(\"%s\")", canon);
            free(canon);
            free(query);
            return r;
        }
        char shown[160] = "";
        if (query) {
            size_t n = strlen(query);
            if (n >= sizeof shown) n = sizeof shown - 1;
            for (size_t i = 0; i < n; i++)
                shown[i] = (query[i] == '\n' || query[i] == '\r' ||
                            query[i] == '\t') ? ' ' : query[i];
            shown[n] = 0;
        }
        free(canon);
        free(query);
        return kl_asprintf("web_search(\"%s\")", shown);
    } else if (!strcmp(name, "read_page")) {
        int tab = agent_arg_int(args, "tab", 0);
        if (tab < 1) tab = 1;
        return kl_asprintf("read_page(tab %d)", tab);
    } else if (!strcmp(name, "browser_action")) {
        int tab = agent_arg_int(args, "tab", 0);
        if (tab < 1) tab = 1;
        char *act = agent_arg_dup(args, "action");
        char *r = kl_asprintf("browser_action(%s tab %d)",
                              act && *act ? act : "?", tab);
        free(act);
        return r;
    } else if (!strcmp(name, "memory_save")) {
        char *ident = tool_mem_ident(args);
        char *r = kl_asprintf("memory_save(%s)", ident ? ident : "*");
        free(ident);
        return r;
    } else if (!strcmp(name, "memory_recall")) {
        char *query = tool_arg_trimmed_dup(args, "query");
        if (query && *query) {
            for (char *p = query; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
            char *r = kl_asprintf("memory_recall(\"%s\")", query);
            free(query);
            return r;
        }
        free(query);
        char *scope = tool_arg_trimmed_dup(args, "scope");
        char *r;
        if (scope && *scope) r = kl_asprintf("memory_recall(scope %s)", scope);
        else r = strdup("memory_recall(all)");
        free(scope);
        return r;
    } else if (!strcmp(name, "memory_forget")) {
        if (tool_arg_bool(args, "all", 0)) {
            char *scope = tool_arg_trimmed_dup(args, "scope");
            char *r;
            if (scope && *scope)
                r = kl_asprintf("memory_forget(scope %s, all)", scope);
            else
                r = strdup("memory_forget(all)");
            free(scope);
            return r;
        }
        char *ident = tool_mem_ident(args);
        char *r = kl_asprintf("memory_forget(%s)", ident ? ident : "*");
        free(ident);
        return r;
    } else if (!strcmp(name, "person_lookup")) {
        char *who = tool_arg_trimmed_dup(args, "name");
        char *r = who && *who ? kl_asprintf("person_lookup(%s)", who)
                              : strdup("person_lookup(all)");
        free(who);
        return r;
    } else if (!strcmp(name, "enroll_speaker")) {
        char *who = tool_arg_trimmed_dup(args, "name");
        char *role = tool_arg_trimmed_dup(args, "role");
        char *r = kl_asprintf("enroll_speaker(%s%s%s)", who && *who ? who : "?",
                              role && *role ? ", " : "",
                              role && *role ? role : "");
        free(who); free(role);
        return r;
    } else if (!strcmp(name, "transfer_owner")) {
        char *from = tool_arg_trimmed_dup(args, "from");
        char *to = tool_arg_trimmed_dup(args, "to");
        char *r = kl_asprintf("transfer_owner(%s -> %s)",
                              from && *from ? from : "?", to && *to ? to : "?");
        free(from); free(to);
        return r;
    } else if (!strcmp(name, "memory_extract")) {
        char *text = tool_arg_trimmed_dup(args, "text");
        char shown[80] = "";
        if (text) {
            for (char *p = text; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
            snprintf(shown, sizeof shown, "%.60s%s", text,
                     strlen(text) > 60 ? "..." : "");
        }
        free(text);
        return kl_asprintf("memory_extract(\"%s\")", shown);
    } else if (!strcmp(name, "session_search")) {
        char *query = tool_arg_trimmed_dup(args, "query");
        char *scope = tool_arg_trimmed_dup(args, "scope");
        char *r;
        if (query && *query) {
            for (char *p = query; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
            char shown[100];
            snprintf(shown, sizeof shown, "%.80s%s", query,
                     strlen(query) > 80 ? "..." : "");
            if (scope && *scope && strcmp(scope, "current"))
                r = kl_asprintf("session_search(\"%s\", %s)", shown, scope);
            else
                r = kl_asprintf("session_search(\"%s\")", shown);
        } else {
            r = strdup("session_search(recent)");
        }
        free(query);
        free(scope);
        return r;
    } else if (!strcmp(name, "session_read")) {
        long long record = -1;
        if (tool_arg_ll(args, "record", &record) == 0 && record >= 0)
            return kl_asprintf("session_read(record %lld)", record);
        return strdup("session_read(range)");
    } else if (!strcmp(name, "graph_query")) {
        char *query = tool_arg_trimmed_dup(args, "query");
        char *entity = tool_arg_trimmed_dup(args, "entity");
        char *r;
        if (query && *query) {
            for (char *p = query; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
            char shown[80];
            snprintf(shown, sizeof shown, "%.65s%s", query,
                     strlen(query) > 65 ? "..." : "");
            r = kl_asprintf("graph_query(\"%s\")", shown);
        } else if (entity && *entity) {
            r = kl_asprintf("graph_query(entity %s)", entity);
        } else {
            r = strdup("graph_query(all)");
        }
        free(query); free(entity);
        return r;
    } else if (!strcmp(name, "graph_link")) {
        char *action = tool_arg_trimmed_dup(args, "action");
        if (action && !strcmp(action, "forget")) {
            char *entity = tool_arg_trimmed_dup(args, "entity");
            char *from = tool_arg_trimmed_dup(args, "from");
            char *r = kl_asprintf("graph_link(forget, %s)",
                                  entity && *entity ? entity :
                                  (from && *from ? from : "*"));
            free(entity); free(from); free(action);
            return r;
        }
        char *from = tool_arg_trimmed_dup(args, "from");
        char *rel = tool_arg_trimmed_dup(args, "rel");
        char *to = tool_arg_trimmed_dup(args, "to");
        char *r = kl_asprintf("graph_link(%s -%s-> %s)",
                              from && *from ? from : "?",
                              rel && *rel ? rel : "?",
                              to && *to ? to : "?");
        free(from); free(rel); free(to); free(action);
        return r;
    } else if (!strcmp(name, "schedule_add")) {
        char *title = tool_arg_trimmed_dup(args, "title");
        if (!title || !*title) {
            free(title);
            title = strdup("Reminder");
        }
        if (title)
            for (char *p = title; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        char *cron = tool_arg_trimmed_dup(args, "cron");
        if (cron && *cron) {
            char *r = kl_asprintf("schedule_add(%s, cron %s)",
                                  title ? title : "", cron);
            free(title);
            free(cron);
            return r;
        }
        free(cron);
        char *watch = tool_arg_trimmed_dup(args, "watch");
        if (watch && *watch) {
            char *r = kl_asprintf("schedule_add(%s, watch %s)",
                                  title ? title : "", watch);
            free(title);
            free(watch);
            return r;
        }
        free(watch);
        char *web = tool_arg_trimmed_dup(args, "web");
        if (web && *web) {
            char *r = kl_asprintf("schedule_add(%s, web %s)",
                                  title ? title : "", web);
            free(title);
            free(web);
            return r;
        }
        free(web);
        char *event = tool_arg_trimmed_dup(args, "event");
        if (event && *event) {
            char *r = kl_asprintf("schedule_add(%s, event %s)",
                                  title ? title : "", event);
            free(title);
            free(event);
            return r;
        }
        free(event);
        long long in = 0, at = 0, every = 0;
        int hin = tool_arg_ll(args, "in", &in);
        int hat = tool_arg_ll(args, "at", &at);
        int hev = tool_arg_ll(args, "every", &every);
        char when[64] = "?";
        if (hin == 0)
            snprintf(when, sizeof when, "in %llds", in);
        else if (hat == 0)
            snprintf(when, sizeof when, "at %lld", at);
        char *r;
        if (hev == 0 && every > 0)
            r = kl_asprintf("schedule_add(%s, %s, every %llds)",
                            title ? title : "", when, every);
        else
            r = kl_asprintf("schedule_add(%s, %s)", title ? title : "", when);
        free(title);
        return r;
    } else if (!strcmp(name, "schedule_list")) {
        long long limit = 0;
        int hl = tool_arg_ll(args, "limit", &limit);
        int hist = tool_arg_bool(args, "history", 0);
        if (hl == 0 && limit > 0 && hist)
            return kl_asprintf("schedule_list(limit %lld, history)", limit);
        if (hl == 0 && limit > 0)
            return kl_asprintf("schedule_list(limit %lld)", limit);
        if (hist) return strdup("schedule_list(history)");
        return strdup("schedule_list()");
    } else if (!strcmp(name, "schedule_cancel")) {
        long long id = 0;
        if (tool_arg_ll(args, "id", &id) == 0)
            return kl_asprintf("schedule_cancel(#%lld)", id);
        return strdup("schedule_cancel(?)");
    } else if (!strcmp(name, "queue_list")) {
        long long limit = 0;
        int hl = tool_arg_ll(args, "limit", &limit);
        char *status = tool_arg_trimmed_dup(args, "status");
        if (status)
            for (char *p = status; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        if (!status || !*status) {
            free(status);
            status = NULL;
        }
        char *r;
        if (hl == 0 && limit > 0 && status)
            r = kl_asprintf("queue_list(limit %lld, status %s)", limit, status);
        else if (hl == 0 && limit > 0)
            r = kl_asprintf("queue_list(limit %lld)", limit);
        else if (status)
            r = kl_asprintf("queue_list(status %s)", status);
        else
            r = strdup("queue_list()");
        free(status);
        return r;
    } else if (!strcmp(name, "queue_add")) {
        char *mode = tool_arg_trimmed_dup(args, "mode");
        if (!mode || !*mode) {
            free(mode);
            mode = strdup("agent");
        }
        char *prompt = agent_arg_dup(args, "prompt");
        if (!prompt) prompt = strdup("");
        size_t n = prompt ? strlen(prompt) : 0;
        size_t shown = n < 80 ? n : 80;
        char *clean = malloc(shown + 4);
        if (clean && mode) {
            size_t k = 0;
            for (size_t i = 0; i < shown; i++) {
                char c = prompt[i];
                if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                clean[k++] = c;
            }
            if (n > shown) {
                memcpy(clean + k, "...", 3);
                k += 3;
            }
            clean[k] = 0;
            char *r = kl_asprintf("queue_add(%s, \"%s\")",
                                  mode ? mode : "agent", clean);
            free(clean);
            free(mode);
            free(prompt);
            return r;
        }
        free(clean);
        free(mode);
        free(prompt);
        return strdup("queue_add(?)");
    } else if (!strcmp(name, "queue_cancel")) {
        long long id = 0;
        if (tool_arg_ll(args, "id", &id) == 0)
            return kl_asprintf("queue_cancel(#%lld)", id);
        return strdup("queue_cancel(?)");
    } else if (!strcmp(name, "run_subagent")) {
        char *role = tool_arg_trimmed_dup(args, "role");
        if (!role || !*role) {
            free(role);
            role = strdup("research");
        }
        char *prompt = agent_arg_dup(args, "prompt");
        if (!prompt) prompt = strdup("");
        size_t n = prompt ? strlen(prompt) : 0;
        size_t shown = n < 60 ? n : 60;
        char *clean = malloc(shown + 4);
        if (clean && role) {
            size_t k = 0;
            for (size_t i = 0; i < shown; i++) {
                char c = prompt[i];
                if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                clean[k++] = c;
            }
            if (n > shown) {
                memcpy(clean + k, "...", 3);
                k += 3;
            }
            clean[k] = 0;
            char *r = kl_asprintf("run_subagent(%s, \"%s\")", role, clean);
            free(clean);
            free(role);
            free(prompt);
            return r;
        }
        free(clean);
        free(role);
        free(prompt);
        return strdup("run_subagent(?)");
    } else if (!strcmp(name, "write_file")) {
        char path[512];
        char *content = agent_arg_dup(args, "content");
        size_t n = content ? strlen(content) : 0;
        free(content);
        if (agent_arg_str(args, "path", path, sizeof path) == 0)
            return kl_asprintf("write_file(%s, %zu bytes)", path, n);
    } else if (!strcmp(name, "write_doc")) {
        char path[512], format[32] = "";
        agent_arg_str(args, "format", format, sizeof format);
        if (agent_arg_str(args, "path", path, sizeof path) == 0)
            return format[0] ? kl_asprintf("write_doc(%s, %s)", path, format)
                             : kl_asprintf("write_doc(%s)", path);
    } else if (!strcmp(name, "write_report")) {
        char path[512], tpl[32] = "report";
        if (agent_arg_str(args, "template", tpl, sizeof tpl) != 0 || !tpl[0])
            snprintf(tpl, sizeof tpl, "report");
        if (agent_arg_str(args, "path", path, sizeof path) == 0)
            return kl_asprintf("write_report(%s, %s)", path, tpl);
    } else if (!strcmp(name, "edit_file")) {
        char path[512];
        if (agent_arg_str(args, "path", path, sizeof path) == 0)
            return kl_asprintf("edit_file(%s)", path);
    } else if (!strcmp(name, "undo_edit")) {
        char path[512] = "";
        long long id = 0;
        if (tool_arg_ll(args, "id", &id) == 0)
            return kl_asprintf("undo_edit(#%lld)", id);
        if (agent_arg_str(args, "path", path, sizeof path) == 0 && path[0]) {
            for (char *p = path; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
            return kl_asprintf("undo_edit(%s)", path);
        }
        return strdup("undo_edit(latest)");
    } else if (!strcmp(name, "change_log")) {
        char path[512] = "";
        int has_path = agent_arg_str(args, "path", path, sizeof path) == 0 &&
                       path[0];
        int audit = tool_arg_bool(args, "audit", 0);
        long long limit = 0;
        int has_limit = tool_arg_ll(args, "limit", &limit) == 0 && limit > 0;
        if (has_path && has_limit)
            return kl_asprintf("change_log(%s, limit %lld%s)", path, limit,
                               audit ? ", audit" : "");
        if (has_path)
            return kl_asprintf("change_log(%s%s)", path,
                               audit ? ", audit" : "");
        if (has_limit)
            return kl_asprintf("change_log(limit %lld%s)", limit,
                               audit ? ", audit" : "");
        if (audit) return strdup("change_log(audit)");
        return strdup("change_log()");
    } else if (!strcmp(name, "run_command")) {
        char cmd[160];
        if (agent_arg_str(args, "command", cmd, sizeof cmd) == 0) {
            for (char *p = cmd; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
            return kl_asprintf("run_command($ %s)", cmd);
        }
    } else if (!strcmp(name, "check_command")) {
        char cmd[160];
        if (agent_arg_str(args, "command", cmd, sizeof cmd) == 0) {
            for (char *p = cmd; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
            return kl_asprintf("check_command(%s)", cmd);
        }
    } else if (!strcmp(name, "view_camera")) {
        char *room = agent_arg_dup(args, "room");
        if (!room) room = agent_arg_dup(args, "camera");
        if (!room) room = agent_arg_dup(args, "device");
        if (room) {
            char *a = room;
            while (*a == ' ' || *a == '\t') a++;
            char *b = a + strlen(a);
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
            *b = 0;
            if (a != room) memmove(room, a, (size_t)(b - a) + 1);
        }
        int frames = agent_arg_int(args, "frames", 1);
        char *res = NULL;
        if (room && *room) {
            res = frames > 1 ? kl_asprintf("view_camera(%s, %d)", room, frames)
                             : kl_asprintf("view_camera(%s)", room);
        } else if (frames > 1) {
            res = kl_asprintf("view_camera(%d)", frames);
        } else {
            res = strdup("view_camera()");
        }
        free(room);
        return res;
    } else if (!strcmp(name, "list_devices")) {
        char *kind = tool_arg_trimmed_dup(args, "kind");
        char *room = tool_arg_trimmed_dup(args, "room");
        if (!room) room = tool_arg_trimmed_dup(args, "zone");
        char *res;
        if (kind && *kind && room && *room)
            res = kl_asprintf("list_devices(%s, %s)", kind, room);
        else if (kind && *kind)
            res = kl_asprintf("list_devices(%s)", kind);
        else if (room && *room)
            res = kl_asprintf("list_devices(room=%s)", room);
        else
            res = strdup("list_devices()");
        free(kind);
        free(room);
        return res;
    } else if (!strcmp(name, "listen_mic")) {
        char *dev = agent_arg_dup(args, "device");
        if (!dev) dev = agent_arg_dup(args, "mic");
        if (dev) {
            char *a = dev;
            while (*a == ' ' || *a == '\t') a++;
            char *b = a + strlen(a);
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
            *b = 0;
            if (a != dev) memmove(dev, a, (size_t)(b - a) + 1);
        }
        int seconds = agent_arg_int(args, "seconds", 5);
        char *res;
        if (dev && *dev) {
            res = seconds != 5 ? kl_asprintf("listen_mic(%s, %d)", dev, seconds)
                               : kl_asprintf("listen_mic(%s)", dev);
        } else if (seconds != 5) {
            res = kl_asprintf("listen_mic(%d)", seconds);
        } else {
            res = strdup("listen_mic()");
        }
        free(dev);
        return res;
    } else if (!strcmp(name, "speak")) {
        char *dev = agent_arg_dup(args, "device");
        if (!dev) dev = agent_arg_dup(args, "speaker");
        if (dev) {
            char *a = dev;
            while (*a == ' ' || *a == '\t') a++;
            char *b = a + strlen(a);
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
            *b = 0;
            if (a != dev) memmove(dev, a, (size_t)(b - a) + 1);
        }
        char *text = agent_arg_dup(args, "text");
        if (!text) text = agent_arg_dup(args, "message");
        for (char *p = text; p && *p; p++)
            if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        char shown[100] = "";
        if (text && *text)
            snprintf(shown, sizeof shown, "%.80s%s", text,
                     strlen(text) > 80 ? "..." : "");
        char *res;
        if (dev && *dev && shown[0])
            res = kl_asprintf("speak(%s, \"%s\")", dev, shown);
        else if (dev && *dev)
            res = kl_asprintf("speak(%s)", dev);
        else if (shown[0])
            res = kl_asprintf("speak(\"%s\")", shown);
        else
            res = strdup("speak()");
        free(dev);
        free(text);
        return res;
    } else if (!strcmp(name, "sensor_policy_get")) {
        return strdup("sensor_policy_get()");
    } else if (!strcmp(name, "sensor_policy_set")) {
        return strdup("sensor_policy_set(...)");
    } else if (!strcmp(name, "calculate")) {
        char *expr = tool_arg_trimmed_dup(args, "expression");
        if (expr && *expr) {
            for (char *p = expr; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
            char shown[100];
            snprintf(shown, sizeof shown, "%.80s%s", expr, strlen(expr) > 80 ? "..." : "");
            free(expr);
            return kl_asprintf("calculate(%s)", shown);
        }
        free(expr);
    } else if (!strcmp(name, "clipboard_write")) {
        char *text = agent_arg_dup(args, "text");
        size_t n = text ? strlen(text) : 0;
        free(text);
        return kl_asprintf("clipboard_write(%zu bytes)", n);
    } else if (!strcmp(name, "type_text")) {
        char *text = agent_arg_dup(args, "text");
        size_t n = text ? strlen(text) : 0;
        free(text);
        return kl_asprintf("type_text(%zu chars)", n);
    } else if (!strcmp(name, "open")) {
        char target[160];
        if (agent_arg_str(args, "target", target, sizeof target) == 0) {
            for (char *p = target; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
            return kl_asprintf("open(%s)", target);
        }
    } else if (!strcmp(name, "volume")) {
        char action[32] = "get";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "get");
        if (!strcmp(action, "set"))
            return kl_asprintf("volume(set %d%%)", agent_arg_int(args, "percent", -1));
        if (!strcmp(action, "up") || !strcmp(action, "down"))
            return kl_asprintf("volume(%s %d%%)", action,
                               agent_arg_int(args, "step", 5));
        return kl_asprintf("volume(%s)", action);
    } else if (!strcmp(name, "player")) {
        char action[32] = "status";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "status");
        return kl_asprintf("player(%s)", action);
    } else if (!strcmp(name, "system_info")) {
        return strdup("system_info()");
    } else if (!strcmp(name, "list_processes")) {
        int limit = agent_arg_int(args, "limit", 10);
        if (limit <= 0) limit = 10;
        if (limit > 100) limit = 100;
        return kl_asprintf("list_processes(%d)", limit);
    } else if (!strcmp(name, "kill_process")) {
        int pid = agent_arg_int(args, "pid", -1);
        char sig[16] = "term";
        if (agent_arg_str(args, "signal", sig, sizeof sig) != 0 || !sig[0])
            snprintf(sig, sizeof sig, "term");
        return kl_asprintf("kill_process(%d, %s)", pid, sig);
    } else if (!strcmp(name, "window")) {
        char action[32] = "list", match[128] = "";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "list");
        agent_arg_str(args, "match", match, sizeof match);
        for (char *p = match; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
        if (!strcmp(action, "focus") || !strcmp(action, "close")) {
            if (match[0]) return kl_asprintf("window(%s, %s)", action, match);
        }
        return kl_asprintf("window(%s)", action);
    } else if (!strcmp(name, "brightness")) {
        char action[32] = "get";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "get");
        if (!strcmp(action, "set"))
            return kl_asprintf("brightness(set %d%%)", agent_arg_int(args, "percent", -1));
        if (!strcmp(action, "up") || !strcmp(action, "down"))
            return kl_asprintf("brightness(%s %d%%)", action,
                               agent_arg_int(args, "step", 5));
        return kl_asprintf("brightness(%s)", action);
    } else if (!strcmp(name, "notify")) {
        char title[96] = "Kepler";
        if (agent_arg_str(args, "title", title, sizeof title) != 0 || !title[0])
            snprintf(title, sizeof title, "Kepler");
        char *body = agent_arg_dup(args, "body");
        size_t n = body ? strlen(body) : 0;
        free(body);
        return kl_asprintf("notify(%s, %zu chars)", title, n);
    } else if (!strcmp(name, "press_key")) {
        char key[96];
        if (agent_arg_str(args, "key", key, sizeof key) == 0)
            return kl_asprintf("press_key(%s)", key);
    } else if (!strcmp(name, "mouse")) {
        char action[32] = "click", button[32] = "left";
        agent_arg_str(args, "action", action, sizeof action);
        agent_arg_str(args, "button", button, sizeof button);
        int x = agent_arg_int(args, "x", 0), y = agent_arg_int(args, "y", 0);
        int amount = agent_arg_int(args, "amount", 0);
        if (!strcmp(action, "scroll"))
            return kl_asprintf("mouse(scroll %d)", amount ? amount : -3);
        return kl_asprintf("mouse(%s x=%d y=%d %s)", action, x, y, button);
    }
    return strdup(name);
}

// run_command only runs through a shell, so a command is classified as
// read-only only when it has no shell metacharacters and passes the same
// strict argv allowlist as check_command (agent_check.c). Anything else is
// mutating/unknown and asks.
static int tool_command_read_only(const char *cmd) {
    if (!cmd || !*cmd) return 0;
    for (const unsigned char *p = (const unsigned char *)cmd; *p; p++) {
        if (*p < 0x20 || *p >= 0x7f) return 0;
        if (strchr("'\"\\$`;&|<>(){}[]*?~#!", *p)) return 0;
    }
    return agent_check_command_read_only(cmd);
}

static int tool_args_sensitive(const char *name, const char *args) {
    char raw[PATH_MAX], path[PATH_MAX];
    if (!strcmp(name, "read_file") || !strcmp(name, "table_query") ||
        !strcmp(name, "view_image")) {
        if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0] &&
            agent_tool_expand_path(raw, path, sizeof path) == 0)
            return agent_path_is_sensitive(path);
        return 0;
    }
    if (!strcmp(name, "list_dir") || !strcmp(name, "find_files") ||
        !strcmp(name, "search_text")) {
        if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0]) {
            if (agent_tool_expand_path(raw, path, sizeof path) != 0) return 0;
        } else if (kl_platform_cwd(path, sizeof path) != 0) {
            return 0;
        }
        return agent_path_is_sensitive(path);
    }
    return 0;
}

// Classify one concrete call: 1 when it is provably read-only and needs no
// approval by default. Unknown/MCP names, sensitive reads (read_page,
// clipboard_read, direct access to personal stores), browser_action and
// mutating desktop/git calls are 0. `args` may be NULL/empty; the mixed
// getters default to their read action.
int agent_tool_is_read_only(const char *name, const char *args) {
    if (!name) return 0;
    if (tool_args_sensitive(name, args)) return 0;
    if (tool_default_allow(name)) return 1;
    char *act = tool_arg_trimmed_dup(args, "action");
    int ro = 0;
    if (!strcmp(name, "run_command")) {
        char *cmd = tool_arg_trimmed_dup(args, "command");
        ro = tool_command_read_only(cmd);
        free(cmd);
    } else if (!strcmp(name, "volume")) {
        ro = !act || !*act || !strcmp(act, "get");
    } else if (!strcmp(name, "player")) {
        ro = !act || !*act || !strcmp(act, "status");
    } else if (!strcmp(name, "brightness")) {
        ro = !act || !*act || !strcmp(act, "get");
    } else if (!strcmp(name, "window")) {
        ro = !act || !*act || !strcmp(act, "list");
    }
    free(act);
    return ro;
}

// Canonical resource string used by the permission policy: the expanded
// path for file tools, the command line for run_command, and the URL/path
// for screenshot. Caller frees.
char *agent_tool_resource(const char *name, const char *args) {
    if (!name) return strdup("");
    if (!strcmp(name, "memory_save")) return tool_mem_ident(args);
    if (!strcmp(name, "memory_recall")) {
        char *query = tool_arg_trimmed_dup(args, "query");
        if (query && *query) return query;
        free(query);
        char *scope = tool_arg_trimmed_dup(args, "scope");
        if (scope && *scope) {
            char *r = kl_asprintf("scope:%s", scope);
            free(scope);
            return r;
        }
        free(scope);
        return strdup("*");
    }
    if (!strcmp(name, "memory_forget")) {
        if (tool_arg_bool(args, "all", 0)) {
            char *scope = tool_arg_trimmed_dup(args, "scope");
            if (scope && *scope) {
                char *r = kl_asprintf("scope:%s", scope);
                free(scope);
                return r;
            }
            free(scope);
            return strdup("*");
        }
        return tool_mem_ident(args);
    }
    if (!strcmp(name, "memory_extract")) {
        char *text = tool_arg_trimmed_dup(args, "text");
        return text ? text : strdup("");
    }
    if (!strcmp(name, "person_lookup")) {
        char *who = tool_arg_trimmed_dup(args, "name");
        char *r = kl_asprintf("person:%s", who && *who ? who : "*");
        free(who);
        return r;
    }
    if (!strcmp(name, "enroll_speaker")) {
        char *who = tool_arg_trimmed_dup(args, "name");
        char *r = kl_asprintf("voice:%s", who && *who ? who : "*");
        free(who);
        return r;
    }
    if (!strcmp(name, "transfer_owner")) return strdup("voice:owner");
    if (!strcmp(name, "graph_query")) {
        char *entity = tool_arg_trimmed_dup(args, "entity");
        char *query = tool_arg_trimmed_dup(args, "query");
        char *r;
        if (entity && *entity) r = kl_asprintf("graph:%s", entity);
        else if (query && *query) r = kl_asprintf("graph:%s", query);
        else r = strdup("graph");
        free(entity); free(query);
        return r;
    }
    if (!strcmp(name, "graph_link")) {
        char *from = tool_arg_trimmed_dup(args, "from");
        char *to = tool_arg_trimmed_dup(args, "to");
        char *r;
        if (from && *from)
            r = to && *to ? kl_asprintf("graph:%s->%s", from, to)
                          : kl_asprintf("graph:%s", from);
        else
            r = strdup("graph");
        free(from); free(to);
        return r;
    }
    if (!strcmp(name, "view_camera")) {
        char *room = agent_arg_dup(args, "room");
        if (!room) room = agent_arg_dup(args, "camera");
        if (!room) room = agent_arg_dup(args, "device");
        if (room) {
            char *a = room;
            while (*a == ' ' || *a == '\t') a++;
            char *b = a + strlen(a);
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
            *b = 0;
            if (a != room) memmove(room, a, (size_t)(b - a) + 1);
        }
        char *res = room && *room ? kl_asprintf("camera:%s", room)
                                  : strdup("camera");
        free(room);
        return res;
    }
    if (!strcmp(name, "list_devices")) {
        char *kind = tool_arg_trimmed_dup(args, "kind");
        char *room = tool_arg_trimmed_dup(args, "room");
        char *res;
        if (kind && *kind && room && *room)
            res = kl_asprintf("devices:%s@%s", kind, room);
        else if (kind && *kind)
            res = kl_asprintf("devices:%s", kind);
        else if (room && *room)
            res = kl_asprintf("devices:room:%s", room);
        else
            res = strdup("devices");
        free(kind);
        free(room);
        return res;
    }
    if (!strcmp(name, "listen_mic")) {
        char *dev = agent_arg_dup(args, "device");
        if (!dev) dev = agent_arg_dup(args, "mic");
        if (dev) {
            char *a = dev;
            while (*a == ' ' || *a == '\t') a++;
            char *b = a + strlen(a);
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
            *b = 0;
            if (a != dev) memmove(dev, a, (size_t)(b - a) + 1);
        }
        char *res = dev && *dev ? kl_asprintf("mic:%s", dev) : strdup("mic");
        free(dev);
        return res;
    }
    if (!strcmp(name, "speak")) {
        char *dev = agent_arg_dup(args, "device");
        if (!dev) dev = agent_arg_dup(args, "speaker");
        if (dev) {
            char *a = dev;
            while (*a == ' ' || *a == '\t') a++;
            char *b = a + strlen(a);
            while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
            *b = 0;
            if (a != dev) memmove(dev, a, (size_t)(b - a) + 1);
        }
        char *res = dev && *dev ? kl_asprintf("speaker:%s", dev)
                                : strdup("speaker");
        free(dev);
        return res;
    }
    if (!strcmp(name, "calculate")) {
        char *expr = tool_arg_trimmed_dup(args, "expression");
        return expr ? expr : strdup("");
    }
    if (!strcmp(name, "schedule_add")) {
        char *title = tool_arg_trimmed_dup(args, "title");
        if (!title || !*title) {
            free(title);
            title = strdup("Reminder");
        }
        if (title)
            for (char *p = title; *p; p++)
                if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        return title ? title : strdup("");
    }
    if (!strcmp(name, "schedule_list")) return strdup("schedule");
    if (!strcmp(name, "schedule_cancel")) {
        long long id = 0;
        if (tool_arg_ll(args, "id", &id) == 0)
            return kl_asprintf("id:%lld", id);
        return strdup("");
    }
    if (!strcmp(name, "queue_list") || !strcmp(name, "queue_add"))
        return strdup("queue");
    if (!strcmp(name, "queue_cancel")) {
        long long id = 0;
        if (tool_arg_ll(args, "id", &id) == 0)
            return kl_asprintf("id:%lld", id);
        return strdup("");
    }
    if (!strcmp(name, "run_subagent")) {
        char *role = tool_arg_trimmed_dup(args, "role");
        if (!role || !*role) {
            free(role);
            role = strdup("research");
        }
        return role ? role : strdup("research");
    }
    char raw[1024];
    if (!strcmp(name, "edit_file") || !strcmp(name, "undo_edit") ||
        !strcmp(name, "change_log")) {
        if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0]) {
            char path[PATH_MAX];
            if (agent_tool_expand_path(raw, path, sizeof path) == 0)
                return strdup(path);
            return strdup(raw);
        }
        if (!strcmp(name, "edit_file")) return strdup("");
        return strdup("*");
    }
    if (!strcmp(name, "read_file") || !strcmp(name, "write_file") ||
        !strcmp(name, "write_doc") || !strcmp(name, "write_report") ||
        !strcmp(name, "table_query") || !strcmp(name, "view_image")) {
        if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0]) {
            char path[PATH_MAX];
            if (agent_tool_expand_path(raw, path, sizeof path) == 0)
                return strdup(path);
            return strdup(raw);
        }
        return strdup("");
    }
    if (!strcmp(name, "list_dir") || !strcmp(name, "find_files") ||
        !strcmp(name, "search_text")) {
        if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0]) {
            char path[PATH_MAX];
            if (agent_tool_expand_path(raw, path, sizeof path) == 0)
                return strdup(path);
            return strdup(raw);
        }
        char cwd[PATH_MAX];
        if (kl_platform_cwd(cwd, sizeof cwd) == 0) return strdup(cwd);
        return strdup(".");
    }
    if (!strcmp(name, "fetch_url")) {
        char *url = agent_arg_dup(args, "url");
        if (!url) return strdup("");
        char *norm = NULL;
        if (agent_web_canonical_url(url, &norm) == 0) {
            free(url);
            return norm;
        }
        return url;
    }
    if (!strcmp(name, "web_search")) {
        char *query = agent_arg_dup(args, "query");
        if (!query) return strdup("");
        char *norm = NULL;
        if (agent_web_canonical_query(query, &norm) == 0) {
            free(query);
            return norm;
        }
        return query;
    }
    if (!strcmp(name, "read_page")) {
        int tab = agent_arg_int(args, "tab", 0);
        if (tab < 1) tab = 1;
        return kl_asprintf("tab:%d", tab);
    }
    if (!strcmp(name, "browser_action")) {
        int tab = agent_arg_int(args, "tab", 0);
        if (tab < 1) tab = 1;
        char *act = agent_arg_dup(args, "action");
        char *r = kl_asprintf("tab:%d:%s", tab, act && *act ? act : "?");
        free(act);
        return r;
    }
    if (!strcmp(name, "run_command")) {
        char *cmd = agent_arg_dup(args, "command");
        return cmd ? cmd : strdup("");
    }
    if (!strcmp(name, "check_command")) {
        char *cmd = agent_arg_dup(args, "command");
        if (!cmd) return strdup("");
        char *p = cmd;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        size_t n = strlen(p);
        while (n && (p[n - 1] == ' ' || p[n - 1] == '\t' ||
                     p[n - 1] == '\r' || p[n - 1] == '\n'))
            p[--n] = 0;
        for (char *q = p; *q; q++)
            if (*q == '\n' || *q == '\r' || *q == '\t') *q = ' ';
        char *r = strdup(p);
        free(cmd);
        return r ? r : strdup("");
    }
    if (!strcmp(name, "screenshot")) {
        char *url = agent_arg_dup(args, "url");
        if (url && *url) return url;
        free(url);
        char target[32] = "";
        agent_arg_str(args, "target", target, sizeof target);
        int active = !strcmp(target, "active") || !strcmp(target, "window");
        if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0]) {
            char path[PATH_MAX];
            if (agent_tool_expand_path(raw, path, sizeof path) == 0)
                return strdup(path);
            return strdup(raw);
        }
        return strdup(active ? "active" : "desktop");
    }
    if (!strcmp(name, "open")) {
        char *target = agent_arg_dup(args, "target");
        if (!target || !*target) { free(target); return strdup(""); }
        if (strstr(target, "://") || !strncmp(target, "mailto:", 7)) return target;
        char path[PATH_MAX];
        if (agent_tool_expand_path(target, path, sizeof path) == 0) {
            free(target);
            return strdup(path);
        }
        return target;
    }
    if (!strcmp(name, "volume")) {
        char action[32] = "get";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "get");
        return strdup(action);
    }
    if (!strcmp(name, "player")) {
        char action[32] = "status";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "status");
        return strdup(action);
    }
    if (!strcmp(name, "brightness")) {
        char action[32] = "get";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "get");
        return strdup(action);
    }
    if (!strcmp(name, "notify")) {
        char *body = agent_arg_dup(args, "body");
        return body ? body : strdup("");
    }
    if (!strcmp(name, "window")) {
        char action[32] = "list";
        if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
            snprintf(action, sizeof action, "list");
        if (!strcmp(action, "focus") || !strcmp(action, "close")) {
            char *match = agent_arg_dup(args, "match");
            if (match && *match) {
                char *r = kl_asprintf("%s:%s", action, match);
                free(match);
                return r;
            }
            free(match);
        }
        return strdup(action);
    }
    if (!strcmp(name, "system_info")) return strdup("system_info");
    if (!strcmp(name, "list_processes")) return strdup("processes");
    if (!strcmp(name, "kill_process")) {
        int pid = agent_arg_int(args, "pid", -1);
        return kl_asprintf("%d", pid);
    }
    if (!strcmp(name, "active_window")) return strdup("active_window");
    if (!strcmp(name, "clipboard_read")) return strdup("clipboard");
    if (!strcmp(name, "clipboard_write") || !strcmp(name, "type_text")) {
        char *text = agent_arg_dup(args, "text");
        return text ? text : strdup("");
    }
    if (!strcmp(name, "press_key")) {
        char key[96];
        if (agent_arg_str(args, "key", key, sizeof key) == 0)
            return strdup(key);
        return strdup("");
    }
    if (!strcmp(name, "mouse")) {
        char action[32] = "click";
        agent_arg_str(args, "action", action, sizeof action);
        int x = agent_arg_int(args, "x", 0), y = agent_arg_int(args, "y", 0);
        int amount = agent_arg_int(args, "amount", 0);
        if (!strcmp(action, "scroll"))
            return kl_asprintf("scroll %d", amount ? amount : -3);
        return kl_asprintf("%s %d,%d", action, x, y);
    }
    return strdup(args ? args : "");
}

// ---- read_file / list_dir --------------------------------------------------

typedef KlBuf Buf;

#define READ_PDF_MAX_BYTES (64u * 1024u * 1024u)

static int format_extracted_lines(const char *path, const char *txt, size_t len,
                                  int off, int lim, char **out) {
    KlBuf b = {0};
    size_t pos = 0;
    int lineno = 0, kept = 0, truncated = 0;
    while (pos < len) {
        lineno++;
        size_t start = pos;
        while (pos < len && txt[pos] != '\n') pos++;
        size_t end = pos;
        if (pos < len && txt[pos] == '\n') pos++;
        if (lineno < off) continue;
        if (kept >= lim || b.n >= READ_MAX_BYTES) { truncated = 1; break; }
        char num[32];
        int nn = snprintf(num, sizeof num, "%6d\t", lineno);
        if (kl_buf_add(&b, num, (size_t)nn) ||
            kl_buf_add(&b, txt + start, end - start) || kl_buf_c(&b, '\n')) {
            free(b.p);
            *out = strdup("ERROR: out of memory reading extracted text.");
            return -1;
        }
        kept++;
    }
    if (kept == 0) {
        if (lineno == 0)
            *out = kl_asprintf("(%s is empty)", path);
        else
            *out = kl_asprintf("(offset %d is past the end of %s, %d lines)",
                               off, path, lineno);
        free(b.p);
        return 0;
    }
    if (truncated && kl_buf_s(&b, "\n[truncated: use offset/limit to read further]\n")) {
        free(b.p);
        *out = strdup("ERROR: out of memory reading extracted text.");
        return -1;
    }
    *out = b.p ? b.p : strdup("(empty)");
    return 0;
}

// ---- scanned PDF pages -> vision images -----------------------------------

#define PDF_RENDER_MAX_PAGES 4
#define PDF_RENDER_DPI 144
#define PDF_RENDER_TIMEOUT_MS 20000

static int mkdir_p_0700(const char *path) {
    return kl_dir_create_p(path, 0700, NULL, 0);
}

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t n) {
    const unsigned char *p = data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static char *pdf_cache_dir(void) {
    char base[PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", base,
                            sizeof base) == 0)
        return kl_asprintf("%s/pdf-pages", base);
    char tmp[PATH_MAX];
    if (kl_platform_tmp_dir(tmp, sizeof tmp) != 0) snprintf(tmp, sizeof tmp, ".");
    return kl_asprintf("%s/kepler-pdf-pages-%ld", tmp, kl_process_id());
}

static int run_pdftoppm_page(const char *helper, const char *pdf,
                             const char *prefix, const char *png,
                             int page) {
    char page_s[32];
    snprintf(page_s, sizeof page_s, "%d", page);
    if (kl_file_remove(png, NULL, 0) != 0) return -1;
    char dpi_s[16];
    snprintf(dpi_s, sizeof dpi_s, "%d", PDF_RENDER_DPI);
    const char *av[] = {
        helper, "-png", "-r", dpi_s, "-f", page_s, "-l", page_s,
        "-singlefile", pdf, prefix, NULL
    };
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.timeout_ms = PDF_RENDER_TIMEOUT_MS;
    spec.max_output = 1;
    spec.process_group = 1;
    spec.cancel = agent_tools_interrupt_flag();
    spec.discard_stderr = 1;
    KlProcessResult res;
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) {
        kl_file_remove(png, NULL, 0);
        return -1;
    }
    int ok = !res.cancelled && !res.timed_out && res.exit_code == 0;
    kl_process_result_free(&res);
    if (!ok) {
        kl_file_remove(png, NULL, 0);
        return -1;
    }
    KlFileInfo fi;
    if (kl_file_info(png, &fi) != 0 || !fi.regular || fi.size == 0) {
        kl_file_remove(png, NULL, 0);
        return -1;
    }
    kl_file_chmod(png, 0600);
    return 0;
}

// Run tesseract on one rendered page with argv (no shell), bounded output and
// a hard deadline; stdout is OCR text, stderr is discarded. Returns 0 only on
// a successful exit with non-empty text.
#define PDF_OCR_MAX_BYTES (256 * 1024)
#define PDF_OCR_TIMEOUT_MS 20000

static int run_ocr_page(const char *helper, const char *png, const char *lang,
                        char **out) {
    *out = NULL;
    const char *av[8];
    int n = 0;
    av[n++] = helper;
    av[n++] = png;
    av[n++] = "stdout";
    if (lang && *lang) {
        av[n++] = "-l";
        av[n++] = lang;
    }
    av[n] = NULL;
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.timeout_ms = PDF_OCR_TIMEOUT_MS;
    spec.max_output = PDF_OCR_MAX_BYTES;
    spec.process_group = 1;
    spec.cancel = agent_tools_interrupt_flag();
    spec.discard_stderr = 1;
    KlProcessResult res;
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) return -1;
    if (res.cancelled || res.timed_out || res.truncated ||
        res.exit_code != 0 || !res.out || res.out_len == 0) {
        kl_process_result_free(&res);
        return -1;
    }
    if (memchr(res.out, 0, res.out_len)) {
        kl_process_result_free(&res);
        return -1;
    }
    size_t len = res.out_len;
    while (len > 0 && (res.out[len - 1] == '\n' || res.out[len - 1] == '\r' ||
                       res.out[len - 1] == '\t' || res.out[len - 1] == ' ' ||
                       res.out[len - 1] == '\f' || res.out[len - 1] == '\v'))
        len--;
    res.out[len] = 0;
    if (len == 0) {
        kl_process_result_free(&res);
        return -1;
    }
    *out = res.out;
    res.out = NULL;
    kl_process_result_free(&res);
    return 0;
}

// OCR results are cached beside the rendered PNG, keyed by helper and language.
// The cache is private (0600), validated strictly and silently rebuilt on
// malformed data or configuration changes.
static char *ocr_cache_path(const char *png) {
    size_t n = strlen(png);
    if (n < 4) return NULL;
    char *p = strdup(png);
    if (!p) return NULL;
    memcpy(p + n - 4, ".ocr", 4);
    return p;
}

static uint64_t ocr_cache_sig(const char *helper, const char *lang) {
    uint64_t h = 14695981039346656037ULL;
    h = fnv1a_bytes(h, "kepler-ocr-v1", 13);
    h = fnv1a_bytes(h, helper, strlen(helper) + 1);
    if (lang && *lang) h = fnv1a_bytes(h, lang, strlen(lang));
    return h;
}

static int ocr_cache_read(const char *png, uint64_t sig, char **out) {
    *out = NULL;
    char *path = ocr_cache_path(png);
    if (!path) return -1;
    char *buf = NULL;
    size_t n = 0;
    char rerr[128] = "";
    int rc = kl_file_read_all(path, (size_t)PDF_OCR_MAX_BYTES + 64, 1,
                              &buf, &n, rerr, sizeof rerr);
    free(path);
    if (rc != 0) return -1;
    if (n == 0 || memchr(buf, 0, n)) { free(buf); return -1; }
    char want[48];
    int wl = snprintf(want, sizeof want, "kepler-ocr-v1 %016llx\n",
                      (unsigned long long)sig);
    if (wl <= 0 || (size_t)wl >= sizeof want || n <= (size_t)wl ||
        memcmp(buf, want, (size_t)wl) != 0) {
        free(buf);
        return -1;
    }
    const char *txt = buf + wl;
    size_t tn = n - (size_t)wl;
    while (tn > 0 && (txt[tn - 1] == '\n' || txt[tn - 1] == '\r' ||
                      txt[tn - 1] == '\t' || txt[tn - 1] == ' ' ||
                      txt[tn - 1] == '\f' || txt[tn - 1] == '\v'))
        tn--;
    if (tn == 0) { free(buf); return -1; }
    char *copy = malloc(tn + 1);
    if (!copy) { free(buf); return -1; }
    memcpy(copy, txt, tn);
    copy[tn] = 0;
    free(buf);
    *out = copy;
    return 0;
}

static void ocr_cache_write(const char *png, uint64_t sig, const char *text) {
    if (!png || !text || !*text) return;
    char *path = ocr_cache_path(png);
    if (!path) return;
    char header[48];
    int hl = snprintf(header, sizeof header, "kepler-ocr-v1 %016llx\n",
                      (unsigned long long)sig);
    if (hl <= 0 || (size_t)hl >= sizeof header) { free(path); return; }
    size_t tlen = strlen(text);
    char *all = malloc((size_t)hl + tlen);
    if (!all) { free(path); return; }
    memcpy(all, header, (size_t)hl);
    memcpy(all + hl, text, tlen);
    char werr[256] = "";
    kl_write_file_atomic_bytes(path, all, (size_t)hl + tlen, 0600,
                               werr, sizeof werr);
    free(all);
    free(path);
}

// Image-only/scanned PDFs cannot go through the text extractor. Render a
// bounded page range with the optional poppler pdftoppm helper (argv, no
// shell) into a private cache. When an optional OCR helper (tesseract) yields
// text, return that text (cached) and keep inline RT_IMG markers for pages it
// could not read; otherwise return all pages as images for vision.
static int pdf_render_scanned(const char *path, int first_page, int max_pages,
                              char **out) {
    if (out) *out = NULL;
    if (!out || !path || !*path) return -1;
    const char *disable = getenv("KEPLER_PDF_RENDER");
    if (disable && !strcmp(disable, "0")) return -1;
    const char *helper = getenv("KEPLER_PDFTOPPM");
    if (!helper || !*helper) helper = "pdftoppm";
    if (first_page < 1) first_page = 1;
    if (max_pages < 1) max_pages = 1;
    if (max_pages > PDF_RENDER_MAX_PAGES) max_pages = PDF_RENDER_MAX_PAGES;

    KlFileInfo st;
    if (kl_file_info(path, &st) != 0 || !st.regular) return -1;
    char *dir = pdf_cache_dir();
    if (!dir || mkdir_p_0700(dir) != 0) { free(dir); return -1; }
    uint64_t h = 14695981039346656037ULL;
    h = fnv1a_bytes(h, path, strlen(path));
    long long mt = st.mtime_sec;
    long long ns = st.mtime_nsec;
    long long sz = (long long)st.size;
    h = fnv1a_bytes(h, &mt, sizeof mt);
    h = fnv1a_bytes(h, &ns, sizeof ns);
    h = fnv1a_bytes(h, &sz, sizeof sz);

    const char *ocr_env = getenv("KEPLER_PDF_OCR");
    int ocr_disabled = ocr_env &&
        (!strcasecmp(ocr_env, "0") || !strcasecmp(ocr_env, "false") ||
         !strcasecmp(ocr_env, "off") || !strcasecmp(ocr_env, "no"));
    const char *ocr_helper = getenv("KEPLER_OCR_HELPER");
    if (!ocr_helper || !*ocr_helper) ocr_helper = "tesseract";
    const char *ocr_lang = getenv("KEPLER_OCR_LANG");
    if (ocr_lang && !*ocr_lang) ocr_lang = NULL;

    KlBuf b = {0};
    int got = 0;
    char *pngs[PDF_RENDER_MAX_PAGES] = {0};
    char *txts[PDF_RENDER_MAX_PAGES] = {0};
    int pages[PDF_RENDER_MAX_PAGES] = {0};
    for (int i = 0; i < max_pages && got < PDF_RENDER_MAX_PAGES; i++) {
        int page = first_page + i;
        char *prefix = kl_asprintf("%s/%016llx-p%d", dir, (unsigned long long)h, page);
        char *png = prefix ? kl_asprintf("%s.png", prefix) : NULL;
        if (!prefix || !png) { free(prefix); free(png); break; }
        int ok = run_pdftoppm_page(helper, path, prefix, png, page) == 0;
        free(prefix);
        if (!ok) { free(png); break; }
        pages[got] = page;
        pngs[got++] = png;
    }
    free(dir);
    if (got == 0) { kl_buf_free(&b); return -1; }

    int have_ocr = 0;
    if (!ocr_disabled) {
        uint64_t sig = ocr_cache_sig(ocr_helper, ocr_lang);
        for (int i = 0; i < got; i++) {
            if (ocr_cache_read(pngs[i], sig, &txts[i]) != 0 ||
                !txts[i] || !*txts[i]) {
                free(txts[i]);
                txts[i] = NULL;
                if (run_ocr_page(ocr_helper, pngs[i], ocr_lang, &txts[i]) == 0 &&
                    txts[i] && *txts[i])
                    ocr_cache_write(pngs[i], sig, txts[i]);
                else {
                    free(txts[i]);
                    txts[i] = NULL;
                }
            }
            if (txts[i]) have_ocr = 1;
            volatile sig_atomic_t *flag = agent_tools_interrupt_flag();
            if (flag && *flag) break;
        }
    }
    if (have_ocr) {
        if (kl_buf_s(&b, "Scanned PDF has no selectable text; "
                         "OCR extracted text:") != 0)
            goto fail;
        int ocr_pages = 0, img_pages = 0;
        for (int i = 0; i < got; i++) {
            if (txts[i]) {
                if (kl_buf_addf(&b, "\nPage %d:\n%s", pages[i], txts[i]) != 0)
                    goto fail;
                ocr_pages++;
            } else {
                if (kl_buf_addf(&b, "\nPage %d:\n" RT_IMG_OPEN "%s" RT_IMG_CLOSE,
                                pages[i], pngs[i]) != 0)
                    goto fail;
                img_pages++;
            }
        }
        if (img_pages > 0) {
            if (kl_buf_addf(&b, "\n(OCR extracted %d page(s), rendered %d page(s) "
                                "as images for vision; use offset/limit for pages, "
                                "max %d per call; KEPLER_PDF_OCR=0 for images)",
                            ocr_pages, img_pages, PDF_RENDER_MAX_PAGES) != 0)
                goto fail;
        } else if (kl_buf_addf(&b, "\n(OCR extracted %d page(s); use offset/limit "
                                   "for pages, max %d per call; KEPLER_PDF_OCR=0 "
                                   "for images)", ocr_pages,
                               PDF_RENDER_MAX_PAGES) != 0) {
            goto fail;
        }
        goto ok;
    }
    if (kl_buf_s(&b, "Scanned PDF has no selectable text; rendered page(s) as "
                     "images for vision:") != 0)
        goto fail;
    for (int i = 0; i < got; i++) {
        if (kl_buf_addf(&b, "\nPage %d:\n" RT_IMG_OPEN "%s" RT_IMG_CLOSE,
                        pages[i], pngs[i]) != 0)
            goto fail;
    }
    if (kl_buf_addf(&b, "\n(rendered %d page(s); use offset/limit for pages, "
                        "max %d per call)", got, PDF_RENDER_MAX_PAGES) != 0)
        goto fail;
ok:
    for (int i = 0; i < got; i++) {
        free(pngs[i]);
        free(txts[i]);
    }
    *out = b.p;
    return 0;
fail:
    for (int i = 0; i < got; i++) {
        free(pngs[i]);
        free(txts[i]);
    }
    kl_buf_free(&b);
    return -1;
}

static int tool_read_file(const char *args, char **out) {
    char path[PATH_MAX], raw[PATH_MAX];
    if (agent_arg_str(args, "path", raw, sizeof raw) || !raw[0]) {
        *out = strdup("ERROR: read_file needs a non-empty \"path\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    if (tool_sensitive_deny(path, out)) return -1;
    int off = agent_arg_int(args, "offset", 1);
    int lim = agent_arg_int(args, "limit", 400);
    if (off < 1) off = 1;
    if (lim < 1) lim = 400;
    if (lim > READ_MAX_LINES) lim = READ_MAX_LINES;

    FILE *f = fopen(path, "rb");
    if (!f) {
        *out = kl_asprintf("ERROR: cannot open %s: %s", path, strerror(errno));
        return -1;
    }
    unsigned char head[1024];
    size_t hlen = fread(head, 1, sizeof head, f);
    int is_pdf = 0;
    for (size_t i = 0; i + 5 <= hlen; i++)
        if (!memcmp(head + i, "%PDF-", 5)) { is_pdf = 1; break; }
    if (is_pdf) {
        rewind(f);
        clearerr(f);
        KlBuf pdfbytes = {0};
        char chunk[65536];
        size_t nr;
        while ((nr = fread(chunk, 1, sizeof chunk, f)) > 0) {
            if (pdfbytes.n + nr > READ_PDF_MAX_BYTES) {
                kl_buf_free(&pdfbytes);
                fclose(f);
                *out = kl_asprintf("ERROR: %s: PDF is too large to read (limit %u MiB).",
                                   path, READ_PDF_MAX_BYTES / (1024u * 1024u));
                return -1;
            }
            if (kl_buf_add(&pdfbytes, chunk, nr)) {
                kl_buf_free(&pdfbytes);
                fclose(f);
                *out = strdup("ERROR: out of memory reading PDF.");
                return -1;
            }
        }
        int rerr = ferror(f);
        fclose(f);
        if (rerr) {
            kl_buf_free(&pdfbytes);
            *out = kl_asprintf("ERROR: cannot read %s: %s", path, strerror(errno));
            return -1;
        }
        char *text = NULL, *perr = NULL;
        int prc = agent_pdf_extract((const unsigned char *)(pdfbytes.p ? pdfbytes.p : ""),
                                    pdfbytes.n, &text, &perr);
        kl_buf_free(&pdfbytes);
        if (prc) {
            if (perr && strstr(perr, "no extractable text")) {
                char *rendered = NULL;
                if (pdf_render_scanned(path, off, lim, &rendered) == 0) {
                    free(perr);
                    free(text);
                    *out = rendered;
                    return 0;
                }
                free(rendered);
            }
            free(text);
            *out = perr ? perr : strdup("ERROR: cannot extract text from PDF.");
            return -1;
        }
        int frc = format_extracted_lines(path, text ? text : "", text ? strlen(text) : 0,
                                         off, lim, out);
        free(text);
        return frc;
    }
    rewind(f);
    clearerr(f);
    Buf b = {0};
    char *line = NULL;
    size_t lcap = 0;
    long lr;
    int lineno = 0, kept = 0;
    while ((lr = kl_file_getline(&line, &lcap, f)) >= 0) {
        lineno++;
        if (memchr(line, 0, (size_t)lr)) {
            free(line); free(b.p); fclose(f);
            *out = kl_asprintf("ERROR: %s looks like a binary file (NUL byte at line %d).", path, lineno);
            return -1;
        }
        if (lineno < off) continue;
        if (kept >= lim || b.n >= READ_MAX_BYTES) break;
        char num[32];
        int nn = snprintf(num, sizeof num, "%6d\t", lineno);
        if (kl_buf_add(&b, num, (size_t)nn)) { free(line); free(b.p); fclose(f); return -1; }
        if (kl_buf_add(&b, line, (size_t)lr)) { free(line); free(b.p); fclose(f); return -1; }
        if (lr == 0 || line[lr - 1] != '\n') {
            if (kl_buf_s(&b, "\n")) { free(line); free(b.p); fclose(f); return -1; }
        }
        kept++;
    }
    int hit_eof = feof(f);
    free(line);
    fclose(f);

    if (kept == 0) {
        if (lineno == 0) {
            *out = kl_asprintf("(%s is empty)", path);
        } else {
            *out = kl_asprintf("(offset %d is past the end of %s, %d lines)", off, path, lineno);
        }
        free(b.p);
        return 0;
    }
    if (!hit_eof) {
        if (kl_buf_s(&b, "\n[truncated: use offset/limit to read further]\n")) {
            free(b.p);
            return -1;
        }
    }
    *out = b.p ? b.p : strdup("(empty)");
    return 0;
}

static int tool_list_dir(const char *args, char **out) {
    char raw[PATH_MAX] = ".", path[PATH_MAX];
    agent_arg_str(args, "path", raw, sizeof raw);
    if (!raw[0]) snprintf(raw, sizeof raw, ".");
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    if (tool_sensitive_deny(path, out)) return -1;

    KlDirList list;
    char derr[256] = "";
    if (kl_dir_list(path, NULL, 0, &list, derr, sizeof derr) != 0) {
        *out = kl_asprintf("ERROR: cannot open directory %s: %s", path,
                           derr[0] ? derr : "I/O error");
        return -1;
    }
    int n = list.count > LIST_MAX_ENTRIES ? LIST_MAX_ENTRIES : (int)list.count;
    int more = list.count > LIST_MAX_ENTRIES;

    Buf b = {0};
    for (int i = 0; i < n && b.n < LIST_MAX_BYTES; i++) {
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", path, list.names[i]);
        int isdir = kl_file_directory(full);
        if (kl_buf_s(&b, isdir ? "d " : "f ")) break;
        if (kl_buf_s(&b, list.names[i])) break;
        if (kl_buf_s(&b, isdir ? "/\n" : "\n")) break;
    }
    kl_dir_list_free(&list);
    if (!b.p) { *out = strdup("ERROR: out of memory"); return -1; }
    if (b.n == 0) {
        free(b.p);
        *out = kl_asprintf("(%s is empty)", path);
        return 0;
    }
    if (more || b.n >= LIST_MAX_BYTES) {
        if (kl_buf_s(&b, "[truncated]\n")) { free(b.p); return -1; }
    }
    *out = b.p;
    return 0;
}

// ---- write_file ------------------------------------------------------------

static int has_image_ext(const char *p);

static int tool_find_files(const char *args, char **out) {
    char raw[PATH_MAX] = ".", path[PATH_MAX], query[512];
    if (agent_arg_str(args, "path", raw, sizeof raw) != 0 || !raw[0])
        snprintf(raw, sizeof raw, ".");
    if (agent_arg_str(args, "query", query, sizeof query) != 0 || !query[0]) {
        *out = strdup("ERROR: find_files needs a non-empty \"query\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    if (tool_sensitive_deny(path, out)) return -1;
    int lim = agent_arg_int(args, "limit", 20);
    if (agent_find_files(path, query, lim, out) != 0) {
        if (!*out) *out = strdup("ERROR: find_files failed.");
        return -1;
    }
    return 0;
}

static int tool_search_text(const char *args, char **out) {
    char raw[PATH_MAX] = ".", path[PATH_MAX], query[512];
    if (agent_arg_str(args, "path", raw, sizeof raw) != 0 || !raw[0])
        snprintf(raw, sizeof raw, ".");
    if (agent_arg_str(args, "query", query, sizeof query) != 0 || !query[0]) {
        *out = strdup("ERROR: search_text needs a non-empty \"query\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    if (tool_sensitive_deny(path, out)) return -1;
    int lim = agent_arg_int(args, "limit", 20);
    if (agent_search_text(path, query, lim, out) != 0) {
        if (!*out) *out = strdup("ERROR: search_text failed.");
        return -1;
    }
    return 0;
}

static int tool_table_query(const char *args, char **out) {
    char raw[PATH_MAX], path[PATH_MAX];
    if (agent_arg_str(args, "path", raw, sizeof raw) || !raw[0]) {
        *out = strdup("ERROR: table_query needs a non-empty \"path\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    if (tool_sensitive_deny(path, out)) return -1;
    char *sheet = agent_arg_dup(args, "sheet");
    char *delim = agent_arg_dup(args, "delimiter");
    char *where = agent_arg_dup(args, "where");
    char *sort = agent_arg_dup(args, "sort");
    char *group = agent_arg_dup(args, "group_by");
    char *agg = agent_arg_dup(args, "agg");
    int desc = tool_arg_bool(args, "desc", 0);
    int header = tool_arg_bool(args, "header", -1); // -1 = auto
    int limit = agent_arg_int(args, "limit", 100);
    int offset = agent_arg_int(args, "offset", 0);
    int rc = agent_table_query(path,
                               sheet && *sheet ? sheet : NULL,
                               delim && *delim ? delim : NULL, header,
                               where && *where ? where : NULL,
                               sort && *sort ? sort : NULL, desc,
                               group && *group ? group : NULL,
                               agg && *agg ? agg : NULL,
                               limit, offset, out);
    free(sheet);
    free(delim);
    free(where);
    free(sort);
    free(group);
    free(agg);
    if (rc != 0) {
        if (!*out) *out = strdup("ERROR: table_query failed.");
        return -1;
    }
    return 0;
}

// Parse an optional JSON boolean (true/false, 1/0, yes/no, on/off).
static int tool_arg_bool(const char *args, const char *key, int def) {
    char *v = agent_arg_dup(args, key);
    if (!v) return def;
    int r = def;
    if (!strcasecmp(v, "true") || !strcmp(v, "1") ||
        !strcasecmp(v, "yes") || !strcasecmp(v, "on"))
        r = 1;
    else if (!strcasecmp(v, "false") || !strcmp(v, "0") ||
             !strcasecmp(v, "no") || !strcasecmp(v, "off"))
        r = 0;
    free(v);
    return r;
}

static int tool_fetch_url(const char *args, char **out) {
    char *url = agent_arg_dup(args, "url");
    if (!url || !url[0]) {
        free(url);
        *out = strdup("ERROR: fetch_url needs a non-empty \"url\".");
        return -1;
    }
    int max_chars = agent_arg_int(args, "max_chars", 8000);
    int offline = tool_arg_bool(args, "offline", 0);
    int rc = agent_web_fetch(url, max_chars, offline, out);
    free(url);
    if (rc != 0) {
        if (!*out) *out = strdup("ERROR: fetch_url failed.");
        return -1;
    }
    return 0;
}

static int tool_web_search(const char *args, char **out) {
    char *query = agent_arg_dup(args, "query");
    if (!query || !query[0]) {
        free(query);
        *out = strdup("ERROR: web_search needs a non-empty \"query\".");
        return -1;
    }
    int limit = agent_arg_int(args, "limit", 5);
    int offline = tool_arg_bool(args, "offline", 0);
    int rc = agent_web_search(query, limit, offline, out);
    free(query);
    if (rc != 0) {
        if (!*out) *out = strdup("ERROR: web_search failed.");
        return -1;
    }
    return 0;
}

static int tool_read_page(const char *args, char **out) {
    int tab = agent_arg_int(args, "tab", 0);
    int max_chars = agent_arg_int(args, "max_chars", 8000);
    int max_links = agent_arg_int(args, "max_links", 20);
    int main_text = tool_arg_bool(args, "main", 0);
    int show_logs = tool_arg_bool(args, "errors", 0);
    int rc = agent_browser_read_page(tab, max_chars, max_links, main_text,
                                     show_logs, out);
    if (rc != 0) {
        if (!*out) *out = strdup("ERROR: read_page failed.");
        return -1;
    }
    return 0;
}

static int tool_browser_action(const char *args, char **out) {
    int tab = agent_arg_int(args, "tab", 0);
    char *action = agent_arg_dup(args, "action");
    char *url = agent_arg_dup(args, "url");
    char *selector = agent_arg_dup(args, "selector");
    char *value = agent_arg_dup(args, "value");
    int rc = agent_browser_action(tab, action, url, selector, value, out);
    free(action);
    free(url);
    free(selector);
    free(value);
    if (rc != 0) {
        if (!*out) *out = strdup("ERROR: browser_action failed.");
        return -1;
    }
    return 0;
}

static int tool_write_file(const char *args, char **out) {
    char raw[PATH_MAX], path[PATH_MAX];
    if (agent_arg_str(args, "path", raw, sizeof raw) || !raw[0]) {
        *out = strdup("ERROR: write_file needs a non-empty \"path\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    {
        KlFileInfo st;
        if (kl_file_info(path, &st) == 0 && st.regular && has_image_ext(path)) {
            *out = kl_asprintf("ERROR: refusing to overwrite existing image %s; "
                             "choose a new path (for example a .txt file on the "
                             "Desktop) unless the user explicitly asked to edit it.", path);
            return -1;
        }
    }
    char *content = agent_arg_dup(args, "content");
    if (!content) {
        *out = strdup("ERROR: write_file needs \"content\" (may be an empty string).");
        return -1;
    }
    size_t n = strlen(content);
    if (n > WRITE_MAX_BYTES) {
        free(content);
        *out = kl_asprintf("ERROR: refusing to write %zu bytes (limit %d).", n, WRITE_MAX_BYTES);
        return -1;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        free(content);
        *out = kl_asprintf("ERROR: cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    size_t wr = fwrite(content, 1, n, f);
    int bad = wr != n || fclose(f) != 0;
    free(content);
    if (bad) {
        *out = kl_asprintf("ERROR: short write to %s", path);
        return -1;
    }
    *out = kl_asprintf("wrote %zu bytes to %s", n, path);
    agent_edit_note_write("write_file", path, (long long)n);
    return 0;
}

static int tool_write_doc(const char *args, char **out) {
    char raw[PATH_MAX], path[PATH_MAX], format[32] = "";
    if (agent_arg_str(args, "path", raw, sizeof raw) || !raw[0]) {
        *out = strdup("ERROR: write_doc needs a non-empty \"path\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    agent_arg_str(args, "format", format, sizeof format);
    char *title = agent_arg_dup(args, "title");
    char *content = agent_arg_dup(args, "content");
    if (!content) {
        free(title);
        *out = strdup("ERROR: write_doc needs \"content\" (may be an empty string).");
        return -1;
    }
    char *err = NULL;
    int rc = agent_doc_write(path, format[0] ? format : NULL, title, content, out, &err);
    free(title);
    free(content);
    if (rc != 0) {
        *out = err ? err : strdup("ERROR: write_doc failed.");
        return -1;
    }
    free(err);
    {
        KlFileInfo st;
        if (kl_file_info(path, &st) == 0)
            agent_edit_note_write("write_doc", path, (long long)st.size);
    }
    return 0;
}

// Return the raw JSON value for `key` (used to pass the `sources` array to
// the report builder). Caller frees; NULL when missing or unparsable.
static char *tool_arg_raw(const char *args, const char *key) {
    const char *v = find_key(args, key);
    if (!v) return NULL;
    const char *end = NULL;
    if (kl_json_skip(v, v + strlen(v), &end, 0) || end <= v) return NULL;
    while (v < end && (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')) v++;
    while (end > v && (end[-1] == ' ' || end[-1] == '\t' ||
                       end[-1] == '\n' || end[-1] == '\r')) end--;
    return kl_strndup(v, (size_t)(end - v));
}

static int tool_write_report(const char *args, char **out) {
    char raw[PATH_MAX], path[PATH_MAX], format[32] = "", tpl[32] = "";
    if (agent_arg_str(args, "path", raw, sizeof raw) || !raw[0]) {
        *out = strdup("ERROR: write_report needs a non-empty \"path\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    agent_arg_str(args, "format", format, sizeof format);
    agent_arg_str(args, "template", tpl, sizeof tpl);
    AgentReportSpec spec = {0};
    const char *sraw = find_key(args, "sources");
    char *sources = sraw ? tool_arg_raw(args, "sources") : NULL;
    if (sraw && !sources) {
        *out = strdup("ERROR: write_report: \"sources\" is not valid JSON.");
        return -1;
    }
    spec.path = path;
    spec.format = format[0] ? format : NULL;
    spec.template_name = tpl[0] ? tpl : NULL;
    char *title = agent_arg_dup(args, "title");
    char *subtitle = agent_arg_dup(args, "subtitle");
    char *summary = agent_arg_dup(args, "summary");
    char *content = agent_arg_dup(args, "content");
    char *author = agent_arg_dup(args, "author");
    char *date = agent_arg_dup(args, "date");
    char *to = agent_arg_dup(args, "to");
    char *lang = agent_arg_dup(args, "lang");
    spec.title = title;
    spec.subtitle = subtitle;
    spec.summary = summary;
    spec.content = content;
    spec.author = author;
    spec.date = date;
    spec.to = to;
    spec.lang = lang;
    spec.sources_json = sources;
    char *err = NULL;
    int rc = agent_report_write(&spec, out, &err);
    free(title);
    free(subtitle);
    free(summary);
    free(content);
    free(author);
    free(date);
    free(to);
    free(lang);
    free(sources);
    if (rc != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: write_report failed.");
        return -1;
    }
    free(err);
    {
        KlFileInfo st;
        if (kl_file_info(path, &st) == 0)
            agent_edit_note_write("write_report", path, (long long)st.size);
    }
    return 0;
}

static int tool_memory_save(const char *args, char **out) {
    char *key = agent_arg_dup(args, "key");
    char *content = agent_arg_dup(args, "content");
    char *scope = agent_arg_dup(args, "scope");
    char *tags = agent_arg_dup(args, "tags");
    char *speaker = tool_mem_speaker(args);
    int ttl = agent_arg_int(args, "ttl", 0);
    char *err = NULL;
    int rc = agent_memory_save_speaker(key, content, scope, tags, speaker, ttl,
                                       out, &err);
    free(key);
    free(content);
    free(scope);
    free(tags);
    free(speaker);
    if (rc != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: memory_save failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_memory_recall(const char *args, char **out) {
    char *query = agent_arg_dup(args, "query");
    char *scope = agent_arg_dup(args, "scope");
    char *tag = agent_arg_dup(args, "tag");
    char *speaker = tool_mem_speaker(args);
    int include_global = 1;
    if (strstr(args ? args : "", "\"include_global\"")) {
        char *ig = agent_arg_dup(args, "include_global");
        if (ig && (!strcmp(ig, "false") || !strcmp(ig, "0") ||
                   !strcmp(ig, "no")))
            include_global = 0;
        free(ig);
    }
    int limit = agent_arg_int(args, "limit", 10);
    int history = tool_arg_bool(args, "history", 0);
    char *err = NULL;
    int rc = agent_memory_recall_speaker(query, scope, tag, speaker,
                                         include_global, limit, history, out,
                                         &err);
    free(query);
    free(scope);
    free(tag);
    free(speaker);
    if (rc != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: memory_recall failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_memory_extract(const char *args, char **out) {
    char *text = agent_arg_dup(args, "text");
    char *scope = agent_arg_dup(args, "scope");
    char *tags = agent_arg_dup(args, "tags");
    int empty = 1;
    if (text)
        for (const char *p = text; *p; p++)
            if (!isspace((unsigned char)*p)) { empty = 0; break; }
    if (empty) {
        free(text); free(scope); free(tags);
        *out = strdup("ERROR: memory_extract needs a non-empty \"text\".");
        return -1;
    }
    AgentMemoryCandidate *cands = NULL;
    int n = 0;
    char *err = NULL;
    int rc = agent_memory_extract(text, scope, tags, &cands, &n, &err);
    free(text);
    free(scope);
    free(tags);
    if (rc != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: memory_extract failed.");
        return -1;
    }
    free(err);
    if (n == 0) {
        *out = strdup("no memory candidates");
        agent_memory_candidates_free(cands, n);
        return 0;
    }
    KlBuf b = {0};
    if (kl_buf_s(&b, "memory candidates (not saved; show to the user, then "
                     "memory_save after confirmation):\n") != 0) {
        agent_memory_candidates_free(cands, n);
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    int ok = 1;
    for (int i = 0; i < n && ok; i++) {
        AgentMemoryCandidate *c = &cands[i];
        char *line = kl_asprintf("- %s: %s (scope %s; tags %s; source %s)\n",
                                 c->key, c->content, c->scope, c->tags,
                                 c->source);
        if (!line || kl_buf_s(&b, line) != 0) ok = 0;
        free(line);
    }
    agent_memory_candidates_free(cands, n);
    if (!ok) {
        kl_buf_free(&b);
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    *out = b.p ? b.p : strdup("no memory candidates");
    return 0;
}

static unsigned long long profile_media_hash(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)(s ? s : "");
         *p; p++) {
        h ^= (unsigned long long)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

int agent_profile_note_media(const char *speaker, const char *kind,
                             const char *detail) {
    if (!speaker || !*speaker || !detail || !*detail) return 0;
    char sp[VP_NAME_MAX];
    snprintf(sp, sizeof sp, "%.60s", speaker);
    const char *k = kind && *kind ? kind : "media";
    char key[64];
    snprintf(key, sizeof key, "profile-media-%016llx",
             profile_media_hash(detail));
    char content[4096];
    snprintf(content, sizeof content, "%s %s", k, detail);
    char *o = NULL, *e = NULL;
    int rc = agent_memory_save_speaker(key, content, "global",
                                       "profile,media", sp, 0, &o, &e);
    free(o);
    free(e);
    return rc;
}

// Staged voice profile enrichment: voice -> provisional guest profile ->
// conversation facts (speaker-scoped memory) -> optional name promotion.
// Photo/video/file evidence follows through memory_save with tags
// "profile,media" under the same active speaker.
int agent_profile_observe(const char *speaker, const char *text,
                          char *new_name, size_t name_cap,
                          char *new_role, size_t role_cap,
                          int *facts_saved) {
    if (new_name && name_cap) new_name[0] = 0;
    if (new_role && role_cap) new_role[0] = 0;
    if (facts_saved) *facts_saved = 0;
    if (!speaker || !*speaker || !text || !*text) return 0;
    char sp_copy[VP_NAME_MAX];
    snprintf(sp_copy, sizeof sp_copy, "%s", speaker);
    AgentMemoryCandidate *cands = NULL;
    int n = 0;
    char *err = NULL;
    int rc = agent_memory_extract(text, NULL, NULL, &cands, &n, &err);
    free(err);
    if (rc != 0) return -1;
    int guest = voice_profile_is_guest_name(sp_copy);
    char proposed[VP_NAME_MAX] = "";
    int saved = 0;
    for (int i = 0; i < n; i++) {
        if (guest && !proposed[0] && cands[i].key &&
            !strcmp(cands[i].key, "user-name")) {
            if (agent_memory_profile_name(cands[i].content, proposed,
                                          sizeof proposed) != 0)
                proposed[0] = 0;
        }
        char *o = NULL, *e = NULL;
        if (agent_memory_save_speaker(cands[i].key, cands[i].content,
                                      cands[i].scope, cands[i].tags, sp_copy,
                                      0, &o, &e) == 0)
            saved++;
        free(o);
        free(e);
    }
    agent_memory_candidates_free(cands, n);
    if (facts_saved) *facts_saved = saved;
    if (guest && proposed[0] && strcmp(proposed, sp_copy) != 0 &&
        voice_profile_valid_name(proposed) &&
        voice_profile_is_guest_name(proposed) == 0) {
        char eff[VP_ROLE_MAX] = "", perr[256] = "";
        if (voice_profile_promote_guest(sp_copy, proposed, NULL, eff,
                                        sizeof eff, perr, sizeof perr) == 0) {
            int moved = 0;
            char *rerr = NULL;
            (void)agent_memory_rename_speaker(sp_copy, proposed, &moved,
                                              &rerr);
            free(rerr);
            char serr[256] = "";
            if (person_store_sync(serr, sizeof serr) == 0) {
                serr[0] = 0;
                (void)person_store_merge(sp_copy, proposed, serr,
                                         sizeof serr);
            }
            if (new_name && name_cap)
                snprintf(new_name, name_cap, "%s", proposed);
            if (new_role && role_cap)
                snprintf(new_role, role_cap, "%s", eff[0] ? eff : "member");
        }
    }
    return 0;
}

static int tool_memory_forget(const char *args, char **out) {
    char *key = agent_arg_dup(args, "key");
    char *scope = agent_arg_dup(args, "scope");
    char *speaker = tool_mem_speaker(args);
    int all = tool_arg_bool(args, "all", 0);
    char *err = NULL;
    int rc = agent_memory_forget_speaker(key, scope, speaker, all, out, &err);
    free(key);
    free(scope);
    free(speaker);
    if (rc != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: memory_forget failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int person_lookup_append(KlBuf *b, const PersonRecord *r) {
    char aliases[PERSON_ALIAS_MAX * (PERSON_NAME_MAX + 2) + 1] = "";
    size_t off = 0;
    for (int i = 0; i < r->nalias && off + 2 < sizeof aliases; i++) {
        int n = snprintf(aliases + off, sizeof aliases - off, "%s%s",
                         i ? ", " : "", r->aliases[i]);
        if (n < 0 || (size_t)n >= sizeof aliases - off) {
            aliases[sizeof aliases - 1] = 0;
            break;
        }
        off += (size_t)n;
    }
    char notes[PERSON_NOTES_MAX];
    snprintf(notes, sizeof notes, "%s", r->notes);
    for (char *p = notes; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    char *line = kl_asprintf("- %s (id=%s, role=%s, status=%s%s%s%s%s)\n",
                             r->name, r->id, r->role, r->status,
                             aliases[0] ? ", aliases=" : "", aliases,
                             notes[0] ? "; notes: " : "", notes);
    if (!line) return -1;
    int rc = kl_buf_s(b, line);
    free(line);
    return rc;
}

static int tool_person_lookup(const char *args, char **out) {
    char *name = tool_arg_trimmed_dup(args, "name");
    int limit = agent_arg_int(args, "limit", 20);
    if (limit < 1) limit = 1;
    if (limit > 50) limit = 50;
    char err[256] = "";
    PersonBook *book = person_store_load(err, sizeof err);
    if (!book) {
        *out = kl_asprintf("ERROR: cannot load person profiles: %s",
                           err[0] ? err : "unknown error");
        free(name);
        return -1;
    }
    int total = person_store_count(book);
    int rc = 0;
    KlBuf b = {0};
    if (name && *name) {
        const PersonRecord *r = person_find(book, name);
        if (!r) {
            *out = kl_asprintf("ERROR: person \"%s\" not found.", name);
            free(name);
            person_store_free(book);
            return -1;
        }
        if (person_lookup_append(&b, r) != 0) rc = -1;
    } else if (total == 0) {
        if (kl_buf_s(&b, "person profiles: (empty)\n") != 0) rc = -1;
    } else {
        if (kl_buf_addf(&b, "person profiles (%d):\n", total) != 0) rc = -1;
        int shown = 0;
        for (int i = 0; i < total && shown < limit && rc == 0; i++) {
            const PersonRecord *r = person_store_at(book, i);
            if (!r) continue;
            if (person_lookup_append(&b, r) != 0) rc = -1;
            shown++;
        }
        if (rc == 0 && total > shown &&
            kl_buf_addf(&b, "... (%d more; raise limit or pass name)\n",
                        total - shown) != 0)
            rc = -1;
    }
    free(name);
    person_store_free(book);
    if (rc != 0 || !b.p) {
        kl_buf_free(&b);
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    *out = b.p;
    return 0;
}

static int tool_enroll_speaker(const char *args, char **out) {
    char *name = tool_arg_trimmed_dup(args, "name");
    char *role = tool_arg_trimmed_dup(args, "role");
    if (!name || !*name) {
        free(name); free(role);
        *out = strdup("ERROR: enroll_speaker needs a non-empty \"name\".");
        return -1;
    }
    if (role && *role) {
        if (strcmp(role, "owner") && strcmp(role, "member") &&
            strcmp(role, "guest")) {
            *out = kl_asprintf("ERROR: enroll_speaker role must be owner, "
                               "member or guest (got \"%s\").", role);
            free(name); free(role);
            return -1;
        }
    }
    char eff_role[VP_ROLE_MAX] = "", verr[256] = "";
    char active[VP_NAME_MAX] = "";
    snprintf(active, sizeof active, "%s", agent_tools_active_speaker());
    int promoted = 0, moved = 0;
    int rc;
    if (voice_profile_is_guest_name(active)) {
        rc = voice_profile_promote_guest(active, name,
                                         role && *role ? role : NULL,
                                         eff_role, sizeof eff_role,
                                         verr, sizeof verr);
        if (rc == 0) {
            promoted = 1;
            char *rerr = NULL;
            (void)agent_memory_rename_speaker(active, name, &moved, &rerr);
            free(rerr);
            char serr[256] = "";
            if (person_store_sync(serr, sizeof serr) == 0) {
                serr[0] = 0;
                (void)person_store_merge(active, name, serr, sizeof serr);
            }
            agent_tools_set_active_speaker(name, eff_role);
        }
    } else {
        rc = voice_profile_enroll_recent(name, role && *role ? role : NULL,
                                         eff_role, sizeof eff_role,
                                         verr, sizeof verr);
    }
    if (rc != 0) {
        *out = kl_asprintf("ERROR: %s", verr[0] ? verr
                           : "enroll_speaker failed.");
        free(name); free(role);
        return -1;
    }
    // First-run/unrecognized voice turn: subsequent memory tools in the same
    // turn should attribute facts to the person just enrolled.
    if (!promoted) {
        char serr[256] = "";
        (void)person_store_sync(serr, sizeof serr);
    }
    if (!promoted && !*agent_tools_active_speaker())
        agent_tools_set_active_speaker(name, eff_role);
    char owner[VP_NAME_MAX] = "";
    int has_owner = voice_profile_owner_name(owner, sizeof owner);
    if (promoted) {
        if (!strcmp(eff_role, "owner"))
            *out = kl_asprintf("promoted provisional speaker \"%s\" to "
                               "\"%s\" as owner (%d %s moved; primary voice "
                               "profile saved)", active, name, moved,
                               moved == 1 ? "memory" : "memories");
        else if (has_owner && owner[0])
            *out = kl_asprintf("promoted provisional speaker \"%s\" to "
                               "\"%s\" as %s (%d %s moved; owner remains \"%s\")",
                               active, name, eff_role, moved,
                               moved == 1 ? "memory" : "memories", owner);
        else
            *out = kl_asprintf("promoted provisional speaker \"%s\" to "
                               "\"%s\" as %s (%d %s moved)", active, name,
                               eff_role, moved,
                               moved == 1 ? "memory" : "memories");
    } else if (!strcmp(eff_role, "owner"))
        *out = kl_asprintf("enrolled speaker \"%s\" as owner (primary voice "
                           "profile saved)", name);
    else if (has_owner && owner[0])
        *out = kl_asprintf("enrolled speaker \"%s\" as %s (owner remains \"%s\")",
                           name, eff_role, owner);
    else
        *out = kl_asprintf("enrolled speaker \"%s\" as %s", name, eff_role);
    free(name);
    free(role);
    return *out ? 0 : -1;
}

static int tool_transfer_owner(const char *args, char **out) {
    char *from = tool_arg_trimmed_dup(args, "from");
    char *to = tool_arg_trimmed_dup(args, "to");
    if (!from || !*from || !to || !*to) {
        *out = strdup("ERROR: transfer_owner needs both \"from\" (current "
                      "owner) and \"to\".");
        free(from); free(to);
        return -1;
    }
    char verr[256] = "";
    int rc = voice_profile_transfer_owner(from, to, verr, sizeof verr);
    if (rc != 0) {
        *out = kl_asprintf("ERROR: %s", verr[0] ? verr
                           : "transfer_owner failed.");
        free(from); free(to);
        return -1;
    }
    {
        char serr[256] = "";
        (void)person_store_sync(serr, sizeof serr);
    }
    *out = kl_asprintf("transferred owner role from \"%s\" to \"%s\"",
                       from, to);
    free(from); free(to);
    return *out ? 0 : -1;
}

static void session_fmt_time(long long ts, char *out, size_t cap) {
    if (ts <= 0) {
        snprintf(out, cap, "unknown");
        return;
    }
    time_t t = (time_t)ts;
    struct tm tm;
    if (kl_time_utc(t, &tm) ||
        strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0)
        snprintf(out, cap, "unknown");
}

static int tool_session_search(const char *args, char **out) {
    char *query = agent_arg_dup(args, "query");
    char *scope = tool_arg_trimmed_dup(args, "scope");
    char *session = tool_arg_trimmed_dup(args, "session");
    char *role = tool_arg_trimmed_dup(args, "role");
    char *person = tool_arg_trimmed_dup(args, "person");
    char *tool = tool_arg_trimmed_dup(args, "tool");
    if (scope && !*scope) { free(scope); scope = NULL; }
    if (session && !*session) { free(session); session = NULL; }
    if (role && !*role) { free(role); role = NULL; }
    if (person && !*person) { free(person); person = NULL; }
    if (tool && !*tool) { free(tool); tool = NULL; }

    long long since = 0, until = 0, limit = 10, snippet = 160, offv = 0;
    int hs = tool_arg_ll(args, "since", &since);
    int hoff = tool_arg_ll(args, "offset", &offv);
    int hu = tool_arg_ll(args, "until", &until);
    int hl = tool_arg_ll(args, "limit", &limit);
    int hsc = tool_arg_ll(args, "snippet_chars", &snippet);
    int rc = -1;
    if (hs == -1 || (hs == 0 && since < 0)) {
        *out = strdup("ERROR: session_search \"since\" must be a non-negative "
                      "integer Unix timestamp.");
        goto done;
    }
    if (hu == -1 || (hu == 0 && until < 0)) {
        *out = strdup("ERROR: session_search \"until\" must be a non-negative "
                      "integer Unix timestamp.");
        goto done;
    }
    if (hl == -1 || (hl == 0 && (limit < 1 || limit > SESSION_SEARCH_MAX_LIMIT))) {
        *out = strdup("ERROR: session_search \"limit\" must be between 1 and "
                      "100.");
        goto done;
    }
    if (hoff == -1 || (hoff == 0 && (offv < 0 || offv > INT_MAX))) {
        *out = strdup("ERROR: session_search \"offset\" must be a "
                      "non-negative integer.");
        goto done;
    }
    if (hsc == -1 || (hsc == 0 && (snippet < 20 || snippet > 500))) {
        *out = strdup("ERROR: session_search \"snippet_chars\" must be "
                      "between 20 and 500.");
        goto done;
    }

    char *current = journal_path_dup();
    SessionSearchQuery q;
    memset(&q, 0, sizeof q);
    q.query = query ? query : "";
    q.session = session;
    q.role = role;
    q.person = person;
    q.tool = tool;
    q.scope = scope;
    q.current = current;
    q.since = hs == 0 ? since : 0;
    q.until = hu == 0 ? until : 0;
    q.limit = hl == 0 ? (int)limit : SESSION_SEARCH_DEFAULT_LIMIT;
    q.offset = hoff == 0 ? (int)offv : 0;
    q.snippet_chars = hsc == 0 ? (int)snippet : 160;

    char *err = NULL;
    SessionSearchHit *hits = NULL;
    int nhits = 0;
    if (session_search_run(&q, &hits, &nhits, &err) != 0) {
        *out = err ? err : strdup("ERROR: session_search failed.");
        free(err);
        free(current);
        goto done;
    }
    free(current);
    if (nhits == 0) {
        *out = strdup("(no matching session records)");
        session_search_hits_free(hits, nhits);
        rc = *out ? 0 : -1;
        goto done;
    }

    KlBuf b = {0};
    int bad = 0;
    for (int i = 0; i < nhits; i++) {
        char tb[40];
        session_fmt_time(hits[i].ts, tb, sizeof tb);
        if (i > 0) bad |= kl_buf_c(&b, '\n');
        bad |= kl_buf_addf(&b,
                           "%d. session=%s record=%d role=%s",
                           q.offset + i + 1,
                           hits[i].session_id ? hits[i].session_id : "",
                           hits[i].record,
                           hits[i].role ? hits[i].role : "");
        if (hits[i].person && hits[i].person[0])
            bad |= kl_buf_addf(&b, " person=%s", hits[i].person);
        if (hits[i].tool && hits[i].tool[0])
            bad |= kl_buf_addf(&b, " tool=%s", hits[i].tool);
        bad |= kl_buf_addf(&b, " time=%s ts=%lld score=%.3f\n   %s\n",
                           tb, hits[i].ts, hits[i].score,
                           hits[i].snippet ? hits[i].snippet : "");
    }
    session_search_hits_free(hits, nhits);
    if (bad) {
        kl_buf_free(&b);
        *out = strdup("ERROR: out of memory.");
        goto done;
    }
    *out = b.p ? b.p : strdup("");
    rc = *out ? 0 : -1;

done:
    free(query);
    free(scope);
    free(session);
    free(role);
    free(person);
    free(tool);
    return rc;
}

static int tool_session_read(const char *args, char **out) {
    char *session = tool_arg_trimmed_dup(args, "session");
    if (session && !*session) { free(session); session = NULL; }

    long long record = -1, offset = 0, limit = 20;
    int hr = tool_arg_ll(args, "record", &record);
    int ho = tool_arg_ll(args, "offset", &offset);
    int hl = tool_arg_ll(args, "limit", &limit);
    int rc = -1;
    if (hr == -1 || (hr == 0 && (record < 0 || record > INT_MAX))) {
        *out = strdup("ERROR: session_read \"record\" must be a non-negative "
                      "integer record number.");
        goto done;
    }
    if (ho == -1 || (ho == 0 && (offset < 0 || offset > INT_MAX))) {
        *out = strdup("ERROR: session_read \"offset\" must be a non-negative "
                      "integer.");
        goto done;
    }
    if (hl == -1 || (hl == 0 && (limit < 1 || limit > SESSION_READ_MAX_LIMIT))) {
        *out = strdup("ERROR: session_read \"limit\" must be between 1 and "
                      "100.");
        goto done;
    }

    char *current = journal_path_dup();
    char *err = NULL;
    SessionRecord *recs = NULL;
    int n = 0, total = 0;
    int want_record = hr == 0 ? (int)record : -1;
    int want_offset = ho == 0 ? (int)offset : 0;
    int want_limit = hl == 0 ? (int)limit : SESSION_READ_DEFAULT_LIMIT;
    if (session_read_records(session, current, NULL, want_record,
                             want_offset, want_limit, &recs, &n, &total,
                             &err) != 0) {
        *out = err ? err : strdup("ERROR: session_read failed.");
        free(err);
        free(current);
        goto done;
    }
    free(current);
    if (n == 0) {
        if (want_record >= 0)
            *out = kl_asprintf("No record %d; session has %d records.",
                               want_record, total);
        else
            *out = kl_asprintf("No records in that range; session has %d "
                               "records.", total);
        session_read_records_free(recs, n);
        rc = *out ? 0 : -1;
        goto done;
    }

    KlBuf b = {0};
    int bad = kl_buf_addf(&b, "session=%s records=%d total=%d\n",
                          session ? session : "current", n, total);
    for (int i = 0; i < n && !bad; i++) {
        char tb[40];
        session_fmt_time(recs[i].ts, tb, sizeof tb);
        bad |= kl_buf_addf(&b, "\n--- record=%d role=%s",
                           recs[i].record,
                           recs[i].role ? recs[i].role : "");
        if (recs[i].person && recs[i].person[0])
            bad |= kl_buf_addf(&b, " person=%s", recs[i].person);
        if (recs[i].tool && recs[i].tool[0])
            bad |= kl_buf_addf(&b, " tool=%s", recs[i].tool);
        bad |= kl_buf_addf(&b, " time=%s ts=%lld ---\n%s\n",
                           tb, recs[i].ts,
                           recs[i].text ? recs[i].text : "");
    }
    session_read_records_free(recs, n);
    if (bad) {
        kl_buf_free(&b);
        *out = strdup("ERROR: out of memory.");
        goto done;
    }
    *out = b.p ? b.p : strdup("");
    rc = *out ? 0 : -1;

done:
    free(session);
    return rc;
}

static int tool_graph_query(const char *args, char **out) {
    char *query = agent_arg_dup(args, "query");
    char *type = tool_arg_trimmed_dup(args, "type");
    char *entity = tool_arg_trimmed_dup(args, "entity");
    char *rel = tool_arg_trimmed_dup(args, "rel");
    long long limit = 20;
    int hl = tool_arg_ll(args, "limit", &limit);
    if (hl == -1 || (hl == 0 && (limit < 1 || limit > 100))) {
        free(query); free(type); free(entity); free(rel);
        *out = strdup("ERROR: graph_query \"limit\" must be between 1 and 100.");
        return -1;
    }
    char *err = NULL;
    int rc = agent_graph_query(query, type, entity, rel,
                               hl == 0 ? (int)limit : 0, out, &err);
    free(query); free(type); free(entity); free(rel);
    if (rc != 0) {
        *out = err ? err : strdup("ERROR: graph_query failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_graph_link(const char *args, char **out) {
    char *action = tool_arg_trimmed_dup(args, "action");
    char *rel = tool_arg_trimmed_dup(args, "rel");
    char *from = tool_arg_trimmed_dup(args, "from");
    char *to = tool_arg_trimmed_dup(args, "to");
    char *err = NULL;
    int rc = -1;
    if (action && !strcmp(action, "forget")) {
        char *entity = tool_arg_trimmed_dup(args, "entity");
        rc = agent_graph_forget(entity, from, to, rel, out, &err);
        free(entity);
    } else {
        char *from_type = tool_arg_trimmed_dup(args, "from_type");
        char *to_type = tool_arg_trimmed_dup(args, "to_type");
        char *source = tool_arg_trimmed_dup(args, "source");
        char *note = tool_arg_trimmed_dup(args, "note");
        char *conf_s = agent_arg_dup(args, "confidence");
        double conf = 1.0;
        if (conf_s && *conf_s) {
            char *end = NULL;
            double v = strtod(conf_s, &end);
            if (end != conf_s && (!end || !*end) && v >= 0.0 && v <= 1.0)
                conf = v;
        }
        rc = agent_graph_link(from, to, rel, from_type, to_type,
                              source && *source ? source : "user", conf,
                              note, out, &err);
        free(from_type); free(to_type); free(source); free(note); free(conf_s);
    }
    free(action); free(rel); free(from); free(to);
    if (rc != 0) {
        *out = err ? err : strdup("ERROR: graph_link failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_schedule_add(const char *args, char **out) {
    char *message = agent_arg_dup(args, "message");
    char *title = agent_arg_dup(args, "title");
    char *cron = tool_arg_trimmed_dup(args, "cron");
    char *watch = tool_arg_trimmed_dup(args, "watch");
    char *web = tool_arg_trimmed_dup(args, "web");
    char *event = tool_arg_trimmed_dup(args, "event");
    char *speaker_arg = tool_arg_trimmed_dup(args, "speaker");
    char speaker_buf[VP_NAME_MAX];
    const char *speaker = NULL;
    if (speaker_arg) {
        if (*speaker_arg && strcasecmp(speaker_arg, "all") &&
            strcasecmp(speaker_arg, "everyone") &&
            strcasecmp(speaker_arg, "general") && strcmp(speaker_arg, "*"))
            speaker = speaker_arg;
    } else {
        const char *active = agent_tools_active_speaker();
        if (active && *active) {
            snprintf(speaker_buf, sizeof speaker_buf, "%s", active);
            speaker = speaker_buf;
        }
    }
    char *err = NULL;
    int rc = -1;
    if (!message || !*message) {
        *out = strdup("ERROR: schedule_add needs a non-empty \"message\".");
        goto done;
    }
    long long in = 0, at = 0, every = 0;
    int hin = tool_arg_ll(args, "in", &in);
    int hat = tool_arg_ll(args, "at", &at);
    int hev = tool_arg_ll(args, "every", &every);
    if (hin < 0 || hat < 0 || hev < 0) {
        *out = strdup("ERROR: schedule_add \"in\", \"at\" and \"every\" "
                      "must be integers.");
        goto done;
    }
    if (event) {
        if (!*event) {
            *out = strdup("ERROR: schedule_add \"event\" must be a non-empty "
                          "event source.");
            goto done;
        }
        if (watch || web || cron || hin == 0 || hat == 0 || hev == 0) {
            *out = strdup("ERROR: schedule_add \"event\" cannot be combined "
                          "with \"in\", \"at\", \"every\", \"cron\", "
                          "\"watch\" or \"web\".");
            goto done;
        }
        long long now = (long long)time(NULL);
        rc = agent_schedule_add_event_speaker(title, message, event, speaker,
                                              now, NULL, 0, out, &err);
        goto finish;
    }
    if (watch) {
        if (web) {
            *out = strdup("ERROR: schedule_add \"watch\" cannot be combined "
                          "with \"web\".");
            goto done;
        }
        if (hin == 0 || hat == 0 || hev == 0 || cron) {
            *out = strdup("ERROR: schedule_add \"watch\" cannot be combined "
                          "with \"in\", \"at\", \"every\" or \"cron\".");
            goto done;
        }
        long long now = (long long)time(NULL);
        rc = agent_schedule_add_watch_speaker(title, message, watch, speaker,
                                              now, NULL, 0, out, &err);
        goto finish;
    }
    if (web) {
        if (hin == 0 || hat == 0 || hev == 0 || cron) {
            *out = strdup("ERROR: schedule_add \"web\" cannot be combined "
                          "with \"in\", \"at\", \"every\" or \"cron\".");
            goto done;
        }
        long long now = (long long)time(NULL);
        rc = agent_schedule_add_web_speaker(title, message, web, speaker, now,
                                            NULL, 0, out, &err);
        goto finish;
    }
    if (cron && *cron) {
        if (hin == 0 || hat == 0 || hev == 0) {
            *out = strdup("ERROR: schedule_add \"cron\" cannot be combined "
                          "with \"in\", \"at\" or \"every\".");
            goto done;
        }
        long long now = (long long)time(NULL);
        rc = agent_schedule_add_cron_speaker(title, message, cron, speaker,
                                             now, NULL, 0, out, &err);
        goto finish;
    }
    if (cron) {
        *out = strdup("ERROR: schedule_add \"cron\" must be a non-empty "
                      "cron expression.");
        goto done;
    }
    if (hin == 1 && hat == 1) {
        *out = strdup("ERROR: schedule_add needs \"in\" (seconds from now) "
                      "or \"at\" (Unix timestamp), or \"cron\" (cron "
                      "expression).");
        goto done;
    }
    if (hin == 0 && hat == 0) {
        *out = strdup("ERROR: schedule_add needs either \"in\" or \"at\", "
                      "not both.");
        goto done;
    }
    if (hin == 0 && in < 0) {
        *out = strdup("ERROR: schedule_add \"in\" must be non-negative.");
        goto done;
    }
    if (hat == 0 && at <= 0) {
        *out = strdup("ERROR: schedule_add \"at\" must be a positive Unix "
                      "timestamp.");
        goto done;
    }
    if (hev == 1) every = 0;
    long long now = (long long)time(NULL);
    long long due = at;
    if (hin == 0) {
        if (in > LLONG_MAX - now) {
            *out = strdup("ERROR: schedule_add \"in\" is too large.");
            goto done;
        }
        due = now + in;
    }
    rc = agent_schedule_add_speaker(title, message, speaker, due, every, now,
                                    NULL, 0, out, &err);
finish:
    if (rc != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: schedule_add failed.");
        rc = -1;
    } else {
        free(err);
        rc = 0;
    }
done:
    free(message);
    free(title);
    free(cron);
    free(watch);
    free(web);
    free(event);
    free(speaker_arg);
    return rc;
}

static int tool_schedule_list(const char *args, char **out) {
    long long limit = 0;
    int hl = tool_arg_ll(args, "limit", &limit);
    int hist = tool_arg_bool(args, "history", 0);
    if (hl == -1 || (hl == 0 && (limit < 1 || limit > 100))) {
        *out = strdup("ERROR: schedule_list limit must be an integer between "
                      "1 and 100.");
        return -1;
    }
    int n = hl == 1 ? 20 : (int)limit;
    char *err = NULL;
    if (agent_schedule_list((long long)time(NULL), n, hist, 0, out, &err) != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: schedule_list failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_schedule_cancel(const char *args, char **out) {
    long long id = 0;
    int hid = tool_arg_ll(args, "id", &id);
    if (hid != 0) {
        *out = strdup(hid == 1 ? "ERROR: schedule_cancel needs an \"id\"."
                               : "ERROR: schedule_cancel \"id\" must be an "
                                 "integer.");
        return -1;
    }
    char *err = NULL;
    if (agent_schedule_cancel(id, 0, out, &err) != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: schedule_cancel failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_queue_policy(const char *args, char ***out, int *n_out,
                             char **err) {
    *out = NULL;
    *n_out = 0;
    *err = NULL;
    if (!find_key(args, "policy")) return 0;
    char *raw = tool_arg_raw(args, "policy");
    if (!raw) {
        *err = strdup("ERROR: queue_add \"policy\" must be a JSON array of "
                      "strings.");
        return -1;
    }
    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '[') {
        free(raw);
        *err = strdup("ERROR: queue_add \"policy\" must be a JSON array of "
                      "strings.");
        return -1;
    }
    KlJsonCur cur = { raw, raw + strlen(raw) };
    char **v = NULL;
    int n = 0, bad = 0;
    for (;;) {
        KlJsonCur el;
        int r = kl_json_arr_next(&cur, &el);
        if (r == 0) break;
        if (r < 0) { bad = 1; break; }
        kl_json_ws(&el);
        if (el.p >= el.e || *el.p != '"') { bad = 1; break; }
        char *s = kl_json_str(&el);
        if (!s) { bad = 1; break; }
        kl_json_ws(&el);
        if (el.p != el.e || n >= AGENT_QUEUE_MAX_POLICY) {
            free(s);
            bad = 1;
            break;
        }
        char **nv = realloc(v, sizeof *nv * (size_t)(n + 1));
        if (!nv) {
            free(s);
            bad = 1;
            break;
        }
        v = nv;
        v[n++] = s;
    }
    free(raw);
    if (bad) {
        for (int i = 0; i < n; i++) free(v[i]);
        free(v);
        *err = strdup("ERROR: queue_add \"policy\" must be an array of at "
                      "most 32 string rules.");
        return -1;
    }
    *out = v;
    *n_out = n;
    return 0;
}

static int tool_queue_add(const char *args, char **out) {
    char *prompt = agent_arg_dup(args, "prompt");
    if (!prompt || !*prompt) {
        free(prompt);
        *out = strdup("ERROR: queue_add needs a non-empty \"prompt\".");
        return -1;
    }
    char *mode = tool_arg_trimmed_dup(args, "mode");
    if (!mode || !*mode) {
        free(mode);
        mode = strdup("agent");
        if (!mode) {
            free(prompt);
            *out = strdup("ERROR: out of memory.");
            return -1;
        }
    }
    long long max_steps = AGENT_QUEUE_DEFAULT_STEPS, attempts = 3;
    long long timeout = 300, in = 0, at = 0, ctx = 0, npred = 0;
    int hsteps = tool_arg_ll(args, "max_steps", &max_steps);
    int hatt = tool_arg_ll(args, "attempts", &attempts);
    int hto = tool_arg_ll(args, "timeout", &timeout);
    int hin = tool_arg_ll(args, "in", &in);
    int hat = tool_arg_ll(args, "at", &at);
    int hctx = tool_arg_ll(args, "ctx", &ctx);
    int hnp = tool_arg_ll(args, "npred", &npred);
    char *model = agent_arg_dup(args, "model");
    if (model && !*model) {
        free(model);
        model = NULL;
    }
    char *task_id = tool_arg_trimmed_dup(args, "task_id");
    if (task_id && !*task_id) {
        free(task_id);
        task_id = NULL;
    }
    char *parent_session = tool_arg_trimmed_dup(args, "parent_session");
    if (parent_session && !*parent_session) {
        free(parent_session);
        parent_session = NULL;
    }
    if (!parent_session) parent_session = journal_path_dup();
    if (parent_session && !*parent_session) {
        free(parent_session);
        parent_session = NULL;
    }
    int allow_tools = tool_arg_bool(args, "allow_tools", 0);
    int auto_approve = tool_arg_bool(args, "auto", 0);
    char **policy = NULL;
    int npolicy = 0;
    char *err = NULL;
    int rc = -1;
    if (hsteps == -1 || (hsteps == 0 &&
                         (max_steps < 1 ||
                          max_steps > AGENT_QUEUE_MAX_STEPS))) {
        *out = kl_asprintf("ERROR: queue_add \"max_steps\" must be between 1 "
                           "and %d.", AGENT_QUEUE_MAX_STEPS);
        goto done;
    }
    if (hatt == -1 || (hatt == 0 &&
                       (attempts < 1 || attempts > AGENT_QUEUE_MAX_ATTEMPTS))) {
        *out = kl_asprintf("ERROR: queue_add \"attempts\" must be between 1 "
                           "and %d.", AGENT_QUEUE_MAX_ATTEMPTS);
        goto done;
    }
    if (hto == -1 || (hto == 0 &&
                      (timeout < 1 || timeout > AGENT_QUEUE_MAX_TIMEOUT))) {
        *out = kl_asprintf("ERROR: queue_add \"timeout\" must be between 1 "
                           "and %lld seconds.", AGENT_QUEUE_MAX_TIMEOUT);
        goto done;
    }
    if (hin == -1 || (hin == 0 && in < 0)) {
        *out = strdup("ERROR: queue_add \"in\" must be a non-negative "
                      "integer.");
        goto done;
    }
    if (hat == -1 || (hat == 0 && at <= 0)) {
        *out = strdup("ERROR: queue_add \"at\" must be a positive Unix "
                      "timestamp.");
        goto done;
    }
    if (hin == 0 && hat == 0) {
        *out = strdup("ERROR: queue_add needs either \"in\" or \"at\", not "
                      "both.");
        goto done;
    }
    if (hctx == -1 || (hctx == 0 &&
                       (ctx < 0 || ctx > AGENT_QUEUE_MAX_TOKEN_LIMIT))) {
        *out = kl_asprintf("ERROR: queue_add \"ctx\" must be between 0 and "
                           "%d.", AGENT_QUEUE_MAX_TOKEN_LIMIT);
        goto done;
    }
    if (hnp == -1 || (hnp == 0 &&
                      (npred < 0 || npred > AGENT_QUEUE_MAX_TOKEN_LIMIT))) {
        *out = kl_asprintf("ERROR: queue_add \"npred\" must be between 0 and "
                           "%d.", AGENT_QUEUE_MAX_TOKEN_LIMIT);
        goto done;
    }
    if (tool_queue_policy(args, &policy, &npolicy, &err) != 0) {
        *out = err ? err : strdup("ERROR: queue_add \"policy\" is invalid.");
        err = NULL;
        goto done;
    }
    long long now = (long long)time(NULL);
    long long due = now;
    if (hin == 0) {
        if (in > LLONG_MAX - now) {
            *out = strdup("ERROR: queue_add \"in\" is too large.");
            goto done;
        }
        due = now + in;
    }
    if (hat == 0) due = at;
    AgentQueueAgentSpec spec;
    memset(&spec, 0, sizeof spec);
    spec.prompt = prompt;
    spec.mode = mode;
    spec.max_steps = (int)max_steps;
    spec.policy = (const char *const *)policy;
    spec.npolicy = npolicy;
    spec.allow_tools = allow_tools;
    spec.auto_approve = auto_approve;
    spec.model = model;
    spec.ctx = (int)ctx;
    spec.npred = (int)npred;
    spec.task_id = task_id;
    spec.parent_session = parent_session;
    if (agent_queue_add_agent(&spec, due, (int)attempts, timeout, now, NULL,
                              0, out, &err) != 0) {
        if (err) {
            free(*out);
            *out = err;
            err = NULL;
        } else if (!*out) {
            *out = strdup("ERROR: queue_add failed.");
        }
        goto done;
    }
    free(err);
    err = NULL;
    rc = 0;
done:
    free(err);
    free(prompt);
    free(mode);
    free(model);
    free(task_id);
    free(parent_session);
    for (int i = 0; i < npolicy; i++) free(policy[i]);
    free(policy);
    if (rc != 0 && !*out) *out = strdup("ERROR: queue_add failed.");
    return rc;
}

static int tool_queue_list(const char *args, char **out) {
    long long limit = 20;
    int hl = tool_arg_ll(args, "limit", &limit);
    if (hl == -1 || (hl == 0 && (limit < 1 || limit > 500))) {
        *out = strdup("ERROR: queue_list \"limit\" must be an integer between "
                      "1 and 500.");
        return -1;
    }
    if (hl == 1) limit = 20;
    char *status = tool_arg_trimmed_dup(args, "status");
    if (status && !*status) {
        free(status);
        status = NULL;
    }
    char *err = NULL;
    if (agent_queue_list((int)limit, status, (long long)time(NULL), 0, out,
                         &err) != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: queue_list failed.");
        free(status);
        return -1;
    }
    free(err);
    free(status);
    return 0;
}

static int tool_queue_cancel(const char *args, char **out) {
    long long id = 0;
    int hid = tool_arg_ll(args, "id", &id);
    if (hid != 0) {
        *out = strdup(hid == 1 ? "ERROR: queue_cancel needs an \"id\"."
                               : "ERROR: queue_cancel \"id\" must be an "
                                 "integer.");
        return -1;
    }
    if (id < 1) {
        *out = strdup("ERROR: queue_cancel \"id\" must be a positive "
                      "integer.");
        return -1;
    }
    char *err = NULL;
    if (agent_queue_cancel(id, 0, out, &err) != 0) {
        if (err) *out = err;
        else if (!*out) *out = strdup("ERROR: queue_cancel failed.");
        return -1;
    }
    free(err);
    return 0;
}

// ---- run_subagent ----------------------------------------------------------

// Named subagent templates (role -> mode, prompt and explicit tool allowlist).
// They mirror GigaAgent's idea of subagents as registered tools with their own
// context and report, without its graph runtime: each run is a headless child
// `chat` session with its own journal; the parent gets only the compact result
// envelope and can search/read the child journal if it needs details.
typedef struct {
    const char *name;
    const char *mode;
    const char *instruction;
    const char *const *allow;
    int nallow;
    int deny_all;          // start with `* * deny`, then allow the listed tools
    int run_command_ask;   // allow run_command to ask (allowed with allow_tools)
} SubagentRole;

static const char *const subagent_research_tools[] = {
    "read_file", "list_dir", "find_files", "search_text", "table_query", "view_image",
    "fetch_url", "web_search", "read_page", "memory_recall",
    "memory_extract", "session_search", "session_read", "graph_query",
    "list_devices", "calculate", "system_info", "check_command", "list_processes",
    "list_windows", "active_window", "change_log", "schedule_list",
    "queue_list",
};
static const char *const subagent_files_tools[] = {
    "read_file", "list_dir", "find_files", "search_text", "table_query", "view_image",
    "write_file", "edit_file", "undo_edit", "write_doc", "write_report",
    "fetch_url", "web_search", "read_page", "memory_recall", "memory_save",
    "session_search", "session_read", "graph_query", "change_log", "calculate",
    "system_info", "check_command",
};
static const char *const subagent_camera_tools[] = {
    "view_camera", "view_image", "list_devices", "read_file", "list_dir",
    "find_files", "search_text", "table_query", "memory_recall", "session_search",
    "session_read", "graph_query", "calculate", "system_info",
};
static const char *const subagent_devices_tools[] = {
    "list_devices", "view_camera", "view_image", "listen_mic", "speak",
    "read_file", "list_dir", "find_files", "search_text", "table_query", "memory_recall",
    "memory_save", "session_search", "session_read", "graph_query",
    "schedule_list", "calculate", "system_info",
};

static const SubagentRole g_subagent_roles[] = {
    { "research", "plan",
      "Ты субагент-исследователь. Собери факты по задаче (файлы, журналы, веб), проверь источники. В финальном ответе дай только краткий отчёт: выводы, ключевые факты, источники/пути. Не пересказывай процесс.",
      subagent_research_tools,
      (int)(sizeof subagent_research_tools / sizeof subagent_research_tools[0]),
      1, 0 },
    { "files", "agent",
      "Ты субагент по файлам и коду. Выполни задачу в рабочем каталоге, правь файлы аккуратно и обратимо. В финальном ответе дай только краткий отчёт: что найдено/изменено (пути), проверки, что осталось.",
      subagent_files_tools,
      (int)(sizeof subagent_files_tools / sizeof subagent_files_tools[0]),
      1, 1 },
    { "camera", "agent",
      "Ты субагент по камерам. Используй view_camera/view_image только по alias из реестра устройств, опиши увиденное. В финальном ответе дай только краткий отчёт: что видно, уверенность, что осталось непонятно.",
      subagent_camera_tools,
      (int)(sizeof subagent_camera_tools / sizeof subagent_camera_tools[0]),
      1, 0 },
    { "devices", "agent",
      "Ты субагент по устройствам умного дома. Работай только с alias из list_devices; на критические действия отвечай, что нужно подтверждение владельца. В финальном ответе дай только краткий отчёт.",
      subagent_devices_tools,
      (int)(sizeof subagent_devices_tools / sizeof subagent_devices_tools[0]),
      1, 0 },
    { "general", "agent",
      "Ты субагент-исполнитель. Выполни задачу доступными инструментами и верни только краткий отчёт: результат, пути/источники, следующие шаги.",
      NULL, 0, 0, 0 },
};

static const SubagentRole *subagent_role_find(const char *name) {
    if (!name || !*name) return &g_subagent_roles[0];
    for (size_t i = 0; i < sizeof g_subagent_roles / sizeof g_subagent_roles[0]; i++)
        if (!strcmp(g_subagent_roles[i].name, name)) return &g_subagent_roles[i];
    return NULL;
}

static int subagent_policy_build(const SubagentRole *r, char ***out,
                                 int *n_out, char **err) {
    *out = NULL;
    *n_out = 0;
    *err = NULL;
    char *pol[AGENT_QUEUE_MAX_POLICY];
    int n = 0;
#define SUBAGENT_POL_ADD(fmt, ...)                                          \
    do {                                                                    \
        if (n >= AGENT_QUEUE_MAX_POLICY) goto too_many;                     \
        pol[n] = kl_asprintf(fmt, __VA_ARGS__);                             \
        if (!pol[n]) goto oom;                                              \
        n++;                                                                \
    } while (0)
    if (r->deny_all) SUBAGENT_POL_ADD("%s", "* * deny");
    for (int i = 0; i < r->nallow; i++)
        SUBAGENT_POL_ADD("%s * allow", r->allow[i]);
    if (r->run_command_ask) SUBAGENT_POL_ADD("%s", "run_command * ask");
    // A subagent never spawns or queues another agent (depth is also guarded
    // with KEPLER_SUBAGENT_DEPTH in the child environment).
    SUBAGENT_POL_ADD("%s", "run_subagent * deny");
    SUBAGENT_POL_ADD("%s", "queue_add * deny");
    SUBAGENT_POL_ADD("%s", "queue_cancel * deny");
#undef SUBAGENT_POL_ADD
    char **v = calloc((size_t)n + 1, sizeof *v);
    if (!v) goto oom;
    for (int i = 0; i < n; i++) v[i] = pol[i];
    *out = v;
    *n_out = n;
    return 0;
too_many:
    *err = strdup("ERROR: run_subagent role policy is too large.");
    goto fail;
oom:
    *err = strdup("ERROR: out of memory.");
fail:
    for (int i = 0; i < n; i++) free(pol[i]);
    return -1;
}

static int tool_run_subagent(const char *args, char **out) {
    char *prompt = agent_arg_dup(args, "prompt");
    if (!prompt || !*prompt) {
        free(prompt);
        *out = strdup("ERROR: run_subagent needs a non-empty \"prompt\".");
        return -1;
    }
    const char *depth_s = getenv("KEPLER_SUBAGENT_DEPTH");
    int depth = depth_s && *depth_s ? atoi(depth_s) : 0;
    if (depth < 0) depth = 0;
    const char *maxd_s = getenv("KEPLER_SUBAGENT_MAX_DEPTH");
    int max_depth = maxd_s && *maxd_s ? atoi(maxd_s) : 1;
    if (max_depth < 1) max_depth = 1;
    if (depth >= max_depth) {
        free(prompt);
        *out = kl_asprintf("ERROR: run_subagent: nested subagents are disabled "
                           "(depth %d, limit %d; KEPLER_SUBAGENT_MAX_DEPTH).",
                           depth, max_depth);
        return -1;
    }
    char *role_name = tool_arg_trimmed_dup(args, "role");
    if (!role_name || !*role_name) {
        free(role_name);
        role_name = strdup("research");
    }
    const SubagentRole *role = subagent_role_find(role_name);
    if (!role) {
        *out = kl_asprintf("ERROR: run_subagent unknown role \"%s\"; "
                           "available: research, files, camera, devices, "
                           "general.", role_name);
        free(role_name);
        free(prompt);
        return -1;
    }
    long long max_steps = AGENT_QUEUE_DEFAULT_STEPS, timeout = 180;
    long long ctx = 0, npred = 0;
    int hs = tool_arg_ll(args, "max_steps", &max_steps);
    int ht = tool_arg_ll(args, "timeout", &timeout);
    int hc = tool_arg_ll(args, "ctx", &ctx);
    int hn = tool_arg_ll(args, "npred", &npred);
    char *model = agent_arg_dup(args, "model");
    if (model && !*model) {
        free(model);
        model = NULL;
    }
    int allow_tools = tool_arg_bool(args, "allow_tools", 0);
    int rc = -1;
    char **policy = NULL;
    int npolicy = 0;
    char *pol_err = NULL, *full = NULL, *err = NULL;
    if (hs == -1 || (hs == 0 && (max_steps < 1 ||
                                 max_steps > AGENT_QUEUE_MAX_STEPS))) {
        *out = kl_asprintf("ERROR: run_subagent \"max_steps\" must be between "
                           "1 and %d.", AGENT_QUEUE_MAX_STEPS);
        goto done;
    }
    if (ht == -1 || (ht == 0 && (timeout < 1 ||
                                 timeout > AGENT_QUEUE_MAX_TIMEOUT))) {
        *out = kl_asprintf("ERROR: run_subagent \"timeout\" must be between 1 "
                           "and %lld seconds.", AGENT_QUEUE_MAX_TIMEOUT);
        goto done;
    }
    if (hc == -1 || (hc == 0 && (ctx < 0 ||
                                 ctx > AGENT_QUEUE_MAX_TOKEN_LIMIT))) {
        *out = kl_asprintf("ERROR: run_subagent \"ctx\" must be between 0 and "
                           "%d.", AGENT_QUEUE_MAX_TOKEN_LIMIT);
        goto done;
    }
    if (hn == -1 || (hn == 0 && (npred < 0 ||
                                 npred > AGENT_QUEUE_MAX_TOKEN_LIMIT))) {
        *out = kl_asprintf("ERROR: run_subagent \"npred\" must be between 0 "
                           "and %d.", AGENT_QUEUE_MAX_TOKEN_LIMIT);
        goto done;
    }
    size_t plen = strlen(prompt);
    size_t need = strlen(role->instruction) + plen + 32;
    full = malloc(need);
    if (!full) {
        *out = strdup("ERROR: out of memory.");
        goto done;
    }
    snprintf(full, need, "%s\n\nЗадача:\n%s", role->instruction, prompt);
    if (strlen(full) >= AGENT_QUEUE_MAX_PROMPT) {
        *out = kl_asprintf("ERROR: run_subagent prompt is too long (max %d "
                           "bytes including the role instruction).",
                           AGENT_QUEUE_MAX_PROMPT - 1);
        goto done;
    }
    if (subagent_policy_build(role, &policy, &npolicy, &pol_err) != 0) {
        *out = pol_err ? pol_err : strdup("ERROR: run_subagent policy failed.");
        pol_err = NULL;
        goto done;
    }
    char *parent = journal_path_dup();
    if (parent && !*parent) {
        free(parent);
        parent = NULL;
    }
    AgentQueueAgentSpec spec;
    memset(&spec, 0, sizeof spec);
    spec.prompt = full;
    spec.mode = role->mode;
    spec.max_steps = (int)max_steps;
    spec.policy = (const char *const *)policy;
    spec.npolicy = npolicy;
    spec.allow_tools = allow_tools;
    spec.auto_approve = 0;
    spec.model = model;
    spec.ctx = (int)ctx;
    spec.npred = (int)npred;
    spec.parent_session = parent;
    long long id = 0;
    char *res = NULL;
    if (agent_queue_run_subagent(&spec, timeout, (long long)time(NULL),
                                 &id, &res, &err) != 0) {
        *out = err ? err : strdup("ERROR: run_subagent failed.");
        err = NULL;
    } else {
        *out = res;
        res = NULL;
        rc = 0;
    }
    free(parent);
done:
    free(err);
    free(pol_err);
    free(full);
    free(model);
    free(role_name);
    free(prompt);
    for (int i = 0; i < npolicy; i++) free(policy[i]);
    free(policy);
    if (rc != 0 && !*out) *out = strdup("ERROR: run_subagent failed.");
    return rc;
}

// ---- run_command -----------------------------------------------------------

#if !defined(_WIN32)
// Models frequently write `cd /home/user/My Pictures && ...` without quoting
// the path, and /bin/sh then splits it into separate arguments. Rewrite a
// bare `cd` argument when the whole unquoted path up to the next control
// operator is an existing directory containing whitespace.
static char *quote_cd_paths(const char *cmd) {
    if (!cmd || (!strchr(cmd, ' ') && !strchr(cmd, '\t'))) return NULL;
    size_t len = strlen(cmd), cap = len + 64, n = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    int changed = 0;
    size_t copied = 0, q = 0;
    while (q < len) {
        int at_start = (q == 0 || cmd[q - 1] == '\n' || cmd[q - 1] == ';' ||
                        cmd[q - 1] == '|' ||
                        (q >= 2 && cmd[q - 1] == '&' && cmd[q - 2] == '&'));
        if (at_start) {
            size_t cd = q;
            while (cd < len && (cmd[cd] == ' ' || cmd[cd] == '\t')) cd++;
            if (cd + 2 <= len && cmd[cd] == 'c' && cmd[cd + 1] == 'd' &&
                (cd + 2 == len || cmd[cd + 2] == ' ' || cmd[cd + 2] == '\t')) {
                size_t arg = cd + 2;
                while (arg < len && (cmd[arg] == ' ' || cmd[arg] == '\t')) arg++;
                if (arg < len && cmd[arg] != '\'' && cmd[arg] != '"' &&
                    cmd[arg] != '-' && cmd[arg] != '\n' && cmd[arg] != ';') {
                    size_t end = arg;
                    while (end < len && cmd[end] != '\n' && cmd[end] != ';' &&
                           cmd[end] != '|' &&
                           !(cmd[end] == '&' && end + 1 < len && cmd[end + 1] == '&'))
                        end++;
                    size_t trim = end;
                    while (trim > arg && (cmd[trim - 1] == ' ' || cmd[trim - 1] == '\t'))
                        trim--;
                    size_t pl = trim - arg;
                    if (pl > 0 && pl < 4096 &&
                        (memchr(cmd + arg, ' ', pl) || memchr(cmd + arg, '\t', pl))) {
                        char path[4096];
                        memcpy(path, cmd + arg, pl);
                        path[pl] = 0;
                        if (kl_file_directory(path)) {
                            while (n + (arg - copied) + pl + 8 >= cap) {
                                cap *= 2;
                                char *np = realloc(out, cap);
                                if (!np) { free(out); return NULL; }
                                out = np;
                            }
                            memcpy(out + n, cmd + copied, arg - copied);
                            n += arg - copied;
                            out[n++] = '\'';
                            memcpy(out + n, cmd + arg, pl);
                            n += pl;
                            out[n++] = '\'';
                            copied = trim;
                            q = trim;
                            changed = 1;
                            continue;
                        }
                    }
                }
            }
        }
        q++;
    }
    if (!changed) { free(out); return NULL; }
    while (n + (len - copied) + 1 >= cap) {
        cap *= 2;
        char *np = realloc(out, cap);
        if (!np) { free(out); return NULL; }
        out = np;
    }
    memcpy(out + n, cmd + copied, len - copied);
    n += len - copied;
    out[n] = 0;
    return out;
}
#endif

static int has_image_ext(const char *p) {
    const char *dot = strrchr(p, '.');
    if (!dot) return 0;
    return !strcasecmp(dot, ".png") || !strcasecmp(dot, ".jpg") ||
           !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".webp") ||
           !strcasecmp(dot, ".bmp") || !strcasecmp(dot, ".gif");
}

// A common small-model mistake is `echo hi > screenshot.png`, overwriting the
// picture the user just asked about. Refuse a shell redirection onto an
// existing image; write_file to a new path is the intended route.
static int refuse_image_overwrite(const char *cmd, char **out) {
    if (!cmd) return 0;
    for (const char *p = cmd; *p; p++) {
        if (*p != '>') continue;
        if (p > cmd && p[-1] == '>') continue;
        const char *q = p + 1;
        if (*q == '>') q++;
        while (*q == ' ' || *q == '\t') q++;
        if (*q == '&') continue;
        char raw[PATH_MAX];
        size_t n = 0;
        if (*q == '"' || *q == '\'') {
            char quote = *q++;
            while (*q && *q != quote && n + 1 < sizeof raw) raw[n++] = *q++;
        } else {
            while (*q && !strchr(" \t\r\n;|&<>", *q) && n + 1 < sizeof raw)
                raw[n++] = *q++;
        }
        raw[n] = 0;
        if (!raw[0]) continue;
        char path[PATH_MAX];
        if (agent_tool_expand_path(raw, path, sizeof path) != 0) continue;
        KlFileInfo st;
        if (kl_file_info(path, &st) == 0 && st.regular && has_image_ext(path)) {
            *out = kl_asprintf("ERROR: refusing to overwrite existing image %s with "
                             "shell redirection; use write_file with a new path "
                             "(for example a .txt file on the Desktop).", path);
            return -1;
        }
    }
    return 0;
}

static int tool_run_command(const char *args, char **out) {
    char *cmd = agent_arg_dup(args, "command");
    if (!cmd || !cmd[0]) {
        free(cmd);
        *out = strdup("ERROR: run_command needs a non-empty \"command\".");
        return -1;
    }
    if (refuse_image_overwrite(cmd, out)) { free(cmd); return -1; }
#if !defined(_WIN32)
    char *fixed = quote_cd_paths(cmd);
    if (fixed) { free(cmd); cmd = fixed; }
    char *shout = NULL;
    AgentShellInfo si;
    char perr[200] = "";
    int src = agent_shell_run(cmd, RUN_TIMEOUT_MS, RUN_MAX_BYTES,
                              agent_tools_interrupt_flag(), &shout, &si,
                              perr, sizeof perr);
    free(cmd);
    if (src != 0) {
        *out = shout ? shout : kl_asprintf("ERROR: %s",
                   perr[0] ? perr : "shell failed to start");
        if (!*out) *out = strdup("ERROR: shell failed to start");
        return -1;
    }
    KlBuf r = {0};
    kl_buf_s(&r, shout ? shout : "");
    free(shout);
    if (si.cancelled) {
        kl_buf_s(&r, "\n[interrupted: command killed; shell will restart]\n");
    } else if (si.timed_out) {
        kl_buf_s(&r, "\n[timeout: command killed; shell will restart]\n");
    } else if (si.shell_exited) {
        char tail[128];
        snprintf(tail, sizeof tail, "\n[exit: %d]\n", si.exit_code);
        kl_buf_s(&r, tail);
        kl_buf_s(&r, "[shell ended; a new shell starts on the next call]\n");
    } else {
        char tail[256];
        snprintf(tail, sizeof tail, "\n[exit: %d]\n", si.exit_code);
        kl_buf_s(&r, tail);
    }
    if (!si.cancelled && !si.timed_out) {
        char meta[512];
        snprintf(meta, sizeof meta, "[cwd: %s] [%lld ms] [out: %s]%s\n",
                 si.cwd[0] ? si.cwd : "?", si.duration_ms, si.output_hash,
                 si.truncated ? " [truncated]" : "");
        kl_buf_s(&r, meta);
    }
    int ok = !si.cancelled && !si.timed_out && !si.shell_exited &&
             si.exit_code == 0;
    if (!r.p) { *out = strdup("ERROR: out of memory"); return -1; }
    *out = r.p;
    return ok ? 0 : -1;
#else
    const char *sh_argv[] = { "cmd.exe", "/c", cmd, NULL };
    KlProcessSpec spec = { 0 };
    spec.argv = sh_argv;
    spec.timeout_ms = RUN_TIMEOUT_MS;
    spec.max_output = RUN_MAX_BYTES;
    spec.process_group = 1;
    spec.cancel = agent_tools_interrupt_flag();
    KlProcessResult res;
    char perr[160] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) {
        *out = kl_asprintf("ERROR: %s", perr[0] ? perr : "command failed to start");
        free(cmd);
        return -1;
    }
    free(cmd);
    Buf r = {0};
    kl_buf_s(&r, res.out ? res.out : "");
    if (res.cancelled) {
        kl_buf_s(&r, "\n[interrupted: command killed]\n");
    } else if (res.timed_out) {
        kl_buf_s(&r, "\n[timeout: command killed]\n");
    } else if (res.term_signal) {
        char tail[64];
        snprintf(tail, sizeof tail, "\n[exit: signal %d]\n",
                 res.term_signal);
        kl_buf_s(&r, tail);
    } else {
        char tail[64];
        snprintf(tail, sizeof tail, "\n[exit: %d]\n", res.exit_code);
        kl_buf_s(&r, tail);
    }
    int ok = !res.cancelled && !res.timed_out && !res.term_signal &&
             res.exit_code == 0;
    kl_process_result_free(&res);
    if (!r.p) { *out = strdup("ERROR: out of memory"); return -1; }
    *out = r.p;
    return ok ? 0 : -1;
#endif
}

static int tool_check_command(const char *args, char **out) {
    char *cmd = agent_arg_dup(args, "command");
    if (!cmd || !cmd[0]) {
        free(cmd);
        *out = strdup("ERROR: check_command needs a non-empty \"command\".");
        return -1;
    }
    int rc = agent_check_command(cmd, out);
    free(cmd);
    return rc;
}

// ---- view_image ------------------------------------------------------------

// Tools whose result is an image reference. The chat feed path turns the
// RT_IMG marker into CLIP embeddings the model can actually see.
static int tool_view_image(const char *args, char **out) {
    char raw[PATH_MAX], path[PATH_MAX];
    if (agent_arg_str(args, "path", raw, sizeof raw) || !raw[0]) {
        *out = strdup("ERROR: view_image needs a non-empty \"path\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    if (tool_sensitive_deny(path, out)) return -1;
    KlFileInfo st;
    if (kl_file_info(path, &st) != 0 || !st.regular) {
        int e = errno;
        *out = kl_asprintf("ERROR: cannot read image %s: %s", path, strerror(e));
        return -1;
    }
    if (st.size == 0) {
        *out = kl_asprintf("ERROR: image %s is empty.", path);
        return -1;
    }
    char sp[VP_NAME_MAX];
    snprintf(sp, sizeof sp, "%s", agent_tools_active_speaker());
    if (sp[0]) {
        char detail[PATH_MAX + 64];
        snprintf(detail, sizeof detail, "%s (%llu bytes)", path,
                 (unsigned long long)st.size);
        (void)agent_profile_note_media(sp, "image", detail);
    }
    *out = kl_asprintf("Image %s (%llu bytes):\n" RT_IMG_OPEN "%s" RT_IMG_CLOSE,
                     path, st.size, path);
    return 0;
}

// ---- desktop tools ---------------------------------------------------------

static int tool_active_window(char **out) {
    return agent_desktop_active_window(out);
}

static int tool_clipboard_read(char **out) {
    return agent_desktop_clipboard_read(out);
}

static int tool_clipboard_write(const char *args, char **out) {
    char *text = agent_arg_dup(args, "text");
    if (!text) {
        *out = strdup("ERROR: clipboard_write needs a \"text\" string.");
        return -1;
    }
    char *err = NULL;
    int rc = agent_desktop_clipboard_write(text, &err);
    size_t n = strlen(text);
    free(text);
    if (rc) {
        *out = err ? err : strdup("ERROR: clipboard write failed.");
        return -1;
    }
    free(err);
    *out = kl_asprintf("Copied %zu bytes to the clipboard.", n);
    return 0;
}

static int tool_type_text(const char *args, char **out) {
    char *text = agent_arg_dup(args, "text");
    if (!text || !*text) {
        free(text);
        *out = strdup("ERROR: type_text needs a non-empty \"text\" string.");
        return -1;
    }
    char *err = NULL;
    int rc = agent_desktop_type_text(text, &err);
    size_t n = strlen(text);
    free(text);
    if (rc) {
        *out = err ? err : strdup("ERROR: typing failed.");
        return -1;
    }
    free(err);
    *out = kl_asprintf("Typed %zu characters.", n);
    return 0;
}

static int tool_press_key(const char *args, char **out) {
    char key[96];
    if (agent_arg_str(args, "key", key, sizeof key) || !key[0]) {
        *out = strdup("ERROR: press_key needs a non-empty \"key\" string.");
        return -1;
    }
    char *err = NULL;
    int rc = agent_desktop_press_key(key, &err);
    if (rc) {
        *out = err ? err : strdup("ERROR: key press failed.");
        return -1;
    }
    free(err);
    *out = kl_asprintf("Pressed %s.", key);
    return 0;
}

static int tool_open(const char *args, char **out) {
    char raw[PATH_MAX], target[PATH_MAX];
    if (agent_arg_str(args, "target", raw, sizeof raw) || !raw[0]) {
        *out = strdup("ERROR: open needs a non-empty \"target\" string.");
        return -1;
    }
    if (strstr(raw, "://") || !strncmp(raw, "mailto:", 7)) {
        if (snprintf(target, sizeof target, "%s", raw) >= (int)sizeof target) {
            *out = strdup("ERROR: open target is too long.");
            return -1;
        }
    } else if (agent_tool_expand_path(raw, target, sizeof target) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    char *err = NULL;
    int rc = agent_desktop_open(target, &err);
    if (rc) {
        *out = err ? err : strdup("ERROR: could not open the target.");
        return -1;
    }
    free(err);
    *out = kl_asprintf("Opened %s.", target);
    return 0;
}

static int tool_volume(const char *args, char **out) {
    char action[32] = "get";
    if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
        snprintf(action, sizeof action, "get");
    int percent = agent_arg_int(args, "percent", -1);
    int step = agent_arg_int(args, "step", 5);
    char *err = NULL;
    if (agent_desktop_volume(action, percent, step, out, &err) != 0) {
        *out = err ? err : strdup("ERROR: volume action failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_player(const char *args, char **out) {
    char action[32] = "status";
    if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
        snprintf(action, sizeof action, "status");
    char *err = NULL;
    if (agent_desktop_player(action, out, &err) != 0) {
        *out = err ? err : strdup("ERROR: media player action failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_brightness(const char *args, char **out) {
    char action[32] = "get";
    if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
        snprintf(action, sizeof action, "get");
    int percent = agent_arg_int(args, "percent", -1);
    int step = agent_arg_int(args, "step", 5);
    char *err = NULL;
    if (agent_desktop_brightness(action, percent, step, out, &err) != 0) {
        *out = err ? err : strdup("ERROR: brightness action failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_notify(const char *args, char **out) {
    char title[256] = "Kepler";
    if (agent_arg_str(args, "title", title, sizeof title) != 0 || !title[0])
        snprintf(title, sizeof title, "Kepler");
    char *body = agent_arg_dup(args, "body");
    if (!body || !*body) {
        free(body);
        *out = strdup("ERROR: notify needs a non-empty \"body\" string.");
        return -1;
    }
    char *err = NULL;
    int rc = agent_desktop_notify(title, body, &err);
    free(body);
    if (rc) {
        *out = err ? err : strdup("ERROR: notification failed.");
        return -1;
    }
    free(err);
    *out = strdup("Notification sent.");
    return 0;
}

static int tool_calculate(const char *args, char **out) {
    char *expr = tool_arg_trimmed_dup(args, "expression");
    if (!expr || !*expr) {
        free(expr);
        *out = strdup("ERROR: calculate needs a non-empty \"expression\".");
        return -1;
    }
    char val[128], err[160];
    int rc = calc_eval(expr, val, sizeof val, err, sizeof err);
    free(expr);
    if (rc != 0) {
        *out = kl_asprintf("ERROR: %s.", err[0] ? err : "invalid expression");
        return -1;
    }
    *out = strdup(val);
    return 0;
}

static int tool_system_info(char **out) {
    if (agent_system_info(out) != 0) {
        if (!*out) *out = strdup("ERROR: cannot read system information.");
        return -1;
    }
    return 0;
}

static int tool_list_processes(const char *args, char **out) {
    int limit = agent_arg_int(args, "limit", 10);
    if (agent_list_processes(limit, out) != 0) {
        if (!*out) *out = strdup("ERROR: cannot list processes.");
        return -1;
    }
    return 0;
}

static int tool_kill_process(const char *args, char **out) {
    int pid = agent_arg_int(args, "pid", -1);
    char sig[16] = "term";
    if (agent_arg_str(args, "signal", sig, sizeof sig) != 0 || !sig[0])
        snprintf(sig, sizeof sig, "term");
    char *err = NULL;
    if (agent_kill_process((long)pid, sig, out, &err) != 0) {
        *out = err ? err : strdup("ERROR: kill_process failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_list_windows(char **out) {
    char *err = NULL;
    if (agent_desktop_window("list", "", out, &err) != 0) {
        *out = err ? err : strdup("ERROR: cannot list windows.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_window(const char *args, char **out) {
    char action[32] = "list", match[256] = "";
    if (agent_arg_str(args, "action", action, sizeof action) != 0 || !action[0])
        snprintf(action, sizeof action, "list");
    if (agent_arg_str(args, "match", match, sizeof match) != 0) match[0] = 0;
    char *err = NULL;
    if (agent_desktop_window(action, match, out, &err) != 0) {
        *out = err ? err : strdup("ERROR: window action failed.");
        return -1;
    }
    free(err);
    return 0;
}

static int tool_mouse(const char *args, char **out) {
    char action[32] = "click", button[32] = "left";
    agent_arg_str(args, "action", action, sizeof action);
    agent_arg_str(args, "button", button, sizeof button);
    if (!action[0]) snprintf(action, sizeof action, "click");
    if (!button[0]) snprintf(button, sizeof button, "left");
    int x = agent_arg_int(args, "x", 0), y = agent_arg_int(args, "y", 0);
    int amount = agent_arg_int(args, "amount", 0);
    char *err = NULL;
    int rc = agent_desktop_mouse(action, x, y, button, amount, &err);
    if (rc) {
        *out = err ? err : strdup("ERROR: mouse action failed.");
        return -1;
    }
    free(err);
    if (!strcmp(action, "scroll"))
        *out = kl_asprintf("Scrolled %d.", amount ? amount : -3);
    else
        *out = kl_asprintf("Mouse %s at %d,%d.", action, x, y);
    return 0;
}

// ---- dispatch --------------------------------------------------------------

int agent_tool_run(const char *name, const char *args, char **out) {
    if (out) *out = NULL;
    if (!name || !out) return -1;
    if (!strcmp(name, "read_file"))  return tool_read_file(args, out);
    if (!strcmp(name, "list_dir"))   return tool_list_dir(args, out);
    if (!strcmp(name, "view_image")) return tool_view_image(args, out);
    if (!strcmp(name, "view_camera")) return agent_tool_view_camera(args, out);
    if (!strcmp(name, "list_devices")) return agent_tool_list_devices(args, out);
    if (!strcmp(name, "listen_mic")) return agent_tool_listen_mic(args, out);
    if (!strcmp(name, "speak")) return agent_tool_speak(args, out);
    if (!strcmp(name, "sensor_policy_get")) return sensor_policy_tool_get(out);
    if (!strcmp(name, "sensor_policy_set"))
        return sensor_policy_tool_set(args, out);
    if (!strcmp(name, "find_files")) return tool_find_files(args, out);
    if (!strcmp(name, "search_text")) return tool_search_text(args, out);
    if (!strcmp(name, "table_query")) return tool_table_query(args, out);
    if (!strcmp(name, "fetch_url")) return tool_fetch_url(args, out);
    if (!strcmp(name, "web_search")) return tool_web_search(args, out);
    if (!strcmp(name, "read_page")) return tool_read_page(args, out);
    if (!strcmp(name, "browser_action")) return tool_browser_action(args, out);
    if (!strcmp(name, "memory_save")) return tool_memory_save(args, out);
    if (!strcmp(name, "memory_recall")) return tool_memory_recall(args, out);
    if (!strcmp(name, "memory_extract")) return tool_memory_extract(args, out);
    if (!strcmp(name, "memory_forget")) return tool_memory_forget(args, out);
    if (!strcmp(name, "person_lookup")) return tool_person_lookup(args, out);
    if (!strcmp(name, "enroll_speaker")) return tool_enroll_speaker(args, out);
    if (!strcmp(name, "transfer_owner")) return tool_transfer_owner(args, out);
    if (!strcmp(name, "session_search")) return tool_session_search(args, out);
    if (!strcmp(name, "session_read")) return tool_session_read(args, out);
    if (!strcmp(name, "graph_query")) return tool_graph_query(args, out);
    if (!strcmp(name, "graph_link")) return tool_graph_link(args, out);
    if (!strcmp(name, "schedule_add")) return tool_schedule_add(args, out);
    if (!strcmp(name, "schedule_list")) return tool_schedule_list(args, out);
    if (!strcmp(name, "schedule_cancel")) return tool_schedule_cancel(args, out);
    if (!strcmp(name, "queue_add")) return tool_queue_add(args, out);
    if (!strcmp(name, "queue_list")) return tool_queue_list(args, out);
    if (!strcmp(name, "queue_cancel")) return tool_queue_cancel(args, out);
    if (!strcmp(name, "run_subagent")) return tool_run_subagent(args, out);
    if (!strcmp(name, "write_file")) return tool_write_file(args, out);
    if (!strcmp(name, "write_doc")) return tool_write_doc(args, out);
    if (!strcmp(name, "write_report")) return tool_write_report(args, out);
    if (!strcmp(name, "edit_file")) return agent_edit_file(args, out);
    if (!strcmp(name, "undo_edit")) return agent_edit_undo(args, out);
    if (!strcmp(name, "change_log")) return agent_edit_log(args, out);
    if (!strcmp(name, "run_command")) return tool_run_command(args, out);
    if (!strcmp(name, "check_command")) return tool_check_command(args, out);
    if (!strcmp(name, "calculate")) return tool_calculate(args, out);
    if (!strcmp(name, "screenshot")) return agent_tool_screenshot(args, out);
    if (!strcmp(name, "open")) return tool_open(args, out);
    if (!strcmp(name, "volume")) return tool_volume(args, out);
    if (!strcmp(name, "player")) return tool_player(args, out);
    if (!strcmp(name, "brightness")) return tool_brightness(args, out);
    if (!strcmp(name, "notify")) return tool_notify(args, out);
    if (!strcmp(name, "system_info")) return tool_system_info(out);
    if (!strcmp(name, "list_processes")) return tool_list_processes(args, out);
    if (!strcmp(name, "kill_process")) return tool_kill_process(args, out);
    if (!strcmp(name, "list_windows")) return tool_list_windows(out);
    if (!strcmp(name, "window")) return tool_window(args, out);
    if (!strcmp(name, "active_window")) return tool_active_window(out);
    if (!strcmp(name, "clipboard_read")) return tool_clipboard_read(out);
    if (!strcmp(name, "clipboard_write")) return tool_clipboard_write(args, out);
    if (!strcmp(name, "type_text")) return tool_type_text(args, out);
    if (!strcmp(name, "press_key")) return tool_press_key(args, out);
    if (!strcmp(name, "mouse")) return tool_mouse(args, out);
    *out = kl_asprintf("ERROR: unknown tool \"%s\". Available: read_file, list_dir, "
                       "view_image, view_camera, list_devices, listen_mic, speak, "
                       "find_files, search_text, table_query, fetch_url, web_search, read_page, "
                       "memory_save, memory_recall, memory_extract, memory_forget, "
                       "person_lookup, enroll_speaker, transfer_owner, "
                       "session_search, session_read, graph_query, graph_link, "
                       "schedule_add, schedule_list, schedule_cancel, "
                       "queue_add, queue_list, queue_cancel, run_subagent, "
                       "write_file, write_doc, write_report, edit_file, "
                       "undo_edit, change_log, run_command, "
                       "check_command, calculate, screenshot, open, "
                       "volume, player, brightness, notify, system_info, "
                       "list_processes, kill_process, list_windows, window, "
                       "active_window, clipboard_read, clipboard_write, "
                       "type_text, press_key, mouse, sensor_policy_get, "
                       "sensor_policy_set.", name);
    return -1;
}
