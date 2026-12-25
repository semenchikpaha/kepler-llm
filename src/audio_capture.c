// audio_capture.c — see include/audio_capture.h.
#include "audio_capture.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "wav_util.h"

#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#endif

struct AudioCapture {
    long pid;
    KlPipe fd;
    int rate;
#if defined(_WIN32)
    int native;              // 1: WinMM waveIn, 0: child-process backend (AUDIO_OUT-like)
    HWAVEIN hwi;
    HANDLE ev;
    WAVEHDR hdr[2];
    short *buf[2];
    int cap_samples;
    int prepared[2];
    int queued[2];
    unsigned long long seq[2];
    unsigned long long next_seq;
    short *q;
    size_t q_len;
    size_t q_cap;
#endif
};

static char g_err[256];

static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
}

const char *audio_error(void) { return g_err; }

#if !defined(_WIN32)
static int have_exe(const char *name) {
    return kl_path_find_exe(name, NULL, 0) == 0;
}

// pw-record wants a node id, not the PulseAudio @DEFAULT_MONITOR@ alias.
// Ask WirePlumber for the default sink; its monitor is what pw-record
// captures when targeted at that node.
static int resolve_default_sink(char *out, size_t cap) {
    const char *av[] = { "wpctl", "inspect", "@DEFAULT_AUDIO_SINK@", NULL };
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.timeout_ms = 2000;
    spec.max_output = 16 * 1024;
    spec.process_group = 1;
    spec.discard_stderr = 1;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) return -1;
    int ok = -1;
    if (!res.timed_out && !res.cancelled && res.exit_code == 0 && res.out) {
        char *save = NULL;
        for (char *line = kl_strtok_r(res.out, "\n", &save); line;
             line = kl_strtok_r(NULL, "\n", &save)) {
            unsigned id;
            if (sscanf(line, "id %u", &id) == 1) {
                snprintf(out, cap, "%u", id);
                ok = 0;
                break;
            }
        }
    }
    kl_process_result_free(&res);
    return ok;
}
#endif

#if !defined(_WIN32)
// Choose the capture argv in the parent: no helper code runs after fork, the
// platform seam only sets up the stdout pipe and execs the backend.
static int choose_capture(int rate, const char **av, char *rbuf, size_t rcap,
                          char *dev, size_t dcap, char *mon, size_t mcap) {
    const char *src0 = getenv("KEPLER_AUDIO_SRC");
    int have_arec = have_exe("arecord");
    int have_parec = have_exe("parec");
    int have_pwrec = have_exe("pw-record");
    int want_monitor = src0 && !strcmp(src0, "@DEFAULT_MONITOR@");
    mon[0] = 0;
    if (want_monitor && !have_parec) {
        if (!have_pwrec || resolve_default_sink(mon, mcap)) {
            set_err("no loopback source: install parec or wpctl, or pass "
                    "KEPLER_AUDIO_SRC=pw:NODE");
            return -1;
        }
    }
    snprintf(rbuf, rcap, "%d", rate);
    // KEPLER_AUDIO_SRC selects another input:
    //   alsa:DEV      -> arecord -D DEV
    //   pw:NODE       -> pw-record --target NODE
    //   @DEFAULT_MONITOR@ -> parec --device=@DEFAULT_MONITOR@ when parec
    //                        exists, else pw-record at the default sink
    //   anything else -> parec --device, pw-record --target, arecord -D
    //                    in that order (Pulse names, then PipeWire nodes).
    // Without a source the historical arecord-first order stays.
    dev[0] = 0;
    if (src0 && *src0 && strncmp(src0, "alsa:", 5) && strncmp(src0, "pw:", 3))
        snprintf(dev, dcap, "--device=%s", src0);
    int n = 0;
    if (src0 && !strncmp(src0, "alsa:", 5)) {
        if (have_arec) {
            av[n++] = "arecord"; av[n++] = "-q"; av[n++] = "-D";
            av[n++] = src0 + 5; av[n++] = "-f"; av[n++] = "S16_LE";
            av[n++] = "-r"; av[n++] = rbuf; av[n++] = "-c"; av[n++] = "1";
            av[n++] = "-t"; av[n++] = "raw";
        }
    } else if (src0 && !strncmp(src0, "pw:", 3)) {
        if (have_pwrec) {
            av[n++] = "pw-record"; av[n++] = "--target"; av[n++] = src0 + 3;
            av[n++] = "--rate"; av[n++] = rbuf; av[n++] = "--channels";
            av[n++] = "1"; av[n++] = "--format"; av[n++] = "s16";
            av[n++] = "--raw"; av[n++] = "-";
        }
    } else if (want_monitor) {
        if (have_parec) {
            av[n++] = "parec"; av[n++] = "--device=@DEFAULT_MONITOR@";
            av[n++] = "--format=s16le"; av[n++] = "--rate"; av[n++] = rbuf;
            av[n++] = "--channels"; av[n++] = "1"; av[n++] = "--raw";
        } else if (have_pwrec) {
            av[n++] = "pw-record"; av[n++] = "--target"; av[n++] = mon;
            av[n++] = "--rate"; av[n++] = rbuf; av[n++] = "--channels";
            av[n++] = "1"; av[n++] = "--format"; av[n++] = "s16";
            av[n++] = "--raw"; av[n++] = "-";
        }
    } else if (src0 && *src0) {
        if (have_parec) {
            av[n++] = "parec"; av[n++] = dev; av[n++] = "--format=s16le";
            av[n++] = "--rate"; av[n++] = rbuf; av[n++] = "--channels";
            av[n++] = "1"; av[n++] = "--raw";
        } else if (have_pwrec) {
            av[n++] = "pw-record"; av[n++] = "--target"; av[n++] = src0;
            av[n++] = "--rate"; av[n++] = rbuf; av[n++] = "--channels";
            av[n++] = "1"; av[n++] = "--format"; av[n++] = "s16";
            av[n++] = "--raw"; av[n++] = "-";
        } else if (have_arec) {
            av[n++] = "arecord"; av[n++] = "-q"; av[n++] = "-D";
            av[n++] = src0; av[n++] = "-f"; av[n++] = "S16_LE";
            av[n++] = "-r"; av[n++] = rbuf; av[n++] = "-c"; av[n++] = "1";
            av[n++] = "-t"; av[n++] = "raw";
        }
    } else if (have_arec) {
        av[n++] = "arecord"; av[n++] = "-q"; av[n++] = "-f"; av[n++] = "S16_LE";
        av[n++] = "-r"; av[n++] = rbuf; av[n++] = "-c"; av[n++] = "1";
        av[n++] = "-t"; av[n++] = "raw";
    } else if (have_parec) {
        av[n++] = "parec"; av[n++] = "--format=s16le"; av[n++] = "--rate";
        av[n++] = rbuf; av[n++] = "--channels"; av[n++] = "1";
        av[n++] = "--raw";
    } else if (have_pwrec) {
        av[n++] = "pw-record"; av[n++] = "--rate"; av[n++] = rbuf;
        av[n++] = "--channels"; av[n++] = "1"; av[n++] = "--format";
        av[n++] = "s16"; av[n++] = "--raw"; av[n++] = "-";
    }
    av[n] = NULL;
    if (!n) {
        set_err("no audio capture backend (install alsa-utils, pulseaudio-utils or pipewire-utils)");
        return -1;
    }
    return 0;
}
#endif

#if defined(_WIN32)
static int wave_append(AudioCapture *cap, const short *pcm, int n) {
    if (n <= 0) return 0;
    if (cap->q_len + (size_t)n > cap->q_cap) {
        size_t want = cap->q_cap ? cap->q_cap : (size_t)cap->cap_samples * 4;
        while (want < cap->q_len + (size_t)n) want *= 2;
        short *nq = realloc(cap->q, want * sizeof(short));
        if (!nq) {
            set_err("out of memory");
            return -1;
        }
        cap->q = nq;
        cap->q_cap = want;
    }
    memcpy(cap->q + cap->q_len, pcm, (size_t)n * sizeof(short));
    cap->q_len += (size_t)n;
    return 0;
}

// Collect completed waveIn buffers into the sample queue and requeue them.
static int wave_collect(AudioCapture *cap) {
    for (;;) {
        int pick = -1;
        for (int i = 0; i < 2; i++) {
            if (!cap->queued[i]) continue;
            if (!(cap->hdr[i].dwFlags & WHDR_DONE)) continue;
            if (pick < 0 || cap->seq[i] < cap->seq[pick]) pick = i;
        }
        if (pick < 0) break;
        cap->queued[pick] = 0;
        DWORD bytes = cap->hdr[pick].dwBytesRecorded;
        int n = (int)(bytes / sizeof(short));
        if (n > cap->cap_samples) n = cap->cap_samples;
        if (n > 0 && wave_append(cap, cap->buf[pick], n) != 0) return -1;
        cap->hdr[pick].dwBytesRecorded = 0;
        cap->hdr[pick].dwBufferLength = (DWORD)(cap->cap_samples * sizeof(short));
        cap->hdr[pick].dwFlags &= ~WHDR_DONE;
        cap->seq[pick] = cap->next_seq++;
        if (waveInAddBuffer(cap->hwi, &cap->hdr[pick], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            set_err("could not requeue a Windows capture buffer");
            return -1;
        }
        cap->queued[pick] = 1;
    }
    return 0;
}

static AudioCapture *open_native_capture(int rate) {
    AudioCapture *cap = calloc(1, sizeof *cap);
    if (!cap) {
        set_err("out of memory");
        return NULL;
    }
    cap->native = 1;
    cap->rate = rate;
    cap->fd = KL_PIPE_INVALID;
    cap->cap_samples = rate / 10;
    if (cap->cap_samples < 160) cap->cap_samples = 160;
    cap->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!cap->ev) {
        set_err("could not create Windows capture event");
        free(cap);
        return NULL;
    }
    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof wfx);
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 1;
    wfx.nSamplesPerSec = (DWORD)rate;
    wfx.nAvgBytesPerSec = (DWORD)rate * 2u;
    wfx.nBlockAlign = 2;
    wfx.wBitsPerSample = 16;
    MMRESULT mr = waveInOpen(&cap->hwi, WAVE_MAPPER, &wfx,
                             (DWORD_PTR)cap->ev, 0, CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) {
        CloseHandle(cap->ev);
        free(cap);
        set_err("could not open the Windows audio input (waveInOpen error %u)", (unsigned)mr);
        return NULL;
    }
    int ok = 0;
    for (int i = 0; i < 2; i++) {
        cap->buf[i] = calloc((size_t)cap->cap_samples, sizeof(short));
        if (!cap->buf[i]) break;
        memset(&cap->hdr[i], 0, sizeof cap->hdr[i]);
        cap->hdr[i].lpData = (LPSTR)cap->buf[i];
        cap->hdr[i].dwBufferLength = (DWORD)(cap->cap_samples * sizeof(short));
        if (waveInPrepareHeader(cap->hwi, &cap->hdr[i], sizeof cap->hdr[i]) !=
            MMSYSERR_NOERROR)
            break;
        cap->prepared[i] = 1;
        cap->seq[i] = cap->next_seq++;
        if (waveInAddBuffer(cap->hwi, &cap->hdr[i], sizeof cap->hdr[i]) !=
            MMSYSERR_NOERROR)
            break;
        cap->queued[i] = 1;
        if (i == 1) ok = 1;
    }
    if (!ok || waveInStart(cap->hwi) != MMSYSERR_NOERROR) {
        if (ok) waveInStop(cap->hwi);
        waveInReset(cap->hwi);
        for (int i = 0; i < 2; i++) {
            if (cap->prepared[i])
                waveInUnprepareHeader(cap->hwi, &cap->hdr[i], sizeof cap->hdr[i]);
            free(cap->buf[i]);
        }
        waveInClose(cap->hwi);
        CloseHandle(cap->ev);
        free(cap);
        set_err("could not start Windows audio input capture");
        return NULL;
    }
    g_err[0] = 0;
    return cap;
}
#else
static long spawn_capture(int rate, KlPipe *out_fd) {
    // Resolve the loopback target before spawning: the child must only exec.
    char rbuf[32], dev[512], mon[64];
    const char *av[24];
    if (choose_capture(rate, av, rbuf, sizeof rbuf, dev, sizeof dev,
                       mon, sizeof mon) != 0)
        return -1;
    KlPipeSpec spec = { 0 };
    spec.argv = av;
    spec.process_group = 1;
    spec.pipe_stdout = 1;
    spec.discard_stderr = 1;
    KlPipeChild child;
    char perr[128] = "";
    if (kl_process_spawn_pipes(&spec, &child, perr, sizeof perr) != 0) {
        set_err("%s", perr[0] ? perr : "could not start audio capture backend");
        return -1;
    }
    *out_fd = child.out;
    return child.pid;
}
#endif

AudioCapture *audio_capture_open(int rate) {
    if (rate <= 0) rate = 16000;
#if defined(_WIN32)
    return open_native_capture(rate);
#else
    KlPipe fd = KL_PIPE_INVALID;
    long pid = spawn_capture(rate, &fd);
    if (pid <= 0) return NULL;
    AudioCapture *cap = calloc(1, sizeof *cap);
    if (!cap) {
        kl_pipe_close(fd);
        kl_process_terminate_group(pid, 1);
        kl_process_wait_pid(pid, NULL);
        return NULL;
    }
    cap->pid = pid;
    cap->fd = fd;
    cap->rate = rate;
    return cap;
#endif
}

void audio_capture_close(AudioCapture *cap) {
    if (!cap) return;
#if defined(_WIN32)
    if (cap->native) {
        if (cap->hwi) {
            waveInStop(cap->hwi);
            waveInReset(cap->hwi);
            for (int i = 0; i < 2; i++) {
                if (cap->prepared[i])
                    waveInUnprepareHeader(cap->hwi, &cap->hdr[i], sizeof cap->hdr[i]);
                free(cap->buf[i]);
            }
            waveInClose(cap->hwi);
        }
        if (cap->ev) CloseHandle(cap->ev);
        free(cap->q);
        free(cap);
        return;
    }
#endif
    if (cap->fd != KL_PIPE_INVALID) {
        kl_pipe_close(cap->fd);
        cap->fd = KL_PIPE_INVALID;
    }
    if (cap->pid > 0) {
        int st = 0;
        kl_process_terminate_group(cap->pid, 0);
        if (kl_process_try_wait(cap->pid, &st) == 0) {
            kl_sleep_ms(100);
            if (kl_process_try_wait(cap->pid, &st) == 0) {
                kl_process_terminate_group(cap->pid, 1);
                kl_process_wait_pid(cap->pid, &st);
            }
        }
    }
    free(cap);
}

#if defined(_WIN32)
static int native_capture_read(AudioCapture *cap, short *buf, int frames,
                               int timeout_ms) {
    size_t want = (size_t)frames;
    size_t got = 0;
    long long deadline = kl_mono_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    for (;;) {
        if (got < want && cap->q_len > 0) {
            size_t take = want - got;
            if (take > cap->q_len) take = cap->q_len;
            memcpy(buf + got, cap->q, take * sizeof(short));
            got += take;
            cap->q_len -= take;
            if (cap->q_len)
                memmove(cap->q, cap->q + take, cap->q_len * sizeof(short));
        }
        if (wave_collect(cap) != 0) return got ? (int)got : -1;
        if (got >= want) break;
        if (cap->q_len > 0) continue;
        DWORD wait = 0;
        if (timeout_ms > 0) {
            long long left = deadline - kl_mono_ms();
            if (left <= 0) break;
            if (left > 1000) left = 1000;
            wait = (DWORD)left;
        }
        DWORD wr = WaitForSingleObject(cap->ev, wait);
        if (wr == WAIT_FAILED) return got ? (int)got : -1;
        if (wave_collect(cap) != 0) return got ? (int)got : -1;
        if (cap->q_len == 0 && timeout_ms <= 0) break;
    }
    return (int)got;
}
#else
static int pipe_capture_read(AudioCapture *cap, short *buf, int frames,
                             int timeout_ms) {
    if (cap->fd == KL_PIPE_INVALID) return -1;
    size_t want = (size_t)frames * sizeof(short);
    size_t got = 0;
    long long deadline = kl_mono_ms() + (timeout_ms > 0 ? timeout_ms : 0);
    while (got < want) {
        long long left = deadline - kl_mono_ms();
        if (timeout_ms > 0 && left <= 0) break;
        if (timeout_ms > 0) {
            if (left > 1000) left = 1000;
        } else {
            left = 0;
        }
        int pr = kl_pipe_poll(cap->fd, (int)left);
        if (pr == 0) break;
        if (pr < 0) return -1;
        long r = kl_pipe_read(cap->fd, (char *)buf + got, want - got);
        if (r < 0) return -1;
        if (r == 0) return got ? (int)(got / sizeof(short)) : -1;
        got += (size_t)r;
    }
    return (int)(got / sizeof(short));
}
#endif

int audio_capture_read(AudioCapture *cap, short *buf, int frames, int timeout_ms) {
    if (!cap || !buf || frames <= 0) return -1;
#if defined(_WIN32)
    if (cap->native) return native_capture_read(cap, buf, frames, timeout_ms);
#endif
#if defined(_WIN32)
    return -1;
#else
    return pipe_capture_read(cap, buf, frames, timeout_ms);
#endif
}

static double block_rms(const short *pcm, int n) {
    if (n <= 0) return 0.0;
    double s = 0.0;
    for (int i = 0; i < n; i++) s += (double)pcm[i] * pcm[i];
    return sqrt(s / n);
}

void vad_defaults(VadParams *v) {
    v->noise = 40.0;
    v->mult = 3.0;
    v->abs_floor = 180.0;
    v->hang_ms = 700;
    v->min_speech_ms = 150;
}

int vad_block(VadParams *v, const short *buf, int n, double *rms_out) {
    double rms = block_rms(buf, n);
    if (rms_out) *rms_out = rms;
    double thr = v->noise * v->mult;
    if (thr < v->abs_floor) thr = v->abs_floor;
    if (rms < thr) {
        // Quiet block: track the floor slowly so a noisy room raises it.
        v->noise = 0.95 * v->noise + 0.05 * rms;
        return 0;
    }
    return 1;
}

int audio_vad_bounds(const short *pcm, int n, int rate,
                     int min_speech_ms, int *start, int *end) {
    if (!pcm || n <= 0 || rate <= 0) { if (start) *start = 0; if (end) *end = 0; return 0; }
    int frame = rate / 50;             // 20 ms
    if (frame < 1) frame = 1;
    double rms[4096];
    int nf = 0;
    for (int i = 0; i + frame <= n && nf < (int)(sizeof rms / sizeof rms[0]); i += frame)
        rms[nf++] = block_rms(pcm + i, frame);
    if (!nf) return 0;
    // Noise floor: the 10th percentile of frame energies.
    double sorted[4096];
    memcpy(sorted, rms, sizeof(double) * (size_t)nf);
    for (int i = 1; i < nf; i++) {
        double x = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > x) { sorted[j + 1] = sorted[j]; j--; }
        sorted[j + 1] = x;
    }
    double noise = sorted[nf / 10];
    double thr = noise * 3.0;
    if (thr < 100.0) thr = 100.0;
    int first = -1, last = -1;
    for (int i = 0; i < nf; i++)
        if (rms[i] > thr) { if (first < 0) first = i; last = i; }
    if (first < 0) { if (start) *start = 0; if (end) *end = 0; return 0; }
    if (start) *start = first * frame;
    if (end) *end = (last + 1) * frame < n ? (last + 1) * frame : n;
    int min_n = rate * min_speech_ms / 1000;
    return (*end - *start) >= min_n;
}

static int record_capture(AudioCapture *cap, int rate, int max_ms,
                          int hang_ms, AudioClip *out,
                          int (*stop_poll)(void *), void *ctx, int hold,
                          void (*on_pcm)(void *, const short *, int),
                          void *pcm_ctx,
                          AudioBlockProbe probe, void *probe_ctx) {
    if (!cap || !out) return -1;
    out->pcm = NULL;
    out->n = 0;
    out->rate = rate;
    int frame = rate / 50;             // 20 ms
    if (frame < 1) frame = 1;
    int max_frames = max_ms > 0 ? rate * max_ms / 1000 : rate * 30;
    short *buf = malloc(sizeof(short) * (size_t)max_frames);
    short *raw = malloc(sizeof(short) * (size_t)frame);
    if (!buf || !raw) {
        free(buf);
        free(raw);
        set_err("out of memory");
        return -1;
    }
    VadParams v;
    vad_defaults(&v);
    v.hang_ms = hang_ms > 0 ? hang_ms : v.hang_ms;
    // A quiet close microphone can put real speech barely above the room
    // floor. Track the floor, but do not require a 3x jump over it: with the
    // old multiplier a 140 RMS room raised the gate to ~420 and clipped the
    // first half of a normal phrase. A 110 RMS absolute floor still rejects
    // steady hiss and a laptop fan, while a quiet internal mic (around
    // 150-250 RMS for speech) can arm instead of waiting forever.
    v.mult = 1.5;
    v.abs_floor = 110.0;
    int n = 0, speech = 0, silence_ms = 0, spoke_ms = 0;
    const int quiet_start_ms = 250;
    int quiet_ms = 0;
    // Some HDA/PipeWire inputs wake with a saturated decaying DC thump that
    // looks like a full-scale speech burst to an energy VAD (and to streaming
    // ASR). When the first block shows that offset, mute the saturated
    // transition and high-pass the decay instead of feeding the raw offset.
    // The filter keeps real speech that overlaps the tail, while a raised VAD
    // floor until speech confirms prevents the residual ringing from arming.
    const double default_floor = v.abs_floor;
    int warm = 0, warm_ms = 0, warm_init = 0, settle_run = 0, sp_run = 0;
    double hp_b0 = 1, hp_b1 = 0, hp_b2 = 0, hp_a1 = 0, hp_a2 = 0;
    double hp_x1 = 0, hp_x2 = 0, hp_y1 = 0, hp_y2 = 0;
    while (n < max_frames) {
        if (stop_poll && stop_poll(ctx)) break;
        int want = frame;
        if (n + want > max_frames) want = max_frames - n;
        int r = audio_capture_read(cap, raw, want, 500);
        if (r < 0) {
            free(raw);
            free(buf);
            set_err("capture read failed");
            return -1;
        }
        if (r == 0) continue;
        short *dst = buf + n;
        double sum = 0.0, sumsq = 0.0;
        for (int i = 0; i < r; i++) {
            sum += raw[i];
            sumsq += (double)raw[i] * (double)raw[i];
        }
        double mean = sum / r;
        double raw_rms = sqrt(sumsq / r);
        if (!warm && n < rate / 4 && fabs(mean) > 2000.0 &&
            fabs(mean) > 0.5 * raw_rms) {
            warm = 1;
            warm_ms = 0;
            warm_init = 0;
        }
        int exited = 0;
        if (warm) {
            if (!warm_init) {
                warm_init = 1;
                double fc = 400.0;
                if (fc > rate / 4.0) fc = rate / 4.0;
                double w0 = 2.0 * M_PI * fc / rate;
                double alpha = sin(w0) / (2.0 * 0.70710678);
                double cw = cos(w0), a0 = 1.0 + alpha;
                hp_b0 = ((1.0 + cw) / 2.0) / a0;
                hp_b1 = -(1.0 + cw) / a0;
                hp_b2 = ((1.0 + cw) / 2.0) / a0;
                hp_a1 = (-2.0 * cw) / a0;
                hp_a2 = (1.0 - alpha) / a0;
                hp_x1 = hp_x2 = raw[0];
                hp_y1 = hp_y2 = 0.0;
            }
            warm_ms += r * 1000 / rate;
            for (int i = 0; i < r; i++) {
                double x = raw[i];
                double y = hp_b0 * x + hp_b1 * hp_x1 + hp_b2 * hp_x2 -
                           hp_a1 * hp_y1 - hp_a2 * hp_y2;
                hp_x2 = hp_x1;
                hp_x1 = x;
                hp_y2 = hp_y1;
                hp_y1 = y;
                if (warm_ms <= 260) {
                    dst[i] = 0;
                } else {
                    long v = lrint(y);
                    if (v > 32767) v = 32767;
                    else if (v < -32768) v = -32768;
                    dst[i] = (short)v;
                }
            }
            // The DC offset, not the residual high-passed energy, says when
            // the thump is over. Waiting for a quiet raw block failed when a
            // phrase started during the decay: the warm gate stayed up and
            // the whole utterance was ignored.
            if (fabs(mean) <= 150.0)
                settle_run++;
            else
                settle_run = 0;
            if (warm_ms > 260 && settle_run >= 5) {
                warm = 0;
                exited = 1;
                // The decay polluted the floor estimate; start it fresh so
                // the first quiet phrase after warmup is not gated out.
                v.noise = 40.0;
            }
        } else {
            memcpy(dst, raw, sizeof(short) * (size_t)r);
        }
        // Before real speech is confirmed, require a much louder high-passed
        // burst during warmup so the decaying ringing cannot arm the VAD.
        // While the raw input still has a large DC offset (the thump is
        // decaying), demand even more: the collapse of that offset can ring
        // through the high-pass at several hundred RMS for a few blocks.
        if ((warm || exited) && !speech)
            v.abs_floor = fabs(mean) > 300.0 ? 800.0 : 400.0;
        else
            v.abs_floor = default_floor;
        double rms = 0.0;
        int is_speech = vad_block(&v, dst, r, &rms);
        if (on_pcm) on_pcm(pcm_ctx, dst, r);
        n += r;
        if (!speech) {
            // Give the floor a short calibration window before arming, and
            // require about 200 ms of speech. A lone click or a decaying
            // startup ring is shorter and decays instead of accumulating.
            quiet_ms += r * 1000 / rate;
            sp_run = is_speech ? sp_run + 1 : (sp_run > 0 ? sp_run - 1 : 0);
            if (quiet_ms > quiet_start_ms && sp_run >= 10) {
                speech = 1;
                silence_ms = 0;
                spoke_ms = r * 1000 / rate;
            }
        } else if (!hold) {
            if (is_speech) { silence_ms = 0; spoke_ms += r * 1000 / rate; }
            else {
                silence_ms += r * 1000 / rate;
                if (silence_ms >= v.hang_ms) break;
            }
        }
        if (probe &&
            probe(probe_ctx, dst, r, speech,
                  speech && !hold ? silence_ms : 0))
            break;
    }
    free(raw);
    int start = 0, end = n;
    if ((!speech && !hold) ||
        !audio_vad_bounds(buf, n, rate, v.min_speech_ms, &start, &end)) {
        start = 0; end = 0;
    } else {
        // Keep a 100 ms tail so the last syllable is not clipped.
        end += rate / 10;
        if (end > n) end = n;
    }
    int m = end - start;
    if (m > 0) {
        out->pcm = malloc(sizeof(short) * (size_t)m);
        if (!out->pcm) { free(buf); set_err("out of memory"); return -1; }
        memcpy(out->pcm, buf + start, sizeof(short) * (size_t)m);
        out->n = m;
    }
    free(buf);
    return 0;
}

int audio_record_until_silence_ex(AudioCapture *cap, int rate, int max_ms,
                                  int hang_ms, AudioClip *out,
                                  int (*stop_poll)(void *), void *ctx) {
    return record_capture(cap, rate, max_ms, hang_ms, out, stop_poll, ctx, 0,
                          NULL, NULL, NULL, NULL);
}

int audio_record_until_silence_probe(AudioCapture *cap, int rate, int max_ms,
                                     int hang_ms, AudioClip *out,
                                     int (*stop_poll)(void *), void *ctx,
                                     AudioBlockProbe probe, void *probe_ctx) {
    return record_capture(cap, rate, max_ms, hang_ms, out, stop_poll, ctx, 0,
                          NULL, NULL, probe, probe_ctx);
}

int audio_record_push_to_talk(AudioCapture *cap, int rate, int max_ms,
                              AudioClip *out,
                              int (*stop_poll)(void *), void *ctx) {
    return record_capture(cap, rate, max_ms, 0, out, stop_poll, ctx, 1,
                          NULL, NULL, NULL, NULL);
}

int audio_record_push_to_talk_feed(AudioCapture *cap, int rate, int max_ms,
                                   AudioClip *out,
                                   int (*stop_poll)(void *), void *ctx,
                                   void (*on_pcm)(void *, const short *, int),
                                   void *pcm_ctx) {
    return record_capture(cap, rate, max_ms, 0, out, stop_poll, ctx, 1,
                          on_pcm, pcm_ctx, NULL, NULL);
}

int audio_record_until_silence(AudioCapture *cap, int rate, int max_ms,
                               int hang_ms, AudioClip *out) {
    return audio_record_until_silence_ex(cap, rate, max_ms, hang_ms, out,
                                         NULL, NULL);
}

void audio_clip_free(AudioClip *c) {
    if (!c) return;
    free(c->pcm);
    c->pcm = NULL;
    c->n = 0;
}

int audio_read_wav(const char *path, short **pcm, int *n, int *rate,
                   int *channels) {
    if (!path || !pcm || !n || !rate || !channels) return -1;
    *pcm = NULL;
    *n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) { set_err("cannot read %s: %s", path, strerror(errno)); return -1; }
    unsigned char h[12];
    if (fread(h, 1, sizeof h, f) != sizeof h ||
        memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        set_err("%s: not a RIFF/WAVE file", path);
        fclose(f);
        return -1;
    }
    unsigned fmt_tag = 0, ch = 0, rate_u = 0, bits = 0;
    int have_fmt = 0;
    short *samples = NULL;
    unsigned data_bytes = 0;
    int have_data = 0;
    for (;;) {
        unsigned char chdr[8];
        if (fread(chdr, 1, sizeof chdr, f) != sizeof chdr) break;   // no data chunk
        unsigned len = 0;
        memcpy(&len, chdr + 4, 4);
        if (!memcmp(chdr, "fmt ", 4)) {
            if (len < 16) {
                set_err("%s: short fmt chunk", path);
                goto bad;
            }
            unsigned char fb[16];
            if (fread(fb, 1, sizeof fb, f) != sizeof fb) goto bad;
            memcpy(&fmt_tag, fb + 0, 2);
            memcpy(&ch, fb + 2, 2);
            memcpy(&rate_u, fb + 4, 4);
            memcpy(&bits, fb + 14, 2);
            if (len > 16) fseek(f, (long)(len - 16), SEEK_CUR);
            have_fmt = 1;
        } else if (!memcmp(chdr, "data", 4)) {
            data_bytes = len;
            have_data = 1;
            break;
        } else {
            fseek(f, (long)len + (long)(len & 1), SEEK_CUR);
        }
    }
    if (!have_fmt || !have_data) {
        set_err("%s: missing fmt or data chunk", path);
        goto bad;
    }
    if (fmt_tag != 1 && fmt_tag != 0xFFFE) {
        set_err("%s: unsupported WAV format %u (need PCM)", path, fmt_tag);
        goto bad;
    }
    if (bits != 16) {
        set_err("%s: unsupported sample width %u (need 16-bit)", path, bits);
        goto bad;
    }
    if (ch == 0 || ch > 8 || rate_u == 0) {
        set_err("%s: unsupported channels/rate (%u/%u)", path, ch, rate_u);
        goto bad;
    }
    unsigned frames = data_bytes / (2u * ch);
    if (frames > (unsigned)INT_MAX / 2u) {
        set_err("%s: data chunk too large", path);
        goto bad;
    }
    size_t want = (size_t)frames * ch * 2u;
    samples = malloc(want ? want : 2);
    if (!samples) {
        set_err("out of memory");
        goto bad;
    }
    if (fread(samples, 1, want, f) != want) {
        set_err("%s: truncated data chunk", path);
        free(samples);
        samples = NULL;
        goto bad;
    }
    fclose(f);
    *pcm = samples;
    *n = (int)frames;
    *rate = (int)rate_u;
    *channels = (int)ch;
    return 0;
bad:
    free(samples);
    fclose(f);
    return -1;
}

int audio_write_wav(const char *path, const short *pcm, int n, int rate) {
    if (!path || !pcm || n < 0 || rate <= 0) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) { set_err("cannot write %s: %s", path, strerror(errno)); return -1; }
    uint8_t h[44];
    wav_header_pcm16(h, rate, (uint32_t)n * 2u);
    int bad = fwrite(h, 1, sizeof h, f) != sizeof h ||
              fwrite(pcm, 2, (size_t)n, f) != (size_t)n;
    if (fclose(f) != 0) bad = 1;
    if (bad) { set_err("write %s failed", path); kl_file_remove(path, NULL, 0); return -1; }
    return 0;
}
