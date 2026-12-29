// chat_voice.c — microphone input for `chat --mic`.
//
// Recording uses audio_capture (arecord/parec child, energy VAD, WAV).
// Transcription uses the native ASR engine (src/asr.c) when its model is
// installed, otherwise an external command from chat.conf, KEPLER_ASR_CMD or
// the `kepler-asr` wrapper.
#include "chat_internal.h"
#include "kl_platform.h"
#include "audio_capture.h"
#include "asr.h"
#include "gpu.h"
#include "vad.h"
#include "phrase.h"
#include "presence.h"
#include "speaker.h"
#include "voice_profile.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Status lines follow the configured interface language, like the rest of
// chat's chrome. Commands and environment variables stay English.
static int voice_ru(const ChatConfig *cfg) {
    return cfg && (!strcmp(cfg->lang, "ru") || !strcmp(cfg->lang, "russian"));
}

// Last full-pass ASR confidence and the text the agent recently spoke (for
// echo rejection: a phrase that mostly repeats the playback is not a command).
static float g_last_asr_lp;
static char g_said[8192];
static KlMutex *g_said_mu;

void chat_voice_note_said(const char *text) {
    if (!text || !*text) return;
    if (!g_said_mu) g_said_mu = kl_mutex_new();
    if (!g_said_mu) return;
    kl_mutex_lock(g_said_mu);
    size_t add = strlen(text);
    if (add >= sizeof g_said - 1) {
        memcpy(g_said, text + add - (sizeof g_said - 1), sizeof g_said - 1);
        g_said[sizeof g_said - 1] = 0;
    } else {
        size_t cur = strlen(g_said);
        if (cur + add + 2 > sizeof g_said) {
            size_t keep = sizeof g_said - add - 2;
            memmove(g_said, g_said + cur - keep, keep);
            g_said[keep] = 0;
            char *sp = strchr(g_said, ' ');
            if (sp) memmove(g_said, sp + 1, strlen(sp + 1) + 1);
            cur = strlen(g_said);
        }
        if (cur && g_said[cur - 1] != ' ') g_said[cur++] = ' ';
        memcpy(g_said + cur, text, add);
        g_said[cur + add] = 0;
    }
    kl_mutex_unlock(g_said_mu);
}

const char *chat_voice_said_text(void) {
    static _Thread_local char copy[sizeof g_said];
    if (!g_said_mu) return "";
    kl_mutex_lock(g_said_mu);
    memcpy(copy, g_said, sizeof copy);
    kl_mutex_unlock(g_said_mu);
    return copy;
}

// Is `name` an executable on PATH? Used to pick up `kepler-asr` without
// requiring the user to export KEPLER_ASR_CMD on every run.
static int on_path(const char *name) {
    return kl_path_find_exe(name, NULL, 0) == 0;
}

// Recogniser command: environment wins over chat.conf, then PATH.
static const char *asr_cmd(const ChatConfig *cfg) {
    const char *cmd = getenv("KEPLER_ASR_CMD");
    if (cmd && *cmd) return cmd;
    if (cfg && cfg->asr_cmd[0]) return cfg->asr_cmd;
    return on_path("kepler-asr") ? "kepler-asr" : NULL;
}

// Push the selected model and download policy into the bridge's environment.
// An explicitly exported variable still wins, so shell experiments are easy.
static void asr_env(const ChatConfig *cfg) {
    const char *m = getenv("KEPLER_ASR_MODEL");
    if ((!m || !*m) && cfg && cfg->asr_model[0])
        kl_env_set("KEPLER_ASR_MODEL", cfg->asr_model);
    if (!getenv("KEPLER_ASR_AUTO_PULL"))
        kl_env_set("KEPLER_ASR_AUTO_PULL", cfg && cfg->asr_auto_pull ? "1" : "0");
}

// Run the recogniser with `suffix` and collect stdout. Returns the trimmed,
// malloc'd output, or NULL.
static char *asr_run(const char *cmd, const char *suffix) {
    char line[4096];
    snprintf(line, sizeof line, "%s %s", cmd, suffix);
#if defined(_WIN32)
    const char *av[] = { "cmd.exe", "/c", line, NULL };
#else
    const char *av[] = { "/bin/sh", "-c", line, NULL };
#endif
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.timeout_ms = 120000;
    spec.max_output = 256 * 1024;
    spec.process_group = 1;
    spec.discard_stderr = 1;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) return NULL;
    if (res.cancelled || res.timed_out || res.term_signal || res.exit_code != 0) {
        kl_process_result_free(&res);
        return NULL;
    }
    if (!res.out || !res.out_len) {
        kl_process_result_free(&res);
        return NULL;
    }
    char *out = res.out;
    res.out = NULL;
    kl_process_result_free(&res);
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                 out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = 0;
    char *s = out;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (s != out) memmove(out, s, strlen(s) + 1);
    if (!*out) { free(out); return NULL; }
    return out;
}

// Native VAD availability. The capture loop still uses the cheap energy VAD
// to end a turn; when the GigaAM VAD model is installed, its exact segmenter
// tightens the finished clip before ASR. Without a model the energy-trimmed
// clip is used unchanged, so `--mic` and hands-free keep working offline.
static VadEngine *g_vad;
static int g_vad_tried;
static char g_vad_err[512];

static VadEngine *native_vad_get(int ru, int log) {
    const char *off = getenv("KEPLER_VAD");
    if (off && (!strcmp(off, "0") || !strcmp(off, "off") ||
                !strcmp(off, "no")))
        return NULL;
    if (!g_vad_tried) {
        g_vad_tried = 1;
        if (!vad_default_model()) return NULL;
        g_vad = vad_open(NULL, g_vad_err, sizeof g_vad_err);
        if (!g_vad && log)
            chat_log(ru ? "[voice: нативный VAD недоступен: %s]\n"
                        : "[voice: native VAD unavailable: %s]\n", g_vad_err);
    }
    return g_vad;
}

// Streaming VAD early endpoint for silence-terminated listening. The energy
// VAD still owns the longer hang fallback; while speaking, blocks are fed
// into a native VadStream and, once the energy VAD reports a real pause, a
// model step confirms the endpoint from the tail probabilities. The pause
// must be long enough for a sentence (or a breath after the wake word), not
// just a short gap between words: an 80 ms probe cut normal phrases in half.
// This trims the fixed fallback when the native model is installed and
// changes nothing when it is not (or with KEPLER_VAD=0).
#define VOICE_EARLY_PROBE_MS 900
#define VOICE_WAKE_PROBE_MS  4000   // hands-free: allow a ~4 s thinking/breath pause
#define VOICE_WAKE_FAST_MS   900    // complete request: hybrid energy+semantic pause
#define VOICE_HANG_MS        1600
#define VOICE_WAKE_HANG_MS   4400
#define VOICE_VAD_WINDOW_MS  2000
#define VOICE_VAD_ENDPOINT_MS 400
#define VOICE_PREROLL_N      8000   // 500 ms before speech onset for ASR
#define VOICE_GATE_HOLD_N    9600   // keep feeding streaming ASR for 600 ms of silence

typedef struct {
    VadStream *stream;
    int failed;
    int min_silence_ms;
} VoiceEarlyVad;

static int voice_early_vad_block(void *ctx, const short *pcm, int n,
                                 int speech, int silence_ms, int fast_ok) {
    VoiceEarlyVad *e = ctx;
    if (!e || !e->stream || e->failed) return 0;
    char err[256] = {0};
    if (vad_stream_push_pcm(e->stream, pcm, n, err, sizeof err)) {
        e->failed = 1;
        return 0;
    }
    int need = e->min_silence_ms > 0 ? e->min_silence_ms : VOICE_EARLY_PROBE_MS;
    if (fast_ok && need > VOICE_WAKE_FAST_MS) need = VOICE_WAKE_FAST_MS;
    if (!speech || silence_ms < need) return 0;
    int r = vad_stream_step(e->stream, err, sizeof err);
    if (r < 0) {
        e->failed = 1;
        return 0;
    }
    return r > 0 && vad_stream_endpoint(e->stream);
}

// Trim leading/trailing silence using the native VAD and return the number of
// speech windows in 32 ms units (the unit of the phrase noise filter).
static int native_vad_trim(AudioClip *clip, const ChatConfig *cfg) {
    if (!clip || clip->n <= 0 || clip->rate != 16000) return 0;
    VadEngine *v = native_vad_get(voice_ru(cfg), 1);
    if (!v) return 0;
    VadResult r;
    char err[512] = {0};
    if (vad_detect_pcm(v, clip->pcm, clip->n, NULL, &r, err, sizeof err)) {
        chat_log(voice_ru(cfg) ? "[voice: ошибка нативного VAD: %s]\n"
                               : "[voice: native VAD error: %s]\n", err);
        return 0;
    }
    int windows = 0;
    int step = vad_engine_step_samples(v);
    if (r.nprobs > 0 && step > 0) {
        int sp = phrase_speech_windows(r.probs, r.nprobs, 0.5f);
        windows = (sp * step + 511) / 512;
    }
    if (r.nspans > 0) {
        int start = r.spans[0].start;
        int end = r.spans[r.nspans - 1].end;
        if (start < 0) start = 0;
        if (end > clip->n) end = clip->n;
        if (end > start && (start > 0 || end < clip->n)) {
            memmove(clip->pcm, clip->pcm + start,
                    (size_t)(end - start) * sizeof *clip->pcm);
            clip->n = end - start;
        }
    }
    vad_result_free(&r);
    return windows;
}

// Speaker identity (CAM++) for every captured clip. Restricted mode
// (--voice / voice_only) still prefers the requested profile, but other
// speakers are heard too: a known person keeps their own profile and an
// unknown voice gets a provisional guest-N profile committed with the clip.
// Identification also feeds speaker-scoped memory, adaptive centroid updates
// and the dialog enrollment buffer.
static SpeakerEngine *g_voice_spk;
static int g_voice_spk_tried;
static KlMutex *g_voice_spk_mu;
static KlMutex *g_speaker_state_mu;
static int g_speaker_state_once;
static void speaker_state_init(void) {
    g_speaker_state_mu = kl_mutex_new();
}
static KlMutex *speaker_state_mu(void) {
    kl_once(&g_speaker_state_once, speaker_state_init);
    return g_speaker_state_mu;
}
static ChatVoiceSpeaker g_last_speaker;

void chat_voice_last_speaker(ChatVoiceSpeaker *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    KlMutex *mu = speaker_state_mu();
    if (!mu) return;
    kl_mutex_lock(mu);
    *out = g_last_speaker;
    kl_mutex_unlock(mu);
}

// Publish the current voice identity to the shared presence snapshot so the
// scheduler and tools can gate speaker-addressed reminders while the chat
// process is alive. A cleared speaker keeps the last identified name but marks
// the turn as no longer speaking.
static void presence_sync_voice(const ChatVoiceSpeaker *sp) {
    PresenceVoice v;
    memset(&v, 0, sizeof v);
    if (sp && sp->valid) {
        v.speaking = 1;
        v.identified = sp->identified;
        snprintf(v.name, sizeof v.name, "%s", sp->identified ? sp->name : "");
        snprintf(v.role, sizeof v.role, "%s",
                 sp->identified && sp->role[0] ? sp->role : "member");
        v.score = sp->score;
        (void)presence_write_voice(&v, NULL, 0);
        return;
    }
    PresenceSnapshot s;
    if (presence_read(&s, NULL, 0) != 0) return;
    if (!s.voice.updated_ms && !s.voice.name[0]) return;
    v = s.voice;
    v.speaking = 0;
    (void)presence_write_voice(&v, NULL, 0);
}

void chat_set_voice_speaker(Chat *c, const ChatVoiceSpeaker *sp) {
    if (!c) return;
    presence_sync_voice(sp);
    if (!sp) {
        memset(c->speaker_name, 0, sizeof c->speaker_name);
        memset(c->speaker_role, 0, sizeof c->speaker_role);
        c->speaker_score = 0;
        c->speaker_voice = c->speaker_identified = 0;
        c->speaker_owner_exists = 0;
        c->speaker_provisional = 0;
        return;
    }
    snprintf(c->speaker_name, sizeof c->speaker_name, "%s", sp->name);
    snprintf(c->speaker_role, sizeof c->speaker_role, "%s", sp->role);
    c->speaker_score = sp->score;
    c->speaker_voice = sp->valid;
    c->speaker_identified = sp->identified;
    c->speaker_owner_exists = sp->owner_exists;
    c->speaker_provisional = sp->provisional;
}

typedef struct {
    ChatVoiceSpeaker spk;
    float *emb;
    int dim;
} VoiceClipId;

static void voice_clip_id_free(VoiceClipId *id) {
    if (!id) return;
    free(id->emb);
    id->emb = NULL;
    id->dim = 0;
}

// Identify the clip's speaker. Sets *deny=1 when the restricted gate rejects
// it. Keeps the embedding in `id` so commit can adapt the centroid or buffer
// an unknown voice only after the transcript survives noise/echo filtering.
static void voice_identity_eval(const AudioClip *clip, const ChatConfig *cfg,
                                int ru, VoiceClipId *id, int *deny) {
    memset(id, 0, sizeof *id);
    if (deny) *deny = 0;
    const int restricted = cfg && cfg->voice_only[0];
    const char *want = restricted ? cfg->voice_only : "";
    if (!clip || !clip->pcm || clip->n <= 0) {
        if (restricted) {
            chat_log(ru ? "[voice: нужен голос «%s», речь не записана]\n"
                        : "[voice: voice '%s' required, no speech captured]\n",
                     want);
            if (deny) *deny = 1;
        }
        return;
    }
    char err[512] = {0};
    VoiceBook *book = voice_book_load(err, sizeof err);
    if (!book) {
        if (restricted) {
            chat_log(ru ? "[voice: профили голосов: %s]\n"
                        : "[voice: voice profiles: %s]\n", err);
            if (deny) *deny = 1;
        }
        return;
    }
    const char *owner = voice_book_owner(book);
    id->spk.owner_exists = owner && *owner;
    if (!g_voice_spk_mu) g_voice_spk_mu = kl_mutex_new();
    if (!g_voice_spk_mu) {
        if (restricted) {
            chat_log(ru ? "[voice: нет памяти для доступа по голосу]\n"
                        : "[voice: out of memory for voice access]\n");
            if (deny) *deny = 1;
        }
        voice_book_free(book);
        return;
    }
    kl_mutex_lock(g_voice_spk_mu);
    if (!g_voice_spk_tried) {
        g_voice_spk_tried = 1;
        char oerr[256] = {0};
        g_voice_spk = speaker_open(NULL, oerr, sizeof oerr);
        if (!g_voice_spk && restricted) err[0] = 0, snprintf(err, sizeof err,
                                                            "%s", oerr);
    }
    if (!g_voice_spk) {
        kl_mutex_unlock(g_voice_spk_mu);
        if (restricted) {
            chat_log(ru ? "[voice: модель говорящего недоступна: %s]\n"
                        : "[voice: speaker model unavailable: %s]\n",
                     err[0] ? err : "not installed");
            if (deny) *deny = 1;
        }
        voice_book_free(book);
        return;
    }
    int dim = speaker_dim(g_voice_spk);
    float *emb = dim > 0 ? calloc((size_t)dim, sizeof *emb) : NULL;
    int rc = emb ? speaker_embed(g_voice_spk, clip->pcm, clip->n, emb,
                                 err, sizeof err) : -1;
    kl_mutex_unlock(g_voice_spk_mu);
    if (rc || !emb) {
        free(emb);
        if (restricted) {
            chat_log(ru ? "[voice: не удалось проверить голос: %s]\n"
                        : "[voice: cannot verify voice: %s]\n",
                     err[0] ? err : "embedding failed");
            if (deny) *deny = 1;
        }
        voice_book_free(book);
        return;
    }
    // threshold 0.6, runner-up margin 0.05 (bormotograf)
    float score = -2.0f;
    int who = voice_book_identify_ex(book, emb, dim, 0.6f, 0.05f, &score);
    id->spk.score = score;
    if (who >= 0) {
        const char *name = voice_book_unique_name(book, who);
        const char *role = name ? voice_book_role(book, name) : NULL;
        if (name && *name) {
            snprintf(id->spk.name, sizeof id->spk.name, "%s", name);
            snprintf(id->spk.role, sizeof id->spk.role, "%s",
                     role && *role ? role : "member");
            id->spk.identified = 1;
            id->spk.provisional = voice_profile_is_guest_name(name);
        }
    }
    id->emb = emb;
    id->dim = dim;
    if (restricted) {
        if (!id->spk.owner_exists) {
            // First run: no owner profile yet. Let the speaker through so the
            // dialog can enroll them instead of failing closed with no path
            // to enrollment.
            static int first_run_logged;
            if (!first_run_logged) {
                first_run_logged = 1;
                chat_log(ru ? "[voice: профиль главного говорящего ещё не "
                              "записан; попросите ассистента запомнить ваш голос]\n"
                            : "[voice: no owner voice profile yet; ask the "
                              "assistant to enroll your voice]\n");
            }
        } else if (!id->spk.identified ||
                   strcmp(id->spk.name, want) != 0) {
            // Other household/person speakers are still heard. A known
            // person keeps their own identity; an unknown voice becomes a
            // provisional guest profile in voice_identity_commit.
            static int mismatch_logged;
            if (!mismatch_logged) {
                mismatch_logged = 1;
                chat_log(ru ? "[voice: голос не совпадает с профилем «%s»; "
                              "слышу его как отдельного пользователя]\n"
                            : "[voice: speaker does not match profile '%s'; "
                              "hearing them as a separate user]\n",
                         want);
            }
        }
    }
    voice_book_free(book);
}

// Commit an accepted clip: publish the identity for the upcoming turn, adapt
// the matched centroid asynchronously for confident matches, create a
// provisional guest-N voice profile for a new speaker, or buffer an ambiguous
// voice for later dialog enrollment. Rejected clips are discarded.
static void voice_identity_commit(VoiceClipId *id, int accepted) {
    ChatVoiceSpeaker spk;
    memset(&spk, 0, sizeof spk);
    if (accepted && id) {
        spk = id->spk;
        spk.valid = 1;
        if (!(spk.identified && spk.name[0]) && id->emb && id->dim > 0) {
            char gname[64] = "", grole[16] = "", gerr[256] = "";
            int grc = voice_profile_auto_guest(id->emb, id->dim, gname,
                                               sizeof gname, grole,
                                               sizeof grole, gerr,
                                               sizeof gerr);
            if (grc == 0 && gname[0]) {
                snprintf(spk.name, sizeof spk.name, "%s", gname);
                snprintf(spk.role, sizeof spk.role, "%s",
                         grole[0] ? grole : "guest");
                spk.identified = 1;
                spk.provisional = voice_profile_is_guest_name(gname);
            }
        }
    }
    KlMutex *mu = speaker_state_mu();
    if (mu) {
        kl_mutex_lock(mu);
        g_last_speaker = spk;
        kl_mutex_unlock(mu);
    }
    if (accepted && id && id->emb && id->dim > 0) {
        if (id->spk.identified && id->spk.name[0]) {
            // Only confident, unambiguous matches move the centroid; low
            // confidence stays an anchor so enrollment does not drift.
            if (id->spk.score >= 0.65f)
                voice_profile_adapt_async(id->spk.name, id->emb, id->dim, 0.1f);
        } else if (!spk.identified) {
            // Ambiguous/failed auto-profiling: keep the sample for dialog
            // enrollment if the speaker gives their name.
            voice_profile_note_embedding(id->emb, id->dim);
        }
    }
    voice_clip_id_free(id);
}

// Native ASR availability and one shared engine for the process. Opening it
// on first use keeps startup cheap; the streaming worker uses the same engine
// after binding the GPU context to its own thread.
static AsrEngine *g_native;
static int g_native_tried;
static char g_native_err[512];

static int native_wanted(const ChatConfig *cfg) {
    const char *nat = getenv("KEPLER_ASR_NATIVE");
    if (nat && (!strcmp(nat, "0") || !strcmp(nat, "off") || !strcmp(nat, "no")))
        return 0;
    if (getenv("KEPLER_ASR_CMD") || (cfg && cfg->asr_cmd[0]))
        return 0;                       // explicit external command wins
    if (nat && *nat) return 1;          // =1: force native even if discovery fails
    return asr_default_model() != NULL;
}

static AsrEngine *native_get(const ChatConfig *cfg, int ru, int log) {
    if (!native_wanted(cfg)) return NULL;
    if (!g_native_tried) {
        g_native_tried = 1;
        if (log)
            chat_log("[voice: %s]\n", ru
                     ? "открываю нативный ASR (свои ядра, медленный CPU-эталон)..."
                     : "opening native ASR (own kernels, slow CPU baseline)...");
        g_native = asr_open(NULL, NULL, NULL, g_native_err, sizeof g_native_err);
        if (!g_native && log)
            chat_log(ru ? "[voice: нативный ASR недоступен: %s]\n"
                        : "[voice: native ASR unavailable: %s]\n", g_native_err);
    }
    return g_native;
}

// Transcribe an existing WAV through the configured recogniser.
char *chat_voice_transcribe(const char *wav, const ChatConfig *cfg) {
    const int ru = voice_ru(cfg);
    chat_log("[voice: %s...]\n", ru ? "распознаю" : "recognizing");
    if (native_wanted(cfg)) {
        AsrEngine *native = native_get(cfg, ru, 1);
        if (native) {
            gpu_bind_thread();
            char err[512] = {0};
            char *text = asr_transcribe_wav(native, wav, err, sizeof err);
            if (text) {
                g_last_asr_lp = asr_last_log_prob(native);
                if (*text) chat_log("[voice: %s]\n", text);
                else {
                    chat_log(ru ? "[voice: (пустая расшифровка)]\n"
                                : "[voice: (empty transcript)]\n");
                    free(text); text = NULL;
                }
                return text;
            }
            chat_log(ru ? "[voice: ошибка нативного ASR: %s]\n"
                        : "[voice: native ASR error: %s]\n", err);
            // Fall through to the bridge if one exists.
        }
    }

    const char *cmd = asr_cmd(cfg);
    if (!cmd) {
        chat_log(ru ? "[voice: нет распознавателя; установите kepler-asr, "
                      "задайте asr_cmd в chat.conf или KEPLER_ASR_CMD]\n"
                    : "[voice: no recogniser; install kepler-asr, set asr_cmd in "
                      "chat.conf, or export KEPLER_ASR_CMD]\n");
        return NULL;
    }
    asr_env(cfg);
    char quoted[PATH_MAX + 8];
#if defined(_WIN32)
    snprintf(quoted, sizeof quoted, "\"%s\"", wav);
#else
    snprintf(quoted, sizeof quoted, "'%s'", wav);
#endif
    char *text = asr_run(cmd, quoted);
    if (!text) return NULL;
    g_last_asr_lp = 0.0f;
    chat_log("[voice: %s]\n", text);
    return text;
}

// ---- live (windowed) dictation -------------------------------------------
//
// The capture loop runs on the caller's thread and must keep polling the
// push-to-talk key, so inference runs on a small worker thread. Captured
// blocks go into a queue; the worker feeds the AsrStream and publishes the
// latest cumulative hypothesis under a mutex. The capture loop drains the
// published text on the caller's thread, where updating the terminal/UI is
// safe.

typedef struct {
    AsrEngine *asr;
    int started, failed, quit, finish, done;
    KlThread *th;
    KlMutex *mu;
    KlCond *cv;
    short *q;
    int qn, qcap;
    char *partial;
    char *final_text;
    unsigned gen, seen;
    char err[512];
    void (*on_partial)(void *, const char *);
    void *pctx;
    char wake[64];             // non-empty: gate on streaming partials
    int wake_heard;
} VoiceStream;

// Caller holds `v->mu`. Sticky: once a partial/final matches the wake word,
// later revisions cannot unhear it.
static void voice_stream_mark_wake(VoiceStream *v, const char *text) {
    if (v->wake_heard || !text) return;
    // Empty wake word = active wake session (or an unrestricted listen):
    // every non-empty hypothesis counts as addressed to the assistant.
    if (!v->wake[0] || speech_wake_match(text, v->wake)) v->wake_heard = 1;
}

static int voice_stream_wake_seen(VoiceStream *v) {
    kl_mutex_lock(v->mu);
    int seen = v->wake_heard;
    kl_mutex_unlock(v->mu);
    return seen;
}

// True while the streaming transcript still consists only of the wake word
// (for example "Кеплер," followed by a thinking pause). The early endpoint
// must not end such a turn; the user is about to say the request.
static int voice_stream_wake_only(VoiceStream *v) {
    if (!v->wake[0]) return 0;
    kl_mutex_lock(v->mu);
    char *p = v->partial ? strdup(v->partial) : NULL;
    int heard = v->wake_heard;
    kl_mutex_unlock(v->mu);
    if (!p) return heard;
    int only = speech_wake_match(p, v->wake) != 0;
    char *rest = speech_wake_strip(p, v->wake);
    if (rest) only = 0;
    free(rest);
    free(p);
    return only;
}

// True when the streaming partial already carries a semantically complete
// request after the wake word. The VAD still has to confirm the pause; this
// only chooses between the short hybrid endpoint and the full 4 s fallback.
static int voice_stream_request_complete(VoiceStream *v) {
    if (!v || !v->wake[0]) return 0;
    kl_mutex_lock(v->mu);
    char *p = v->partial ? strdup(v->partial) : NULL;
    kl_mutex_unlock(v->mu);
    if (!p) return 0;
    int complete = speech_request_complete(p, v->wake);
    free(p);
    return complete;
}

static void *voice_stream_worker(void *arg) {
    VoiceStream *v = arg;
    gpu_bind_thread();
    char err[512] = {0};
    AsrStream *st = asr_stream_open(v->asr, err, sizeof err);
    if (!st) {
        kl_mutex_lock(v->mu);
        snprintf(v->err, sizeof v->err, "%s", err);
        v->failed = 1;
        v->done = 1;
        kl_mutex_unlock(v->mu);
        return NULL;
    }
    for (;;) {
        kl_mutex_lock(v->mu);
        while (!v->quit && v->qn == 0)
            kl_cond_wait(v->cv, v->mu);
        if (v->qn == 0) {
            kl_mutex_unlock(v->mu);
            break;
        }
        int n = v->qn;
        int prc = asr_stream_push(st, v->q, n);
        v->qn = 0;
        if (prc) {
            snprintf(v->err, sizeof v->err, "asr: oom");
            v->failed = 1;
        }
        int failed = v->failed;
        int run = !failed && asr_stream_ready(st, 0);
        kl_mutex_unlock(v->mu);
        if (failed) break;
        if (!run) continue;
        err[0] = 0;
        char *txt = asr_stream_update(st, 0, err, sizeof err);
        if (!txt) {
            kl_mutex_lock(v->mu);
            snprintf(v->err, sizeof v->err, "%s", err);
            v->failed = 1;
            v->done = 1;
            kl_mutex_unlock(v->mu);
            break;
        }
        kl_mutex_lock(v->mu);
        free(v->partial);
        v->partial = txt;
        v->gen++;
        voice_stream_mark_wake(v, txt);
        kl_mutex_unlock(v->mu);
    }
    kl_mutex_lock(v->mu);
    int finish = v->quit && v->finish && !v->failed;
    kl_mutex_unlock(v->mu);
    if (finish) {
        err[0] = 0;
        char *txt = asr_stream_update(st, 1, err, sizeof err);
        kl_mutex_lock(v->mu);
        if (!txt) {
            snprintf(v->err, sizeof v->err, "%s", err);
            v->failed = 1;
        } else {
            v->final_text = txt;
            voice_stream_mark_wake(v, txt);
        }
        kl_mutex_unlock(v->mu);
    }
    asr_stream_close(st);
    kl_mutex_lock(v->mu);
    v->done = 1;
    kl_mutex_unlock(v->mu);
    return NULL;
}

static int voice_stream_start(VoiceStream *v, AsrEngine *asr,
                              void (*on_partial)(void *, const char *),
                              void *pctx, const char *wake) {
    memset(v, 0, sizeof *v);
    v->asr = asr;
    v->on_partial = on_partial;
    v->pctx = pctx;
    if (wake && *wake)
        snprintf(v->wake, sizeof v->wake, "%s", wake);
    v->mu = kl_mutex_new();
    v->cv = kl_cond_new();
    if (!v->mu || !v->cv) {
        kl_mutex_free(v->mu);
        kl_cond_free(v->cv);
        v->mu = NULL;
        v->cv = NULL;
        return -1;
    }
    v->th = kl_thread_start(voice_stream_worker, v, NULL, 0);
    if (!v->th) {
        kl_cond_free(v->cv);
        kl_mutex_free(v->mu);
        v->cv = NULL;
        v->mu = NULL;
        return -1;
    }
    v->started = 1;
    return 0;
}

static void voice_stream_release(VoiceStream *v) {
    kl_mutex_free(v->mu);
    kl_cond_free(v->cv);
    v->mu = NULL;
    v->cv = NULL;
    v->th = NULL;
    free(v->q);
    free(v->partial);
    free(v->final_text);
    v->q = NULL;
    v->partial = NULL;
    v->final_text = NULL;
    v->started = 0;
}

static void voice_stream_stop(VoiceStream *v) {
    if (!v->started) return;
    kl_mutex_lock(v->mu);
    v->quit = 1;
    v->finish = 0;
    kl_cond_broadcast(v->cv);
    kl_mutex_unlock(v->mu);
    kl_thread_join(v->th, NULL, 0);
    kl_thread_free(v->th);
    voice_stream_release(v);
}

// Graceful finish used by the wake gate: drain queued blocks, flush the
// streaming tail and return the final cumulative transcript. Returns 0 on
// success, -1 on a worker/model failure (the caller then falls back to the
// full-clip ASR pass).
static int voice_stream_finish(VoiceStream *v, char **final, int *wake_heard,
                               char *err, size_t cap) {
    if (final) *final = NULL;
    if (wake_heard) *wake_heard = 0;
    if (!v->started) {
        if (err && cap) snprintf(err, cap, "streaming ASR not started");
        return -1;
    }
    kl_mutex_lock(v->mu);
    v->quit = 1;
    v->finish = 1;
    kl_cond_broadcast(v->cv);
    kl_mutex_unlock(v->mu);
    kl_thread_join(v->th, NULL, 0);
    kl_thread_free(v->th);
    kl_mutex_lock(v->mu);
    int failed = v->failed;
    if (failed) {
        if (err && cap)
            snprintf(err, cap, "%s",
                     v->err[0] ? v->err : "streaming ASR failed");
    } else {
        if (final) {
            *final = v->final_text;
            v->final_text = NULL;
        }
        if (wake_heard) *wake_heard = v->wake_heard;
    }
    kl_mutex_unlock(v->mu);
    voice_stream_release(v);
    return failed ? -1 : 0;
}

// Capture-thread side: queue the block, and if the worker published a newer
// hypothesis deliver it to the UI callback on this thread.
static void voice_stream_feed(void *ctx, const short *pcm, int n) {
    VoiceStream *v = ctx;
    char *fresh = NULL;
    kl_mutex_lock(v->mu);
    if (v->qn + n > v->qcap) {
        int cap = v->qcap ? v->qcap : 16000;
        while (cap < v->qn + n) cap *= 2;
        short *nq = realloc(v->q, sizeof(short) * (size_t)cap);
        if (nq) { v->q = nq; v->qcap = cap; }
    }
    if (v->qn + n <= v->qcap) {
        memcpy(v->q + v->qn, pcm, sizeof(short) * (size_t)n);
        v->qn += n;
        kl_cond_broadcast(v->cv);
    }
    if (v->partial && v->gen != v->seen) {
        v->seen = v->gen;
        fresh = strdup(v->partial);
    }
    kl_mutex_unlock(v->mu);
    if (fresh && v->on_partial) v->on_partial(v->pctx, fresh);
    free(fresh);
}

// Silence-terminated capture probe combining the early native VAD with the
// streaming wake gate. Every block (including the calibration preamble) goes
// to the gate: the stateful streaming frontend needs a short leading silence
// to encode the first frames without clipping the first syllable.
typedef struct {
    VoiceEarlyVad *early;
    VoiceStream *vs;
    ChatVoiceWakeFn on_wake;
    void *wake_ctx;
    int wake_fired;
    int gate_stream;           // wake-gated: only feed ASR around speech
    int active;
    int seen_n;
    double noise;
    int loud_run;
    int quiet_n;               // trailing quiet samples while gate is active
    int active_n;              // continuous loud samples before wake word
    short preroll[VOICE_PREROLL_N];
    int pre_n;
} VoiceProbeCtx;

// Append a block to the pre-speech ring, dropping the oldest samples when full.
static void probe_preroll_add(VoiceProbeCtx *p, const short *pcm, int n) {
    if (n <= 0) return;
    if (n > VOICE_PREROLL_N) {
        pcm += n - VOICE_PREROLL_N;
        n = VOICE_PREROLL_N;
    }
    if (p->pre_n + n > VOICE_PREROLL_N) {
        int drop = p->pre_n + n - VOICE_PREROLL_N;
        if (drop >= p->pre_n) p->pre_n = 0;
        else {
            memmove(p->preroll, p->preroll + drop,
                    sizeof(short) * (size_t)(p->pre_n - drop));
            p->pre_n -= drop;
        }
    }
    memcpy(p->preroll + p->pre_n, pcm, sizeof(short) * (size_t)n);
    p->pre_n += n;
}

static double probe_rms(const short *pcm, int n) {
    if (n <= 0) return 0.0;
    double s = 0.0;
    for (int i = 0; i < n; i++) s += (double)pcm[i] * pcm[i];
    return sqrt(s / n);
}

static int voice_probe_block(void *ctx, const short *pcm, int n,
                             int speech, int silence_ms) {
    VoiceProbeCtx *p = ctx;
    if (p->vs) {
        if (!p->gate_stream) {
            voice_stream_feed(p->vs, pcm, n);
        } else {
            // Hands-free spends most of its time in silence. Running the
            // streaming neural ASR over every silent block kept both cores of
            // a small laptop busy while merely listening. Gate the expensive
            // worker on cheap energy, keeping half a second of pre-roll so the
            // first syllable is still handed to the recogniser. After speech
            // the gate stays open for a short trailing pause, then closes again
            // so a noisy room cannot pin ASR at full load forever.
            double rms = probe_rms(pcm, n);
            int warm = p->seen_n < 4800;   // skip the HDA/PipeWire start thump
            p->seen_n += n;
            if (warm) {
                // The first blocks of a fresh capture carry the start thump
                // and a wide-band transient. Let the floor settle before
                // trusting loudness, but sample quiet blocks into it already.
                if (rms < 200.0) p->noise = p->noise * 0.9 + rms * 0.1;
                p->loud_run = 0;
                if (!p->active) probe_preroll_add(p, pcm, n);
                else voice_stream_feed(p->vs, pcm, n);
            } else {
                double thr = p->noise * 2.2;
                if (thr < 120.0) thr = 120.0;
                if (thr > 800.0) thr = 800.0;
                int loud = rms > thr;
                if (!loud) p->noise = p->noise * 0.90 + rms * 0.10;
                else p->noise = p->noise * 0.998 + rms * 0.002;
                if (p->active) {
                    p->active_n += n;
                    if (loud) {
                        p->quiet_n = 0;
                        p->loud_run++;
                    } else {
                        p->quiet_n += n;
                        p->loud_run = 0;
                    }
                    if (!p->wake_fired && p->active_n >= 16000 * 10) {
                        // Ten seconds without a wake word is the room (TV,
                        // fan, street), not a request: fold the level into
                        // the floor and close the gate instead of keeping
                        // the streaming recogniser at full load.
                        if (p->noise < rms) p->noise = rms;
                        p->active = 0;
                        p->loud_run = 0;
                        p->quiet_n = 0;
                        p->active_n = 0;
                        p->pre_n = 0;
                    } else if (loud || p->quiet_n <= VOICE_GATE_HOLD_N) {
                        voice_stream_feed(p->vs, pcm, n);
                    } else {
                        p->active = 0;
                        p->loud_run = 0;
                        p->quiet_n = 0;
                        p->active_n = 0;
                        p->pre_n = 0;
                    }
                } else {
                    probe_preroll_add(p, pcm, n);
                    // Require several consecutive loud blocks (~120 ms at
                    // 30 ms/block): isolated clicks and room ticks must not
                    // wake a neural recogniser that would then run forever.
                    if (loud) p->loud_run++;
                    else p->loud_run = 0;
                    if (p->loud_run >= 4) {
                        p->active = 1;
                        p->loud_run = 0;
                        p->quiet_n = 0;
                        p->active_n = 0;
                        if (p->pre_n > 0)
                            voice_stream_feed(p->vs, p->preroll, p->pre_n);
                        p->pre_n = 0;
                        voice_stream_feed(p->vs, pcm, n);
                    }
                }
            }
        }
        if (!p->wake_fired && p->on_wake && voice_stream_wake_seen(p->vs)) {
            p->wake_fired = 1;
            p->on_wake(p->wake_ctx);
        }
    }
    if (p->early && p->early->stream) {
        int fast_ok = p->gate_stream && p->early->min_silence_ms > VOICE_WAKE_FAST_MS &&
                      silence_ms >= VOICE_WAKE_FAST_MS &&
                      voice_stream_request_complete(p->vs);
        if (!voice_early_vad_block(p->early, pcm, n, speech, silence_ms, fast_ok))
            return 0;
        if (p->vs) {
            // Do not cut a wake-gated turn before the gate has actually
            // heard the wake word: a slow partial must still get its chance
            // to reveal the request. The longer hang is the fallback.
            if (!voice_stream_wake_seen(p->vs)) return 0;
            // A pause after the bare wake word is not the end of the request.
            if (voice_stream_wake_only(p->vs)) return 0;
        }
        return 1;
    }
    return 0;
}

// Record one voice turn from the default microphone and transcribe it.
// With `stop_poll` the REPL holds the turn open for as long as the
// push-to-talk key is held; `on_partial` receives live windowed text.
// `wake_gate` enables hands-free wake-word gating on the stateful streaming
// engine: partials decide whether the wake word was spoken, the final
// streaming transcript is returned directly, and a missing wake word sets
// `wake_missed` without running the full pass.
static char *record_transcribe(int max_ms, const ChatConfig *cfg,
                               int (*stop_poll)(void *), void *ctx,
                               int push_to_talk,
                               void (*on_partial)(void *, const char *),
                               void *pctx, int *failed,
                               const char *wake_gate, int *wake_missed,
                               ChatVoiceWakeFn on_wake, void *wake_ctx,
                               int quiet_idle, int listen_any) {
    if (failed) *failed = 0;
    if (wake_missed) *wake_missed = 0;
    AudioCapture *cap = audio_capture_open(16000);
    const int ru = voice_ru(cfg);
    if (!cap) {
        chat_log(ru ? "[voice: не удалось открыть микрофон: %s]\n"
                    : "[voice: cannot open microphone: %s]\n", audio_error());
        if (failed) *failed = 1;
        return NULL;
    }
    VoiceStream vs;
    int streaming = 0, wake_gated = 0;
    // Live windows are only meaningful while the user holds the key; the
    // one-shot --mic path keeps its single silence-terminated recording.
    // Hands-free uses the stateful streaming package to gate on the wake
    // word before any full-clip transcription.
    if (push_to_talk && stop_poll) {
        AsrEngine *asr = native_get(cfg, ru, 1);
        if (asr && voice_stream_start(&vs, asr, on_partial, pctx, NULL) == 0)
            streaming = 1;
    } else if (!push_to_talk && listen_any) {
        AsrEngine *asr = native_get(cfg, ru, 1);
        if (asr && asr_streaming(asr) &&
            voice_stream_start(&vs, asr, on_partial, pctx, NULL) == 0)
            wake_gated = 1;
    } else if (!push_to_talk && wake_gate && *wake_gate) {
        AsrEngine *asr = native_get(cfg, ru, 1);
        if (asr && asr_streaming(asr) &&
            voice_stream_start(&vs, asr, on_partial, pctx, wake_gate) == 0)
            wake_gated = 1;
    }
    const char *src = getenv("KEPLER_AUDIO_SRC");
    const char *srcarg = src ? src : "";
    const char *stop = push_to_talk && stop_poll
        ? (ru ? " (отпустите Ctrl+G — стоп)" : " (release Ctrl+G to stop)") : "";
    if (!quiet_idle) {
        if (ru) {
            if (src && *src)
                chat_log("[voice: слушаю (%s)...%s]\n", srcarg, stop);
            else
                chat_log("[voice: слушаю...%s]\n", stop);
        } else {
            if (src && *src)
                chat_log("[voice: listening on %s...%s]\n", srcarg, stop);
            else
                chat_log("[voice: listening...%s]\n", stop);
        }
    }
    AudioClip clip = {0};
    int hang = cfg && cfg->dict_silence > 0 ? cfg->dict_silence : VOICE_HANG_MS;
    if (wake_gated && !listen_any && hang < VOICE_WAKE_HANG_MS)
        hang = VOICE_WAKE_HANG_MS;
    if (hang < 200) hang = 200;
    int rc;
    if (streaming)
        rc = audio_record_push_to_talk_feed(cap, 16000, max_ms, &clip,
                                            stop_poll, ctx,
                                            voice_stream_feed, &vs);
    else if (push_to_talk && stop_poll)
        rc = audio_record_push_to_talk(cap, 16000, max_ms, &clip,
                                       stop_poll, ctx);
    else {
        VoiceEarlyVad early = {0};
        VadEngine *v = native_vad_get(ru, 1);
        if (v) {
            VadStreamOptions vo;
            vad_stream_options_default(&vo);
            vo.window_ms = VOICE_VAD_WINDOW_MS; // keep prior speech in the window
            vo.hop_ms = 80;      // recheck quickly while a pause holds
            vo.endpoint_ms = VOICE_VAD_ENDPOINT_MS;
            vo.vad.min_speech_ms = 150;  // match the energy VAD's minimum burst
            early.min_silence_ms = wake_gated && !listen_any
                                       ? VOICE_WAKE_PROBE_MS
                                       : VOICE_EARLY_PROBE_MS;
            char verr[256] = {0};
            early.stream = vad_stream_open(v, &vo, verr, sizeof verr);
            if (!early.stream)
                chat_log(ru ? "[voice: потоковый VAD недоступен: %s]\n"
                            : "[voice: streaming VAD unavailable: %s]\n",
                         verr);
        }
        VoiceProbeCtx probe = { .early = &early,
                                .vs = wake_gated ? &vs : NULL,
                                .on_wake = on_wake, .wake_ctx = wake_ctx,
                                .gate_stream = wake_gated,
                                .noise = 20.0 };
        if (early.stream || wake_gated)
            rc = audio_record_until_silence_probe(cap, 16000, max_ms, hang,
                                                  &clip, stop_poll, ctx,
                                                  voice_probe_block, &probe);
        else
            rc = audio_record_until_silence_ex(cap, 16000, max_ms, hang,
                                               &clip, stop_poll, ctx);
        if (early.stream) vad_stream_close(early.stream);
    }
    char *stream_text = NULL;
    int wake_heard = 0, stream_failed = 0;
    char stream_err[512] = {0};
    if (wake_gated) {
        if (rc) {
            // Capture stopped by stop_poll (e.g. TTS finished during a
            // barge-in listen): do not spend a model flush.
            voice_stream_stop(&vs);
        } else if (voice_stream_finish(&vs, &stream_text, &wake_heard,
                                       stream_err, sizeof stream_err) != 0) {
            stream_failed = 1;
        }
    } else if (streaming) {
        voice_stream_stop(&vs);
    }
    audio_capture_close(cap);
    if (wake_gated && !stream_failed) {
        // The streaming worker already heard every captured block, including
        // a quiet phrase that never tripped the energy VAD (clip.n == 0).
        // Use its final transcript instead of discarding it on a silent
        // 20 s window; an idle window has no text and stays quiet.
        const int had_audio = stream_text && *stream_text;
        const char *vdbg = getenv("KEPLER_VOICE_DEBUG");
        if (vdbg && *vdbg && *vdbg != '0') {
            if (clip.n > 0) {
                char tdir[PATH_MAX], wav[PATH_MAX];
                if (kl_platform_tmp_dir(tdir, sizeof tdir) != 0)
                    snprintf(tdir, sizeof tdir, "%s", ".");
                snprintf(wav, sizeof wav, "%s/kepler-voice-debug.wav", tdir);
                audio_write_wav(wav, clip.pcm, clip.n, 16000);
            }
            chat_log("[voice: debug heard=\"%s\" wake=%d]\n",
                     stream_text ? stream_text : "(null)", wake_heard);
        }
        int speech_windows = native_vad_trim(&clip, cfg);
        if (rc) {
            audio_clip_free(&clip);
            free(stream_text);
            if (failed) *failed = 1;
            return NULL;
        }
        if (!wake_heard) {
            audio_clip_free(&clip);
            free(stream_text);
            if (wake_missed && had_audio) *wake_missed = 1;
            return NULL;
        }
        if (!stream_text || !*stream_text) {
            audio_clip_free(&clip);
            chat_log(ru ? "[voice: (пустая расшифровка)]\n"
                        : "[voice: (empty transcript)]\n");
            free(stream_text);
            return NULL;
        }
        if (phrase_filter(stream_text, speech_windows, 0.0f,
                          chat_voice_said_text())) {
            audio_clip_free(&clip);
            chat_log(ru ? "[voice: шум или эхо отфильтрованы]\n"
                        : "[voice: filtered noise/echo]\n");
            free(stream_text);
            return NULL;
        }
        VoiceClipId vsi;
        int deny = 0;
        voice_identity_eval(&clip, cfg, ru, &vsi, &deny);
        if (deny) {
            voice_clip_id_free(&vsi);
            audio_clip_free(&clip);
            free(stream_text);
            return NULL;
        }
        voice_identity_commit(&vsi, 1);
        audio_clip_free(&clip);
        chat_log("[voice: %s]\n", stream_text);
        return stream_text;
    }
    if (rc || clip.n == 0) {
        free(stream_text);
        if (rc && failed) *failed = 1;
        else if (!quiet_idle)
            chat_log(ru ? "[voice: речь не обнаружена]\n"
                        : "[voice: no speech detected]\n");
        audio_clip_free(&clip);
        return NULL;
    }
    if (stream_failed) {
        chat_log(ru ? "[voice: потоковый ASR: %s; полный проход]\n"
                    : "[voice: streaming ASR: %s; falling back to full pass]\n",
                 stream_err);
        free(stream_text);
    }
    int speech_windows = 0;
    if (!rc && clip.n > 0) {
        speech_windows = native_vad_trim(&clip, cfg);
        double gain_db = phrase_normalize_pcm16(clip.pcm, clip.n);
        if (gain_db >= 1.0)
            chat_log(ru ? "[voice: тихий микрофон, усиление +%.0f дБ]\n"
                        : "[voice: quiet microphone, gain +%.0f dB]\n",
                     gain_db);
    }
    VoiceClipId vsi;
    int deny = 0;
    voice_identity_eval(&clip, cfg, ru, &vsi, &deny);
    if (deny) {
        voice_clip_id_free(&vsi);
        audio_clip_free(&clip);
        return NULL;
    }
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char tdir[PATH_MAX];
    if (!dir || !*dir) {
        if (kl_platform_tmp_dir(tdir, sizeof tdir) != 0)
            snprintf(tdir, sizeof tdir, "%s", ".");
        dir = tdir;
    }
    char wav[PATH_MAX];
    snprintf(wav, sizeof wav, "%s/kepler-voice-%d.wav", dir, (int)kl_process_id());
    if (audio_write_wav(wav, clip.pcm, clip.n, 16000)) {
        chat_log(ru ? "[voice: не удалось сохранить запись: %s]\n"
                    : "[voice: cannot save recording: %s]\n", audio_error());
        voice_identity_commit(&vsi, 0);
        audio_clip_free(&clip);
        if (failed) *failed = 1;
        return NULL;
    }
    audio_clip_free(&clip);
    char *text = chat_voice_transcribe(wav, cfg);
    kl_file_remove(wav, NULL, 0);
    if (!text || !*text) {
        voice_identity_commit(&vsi, 0);
        return text;
    }
    if (phrase_filter(text, speech_windows, g_last_asr_lp,
                      chat_voice_said_text())) {
        chat_log(ru ? "[voice: шум или эхо отфильтрованы]\n"
                    : "[voice: filtered noise/echo]\n");
        voice_identity_commit(&vsi, 0);
        free(text);
        return NULL;
    }
    voice_identity_commit(&vsi, 1);
    return text;
}

char *chat_voice_record_stream(int max_ms, const ChatConfig *cfg,
                               int (*stop_poll)(void *), void *ctx,
                               void (*on_partial)(void *, const char *),
                               void *pctx) {
    return record_transcribe(max_ms, cfg, stop_poll, ctx, 1,
                             on_partial, pctx, NULL, NULL, NULL, NULL, NULL, 0, 0);
}

// Hands-free: one silence-terminated turn, no push-to-talk timing. `failed`
// is set when the microphone or recorder is unavailable, so a listening loop
// can stop instead of retrying forever.
char *chat_voice_listen(int max_ms, const ChatConfig *cfg,
                        int (*stop_poll)(void *), void *ctx, int *failed) {
    return record_transcribe(max_ms, cfg, stop_poll, ctx, 0, NULL, NULL,
                             failed, NULL, NULL, NULL, NULL, 0, 0);
}

// ---- at-rest passphrase prompt over the voice channel --------------------
// The callback is registered only when chat runs with microphone input
// (hands-free / --mic). It must not recurse: listening runs speaker
// identification, which may itself try to load an encrypted voice book and
// ask for the passphrase. A busy guard fails that nested attempt fast so the
// outer utterance is returned and the store unlocks once.
static int g_atrest_voice_busy;

static int atrest_voice_ask(KlAtrestVoiceKind kind, const char *prompt,
                            char *out, size_t cap, void *ctx) {
    (void)prompt;
    if (g_atrest_voice_busy) return -1;
    const ChatConfig *cfg = (const ChatConfig *)ctx;
    if (!cfg || !out || cap < 2) return -1;
    int ru = voice_ru(cfg);
    const char *q;
    if (kind == KL_ATREST_VOICE_NEW)
        q = ru ? "Придумайте новую парольную фразу для шифрования данных "
                 "и произнесите её."
               : "Say the new passphrase for encrypting local data.";
    else if (kind == KL_ATREST_VOICE_REPEAT)
        q = ru ? "Повторите парольную фразу, чтобы подтвердить."
               : "Repeat the passphrase to confirm.";
    else
        q = ru ? "Произнесите парольную фразу для доступа к зашифрованным "
                 "данным."
               : "Say the passphrase to unlock encrypted local data.";

    out[0] = 0;
    g_atrest_voice_busy = 1;
    chat_log("%s\n", q);
    chat_speak_wait();
    if (chat_speak_play(cfg, q) == 0) chat_speak_wait();
    int failed = 0;
    char *heard = chat_voice_listen(15000, cfg, NULL, NULL, &failed);
    g_atrest_voice_busy = 0;
    if (!heard || failed) {
        int rc = failed ? -2 : -1;   // -2: mic/ASR unavailable, try terminal
        if (heard) {
            memset(heard, 0, strlen(heard));
            free(heard);
        }
        return rc;
    }
    size_t hlen = strlen(heard);
    char *s = heard;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                 s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
    int rc = 0;
    if (!n || n >= cap) {
        rc = -1;
    } else {
        memcpy(out, s, n + 1);
    }
    memset(heard, 0, hlen);
    free(heard);
    return rc;
}

void chat_voice_install_atrest_prompt(const ChatConfig *cfg) {
    g_atrest_voice_busy = 0;
    kl_atrest_set_voice_prompt(cfg ? atrest_voice_ask : NULL, (void *)cfg);
}

char *chat_voice_listen_wake_ex(int max_ms, const ChatConfig *cfg,
                                int (*stop_poll)(void *), void *ctx,
                                int *failed, int *wake_missed,
                                ChatVoiceWakeFn on_wake, void *wake_ctx,
                                void (*on_partial)(void *, const char *),
                                void *pctx) {
    const char *wake = cfg && cfg->wake_word[0] ? cfg->wake_word : NULL;
    // Hands-free listens continuously: an idle 20 s window or a brief pause
    // is normal, so do not repeat "listening / no speech" every cycle.
    return record_transcribe(max_ms, cfg, stop_poll, ctx, 0, on_partial, pctx,
                             failed, wake, wake_missed, on_wake, wake_ctx, 1, 0);
}

// Active wake session: stream and endpoint any phrase without requiring the
// wake word (the server already accepted it within wake_ttl). `on_wake` is
// not used here; `on_partial` still drives the live voice hint.
char *chat_voice_listen_active_ex(int max_ms, const ChatConfig *cfg,
                                  int (*stop_poll)(void *), void *ctx,
                                  int *failed,
                                  void (*on_partial)(void *, const char *),
                                  void *pctx) {
    return record_transcribe(max_ms, cfg, stop_poll, ctx, 0, on_partial, pctx,
                             failed, NULL, NULL, NULL, NULL, 1, 1);
}

char *chat_voice_listen_wake(int max_ms, const ChatConfig *cfg,
                             int (*stop_poll)(void *), void *ctx,
                             int *failed, int *wake_missed) {
    return chat_voice_listen_wake_ex(max_ms, cfg, stop_poll, ctx,
                                     failed, wake_missed, NULL, NULL,
                                     NULL, NULL);
}

char *chat_voice_record_ex(int max_ms, const ChatConfig *cfg,
                           int (*stop_poll)(void *), void *ctx) {
    return chat_voice_record_stream(max_ms, cfg, stop_poll, ctx, NULL, NULL);
}

char *chat_voice_record(int max_ms, const ChatConfig *cfg) {
    return chat_voice_record_ex(max_ms, cfg, NULL, NULL);
}

// Print the model catalogue with local-cache state.
int chat_voice_asr_list(const ChatConfig *cfg) {
    const char *nat = getenv("KEPLER_ASR_NATIVE");
    int native = !(nat && (!strcmp(nat, "0") || !strcmp(nat, "off") || !strcmp(nat, "no")));
    if (native && !getenv("KEPLER_ASR_CMD") && !(cfg && cfg->asr_cmd[0])) {
        const char *m = asr_default_model();
        if (m) {
            printf("native recogniser (own kernels, no onnxruntime):\n");
            printf("  model: %s\n", m);
            const char *v = asr_default_vocab();
            const char *b = asr_default_mel();
            if (v) printf("  vocab: %s\n", v);
            if (b) printf("  mel:   %s\n", b);
            printf("  hint:  KEPLER_ASR_NATIVE=0 uses the kepler-asr bridge; "
                   "tools/asr_export.py writes the mel matrix\n");
        }
    }
    const char *cmd = asr_cmd(cfg);
    if (!cmd) {
        if (native && asr_default_model()) return 0;
        chat_log(voice_ru(cfg) ? "[voice: нет распознавателя; установите "
                                 "kepler-asr или задайте asr_cmd]\n"
                               : "[voice: no recogniser; install kepler-asr "
                                 "or set asr_cmd]\n");
        return 1;
    }
    asr_env(cfg);
    char *out = asr_run(cmd, "--list");
    if (!out) return native && asr_default_model() ? 0 : 1;
    fputs(out, stdout);
    free(out);
    return 0;
}

// Download one model now (the explicit alternative to on-first-use pulling).
int chat_voice_asr_pull(const ChatConfig *cfg, const char *model) {
    const char *cmd = asr_cmd(cfg);
    if (!cmd) {
        chat_log(voice_ru(cfg) ? "[voice: нет распознавателя; установите "
                                 "kepler-asr или задайте asr_cmd]\n"
                               : "[voice: no recogniser; install kepler-asr "
                                 "or set asr_cmd]\n");
        return 1;
    }
    char arg[256];
#if defined(_WIN32)
    snprintf(arg, sizeof arg, "--pull \"%s\"", model);
#else
    snprintf(arg, sizeof arg, "--pull '%s'", model);
#endif
    asr_env(cfg);
    char line[4096];
    snprintf(line, sizeof line, "%s %s", cmd, arg);
#if defined(_WIN32)
    const char *av[] = { "cmd.exe", "/c", line, NULL };
#else
    const char *av[] = { "/bin/sh", "-c", line, NULL };
#endif
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.process_group = 1;
    spec.inherit_stdio = 1;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    int rc = kl_process_run_capture(&spec, &res, perr, sizeof perr);
    int ok = rc == 0 && !res.cancelled && !res.timed_out && !res.term_signal &&
             res.exit_code == 0;
    kl_process_result_free(&res);
    return ok ? 0 : 1;
}
