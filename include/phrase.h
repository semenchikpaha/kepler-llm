// phrase.h — phrase-level voice post-processing ported from bormotograf.
//
// Three pieces that keep noisy microphones from turning coughs, keyboard
// clicks, English-sounding noise and the agent's own playback into commands:
//   * a noise/hallucination filter over (text, Silero speech windows, ASR
//     confidence, text played by the agent);
//   * loudness normalisation for quiet microphones;
//   * an energy phrase segmenter for live 30 ms frames (pre-roll, end silence,
//     8 s split at the quietest point, adaptive noise threshold, optional
//     keyboard "typing" mode and adaptive gain).
#ifndef KLLM_PHRASE_H
#define KLLM_PHRASE_H

#include <stddef.h>

// ---- noise / hallucination / echo filter ---------------------------------

// Phrase without Cyrillic letters or digits made only of interjections and
// frequent English words (possible model hallucination on coughs/clicks).
int phrase_is_filler(const char *text);

// 1 when the phrase should be dropped as noise given the number of Silero VAD
// windows that heard speech (32 ms each) and the ASR mean log-probability.
int phrase_is_noise(const char *text, int silero_windows, float log_prob);

// 1 when `phrase` is mostly made from the words of `said` (the agent's
// playback echoed back into the microphone); endings may differ slightly.
int phrase_repeats(const char *phrase, const char *said);

// Full gate: confidence thresholds + filler/noise filter + echo filter.
// Returns 1 when the phrase should be dropped.
int phrase_filter(const char *text, int silero_windows, float log_prob,
                  const char *said);

// Count Silero probability windows >= threshold (typically 0.5).
int phrase_speech_windows(const float *probs, int nprobs, float threshold);

// ---- loudness normalisation ----------------------------------------------

// Raise a quiet 16 kHz phrase so its loudest 30 ms frames reach -26 dBFS,
// at most +30 dB and without clipping above peak 0.97. Scales `pcm` in place
// and returns the applied gain in dB (0 when unchanged or too short).
double phrase_normalize(float *pcm, int n);

// Same for captured 16-bit PCM (scaled to [-1, 1] for the loudness estimate).
double phrase_normalize_pcm16(short *pcm, int n);

// ---- live phrase segmenter ------------------------------------------------

#define PHRASE_RATE 16000
#define PHRASE_FRAME 480               // 30 ms at 16 kHz
#define PHRASE_PRE_ROLL 10             // 0.3 s
#define PHRASE_END_SILENCE 20          // 0.6 s
#define PHRASE_MAX_FRAMES (8 * PHRASE_RATE / PHRASE_FRAME)
#define PHRASE_MIN_SPEECH 6            // 0.18 s
#define PHRASE_NOISE_WINDOW 300        // 9 s
#define PHRASE_MARGIN_DB 12.0
#define PHRASE_MIN_MARGIN_DB 3.0
#define PHRASE_GAIN_MIN_MARGIN_DB 10.0
#define PHRASE_CLICK_RUN 2
#define PHRASE_SPEECH_FLOOR_DB -50.0
#define PHRASE_GAIN_TARGET_DB -26.0
#define PHRASE_GAIN_MAX_DB 30.0
#define PHRASE_GAIN_NOISE_CEIL_DB -45.0
#define PHRASE_GAIN_MEMORY_S 120.0
#define PHRASE_GAIN_UPDATE_FRAMES 10

typedef struct PhraseSegmenter PhraseSegmenter;
typedef void (*PhraseSegOnPhrase)(void *ctx, const short *pcm, int n,
                                  double start_s);
typedef void (*PhraseSegOnSpeech)(void *ctx, int active);

// on_phrase receives the phrase PCM (pre-roll + speech + trailing silence up
// to the pause/split point) and the phrase start time. on_speech is told when
// a possible phrase starts/ends (to pause agent replies while the user talks).
PhraseSegmenter *phrase_segmenter_new(int rate, int typing, int gain,
                                      PhraseSegOnPhrase on_phrase,
                                      PhraseSegOnSpeech on_speech, void *ctx);
void phrase_segmenter_reset(PhraseSegmenter *s);
// Feed PCM at the segmenter rate. `t_end` is the timestamp of the last sample
// in `pcm` (seconds); the segmenter derives per-frame timestamps from it.
// Complete 30 ms frames are processed; a partial tail waits for the next call.
void phrase_segmenter_push(PhraseSegmenter *s, const short *pcm, int n,
                           double t_end);
double phrase_segmenter_gain_db(const PhraseSegmenter *s);
double phrase_segmenter_threshold_db(const PhraseSegmenter *s);
void phrase_segmenter_free(PhraseSegmenter *s);

#endif
