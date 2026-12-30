// chat_voice_loop.c — hands-free Jarvis loop for the interactive chat.
//
// Half-duplex by default: listen with the existing VAD capture, run one normal
// turn, wait for the background TTS to finish, then listen again. The
// microphone is closed while the answer is generated and spoken, so the model
// never records its own voice. With cfg.barge_in and a wake word (opt-in,
// --barge-in) the microphone stays open during playback: saying the wake word
// interrupts TTS and starts the next turn; a phrase without it is ignored.
// Ctrl+C (or /hands-free off in the ordinary prompt) leaves hands-free
// listening; spoken "стоп" only stops the current activity and keeps
// listening, and spoken quit/goodbye is explained rather than closing the
// session. Push-to-talk (Ctrl+G) and Ctrl+T keep working at the prompt.
// Spoken controls also include "повтори"/"repeat" to replay the last answer
// and "включи режим свободные руки" to re-confirm hands-free listening.
#include "kl_platform.h"
#include "chat_internal.h"
#include "audio_output.h"
#include "speech_text.h"
#include "kl_util.h"
#include "../src/agent_tools_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int hf_ru(const Chat *c) {
    return c && c->cfg.lang[0] && !strcmp(c->cfg.lang, "ru");
}

static int hf_stop(void *ctx) {
    (void)ctx;
    return g_intr != 0;
}

static char *hf_trim_dup(const char *text) {
    if (!text) return NULL;
    const char *a = text;
    while (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n') a++;
    const char *b = a + strlen(a);
    while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r' ||
                     b[-1] == '\n')) b--;
    if (b == a) return NULL;
    size_t n = (size_t)(b - a);
    char *out = malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, a, n);
    out[n] = 0;
    return out;
}

static void hf_fmt_hhmm(time_t when, char *out, size_t cap) {
    struct tm tm;
    if (kl_time_local(when, &tm) == 0)
        snprintf(out, cap, "%02d:%02d", tm.tm_hour, tm.tm_min);
    else
        snprintf(out, cap, "?");
}

// Test seams: the voice loop tests include this file and replace playback
// with a fake while exercising the barge-in handshake.
static int (*hf_speak_busy_fn)(void) = chat_speak_busy;
static int (*hf_speak_stop_fn)(void) = chat_speak_stop;
static int (*hf_speak_play_fn)(const ChatConfig *, const char *) = chat_speak_play;

static int hf_barge_active(const Chat *c) {
    return c && c->cfg.barge_in && c->cfg.wake_word[0];
}

typedef struct {
    int woken;
} HfBarge;

static int hf_barge_stop(void *ctx) {
    HfBarge *b = ctx;
    return g_intr || (!b->woken && !hf_speak_busy_fn());
}

// A short soft two-note rising chime means "the wake word was heard and the
// assistant is listening now". It is played on a detached thread so capture
// never pauses for audio output; listening itself starts immediately, before
// and during the chime.
#define HF_CHIME_RATE 22050
static void *hf_chime_thread(void *ctx) {
    (void)ctx;
    AudioOutput *ao = audio_output_open(HF_CHIME_RATE, 1);
    if (!ao) return NULL;
    short pcm[HF_CHIME_RATE / 3];
    int n = 0;
    static const struct { double hz; int ms; } notes[] = {
        { 880.00, 75 },     // A5
        { 1318.51, 110 },   // E6
    };
    for (size_t k = 0; k < sizeof notes / sizeof notes[0]; k++) {
        int frames = HF_CHIME_RATE * notes[k].ms / 1000;
        int attack = HF_CHIME_RATE * 10 / 1000;
        int release = HF_CHIME_RATE * 28 / 1000;
        for (int i = 0; i < frames && n < (int)(sizeof pcm / sizeof pcm[0]); i++) {
            double env = 1.0;
            if (i < attack) env = (double)i / attack;
            if (i > frames - release) env = (double)(frames - i) / release;
            double t = (double)i / HF_CHIME_RATE;
            double v = sin(2.0 * 3.14159265358979323846 * notes[k].hz * t) +
                       0.22 * sin(4.0 * 3.14159265358979323846 * notes[k].hz * t);
            pcm[n++] = (short)(v * 3400.0 * env);
        }
        int gap = HF_CHIME_RATE * 12 / 1000;
        while (gap-- > 0 && n < (int)(sizeof pcm / sizeof pcm[0])) pcm[n++] = 0;
    }
    if (n > 0) audio_output_write(ao, pcm, n);
    audio_output_close(ao);
    return NULL;
}

static void hf_chime_play(void) {
    KlThread *th = kl_thread_start((KlThreadFn)hf_chime_thread, NULL, NULL, 0);
    if (th) kl_thread_detach(th);
}

// Test seam: the loop tests replace the audio chime with a counter.
static void (*hf_chime_fn)(void) = hf_chime_play;

typedef struct { int fired; } HfWakeSig;

static void hf_wake_signal(void *ctx) {
    HfWakeSig *sig = ctx;
    if (sig) {
        if (sig->fired) return;
        sig->fired = 1;
    }
    if (hf_chime_fn) hf_chime_fn();
    ui_voice_hint("слушаю…");
}

static void hf_barge_wake(void *ctx) {
    HfBarge *b = ctx;
    if (!b || b->woken) return;
    b->woken = 1;
    hf_speak_stop_fn();
    hf_wake_signal(NULL);
}

static void hf_voice_partial(void *ctx, const char *text) {
    (void)ctx;
    ui_voice_hint(text);
}

// Wait for queued speech to finish. Ctrl+C stops playback and leaves the
// loop; returning 1 tells the caller to stop listening. With barge-in
// enabled the microphone stays open during playback: a phrase starting with
// the wake word interrupts TTS and is returned in *barge_heard for the loop
// to process as the next request. The wake callback stops audio as soon as
// the streaming partial matches; without streaming ASR it stops once the
// phrase has been transcribed. A capture failure during playback falls back
// to silent waiting for the rest of this reply.
static int hf_wait_speech(Chat *c, char **barge_heard) {
    if (barge_heard) *barge_heard = NULL;
    int use_barge = hf_barge_active(c);
    int ru = hf_ru(c);
    for (;;) {
        if (g_intr) {
            hf_speak_stop_fn();
            return 1;
        }
        if (!hf_speak_busy_fn()) return 0;
        if (!use_barge) {
            kl_sleep_ms(50);
            continue;
        }
        HfBarge b = {0};
        int failed = 0, wake_missed = 0;
        char *heard = chat_voice_listen_wake_ex(20000, &c->cfg, hf_barge_stop,
                                                &b, &failed, &wake_missed,
                                                hf_barge_wake, &b,
                                                hf_voice_partial, NULL);
        ui_voice_hint(NULL);
        if (g_intr) {
            free(heard);
            hf_speak_stop_fn();
            return 1;
        }
        if (heard) {
            if (!speech_wake_match(heard, c->cfg.wake_word)) {
                free(heard);
            } else {
                hf_speak_stop_fn();
                if (barge_heard) *barge_heard = heard;
                else free(heard);
                return 0;
            }
        }
        if (failed) {
            // stop_poll ends capture with a failure code when playback
            // finishes on its own: that is not a microphone error.
            if (!hf_speak_busy_fn()) return 0;
            chat_log(ru ? "[hands-free: микрофон недоступен во время озвучки; "
                          "barge-in выключен до конца ответа]\n"
                        : "[hands-free: microphone unavailable during playback; "
                          "barge-in off for the rest of this reply]\n");
            use_barge = 0;
        }
        (void)wake_missed;
    }
}

// ---- spoken scheduler commands --------------------------------------------

static const char *hf_api_err(const char *err) {
    if (!err || !*err) return "unknown error";
    return !strncmp(err, "ERROR: ", 7) ? err + 7 : err;
}

static char *hf_title_from_message(const char *msg) {
    if (!msg) return NULL;
    size_t n = strlen(msg);
    size_t cap = AGENT_SCHEDULE_MAX_TITLE;
    if (n < cap) {
        char *t = malloc(n + 1);
        if (!t) return NULL;
        memcpy(t, msg, n + 1);
        return t;
    }
    size_t cut = cap > 4 ? cap - 4 : 0;
    cut = kl_utf8_floor(msg, cut);
    while (cut > 0 && msg[cut - 1] == ' ') cut--;
    char *t = malloc(cut + 4);
    if (!t) return NULL;
    memcpy(t, msg, cut);
    memcpy(t + cut, "\xe2\x80\xa6", 4);
    return t;
}

static void hf_fmt_local_time(long long ts, int ru, char *out, size_t cap) {
    static const char *const ru_mon[] = {
        "января", "февраля", "марта", "апреля", "мая", "июня",
        "июля", "августа", "сентября", "октября", "ноября", "декабря"
    };
    static const char *const en_mon[] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };
    time_t tt = (time_t)ts;
    struct tm tm;
    if (kl_time_local(tt, &tm) != 0 || tm.tm_mon < 0 || tm.tm_mon > 11) {
        snprintf(out, cap, "?");
        return;
    }
    if (ru)
        snprintf(out, cap, "%d %s %d, %02d:%02d", tm.tm_mday,
                 ru_mon[tm.tm_mon], tm.tm_year + 1900, tm.tm_hour, tm.tm_min);
    else
        snprintf(out, cap, "%s %d, %d, %02d:%02d", en_mon[tm.tm_mon],
                 tm.tm_mday, tm.tm_year + 1900, tm.tm_hour, tm.tm_min);
}

static const char *hf_ru_plural(long long n, const char *one,
                                const char *few, const char *many) {
    long long n10 = n % 10, n100 = n % 100;
    if (n10 == 1 && n100 != 11) return one;
    if (n10 >= 2 && n10 <= 4 && (n100 < 12 || n100 > 14)) return few;
    return many;
}

static void hf_duration(long long sec, int ru, char *out, size_t cap) {
    static const struct {
        long long unit;
        const char *ru_one, *ru_few, *ru_many;
        const char *en_one, *en_many;
    } parts[] = {
        { 86400, "день", "дня", "дней", "day", "days" },
        { 3600, "час", "часа", "часов", "hour", "hours" },
        { 60, "минута", "минуты", "минут", "minute", "minutes" },
        { 1, "секунда", "секунды", "секунд", "second", "seconds" },
    };
    if (cap == 0) return;
    out[0] = 0;
    size_t off = 0;
    int shown = 0;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0] && shown < 2; i++) {
        long long v = sec / parts[i].unit;
        if (v == 0 && (shown > 0 || i + 1 < sizeof parts / sizeof parts[0]))
            continue;
        sec %= parts[i].unit;
        const char *unit = ru ? hf_ru_plural(v, parts[i].ru_one,
                                             parts[i].ru_few, parts[i].ru_many)
                              : (v == 1 ? parts[i].en_one : parts[i].en_many);
        int n = snprintf(out + off, cap - off, "%s%lld %s",
                         shown ? " " : "", v, unit);
        if (n < 0 || (size_t)n >= cap - off) break;
        off += (size_t)n;
        shown++;
    }
}

static void hf_fmt_every(long long every, int ru, char *out, size_t cap) {
    if (ru) {
        if (every == 3600) snprintf(out, cap, "каждый час");
        else if (every == 86400) snprintf(out, cap, "каждый день");
        else if (every == 604800) snprintf(out, cap, "каждую неделю");
        else if (every == 60) snprintf(out, cap, "каждую минуту");
        else {
            char d[128];
            hf_duration(every, 1, d, sizeof d);
            snprintf(out, cap, "каждые %s", d);
        }
    } else {
        if (every == 3600) snprintf(out, cap, "every hour");
        else if (every == 86400) snprintf(out, cap, "every day");
        else if (every == 604800) snprintf(out, cap, "every week");
        else if (every == 60) snprintf(out, cap, "every minute");
        else {
            char d[128];
            hf_duration(every, 0, d, sizeof d);
            snprintf(out, cap, "every %s", d);
        }
    }
}

static void hf_fmt_list(KlBuf *b, const AgentScheduleSnapshot *s,
                        int ru, int history) {
    const int max_shown = 10;
    if (s->njobs == 0) {
        kl_buf_s(b, ru ? "Напоминаний нет." : "No reminders.");
    } else {
        kl_buf_s(b, ru ? "Напоминания: " : "Reminders: ");
        int shown = s->njobs < max_shown ? s->njobs : max_shown;
        for (int i = 0; i < shown; i++) {
            const AgentScheduleJobInfo *j = &s->jobs[i];
            if (i) kl_buf_s(b, "; ");
            const char *text = j->message && *j->message
                                   ? j->message
                                   : (j->title ? j->title : "");
            kl_buf_addf(b, "#%lld %s", j->id, text);
            if (j->cron && *j->cron) {
                if (ru) kl_buf_addf(b, ", по расписанию %s", j->cron);
                else kl_buf_addf(b, ", cron %s", j->cron);
            } else if (j->watch && *j->watch) {
                if (ru) kl_buf_addf(b, ", файл %s", j->watch);
                else kl_buf_addf(b, ", watching %s", j->watch);
            } else if (j->web && *j->web) {
                if (ru) kl_buf_addf(b, ", сайт %s", j->web);
                else kl_buf_addf(b, ", watching %s", j->web);
            } else if (j->event && *j->event) {
                if (ru) kl_buf_addf(b, ", событие %s", j->event);
                else kl_buf_addf(b, ", watching event %s", j->event);
            } else {
                char when[128], rep[160];
                hf_fmt_local_time(j->due, ru, when, sizeof when);
                if (j->every > 0) {
                    hf_fmt_every(j->every, ru, rep, sizeof rep);
                    if (ru)
                        kl_buf_addf(b, ", следующее %s, %s", when, rep);
                    else
                        kl_buf_addf(b, ", next %s, %s", when, rep);
                } else if (ru) {
                    kl_buf_addf(b, ", %s", when);
                } else {
                    kl_buf_addf(b, ", %s", when);
                }
            }
        }
        if (s->njobs > shown) {
            if (ru)
                kl_buf_addf(b, ". И ещё %d напоминаний.", s->njobs - shown);
            else
                kl_buf_addf(b, ". And %d more reminders.", s->njobs - shown);
        } else {
            kl_buf_s(b, ".");
        }
    }
    if (history) {
        kl_buf_s(b, ru ? " История: " : " History: ");
        if (s->nhistory == 0) {
            kl_buf_s(b, ru ? "пусто." : "empty.");
        } else {
            for (int i = 0; i < s->nhistory; i++) {
                const AgentScheduleHistInfo *h = &s->history[i];
                if (i) kl_buf_s(b, "; ");
                const char *text = h->message && *h->message
                                       ? h->message
                                       : (h->title ? h->title : "");
                char when[128];
                hf_fmt_local_time(h->at, ru, when, sizeof when);
                kl_buf_addf(b, "#%lld %s — %s", h->id, text, when);
            }
            kl_buf_s(b, ".");
        }
    }
}

// Run one spoken planner command. Returns 1 when `request` was recognised (and
// stores the confirmation/error to log and speak in *reply), 0 to let the
// ordinary chat turn handle it.
static int hf_schedule_run(Chat *c, const char *request, char **reply) {
    if (reply) *reply = NULL;
    long long now = (long long)time(NULL);
    SpeechScheduleCmd cmd;
    if (!speech_schedule_command(request, now, &cmd)) return 0;
    int ru = hf_ru(c);
    KlBuf b = {0};
    int handled = 1;
    if (cmd.action == SPEECH_SCHED_ADD) {
        if (!cmd.message || !*cmd.message) {
            kl_buf_s(&b, ru ? "Что напомнить?" : "What should I remind you about?");
        } else {
            char *title = hf_title_from_message(cmd.message);
            long long id = 0;
            char *out = NULL, *err = NULL;
            const char *speaker = (c && c->speaker_voice &&
                                   c->speaker_identified &&
                                   c->speaker_name[0])
                                      ? c->speaker_name : NULL;
            int rc = agent_schedule_add_speaker(title, cmd.message, speaker,
                                                cmd.due, cmd.every, now, &id,
                                                0, &out, &err);
            free(out);
            if (rc != 0) {
                const char *e = hf_api_err(err);
                if (ru)
                    kl_buf_addf(&b, "Не удалось добавить напоминание: %s", e);
                else
                    kl_buf_addf(&b, "Could not add reminder: %s", e);
            } else {
                char when[128], rep[160];
                hf_fmt_local_time(cmd.due, ru, when, sizeof when);
                if (cmd.every > 0) {
                    hf_fmt_every(cmd.every, ru, rep, sizeof rep);
                    if (ru)
                        kl_buf_addf(&b, "Напоминание #%lld добавлено на %s, %s: %s",
                                    id, when, rep, cmd.message);
                    else
                        kl_buf_addf(&b, "Reminder #%lld set for %s, %s: %s",
                                    id, when, rep, cmd.message);
                } else if (ru) {
                    kl_buf_addf(&b, "Напоминание #%lld добавлено на %s: %s",
                                id, when, cmd.message);
                } else {
                    kl_buf_addf(&b, "Reminder #%lld set for %s: %s",
                                id, when, cmd.message);
                }
            }
            free(title);
            free(err);
        }
    } else if (cmd.action == SPEECH_SCHED_LIST) {
        AgentScheduleSnapshot snap;
        memset(&snap, 0, sizeof snap);
        char *err = NULL;
        if (agent_schedule_snapshot(now, cmd.history ? 5 : 0, &snap, &err) != 0) {
            const char *e = hf_api_err(err);
            if (ru)
                kl_buf_addf(&b, "Не удалось прочитать напоминания: %s", e);
            else
                kl_buf_addf(&b, "Could not read reminders: %s", e);
        } else {
            hf_fmt_list(&b, &snap, ru, cmd.history);
        }
        agent_schedule_snapshot_free(&snap);
        free(err);
    } else if (cmd.action == SPEECH_SCHED_CANCEL) {
        char *out = NULL, *err = NULL;
        int rc = agent_schedule_cancel(cmd.id, 0, &out, &err);
        free(out);
        if (rc != 0) {
            const char *e = hf_api_err(err);
            if (ru)
                kl_buf_addf(&b, "Не удалось отменить напоминание: %s", e);
            else
                kl_buf_addf(&b, "Could not cancel reminder: %s", e);
        } else if (ru) {
            kl_buf_addf(&b, "Напоминание #%lld отменено.", cmd.id);
        } else {
            kl_buf_addf(&b, "Reminder #%lld cancelled.", cmd.id);
        }
        free(err);
    } else {
        handled = 0;
    }
    speech_schedule_free(&cmd);
    if (!handled) {
        kl_buf_free(&b);
        return 0;
    }
    if (!b.p && kl_buf_s(&b, "") != 0) {
        kl_buf_free(&b);
        return 0;
    }
    if (reply) *reply = b.p;
    else kl_buf_free(&b);
    return 1;
}

// Run the continuous voice loop. Returns 0 when hands-free was left (Ctrl+C
// or a microphone/recogniser failure); spoken "стоп" only stops the current
// activity and spoken quit/goodbye is answered without leaving the mode.
// cfg.hands_free is cleared on the way out so the REPL falls back to the
// normal prompt instead of re-entering immediately.
int chat_hands_free_loop(Chat *c) {
    if (!c) return 0;
    const int ru = hf_ru(c);
    // Hands-free only makes sense with spoken replies; keep the user's saved
    // settings untouched and enable both switches for this session.
    c->cfg.speak = 1;
    c->cfg.speak_auto = 1;
    g_intr = 0;
    chat_log(ru ? "[hands-free: слушаю; скажите «стоп», чтобы прервать ответ; "
                  "Ctrl+C — выйти из голосового режима]\n"
                : "[hands-free: listening; say \"stop\" to interrupt a reply; "
                  "press Ctrl+C to leave voice mode]\n");
    if (c->cfg.wake_word[0])
        chat_log(ru ? "[hands-free: wake word «%s»]\n"
                    : "[hands-free: wake word \"%s\"]\n", c->cfg.wake_word);
    else
        chat_log(ru ? "[hands-free: можно говорить без обращения]\n"
                    : "[hands-free: no wake word, any speech is a request]\n");
    if (c->cfg.wake_word[0] && c->cfg.wake_ttl > 0)
        chat_log(ru ? "[hands-free: wake-сессия %d с без повторного слова вызова]\n"
                    : "[hands-free: wake session %d s without repeating the wake word]\n",
                 c->cfg.wake_ttl);
    if (c->cfg.barge_in) {
        if (!c->cfg.wake_word[0])
            chat_log(ru ? "[hands-free: barge-in требует слово вызова; выключен]\n"
                        : "[hands-free: barge-in needs a wake word; disabled]\n");
        else
            chat_log(ru ? "[hands-free: barge-in по слову «%s»]\n"
                        : "[hands-free: barge-in on wake word \"%s\"]\n",
                     c->cfg.wake_word);
    }

    time_t awake_until = 0;
    while (!g_intr) {
        char *barged = NULL;
        if (hf_wait_speech(c, &barged)) break;
        int failed = 0, wake_missed = 0;
        HfWakeSig sig = {0};
        char *heard = barged;
        int session = 0;
        if (c->cfg.wake_word[0] && c->cfg.wake_ttl > 0) {
            time_t now = time(NULL);
            if (awake_until && now >= awake_until) {
                awake_until = 0;
                chat_log(ru ? "[hands-free: wake-сессия истекла; скажите «%s»]\n"
                            : "[hands-free: wake session expired; say \"%s\"]\n",
                         c->cfg.wake_word);
            }
            session = awake_until > now;
        }
        if (heard) {
            chat_log(ru ? "[hands-free: перебиваю]\n"
                        : "[hands-free: barge-in]\n");
        } else if (session) {
            ui_voice_hint(ru ? "слушаю…" : "listening…");
            heard = chat_voice_listen_active_ex(20000, &c->cfg, hf_stop, NULL,
                                                &failed, hf_voice_partial, NULL);
            ui_voice_hint(NULL);
        } else {
            ui_voice_hint(ru ? "слушаю…" : "listening…");
            heard = chat_voice_listen_wake_ex(20000, &c->cfg, hf_stop, NULL,
                                              &failed, &wake_missed,
                                              hf_wake_signal, &sig,
                                              hf_voice_partial, NULL);
            ui_voice_hint(NULL);
        }
        if (g_intr) {
            free(heard);
            break;
        }
        if (!barged) {
            if (failed) {
                chat_log(ru ? "[hands-free: микрофон или распознаватель недоступен; "
                              "режим выключен]\n"
                            : "[hands-free: microphone or recogniser unavailable; "
                              "mode off]\n");
                c->cfg.hands_free = 0;
                return 0;
            }
            if (wake_missed && !session) {
                // Ambient talk and noise are transcribed every once in a while
                // and never contain the wake word. Logging that spent the
                // whole screen on repeated "wake word not heard" lines; only
                // show it when explicitly debugging voice input.
                const char *dbg = getenv("KEPLER_VOICE_DEBUG");
                if (c->cfg.wake_word[0] && dbg && *dbg && *dbg != '0')
                    chat_log(ru ? "[hands-free: не услышал wake word]\n"
                                : "[hands-free: wake word not heard]\n");
                continue;
            }
        }
        if (!heard) continue;

        int wake_heard = 0;
        char *request = NULL;
        if (c->cfg.wake_word[0]) {
            wake_heard = speech_wake_match(heard, c->cfg.wake_word);
            if (wake_heard) {
                request = speech_wake_strip(heard, c->cfg.wake_word);
                if (!request) {
                    // Bare wake word: open (or refresh) the listening session.
                    if (c->cfg.wake_ttl > 0) {
                        awake_until = time(NULL) + c->cfg.wake_ttl;
                        if (!barged && !sig.fired) hf_wake_signal(&sig);
                        char when[16];
                        hf_fmt_hhmm(awake_until, when, sizeof when);
                        chat_log(ru ? "[hands-free: сессия активна до %s; слушаю]\n"
                                    : "[hands-free: session active until %s; listening]\n",
                                 when);
                    } else {
                        const char *dbg = getenv("KEPLER_VOICE_DEBUG");
                        if (dbg && *dbg && *dbg != '0')
                            chat_log(ru ? "[hands-free: не услышал wake word]\n"
                                        : "[hands-free: wake word not heard]\n");
                    }
                    free(heard);
                    continue;
                }
            } else if (awake_until && time(NULL) < awake_until) {
                request = hf_trim_dup(heard);
            }
        } else {
            request = speech_wake_strip(heard, c->cfg.wake_word);
            if (request) wake_heard = 1;
        }
        free(heard);
        if (!request) {
            const char *dbg = getenv("KEPLER_VOICE_DEBUG");
            if (!session && c->cfg.wake_word[0] && dbg && *dbg && *dbg != '0')
                chat_log(ru ? "[hands-free: не услышал wake word]\n"
                            : "[hands-free: wake word not heard]\n");
            continue;
        }
        int in_session = c->cfg.wake_word[0] && c->cfg.wake_ttl > 0 &&
                         (wake_heard || (awake_until && time(NULL) < awake_until));
        time_t projected_until = 0;
        if (in_session)
            projected_until = time(NULL) + c->cfg.wake_ttl;
        int cmd = speech_voice_command(request);
        if (cmd == 1) {
            free(request);
            // Spoken "stop" stops playback/work, but never leaves hands-free:
            // only Ctrl+C or /hands-free off in the terminal may turn it off.
            hf_speak_stop_fn();
            chat_log(ru ? "[hands-free: остановлено; слушаю дальше]\n"
                        : "[hands-free: stopped; still listening]\n");
            if (in_session && wake_heard) awake_until = projected_until;
            continue;
        }
        if (cmd == 2) {
            free(request);
            chat_log(ru ? "[hands-free: голосом режим не выключаю; для выхода "
                          "нажмите Ctrl+C в терминале или /hands-free off]\n"
                        : "[hands-free: voice cannot leave the mode; press "
                          "Ctrl+C in the terminal or /hands-free off]\n");
            if (in_session && wake_heard) awake_until = projected_until;
            continue;
        }
        if (cmd == 3) {
            free(request);
            const char *answer = last_answer(c);
            if (answer && *answer) {
                chat_log(ru ? "[hands-free: повторяю]\n"
                            : "[hands-free: repeating]\n");
                hf_speak_play_fn(&c->cfg, answer);
            } else {
                chat_log(ru ? "[hands-free: нечего повторять]\n"
                            : "[hands-free: nothing to repeat]\n");
            }
            if (in_session && wake_heard) awake_until = projected_until;
            continue;
        }
        if (cmd == 4) {
            free(request);
            c->cfg.hands_free = 1;
            const char *msg = ru ? "Голосовой режим включён, слушаю."
                                 : "Hands-free mode is on, listening.";
            chat_log(ru ? "[hands-free: голосовой режим включён]\n"
                        : "[hands-free: hands-free mode on]\n");
            if (c->cfg.speak) hf_speak_play_fn(&c->cfg, msg);
            if (in_session && wake_heard) awake_until = projected_until;
            continue;
        }

        // Full-pass fallback (no streaming ASR) only knows the wake word
        // after the whole phrase is transcribed: still confirm it audibly.
        // Control words (stop/repeat/goodbye) do not need the listening cue.
        if (!barged && !sig.fired && (wake_heard || session || in_session))
            hf_wake_signal(&sig);

        // In the full-screen UI run_turn() prints the user message itself;
        // logging it here as well showed every spoken request twice.
        if (!ui_on())
            chat_log(ru ? "[hands-free: «%s»]\n" : "[hands-free: \"%s\"]\n", request);
        char *sched_reply = NULL;
        if (hf_schedule_run(c, request, &sched_reply)) {
            if (ui_on()) ui_user_message(request);
            if (sched_reply) {
                chat_log("%s\n", sched_reply);
                if (c->cfg.speak) hf_speak_play_fn(&c->cfg, sched_reply);
                free(sched_reply);
            }
            free(request);
            if (in_session) awake_until = projected_until;
            if (g_intr) break;
            continue;
        }
        ChatVoiceSpeaker spk;
        chat_voice_last_speaker(&spk);
        chat_set_voice_speaker(c, &spk);
        c->voice_turn = 1;
        c->voice_wake_heard = wake_heard;
        c->voice_session_until = projected_until;
        c->voice_skipped = 0;
        run_turn(c, request);
        int skipped = c->voice_skipped;
        c->voice_turn = 0;
        c->voice_wake_heard = 0;
        c->voice_session_until = 0;
        if (skipped) {
            chat_log(ru ? "[hands-free: не ко мне]\n"
                        : "[hands-free: not addressed to me]\n");
        } else if (c->cfg.wake_word[0] && c->cfg.wake_ttl > 0) {
            awake_until = time(NULL) + c->cfg.wake_ttl;
        }
        free(request);
        if (g_intr) break;
    }
    if (g_intr) {
        g_intr = 0;
        hf_speak_stop_fn();
        chat_log(ru ? "[hands-free: выключено]\n" : "[hands-free: off]\n");
    }
    c->cfg.hands_free = 0;
    return 0;
}

// ---- responsive background hands-free loop --------------------------------
// The async TUI main thread keeps the keyboard, slash commands, /settings and
// /model live. This background thread only captures and transcribes speech;
// the main thread synchronizes worker/TTS state, drains the spoken-request
// queue and submits requests to the chat worker.

#define HF_BG_QUEUE 16
static KlMutex *g_hfbg_m;
static KlCond *g_hfbg_cv;
static KlThread *g_hfbg_thread;
static int g_hfbg_sync_once;
static void hfbg_sync_init(void) {
    g_hfbg_m = kl_mutex_new();
    g_hfbg_cv = kl_cond_new();
}
static void hfbg_sync(void) { kl_once(&g_hfbg_sync_once, hfbg_sync_init); }
static int g_hfbg_on, g_hfbg_stop, g_hfbg_failed;
static int g_hfbg_allow_idle, g_hfbg_allow_barge, g_hfbg_skip_barge;
static time_t g_hfbg_until;       // active wake-session deadline (epoch)
static int g_hfbg_turn_active;    // dispatched voice turn still in the worker
static ChatConfig g_hfbg_cfg;
typedef struct {
    char *text;
    ChatVoiceSpeaker spk;
    int wake_heard;
} HfbgItem;
static HfbgItem g_hfbg_q[HF_BG_QUEUE];
static int g_hfbg_qn;

static int hfbg_ru(const ChatConfig *cfg) {
    return cfg && cfg->lang[0] && !strcmp(cfg->lang, "ru");
}

static int hfbg_stop_idle(void *ctx) {
    (void)ctx;
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    int stop = g_hfbg_stop || !g_hfbg_allow_idle;
    kl_mutex_unlock(g_hfbg_m);
    return stop;
}

static int hfbg_stop_barge(void *ctx) {
    HfBarge *b = ctx;
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    // Once the wake word fired, let the phrase finish even though TTS has
    // stopped and the main thread has already cleared allow_barge.
    int stop = g_hfbg_stop ||
               (!b->woken && (!g_hfbg_allow_barge || !hf_speak_busy_fn()));
    kl_mutex_unlock(g_hfbg_m);
    return stop;
}

static void hfbg_push(const char *text, int wake_heard) {
    if (!text || !*text) return;
    char *copy = strdup(text);
    if (!copy) return;
    ChatVoiceSpeaker spk;
    chat_voice_last_speaker(&spk);
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    if (g_hfbg_qn < HF_BG_QUEUE) {
        g_hfbg_q[g_hfbg_qn].text = copy;
        g_hfbg_q[g_hfbg_qn].spk = spk;
        g_hfbg_q[g_hfbg_qn].wake_heard = wake_heard;
        g_hfbg_qn++;
    } else free(copy);
    kl_cond_broadcast(g_hfbg_cv);
    kl_mutex_unlock(g_hfbg_m);
}

static int hfbg_pop(HfbgItem *out) {
    int got = 0;
    memset(out, 0, sizeof *out);
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    if (g_hfbg_qn > 0) {
        *out = g_hfbg_q[0];
        memmove(g_hfbg_q, g_hfbg_q + 1, sizeof *g_hfbg_q * (size_t)(g_hfbg_qn - 1));
        g_hfbg_qn--;
        got = 1;
    }
    kl_mutex_unlock(g_hfbg_m);
    return got;
}

static int hfbg_hard_stopped(void) {
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    int stop = g_hfbg_stop;
    kl_mutex_unlock(g_hfbg_m);
    return stop;
}

static int hfbg_idle_allowed(void) {
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    int ok = !g_hfbg_stop && g_hfbg_allow_idle;
    kl_mutex_unlock(g_hfbg_m);
    return ok;
}

static int hfbg_barge_allowed(void) {
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    int ok = !g_hfbg_stop && g_hfbg_allow_barge && !g_hfbg_skip_barge;
    kl_mutex_unlock(g_hfbg_m);
    return ok;
}

static void *hfbg_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
        hfbg_sync(); kl_mutex_lock(g_hfbg_m);
        while (!g_hfbg_stop && g_hfbg_qn == 0) {
            if (g_hfbg_allow_idle || !g_hfbg_allow_barge) g_hfbg_skip_barge = 0;
            int idle = g_hfbg_allow_idle;
            int barge = !idle && g_hfbg_allow_barge && !g_hfbg_skip_barge;
            if (idle || barge) break;
            kl_cond_wait(g_hfbg_cv, g_hfbg_m);
        }
        if (g_hfbg_stop) {
            kl_mutex_unlock(g_hfbg_m);
            break;
        }
        int queued = g_hfbg_qn > 0;
        int idle = !queued && g_hfbg_allow_idle;
        int barge = !queued && !idle && g_hfbg_allow_barge && !g_hfbg_skip_barge;
        ChatConfig cfg = g_hfbg_cfg;
        kl_mutex_unlock(g_hfbg_m);
        if (queued) {
            // Wait for the main thread to dispatch the pending phrase so a
            // new capture cannot overlap its turn or playback.
            kl_sleep_ms(20);
            continue;
        }
        int ru = hfbg_ru(&cfg);
        int failed = 0, wake_missed = 0;
        char *heard = NULL;
        if (barge) {
            HfBarge b = {0};
            heard = chat_voice_listen_wake_ex(20000, &cfg, hfbg_stop_barge, &b,
                                              &failed, &wake_missed,
                                              hf_barge_wake, &b,
                                              hf_voice_partial, NULL);
            ui_voice_hint(NULL);
            if (hfbg_hard_stopped()) { free(heard); break; }
            // Playback ending or the main thread pausing barge-in ends the
            // capture normally; that is not a microphone failure.
            int still = hfbg_barge_allowed();
            if (!b.woken && !still) { free(heard); continue; }
            if (failed) {
                free(heard);
                if (b.woken || !still) continue;
                hfbg_sync(); kl_mutex_lock(g_hfbg_m);
                g_hfbg_skip_barge = 1;
                kl_mutex_unlock(g_hfbg_m);
                chat_log(ru ? "[hands-free: микрофон недоступен во время озвучки; "
                              "barge-in выключен до конца ответа]\n"
                            : "[hands-free: microphone unavailable during playback; "
                              "barge-in off for the rest of this reply]\n");
                continue;
            }
            if (heard && speech_wake_match(heard, cfg.wake_word)) {
                hf_speak_stop_fn();
                char *request = speech_wake_strip(heard, cfg.wake_word);
                if (request) hfbg_push(request, 1);
                free(request);
            }
            free(heard);
            continue;
        }
        if (!idle) continue;

        int session = 0;
        if (cfg.wake_word[0] && cfg.wake_ttl > 0) {
            time_t now = time(NULL), until;
            hfbg_sync(); kl_mutex_lock(g_hfbg_m);
            until = g_hfbg_until;
            if (until && now >= until) {
                g_hfbg_until = 0;
                kl_mutex_unlock(g_hfbg_m);
                chat_log(ru ? "[hands-free: wake-сессия истекла; скажите «%s»]\n"
                            : "[hands-free: wake session expired; say \"%s\"]\n",
                         cfg.wake_word);
                until = 0;
            } else {
                kl_mutex_unlock(g_hfbg_m);
            }
            session = until > now;
        }
        ui_voice_hint(ru ? "слушаю…" : "listening…");
        HfWakeSig sig = {0};
        if (session)
            heard = chat_voice_listen_active_ex(20000, &cfg, hfbg_stop_idle,
                                                NULL, &failed, hf_voice_partial,
                                                NULL);
        else
            heard = chat_voice_listen_wake_ex(20000, &cfg, hfbg_stop_idle, NULL,
                                              &failed, &wake_missed,
                                              hf_wake_signal, &sig,
                                              hf_voice_partial, NULL);
        ui_voice_hint(NULL);
        if (hfbg_hard_stopped()) { free(heard); break; }
        // A pause (turn/model/settings busy) stops capture early; discard its
        // partial result and wait for the next idle window.
        if (!hfbg_idle_allowed()) { free(heard); continue; }
        if (failed) {
            hfbg_sync(); kl_mutex_lock(g_hfbg_m);
            g_hfbg_failed = 1;
            kl_cond_broadcast(g_hfbg_cv);
            kl_mutex_unlock(g_hfbg_m);
            free(heard);
            break;
        }
        if (!heard) continue;
        int wake_heard = 0;
        char *request = NULL;
        if (cfg.wake_word[0]) {
            wake_heard = speech_wake_match(heard, cfg.wake_word);
            if (wake_heard) {
                request = speech_wake_strip(heard, cfg.wake_word);
                if (!request) {
                    if (cfg.wake_ttl > 0) {
                        time_t until = time(NULL) + cfg.wake_ttl;
                        hfbg_sync(); kl_mutex_lock(g_hfbg_m);
                        g_hfbg_until = until;
                        kl_mutex_unlock(g_hfbg_m);
                        if (!sig.fired) hf_wake_signal(&sig);
                        char when[16];
                        hf_fmt_hhmm(until, when, sizeof when);
                        chat_log(ru ? "[hands-free: сессия активна до %s; слушаю]\n"
                                    : "[hands-free: session active until %s; listening]\n",
                                 when);
                    }
                    free(heard);
                    continue;
                }
            } else if (session) {
                request = hf_trim_dup(heard);
            }
        } else {
            request = speech_wake_strip(heard, cfg.wake_word);
            if (request) wake_heard = 1;
        }
        free(heard);
        if (!request) continue;
        if (!sig.fired && (wake_heard || !cfg.wake_word[0])) hf_wake_signal(&sig);
        hfbg_push(request, wake_heard);
        free(request);
    }
    return NULL;
}

static void hfbg_session_extend(const ChatConfig *cfg) {
    if (!cfg || !cfg->wake_word[0] || cfg->wake_ttl <= 0) return;
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    g_hfbg_until = time(NULL) + cfg->wake_ttl;
    kl_mutex_unlock(g_hfbg_m);
}

static void hfbg_dispatch(Chat *c, char *request, const ChatVoiceSpeaker *spk,
                          int wake_heard) {
    const int ru = hf_ru(c);
    int cmd = speech_voice_command(request);
    if (cmd == 1) {
        hf_speak_stop_fn();
        chat_log(ru ? "[hands-free: остановлено; слушаю дальше]\n"
                    : "[hands-free: stopped; still listening]\n");
        if (wake_heard) hfbg_session_extend(&c->cfg);
        return;
    }
    if (cmd == 2) {
        chat_log(ru ? "[hands-free: голосом режим не выключаю; для выхода "
                      "нажмите Ctrl+C в терминале или /hands-free off]\n"
                    : "[hands-free: voice cannot leave the mode; press "
                      "Ctrl+C in the terminal or /hands-free off]\n");
        if (wake_heard) hfbg_session_extend(&c->cfg);
        return;
    }
    if (cmd == 3) {
        const char *answer = last_answer(c);
        if (answer && *answer) {
            chat_log(ru ? "[hands-free: повторяю]\n"
                        : "[hands-free: repeating]\n");
            hf_speak_play_fn(&c->cfg, answer);
        } else {
            chat_log(ru ? "[hands-free: нечего повторять]\n"
                        : "[hands-free: nothing to repeat]\n");
        }
        if (wake_heard) hfbg_session_extend(&c->cfg);
        return;
    }
    if (cmd == 4) {
        c->cfg.hands_free = 1;
        const char *msg = ru ? "Голосовой режим включён, слушаю."
                             : "Hands-free mode is on, listening.";
        chat_log(ru ? "[hands-free: голосовой режим включён]\n"
                    : "[hands-free: hands-free mode on]\n");
        if (c->cfg.speak) hf_speak_play_fn(&c->cfg, msg);
        if (wake_heard) hfbg_session_extend(&c->cfg);
        return;
    }
    if (!ui_on())
        chat_log(ru ? "[hands-free: «%s»]\n" : "[hands-free: \"%s\"]\n", request);
    time_t projected = 0;
    if (c->cfg.wake_word[0] && c->cfg.wake_ttl > 0) {
        time_t now = time(NULL), until = 0;
        hfbg_sync(); kl_mutex_lock(g_hfbg_m);
        until = g_hfbg_until;
        kl_mutex_unlock(g_hfbg_m);
        if (wake_heard || until > now) projected = now + c->cfg.wake_ttl;
    }
    char *sched_reply = NULL;
    if (hf_schedule_run(c, request, &sched_reply)) {
        if (ui_on()) ui_user_message(request);
        if (sched_reply) {
            chat_log("%s\n", sched_reply);
            if (c->cfg.speak) hf_speak_play_fn(&c->cfg, sched_reply);
            free(sched_reply);
        }
        if (projected) {
            hfbg_sync(); kl_mutex_lock(g_hfbg_m);
            g_hfbg_until = projected;
            kl_mutex_unlock(g_hfbg_m);
        }
        return;
    }
    chat_set_voice_speaker(c, spk);
    // The worker runs run_turn() later; it reads the per-turn voice context
    // from Chat, so arm it before submitting and keep it until the turn ends.
    c->voice_turn = 1;
    c->voice_wake_heard = wake_heard;
    c->voice_session_until = projected;
    c->voice_skipped = 0;
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    g_hfbg_turn_active = 1;
    kl_mutex_unlock(g_hfbg_m);
    chat_async_submit(c, request);
}

void chat_hands_free_stop(Chat *c) {
    (void)c;
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    int on = g_hfbg_on;
    g_hfbg_stop = 1;
    g_hfbg_allow_idle = g_hfbg_allow_barge = 0;
    g_hfbg_skip_barge = 0;
    kl_cond_broadcast(g_hfbg_cv);
    kl_mutex_unlock(g_hfbg_m);
    if (!on) return;
    kl_thread_join(g_hfbg_thread, NULL, 0);
    kl_thread_free(g_hfbg_thread);
    g_hfbg_thread = NULL;
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    g_hfbg_on = 0;
    g_hfbg_stop = 0;
    g_hfbg_failed = 0;
    g_hfbg_until = 0;
    g_hfbg_turn_active = 0;
    for (int i = 0; i < g_hfbg_qn; i++) free(g_hfbg_q[i].text);
    g_hfbg_qn = 0;
    kl_mutex_unlock(g_hfbg_m);
    ui_voice_hint(NULL);
}

void chat_hands_free_sync(Chat *c) {
    if (!c) return;
    if (!c->cfg.hands_free) {
        chat_hands_free_stop(c);
        return;
    }
    if (!c->async) return;   // non-TTY/synchronous fallback uses the old loop
    if (!c->cfg.speak) c->cfg.speak = 1;
    if (!c->cfg.speak_auto) c->cfg.speak_auto = 1;

    ChatConfig snap = c->cfg;

    int started = 0;
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    if (!g_hfbg_on) {
        g_hfbg_stop = 0;
        g_hfbg_failed = 0;
        g_hfbg_allow_idle = g_hfbg_allow_barge = 0;
        g_hfbg_skip_barge = 0;
        g_hfbg_until = 0;
        g_hfbg_turn_active = 0;
        for (int i = 0; i < g_hfbg_qn; i++) free(g_hfbg_q[i].text);
        g_hfbg_qn = 0;
        g_hfbg_cfg = snap;
        g_hfbg_thread = kl_thread_start(hfbg_thread_fn, NULL, NULL, 0);
        if (g_hfbg_thread) {
            g_hfbg_on = 1;
            started = 1;
        }
    } else {
        g_hfbg_cfg = snap;
    }
    int failed = g_hfbg_failed;
    kl_mutex_unlock(g_hfbg_m);

    if (!g_hfbg_on) return;
    const int ru = hfbg_ru(&snap);
    if (started) {
        chat_log(ru ? "[hands-free: слушаю; скажите «стоп», чтобы прервать ответ; "
                      "Ctrl+C — выйти из голосового режима]\n"
                    : "[hands-free: listening; say \"stop\" to interrupt a reply; "
                      "press Ctrl+C to leave voice mode]\n");
        if (snap.wake_word[0])
            chat_log(ru ? "[hands-free: wake word «%s»]\n"
                        : "[hands-free: wake word \"%s\"]\n", snap.wake_word);
        else
            chat_log(ru ? "[hands-free: можно говорить без обращения]\n"
                        : "[hands-free: no wake word, any speech is a request]\n");
        if (snap.barge_in) {
            if (!snap.wake_word[0])
                chat_log(ru ? "[hands-free: barge-in требует слово вызова; выключен]\n"
                            : "[hands-free: barge-in needs a wake word; disabled]\n");
            else
                chat_log(ru ? "[hands-free: barge-in по слову «%s»]\n"
                            : "[hands-free: barge-in on wake word \"%s\"]\n",
                         snap.wake_word);
        }
    }
    if (failed) {
        chat_log(ru ? "[hands-free: микрофон или распознаватель недоступен; "
                      "режим выключен]\n"
                    : "[hands-free: microphone or recogniser unavailable; "
                      "mode off]\n");
        c->cfg.hands_free = 0;
        chat_hands_free_stop(c);
        return;
    }

    int busy = chat_async_busy(c);
    if (g_hfbg_turn_active && !busy) {
        g_hfbg_turn_active = 0;
        int skipped = c->voice_skipped;
        int was_voice = c->voice_turn;
        c->voice_turn = 0;
        c->voice_wake_heard = 0;
        c->voice_session_until = 0;
        if (was_voice && skipped) {
            chat_log(ru ? "[hands-free: не ко мне]\n"
                        : "[hands-free: not addressed to me]\n");
        } else if (was_voice) {
            hfbg_session_extend(&c->cfg);
        }
    }
    int speaking = chat_speak_busy();
    if (!busy) {
        HfbgItem item;
        if (hfbg_pop(&item)) {
            hfbg_dispatch(c, item.text, &item.spk, item.wake_heard);
            free(item.text);
            busy = chat_async_busy(c);
            speaking = chat_speak_busy();
        }
    }
    int allow_idle = !busy && !speaking;
    int allow_barge = !busy && speaking && snap.barge_in && snap.wake_word[0];
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    g_hfbg_allow_idle = allow_idle;
    g_hfbg_allow_barge = allow_barge;
    kl_cond_broadcast(g_hfbg_cv);
    kl_mutex_unlock(g_hfbg_m);
}
