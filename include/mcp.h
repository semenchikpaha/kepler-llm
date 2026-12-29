// mcp.h — a small MCP (Model Context Protocol) client for the chat.
//
// Frontend code: it links into tools/chat and its test, not libkepler. Two
// transports are supported:
//
//   - stdio: each server is a child process; requests and responses are
//     newline-delimited JSON-RPC 2.0 on its stdin/stdout;
//   - streamable HTTP: a POST endpoint (JSON or text/event-stream) with the
//     Mcp-Session-Id header after initialize. Plain http:// only; TLS is not
//     linked in, so a local endpoint or a local proxy is the setup. On close
//     the session is released with a best-effort DELETE.
//
// Only the parts the chat needs are implemented: initialize, tools/list and
// tools/call.
//
// Servers are opt-in. The config file lists one server per line:
//
//   # name  command or URL
//   engram  engram serve
//   code    http://127.0.0.1:8337/mcp
//
// The first word is a short server name (used as a prefix for its tools); the
// rest is a shell command (stdio) or an http:// URL. Nothing is started when
// the file is missing.
#ifndef KLLM_MCP_H
#define KLLM_MCP_H
#include <stddef.h>

typedef struct {
    char *name;          // name exposed to the model: <server>_<tool>
    char *orig;          // name the server knows
    char *description;   // may be empty
    char *schema;        // JSON Schema object text, "{}" when absent
} McpTool;

typedef struct McpSet McpSet;

// Resolve the config path: $KLLM_MCP_CONFIG, else next to chat.conf.
int mcp_config_path(char *out, size_t cap);

// Start every server in `conf_path` and fetch its tools. A server that fails
// to start or initialize is kept in the set with ok=0 and a short error, so
// /mcp can show why. Returns NULL only on allocation failure or when the file
// has no servers (n==0). `err` is a malloc'd diagnostic or NULL.
McpSet *mcp_open(const char *conf_path, char **err);
void mcp_close(McpSet *set);

int mcp_server_count(const McpSet *set);
const char *mcp_server_name(const McpSet *set, int i);
const char *mcp_server_cmd(const McpSet *set, int i);
int mcp_server_ok(const McpSet *set, int i);
const char *mcp_server_error(const McpSet *set, int i);
int mcp_server_ntools(const McpSet *set, int i);

int mcp_tool_count(const McpSet *set);                 // across servers
const McpTool *mcp_tool_at(const McpSet *set, int i); // flattened index
int mcp_owns(const McpSet *set, const char *exposed_name);

// Call by exposed name. `args` is a JSON object string ("{}" if empty). On
// success *out is malloc'd text; on failure it is malloc'd error text and -1
// is returned. Missing/!ok server is an error, not a crash.
int mcp_call(McpSet *set, const char *exposed_name, const char *args, char **out);

// Resolve the current project name for automatic engram recall:
// KEPLER_ENGRAM_PROJECT, then KEPLER_PROJECT, then basename of cwd
// ("general" when none). Returns 0 on success.
int mcp_engram_project(char *out, size_t cap);

// Best-effort automatic memory recall from the configured engram server for
// the current turn. Uses engram_context (falling back to engram_search),
// passes the project and query, and returns a malloc'd text in *out. Returns
// -1 when disabled (KEPLER_ENGRAM_AUTO=0), no engram tool is configured, or
// the call fails. Never starts a server.
int mcp_engram_recall(McpSet *set, const char *query, int limit, char **out);

// Is a command named `prog` on PATH? Used by the engram offer.
int mcp_have_program(const char *prog);

// Does the config file already configure a server named `name`?
int mcp_conf_has(const char *conf_path, const char *name);

// Append `engram engram serve` once. Returns 0 on success (or when it was
// already present), -1 on I/O error.
int mcp_add_engram(const char *conf_path);

#endif
