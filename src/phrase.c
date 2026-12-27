// phrase.c — see phrase.h.
#include "phrase.h"

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---- word tables (ported from bormotograf voice/stt.py) -------------------

static const char *const k_interjections[] = {
    "mm", "mhm", "hmm", "mm-hmm", "uh-huh", "uh", "um", "ah", "oh",
    "ohh", "huh", "hm", "mmm", NULL,
};

static const char *const k_fillers[] = {
    "mm", "mhm", "hmm", "mm-hmm", "uh-huh", "uh", "um", "ah", "oh",
    "ohh", "huh", "hm", "mmm", "okay", "ok", "yeah", "yep", "yup",
    "you", NULL,
};

// Frequent English words the ru-en model invents on Russian noise. Terms
// (Kafka, review, ready, QA) are deliberately absent.
static const char *const k_common_en[] = {
    "a", "an", "the", "and", "or", "but", "if", "so", "as", "at", "by",
    "for", "from", "in", "into", "of", "off", "on", "onto", "out", "over",
    "to", "up", "with", "without", "i", "me", "my", "mine", "we", "us",
    "our", "you", "your", "he", "him", "his", "she", "her", "it", "its",
    "they", "them", "their", "this", "that", "these", "those", "is", "am",
    "are", "was", "were", "be", "been", "being", "do", "does", "did",
    "done", "have", "has", "had", "will", "would", "shall", "should",
    "can", "could", "may", "might", "must", "not", "no", "yes", "yep",
    "yeah", "oh", "ok", "okay", "well", "just", "only", "also", "too",
    "very", "really", "more", "most", "much", "many", "some", "any", "all",
    "each", "every", "both", "few", "other", "another", "such", "what",
    "which", "who", "whom", "whose", "when", "where", "why", "how", "here",
    "there", "now", "then", "than", "again", "ever", "never", "always",
    "still", "yet", "even", "back", "away", "let", "lets", "make", "made",
    "take", "took", "give", "gave", "get", "got", "go", "going", "went",
    "come", "came", "see", "saw", "look", "show", "tell", "told", "say",
    "said", "know", "knew", "think", "thought", "want", "need", "like",
    "love", "please", "thank", "thanks", "sorry", "hello", "hi", "hey",
    "bye", "good", "great", "nice", "right", "sure", "fine", "one", "two",
    "three", "first", "last", "new", "old", "big", "little", "long", "day",
    "time", "way", "man", "men", "people", "thing", "things", "something",
    "nothing", "everything", "fee", "bush", "deal", "whole", "wait",
    "hold", "mean", "means", "i'm", "it's", "don't", "that's", "gonna",
    "gon", "wanna", "gotta", NULL,
};

static int in_list(const char *const *list, const char *w) {
    for (int i = 0; list[i]; i++)
        if (!strcmp(list[i], w)) return 1;
    return 0;
}

static int is_cyr_or_digit(const unsigned char *p) {
    for (; *p; p++) {
        if (*p >= '0' && *p <= '9') return 1;
        if ((*p == 0xD0 || *p == 0xD1 || *p == 0xD2 || *p == 0xD3) &&
            p[1] >= 0x80 && p[1] <= 0xBF)
            return 1;
    }
    return 0;
}

// ASCII lowercase words with internal apostrophe/hyphen; the same token shape
// as Python re.findall(r"[a-z]+(?:['-][a-z]+)*", text.lower()).
static int ascii_words(const char *text, char out[][64], int max) {
    int n = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p && n < max) {
        int c = *p;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c < 'a' || c > 'z') { p++; continue; }
        int len = 0;
        for (;;) {
            while (*p) {
                int d = *p;
                if (d >= 'A' && d <= 'Z') d += 'a' - 'A';
                if (d < 'a' || d > 'z') break;
                if (len < 63) out[n][len++] = (char)d;
                p++;
            }
            if ((*p == '\'' || *p == '-') && p[1]) {
                int d = p[1];
                if (d >= 'A' && d <= 'Z') d += 'a' - 'A';
                if (d >= 'a' && d <= 'z') {
                    if (len < 63) out[n][len++] = (char)*p;
                    p++;
                    continue;
                }
            }
            break;
        }
        out[n][len] = 0;
        if (len > 0) n++;
        while (*p && !isalpha(*p) && *p != '\'' && *p != '-') p++;
        if (*p == '\'' || *p == '-') p++;
    }
    return n;
}

int phrase_is_filler(const char *text) {
    if (!text || !*text) return 0;
    if (is_cyr_or_digit((const unsigned char *)text)) return 0;
    char words[64][64];
    int n = ascii_words(text, words, 64);
    if (n == 0) return 0;
    for (int i = 0; i < n; i++)
        if (!in_list(k_fillers, words[i]) && !in_list(k_common_en, words[i]))
            return 0;
    return 1;
}

static int all_interjections(const char *text) {
    char words[64][64];
    int n = ascii_words(text, words, 64);
    if (n == 0) return 0;
    for (int i = 0; i < n; i++)
        if (!in_list(k_interjections, words[i])) return 0;
    return 1;
}

int phrase_is_noise(const char *text, int silero_windows, float log_prob) {
    if (!phrase_is_filler(text)) return 0;
    if (all_interjections(text)) return 1;
    return silero_windows < 12 || log_prob < -0.45f;
}

// ---- echo detection -------------------------------------------------------

typedef struct {
    char s[64];
    uint32_t cp[64];
    int ncp;
} PhraseWord;

static int utf8_decode(const unsigned char *p, uint32_t *out, int max) {
    int n = 0;
    while (*p && n < max) {
        uint32_t c = *p++;
        if (c >= 0xF0 && p[0] && p[1] && p[2]) {
            c = ((c & 7) << 18) | ((p[0] & 0x3F) << 12) |
                ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            p += 3;
        } else if (c >= 0xE0 && p[0] && p[1]) {
            c = ((c & 0xF) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F);
            p += 2;
        } else if (c >= 0xC0 && p[0]) {
            c = ((c & 0x1F) << 6) | (p[0] & 0x3F);
            p++;
        }
        out[n++] = c;
    }
    return n;
}

static void normalize_yo(char *s) {
    // UTF-8 ё (D1 91) -> е (D0 B5) in place, same byte length.
    for (unsigned char *p = (unsigned char *)s; p[0]; p++) {
        if (p[0] == 0xD1 && p[1] == 0x91) {
            p[0] = 0xD0;
            p[1] = 0xB5;
            p++;
        }
    }
}

// Extract Python \w+ words: ASCII alnum/underscore or non-ASCII UTF-8 bytes.
static int unicode_words(const char *text, PhraseWord *out, int max) {
    int n = 0;
    const unsigned char *p = (const unsigned char *)text;
    while (*p && n < max) {
        while (*p && !((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') ||
                       (*p >= 'a' && *p <= 'z') || *p == '_' || *p >= 0x80))
            p++;
        if (!*p) break;
        int len = 0;
        while (*p && ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') ||
                      (*p >= 'a' && *p <= 'z') || *p == '_' || *p >= 0x80)) {
            unsigned char c = *p;
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (len < 63) out[n].s[len++] = (char)c;
            p++;
        }
        out[n].s[len] = 0;
        normalize_yo(out[n].s);
        if (len > 0) {
            out[n].ncp = utf8_decode((const unsigned char *)out[n].s,
                                     out[n].cp, 64);
            n++;
        }
    }
    return n;
}

static int lcs_len(const uint32_t *a, int na, const uint32_t *b, int nb) {
    int dp[65];
    if (nb > 64 || na > 64) return 0;
    memset(dp, 0, sizeof dp);
    for (int i = 1; i <= na; i++) {
        int prev = 0;
        for (int j = 1; j <= nb; j++) {
            int cur = dp[j];
            if (a[i - 1] == b[j - 1])
                dp[j] = prev + 1;
            else if (dp[j - 1] > dp[j])
                dp[j] = dp[j - 1];
            prev = cur;
        }
    }
    return dp[nb];
}

static int same_word(const PhraseWord *w, const PhraseWord *known, int nk) {
    for (int j = 0; j < nk; j++)
        if (!strcmp(w->s, known[j].s)) return 1;
    if (w->ncp < 4) return 0;
    for (int j = 0; j < nk; j++) {
        if (known[j].ncp < 4) continue;
        int m = lcs_len(w->cp, w->ncp, known[j].cp, known[j].ncp);
        if (2.0 * (double)m / (double)(w->ncp + known[j].ncp) >= 0.8)
            return 1;
    }
    return 0;
}

int phrase_repeats(const char *phrase, const char *said) {
    if (!phrase || !said || !*phrase || !*said) return 0;
    PhraseWord pw[128], sw[128];
    int np = unicode_words(phrase, pw, 128);
    int ns = unicode_words(said, sw, 128);
    if (np == 0 || ns == 0) return 0;
    int hit = 0;
    for (int i = 0; i < np; i++)
        if (same_word(&pw[i], sw, ns)) hit++;
    return (double)hit >= 0.6 * (double)np;
}

int phrase_filter(const char *text, int silero_windows, float log_prob,
                  const char *said) {
    if (!text || !*text) return 1;
    if (silero_windows < 3 && log_prob < -0.7f) return 1;
    if (silero_windows < 12 && log_prob < -1.0f) return 1;
    if (phrase_is_noise(text, silero_windows, log_prob)) return 1;
    if (said && *said && phrase_repeats(text, said)) return 1;
    return 0;
}

int phrase_speech_windows(const float *probs, int nprobs, float threshold) {
    int n = 0;
    for (int i = 0; i < nprobs; i++)
        if (probs[i] >= threshold) n++;
    return n;
}

// ---- loudness normalisation ----------------------------------------------

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static double percentile_sorted(const double *v, int n, double p) {
    if (n <= 0) return -100.0;
    int idx = (int)(p * (double)n / 100.0);
    if (idx >= n) idx = n - 1;
    if (idx < 0) idx = 0;
    return v[idx];
}

static double frame_power_db(const short *pcm, int frame) {
    double s = 0;
    for (int i = 0; i < frame; i++) {
        double x = (double)pcm[i] / 32768.0;
        s += x * x;
    }
    double p = s / (double)frame;
    return p > 0 ? 10.0 * log10(p) : -100.0;
}

double phrase_normalize(float *pcm, int n) {
    if (!pcm || n < PHRASE_FRAME) return 0.0;
    int nf = n / PHRASE_FRAME;
    double *levels = malloc((size_t)nf * sizeof *levels);
    if (!levels) return 0.0;
    int nl = 0;
    for (int k = 0; k < nf; k++) {
        double s = 0;
        const float *f = pcm + (size_t)k * PHRASE_FRAME;
        for (int i = 0; i < PHRASE_FRAME; i++) {
            double x = f[i];
            s += x * x;
        }
        if (s > 0) levels[nl++] = 10.0 * log10(s / PHRASE_FRAME);
    }
    if (nl == 0) { free(levels); return 0.0; }
    qsort(levels, (size_t)nl, sizeof *levels, cmp_double);
    double loud = percentile_sorted(levels, nl, 95.0);
    free(levels);
    double gain_db = PHRASE_GAIN_TARGET_DB - loud;
    if (gain_db <= 0.0) return 0.0;
    if (gain_db > PHRASE_GAIN_MAX_DB) gain_db = PHRASE_GAIN_MAX_DB;
    double peak = 0.0;
    for (int i = 0; i < n; i++) {
        double a = fabs((double)pcm[i]);
        if (a > peak) peak = a;
    }
    if (peak <= 0.0) return 0.0;
    double gain = pow(10.0, gain_db / 20.0);
    double lim = 0.97 / peak;
    if (gain > lim) gain = lim;
    if (gain <= 1.0) return 0.0;
    float g = (float)gain;
    for (int i = 0; i < n; i++) pcm[i] *= g;
    return 20.0 * log10(gain);
}

double phrase_normalize_pcm16(short *pcm, int n) {
    if (!pcm || n < PHRASE_FRAME) return 0.0;
    int nf = n / PHRASE_FRAME;
    double *levels = malloc((size_t)nf * sizeof *levels);
    if (!levels) return 0.0;
    int nl = 0;
    for (int k = 0; k < nf; k++) {
        double s = 0;
        const short *f = pcm + (size_t)k * PHRASE_FRAME;
        for (int i = 0; i < PHRASE_FRAME; i++) {
            double x = (double)f[i] / 32768.0;
            s += x * x;
        }
        if (s > 0) levels[nl++] = 10.0 * log10(s / PHRASE_FRAME);
    }
    if (nl == 0) { free(levels); return 0.0; }
    qsort(levels, (size_t)nl, sizeof *levels, cmp_double);
    double loud = percentile_sorted(levels, nl, 95.0);
    free(levels);
    double gain_db = PHRASE_GAIN_TARGET_DB - loud;
    if (gain_db <= 0.0) return 0.0;
    if (gain_db > PHRASE_GAIN_MAX_DB) gain_db = PHRASE_GAIN_MAX_DB;
    double peak = 0.0;
    for (int i = 0; i < n; i++) {
        double a = fabs((double)pcm[i]);
        if (a > peak) peak = a;
    }
    if (peak <= 0.0) return 0.0;
    double gain = pow(10.0, gain_db / 20.0);
    double lim = 0.97 * 32768.0 / peak;
    if (gain > lim) gain = lim;
    if (gain <= 1.0) return 0.0;
    for (int i = 0; i < n; i++) {
        double v = (double)pcm[i] * gain;
        if (v > 32767.0) v = 32767.0;
        if (v < -32768.0) v = -32768.0;
        pcm[i] = (short)(v >= 0.0 ? v + 0.5 : v - 0.5);
    }
    return 20.0 * log10(gain);
}

// ---- phrase segmenter -----------------------------------------------------

struct PhraseSegmenter {
    int rate, frame_len, typing, adaptive;
    PhraseSegOnPhrase on_phrase;
    PhraseSegOnSpeech on_speech;
    void *ctx;
    short *acc;
    int acc_n;
    short *frames;          // nframes * frame_len samples
    double *levels;         // dB per frame
    int nframes, cap;
    double *hist;           // ring of recent frame levels
    int hist_pos, hist_n;
    double started;         // <0 when not inside a phrase
    int speech, silence, run;
    double gain_db;
    double clock_s;         // end time of the last complete frame
    struct { double t, db; } *spoken;
    int nspoken, spoken_cap;
    int since_update;
};

static int seg_grow(PhraseSegmenter *s, int need) {
    if (need <= s->cap) return 0;
    int nc = s->cap ? s->cap : PHRASE_MAX_FRAMES;
    while (nc < need) nc *= 2;
    short *nf = realloc(s->frames, (size_t)nc * (size_t)s->frame_len * sizeof *nf);
    if (!nf) return -1;
    s->frames = nf;
    double *nl = realloc(s->levels, (size_t)nc * sizeof *nl);
    if (!nl) return -1;
    s->levels = nl;
    s->cap = nc;
    return 0;
}

PhraseSegmenter *phrase_segmenter_new(int rate, int typing, int gain,
                                      PhraseSegOnPhrase on_phrase,
                                      PhraseSegOnSpeech on_speech, void *ctx) {
    if (rate <= 0) rate = PHRASE_RATE;
    int frame_len = rate * 3 / 100;
    if (frame_len < 1) return NULL;
    PhraseSegmenter *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->rate = rate;
    s->frame_len = frame_len;
    s->typing = typing;
    s->adaptive = gain;
    s->on_phrase = on_phrase;
    s->on_speech = on_speech;
    s->ctx = ctx;
    s->started = -1.0;
    s->acc = malloc((size_t)frame_len * sizeof *s->acc);
    s->hist = malloc(PHRASE_NOISE_WINDOW * sizeof *s->hist);
    if (!s->acc || !s->hist || seg_grow(s, PHRASE_MAX_FRAMES + PHRASE_PRE_ROLL)) {
        free(s->acc);
        free(s->hist);
        free(s->frames);
        free(s->levels);
        free(s);
        return NULL;
    }
    return s;
}

void phrase_segmenter_reset(PhraseSegmenter *s) {
    if (!s) return;
    s->acc_n = 0;
    s->nframes = 0;
    s->hist_pos = s->hist_n = 0;
    s->started = -1.0;
    s->speech = s->silence = s->run = 0;
    s->since_update = 0;
    // gain_db and spoken memory are deliberately kept between turns.
}

static double seg_percentile(const double *v, int n, double p) {
    double tmp[PHRASE_NOISE_WINDOW];
    if (n > PHRASE_NOISE_WINDOW) n = PHRASE_NOISE_WINDOW;
    if (n <= 0) return -100.0;
    memcpy(tmp, v, (size_t)n * sizeof *tmp);
    qsort(tmp, (size_t)n, sizeof *tmp, cmp_double);
    return percentile_sorted(tmp, n, p);
}

static double seg_loud_from(double *v, int n) {
    if (n <= 0) return -100.0;
    double tmp[PHRASE_NOISE_WINDOW];
    if (n > PHRASE_NOISE_WINDOW) n = PHRASE_NOISE_WINDOW;
    memcpy(tmp, v, (size_t)n * sizeof *tmp);
    qsort(tmp, (size_t)n, sizeof *tmp, cmp_double);
    return percentile_sorted(tmp, n, 95.0);
}

double phrase_segmenter_threshold_db(const PhraseSegmenter *s) {
    if (!s) return PHRASE_SPEECH_FLOOR_DB;
    double limit = PHRASE_SPEECH_FLOOR_DB - s->gain_db;
    if (s->hist_n < 30) return limit;
    double tmp[PHRASE_NOISE_WINDOW];
    memcpy(tmp, s->hist, (size_t)s->hist_n * sizeof *tmp);
    qsort(tmp, (size_t)s->hist_n, sizeof *tmp, cmp_double);
    double floor = tmp[s->hist_n / 5];
    double peak = tmp[s->hist_n * 19 / 20];
    double least = s->gain_db > 0.0 ? PHRASE_GAIN_MIN_MARGIN_DB
                                    : PHRASE_MIN_MARGIN_DB;
    double margin = (peak - floor) / 2.0;
    if (margin < least) margin = least;
    if (margin > PHRASE_MARGIN_DB) margin = PHRASE_MARGIN_DB;
    double thr = floor + margin;
    return thr > limit ? thr : limit;
}

double phrase_segmenter_gain_db(const PhraseSegmenter *s) {
    return s ? s->gain_db : 0.0;
}

static void seg_update_gain(PhraseSegmenter *s, double now) {
    int w = 0;
    for (int i = 0; i < s->nspoken; i++) {
        if (now - s->spoken[i].t < PHRASE_GAIN_MEMORY_S)
            s->spoken[w++] = s->spoken[i];
    }
    s->nspoken = w;
    double speech;
    if (s->nspoken > 0) {
        double tmp[256];
        int n = s->nspoken < 256 ? s->nspoken : 256;
        for (int i = 0; i < n; i++) tmp[i] = s->spoken[i].db;
        qsort(tmp, (size_t)n, sizeof *tmp, cmp_double);
        speech = n % 2 ? tmp[n / 2]
                       : (tmp[n / 2 - 1] + tmp[n / 2]) / 2.0;
    } else if (s->hist_n >= 30) {
        speech = seg_loud_from(s->hist, s->hist_n);
    } else {
        return;
    }
    double floor = seg_percentile(s->hist, s->hist_n, 20.0);
    double g = PHRASE_GAIN_TARGET_DB - speech;
    if (g > PHRASE_GAIN_MAX_DB) g = PHRASE_GAIN_MAX_DB;
    if (g > PHRASE_GAIN_NOISE_CEIL_DB - floor)
        g = PHRASE_GAIN_NOISE_CEIL_DB - floor;
    if (g < 0.0) g = 0.0;
    s->gain_db = g;
}

static void seg_add_spoken(PhraseSegmenter *s, double t, double db) {
    if (s->nspoken == s->spoken_cap) {
        int nc = s->spoken_cap ? s->spoken_cap * 2 : 32;
        void *np = realloc(s->spoken, (size_t)nc * sizeof *s->spoken);
        if (!np) return;
        s->spoken = np;
        s->spoken_cap = nc;
    }
    s->spoken[s->nspoken].t = t;
    s->spoken[s->nspoken].db = db;
    s->nspoken++;
}

static void seg_flush(PhraseSegmenter *s, int cut) {
    if (s->started < 0.0) return;
    if (cut < 0 || cut > s->nframes) cut = s->nframes;
    int rest = s->nframes - cut;
    if (s->speech >= PHRASE_MIN_SPEECH) {
        if (s->adaptive) {
            double thr = phrase_segmenter_threshold_db(s);
            double voiced[4 * PHRASE_MAX_FRAMES];
            int nv = 0;
            for (int i = 0; i < cut && nv < (int)(sizeof voiced / sizeof *voiced); i++)
                if (s->levels[i] > thr) voiced[nv++] = s->levels[i];
            if (nv > 0)
                seg_add_spoken(s, s->clock_s, seg_loud_from(voiced, nv));
        }
        if (s->on_phrase)
            s->on_phrase(s->ctx, s->frames, cut * s->frame_len, s->started);
    }
    if (rest > 0) {
        double thr = phrase_segmenter_threshold_db(s);
        double mx = -1000.0;
        for (int i = cut; i < s->nframes; i++)
            if (s->levels[i] > mx) mx = s->levels[i];
        if (mx > thr) {
            memmove(s->frames, s->frames + (size_t)cut * s->frame_len,
                    (size_t)rest * (size_t)s->frame_len * sizeof *s->frames);
            memmove(s->levels, s->levels + cut, (size_t)rest * sizeof *s->levels);
            s->nframes = rest;
            s->started = s->clock_s - (double)rest * (double)s->frame_len /
                                      (double)s->rate;
            int sp = 0;
            for (int i = 0; i < rest; i++)
                if (s->levels[i] > thr) sp++;
            s->speech = sp;
            s->silence = 0;
            return;
        }
        // Keep only the pre-roll of the rest for the next phrase.
        int keep = rest > PHRASE_PRE_ROLL ? PHRASE_PRE_ROLL : rest;
        int from = rest - keep;
        memmove(s->frames, s->frames + (size_t)(cut + from) * s->frame_len,
                (size_t)keep * (size_t)s->frame_len * sizeof *s->frames);
        memmove(s->levels, s->levels + cut + from,
                (size_t)keep * sizeof *s->levels);
        s->nframes = keep;
    } else {
        s->nframes = 0;
    }
    s->started = -1.0;
    s->speech = s->silence = 0;
    if (s->on_speech) s->on_speech(s->ctx, 0);
}

static void seg_push_frame(PhraseSegmenter *s, const short *frame, double t_end) {
    s->clock_s = t_end;
    double db = frame_power_db(frame, s->frame_len);
    s->hist[s->hist_pos] = db;
    s->hist_pos = (s->hist_pos + 1) % PHRASE_NOISE_WINDOW;
    if (s->hist_n < PHRASE_NOISE_WINDOW) s->hist_n++;
    double thr = phrase_segmenter_threshold_db(s);
    int is_speech = db > thr;
    s->run = is_speech ? s->run + 1 : 0;
    if (seg_grow(s, s->nframes + 1)) return;
    memcpy(s->frames + (size_t)s->nframes * s->frame_len, frame,
           (size_t)s->frame_len * sizeof *frame);
    s->levels[s->nframes] = db;
    s->nframes++;

    if (s->started < 0.0) {
        if (s->adaptive) {
            s->since_update++;
            if (s->since_update >= PHRASE_GAIN_UPDATE_FRAMES) {
                s->since_update = 0;
                seg_update_gain(s, t_end);
            }
        }
        if (is_speech) {
            s->started = t_end - (double)s->nframes * (double)s->frame_len /
                                  (double)s->rate;
            s->speech = 1;
            s->silence = 0;
            if (s->on_speech) s->on_speech(s->ctx, 1);
        } else if (s->nframes > PHRASE_PRE_ROLL) {
            memmove(s->frames, s->frames + s->frame_len,
                    (size_t)(s->nframes - 1) * (size_t)s->frame_len *
                    sizeof *s->frames);
            memmove(s->levels, s->levels + 1,
                    (size_t)(s->nframes - 1) * sizeof *s->levels);
            s->nframes--;
        }
        return;
    }
    if (is_speech && (!s->typing || s->run >= PHRASE_CLICK_RUN)) {
        s->speech++;
        s->silence = 0;
    } else {
        s->silence++;
    }
    if (s->silence >= PHRASE_END_SILENCE) {
        seg_flush(s, -1);
    } else if (s->nframes >= PHRASE_MAX_FRAMES) {
        int tail = s->nframes * 2 / 5;
        int quiet = s->nframes - tail;
        for (int i = quiet + 1; i < s->nframes; i++)
            if (s->levels[i] < s->levels[quiet]) quiet = i;
        seg_flush(s, quiet + 1);
    }
}

void phrase_segmenter_push(PhraseSegmenter *s, const short *pcm, int n,
                           double t_end) {
    if (!s || !pcm || n <= 0) return;
    for (int i = 0; i < n; i++) {
        s->acc[s->acc_n++] = pcm[i];
        if (s->acc_n < s->frame_len) continue;
        s->acc_n = 0;
        double frame_end = t_end - (double)(n - i - 1) / (double)s->rate;
        seg_push_frame(s, s->acc, frame_end);
    }
}

void phrase_segmenter_free(PhraseSegmenter *s) {
    if (!s) return;
    free(s->acc);
    free(s->frames);
    free(s->levels);
    free(s->hist);
    free(s->spoken);
    free(s);
}
