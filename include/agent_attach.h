// agent_attach.h — @file / @file#L1-L2 prompt attachments and file listing
// for the TUI @ completion. Attachments are plain text blocks appended to the
// user message before it enters the session history; unreadable, binary or
// missing references are left untouched.
#ifndef KLLM_AGENT_ATTACH_H
#define KLLM_AGENT_ATTACH_H

#include <stddef.h>

#define AGENT_ATTACH_MAX_FILE   (64u * 1024u)
#define AGENT_ATTACH_READ_MAX   (512u * 1024u)
#define AGENT_ATTACH_MAX_TOTAL  (128u * 1024u)
#define AGENT_ATTACH_MAX_REFS   8
#define AGENT_ATTACH_MAX_LIST   20000

typedef struct {
    char token[1024];        // reference as typed, without '@'
    char path[1024];         // resolved path
    char display[1024];      // display name (token without range)
    int first, last;         // 1-based inclusive line range, 0 = whole file
    int has_range;
} AgentAttachment;

// Parse one reference without the leading '@': "path" or "path#12-34".
// Returns 0 on success, -1 when malformed or the file is missing/not regular.
int agent_attach_parse(const char *token, const char *cwd,
                       AgentAttachment *out, char *err, size_t errcap);

// Expand every valid @reference in text into an attached file block.
// Returns a malloc'd string (always a copy of text when nothing attaches).
// note (optional) receives a malloc'd newline-separated list of descriptors
// ("path#12-34 (45 bytes)") for the attachments that were included.
char *agent_attach_expand(const char *text, const char *cwd, char **note,
                          char *err, size_t errcap);

// Recursively list relative regular files under cwd whose path contains
// needle (case-insensitive; empty matches all), sorted and capped at max.
// Returns the number of paths stored in out (caller frees each with free()).
int agent_attach_list_files(const char *cwd, const char *needle, char **out,
                            int max);

#endif
