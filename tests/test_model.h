// test_model.h — shared default model lookup for standalone model tests:
// argv[1], then $KLLM_MODEL, then ~/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf.
#ifndef KLLM_TEST_MODEL_H
#define KLLM_TEST_MODEL_H

#include "kl_util.h"

static inline const char *test_model_path(int argc, char **argv) {
    if (argc > 1 && argv && argv[1] && argv[1][0]) return argv[1];
    const char *env = getenv("KLLM_MODEL");
    if (env && *env) return env;
    static char buf[PATH_MAX];
    snprintf(buf, sizeof buf, "%s/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf",
             kl_home());
    return buf;
}

#endif
