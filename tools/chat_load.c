// chat_load.c — opening the model/runtime for a Chat session.
//
// Shared by the synchronous startup (one-shot, voice, non-TTY) and the
// background TUI worker, so a model picked after the UI is up goes through
// the same resident-engine handoff, vision projector discovery and dialect
// detection as `kepler chat -m ...`.
#include "chat_internal.h"
#include "chat_engine.h"
#include "agent_tools.h"
#include "clocksub.h"
#include "config.h"
#include "runtime.h"
#include "vision.h"
#include "vision_find.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

int chat_model_ready(const Chat *c) {
    return c && (c->rt || c->rem);
}

static int engine_url(const char *m) {
    return m && (!strncmp(m, "llama://", 8) || !strncmp(m, "cloud://", 8) ||
                 !strncmp(m, "http://", 7) || !strncmp(m, "https://", 8));
}

// Swallow the tokens of the throwaway warmup reply.
static int warm_discard_sink(void *ud, const char *piece, size_t n) {
    (void)ud; (void)piece; (void)n;
    return 0;
}

// Run the first-turn system block through the engine right after the model is
// up, so the engine's KV (and its disk prefix cache) already holds it before
// the user's first request. The prompt comes from make_turn_prompt() — the
// very function the real first turn uses — so the bytes before the user
// message (system prompt, mode rules, spoken style, tool schemas) are
// identical and the engine reuses them. The reply is one token and discarded.
static void remote_warm_prefix(Chat *c, const char *url) {
    if (!c || !url || !*url || c->raw) return;
    // Only the resident engine managed by Chat: it keeps the model and its KV
    // and has the disk prefix cache. A plain URL might point at a server
    // without one, or at a cloud gateway that bills every call.
    if (strncmp(url, "llama://", 8) != 0) return;
    const char *colon = strrchr(url, ':');
    if (!colon || atoi(colon + 1) <= 0) return;
    int old_no_engram = c->no_engram_auto;
    c->no_engram_auto = 1;
    char *prompt = make_turn_prompt(c, "hi", 1);
    c->no_engram_auto = old_no_engram;
    if (!prompt) return;

    char rerr[256] = "";
    Remote *w = remote_open(url, rerr, sizeof rerr);
    if (w) {
        char werr[256] = "";
        (void)remote_generate(w, prompt, 1, 0.0f, 0, 1.0f, 0.0f, 1.0f, 0,
                              c->sp.seed, warm_discard_sink, NULL, NULL, NULL,
                              NULL, NULL, NULL, NULL, werr, sizeof werr);
        remote_close(w);
    }
    free(prompt);
}

// Re-run the system-block warmup for the model a Chat already has open. The
// async worker and in-place engine reloads call this after a successful load;
// tools must already be bound for c->mode (mcp_sync() does that).
void chat_remote_warmup(Chat *c) {
    if (!c) return;
    char url[PATH_MAX];
    url[0] = 0;
    chat_lock();
    if (c->rem) snprintf(url, sizeof url, "%s", remote_url(c->rem));
    chat_unlock();
    if (url[0]) remote_warm_prefix(c, url);
}

int chat_open_model(Chat *c, const char *want, int ctx, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!c || !want || !*want) {
        if (err && errcap) snprintf(err, errcap, "no model selected");
        return -1;
    }
    char model[PATH_MAX], engine_model[PATH_MAX] = "";
    snprintf(model, sizeof model, "%s", want);
    char old_model[PATH_MAX];
    snprintf(old_model, sizeof old_model, "%s", c->model ? c->model : "");
    int old_ctx = c->ctx > 0 ? c->ctx : chat_ctx(c);
    engine_model[0] = 0;
    int is_engine = engine_url(model);
    int eport = 0;

    // A running `kepler serve` owns the model and VRAM. A local path inside
    // its model directory is handed to it; explicit URLs stay direct.
    if (!is_engine && c->auto_engine) {
        char mdir[1024];
        int p = chat_engine_running(mdir, sizeof mdir);
        if (p > 0 && chat_engine_model_ok(model, mdir)) {
            char eres[PATH_MAX] = "", eerr[512] = "";
            if (chat_engine_load(p, model, ctx, eres, sizeof eres,
                                 eerr, sizeof eerr) != 0) {
                if (old_model[0]) {
                    char rst[PATH_MAX] = "", ierr[256] = "";
                    (void)chat_engine_load(p, old_model, old_ctx, rst, sizeof rst,
                                           ierr, sizeof ierr);
                }
                if (err && errcap)
                    snprintf(err, errcap, "engine load failed: %s",
                             eerr[0] ? eerr : "load failed");
                return -1;
            }
            snprintf(engine_model, sizeof engine_model, "%s", eres[0] ? eres : model);
            snprintf(model, sizeof model, "llama://127.0.0.1:%d", p);
            eport = p;
            is_engine = 1;
        }
    }

    if (!is_engine && ctx <= 0) {
        const char *gl = getenv("KLLM_GPU_LAYERS");
        if (gl && *gl) c->kc.n_gpu_layers = atoi(gl);
        c->kc.ctx = 0;
        kc_ctx_auto(model, &c->kc);
        ctx = c->kc.ctx;
    }

    if (!is_engine) {
        model_vision_env(c, model);
    }

    if (is_engine) {
        char rerr[256] = "";
        Remote *rem = remote_open(model, rerr, sizeof rerr);
        if (!rem) {
            char mn[128];
            model_short_name(want, mn, sizeof mn);
            if (old_model[0] && c->rem) {
                char rst[PATH_MAX] = "", ierr[256] = "";
                (void)chat_engine_load(eport, old_model, old_ctx, rst, sizeof rst,
                                       ierr, sizeof ierr);
            }
            if (err && errcap)
                snprintf(err, errcap, "cannot use engine %s: %s", mn,
                         rerr[0] ? rerr : "unreachable");
            return -1;
        }
        // The new connection is open: release the old local runtime or
        // remote transport only now, so a failed load keeps what worked.
        chat_lock();
        if (c->rem) remote_close(c->rem);
        if (c->rt) { rt_free(c->rt); c->rt = NULL; }
        remote_set_interrupt(&g_intr);
        c->rem = rem;
        c->ctx = remote_ctx(rem);
        c->cmode = CHAT_MODE_QWEN;
        c->engine_port = eport;
        chat_unlock();
    } else {
        // A local model owns the card, so the previous runtime must go before
        // the new tensors are allocated. Detach under the lock first so a
        // concurrent /status never dereferences a freed runtime.
        chat_lock();
        Runtime *old = c->rt;
        Remote *old_rem = c->rem;
        c->rt = NULL;
        c->rem = NULL;
        c->engine_port = 0;
        vision_free(c->vis);
        c->vis = NULL;
        chat_unlock();
        if (old) rt_free(old);
        if (old_rem) remote_close(old_rem);
        chat_speak_stop();
        chat_speak_wait();
        Runtime *nrt = rt_new(model, ctx);
        if (!nrt) {
            const char *le = rt_last_error();
            // A failed switch restores the previous local model when it can.
            if (old_model[0] && !engine_url(old_model)) {
                model_vision_env(c, old_model);
                Runtime *rst = rt_new(old_model, old_ctx > 0 ? old_ctx : 0);
                if (rst) {
                    int cm = CHAT_MODE_GENERIC;
                    ChatMsg probe[1] = { { "user", "hi" } };
                    char pb[4096];
                    if (rt_chat_prompt(rst, probe, 1, pb, sizeof pb, 0) > 0)
                        cm = chat_detect_mode(pb);
                    chat_lock();
                    c->rt = rst;
                    c->ctx = rt_n_ctx(rst);
                    c->cmode = cm;
                    chat_unlock();
                }
            }
            if (err && errcap)
                snprintf(err, errcap, "%s",
                         le && *le ? le : "failed to load model");
            return -1;
        }
        int cm = CHAT_MODE_GENERIC;
        ChatMsg probe[1] = { { "user", "hi" } };
        char pb[4096];
        if (rt_chat_prompt(nrt, probe, 1, pb, sizeof pb, 0) > 0)
            cm = chat_detect_mode(pb);
        chat_lock();
        c->rt = nrt;
        c->ctx = rt_n_ctx(nrt);
        c->cmode = cm;
        chat_unlock();
    }

    char *nm = strdup(engine_model[0] ? engine_model : model);
    chat_lock();
    if (nm) { free(c->model); c->model = nm; }
    c->started = 0;
    c->last_err[0] = 0;
    c->snap_off = 0;
    c->snap_fail = 0;
    c->snap_turn = c->turn_no;
    if (c->rt) rt_seed(c->rt, c->sp.seed);
    chat_unlock();

    if (c->raw && c->think) {
        if (ui_on())
            chat_log("[think ignored with raw: no template to open it]\n");
        else
            fprintf(stderr, "chat: --think is ignored with --raw (no template to open it)\n");
        c->think = 0;
    }
    if (c->raw && c->mode != MODE_CHAT) {
        if (ui_on())
            chat_log("[raw ignores the chat template; tools are unavailable]\n");
        else
            fprintf(stderr, "chat: --raw ignores the chat template; tools are unavailable in this turn\n");
        c->mode = MODE_CHAT;
    }
    if (c->rem && c->raw) {
        if (ui_on())
            chat_log("[engine: --raw is not available; using ChatML]\n");
        else
            fprintf(stderr, "chat: --raw is not available with a remote engine; using ChatML\n");
        c->raw = 0;
    }
    if ((c->cfg.speak || c->cfg.speak_auto) && c->rt && rt_gpu_active(c->rt)) {
        const char *tg = getenv("KEPLER_TTS_GPU");
        int tts_gpu = tg && *tg && *tg != '0';
        if (tts_gpu)
            chat_log("[speak: LLM and TTS share the card; if synthesis runs out "
                     "of VRAM, use --place voice_cpu or a remote/CPU model]\n");
    }
    return 0;
}
