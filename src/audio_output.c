// audio_output.c — see include/audio_output.h.
//
// Playback follows audio_capture: a child process owns the audio device and
// the engine owns a pipe. That keeps the build free of ALSA/PipeWire headers
// and works on plain ALSA, PulseAudio and PipeWire desktops alike.
#include "audio_output.h"
#include "kl_platform.h"
#include "kl_util.h"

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

struct AudioOutput {
    long pid;
    KlPipe fd;
    int rate;
    int channels;
    long frames;
#if defined(_WIN32)
    int native;
    HWAVEOUT hwo;
    HANDLE ev;
    WAVEHDR hdr[2];
    short *buf[2];
    DWORD cap[2];
    int prepared[2];
    int queued[2];
    int cur;
    int next_idx;
    DWORD cur_len;
#endif
};

static char g_err[256];

static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
}

const char *audio_output_error(void) { return g_err; }

#if !defined(_WIN32)
static int have_exe(const char *name) {
    return kl_path_find_exe(name, NULL, 0) == 0;
}
#endif

// Choose the backend argv without forking in the caller. Raw-PCM stdin is
// used by every backend, so the engine writes the same bytes regardless of
// the desktop.
static void choose_backend(int rate, int channels, const char **av,
                           char args[][48], int nargs) {
    char rs[32], cs[32];
    snprintf(rs, sizeof rs, "%d", rate);
    snprintf(cs, sizeof cs, "%d", channels);
    const char *cmd = getenv("AUDIO_OUT_CMD");
    if (cmd && *cmd) {
#if defined(_WIN32)
        av[0] = "cmd.exe";
        av[1] = "/c";
        av[2] = cmd;
        av[3] = NULL;
#else
        av[0] = "/bin/sh";
        av[1] = "-c";
        av[2] = cmd;
        av[3] = NULL;
#endif
        return;
    }
#if defined(_WIN32)
    (void)rs;
    (void)cs;
    (void)args;
    (void)nargs;
    av[0] = NULL;
#else
    if (have_exe("pw-play")) {
        // --raw is not optional: pw-play delegates stdin to libsndfile and
        // refuses a bare PCM pipe with "Format not recognised". Without it
        // the child dies at once and the engine writes into a closed pipe,
        // so the answer is synthesized but never heard.
        snprintf(args[0], 48, "--rate=%d", rate);
        snprintf(args[1], 48, "--channels=%d", channels);
        av[0] = "pw-play";
        av[1] = "--raw";
        av[2] = args[0];
        av[3] = args[1];
        av[4] = "--format=s16";
        av[5] = "-";
        av[6] = NULL;
        return;
    }
    if (have_exe("pacat")) {
        snprintf(args[0], 48, "--rate=%s", rs);
        snprintf(args[1], 48, "--channels=%s", cs);
        av[0] = "pacat";
        av[1] = "--format=s16le";
        av[2] = args[0];
        av[3] = args[1];
        av[4] = "--raw";
        av[5] = NULL;
        return;
    }
    if (have_exe("aplay")) {
        av[0] = "aplay";
        av[1] = "-q";
        av[2] = "-t";
        av[3] = "raw";
        av[4] = "-f";
        av[5] = "S16_LE";
        av[6] = "-r";
        av[7] = rs;
        av[8] = "-c";
        av[9] = cs;
        av[10] = NULL;
        return;
    }
    (void)args;
    (void)nargs;
    av[0] = NULL;
#endif
}

#if defined(_WIN32)
static int native_output_acquire(AudioOutput *out) {
    for (;;) {
        for (int k = 0; k < 2; k++) {
            int i = (out->next_idx + k) % 2;
            int freebuf = !out->queued[i] ||
                          (out->hdr[i].dwFlags & WHDR_DONE);
            if (!freebuf) continue;
            if (out->queued[i]) {
                out->hdr[i].dwFlags &= ~WHDR_DONE;
                out->queued[i] = 0;
            }
            out->hdr[i].dwBufferLength = out->cap[i];
            out->cur = i;
            out->cur_len = 0;
            out->next_idx = (i + 1) % 2;
            return 0;
        }
        DWORD wr = WaitForSingleObject(out->ev, 5000);
        if (wr == WAIT_TIMEOUT) {
            set_err("timed out waiting for a Windows audio output buffer");
            return -1;
        }
        if (wr == WAIT_FAILED) {
            set_err("Windows audio output wait failed");
            return -1;
        }
    }
}

static int native_output_submit(AudioOutput *out, int idx, DWORD len) {
    out->hdr[idx].dwBufferLength = len;
    MMRESULT mr = waveOutWrite(out->hwo, &out->hdr[idx], sizeof(WAVEHDR));
    if (mr != MMSYSERR_NOERROR) {
        set_err("Windows audio output write failed (waveOutWrite error %u)",
                (unsigned)mr);
        return -1;
    }
    out->queued[idx] = 1;
    return 0;
}

static int native_output_write(AudioOutput *out, const void *buf, size_t n) {
    const unsigned char *p = (const unsigned char *)buf;
    while (n > 0) {
        if (out->cur < 0) {
            if (native_output_acquire(out) != 0) return -1;
        }
        int i = out->cur;
        size_t room = (size_t)out->cap[i] - out->cur_len;
        size_t take = n < room ? n : room;
        memcpy((char *)out->buf[i] + out->cur_len, p, take);
        out->cur_len += (DWORD)take;
        p += take;
        n -= take;
        if (out->cur_len == out->cap[i]) {
            if (native_output_submit(out, i, out->cur_len) != 0) return -1;
            out->cur = -1;
            out->cur_len = 0;
        }
    }
    return 0;
}

static AudioOutput *open_native_output(int rate, int channels) {
    if (channels > 2) {
        set_err("Windows audio output supports mono or stereo (got %d channels)",
                channels);
        return NULL;
    }
    AudioOutput *out = calloc(1, sizeof *out);
    if (!out) {
        set_err("out of memory");
        return NULL;
    }
    out->native = 1;
    out->fd = KL_PIPE_INVALID;
    out->rate = rate;
    out->channels = channels;
    out->cur = -1;
    out->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!out->ev) {
        set_err("could not create Windows audio output event");
        free(out);
        return NULL;
    }
    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof wfx);
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = (WORD)channels;
    wfx.nSamplesPerSec = (DWORD)rate;
    wfx.nBlockAlign = (WORD)(channels * 2);
    wfx.nAvgBytesPerSec = (DWORD)rate * wfx.nBlockAlign;
    wfx.wBitsPerSample = 16;
    MMRESULT mr = waveOutOpen(&out->hwo, WAVE_MAPPER, &wfx,
                              (DWORD_PTR)out->ev, 0, CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) {
        CloseHandle(out->ev);
        free(out);
        set_err("could not open the Windows audio output (waveOutOpen error %u)",
                (unsigned)mr);
        return NULL;
    }
    int ok = 0;
    for (int i = 0; i < 2; i++) {
        DWORD frames = (DWORD)(rate / 5);
        if (frames < 256) frames = 256;
        out->cap[i] = frames * (DWORD)channels * 2u;
        out->buf[i] = malloc(out->cap[i]);
        if (!out->buf[i]) break;
        memset(&out->hdr[i], 0, sizeof out->hdr[i]);
        out->hdr[i].lpData = (LPSTR)out->buf[i];
        out->hdr[i].dwBufferLength = out->cap[i];
        if (waveOutPrepareHeader(out->hwo, &out->hdr[i], sizeof out->hdr[i]) !=
            MMSYSERR_NOERROR)
            break;
        out->prepared[i] = 1;
        if (i == 1) ok = 1;
    }
    if (!ok) {
        waveOutReset(out->hwo);
        for (int i = 0; i < 2; i++) {
            if (out->prepared[i])
                waveOutUnprepareHeader(out->hwo, &out->hdr[i], sizeof out->hdr[i]);
            free(out->buf[i]);
        }
        waveOutClose(out->hwo);
        CloseHandle(out->ev);
        free(out);
        set_err("could not allocate Windows audio output buffers");
        return NULL;
    }
    g_err[0] = 0;
    return out;
}

static void close_native_output(AudioOutput *out) {
    if (out->cur >= 0 && out->cur_len > 0) {
        if (native_output_submit(out, out->cur, out->cur_len) != 0)
            waveOutReset(out->hwo);
        out->cur = -1;
        out->cur_len = 0;
    }
    long long deadline = kl_mono_ms() + 2000;
    for (;;) {
        int pending = 0;
        for (int i = 0; i < 2; i++) {
            if (!out->queued[i]) continue;
            if (out->hdr[i].dwFlags & WHDR_DONE) {
                out->queued[i] = 0;
                out->hdr[i].dwFlags &= ~WHDR_DONE;
            } else {
                pending = 1;
            }
        }
        if (!pending) break;
        long long left = deadline - kl_mono_ms();
        if (left <= 0) {
            waveOutReset(out->hwo);
            break;
        }
        WaitForSingleObject(out->ev, (DWORD)(left > 100 ? 100 : left));
    }
    for (int i = 0; i < 2; i++) {
        if (!out->prepared[i]) continue;
        for (int tries = 0; tries < 20; tries++) {
            MMRESULT mr = waveOutUnprepareHeader(out->hwo, &out->hdr[i],
                                                 sizeof out->hdr[i]);
            if (mr != WAVERR_STILLPLAYING) break;
            waveOutReset(out->hwo);
            kl_sleep_ms(10);
        }
        free(out->buf[i]);
    }
    waveOutClose(out->hwo);
    CloseHandle(out->ev);
    free(out);
}
#endif

AudioOutput *audio_output_open(int rate, int channels) {
    if (rate <= 0) rate = 16000;
    if (channels <= 0) channels = 1;
    if (channels > 8) {
        set_err("unsupported channel count %d", channels);
        return NULL;
    }
    char args[4][48];
    const char *av[12];
    choose_backend(rate, channels, av, args, 4);
    if (!av[0]) {
#if defined(_WIN32)
        return open_native_output(rate, channels);
#else
        set_err("no audio output backend (install pipewire-utils, pulseaudio-utils or alsa-utils)");
        return NULL;
#endif
    }
    KlPipeSpec spec = { 0 };
    spec.argv = av;
    spec.process_group = 1;
    spec.pipe_stdin = 1;
    spec.discard_stderr = 1;
    KlPipeChild child;
    char perr[128] = "";
    if (kl_process_spawn_pipes(&spec, &child, perr, sizeof perr) != 0) {
        set_err("%s", perr[0] ? perr : "could not start audio output backend");
        return NULL;
    }
    AudioOutput *out = calloc(1, sizeof *out);
    if (!out) {
        kl_pipe_close(child.in);
        kl_process_terminate_group(child.pid, 1);
        kl_process_wait_pid(child.pid, NULL);
        set_err("out of memory");
        return NULL;
    }
    out->pid = child.pid;
    out->fd = child.in;
    out->rate = rate;
    out->channels = channels;
    // A missing backend (or a dead sound server) exits at once. Wait a few
    // milliseconds so open() reports it instead of the first write().
    kl_sleep_ms(20);
    int st = 0;
    if (kl_process_try_wait(out->pid, &st) == 1) {
        out->pid = 0;
        kl_pipe_close(out->fd);
        out->fd = KL_PIPE_INVALID;
#if defined(_WIN32)
        set_err("audio output backend exited immediately (check AUDIO_OUT_CMD)");
#else
        set_err("no audio output backend (install pipewire-utils, pulseaudio-utils or alsa-utils)");
#endif
        free(out);
        return NULL;
    }
    g_err[0] = 0;
    return out;
}

// The platform pipe seam suppresses SIGPIPE / broken-pipe signals around the
// write, so a backend that goes away mid-stream cannot kill the engine.
static int write_all(AudioOutput *out, const void *buf, size_t n) {
    if (out->fd == KL_PIPE_INVALID) return -1;
    if (kl_pipe_write(out->fd, buf, n) != (long)n) {
        set_err("audio backend closed the stream");
        return -1;
    }
    return 0;
}

int audio_output_write(AudioOutput *out, const short *pcm, int frames) {
    if (!out || !pcm || frames <= 0) return -1;
    size_t bytes = (size_t)frames * (size_t)out->channels * sizeof(short);
#if defined(_WIN32)
    if (out->native) {
        if (native_output_write(out, pcm, bytes) != 0) return -1;
        out->frames += frames;
        return 0;
    }
#endif
    if (out->fd == KL_PIPE_INVALID) return -1;
    if (write_all(out, pcm, bytes)) return -1;
    out->frames += frames;
    return 0;
}

long audio_output_written(const AudioOutput *out) {
    return out ? out->frames : 0;
}

void audio_output_close(AudioOutput *out) {
    if (!out) return;
#if defined(_WIN32)
    if (out->native) {
        close_native_output(out);
        return;
    }
#endif
    if (out->fd != KL_PIPE_INVALID) {
        kl_pipe_close(out->fd);          // EOF lets the backend play its buffer
        out->fd = KL_PIPE_INVALID;
    }
    if (out->pid > 0) {
        // Give the backend time to drain; a low-latency stream exits at once,
        // a buffered one may take a moment. Never wait forever.
        int st = 0;
        int reaped = 0;
        for (int i = 0; i < 200; i++) {
            if (kl_process_try_wait(out->pid, &st) == 1) {
                reaped = 1;
                break;
            }
            kl_sleep_ms(10);
        }
        if (!reaped) {
            kl_process_terminate_group(out->pid, 0);
            for (int i = 0; i < 20; i++) {
                if (kl_process_try_wait(out->pid, &st) == 1) {
                    reaped = 1;
                    break;
                }
                kl_sleep_ms(5);
            }
            if (!reaped) {
                kl_process_terminate_group(out->pid, 1);
                kl_process_wait_pid(out->pid, &st);
            }
        }
    }
    free(out);
}
