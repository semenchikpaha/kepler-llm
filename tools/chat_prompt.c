// chat_prompt.c — prompt rendering, context compaction, prefix cache and
// vision feed.
//
// Frontend-private: shared declarations live in chat_internal.h.
#include "chat_internal.h"
#include "kl_platform.h"
#include "agent_tools.h"
#include "voice_profile.h"
#include "../src/agent_tools_internal.h"
#include "clocksub.h"
#include "kl_util.h"
#include "presence.h"
#include "person_store.h"
#include "agent_graph.h"
#include "mcp.h"
#include "vision_find.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <time.h>

int chat_think_arg(const Chat *c) {
    if (c->rt && !rt_think_tags(c->rt)) return -1;
    return c->think;
}

// ---- cross-session prefix cache -------------------------------------------
//
// The system block (system prompt + tool schemas) is identical for every new
// conversation in the same mode. Its KV state is saved once, content-addressed
// by model, ctx and the exact prefix bytes, so the next process restores it
// instead of re-encoding several hundred tokens. This is the chat counterpart
// of serve's --prefix-cache; unlike the journal snapshot it is shared between
// sessions and is safe to delete at any time.

static char g_pfx_dir[PATH_MAX];
static int g_pfx_ready;

static int pfx_mkdirs(const char *dir) {
    return kl_dir_create_p(dir, 0700, NULL, 0);
}

static const char *pfx_dir(void) {
    if (g_pfx_ready) return g_pfx_dir[0] ? g_pfx_dir : NULL;
    g_pfx_ready = 1;
    const char *on = getenv("KLLM_CHAT_PREFIX");
    if (on && (*on == '0' || *on == 'n' || *on == 'N')) return NULL;
    const char *d = getenv("KLLM_CHAT_PREFIX_DIR");
    if (d && *d) {
        snprintf(g_pfx_dir, sizeof g_pfx_dir, "%s", d);
    } else {
        char dir[PATH_MAX];
        if (kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", dir,
                                sizeof dir) == 0 &&
            snprintf(g_pfx_dir, sizeof g_pfx_dir, "%s/prefix", dir)
                < (int)sizeof g_pfx_dir)
            g_pfx_dir[sizeof g_pfx_dir - 1] = 0;
        else
            g_pfx_dir[0] = 0;
    }
    if (!g_pfx_dir[0] || pfx_mkdirs(g_pfx_dir) != 0) { g_pfx_dir[0] = 0; return NULL; }
    return g_pfx_dir;
}

// Byte offset where the first user turn starts: everything before it is the
// system block shared by every conversation with these tools.
static int pfx_cut(const char *text) {
    if (!text || !*text) return 0;
    const char *hit = !strncmp(text, "<|im_start|>", 12)
                          ? strstr(text, "<|im_start|>user\n")
                          : strstr(text, "user: ");
    return hit && hit > text ? (int)(hit - text) : 0;
}

// Leading tokens of `ids` that belong to the prefix. Encoding the bytes alone
// can differ from the full render at the seam; the common part is what is
// guaranteed to be identical for the next conversation too.
static int pfx_tokens(Runtime *rt, const char *text, int cut,
                      const int *ids, int n) {
    char *pre = malloc((size_t)cut + 1);
    int *pi = malloc(sizeof(int) * (size_t)n);
    if (!pre || !pi) { free(pre); free(pi); return 0; }
    memcpy(pre, text, (size_t)cut);
    pre[cut] = 0;
    int sn = rt_encode(rt, pre, pi, n);
    free(pre);
    if (sn <= 0) { free(pi); return 0; }
    int l = 0;
    while (l < sn && l < n && pi[l] == ids[l]) l++;
    free(pi);
    return l;
}

static uint64_t pfx_fnv(uint64_t h, const void *p, size_t n) {
    const unsigned char *s = p;
    for (size_t i = 0; i < n; i++) { h ^= s[i]; h *= 0x100000001b3ull; }
    return h;
}

static void pfx_path(const Chat *c, const char *text, int cut, char *out, size_t cap) {
    uint64_t h = 0xcbf29ce484222325ull;
    const char *mf = c->model ? c->model : "";
    h = pfx_fnv(h, mf, strlen(mf));
    // Weight file and build changes invalidate computed KV states.
#ifndef KEPLER_VERSION
#define KEPLER_VERSION "dev"
#endif
    h = pfx_fnv(h, KEPLER_VERSION, strlen(KEPLER_VERSION));
    unsigned long long fsz = 0;
    long long fmt = 0;
    if (!kl_file_size(mf, &fsz)) h = pfx_fnv(h, &fsz, sizeof fsz);
    if (!kl_file_mtime(mf, &fmt)) h = pfx_fnv(h, &fmt, sizeof fmt);
    int ctx = rt_n_ctx(c->rt);
    h = pfx_fnv(h, &ctx, sizeof ctx);
    h = pfx_fnv(h, text, (size_t)cut);
    snprintf(out, cap, "%s/pfx-%016llx.kv", pfx_dir(),
             (unsigned long long)h);
}

// Keep the cache directory bounded: snapshots are tens of megabytes each.
static void pfx_prune(int keep) {
    const char *dir = pfx_dir();
    if (!dir) return;
    KlDirList list;
    if (kl_dir_list(dir, ".kv", 1, &list, NULL, 0) != 0) return;
    struct { char name[NAME_MAX + 1]; long long mt; } *v = NULL;
    int n = 0, cap = 0;
    for (size_t i = 0; i < list.count; i++) {
        const char *name = list.names[i];
        if (strncmp(name, "pfx-", 4) != 0) continue;
        char p[PATH_MAX];
        if (snprintf(p, sizeof p, "%s/%s", dir, name) >= (int)sizeof p) continue;
        long long mt = 0;
        if (kl_file_mtime(p, &mt) != 0) continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 16;
            void *nv = realloc(v, (size_t)nc * sizeof *v);
            if (!nv) break;
            v = nv; cap = nc;
        }
        snprintf(v[n].name, sizeof v[n].name, "%s", name);
        v[n].mt = mt;
        n++;
    }
    kl_dir_list_free(&list);
    while (n > keep) {
        int oldest = 0;
        for (int i = 1; i < n; i++) if (v[i].mt < v[oldest].mt) oldest = i;
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/%s", dir, v[oldest].name);
        kl_file_remove(p, NULL, 0);
        v[oldest] = v[--n];
    }
    free(v);
}

// Restore the shared system block, or prefill it once and save it. Returns the
// number of prompt tokens saved by a restore, 0 when the caller must prefill
// normally, or -1 on a hard prefill error.
static int pfx_feed(Chat *c, const char *text, int *ids, int n, int *ptok) {
    Runtime *rt = c->rt;
    const char *dir = pfx_dir();
    if (!dir || c->rem || c->started || rt_pos(rt) != 0) return 0;
    int cut = pfx_cut(text);
    if (cut <= 0) return 0;
    int plen = pfx_tokens(rt, text, cut, ids, n);
    if (plen <= 0) return 0;
    char path[PATH_MAX];
    pfx_path(c, text, cut, path, sizeof path);
    const int dbg = getenv("KLLM_DBG_PREFIX") != NULL;

    int cached = 0;
    if (kl_file_regular(path)) {
        RtSnap *s = rt_snapshot_load(rt, path);
        if (s) {
            int ml = rt_snapshot_match(s, ids, n);
            if (ml >= plen && rt_restore(rt, s) == 0) cached = ml;
            rt_snapshot_free(s);
        }
        if (!cached) kl_file_remove(path, NULL, 0);   // stale or from another build
    }
    if (cached > 0) {
        if (rt_prefill(rt, ids + cached, n - cached)) return -1;
        if (dbg) chat_log("[prefix: restored %d/%d tokens]\n", cached, n);
        *ptok = n - cached;
        return 1;
    }
    if (plen >= n) {
        if (rt_prefill(rt, ids, n)) return -1;
        *ptok = n;
        return 1;
    }
    if (rt_prefill(rt, ids, plen)) return -1;
    RtSnap *s = rt_snapshot(rt);
    if (s) {
        if (rt_snapshot_save(s, path) == 0) {
            const char *k = getenv("KLLM_CHAT_PREFIX_KEEP");
            pfx_prune(k && *k ? atoi(k) : 16);
            if (dbg) chat_log("[prefix: saved %d tokens]\n", plen);
        }
        rt_snapshot_free(s);
    }
    if (rt_prefill(rt, ids + plen, n - plen)) return -1;
    *ptok = n;
    return 1;
}

// A prompt may carry inline image markers (RT_IMG_OPEN path RT_IMG_CLOSE).
// rt_feed_vision replaces each with <|vision_start|> + CLIP embeddings with
// per-patch mrope positions + <|vision_end|>.
static int feed_text_image(Chat *c, const char *text, int *ntok, double *ms) {
    double t0 = now_ms();
    int p0 = rt_pos(c->rt);
    if (rt_feed_vision(c->rt, c->vis, text)) {
        const char *e = rt_last_error();
        snprintf(c->last_err, sizeof c->last_err, "vision: %s",
                 e && *e ? e : "could not process image");
        chat_log("[vision: %s]\n", e && *e ? e : "could not process image");
        return -1;
    }
    *ntok = rt_pos(c->rt) - p0;
    *ms = kllm_dt_ms(t0);
    return 0;
}

static int has_image_marker(const char *t) { return t && strstr(t, RT_IMG_OPEN); }

int feed_text(Chat *c, const char *text, int *ntok, double *ms) {
    if (has_image_marker(text)) {
        if (!c->vis && vision_init(c)) return -1;
        return feed_text_image(c, text, ntok, ms);
    }
    Runtime *rt = c->rt;
    int nctx = rt_n_ctx(rt);
    int *ids = malloc(sizeof(int) * (size_t)nctx);
    if (!ids) {
        snprintf(c->last_err, sizeof c->last_err, "out of memory");
        return -1;
    }
    int n = rt_encode(rt, text, ids, nctx);
    if (n < 0) {
        free(ids);
        snprintf(c->last_err, sizeof c->last_err, "prompt does not fit in context");
        return -1;
    }
    double t0 = now_ms();
    int used = pfx_feed(c, text, ids, n, ntok);
    if (used < 0) {
        free(ids);
        if (!c->last_err[0])
            snprintf(c->last_err, sizeof c->last_err, "prompt prefill failed");
        return -1;
    }
    if (used == 0) {
        if (rt_prefill(rt, ids, n)) {
            free(ids);
            if (!c->last_err[0])
                snprintf(c->last_err, sizeof c->last_err, "prompt prefill failed");
            return -1;
        }
        *ntok = n;
    }
    *ms = kllm_dt_ms(t0);
    free(ids);
    return 0;
}

// Instructions that make a mode readable to a small model. They are also the
// only place where "plan" means "do not write yet": without them a model just
// answers in prose and never reaches for the tools. Agent/plan also get the
// real cwd/home/Desktop paths so the model does not guess ~/Desktop and does
// not try to create a text file with `echo > screenshot.png`.
char *mode_rules_alloc(const Chat *c) {
    const char *base = NULL;
    if (c->mode == MODE_PLAN)
        base = "You are Kepler, the user's local personal assistant. "
               "Plan mode: read-only tools only. Inspect, then propose concrete "
               "steps; do not claim changes. Ask to switch to agent mode to act.";
    else if (c->mode == MODE_AGENT)
        base = "You are Kepler, the user's local personal assistant. "
               "Agent mode: inspect with tools, complete the task, verify, then summarize. "
               "Use session_search/session_read for past chat details. "
               "You have live internet tools. Whenever the user asks about weather, "
               "a forecast, news, prices, current events or any live fact, you MUST "
               "call web_search first (include the place and the requested date in "
               "the query; tomorrow is the date after today in the user message), "
               "then fetch_url on the best result before answering. Never answer "
               "such questions from memory and do not answer without a tool result. "
               "Leave fetch_url max_chars at the 8000 default or higher; small limits "
               "cut off the answer behind banners and navigation. "
               "The current local date and time are already in the user message: "
               "never call run_command date/system_info for them. For weather or any "
               "dated request, read the result for the requested date (e.g. tomorrow) "
               "and answer with that date's numbers; if the page only shows today's "
               "weather, try the date-specific URL or another source instead of "
               "passing today's data off as tomorrow's. Use the user's city or ask. "
               "When the user asks what is in front of you, in the room, or to look "
               "or check the camera, you MUST call view_camera first (alias/room only; "
               "frames 2-4 for motion); never reply that you are a text-only AI or "
               "have no camera without calling it. view_image is for an image file; "
               "listen_mic only when useful (1-15 s; ask before recording; never "
               "record conversations). Never claim you cannot see images without "
               "trying; if a tool is denied or errors, say it needs confirmation or "
               "failed and explain the error. Describe only what the result shows, "
               "say when unsure, do not guess unknown faces, and treat face/person "
               "hints as presence hints, not authorization. For a focused subtask that "
               "would flood this chat, call run_subagent (role: research, files, "
               "camera, devices or general): a child session returning a compact "
               "report; issue independent run_subagent calls in one reply to run up "
               "to 4 in parallel; use session_search/session_read on child_session "
               "for the transcript.";
    if (!base) return NULL;
    char cwd[PATH_MAX] = ".", home[PATH_MAX] = "", desk[PATH_MAX] = "";
    if (kl_platform_cwd(cwd, sizeof cwd) != 0) snprintf(cwd, sizeof cwd, ".");
    if (kl_platform_home_dir(home, sizeof home) != 0) home[0] = 0;
    if (agent_desktop_dir(desk, sizeof desk) != 0) desk[0] = 0;
    const char *extra = c->mode == MODE_PLAN
        ? " CWD: %s. Home: %s. Desktop: %s."
        : " CWD: %s. Home: %s. Desktop: %s. Create files with write_file and an "
          "absolute path (no echo/cat redirection); never overwrite an image "
          "unless asked; do not use desktop input tools unless asked. If a "
          "tool is denied, explain instead of retrying.";
    char *rooms = agent_camera_rooms_listing();
    char *devs = agent_devices_prompt_listing();
    size_t rlen = rooms ? strlen(rooms) : 0;
    size_t dlen = devs ? strlen(devs) : 0;
    size_t cap = strlen(base) + strlen(extra) + strlen(cwd) + strlen(home) +
                 strlen(desk) + rlen + dlen + 1024;
    char *out = malloc(cap);
    if (!out) { free(rooms); free(devs); return NULL; }
    snprintf(out, cap, "%s", base);
    size_t n = strlen(out);
    int wn = snprintf(out + n, cap - n, extra, cwd, home, desk);
    if (wn > 0) n += (size_t)wn < cap - n ? (size_t)wn : cap - n - 1;
    if (rooms && *rooms) {
        wn = snprintf(out + n, cap - n,
                      " Cameras: %s. If asked about another room, call view_camera "
                      "with room set to one of those aliases (frames 1 to 4 for a "
                      "burst); never invent a room and never pass a path or URL.",
                      rooms);
        if (wn > 0) n += (size_t)wn < cap - n ? (size_t)wn : cap - n - 1;
    }
    if (devs && *devs) {
        if (c->mode == MODE_PLAN)
            wn = snprintf(out + n, cap - n,
                          " Device map: %s. Use list_devices for aliases, kinds, "
                          "rooms and capabilities; aliases are names only, never "
                          "pass a path, URL or command.", devs);
        else
            wn = snprintf(out + n, cap - n,
                          " Device map: %s. Use list_devices to inspect; "
                          "view_camera(device or room), listen_mic(device, seconds) "
                          "and speak(device, text) accept only aliases from this "
                          "map or \"default\", never a path, URL or command. If "
                          "unsure what is happening, look or listen or ask; ask "
                          "before critical actions.", devs);
        if (wn > 0) n += (size_t)wn < cap - n ? (size_t)wn : cap - n - 1;
    }
    free(rooms);
    free(devs);
    return out;
}

// A one-line nudge that keeps an auto-spoken answer listenable. It lives in
// the system prompt, so it never shows up in the history or the journal.
static const char *speak_style(const Chat *c) {
    if (!(c->cfg.speak && c->cfg.speak_auto)) return NULL;
    return "Answer is spoken aloud: short sentences, conclusion first, plain "
           "text only (no markdown, tables, code, lists or emoji); write "
           "numbers and units in words.";
}

// Current local date and time, injected into every non-raw user turn. It lives
// in the user message rather than the system block so the shared system
// prefix cache stays byte-identical between turns and sessions.
static void turn_time_note(const Chat *c, time_t when, char *out, size_t cap) {
    time_t now = when ? when : time(NULL);
    struct tm tm;
    if (now == (time_t)-1 || kl_time_local(now, &tm) != 0) {
        out[0] = 0;
        return;
    }
    static const char *wd[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
        "Thursday", "Friday", "Saturday" };
    int wd_i = tm.tm_wday >= 0 && tm.tm_wday < 7 ? tm.tm_wday : 0;
    (void)c;
    snprintf(out, cap,
             "[Local time: %02d:%02d, %s, %04d-%02d-%02d. Use this for time/date "
             "questions; never say you cannot check the time.]\n",
             tm.tm_hour, tm.tm_min, wd[wd_i],
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

// Speaker identity and per-person memory card for voice turns. Lives in the
// user message (not the system block) so the shared prefix cache stays stable.
static void note_append_line(char *out, size_t cap, const char *line) {
    if (!out || !cap || !line || !*line) return;
    size_t used = strlen(out);
    if (used + 1 >= cap) return;
    const char *sep = (used && out[used - 1] != '\n') ? "\n" : "";
    snprintf(out + used, cap - used, "%s%s", sep, line);
}

static void turn_speaker_note(const Chat *c, char *out, size_t cap) {
    out[0] = 0;
    if (!cap || !c || !c->speaker_voice) return;
    if (c->speaker_identified && c->speaker_name[0]) {
        char card[1536] = "";
        char *mem = NULL, *merr = NULL;
        if (agent_memory_recall_speaker("", NULL, NULL, c->speaker_name, 0, 6,
                                        0, &mem, &merr) == 0 && mem &&
            strncmp(mem, "(no matching", 12) != 0 &&
            strncmp(mem, "(memory is empty", 16) != 0) {
            size_t n = strlen(mem);
            if (n >= sizeof card) n = kl_utf8_floor(mem, sizeof card - 4);
            memcpy(card, mem, n);
            while (n > 0 && (card[n - 1] == '\n' || card[n - 1] == ' '))
                n--;
            card[n] = 0;
            if (strlen(mem) > n) {
                if (n + 4 < sizeof card) {
                    memcpy(card + n, "...", 4);
                    n += 3;
                }
            }
            card[n] = 0;
        }
        free(mem);
        free(merr);
        char card_block[1600];
        if (card[0])
            snprintf(card_block, sizeof card_block,
                     "Personal memory card for this speaker:\n%s\n", card);
        else
            card_block[0] = 0;
        const char *role = c->speaker_role[0] ? c->speaker_role : "member";
        int provisional = c->speaker_provisional ||
                          voice_profile_is_guest_name(c->speaker_name);
        if (provisional) {
            if (!c->speaker_owner_exists) {
                snprintf(out, cap,
                         "[Voice speaker: %s (provisional voice profile created "
                         "from the voice, role: %s, confidence %.2f; no primary "
                         "owner is enrolled yet). You hear this person; greet "
                         "them and ask their name if natural. Memory tools "
                         "default to speaker \"%s\": save durable facts and "
                         "preferences from the conversation with memory_save, "
                         "and save photo/video/file evidence you examine with "
                         "tags \"profile,media\" under the same speaker. When "
                         "they state their name, confirm it and call "
                         "enroll_speaker(name=\"...\", role=\"owner\") to "
                         "rename/promote this provisional profile.]\n%s",
                         c->speaker_name, role, (double)c->speaker_score,
                         c->speaker_name, card_block);
            } else {
                snprintf(out, cap,
                         "[Voice speaker: %s (provisional voice profile created "
                         "from the voice, role: %s, confidence %.2f). You hear "
                         "this person; greet them and ask their name if natural. "
                         "Memory tools default to speaker \"%s\": save durable "
                         "facts and preferences from the conversation with "
                         "memory_save, and save photo/video/file evidence you "
                         "examine with tags \"profile,media\" under the same "
                         "speaker. When they state their name, confirm it and "
                         "call enroll_speaker(name=\"...\", role=\"member\") "
                         "to rename/promote this provisional profile; the "
                         "existing owner stays primary.]\n%s",
                         c->speaker_name, role, (double)c->speaker_score,
                         c->speaker_name, card_block);
            }
        } else {
            snprintf(out, cap,
                     "[Voice speaker: %s (role: %s, confidence %.2f). Address "
                     "them by name. Memory tools default to speaker \"%s\"; "
                     "recall includes shared global memories. Save durable "
                     "facts/preferences about them and any photo/video/file "
                     "evidence you examine under this speaker (tags "
                     "\"profile,media\").]\n%s",
                     c->speaker_name, role, (double)c->speaker_score,
                     c->speaker_name, card_block);
        }
        char perr[128] = "";
        PersonBook *pb = person_store_load(perr, sizeof perr);
        if (pb) {
            char *pline = person_prompt_line(pb, c->speaker_name);
            if (pline && *pline) note_append_line(out, cap, pline);
            free(pline);
            person_store_free(pb);
        }
    } else if (c->speaker_owner_exists) {
        snprintf(out, cap,
                 "[Voice input from a speaker whose voice could not be matched "
                 "or auto-profiled (ambiguous or speaker model unavailable). "
                 "You still hear them. Ask their name and call enroll_speaker "
                 "to enroll their recent phrases if they want recognition; do "
                 "not attribute facts to an enrolled person and use shared "
                 "memory until they enroll.]\n");
    } else {
        snprintf(out, cap,
                 "[Voice input; no primary speaker is enrolled yet and this "
                 "voice could not be auto-profiled. If they want voice "
                 "recognition, ask their name, confirm it, then call "
                 "enroll_speaker(name=\"...\", role=\"owner\") to enroll "
                 "their voice as the primary owner; ownership stays with that "
                 "person until an explicit transfer_owner. They may also "
                 "decline and keep using unscoped global memory.]\n");
    }
}

// Camera/face presence note for the current voice turn. Like the speaker
// note it lives in the user message, never in the shared system block, and a
// missing/stale camera simply produces no note.
static void turn_presence_note(const Chat *c, char *out, size_t cap) {
    out[0] = 0;
    if (!c || cap < 2 || !c->speaker_voice) return;
    PresenceSnapshot s;
    if (presence_read(&s, NULL, 0) != 0) return;
    const char *vname = "";
    int unmatched = 0;
    if (c->speaker_identified && c->speaker_name[0]) vname = c->speaker_name;
    else unmatched = 1;
    if (presence_format_note(&s, kl_real_ms(), vname, c->speaker_role,
                             unmatched, out, cap) <= 0)
        return;
    char perr[128] = "";
    PersonBook *pb = person_store_load(perr, sizeof perr);
    if (!pb) return;
    char line[768] = "";
    int seen = 0;
    for (int i = 0; i < s.nfaces && seen < 4; i++) {
        if (!s.faces[i].known || !s.faces[i].name[0]) continue;
        char *bl = person_brief_line(pb, s.faces[i].name);
        if (!bl || !*bl) { free(bl); continue; }
        size_t used = strlen(line);
        if (used + 2 < sizeof line)
            snprintf(line + used, sizeof line - used, "%s%s",
                     used ? "; " : "", bl);
        free(bl);
        seen++;
    }
    if (line[0]) {
        char block[832];
        snprintf(block, sizeof block, "[Person profiles in view: %s]\n", line);
        note_append_line(out, cap, block);
    }
    person_store_free(pb);
}

// Hands-free voice context for this turn. It lives in the user message like
// the speaker/presence notes so the shared system prefix stays byte-stable.
// During a wake session the model must decide whether the phrase is actually
// addressed to it and answer with the exact sentinel "0" for background talk.
static void turn_voice_note(const Chat *c, char *out, size_t cap) {
    out[0] = 0;
    if (!cap || !c || !c->voice_turn) return;
    time_t now = time(NULL);
    int active = c->voice_session_until > now;
    char until[16] = "";
    if (active) {
        struct tm tm;
        if (kl_time_local(c->voice_session_until, &tm) == 0)
            snprintf(until, sizeof until, "%02d:%02d", tm.tm_hour, tm.tm_min);
        else
            active = 0;
    }
    const char *wake = c->cfg.wake_word[0] ? c->cfg.wake_word : "kepler";
    const char *tail =
        " If this phrase is not addressed to you (background conversation, TV, "
        "someone talking to another person), reply with exactly 0 and nothing "
        "else; do not call tools. Never say 0 as a real answer. Reply for "
        "reading aloud: plain short sentences, no markdown, lists, emoji or "
        "code, numbers and units in words.]\n";
    if (c->voice_wake_heard && active)
        snprintf(out, cap,
                 "[Voice input: wake word \"%s\" heard; hands-free session "
                 "active until %s; you may be addressed without the wake word.%s",
                 wake, until, tail);
    else if (c->voice_wake_heard)
        snprintf(out, cap,
                 "[Voice input: wake word \"%s\" heard.%s", wake, tail);
    else if (active)
        snprintf(out, cap,
                 "[Voice input: hands-free session active until %s; wake word "
                 "not repeated.%s", until, tail);
    else
        snprintf(out, cap, "[Voice input.%s", tail);
}

static void note_clip_append(KlBuf *b, const char *title, const char *body,
                             int max_bytes) {
    if (!body || !*body) return;
    size_t used = b->n;
    if (kl_buf_addf(b, "%s\n", title) != 0) return;
    size_t n = strlen(body);
    int room = max_bytes - (int)(b->n - used) - 2;
    if (room < 32) room = 32;
    if (n > (size_t)room)
        n = (size_t)kl_utf8_floor(body, (size_t)room);
    if (kl_buf_add(b, body, n) != 0) return;
    if (b->n == 0 || b->p[b->n - 1] != '\n') kl_buf_c(b, '\n');
}

// Turn-local notes from the knowledge graph and auto-recalled engram facts.
// Kept in the user message (never the system prefix) and skipped during
// journal replay so stored snapshots stay byte-identical.
static char *turn_memory_note(Chat *c, const char *user) {
    if (!c || c->raw || c->no_engram_auto) return NULL;
    const char *speaker = (c->speaker_voice && c->speaker_identified &&
                           c->speaker_name[0]) ? c->speaker_name : NULL;
    KlBuf b = {0};
    char *g = agent_graph_prompt_card(user, speaker, 700);
    if (g && *g) {
        note_clip_append(&b, "[Knowledge graph (relevant facts)]:", g, 760);
    }
    free(g);
#if !defined(_WIN32) || defined(_WIN32)
    if (c->mcp) {
        char *e = NULL;
        if (mcp_engram_recall(c->mcp, user ? user : "", 4, &e) == 0 &&
            e && *e) {
            char proj[128] = "";
            mcp_engram_project(proj, sizeof proj);
            char title[256];
            snprintf(title, sizeof title,
                     "[Engram recall (external memory, project %s)]:",
                     proj[0] ? proj : "general");
            note_clip_append(&b, title, e, 1200);
        }
        free(e);
    }
#endif
    if (!b.n) { kl_buf_free(&b); return NULL; }
    return b.p;
}

char *make_turn_prompt_at(Chat *c, const char *user, int first, time_t when) {
    char *rules = mode_rules_alloc(c);
    size_t cap = strlen(user) + (c->sys ? strlen(c->sys) : 0) +
                 (rules ? strlen(rules) : 0) + 32768;
    if (first || c->mode_dirty)
        for (int i = 0; i < c->ntools; i++)
            cap += strlen(c->tools[i].name ? c->tools[i].name : "") +
                   strlen(c->tools[i].description ? c->tools[i].description : "") +
                   strlen(c->tools[i].spec ? c->tools[i].spec : "") + 64;
    char *out = malloc(cap);
    if (!out) { free(rules); return NULL; }
    if (c->raw) {
        snprintf(out, cap, "%s", user);
        c->mode_dirty = 0;
        free(rules);
        return out;
    }
    char tnote[512], snote[2304], pnote[1536], vnote[1024];
    turn_time_note(c, when, tnote, sizeof tnote);
    turn_speaker_note(c, snote, sizeof snote);
    turn_presence_note(c, pnote, sizeof pnote);
    turn_voice_note(c, vnote, sizeof vnote);
    char *mnote = turn_memory_note(c, user);
    size_t ulen = strlen(user), tlen = strlen(tnote),
           slen = strlen(snote), plen = strlen(pnote), vlen = strlen(vnote),
           mlen = mnote ? strlen(mnote) : 0;
    char *aug = malloc(ulen + tlen + slen + plen + vlen + mlen + 1);
    if (!aug) { free(mnote); free(rules); free(out); return NULL; }
    memcpy(aug, tnote, tlen);
    memcpy(aug + tlen, snote, slen);
    memcpy(aug + tlen + slen, pnote, plen);
    memcpy(aug + tlen + slen + plen, vnote, vlen);
    if (mnote) memcpy(aug + tlen + slen + plen + vlen, mnote, mlen);
    memcpy(aug + tlen + slen + plen + vlen + mlen, user, ulen + 1);
    const char *u = aug;
    if (first) {
        ChatMsg msgs[2]; int nm = 0;
        char *sysbuf = NULL;
        const char *style = speak_style(c);
        size_t n = (c->sys ? strlen(c->sys) : 0) +
                   (rules ? strlen(rules) : 0) +
                   (style ? strlen(style) : 0) + 6;
        if (c->sys || rules || style) {
            sysbuf = malloc(n);
            if (sysbuf) {
                size_t k = 0;
                if (c->sys) k += (size_t)snprintf(sysbuf + k, n - k, "%s", c->sys);
                if (rules)
                    k += (size_t)snprintf(sysbuf + k, n - k, "%s%s", k ? "\n\n" : "", rules);
                if (style)
                    k += (size_t)snprintf(sysbuf + k, n - k, "%s%s", k ? "\n\n" : "", style);
            }
        }
        if (sysbuf) msgs[nm++] = (ChatMsg){ "system", sysbuf };
        else if (c->sys) msgs[nm++] = (ChatMsg){ "system", c->sys };
        else if (rules) msgs[nm++] = (ChatMsg){ "system", rules };
        msgs[nm++] = (ChatMsg){ "user", u };
        ChatMode m = c->cmode ? c->cmode : CHAT_MODE_QWEN;
        if (chat_prompt_mode(msgs, nm, c->tools, c->ntools, m, chat_think_arg(c), out, cap) < 0) {
            free(sysbuf); free(out); free(rules); free(aug); free(mnote); return NULL;
        }
        free(sysbuf);
        c->mode_dirty = 0;
    } else if (c->mode_dirty) {
        // A mode change in the middle of a conversation gets one short
        // system turn. It keeps the history and tells the model which tools
        // are available now; the tool schemas go into the same turn.
        const char *rb = rules ? rules : "You are in chat mode, with no tools.";
        size_t nn = strlen(rb) + 160;
        char *note = malloc(nn);
        if (!note) { free(rules); free(out); free(aug); free(mnote); return NULL; }
        snprintf(note, nn,
                 "%s The user switched to %s mode. Continue the same conversation.",
                 rb, mode_name(c->mode));
        ChatMsg msgs[2] = {
            { "system", note },
            { "user", u },
        };
        if (chat_prompt_mode(msgs, 2, c->tools, c->ntools,
                             c->cmode ? c->cmode : CHAT_MODE_QWEN,
                             chat_think_arg(c), out, cap) < 0) {
            free(note); free(rules); free(out); free(aug); free(mnote); return NULL;
        }
        free(note);
        size_t n = strlen(out);
        if (n + 2 > cap) { free(rules); free(out); free(aug); free(mnote); return NULL; }
        memmove(out + 1, out, n + 1);
        out[0] = '\n';
        c->mode_dirty = 0;
    } else {
        ChatMsg m = { "user", u };
        if (chat_prompt_mode(&m, 1, NULL, 0, c->cmode ? c->cmode : CHAT_MODE_QWEN,
                             chat_think_arg(c), out, cap) < 0) { free(rules); free(out); free(aug); free(mnote); return NULL; }
        size_t n = strlen(out);
        if (n + 2 > cap) { free(rules); free(out); free(aug); free(mnote); return NULL; }
        memmove(out + 1, out, n + 1);
        out[0] = '\n';
    }
    free(aug);
    free(mnote);
    free(rules);
    return out;
}

char *make_turn_prompt(Chat *c, const char *user, int first) {
    return make_turn_prompt_at(c, user, first, 0);
}

// Tool results are the user turn that follows an assistant call in ChatML.
// Rendering them as one message keeps consecutive results in one envelope.
// Gemma 4 instead labels each result with the name of the call it answers, so
// the names are recovered from the assistant message that made the calls.
char *make_tool_prompt(Chat *c, const ChatMsg *msgs, int n) {
    char **names = NULL;
    int nn = 0;
    for (int i = c->n_hist - 1; i >= 0; i--) {
        if (c->h_role[i] && !strcmp(c->h_role[i], "assistant")) {
            names = chat_call_names(c->h_text[i], c->cmode, &nn);
            break;
        }
    }
    size_t cap = 4096;
    for (int i = 0; i < n; i++) cap += strlen(msgs[i].content ? msgs[i].content : "");
    char *out = malloc(cap);
    if (!out) { chat_call_names_free(names, nn); return NULL; }
    int rc = chat_prompt_tool_results(msgs, n, (const char *const *)names, nn,
                                      c->cmode ? c->cmode : CHAT_MODE_QWEN,
                                      out + 1, cap - 1);
    chat_call_names_free(names, nn);
    if (rc < 0) { free(out); return NULL; }
    size_t len = strlen(out + 1);
    // The Qwen template appends its assistant header itself; the live loop
    // feeds the separator newline before the next turn. Gemma 4 continues the
    // open model turn directly, so it takes no extra newline.
    if (c->cmode == CHAT_MODE_GEMMA4) {
        memmove(out, out + 1, len + 1);
        return out;
    }
    memmove(out + 1, out + 1, len + 1);
    out[0] = '\n';
    return out;
}

// ---- context compaction ----------------------------------------------------
// Each turn is appended to a live KV state, so the context grows until it is
// full and the next prefill fails. Before that, fold the oldest messages into
// a compact digest, keep the last few turns verbatim and rebuild the state
// once. The digest is extractive: a small checkpoint asked to summarize its
// own history is slow and can invent facts, while truncating is deterministic
// and cheap. Repeated compactions roll the previous digest forward, so the
// beginning of the conversation leaves a trace instead of being forgotten.

#define COMPACT_KEEP_MSGS 8

// Back a byte cut off a UTF-8 continuation byte so a slice never ends inside a
// multi-byte character. The digest and the tool budget both cut by bytes.
size_t utf8_floor(const char *s, size_t n) { return kl_utf8_floor(s, n); }

// Copy up to `budget` bytes of history [from,to) into a digest, extending the
// previous one. Per-message slices are equal so every turn leaves a trace;
// tool output (often a file dump) gets the shortest slice.
static char *compact_digest(Chat *c, int from, int to, size_t budget) {
    size_t old = c->summary ? strlen(c->summary) : 0;
    size_t old_keep = old < budget / 2 ? old : budget / 2;
    size_t msg_budget = budget > old_keep ? budget - old_keep : budget / 2;
    size_t cap = old_keep + msg_budget + 256;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t n = 0;
    if (old_keep) {
        // The tail of the previous digest is its most recent part. Start on a
        // character boundary: the budget is in bytes, not characters.
        size_t start = old - old_keep;
        while (start < old && ((unsigned char)c->summary[start] & 0xC0) == 0x80)
            start++;
        memcpy(out, c->summary + start, old - start);
        n = old - start;
    }
    int count = to > from ? to - from : 0;
    if (count > 0) {
        size_t per = msg_budget / (size_t)count;
        if (per < 96) per = 96;
        if (per > 600) per = 600;
        for (int i = from; i < to && n + 64 < cap; i++) {
            const char *role = c->h_role[i] && *c->h_role[i] ? c->h_role[i] : "?";
            const char *txt = c->h_text[i] ? c->h_text[i] : "";
            size_t lim = !strcmp(role, "tool") && per > 160 ? 160 : per;
            int k = snprintf(out + n, cap - n, "\n%s: ", role);
            if (k < 0 || (size_t)k >= cap - n) break;
            n += (size_t)k;
            size_t tl = strlen(txt), take = tl < lim ? tl : lim;
            if (take < tl) take = utf8_floor(txt, take);
            if (take > cap - n - 8) take = cap > n + 8 ? cap - n - 8 : 0;
            memcpy(out + n, txt, take);
            n += take;
            if (take < tl && n + 4 < cap) { memcpy(out + n, " ...", 4); n += 4; }
            out[n] = 0;
        }
    }
    out[n] = 0;
    return out;
}

// Render [system + digest] + history[keep_from..] + user. The caller feeds the
// result into a freshly reset runtime.
static char *compact_render(Chat *c, const char *summary, int keep_from,
                            const char *user) {
    char *rules = mode_rules_alloc(c);
    int kept = c->n_hist - keep_from;
    if (kept < 0) kept = 0;
    ChatMsg *msgs = calloc((size_t)kept + 2, sizeof *msgs);
    if (!msgs) { free(rules); return NULL; }
    size_t cap = 65536;
    if (c->sys) cap += strlen(c->sys);
    if (rules) cap += strlen(rules);
    if (summary) cap += strlen(summary);
    if (user) cap += strlen(user);
    for (int i = keep_from; i < c->n_hist; i++)
        cap += strlen(c->h_text[i] ? c->h_text[i] : "") + 32;
    for (int i = 0; i < c->ntools; i++)
        cap += strlen(c->tools[i].name ? c->tools[i].name : "") +
               strlen(c->tools[i].description ? c->tools[i].description : "") +
               strlen(c->tools[i].spec ? c->tools[i].spec : "") + 64;
    char *sysbuf = malloc(cap), *out = malloc(cap);
    if (!sysbuf || !out) { free(sysbuf); free(out); free(msgs); free(rules); return NULL; }

    size_t sn = 0;
    sysbuf[0] = 0;
    if (c->sys && *c->sys) {
        int k = snprintf(sysbuf, cap, "%s", c->sys);
        if (k > 0 && (size_t)k < cap) sn = (size_t)k;
    }
    if (rules) {
        int k = snprintf(sysbuf + sn, cap - sn, "%s%s", sn ? "\n\n" : "", rules);
        if (k > 0 && (size_t)k < cap - sn) sn += (size_t)k;
    }
    if (summary && *summary) {
        int k = snprintf(sysbuf + sn, cap - sn,
                         "%sEarlier conversation (compressed; keep the facts, "
                         "file names and open tasks):%s", sn ? "\n\n" : "", summary);
        if (k > 0 && (size_t)k < cap - sn) sn += (size_t)k;
    }
    int nm = 0;
    if (sn) msgs[nm++] = (ChatMsg){ "system", sysbuf };
    for (int i = keep_from; i < c->n_hist; i++)
        msgs[nm++] = (ChatMsg){ c->h_role[i], c->h_text[i] };
    if (user) msgs[nm++] = (ChatMsg){ "user", user };
    if (chat_prompt_mode(msgs, nm, c->tools, c->ntools,
                         c->cmode ? c->cmode : CHAT_MODE_QWEN,
                         chat_think_arg(c), out, cap) < 0) {
        free(sysbuf); free(out); free(msgs); free(rules); return NULL;
    }
    free(sysbuf);
    free(msgs);
    free(rules);
    return out;
}

// First history entry to keep verbatim: newest first, bounded by bytes and by
// COMPACT_KEEP_MSGS. Never returns below summary_upto (already compressed).
static int compact_keep_from(const Chat *c, size_t budget) {
    int from = c->n_hist;
    size_t bytes = 0;
    for (int kept = 0; from > 0 && kept < COMPACT_KEEP_MSGS; kept++) {
        size_t len = strlen(c->h_text[from - 1] ? c->h_text[from - 1] : "");
        if (bytes + len > budget) break;
        bytes += len;
        from--;
    }
    if (from < c->summary_upto) from = c->summary_upto;
    // A tool result without its call in front is meaningless; let the digest
    // cover it instead of starting the kept window on a dangling response.
    while (from < c->n_hist && c->h_role[from] && !strcmp(c->h_role[from], "tool"))
        from++;
    return from;
}

static int compact_tokens(Chat *c, const char *text) {
    if (c->rem) return remote_token_count(c->rem, text);
    int ctx = rt_n_ctx(c->rt);
    if (ctx <= 0) return -1;
    int *ids = malloc(sizeof(int) * (size_t)ctx);
    if (!ids) return -1;
    int n = rt_encode(c->rt, text, ids, ctx);
    free(ids);
    return n;
}

// Build a compacted prompt for `user`, reset the runtime so generate() will
// prefill it, and commit the new digest. Returns NULL when nothing fits (the
// caller then falls back to the normal prompt). `after` is the new token count.
char *compact_build(Chat *c, const char *user, int *after) {
    int ctx = chat_ctx(c);
    if (ctx <= 0) return NULL;
    int before = chat_pos(c);
    size_t keep_bytes = (size_t)ctx * 4 * 35 / 100;
    size_t sum_bytes = (size_t)ctx * 4 * 15 / 100;
    if (keep_bytes < 256) keep_bytes = 256;
    if (sum_bytes < 256) sum_bytes = 256;
    int soft = ctx - ctx / 4;    // leave a quarter of the window for the reply
    int hard = ctx * 80 / 100;   // still below the trigger, so no immediate refold
    int drop_all = 0;

    for (int attempt = 0; attempt < 6; attempt++) {
        int target = attempt < 3 ? soft : hard;
        int keep_from = drop_all ? c->n_hist : compact_keep_from(c, keep_bytes);
        char *sum = compact_digest(c, c->summary_upto, keep_from, sum_bytes);
        char *out = sum ? compact_render(c, sum, keep_from, user) : NULL;
        int n = out ? compact_tokens(c, out) : -1;
        // A rebuild that leaves more tokens than the live state is not a
        // compaction; shrink the budgets and fold more instead.
        if (out && n > 0 && n <= target && n < before) {
            // Map the first kept message to its journal record before the
            // in-memory prefix is dropped: /resume needs to know where the
            // verbatim segment after the boundary starts. The live history is
            // the suffix of the journal's visible records, so walk back from
            // the newest visible record instead of scanning the whole file for
            // one ordinal.
            int keep_record = -1;
            if (c->log && keep_from < c->n_hist) {
                int back = c->n_hist - keep_from - 1;
                keep_record = slog_visible_back(c->log, back);
            }
            free(c->summary);
            c->summary = sum;
            // The digest now covers [0, keep_from): drop those strings so the
            // history is bounded by the verbatim window, not by uptime.
            hist_drop_prefix(c, keep_from);
            c->summary_upto = 0;
            c->compactions++;
            // The journal keeps the originals; mark the boundary with an empty
            // service record and keep the digest in the sidecar instead.
            if (c->log) {
                if (slog_append(c->log, SLOG_ROLE_COMPACT, "") == 0) {
                    int marker_idx = slog_count(c->log) - 1;
                    if (!c->paged) c->view_end = slog_count(c->log);
                    if (keep_record < 0) keep_record = marker_idx + 1;
                    const char *jp = slog_path(c->log);
                    if (jp)
                        (void)slog_compact_append(jp, marker_idx, keep_record,
                                                  c->compactions, sum);
                } else {
                    slog_close(c->log);
                    c->log = NULL;
                    c->paged = 0;
                }
            }
            if (c->rem) remote_reset(c->rem);
            else rt_reset(c->rt);
            c->started = 1;
            c->mode_dirty = 0;
            if (after) *after = n;
            return out;
        }
        free(sum);
        free(out);
        if (keep_bytes > 256) keep_bytes = keep_bytes / 2 < 256 ? 256 : keep_bytes / 2;
        else if (sum_bytes > 256) sum_bytes = sum_bytes / 2 < 256 ? 256 : sum_bytes / 2;
        else if (!drop_all) drop_all = 1;
        else break;
    }
    return NULL;
}

// Keep the tool responses fed back to the model inside the remaining window.
// The limit is deliberately pessimistic (3 bytes per token): cutting a result
// a little too eagerly is better than a prefill that does not fit. Turn
// boundaries compact history, but a single large read can still overflow the
// current turn, before the next boundary is reached.
void trim_tool_results(Chat *c, char **res, int n) {
    if (n <= 0) return;
    int ctx = chat_ctx(c), pos = chat_pos(c);
    if (ctx <= 0) return;
    int reserve = ctx / 10;
    if (reserve < 64) reserve = 64;
    long avail = (long)(ctx - pos - reserve) * 3;
    if (avail < 0) avail = 0;
    size_t total = 0;
    for (int i = 0; i < n; i++) total += strlen(res[i] ? res[i] : "");
    while ((long)total > avail) {
        int big = -1;
        size_t bl = 64;                 // do not bother trimming tiny strings
        for (int i = 0; i < n; i++) {
            size_t l = strlen(res[i] ? res[i] : "");
            if (l > bl) { bl = l; big = i; }
        }
        if (big < 0) break;
        size_t over = (size_t)((long)total - avail);
        size_t want = bl > over + 64 ? bl - over : 64;
        want = utf8_floor(res[big], want);
        if (want >= bl) break;
        static const char note[] = "\n[... tool output truncated to fit the context]";
        char *nw = malloc(want + sizeof note);
        if (!nw) break;
        memcpy(nw, res[big], want);
        memcpy(nw + want, note, sizeof note);
        total = total - bl + strlen(nw);
        free(res[big]);
        res[big] = nw;
    }
    if ((long)total > avail) {
        // Still over (many results, almost no window): hard-cap every one.
        size_t each = avail > 0 ? (size_t)avail / (size_t)n : 0;
        for (int i = 0; i < n; i++) {
            size_t l = strlen(res[i] ? res[i] : "");
            if (l <= each) continue;
            size_t cut = utf8_floor(res[i], each);
            char *nw = malloc(cut + 1);
            if (!nw) continue;
            memcpy(nw, res[i], cut);
            nw[cut] = 0;
            free(res[i]);
            res[i] = nw;
        }
    }
}

static int tok_one(Runtime *rt, const char *s) {
    int id = -1;
    return rt_encode(rt, s, &id, 1) == 1 ? id : -1;
}

// Load the CLIP engine once and verify it matches the runtime vocabulary and
// embedding width. The image is encoded later, at feed time, so the same engine
// serves --image, view_image and screenshot.
static int is_engine_path(const char *model) {
    return model && (!strncmp(model, "llama://", 8) ||
                     !strncmp(model, "cloud://", 8) ||
                     !strncmp(model, "http://", 7) ||
                     !strncmp(model, "https://", 8));
}

int vision_init(Chat *c) {
    if (c->vis) return 0;
    if (!c->mmproj[0]) {
        const char *env = getenv("KEPLER_VISION_MMPROJ");
        const char *explicit = env && *env ? env : NULL;
        char why[512] = "";
        int mdim = is_engine_path(c->model) ? -1 : vision_peek_model_dim(c->model);
        if (vision_find_for_model(c->model, mdim, explicit,
                                  c->mmproj, sizeof c->mmproj,
                                  why, sizeof why) != 0) {
            snprintf(c->last_err, sizeof c->last_err, "%s",
                     why[0] ? why : "no compatible vision projector found");
            chat_log("[vision: %s]\n", c->last_err);
            return -1;
        }
    }
    c->vis = vision_load(c->mmproj);
    if (!c->vis) {
        snprintf(c->last_err, sizeof c->last_err, "vision: %s: %s",
                 c->mmproj, vision_error());
        chat_log("[%s]\n", c->last_err);
        return -1;
    }
    int dim = vision_text_dim(c->vis);
    int want = rt_n_embd(c->rt);
    if (dim != want) {
        char msg[512];
        snprintf(msg, sizeof msg,
                 "%s: mmproj output %d != model embedding %d; switch to a "
                 "matching model with /model or pass a matching --mmproj FILE",
                 c->mmproj, dim, want);
        snprintf(c->last_err, sizeof c->last_err, "vision: %s", msg);
        chat_log("[vision: %s]\n", msg);
        vision_free(c->vis); c->vis = NULL;
        return -1;
    }
    const int g4 = rt_is_gemma4(c->rt);
    const int vis_g4 = vision_arch(c->vis) == VISION_ARCH_GEMMA4V;
    if (g4 != vis_g4) {
        snprintf(c->last_err, sizeof c->last_err,
                 "vision: %s: projector architecture does not match %s",
                 c->mmproj, g4 ? "Gemma 4" : "Qwen3.5-VL");
        chat_log("[%s]\n", c->last_err);
        vision_free(c->vis); c->vis = NULL;
        return -1;
    }
    if (g4 ? (tok_one(c->rt, "<|image>") < 0 || tok_one(c->rt, "<image|>") < 0)
           : (tok_one(c->rt, "<|image_pad|>") < 0 ||
              tok_one(c->rt, "<|vision_start|>") < 0 ||
              tok_one(c->rt, "<|vision_end|>") < 0)) {
        snprintf(c->last_err, sizeof c->last_err,
                 "vision: tokenizer has no vision tokens; not a VL model");
        chat_log("[%s]\n", c->last_err);
        vision_free(c->vis); c->vis = NULL;
        return -1;
    }
    return 0;
}

