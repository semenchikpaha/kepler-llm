// audio_output.c — see include/audio_output.h.
//
// Playback follows audio_capture: a child process owns the audio device and
// the engine owns a pipe. That keeps the build free of ALSA/PipeWire headers
// and works on plain ALSA, PulseAudio and PipeWire desktops alike.
#include "audio_output.h"
#include "kl_platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct AudioOutput {
    long pid;
    KlPipe fd;
    int rate;
    int channels;
    long frames;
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
        set_err("no audio output backend on Windows (set AUDIO_OUT_CMD)");
#else
        set_err("no audio output backend (install pipewire-utils, pulseaudio-utils or alsa-utils)");
#endif
        return NULL;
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
    if (!out || out->fd == KL_PIPE_INVALID || !pcm || frames <= 0) return -1;
    size_t bytes = (size_t)frames * (size_t)out->channels * sizeof(short);
    if (write_all(out, pcm, bytes)) return -1;
    out->frames += frames;
    return 0;
}

long audio_output_written(const AudioOutput *out) {
    return out ? out->frames : 0;
}

void audio_output_close(AudioOutput *out) {
    if (!out) return;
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
