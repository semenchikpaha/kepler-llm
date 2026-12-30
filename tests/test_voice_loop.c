#if defined(_WIN32)
// POSIX-only integration harness (shell scripts, fd redirection, popen or
// POSIX temp/files); Windows coverage tracks docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_voice_loop: POSIX integration harness\n");
    return 0;
}
#else
// test_voice_loop — hands-free voice loop and silence-terminated listening.
//
// No model, no microphone and no terminal: a fake `arecord` writes a short
// synthetic utterance to the capture pipe, and the external ASR command is a
// script that pops the next transcript from a file. The loop's turn runner is
// stubbed so only listening, wake-word matching, controls and exit semantics
// are exercised.
#define _POSIX_C_SOURCE 200809L
#include "chat_internal.h"
#include "kl_platform.h"
#include "presence.h"
#include "test_util.h"
#include "audio_capture.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// chat_speak.c/tests share the no-op logger defined in test_speak.c.
int run_turn_calls;
int run_turn_stop_after;
int run_turn_hf_seen = -1;
int run_turn_skips;
int run_turn_skip_at;
int run_turn_voice_turn = -1;
int run_turn_wake_heard = -1;
long run_turn_session_until;
char run_turn_last[512];
volatile sig_atomic_t g_intr;

void run_turn(Chat *c, const char *line) {
    run_turn_calls++;
    run_turn_hf_seen = c ? c->cfg.hands_free : -1;
    run_turn_voice_turn = c ? c->voice_turn : -1;
    run_turn_wake_heard = c ? c->voice_wake_heard : -1;
    run_turn_session_until = c ? (long)c->voice_session_until : 0;
    if (c) c->voice_skipped = run_turn_skips ||
        (run_turn_skip_at > 0 && run_turn_calls == run_turn_skip_at);
    snprintf(run_turn_last, sizeof run_turn_last, "%s", line ? line : "");
    if (run_turn_stop_after > 0 && run_turn_calls >= run_turn_stop_after)
        g_intr = 1;   // simulate Ctrl+C after this turn
}

static KlMutex *g_hint_m;
static int g_hint_once;
static void hint_sync_init(void) { g_hint_m = kl_mutex_new(); }
static KlMutex *hint_m(void) {
    kl_once(&g_hint_once, hint_sync_init);
    return g_hint_m;
}
static char g_last_hint[160];
void ui_voice_hint(const char *text) {
    kl_mutex_lock(hint_m());
    snprintf(g_last_hint, sizeof g_last_hint, "%s", text ? text : "");
    kl_mutex_unlock(hint_m());
}
static int hint_contains(const char *needle) {
    kl_mutex_lock(hint_m());
    int ok = strstr(g_last_hint, needle) != NULL;
    kl_mutex_unlock(hint_m());
    return ok;
}
static void sleep_ms(int ms) {
    kl_sleep_ms(ms);
}
static int wait_hint(const char *needle, int present, int ms) {
    for (int i = 0; i < ms / 10; i++) {
        int has = hint_contains(needle);
        if (present ? has : !has) return 1;
        sleep_ms(10);
    }
    return 0;
}
static int fake_ui_on;
int ui_on(void) { return fake_ui_on; }
void ui_user_message(const char *s) { (void)s; }

// chat_turn.c is not part of the test library; the loop only asks it for the
// last reply when the user says "повтори". NULL exercises "nothing to repeat".
const char *last_answer(const Chat *c) {
    (void)c;
    return NULL;
}

// Include the implementation so this test can call the loop without linking
// the chat frontend (run_turn is stubbed above).
#include "../tools/chat_voice_loop.c"

// Fake playback for the barge-in test: the reply stays "playing" until the
// loop stops it through the voice-loop seams.
static int fake_busy, fake_stop_calls;
static int fake_speak_busy(void) { return fake_busy; }
static int fake_speak_stop(void) { fake_stop_calls++; fake_busy = 0; return 1; }

static int fake_chime_calls;
static void fake_chime(void) { fake_chime_calls++; }

static int fake_play_calls;
static char fake_play_last[256];
static int fake_speak_play(const ChatConfig *cfg, const char *text) {
    (void)cfg;
    fake_play_calls++;
    snprintf(fake_play_last, sizeof fake_play_last, "%s", text ? text : "");
    return 0;
}

static int fails;
static void check(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

static int write_file(const char *path, const void *data, size_t n, int exe) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    if (n && fwrite(data, 1, n, f) != n) { fclose(f); return -1; }
    fclose(f);
    return exe ? kl_file_chmod(path, 0755) : 0;
}

static void put_text(const char *path, const char *text) {
    if (write_file(path, text, strlen(text), 0) != 0) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(1);
    }
}

int main(void) {
    char *dir = test_mkdtemp("kepler-voice");
    if (!dir) { perror("temp dir"); return 1; }
    char bin[PATH_MAX], pcm[PATH_MAX], queue[PATH_MAX], asr[PATH_MAX], empty[PATH_MAX];
    snprintf(bin, sizeof bin, "%s/bin", dir);
    snprintf(empty, sizeof empty, "%s/empty", dir);
    kl_dir_create_p(bin, 0755, NULL, 0);
    kl_dir_create_p(empty, 0755, NULL, 0);
    snprintf(pcm, sizeof pcm, "%s/speech.raw", dir);
    snprintf(queue, sizeof queue, "%s/queue.txt", dir);
    snprintf(asr, sizeof asr, "%s/asr.sh", dir);

    // 0.25 s silence, 0.5 s 440 Hz tone, then a long tail at 16 kHz mono
    // S16_LE. The tail must outlast the default 1600 ms silence hang and the
    // 3000 ms wake-gated hang so the capture ends by silence, not EOF.
    FILE *pf = fopen(pcm, "wb");
    if (!pf) { perror(pcm); free(dir); return 1; }
    for (int i = 0; i < 4000; i++) { short z = 0; fwrite(&z, 2, 1, pf); }
    for (int i = 0; i < 8000; i++) {
        short v = (short)(8000 * ((i % 36 < 18) ? 1 : -1));   // square tone
        fwrite(&v, 2, 1, pf);
    }
    for (int i = 0; i < 16000 * 32 / 10; i++) { short z = 0; fwrite(&z, 2, 1, pf); }
    fclose(pf);

    char script[PATH_MAX + 80];
    snprintf(script, sizeof script,
             "#!/bin/sh\n/bin/cat \"$FAKE_PCM\"\n");
    char arec[PATH_MAX];
    snprintf(arec, sizeof arec, "%s/arecord", bin);
    check(write_file(arec, script, strlen(script), 1) == 0, "fake arecord written");
    const char *asr_script =
        "#!/bin/sh\n"
        "f=\"$FAKE_ASR_QUEUE\"\n"
        "line=$(head -n 1 \"$f\")\n"
        "if [ -n \"$line\" ]; then tail -n +2 \"$f\" > \"$f.next\"; mv \"$f.next\" \"$f\"; fi\n"
        "printf '%s\\n' \"$line\"\n";
    check(write_file(asr, asr_script, strlen(asr_script), 1) == 0, "fake asr written");

    char oldpath[4096];
    snprintf(oldpath, sizeof oldpath, "%s", getenv("PATH") ? getenv("PATH") : "");
    char newpath[PATH_MAX + 4096];
    snprintf(newpath, sizeof newpath, "%s:%s", bin, oldpath);
    kl_env_set("PATH", newpath);
    kl_env_set("FAKE_PCM", pcm);
    kl_env_set("FAKE_ASR_QUEUE", queue);
    kl_env_set("XDG_RUNTIME_DIR", dir);
    kl_env_set("KEPLER_AUDIO_SRC", NULL);
    kl_env_set("KEPLER_ASR_CMD", NULL);
    kl_env_set("KEPLER_ASR_NATIVE", NULL);
    kl_env_set("KEPLER_VAD_ONNX", NULL);
    kl_env_set("KEPLER_VAD_MANIFEST", NULL);
    kl_env_set("KEPLER_VAD", "0");   // deterministic energy fallback
    char presencedir[PATH_MAX];
    snprintf(presencedir, sizeof presencedir, "%s/presence", dir);
    kl_env_set("KEPLER_PRESENCE_DIR", presencedir);

    hf_chime_fn = fake_chime;   // never touch the sound device in tests

    ChatConfig cfg;
    chatc_defaults(&cfg);
    snprintf(cfg.asr_cmd, sizeof cfg.asr_cmd, "%s", asr);
    snprintf(cfg.speak_model, sizeof cfg.speak_model, "%s/no-voice-model", dir);
    kl_env_set("KEPLER_TTS_ONNX", NULL);
    kl_env_set("KEPLER_TTS_VOCAB", NULL);
    kl_env_set("KEPLER_TTS_CONFIG", NULL);

    // Direct listen: one silence-terminated turn reaches ASR and comes back.
    put_text(queue, "Кеплер, открой браузер\n");
    int failed = 0;
    char *heard = chat_voice_listen(5000, &cfg, NULL, NULL, &failed);
    check(failed == 0 && heard && !strcmp(heard, "Кеплер, открой браузер"),
          "listen: silence-terminated capture is transcribed");
    free(heard);

    // Without the streaming package the wake-gated variant falls back to the
    // full pass; the loop still checks/strips the wake word itself.
    put_text(queue, "Кеплер, покажи экран\n");
    failed = 0;
    int wake_missed = 1;
    snprintf(cfg.wake_word, sizeof cfg.wake_word, "кеплер");
    heard = chat_voice_listen_wake(5000, &cfg, NULL, NULL, &failed,
                                   &wake_missed);
    check(failed == 0 && wake_missed == 0 && heard &&
          !strcmp(heard, "Кеплер, покажи экран"),
          "listen: wake-gated variant falls back to full transcription");
    free(heard);
    cfg.wake_word[0] = 0;

    // Missing microphone: listening reports failure so the loop can stop.
    kl_env_set("PATH", empty);
    failed = 0;
    heard = chat_voice_listen(2000, &cfg, NULL, NULL, &failed);
    check(!heard && failed == 1, "listen: unavailable microphone sets failed");
    free(heard);
    kl_env_set("PATH", newpath);

    // Loop: ignored wake word, repeat, request, spoken stop (keeps listening),
    // spoken goodbye (does not exit), spoken enable confirmation, then Ctrl+C.
    hf_speak_play_fn = fake_speak_play;
    hf_speak_stop_fn = fake_speak_stop;
    fake_play_calls = fake_stop_calls = 0;
    fake_play_last[0] = 0;
    fake_chime_calls = 0;
    run_turn_calls = 0;
    run_turn_stop_after = 2;
    run_turn_hf_seen = -1;
    run_turn_last[0] = 0;
    g_intr = 0;
    put_text(queue,
             "привет без обращения\n"
             "Кеплер, повтори\n"
             "Кеплер, открой браузер\n"
             "Кеплер, стоп\n"
             "Кеплер, выход\n"
             "Кеплер, включи режим свободные руки\n"
             "Кеплер, закрой окно\n");
    Chat c;
    memset(&c, 0, sizeof c);
    c.cfg = cfg;
    c.cfg.hands_free = 1;
    snprintf(c.cfg.lang, sizeof c.cfg.lang, "ru");
    snprintf(c.cfg.wake_word, sizeof c.cfg.wake_word, "кеплер");
    int ex = chat_hands_free_loop(&c);
    check(ex == 0 && run_turn_calls == 2 && !strcmp(run_turn_last, "закрой окно"),
          "loop: wake word, request, stop and goodbye keep listening");
    check(run_turn_hf_seen == 1, "loop: hands_free stays on after stop/goodbye");
    check(fake_stop_calls >= 1 && fake_play_calls == 1 &&
          strstr(fake_play_last, "Голосовой режим включён"),
          "loop: stop stops playback; spoken enable confirms hands-free");
    check(!c.cfg.hands_free && c.cfg.speak && c.cfg.speak_auto,
          "loop: only Ctrl+C leaves mode and keeps spoken replies on");
    check(fake_chime_calls == 2,
          "loop: each accepted request plays the listening chime once");
    hf_speak_stop_fn = chat_speak_stop;

    // No wake word: built-in jarvis is optional; spoken goodbye does not exit.
    run_turn_calls = 0;
    run_turn_stop_after = 1;
    run_turn_last[0] = 0;
    g_intr = 0;
    put_text(queue,
             "выход\n"
             "Джарвис, сделай это\n"
             "сделай ещё\n");
    memset(&c, 0, sizeof c);
    c.cfg = cfg;
    c.cfg.hands_free = 1;
    ex = chat_hands_free_loop(&c);
    check(ex == 0 && run_turn_calls == 1 && !strcmp(run_turn_last, "сделай это"),
          "loop: built-in wake word, spoken goodbye keeps session alive");

    // Wake session: a bare wake word opens the window; further phrases need
    // no wake word; a skipped "not to me" reply still runs the turn but is
    // reported as skipped and does not extend the window.
    run_turn_calls = 0;
    run_turn_stop_after = 0;
    run_turn_skips = 0;
    run_turn_voice_turn = -1;
    run_turn_wake_heard = -1;
    run_turn_session_until = 0;
    g_intr = 0;
    put_text(queue,
             "Кеплер\n"
             "какая погода\n"
             "просто разговор\n"
             "закрой окно\n");
    memset(&c, 0, sizeof c);
    c.cfg = cfg;
    c.cfg.hands_free = 1;
    c.cfg.wake_ttl = 300;
    snprintf(c.cfg.lang, sizeof c.cfg.lang, "ru");
    snprintf(c.cfg.wake_word, sizeof c.cfg.wake_word, "кеплер");
    // The second request is a background phrase whose model reply is the
    // sentinel; the loop still finishes normally and stops after turn three.
    run_turn_skips = 0;
    run_turn_skip_at = 2;
    run_turn_stop_after = 3;
    ex = chat_hands_free_loop(&c);
    check(ex == 0 && run_turn_calls == 3 &&
          !strcmp(run_turn_last, "закрой окно") &&
          run_turn_voice_turn == 1 && run_turn_wake_heard == 0 &&
          run_turn_session_until > (long)time(NULL),
          "wake session: bare wake word opens the session; no-wake phrases run");
    check(!c.voice_turn && !c.voice_wake_heard && !c.voice_session_until,
          "wake session: per-turn voice context is cleared after the turn");
    run_turn_skip_at = 0;

    // Barge-in (opt-in, needs a wake word): while a reply is playing, a
    // phrase without the wake word is discarded and TTS keeps going; a phrase
    // starting with the wake word stops TTS and becomes the next request.
    memset(&c, 0, sizeof c);
    c.cfg = cfg;
    c.cfg.hands_free = 1;
    snprintf(c.cfg.wake_word, sizeof c.cfg.wake_word, "кеплер");
    check(!hf_barge_active(&c), "barge: off by default");
    c.cfg.barge_in = 1;
    check(hf_barge_active(&c), "barge: active with barge_in and wake word");
    c.cfg.wake_word[0] = 0;
    check(!hf_barge_active(&c), "barge: requires a wake word");
    snprintf(c.cfg.wake_word, sizeof c.cfg.wake_word, "кеплер");
    run_turn_calls = 0;
    run_turn_stop_after = 2;
    run_turn_last[0] = 0;
    g_intr = 0;
    hf_speak_busy_fn = fake_speak_busy;
    hf_speak_stop_fn = fake_speak_stop;
    fake_busy = 1;
    fake_stop_calls = 0;
    put_text(queue,
             "просто болтовня\n"
             "Кеплер, открой браузер\n"
             "Кеплер, стоп\n"
             "Кеплер, закрой окно\n");
    ex = chat_hands_free_loop(&c);
    check(ex == 0 && run_turn_calls == 2 &&
          !strcmp(run_turn_last, "закрой окно") && fake_stop_calls >= 2 &&
          !fake_busy,
          "barge: wake word interrupts TTS; spoken stop also stops playback");
    hf_speak_busy_fn = chat_speak_busy;
    hf_speak_stop_fn = chat_speak_stop;
    hf_speak_play_fn = chat_speak_play;
    fake_busy = 0;

    // Capture unavailable inside the loop turns hands-free off cleanly.
    run_turn_calls = 0;
    run_turn_stop_after = 0;
    g_intr = 0;
    kl_env_set("PATH", empty);
    memset(&c, 0, sizeof c);
    c.cfg = cfg;
    c.cfg.hands_free = 1;
    ex = chat_hands_free_loop(&c);
    check(ex == 0 && run_turn_calls == 0 && !c.cfg.hands_free,
          "loop: capture failure disables hands-free instead of looping");
    kl_env_set("PATH", newpath);

    // Responsive async TUI path: the background voice thread must pause on
    // turn/model/settings busy and abort cleanly on stop without reporting a
    // microphone failure (which would disable hands-free).
    char slowbin[PATH_MAX];
    snprintf(slowbin, sizeof slowbin, "%s/slowbin", dir);
    kl_dir_create_p(slowbin, 0755, NULL, 0);
    char slowarec[PATH_MAX];
    snprintf(slowarec, sizeof slowarec, "%s/arecord", slowbin);
    const char *slow_script =
        "#!/bin/sh\n"
        "while :; do /bin/dd if=/dev/zero bs=640 count=1 2>/dev/null; /bin/sleep 0.02; done\n";
    check(write_file(slowarec, slow_script, strlen(slow_script), 1) == 0,
          "async hands-free: slow fake capture written");
    char slowpath[PATH_MAX + 4096];
    snprintf(slowpath, sizeof slowpath, "%s:%s", slowbin, newpath);
    kl_env_set("PATH", slowpath);
    ChatConfig bgcfg = cfg;
    bgcfg.wake_word[0] = 0;
    snprintf(bgcfg.lang, sizeof bgcfg.lang, "en");
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    g_hfbg_stop = 0;
    g_hfbg_failed = 0;
    g_hfbg_allow_idle = 1;
    g_hfbg_allow_barge = 0;
    g_hfbg_skip_barge = 0;
    g_hfbg_cfg = bgcfg;
    for (int i = 0; i < g_hfbg_qn; i++) free(g_hfbg_q[i].text);
    g_hfbg_qn = 0;
    kl_mutex_unlock(g_hfbg_m);
    ui_voice_hint(NULL);
    KlThread *bgth = kl_thread_start(hfbg_thread_fn, NULL, NULL, 0);
    int bgstarted = bgth != NULL;
    check(bgstarted && wait_hint("listening", 1, 2000),
          "async hands-free: background listener starts");
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    g_hfbg_allow_idle = 0;
    kl_cond_broadcast(g_hfbg_cv);
    kl_mutex_unlock(g_hfbg_m);
    check(wait_hint("listening", 0, 2000),
          "async hands-free: busy main thread pauses listening");
    sleep_ms(120);
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    int bgpaused_q = g_hfbg_qn, bgpaused_fail = g_hfbg_failed;
    g_hfbg_allow_idle = 1;
    kl_cond_broadcast(g_hfbg_cv);
    kl_mutex_unlock(g_hfbg_m);
    check(!bgpaused_q && !bgpaused_fail &&
          wait_hint("listening", 1, 2000),
          "async hands-free: pause is not a failure and resumes after busy");
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    g_hfbg_stop = 1;
    g_hfbg_allow_idle = g_hfbg_allow_barge = 0;
    kl_cond_broadcast(g_hfbg_cv);
    kl_mutex_unlock(g_hfbg_m);
    if (bgstarted) { kl_thread_join(bgth, NULL, 0); kl_thread_free(bgth); }
    hfbg_sync(); kl_mutex_lock(g_hfbg_m);
    check(!g_hfbg_failed,
          "async hands-free: aborting listen does not disable hands-free");
    for (int i = 0; i < g_hfbg_qn; i++) free(g_hfbg_q[i].text);
    g_hfbg_qn = 0;
    g_hfbg_stop = 0;
    g_hfbg_failed = 0;
    kl_mutex_unlock(g_hfbg_m);
    kl_env_set("PATH", newpath);
    kl_file_remove(slowarec, NULL, 0);
    kl_dir_remove(slowbin, NULL, 0);

    // Async TUI dispatch must arm the per-turn voice context before handing
    // the phrase to the worker, otherwise voice notes and wake sessions are
    // silently lost in the full-screen UI.
    {
        Chat vc;
        memset(&vc, 0, sizeof vc);
        vc.cfg = bgcfg;
        snprintf(vc.cfg.wake_word, sizeof vc.cfg.wake_word, "кеплер");
        vc.cfg.wake_ttl = 300;
        ChatVoiceSpeaker sp;
        memset(&sp, 0, sizeof sp);
        hfbg_sync(); kl_mutex_lock(g_hfbg_m);
        g_hfbg_until = 0;
        g_hfbg_turn_active = 0;
        for (int i = 0; i < g_hfbg_qn; i++) free(g_hfbg_q[i].text);
        g_hfbg_qn = 0;
        kl_mutex_unlock(g_hfbg_m);
        hfbg_dispatch(&vc, "какая погода", &sp, 1);
        check(vc.voice_turn && vc.voice_wake_heard && !vc.voice_skipped &&
              vc.voice_session_until > (time_t)time(NULL),
              "async hands-free: dispatch arms voice turn context");
        hfbg_sync(); kl_mutex_lock(g_hfbg_m);
        int active = g_hfbg_turn_active;
        g_hfbg_turn_active = 0;
        kl_mutex_unlock(g_hfbg_m);
        check(active == 1, "async hands-free: dispatch marks the turn active");
        vc.voice_turn = 0;
        vc.voice_wake_heard = 0;
        vc.voice_session_until = 0;
    }

    // Spoken scheduler commands: parser execution, store updates, errors and
    // the end-to-end hands-free path.
    char scheddir[PATH_MAX];
    snprintf(scheddir, sizeof scheddir, "%s/schedule", dir);
    check(kl_dir_create_p(scheddir, 0700, NULL, 0) == 0, "schedule: temporary store created");
    kl_env_set("KEPLER_SCHEDULE_DIR", scheddir);
    kl_env_set("TZ", "UTC");
    tzset();

    Chat sc;
    memset(&sc, 0, sizeof sc);
    sc.cfg = cfg;
    snprintf(sc.cfg.lang, sizeof sc.cfg.lang, "ru");
    char *reply = NULL;
    long long t0 = (long long)time(NULL);
    int handled = hf_schedule_run(&sc, "Покажи напоминания", &reply);
    check(handled == 1 && reply && strstr(reply, "Напоминаний нет."),
          "schedule: empty list is confirmed in russian");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "Напомни через 30 минут проверить духовку",
                              &reply);
    check(handled == 1 && reply && strstr(reply, "Напоминание #1") &&
          strstr(reply, "проверить духовку"),
          "schedule: relative reminder is stored and confirmed");
    free(reply); reply = NULL;

    AgentScheduleSnapshot snap;
    char *serr = NULL;
    memset(&snap, 0, sizeof snap);
    int src = agent_schedule_snapshot(t0, 0, &snap, &serr);
    check(src == 0 && snap.njobs == 1 && snap.jobs[0].id == 1 &&
          snap.jobs[0].message && !strcmp(snap.jobs[0].message, "проверить духовку") &&
          snap.jobs[0].due >= t0 + 1800 && snap.jobs[0].due <= t0 + 1830,
          "schedule: snapshot matches the spoken due time");
    agent_schedule_snapshot_free(&snap);
    free(serr); serr = NULL;

    handled = hf_schedule_run(&sc, "Напоминай каждые 5 минут проверять чат",
                              &reply);
    check(handled == 1 && reply && strstr(reply, "Напоминание #2") &&
          strstr(reply, "каждые 5 минут") && strstr(reply, "проверять чат"),
          "schedule: repeating reminder is confirmed with its interval");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "Покажи напоминания", &reply);
    check(handled == 1 && reply && strstr(reply, "Напоминания: ") &&
          strstr(reply, "#1 проверить духовку") &&
          strstr(reply, "#2 проверять чат"),
          "schedule: list reads both reminders from the store");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "Покажи историю напоминаний", &reply);
    check(handled == 1 && reply && strstr(reply, "История: ") &&
          strstr(reply, "пусто."),
          "schedule: history request is recognised");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "Напомни через 5 минут", &reply);
    check(handled == 1 && reply && !strcmp(reply, "Что напомнить?"),
          "schedule: missing task asks a deterministic clarification");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "Отмени напоминание 1", &reply);
    check(handled == 1 && reply && !strcmp(reply, "Напоминание #1 отменено."),
          "schedule: cancel removes the reminder by spoken number");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "Отмени напоминание 99", &reply);
    check(handled == 1 && reply &&
          strstr(reply, "Не удалось отменить напоминание") &&
          strstr(reply, "no reminder #99"),
          "schedule: missing reminder id reports the store error");
    free(reply); reply = NULL;

    snprintf(sc.cfg.lang, sizeof sc.cfg.lang, "en");
    handled = hf_schedule_run(&sc, "show reminders", &reply);
    check(handled == 1 && reply && strstr(reply, "Reminders: ") &&
          strstr(reply, "#2 проверять чат"),
          "schedule: english list reads the remaining reminder");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "cancel reminder number 2", &reply);
    check(handled == 1 && reply && !strcmp(reply, "Reminder #2 cancelled."),
          "schedule: english cancel confirms removal");
    free(reply); reply = NULL;

    handled = hf_schedule_run(&sc, "show my reminders", &reply);
    check(handled == 1 && reply && !strcmp(reply, "No reminders."),
          "schedule: empty list is confirmed in english");
    free(reply); reply = NULL;

    memset(&snap, 0, sizeof snap);
    src = agent_schedule_snapshot(t0, 0, &snap, &serr);
    check(src == 0 && snap.njobs == 0,
          "schedule: store is empty after both cancellations");
    agent_schedule_snapshot_free(&snap);
    free(serr); serr = NULL;

    handled = hf_schedule_run(&sc, "открой браузер", &reply);
    check(handled == 0 && reply == NULL,
          "schedule: ordinary request falls through to the model");
    handled = hf_schedule_run(&sc, "remind me to buy milk", &reply);
    check(handled == 0 && reply == NULL,
          "schedule: reminder without time falls through to the model");

    // End-to-end: spoken add/list/cancel bypass run_turn, other requests do not.
    run_turn_calls = 0;
    run_turn_stop_after = 1;
    run_turn_last[0] = 0;
    g_intr = 0;
    put_text(queue,
             "Кеплер, напомни через 10 минут выпить чай\n"
             "Кеплер, покажи напоминания\n"
             "Кеплер, отмени напоминание 1\n"
             "Кеплер, открой браузер\n");
    memset(&c, 0, sizeof c);
    c.cfg = cfg;
    c.cfg.hands_free = 1;
    snprintf(c.cfg.lang, sizeof c.cfg.lang, "ru");
    snprintf(c.cfg.wake_word, sizeof c.cfg.wake_word, "кеплер");
    ex = chat_hands_free_loop(&c);
    check(ex == 0 && run_turn_calls == 1 &&
          !strcmp(run_turn_last, "открой браузер"),
          "loop: spoken scheduler commands bypass the model");
    memset(&snap, 0, sizeof snap);
    src = agent_schedule_snapshot(t0, 0, &snap, &serr);
    check(src == 0 && snap.njobs == 0,
          "loop: the cancelled spoken reminder is gone from the store");
    agent_schedule_snapshot_free(&snap);
    free(serr); serr = NULL;

    // Speaker state: provisional guest flag survives copying into Chat and
    // clears with the speaker at the end of the turn.
    {
        Chat vc;
        memset(&vc, 0, sizeof vc);
        ChatVoiceSpeaker sp;
        memset(&sp, 0, sizeof sp);
        snprintf(sp.name, sizeof sp.name, "guest-7");
        snprintf(sp.role, sizeof sp.role, "guest");
        sp.valid = sp.identified = sp.provisional = sp.owner_exists = 1;
        sp.score = 0.71f;
        chat_set_voice_speaker(&vc, &sp);
        check(vc.speaker_voice && vc.speaker_identified &&
              vc.speaker_provisional && vc.speaker_owner_exists &&
              !strcmp(vc.speaker_name, "guest-7") &&
              !strcmp(vc.speaker_role, "guest"),
              "speaker: provisional guest identity is carried into the turn");
        PresenceSnapshot ps;
        check(presence_read(&ps, NULL, 0) == 0 && ps.voice.speaking &&
              ps.voice.identified && !strcmp(ps.voice.name, "guest-7") &&
              !strcmp(ps.voice.role, "guest"),
              "speaker: voice presence snapshot tracks the speaking identity");
        chat_set_voice_speaker(&vc, NULL);
        check(!vc.speaker_voice && !vc.speaker_identified &&
              !vc.speaker_provisional && !vc.speaker_owner_exists &&
              !vc.speaker_name[0] && !vc.speaker_role[0],
              "speaker: clearing the voice speaker resets provisional state");
        check(presence_read(&ps, NULL, 0) == 0 && !ps.voice.speaking &&
              ps.voice.identified && !strcmp(ps.voice.name, "guest-7"),
              "speaker: clearing keeps last voice identity but stops speaking");
    }

    // Cleanup.
    kl_env_set("KEPLER_SCHEDULE_DIR", NULL);
    kl_env_set("KEPLER_PRESENCE_DIR", NULL);
    test_rmtree(presencedir);
    const char *sched_files[] = { "schedule.jsonl", "history.jsonl",
                                  "schedule.lock" };
    for (size_t i = 0; i < sizeof sched_files / sizeof sched_files[0]; i++) {
        char sp[PATH_MAX];
        snprintf(sp, sizeof sp, "%s/%s", scheddir, sched_files[i]);
        kl_file_remove(sp, NULL, 0);
    }
    kl_dir_remove(scheddir, NULL, 0);

    char path[PATH_MAX];
    const char *files[] = { pcm, queue, asr, arec };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(path, sizeof path, "%s.next", files[i]);
        kl_file_remove(path, NULL, 0);
        kl_file_remove(files[i], NULL, 0);
    }
    kl_dir_remove(bin, NULL, 0);
    kl_dir_remove(empty, NULL, 0);
    kl_dir_remove(dir, NULL, 0);
    kl_env_set("PATH", oldpath);
    free(dir);

    printf("test_voice_loop: %s (%d failures)\n", fails ? "FAILED" : "passed", fails);
    return fails ? 1 : 0;
}
#endif
