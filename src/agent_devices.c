// agent_devices.c — shared registry of named devices and the device tools.
//
// KEPLER_DEVICES is the authoritative, owner-controlled registry. Each entry
// is one line:  alias=kind:source[|room=...][|label=...][|caps=...]
// Kinds: camera, mic, speaker, sensor, switch (other accepted). Without it,
// KEPLER_CAMERAS keeps working as a camera-only alias=source map and a single
// default camera is synthesized from KEPLER_VIDEO_SRC. The model only ever
// sees aliases/kinds/rooms/caps: sources, paths and URLs are never returned
// in listings or errors, and tools never accept a source from the model.
#include "agent_tools.h"
#include "agent_tools_internal.h"
#include "audio_capture.h"
#include "audio_output.h"
#include "asr.h"
#include "gpu.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "speech_text.h"
#include "tts.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define DEVICE_DEFAULT_MIC_SECONDS 5
#define DEVICE_MAX_MIC_SECONDS     15
#define DEVICE_MAX_SPEAK_CHARS     4000

static void dev_trim(const char **a, const char **b) {
    const char *s = *a, *e = *b;
    while (s < e && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                     e[-1] == '\n')) e--;
    *a = s;
    *b = e;
}

static char *dev_trim_dup(const char *s);

void agent_device_norm(const char *in, char *out, size_t cap) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)(in ? in : "");
    while (*p && n + 2 < cap) {
        unsigned char c = *p;
        if (c == ' ' || c == '\t' || c == '_' || c == '-') { p++; continue; }
        if (c >= 'A' && c <= 'Z') {
            out[n++] = (char)(c - 'A' + 'a');
            p++;
        } else if (c == 0xD0 && p[1] >= 0x90 && p[1] <= 0xAF) {
            out[n++] = (char)0xD0;
            out[n++] = (char)(p[1] + 0x20);
            p += 2;
        } else if (c == 0xD0 && p[1] == 0x81) {
            out[n++] = (char)0xD1;
            out[n++] = (char)0x91;
            p += 2;
        } else if (c == 0xD0 && p[1] >= 0xB0 && p[1] <= 0xBF) {
            out[n++] = (char)0xD0;
            out[n++] = (char)p[1];
            p += 2;
        } else if (c == 0xD1 && p[1] >= 0x80 && p[1] <= 0x8F) {
            out[n++] = (char)0xD1;
            out[n++] = (char)p[1];
            p += 2;
        } else if (c == 0xD1 && p[1] == 0x91) {
            out[n++] = (char)0xD1;
            out[n++] = (char)0x91;
            p += 2;
        } else {
            out[n++] = (char)c;
            p++;
        }
    }
    out[n] = 0;
}

static int dev_is_source_scheme(const char *t) {
    static const char *const schemes[] = {
        "v4l2", "ffmpeg", "rtsp", "rtmp", "rtmps", "hls", "http", "https",
        "synthetic", "test", "file", "wav", "alsa", "pulse", "pulseaudio",
        "pipewire", "pw", "arecord", "parec", "cmd", "exec", "shell", "null",
        "discard", "mqtt", "dshow", "tcp", "udp", "unix", "ws", "wss",
        "onvif", "gst", "pipe", "system", "auto", "default"
    };
    for (size_t i = 0; i < sizeof schemes / sizeof schemes[0]; i++)
        if (!strcmp(t, schemes[i])) return 1;
    return 0;
}

// Canonicalize a kind token. Known synonyms collapse to camera/mic/speaker/
// sensor/switch; unknown simple lowercase tokens are kept as custom kinds,
// while source schemes (v4l2, rtsp, file, ...) are rejected so that
// "alias=v4l2:/dev/video0" stays a legacy camera source.
static int dev_kind_token(const char *s, char *out, size_t cap) {
    char tmp[32];
    size_t n = 0;
    if (!s) return -1;
    while (*s && (*s == ' ' || *s == '\t')) s++;
    while (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n' &&
           n + 1 < sizeof tmp) {
        tmp[n++] = (char)tolower((unsigned char)*s++);
    }
    while (*s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++;
    if (*s || !n) return -1;
    tmp[n] = 0;
    int valid = (tmp[0] >= 'a' && tmp[0] <= 'z');
    for (size_t i = 1; tmp[i]; i++)
        if (!((tmp[i] >= 'a' && tmp[i] <= 'z') ||
              (tmp[i] >= '0' && tmp[i] <= '9') || tmp[i] == '_'))
            valid = 0;
    if (!valid) return -1;
    const char *canon = NULL;
    if (!strcmp(tmp, "camera") || !strcmp(tmp, "cam")) canon = "camera";
    else if (!strcmp(tmp, "mic") || !strcmp(tmp, "microphone") ||
             !strcmp(tmp, "audio_in") || !strcmp(tmp, "in")) canon = "mic";
    else if (!strcmp(tmp, "speaker") || !strcmp(tmp, "dynamic") ||
             !strcmp(tmp, "audio_out") || !strcmp(tmp, "out")) canon = "speaker";
    else if (!strcmp(tmp, "sensor")) canon = "sensor";
    else if (!strcmp(tmp, "switch") || !strcmp(tmp, "light") ||
             !strcmp(tmp, "lamp") || !strcmp(tmp, "relay") ||
             !strcmp(tmp, "plug") || !strcmp(tmp, "socket") ||
             !strcmp(tmp, "dimmer")) canon = "switch";
    else if (!strcmp(tmp, "other") || !strcmp(tmp, "device")) canon = "other";
    else if (dev_is_source_scheme(tmp)) return -1;
    else canon = tmp;
    if (!canon[0] || strlen(canon) >= cap) return -1;
    snprintf(out, cap, "%s", canon);
    return 0;
}

// Find the next attribute separator: '|' anywhere, or ';' only when followed
// by a known attribute key (";room=...", ";caps=...") so semicolons inside
// URLs or shell commands stay part of the source.
static char *dev_attr_sep(char *p) {
    static const char *const keys[] = {
        "kind", "room", "zone", "caps", "label", "name"
    };
    for (; p && *p; p++) {
        if (*p == '|') return p;
        if (*p != ';') continue;
        const char *q = p + 1;
        while (*q == ' ' || *q == '\t') q++;
        for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
            size_t kl = strlen(keys[i]);
            if (strncasecmp(q, keys[i], kl) != 0) continue;
            q += kl;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '=') return p;
            break;
        }
    }
    return NULL;
}

static int dev_set(char *dst, size_t cap, const char *a, const char *b) {
    size_t n = (size_t)(b - a);
    if (!n || n >= cap) return -1;
    memcpy(dst, a, n);
    dst[n] = 0;
    return 0;
}

static int dev_parse_entry(const char *s, size_t len, AgentDevice *d,
                           int legacy) {
    if (len == 0 || len >= 1024) return 0;
    char line[1024];
    memcpy(line, s, len);
    line[len] = 0;
    if (legacy) {
        const char *eq = memchr(line, '=', len);
        if (!eq) return 0;
        const char *a = line, *ae = eq;
        const char *v = eq + 1, *ve = line + len;
        dev_trim(&a, &ae);
        dev_trim(&v, &ve);
        if (dev_set(d->alias, sizeof d->alias, a, ae) != 0 ||
            dev_set(d->source, sizeof d->source, v, ve) != 0)
            return 0;
        d->kind[0] = 0;
        snprintf(d->kind, sizeof d->kind, "camera");
        d->room[0] = 0;
        snprintf(d->caps, sizeof d->caps, "view,burst");
        snprintf(d->label, sizeof d->label, "%s", d->alias);
        return 1;
    }

    // Split optional attributes at '|' or a keyword ';'. Values are slices.
    char *attr = dev_attr_sep(line);
    if (attr) *attr++ = 0;
    char kind_attr[16] = "";
    char room[AGENT_DEVICE_ROOM_MAX] = "";
    char caps[AGENT_DEVICE_CAPS_MAX] = "";
    char label[AGENT_DEVICE_LABEL_MAX] = "";
    while (attr && *attr) {
        char *next = dev_attr_sep(attr);
        if (next) *next++ = 0;
        char *eq = strchr(attr, '=');
        if (eq) {
            *eq++ = 0;
            const char *k = attr, *ke = eq - 1;
            const char *v = eq, *ve = eq + strlen(eq);
            dev_trim(&k, &ke);
            dev_trim(&v, &ve);
            char key[24];
            if (dev_set(key, sizeof key, k, ke) == 0) {
                for (char *q = key; *q; q++) *q = (char)tolower((unsigned char)*q);
                if (!strcmp(key, "kind")) {
                    if (dev_kind_token(v, kind_attr, sizeof kind_attr) != 0)
                        return 0;
                } else if (!strcmp(key, "room") || !strcmp(key, "zone")) {
                    dev_set(room, sizeof room, v, ve);
                } else if (!strcmp(key, "caps")) {
                    dev_set(caps, sizeof caps, v, ve);
                } else if (!strcmp(key, "label") || !strcmp(key, "name")) {
                    dev_set(label, sizeof label, v, ve);
                }
            }
        }
        attr = next;
    }

    char *eq = strchr(line, '=');
    if (!eq) return 0;
    const char *a = line, *ae = eq;
    const char *v = eq + 1, *ve = line + strlen(line);
    dev_trim(&a, &ae);
    dev_trim(&v, &ve);
    if (ae <= a || ve <= v) return 0;

    char kind[16] = "";
    const char *source = v;
    size_t source_len = (size_t)(ve - v);
    const char *colon = memchr(v, ':', source_len);
    if (colon && colon > v) {
        const char *pk = v, *pke = colon;
        char pbuf[24];
        if (dev_set(pbuf, sizeof pbuf, pk, pke) == 0) {
            char ktok[16];
            if (dev_kind_token(pbuf, ktok, sizeof ktok) == 0) {
                snprintf(kind, sizeof kind, "%s", ktok);
                source = colon + 1;
                while (source < ve && (*source == ' ' || *source == '\t')) source++;
                source_len = (size_t)(ve - source);
            }
        }
    }
    if (kind_attr[0]) snprintf(kind, sizeof kind, "%s", kind_attr);
    if (!kind[0]) snprintf(kind, sizeof kind, "camera");
    if (source_len == 0) return 0;

    if (dev_set(d->alias, sizeof d->alias, a, ae) != 0) return 0;
    memcpy(d->source, source, source_len);
    d->source[source_len] = 0;
    snprintf(d->kind, sizeof d->kind, "%s", kind);
    snprintf(d->room, sizeof d->room, "%s", room);
    if (caps[0]) snprintf(d->caps, sizeof d->caps, "%s", caps);
    else if (!strcmp(d->kind, "camera")) snprintf(d->caps, sizeof d->caps, "view,burst");
    else d->caps[0] = 0;
    snprintf(d->label, sizeof d->label, "%s", label[0] ? label : d->alias);
    return 1;
}

static int dev_env_has(const char *name) {
    const char *v = getenv(name);
    if (!v) return 0;
    while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
    return *v != 0;
}

int agent_devices_default_video_source(char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    const char *v = getenv("KEPLER_VIDEO_SRC");
    if (!v) return 0;
    while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
    if (!*v) return 0;
    const char *e = v + strlen(v);
    while (e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                     e[-1] == '\n')) e--;
    if (out && cap) {
        size_t n = (size_t)(e - v);
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = 0;
    }
    return 1;
}

const char *agent_devices_default_camera_source(char *buf, size_t cap) {
    if (!buf || cap == 0) return "synthetic";
    buf[0] = 0;
    if (agent_devices_default_video_source(buf, cap)) return buf;
#if !defined(_WIN32)
    if (kl_file_readable("/dev/video0")) {
        snprintf(buf, cap, "v4l2:/dev/video0");
        return buf;
    }
#endif
    return "synthetic";
}

int agent_devices_load(AgentDevice *out, int max) {
    if (!out || max <= 0) return 0;
    const char *spec = getenv("KEPLER_DEVICES");
    if (dev_env_has("KEPLER_DEVICES")) {
        int n = 0;
        const char *p = spec;
        while (*p && n < max) {
            const char *e = p;
            while (*e && *e != '\n' && *e != '\r') e++;
            if (dev_parse_entry(p, (size_t)(e - p), &out[n], 0)) n++;
            p = *e ? e + 1 : e;
            while (*p == '\n' || *p == '\r') p++;
        }
        return n;
    }
    const char *cams = getenv("KEPLER_CAMERAS");
    if (dev_env_has("KEPLER_CAMERAS")) {
        int n = 0;
        const char *p = cams;
        while (*p && n < max) {
            const char *e = p;
            while (*e && *e != ',' && *e != ';' && *e != '\n' && *e != '\r') e++;
            if (dev_parse_entry(p, (size_t)(e - p), &out[n], 1)) n++;
            p = *e ? e + 1 : e;
        }
        return n;
    }
    memset(&out[0], 0, sizeof out[0]);
    snprintf(out[0].alias, sizeof out[0].alias, "default");
    snprintf(out[0].kind, sizeof out[0].kind, "camera");
    char defsrc[512];
    const char *dsrc = agent_devices_default_camera_source(defsrc, sizeof defsrc);
    snprintf(out[0].source, sizeof out[0].source, "%s", dsrc ? dsrc : "synthetic");
    snprintf(out[0].caps, sizeof out[0].caps, "view,burst");
    snprintf(out[0].label, sizeof out[0].label, "default");
    return 1;
}

int agent_devices_load_kind(AgentDevice *out, int max, const char *kind) {
    if (!out || max <= 0) return 0;
    AgentDevice all[AGENT_DEVICE_MAX];
    int n = agent_devices_load(all, AGENT_DEVICE_MAX);
    int k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (kind && strcmp(all[i].kind, kind)) continue;
        out[k++] = all[i];
    }
    return k;
}

static int dev_alias_eq(const char *alias, const char *key) {
    if (!strcmp(alias, key)) return 1;
    static const char *const prefixes[] = {
        "room", "camera", "cam", "комната", "камера",
        "mic", "microphone", "микрофон",
        "speaker", "колонка", "динамик",
        "switch", "light", "sensor", "устройство", "device"
    };
    size_t klen = strlen(key);
    for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
        size_t pl = strlen(prefixes[i]);
        if (strncmp(alias, prefixes[i], pl) == 0 && alias[pl] &&
            strlen(alias + pl) == klen && !strcmp(alias + pl, key))
            return 1;
    }
    size_t alen = strlen(alias);
    if (alen > klen && !strcmp(alias + alen - klen, key) &&
        key[0] >= '0' && key[0] <= '9')
        return 1;
    return 0;
}

static void dev_strip_kind_words(char *key, const char *kind) {
    static const char *const common[] = {
        "устройство", "device", "комната", "камера", "room", "camera", "cam",
        "микрофон", "microphone", "mic", "динамик", "колонка", "speaker",
        "датчик", "sensor", "выключатель", "switch", "light", "лампа"
    };
    for (size_t i = 0; i < sizeof common / sizeof common[0]; i++) {
        size_t wl = strlen(common[i]);
        if (!strncmp(key, common[i], wl) && key[wl]) {
            memmove(key, key + wl, strlen(key + wl) + 1);
            return;
        }
    }
    (void)kind;
}

int agent_device_find(const AgentDevice *devs, int n, const char *kind,
                      const char *name) {
    if (!devs || n <= 0) return -1;
    int kcount = 0, only = -1;
    for (int i = 0; i < n; i++) {
        if (kind && strcmp(devs[i].kind, kind)) continue;
        kcount++;
        only = i;
    }
    if (!name || !*name) {
        for (int i = 0; i < n; i++) {
            if (kind && strcmp(devs[i].kind, kind)) continue;
            char norm[96];
            agent_device_norm(devs[i].alias, norm, sizeof norm);
            if (!strcmp(norm, "default")) return i;
        }
        return kcount == 1 ? only : -1;
    }
    char raw[96], key[96];
    agent_device_norm(name, raw, sizeof raw);
    snprintf(key, sizeof key, "%s", raw);
    dev_strip_kind_words(key, kind);
    if (!*key && !*raw) return -1;

    int afound = -1, amatch = 0, rfound = -1, rmatch = 0;
    for (int i = 0; i < n; i++) {
        if (kind && strcmp(devs[i].kind, kind)) continue;
        char a[96];
        agent_device_norm(devs[i].alias, a, sizeof a);
        if ((raw[0] && dev_alias_eq(a, raw)) || (key[0] && dev_alias_eq(a, key))) {
            if (!amatch) afound = i;
            amatch++;
        }
        int rm = 0;
        if (devs[i].room[0]) {
            char rn[96];
            agent_device_norm(devs[i].room, rn, sizeof rn);
            if ((raw[0] && !strcmp(rn, raw)) || (key[0] && !strcmp(rn, key)))
                rm = 1;
        }
        if (devs[i].label[0]) {
            char ln[96];
            agent_device_norm(devs[i].label, ln, sizeof ln);
            if ((raw[0] && !strcmp(ln, raw)) || (key[0] && !strcmp(ln, key)))
                rm = 1;
        }
        if (rm) {
            if (!rmatch) rfound = i;
            rmatch++;
        }
    }
    if (amatch == 1) return afound;
    if (amatch > 1) return -1;
    return rmatch == 1 ? rfound : -1;
}

void agent_device_aliases(const AgentDevice *devs, int n, const char *kind,
                          char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    size_t used = 0;
    for (int i = 0; i < n; i++) {
        if (kind && strcmp(devs[i].kind, kind)) continue;
        int need = snprintf(out + used, cap - used, "%s%s",
                            used ? ", " : "", devs[i].alias);
        if (need < 0 || (size_t)need >= cap - used) break;
        used += (size_t)need;
    }
}

static void dev_append_avail(const char *kind, char *out, size_t cap) {
    AgentDevice devs[AGENT_DEVICE_MAX];
    int n = agent_devices_load(devs, AGENT_DEVICE_MAX);
    agent_device_aliases(devs, n, kind, out, cap);
    int have_default = 0;
    for (int i = 0; i < n; i++) {
        if (kind && strcmp(devs[i].kind, kind)) continue;
        char norm[96];
        agent_device_norm(devs[i].alias, norm, sizeof norm);
        if (!strcmp(norm, "default")) have_default = 1;
    }
    if (!out[0]) snprintf(out, cap, "default");
    else if (!have_default) {
        size_t used = strlen(out);
        snprintf(out + used, cap - used, ", default");
    }
}

char *agent_devices_prompt_listing(void) {
    AgentDevice devs[AGENT_DEVICE_MAX];
    int n = agent_devices_load(devs, AGENT_DEVICE_MAX);
    int configured = dev_env_has("KEPLER_DEVICES") ||
                     dev_env_has("KEPLER_CAMERAS");
    if (configured && n <= 0)
        return strdup("(invalid registry; call list_devices or check the "
                      "configuration)");
    KlBuf b = {0};
    for (int i = 0; i < n; i++) {
        int rc = kl_buf_addf(&b, "%s%s [%s", i ? "; " : "", devs[i].alias,
                             devs[i].kind);
        if (rc == 0 && devs[i].room[0])
            rc = kl_buf_addf(&b, ", room=%s", devs[i].room);
        if (rc == 0 && devs[i].caps[0])
            rc = kl_buf_addf(&b, ", caps=%s", devs[i].caps);
        if (rc == 0)
            rc = kl_buf_s(&b, "]");
        if (rc != 0) {
            kl_buf_free(&b);
            return NULL;
        }
    }
    if (kl_buf_s(&b, b.p ? "; system default mic/speaker: default"
                          : "system default mic/speaker: default") != 0) {
        kl_buf_free(&b);
        return NULL;
    }
    return b.p;
}

int agent_tool_list_devices(const char *args, char **out) {
    if (out) *out = NULL;
    if (!out) return -1;
    char *kind_arg = agent_arg_dup(args, "kind");
    char kind[16] = "";
    if (kind_arg) {
        const char *a = kind_arg, *b = kind_arg + strlen(kind_arg);
        dev_trim(&a, &b);
        if (b > a) {
            char tok[32];
            size_t n = (size_t)(b - a);
            if (n >= sizeof tok) n = sizeof tok - 1;
            memcpy(tok, a, n);
            tok[n] = 0;
            int known = 0;
            if (dev_kind_token(tok, kind, sizeof kind) == 0)
                known = !strcmp(kind, "camera") || !strcmp(kind, "mic") ||
                        !strcmp(kind, "speaker") || !strcmp(kind, "sensor") ||
                        !strcmp(kind, "switch") || !strcmp(kind, "other");
            if (!known) {
                *out = kl_asprintf("ERROR: unknown device kind \"%s\". "
                                   "Valid kinds: camera, mic, speaker, sensor, "
                                   "switch, other.", tok);
                free(kind_arg);
                return -1;
            }
        }
    }
    free(kind_arg);

    char *room_arg = agent_arg_dup(args, "room");
    if (!room_arg) room_arg = agent_arg_dup(args, "zone");
    char *want_room = dev_trim_dup(room_arg);
    free(room_arg);
    char room_norm[96] = "";
    if (want_room && *want_room)
        agent_device_norm(want_room, room_norm, sizeof room_norm);
    free(want_room);

    int configured = dev_env_has("KEPLER_DEVICES") ||
                     dev_env_has("KEPLER_CAMERAS");
    AgentDevice devs[AGENT_DEVICE_MAX];
    int n = agent_devices_load(devs, AGENT_DEVICE_MAX);
    if (configured && n <= 0) {
        *out = strdup("ERROR: no valid devices configured; check "
                      "KEPLER_DEVICES (alias=kind:source|room=...|caps=...) "
                      "or KEPLER_CAMERAS.");
        return -1;
    }
    int shown = 0;
    for (int i = 0; i < n; i++) {
        if (kind[0] && strcmp(devs[i].kind, kind)) continue;
        if (room_norm[0]) {
            char rn[96];
            agent_device_norm(devs[i].room, rn, sizeof rn);
            if (!devs[i].room[0] || strcmp(rn, room_norm)) continue;
        }
        shown++;
    }
    KlBuf b = {0};
    kl_buf_addf(&b, "Devices (%d):\n", shown);
    if (!shown) kl_buf_s(&b, "- (none)\n");
    for (int i = 0; i < n; i++) {
        if (kind[0] && strcmp(devs[i].kind, kind)) continue;
        if (room_norm[0]) {
            char rn[96];
            agent_device_norm(devs[i].room, rn, sizeof rn);
            if (!devs[i].room[0] || strcmp(rn, room_norm)) continue;
        }
        kl_buf_addf(&b, "- %s: %s", devs[i].alias, devs[i].kind);
        if (devs[i].room[0]) kl_buf_addf(&b, ", room=%s", devs[i].room);
        if (devs[i].caps[0]) kl_buf_addf(&b, ", caps=%s", devs[i].caps);
        if (devs[i].label[0] && strcmp(devs[i].label, devs[i].alias))
            kl_buf_addf(&b, ", label=%s", devs[i].label);
        kl_buf_s(&b, "\n");
    }
    kl_buf_s(&b, "The system default microphone and speaker are always "
                 "available as device \"default\". Names are aliases only; "
                 "never pass a path or URL.\n");
    if (!b.p && kl_buf_s(&b, "") != 0) {
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    *out = b.p;
    return 0;
}

// ---- listen_mic ------------------------------------------------------------

static int dev_arg_int_checked(const char *args, const char *key, int def,
                               int lo, int hi, int *bad) {
    char *s = agent_arg_dup(args, key);
    if (!s) return def;
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    errno = 0;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    while (end && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'))
        end++;
    int ok = end && end != p && *end == 0 && errno != ERANGE;
    free(s);
    if (!ok || v < lo || v > hi) {
        if (bad) *bad = 1;
        return def;
    }
    return (int)v;
}

static char *dev_trim_dup(const char *s) {
    if (!s) return NULL;
    const char *a = s, *b = s + strlen(s);
    dev_trim(&a, &b);
    size_t n = (size_t)(b - a);
    char *r = malloc(n + 1);
    if (!r) return NULL;
    memcpy(r, a, n);
    r[n] = 0;
    return r;
}

static void dev_env_restore(const char *name, char *old) {
    kl_env_set(name, old);
    free(old);
}

static char *dev_env_take(const char *name) {
    const char *v = getenv(name);
    return v ? strdup(v) : NULL;
}

static double dev_clip_rms(const AudioClip *c) {
    if (!c || !c->pcm || c->n <= 0) return 0.0;
    double sum = 0.0;
    for (int i = 0; i < c->n; i++) {
        double v = (double)c->pcm[i];
        sum += v * v;
    }
    return sqrt(sum / (double)c->n);
}

static double dev_clip_dbfs(const AudioClip *c) {
    double rms = dev_clip_rms(c);
    if (rms < 1.0) return -120.0;
    double db = 20.0 * log10(rms / 32768.0);
    if (db < -120.0) db = -120.0;
    if (db > 0.0) db = 0.0;
    return db;
}

static int dev_mic_read_wav(const char *path, int seconds, AudioClip *clip) {
    short *pcm = NULL;
    int n = 0, rate = 0, channels = 0;
    if (audio_read_wav(path, &pcm, &n, &rate, &channels) != 0) return -1;
    if (!pcm || n <= 0 || rate <= 0 || channels <= 0) {
        free(pcm);
        clip->pcm = NULL;
        clip->n = 0;
        clip->rate = 0;
        return 0;
    }
    int frames = n / channels;
    int max_frames = rate * seconds;
    if (max_frames > 0 && frames > max_frames) frames = max_frames;
    if (frames <= 0) {
        free(pcm);
        clip->pcm = NULL;
        clip->n = 0;
        clip->rate = rate;
        return 0;
    }
    short *mono = malloc(sizeof(short) * (size_t)frames);
    if (!mono) {
        free(pcm);
        return -1;
    }
    if (channels == 1) {
        memcpy(mono, pcm, sizeof(short) * (size_t)frames);
    } else {
        for (int i = 0; i < frames; i++) {
            int sum = 0;
            for (int c = 0; c < channels; c++) sum += pcm[i * channels + c];
            mono[i] = (short)(sum / channels);
        }
    }
    free(pcm);
    int start = 0, end = frames;
    if (!audio_vad_bounds(mono, frames, rate, 150, &start, &end)) {
        free(mono);
        clip->pcm = NULL;
        clip->n = 0;
        clip->rate = rate;
        return 0;
    }
    end += rate / 10;
    if (end > frames) end = frames;
    int m = end - start;
    if (m <= 0) {
        free(mono);
        clip->pcm = NULL;
        clip->n = 0;
        clip->rate = rate;
        return 0;
    }
    short *out_pcm = malloc(sizeof(short) * (size_t)m);
    if (!out_pcm) {
        free(mono);
        return -1;
    }
    memcpy(out_pcm, mono + start, sizeof(short) * (size_t)m);
    free(mono);
    clip->pcm = out_pcm;
    clip->n = m;
    clip->rate = rate;
    return 0;
}

// Capture `seconds` from a configured microphone source. `file:`/`wav:`
// sources read a WAV directly (useful for tests and archived audio); every
// other source overrides KEPLER_AUDIO_SRC just for the capture backend spawn.
static int dev_mic_capture(const char *source, int seconds, AudioClip *clip,
                           char **err) {
    memset(clip, 0, sizeof *clip);
    if (err) *err = NULL;
    if (source && (!strncmp(source, "file:", 5) || !strncmp(source, "wav:", 4))) {
        const char *path = source + (source[0] == 'f' ? 5 : 4);
        while (*path == ' ' || *path == '\t') path++;
        if (dev_mic_read_wav(path, seconds, clip) != 0) {
            if (err) *err = strdup("cannot read configured microphone audio");
            return -1;
        }
        return 0;
    }
    int change_src = source && *source && strcmp(source, "default") &&
                     strcmp(source, "auto");
    char *old = change_src ? dev_env_take("KEPLER_AUDIO_SRC") : NULL;
    if (change_src) kl_env_set("KEPLER_AUDIO_SRC", source);
    AudioCapture *cap = audio_capture_open(16000);
    if (!cap) {
        char *msg = kl_asprintf("microphone capture failed: %s",
                                audio_error());
        if (change_src) dev_env_restore("KEPLER_AUDIO_SRC", old);
        if (err) *err = msg;
        else free(msg);
        return -1;
    }
    if (change_src) dev_env_restore("KEPLER_AUDIO_SRC", old);
    int rc = audio_record_push_to_talk(cap, 16000, seconds * 1000, clip,
                                       NULL, NULL);
    audio_capture_close(cap);
    if (rc != 0) {
        if (err) *err = strdup("microphone capture failed");
        return -1;
    }
    return 0;
}

static int dev_on_path(const char *name) {
    return kl_path_find_exe(name, NULL, 0) == 0;
}

static char *dev_run_asr_cmd(const char *cmd, const char *wav,
                             char *err, size_t errcap) {
    char line[PATH_MAX + 1100];
#if defined(_WIN32)
    snprintf(line, sizeof line, "%s \"%s\"", cmd, wav);
    const char *av[] = { "cmd.exe", "/c", line, NULL };
#else
    snprintf(line, sizeof line, "%s '%s'", cmd, wav);
    const char *av[] = { "/bin/sh", "-c", line, NULL };
#endif
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.timeout_ms = 120000;
    spec.max_output = 64 * 1024;
    spec.process_group = 1;
    spec.discard_stderr = 1;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) {
        if (err) snprintf(err, errcap, "%s", perr[0] ? perr : "cannot run recognizer");
        kl_process_result_free(&res);
        return NULL;
    }
    if (res.cancelled || res.timed_out || res.term_signal || res.exit_code != 0) {
        if (err) snprintf(err, errcap, "recognizer failed%s%s",
                          res.timed_out ? " (timeout)" : "",
                          res.term_signal ? " (signal)" : "");
        kl_process_result_free(&res);
        return NULL;
    }
    char *out = res.out;
    res.out = NULL;
    kl_process_result_free(&res);
    if (!out) return strdup("");
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                 out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = 0;
    char *s = out;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (s != out) memmove(out, s, strlen(s) + 1);
    return out;
}

static int dev_transcribe_wav(const char *wav, char **text, char *err,
                              size_t errcap) {
    if (text) *text = NULL;
    if (err && errcap) err[0] = 0;
    const char *nat = getenv("KEPLER_ASR_NATIVE");
    int nat_off = nat && (!strcmp(nat, "0") || !strcmp(nat, "off") ||
                          !strcmp(nat, "no"));
    const char *cmd = getenv("KEPLER_ASR_CMD");
    if (!(cmd && *cmd) && !nat_off) {
        int wanted = (nat && *nat) || asr_default_model() != NULL;
        if (wanted) {
            char aerr[256] = "";
            gpu_bind_thread();
            AsrEngine *a = asr_open(NULL, NULL, NULL, aerr, sizeof aerr);
            if (a) {
                char terr[256] = "";
                char *t = asr_transcribe_wav(a, wav, terr, sizeof terr);
                asr_close(a);
                if (t) {
                    if (text) *text = t;
                    else free(t);
                    return 1;
                }
                if (err)
                    snprintf(err, errcap, "recognizer failed: %s",
                             terr[0] ? terr : "native ASR returned no text");
                return -1;
            }
            if (err)
                snprintf(err, errcap, "%s",
                         aerr[0] ? aerr : "native ASR unavailable");
        }
    }
    if (!(cmd && *cmd) && dev_on_path("kepler-asr")) cmd = "kepler-asr";
    if (!(cmd && *cmd)) return 0;
    char berr[256] = "";
    char *t = dev_run_asr_cmd(cmd, wav, berr, sizeof berr);
    if (!t) {
        if (err) snprintf(err, errcap, "%s", berr[0] ? berr : "recognizer failed");
        return -1;
    }
    if (text) *text = t;
    else free(t);
    return 1;
}

int agent_tool_listen_mic(const char *args, char **out) {
    if (out) *out = NULL;
    if (!out) return -1;

    char *name = agent_arg_dup(args, "device");
    if (!name) name = agent_arg_dup(args, "mic");
    if (!name) name = agent_arg_dup(args, "room");
    char *want = dev_trim_dup(name);
    free(name);

    int invalid = 0;
    int seconds = dev_arg_int_checked(args, "seconds",
                                      DEVICE_DEFAULT_MIC_SECONDS, 1,
                                      DEVICE_MAX_MIC_SECONDS, &invalid);
    if (invalid) {
        *out = kl_asprintf("ERROR: microphone seconds must be 1..%d.",
                           DEVICE_MAX_MIC_SECONDS);
        free(want);
        return -1;
    }

    const char *alias = "default";
    const char *source = "default";
    AgentDevice mic;
    int use_dev = 0;
    if (want && *want && strcmp(want, "default")) {
        AgentDevice devs[AGENT_DEVICE_MAX];
        int n = agent_devices_load(devs, AGENT_DEVICE_MAX);
        int idx = agent_device_find(devs, n, "mic", want);
        if (idx < 0) {
            char avail[512];
            dev_append_avail("mic", avail, sizeof avail);
            *out = kl_asprintf("ERROR: unknown microphone \"%s\". Available: %s.",
                               want, avail);
            free(want);
            return -1;
        }
        mic = devs[idx];
        use_dev = 1;
    } else if (!want || !*want) {
        AgentDevice devs[AGENT_DEVICE_MAX];
        int n = agent_devices_load(devs, AGENT_DEVICE_MAX);
        int idx = agent_device_find(devs, n, "mic", NULL);
        if (idx >= 0) {
            mic = devs[idx];
            use_dev = 1;
        } else {
            int count = 0;
            for (int i = 0; i < n; i++)
                if (!strcmp(devs[i].kind, "mic")) count++;
            if (count > 1) {
                char avail[512];
                dev_append_avail("mic", avail, sizeof avail);
                *out = kl_asprintf("ERROR: several microphones configured; pass "
                                   "device=<alias>. Available: %s.", avail);
                free(want);
                return -1;
            }
        }
    }
    if (use_dev) {
        alias = mic.alias;
        source = mic.source;
    }
    free(want);

    AudioClip clip = {0};
    char *cerr = NULL;
    if (dev_mic_capture(source, seconds, &clip, &cerr) != 0) {
        *out = kl_asprintf("ERROR: microphone \"%s\": %s", alias,
                           cerr ? cerr : "capture failed");
        free(cerr);
        return -1;
    }
    free(cerr);
    double db = dev_clip_dbfs(&clip);
    if (!clip.pcm || clip.n <= 0) {
        audio_clip_free(&clip);
        *out = kl_asprintf("Microphone \"%s\": no speech detected (%d s, "
                           "%.0f dBFS).", alias, seconds, db);
        return 0;
    }
    double dur = (double)clip.n / (double)(clip.rate > 0 ? clip.rate : 16000);

    char wav[PATH_MAX] = "", terr[256] = "";
    if (kl_temp_file_create("kepler-listen", ".wav", wav, sizeof wav,
                            terr, sizeof terr) != 0 ||
        audio_write_wav(wav, clip.pcm, clip.n, clip.rate) != 0) {
        audio_clip_free(&clip);
        *out = kl_asprintf("ERROR: microphone \"%s\": cannot create temporary "
                           "audio.", alias);
        return -1;
    }
    audio_clip_free(&clip);

    char *text = NULL;
    char aerr[512] = "";
    int tr = dev_transcribe_wav(wav, &text, aerr, sizeof aerr);
    kl_file_remove(wav, NULL, 0);
    if (tr < 0) {
        *out = kl_asprintf("ERROR: microphone \"%s\": %s", alias,
                           aerr[0] ? aerr : "recognizer failed");
        free(text);
        return -1;
    }
    if (tr == 0) {
        *out = kl_asprintf("Microphone \"%s\": speech detected (%.1f s, "
                           "%.0f dBFS), but no recognizer is configured "
                           "(set KEPLER_ASR_CMD or install an ASR model).",
                           alias, dur, db);
        return 0;
    }
    if (!text || !*text) {
        free(text);
        *out = kl_asprintf("Microphone \"%s\" (%.1f s, %.0f dBFS): (empty "
                           "transcript).", alias, dur, db);
        return 0;
    }
    *out = kl_asprintf("Microphone \"%s\" (%.1f s, %.0f dBFS): %s",
                       alias, dur, db, text);
    free(text);
    return 0;
}

// ---- speak -----------------------------------------------------------------

typedef struct {
    AudioOutput *ao;
    int failed;
} DevSpeakSink;

static int dev_speak_chunk(void *ctx, const float *pcm, size_t n) {
    DevSpeakSink *s = ctx;
    if (!s->ao) return 0;
    short buf[1600];
    for (size_t pos = 0; pos < n; ) {
        size_t k = n - pos < sizeof buf / sizeof buf[0]
                   ? n - pos : sizeof buf / sizeof buf[0];
        for (size_t q = 0; q < k; q++) {
            float v = pcm[pos + q];
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            buf[q] = (short)lrintf(v * 32767.0f);
        }
        if (audio_output_write(s->ao, buf, (int)k)) {
            s->failed = 1;
            return 1;
        }
        pos += k;
    }
    return 0;
}

int agent_tool_speak(const char *args, char **out) {
    if (out) *out = NULL;
    if (!out) return -1;

    char *text = agent_arg_dup(args, "text");
    if (!text) text = agent_arg_dup(args, "message");
    if (!text) {
        *out = strdup("ERROR: speak needs a non-empty \"text\".");
        return -1;
    }
    const char *first = text;
    while (*first == ' ' || *first == '\t' || *first == '\r' || *first == '\n')
        first++;
    if (!*first) {
        free(text);
        *out = strdup("ERROR: speak needs a non-empty \"text\".");
        return -1;
    }
    if (strlen(text) > DEVICE_MAX_SPEAK_CHARS) {
        free(text);
        *out = kl_asprintf("ERROR: speak text is too long (max %d characters).",
                           DEVICE_MAX_SPEAK_CHARS);
        return -1;
    }

    char *name = agent_arg_dup(args, "device");
    if (!name) name = agent_arg_dup(args, "speaker");
    char *want = dev_trim_dup(name);
    free(name);

    const char *alias = "default";
    const char *source = "default";
    AgentDevice spk;
    int use_dev = 0;
    if (want && *want && strcmp(want, "default")) {
        AgentDevice devs[AGENT_DEVICE_MAX];
        int n = agent_devices_load(devs, AGENT_DEVICE_MAX);
        int idx = agent_device_find(devs, n, "speaker", want);
        if (idx < 0) {
            char avail[512];
            dev_append_avail("speaker", avail, sizeof avail);
            *out = kl_asprintf("ERROR: unknown speaker \"%s\". Available: %s.",
                               want, avail);
            free(want);
            free(text);
            return -1;
        }
        spk = devs[idx];
        use_dev = 1;
    } else if (!want || !*want) {
        AgentDevice devs[AGENT_DEVICE_MAX];
        int n = agent_devices_load(devs, AGENT_DEVICE_MAX);
        int idx = agent_device_find(devs, n, "speaker", NULL);
        if (idx >= 0) {
            spk = devs[idx];
            use_dev = 1;
        } else {
            int count = 0;
            for (int i = 0; i < n; i++)
                if (!strcmp(devs[i].kind, "speaker")) count++;
            if (count > 1) {
                char avail[512];
                dev_append_avail("speaker", avail, sizeof avail);
                *out = kl_asprintf("ERROR: several speakers configured; pass "
                                   "device=<alias>. Available: %s.", avail);
                free(want);
                free(text);
                return -1;
            }
        }
    }
    if (use_dev) {
        alias = spk.alias;
        source = spk.source;
    }
    free(want);

    int discard = source && (!strcmp(source, "null") || !strcmp(source, "discard"));
    char *old_out = NULL;
    int override_out = 0;
    if (!discard && source && *source && strcmp(source, "default") &&
        strcmp(source, "auto")) {
        const char *cmd = !strncmp(source, "cmd:", 4) ? source + 4 : source;
        old_out = dev_env_take("AUDIO_OUT_CMD");
        kl_env_set("AUDIO_OUT_CMD", cmd);
        override_out = 1;
    }

    const char *lang = getenv("KEPLER_LANG");
    if (!lang || !*lang) lang = "ru";
    int n = 0;
    char **sent = speech_sentences(text, lang, &n);
    free(text);
    if (!sent) {
        if (override_out) dev_env_restore("AUDIO_OUT_CMD", old_out);
        *out = strdup("ERROR: out of memory.");
        return -1;
    }
    if (n <= 0) {
        speech_free(sent, n);
        if (override_out) dev_env_restore("AUDIO_OUT_CMD", old_out);
        *out = strdup("ERROR: nothing speakable in the text.");
        return -1;
    }
    speech_merge_short(sent, &n, 16);

    char terr[512] = "";
    gpu_bind_thread();
    TtsEngine *tts = tts_open(NULL, NULL, NULL, terr, sizeof terr);
    if (!tts) {
        speech_free(sent, n);
        if (override_out) dev_env_restore("AUDIO_OUT_CMD", old_out);
        *out = kl_asprintf("ERROR: TTS unavailable: %s",
                           terr[0] ? terr : "no TTS model installed");
        return -1;
    }
    int rate = tts_rate(tts);
    AudioOutput *ao = NULL;
    if (!discard) {
        ao = audio_output_open(rate, 1);
        if (!ao) {
            *out = kl_asprintf("ERROR: audio output unavailable: %s",
                               audio_output_error());
            tts_close(tts);
            speech_free(sent, n);
            if (override_out) dev_env_restore("AUDIO_OUT_CMD", old_out);
            return -1;
        }
    }

    int rc = 0;
    char serr[512] = "";
    for (int i = 0; i < n; i++) {
        DevSpeakSink sink = { ao, 0 };
        int srr = tts_synthesize_stream(tts, sent[i], dev_speak_chunk, &sink,
                                        serr, sizeof serr);
        if (srr < 0 || sink.failed) {
            if (sink.failed)
                snprintf(serr, sizeof serr, "%s", audio_output_error());
            rc = -1;
            break;
        }
        if (i + 1 < n && ao) {
            short silence[1600] = {0};
            int gap = rate / 8;
            while (gap > 0) {
                int k = gap < (int)(sizeof silence / sizeof silence[0])
                        ? gap : (int)(sizeof silence / sizeof silence[0]);
                if (audio_output_write(ao, silence, k)) {
                    snprintf(serr, sizeof serr, "%s", audio_output_error());
                    rc = -1;
                    break;
                }
                gap -= k;
            }
            if (rc != 0) break;
        }
    }
    if (ao) audio_output_close(ao);
    tts_close(tts);
    speech_free(sent, n);
    if (override_out) dev_env_restore("AUDIO_OUT_CMD", old_out);
    if (rc != 0) {
        *out = kl_asprintf("ERROR: speech synthesis failed: %s",
                           serr[0] ? serr : "unknown error");
        return -1;
    }
    *out = kl_asprintf("Spoke %d sentence%s via speaker \"%s\"%s.",
                       n, n == 1 ? "" : "s", alias,
                       discard ? " (discarded)" : "");
    return 0;
}
