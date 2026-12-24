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
// path as a heap string (free it when convenient; tests often just exit).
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

// Decode system()/waitpid() status into the process exit code, or -1.
static inline int test_wait_exit(int status) {
#if defined(_WIN32)
    return status;
#else
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

#endif
