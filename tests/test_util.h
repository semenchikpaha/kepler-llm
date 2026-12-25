// test_util.h — small portable helpers shared by the test programs.
#ifndef KLLM_TEST_UTIL_H
#define KLLM_TEST_UTIL_H

#include "kl_platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/wait.h>
#endif

// Create a fresh temporary directory through the platform seam and return its
// path as a heap string. The caller frees it; the suite dispatcher exits its
// worker with _exit(), so explicit cleanup keeps valgrind runs clean.
static inline char *test_mkdtemp(const char *tag) {
    char path[4096];
    char err[128] = "";
    if (kl_temp_dir_create(tag && *tag ? tag : "test", path, sizeof path,
                           err, sizeof err) != 0)
        return NULL;
    size_t n = strlen(path);
    char *out = malloc(n + 1);
    if (out) memcpy(out, path, n + 1);
    return out;
}

// Environment variable that redirects the per-user data root used by
// kl_platform_app_dir(KLLM_APPDIR_DATA, ...). POSIX uses XDG_DATA_HOME;
// Windows uses LOCALAPPDATA.
static inline const char *test_data_env_var(void) {
#if defined(_WIN32)
    return "LOCALAPPDATA";
#else
    return "XDG_DATA_HOME";
#endif
}

// Point the platform data directory at a sandbox root and copy the resolved
// kepler app dir into kepler_dir. Tests build fixtures from that returned path
// so separators and platform-specific layouts stay in one place.
static inline int test_set_data_root(const char *root, char *kepler_dir,
                                     size_t cap) {
    if (kl_env_set(test_data_env_var(), root) != 0) return -1;
    return kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", kepler_dir, cap);
}

// Same for the per-user config root (APPDATA on Windows, XDG_CONFIG_HOME on
// POSIX).
static inline const char *test_config_env_var(void) {
#if defined(_WIN32)
    return "APPDATA";
#else
    return "XDG_CONFIG_HOME";
#endif
}

// Same for the per-user cache root (LOCALAPPDATA on Windows,
// XDG_CACHE_HOME on POSIX).
static inline const char *test_cache_env_var(void) {
#if defined(_WIN32)
    return "LOCALAPPDATA";
#else
    return "XDG_CACHE_HOME";
#endif
}

static inline int test_set_config_root(const char *root, char *kepler_dir,
                                       size_t cap) {
    if (kl_env_set(test_config_env_var(), root) != 0) return -1;
    return kl_platform_app_dir(KLLM_APPDIR_CONFIG, "kepler", kepler_dir, cap);
}

// Best-effort recursive removal through the platform seam (no shell).
static inline int test_rmtree(const char *path) {
    char err[128];
    if (kl_file_directory_nofollow(path) == 1) {
        KlDirList list;
        if (kl_dir_list(path, NULL, 0, &list, err, sizeof err) == 0) {
            for (size_t i = 0; i < list.count; i++) {
                size_t n = strlen(path) + strlen(list.names[i]) + 2;
                char *child = malloc(n);
                if (child) {
                    snprintf(child, n, "%s/%s", path, list.names[i]);
                    test_rmtree(child);
                    free(child);
                }
            }
            kl_dir_list_free(&list);
        }
        return kl_dir_remove(path, err, sizeof err);
    }
    return kl_file_remove(path, err, sizeof err);
}

// Decode system()/waitpid() status into the process exit code, or -1.
static inline int test_wait_exit(int status) {
#if defined(_WIN32)
    return status;
#else
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

#endif
