// tools_call — shared helpers for native tool calling in tools/serve.
//
// Qwen checkpoints are trained to answer a tool request with a ChatML
// <tool_call> block. include/chat.h renders that dialect and parses it back
// into OpenAI tool_calls; this file holds the small piece of glue both
// endpoints need: reading the client's "tools" array and writing the parsed
// calls back into a JSON response body.
#ifndef KLLM_TOOLS_CALL_H
#define KLLM_TOOLS_CALL_H

#include <stddef.h>
#include "chat.h"

// Free a ChatTool array built by chat_tools_from_json (NULL-safe).
void chat_tools_free(ChatTool *t, int n);

// Parse the OpenAI "tools" array found under `key` in object `obj`.
// Accepts function tools only; other tool types are skipped. On success
// *out receives a malloc'd array (*n entries) that chat_tools_free() releases,
// and the return value is 0. A missing key yields *n = 0 and 0.
int chat_tools_from_json(void *jobj, const char *key, ChatTool **out, int *n);

// Append `,"tool_calls":[...]` for parsed calls, assigning ids
// call_0, call_1... and "type":"function". No output when tc->n == 0.
int oai_tool_calls_json(char **b, size_t *n, size_t *cap, const ChatToolCalls *tc);

#endif
