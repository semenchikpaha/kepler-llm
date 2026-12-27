// test_phrase — phrase filter, echo detection, loudness normalisation and the
// energy phrase segmenter ported from bormotograf.
#include "phrase.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int cond, const char *what) {
    printf("%-64s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

static void fill_frame(short *buf, int n, int amp) {
    for (int i = 0; i < n; i++) buf[i] = (short)amp;
}

typedef struct {
    int calls;
    int last_n;
    double last_start;
    int starts, stops;
    long total;
} SegLog;

static void on_phrase(void *ctx, const short *pcm, int n, double start_s) {
    SegLog *l = ctx;
    (void)pcm;
    l->calls++;
    l->last_n = n;
    l->last_start = start_s;
    l->total += n;
}

static void on_speech(void *ctx, int active) {
    SegLog *l = ctx;
    if (active) l->starts++;
    else l->stops++;
}

static void push_frames(PhraseSegmenter *s, int amp, int nframes,
                        double *t, short *frame) {
    fill_frame(frame, PHRASE_FRAME, amp);
    for (int i = 0; i < nframes; i++) {
        *t += (double)PHRASE_FRAME / PHRASE_RATE;
        phrase_segmenter_push(s, frame, PHRASE_FRAME, *t);
    }
}

int main(void) {
    // ---- filler / noise filter ----
    check(phrase_is_filler("Mm-hmm.") && phrase_is_filler("Okay.") &&
          phrase_is_filler("Thank you!") && phrase_is_filler("What do you mean?"),
          "filler: English interjections and common words are fillers");
    check(!phrase_is_filler("Привет, mm") && !phrase_is_filler("Да.") &&
          !phrase_is_filler("Kafka") && !phrase_is_filler("123") &&
          !phrase_is_filler(""),
          "filler: Cyrillic, digits, terms and empty text are not fillers");
    check(phrase_is_noise("Mm-hmm.", 0, -2.0f) &&
          phrase_is_noise("Mm-hmm.", 50, -0.1f),
          "noise: pure interjection is always dropped");
    check(!phrase_is_noise("Thank you", 12, -0.4f) &&
          phrase_is_noise("Thank you", 11, -0.4f) &&
          phrase_is_noise("Thank you", 12, -0.5f),
          "noise: common English passes only when clearly spoken");

    // ---- confidence thresholds and echo ----
    check(phrase_filter("Okay", 2, -0.8f, NULL) &&
          !phrase_filter("Hello world", 5, -0.9f, NULL) &&
          phrase_filter("Hello", 5, -1.1f, NULL) &&
          !phrase_filter("Hello", 12, -0.2f, NULL),
          "filter: uncertain short phrases are dropped, clear ones kept");
    check(phrase_repeats("Сделай это сейчас", "Сделай это сейчас, пожалуйста") &&
          !phrase_repeats("Нет, не так", "Сделай это сейчас") &&
          phrase_repeats("готова", "готово") &&
          !phrase_repeats("да", "нет"),
          "echo: repeats careless endings, ignores unrelated/short words");
    check(phrase_filter("Сделай это сейчас", 20, -0.2f,
                        "Сделай это сейчас пожалуйста"),
          "filter: agent echo is dropped");
    check(!phrase_filter("Совсем другое", 20, -0.2f,
                         "Сделай это сейчас пожалуйста"),
          "filter: independent phrase survives echo memory");
    float probs[8] = {0.1f, 0.5f, 0.9f, 0.49f, 0.6f, 0.8f, 0.0f, 0.7f};
    check(phrase_speech_windows(probs, 8, 0.5f) == 5,
          "speech windows: threshold is inclusive at 0.5");

    // ---- loudness normalisation ----
    float quiet[PHRASE_FRAME * 4];
    for (int i = 0; i < PHRASE_FRAME * 4; i++) quiet[i] = (i % 2 ? -0.01f : 0.01f);
    double g = phrase_normalize(quiet, PHRASE_FRAME * 4);
    check(fabs(g - 14.0) < 0.05 && fabs(quiet[0] - 0.0501f) < 0.0005f,
          "normalize: quiet signal raised to -26 dBFS");
    float loud[PHRASE_FRAME * 2];
    for (int i = 0; i < PHRASE_FRAME * 2; i++) loud[i] = (i % 2 ? -0.5f : 0.5f);
    check(phrase_normalize(loud, PHRASE_FRAME * 2) == 0.0 &&
          fabs(loud[0] - 0.5f) < 1e-6f,
          "normalize: loud signal is left untouched");
    short q16[PHRASE_FRAME * 4];
    for (int i = 0; i < PHRASE_FRAME * 4; i++) q16[i] = (i % 2 ? -328 : 328);
    double g16 = phrase_normalize_pcm16(q16, PHRASE_FRAME * 4);
    check(g16 > 10.0 && g16 < 18.0 && abs(q16[0]) > 1000,
          "normalize: quiet 16-bit clip is raised and stays unclipped");
    short loud16[PHRASE_FRAME * 2];
    for (int i = 0; i < PHRASE_FRAME * 2; i++) loud16[i] = (i % 2 ? -16000 : 16000);
    check(phrase_normalize_pcm16(loud16, PHRASE_FRAME * 2) == 0.0 &&
          loud16[0] == 16000,
          "normalize: loud 16-bit clip is left untouched");
    float too_short[PHRASE_FRAME - 1];
    memset(too_short, 0, sizeof too_short);
    check(phrase_normalize(too_short, PHRASE_FRAME - 1) == 0.0,
          "normalize: clip shorter than one frame is untouched");

    // ---- segmenter ----
    short frame[PHRASE_FRAME];
    SegLog log;
    memset(&log, 0, sizeof log);
    PhraseSegmenter *s = phrase_segmenter_new(PHRASE_RATE, 0, 0,
                                              on_phrase, on_speech, &log);
    check(s != NULL && phrase_segmenter_gain_db(s) == 0.0 &&
          fabs(phrase_segmenter_threshold_db(s) - PHRASE_SPEECH_FLOOR_DB) < 1e-9,
          "segmenter: opens with floor threshold and zero gain");
    double t = 0.0;

    // 0.3 s silence + 0.36 s speech + 0.75 s silence: one phrase with pre-roll
    // and 0.6 s of trailing silence in it.
    push_frames(s, 0, 10, &t, frame);
    push_frames(s, 10000, 12, &t, frame);
    push_frames(s, 0, 25, &t, frame);
    check(log.calls == 1 && log.total == 42 * PHRASE_FRAME &&
          fabs(log.last_start) < 1e-6 && log.starts == 1 && log.stops == 1,
          "segmenter: emits phrase with pre-roll and trailing silence");

    // Short 90 ms burst is a click, not a phrase.
    memset(&log, 0, sizeof log);
    phrase_segmenter_reset(s);
    t = 0.0;
    push_frames(s, 10000, 3, &t, frame);
    push_frames(s, 0, 25, &t, frame);
    check(log.calls == 0 && log.starts == 1 && log.stops == 1,
          "segmenter: burst shorter than 0.18 s is dropped");

    // Two phrases separated by a pause split into two callbacks.
    memset(&log, 0, sizeof log);
    phrase_segmenter_reset(s);
    t = 0.0;
    push_frames(s, 0, 10, &t, frame);
    push_frames(s, 10000, 8, &t, frame);
    push_frames(s, 0, 20, &t, frame);
    push_frames(s, 10000, 10, &t, frame);
    push_frames(s, 0, 25, &t, frame);
    check(log.calls == 2 && log.starts == 2 && log.stops == 2,
          "segmenter: pause splits two phrases");

    // Continuous speech longer than 8 s is split at the quietest tail frame.
    memset(&log, 0, sizeof log);
    phrase_segmenter_reset(s);
    t = 0.0;
    push_frames(s, 10000, 7, &t, frame);
    short dip[PHRASE_FRAME];
    fill_frame(dip, PHRASE_FRAME, 2000);
    short var[PHRASE_FRAME];
    for (int i = 0; i < PHRASE_MAX_FRAMES - 7; i++) {
        t += (double)PHRASE_FRAME / PHRASE_RATE;
        if (i == 200) {
            phrase_segmenter_push(s, dip, PHRASE_FRAME, t);
        } else {
            fill_frame(var, PHRASE_FRAME, (i & 1) ? 3000 : 10000);
            phrase_segmenter_push(s, var, PHRASE_FRAME, t);
        }
    }
    push_frames(s, 0, 20, &t, frame);
    check(log.calls == 2,
          "segmenter: 8 s limit splits at the quietest tail frame");

    // Typing mode: isolated clicks do not extend a phrase; real speech does.
    memset(&log, 0, sizeof log);
    PhraseSegmenter *ty = phrase_segmenter_new(PHRASE_RATE, 1, 0,
                                               on_phrase, on_speech, &log);
    check(ty != NULL, "segmenter: typing instance opens");
    if (ty) {
        t = 0.0;
        for (int i = 0; i < 12; i++) {
            push_frames(ty, 10000, 1, &t, frame);
            push_frames(ty, 0, 3, &t, frame);
        }
        push_frames(ty, 0, 25, &t, frame);
        check(log.calls == 0,
              "segmenter: typing mode ignores isolated clicks");
        push_frames(ty, 10000, 8, &t, frame);
        push_frames(ty, 0, 25, &t, frame);
        check(log.calls == 1, "segmenter: typing mode keeps real speech");
    }
    phrase_segmenter_free(ty);

    // Adaptive gain: quiet speech raises gain, bounded by the noise ceiling.
    memset(&log, 0, sizeof log);
    PhraseSegmenter *ag = phrase_segmenter_new(PHRASE_RATE, 0, 1,
                                               on_phrase, on_speech, &log);
    check(ag != NULL, "segmenter: adaptive-gain instance opens");
    if (ag) {
        t = 0.0;
        push_frames(ag, 3, 40, &t, frame);       // room noise ~ -80 dB
        push_frames(ag, 100, 10, &t, frame);     // quiet speech ~ -50 dB
        push_frames(ag, 0, 25, &t, frame);       // flush + gain update
        double gain = phrase_segmenter_gain_db(ag);
        check(log.calls == 1 && gain > 20.0 && gain < PHRASE_GAIN_MAX_DB + 0.01,
              "segmenter: quiet speech raises adaptive gain");
        check(phrase_segmenter_threshold_db(ag) < PHRASE_SPEECH_FLOOR_DB,
              "segmenter: gain lowers the speech floor");
    }
    phrase_segmenter_free(ag);
    phrase_segmenter_free(s);

    printf(fails ? "test_phrase: %d failure(s)\n" : "test_phrase: all checks passed\n",
           fails);
    return fails ? 1 : 0;
}
