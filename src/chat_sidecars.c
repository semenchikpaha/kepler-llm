// chat_sidecars.c — daemon-proxied sidecars of the main chat journal.
// See include/chat_sidecars.h.
#include "kl_platform.h"
#include "chat_sidecars.h"
#include "chat_state_proto.h"
#include "kl_crypto.h"
#include "kl_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_chat_local_mode;

void slog_set_local_mode(int on) { g_chat_local_mode = on ? 1 : 0; }
int slog_local_mode(void) { return g_chat_local_mode; }

static int chat_default_dir(char *out, size_t cap);

int chat_tabs_state_path(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *d = getenv("KEPLER_TABS_DIR");
    if (d && *d) {
        if (snprintf(out, cap, "%s/tabs.state", d) >= (int)cap) return -1;
        return 0;
    }
    char dir[PATH_MAX];
    if (chat_default_dir(dir, sizeof dir) != 0) return -1;
    if (snprintf(out, cap, "%s/tabs.state", dir) >= (int)cap) return -1;
    return 0;
}

static int chat_default_dir(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *d = getenv("KLLM_CHAT_LOG_DIR");
    if (d && *d) {
        if (snprintf(out, cap, "%s", d) >= (int)cap) return -1;
        return 0;
    }
    char dir[PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir,
                            sizeof dir) != 0)
        return -1;
    if (snprintf(out, cap, "%s/sessions", dir) >= (int)cap) return -1;
    return 0;
}

int chat_main_journal_path(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *p = getenv("KLLM_CHAT_MAIN_JOURNAL");
    if (p && *p) {
        if (snprintf(out, cap, "%s", p) >= (int)cap) return -1;
        return 0;
    }
    char dir[PATH_MAX];
    if (chat_default_dir(dir, sizeof dir) != 0) return -1;
    if (snprintf(out, cap, "%s/chat-main.jsonl", dir) >= (int)cap) return -1;
    return 0;
}

static const char *chat_sidecar_suffix(const char *path) {
    static const char *const ext[] = {
        ".kv", ".queue", ".park", ".allow", ".deny",
    };
    if (!path || !*path) return NULL;
    char mainp[PATH_MAX];
    if (chat_main_journal_path(mainp, sizeof mainp) != 0) return NULL;
    size_t n = strlen(mainp);
    if (strncmp(path, mainp, n) == 0) {
        const char *sfx = path + n;
        for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++)
            if (!strcmp(sfx, ext[i])) return ext[i];
    }
    char tabs[PATH_MAX];
    if (chat_tabs_state_path(tabs, sizeof tabs) == 0 &&
        strcmp(path, tabs) == 0)
        return "tabs.state";
    return NULL;
}

static int chat_proxy_sidecar(const char *path) {
    return !g_chat_local_mode && chat_sidecar_suffix(path) != NULL;
}

int chat_sidecar_read(const char *path, size_t max, char **out, size_t *len) {
    if (out) *out = NULL;
    if (len) *len = 0;
    if (!path || !*path) return -1;
    if (chat_proxy_sidecar(path)) {
        char *req = cs_req_sidecar_read(path, max);
        if (!req) return -1;
        char *buf = NULL;
        size_t n = 0;
        int too_large = 0, not_owner = 0;
        char err[256] = "";
        int rc = chat_state_blob_read(req, max, &buf, &n, &too_large,
                                      &not_owner, err, sizeof err);
        free(req);
        if (rc == 0) {
            if (out) *out = buf;
            else free(buf);
            if (len) *len = n;
            return 0;
        }
        if (rc == -1 && !not_owner) return too_large ? -2 : -1;
        /* daemon unavailable or owns another journal: local file below */
    }
    char lerr[160] = "";
    int rc = kl_atrest_read_file(path, max, 0, out, len, lerr, sizeof lerr);
    if (rc != 0 && (rc == -2 || strstr(lerr, "too large"))) return -2;
    return rc;
}

int chat_sidecar_write(const char *path, const char *data, size_t len) {
    if (!path || !*path) return -1;
    if (chat_proxy_sidecar(path)) {
        char *req = cs_req_sidecar_write(path, len);
        if (req) {
            int ok = 0, not_owner = 0;
            char *reply = NULL;
            char err[256] = "";
            int rc = chat_state_blob_write_ex(req, data ? data : "", len,
                                              &ok, &reply, &not_owner, err,
                                              sizeof err);
            free(req);
            free(reply);
            if (rc != 1 && !(rc == -1 && not_owner))
                return (rc == 0 && ok) ? 0 : -1;
        }
    }
    return kl_atrest_write_file(path, data ? data : "", len, 0600, 0,
                                NULL, 0);
}

int chat_sidecar_remove(const char *path) {
    if (!path || !*path) return -1;
    if (chat_proxy_sidecar(path)) {
        char *req = cs_req_journal_path("sidecar_remove", path);
        if (req) {
            char *reply = NULL;
            int ok = 0;
            char err[256] = "";
            int rc = chat_state_call(req, &reply, &ok, err, sizeof err);
            int not_owner = rc == 0 && !ok && reply &&
                            cs_reply_bool(reply, "not_owner", 0);
            free(req);
            free(reply);
            if (rc != 1 && !not_owner)
                return (rc == 0 && ok) ? 0 : -1;
        }
    }
    if (kl_file_remove(path, NULL, 0) == 0) return 0;
    return kl_file_exists(path) ? -1 : 0;
}
