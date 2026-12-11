# kepler-llm v0.1.5 — MCP tools and context compaction

**2026-12-12**

This release is mostly about `kepler chat`: external tools over MCP,
automatic context compaction, and fixes that let long sessions survive. The
engine also gains independent q6 K/V formats, persistent prefix snapshots
and a hybrid-prefill fix for 4B models.

## MCP tools

In `agent` mode `kepler chat` can use external MCP (Model Context Protocol)
servers alongside the built-in `read_file`, `list_dir`, `write_file` and
`run_command`.

Servers are opt-in: they are read from `~/.config/kepler/mcp.conf`
(`KLLM_MCP_CONFIG`), one line per server:

```ini
engram  engram serve
code    http://127.0.0.1:8337/mcp
ast     http://127.0.0.1:8338/mcp
```

`name command` starts a stdio server; `name http://…` connects to an
already running Streamable HTTP endpoint. With no file, nothing is started
and nothing is spent on memory.

- `initialize` → `tools/list` (cursor pagination) → `tools/call`; JSON and
  SSE replies, chunked bodies, `Mcp-Session-Id` and
  `MCP-Protocol-Version`. A best-effort `DELETE` releases the HTTP session
  on close instead of leaving it to the server timeout.
- Tool names are prefixed with the server name (`engram_save`,
  `code_search_code_advanced`), so two servers cannot collide.
- Every MCP call asks `[y]es/[n]o/[a]lways`, like `write_file`. `plan` mode
  does not expose MCP tools and `chat` mode does not start them.
- `/mcp` shows server state, `/mcp tools` lists tools, `/mcp reload`
  re-reads the config, and `/mcp add engram` detects and adds engram.
- Only plain `http://` is linked in. For an HTTPS endpoint, put a local TLS
  terminator (stunnel, socat or nginx) on loopback; `docs/kepler-cli.md`
  has a recipe.

## Context compaction

When the next turn would pass `compact_pct` percent of the window (90 by
default), the chat folds the old history into a short extractive digest,
keeps up to the last eight messages verbatim and rebuilds the KV state once.
The digest is not a model summary: it is deterministic and cheap, and a small
model cannot invent a fact in it. Repeated compactions roll the previous
digest forward, so the start of a dialogue leaves a trace.

`/compact` requests a compaction before the next message, `/set compact off`
disables the automatic pass, and `/set compact_pct 95` moves the threshold.
`[context compacted: N -> M tokens, K messages in summary]` reports the
result, and `/session` shows the count. A `chat` turn no longer pays ~500
tokens for tool schemas that the mode never uses.

## Engine and reliability

- KV q6 is now chosen per side: K may be q8/q6 and V may be q8/q4/q6, so
  `q6 K + q8 V` or `q8 K + q6 V` save about 7% of KV bytes.
- Prefix snapshots can be written to disk (`KLSNAP1`): model/plan
  fingerprint, FNV-1a checksum, atomic replace. `serve` reads
  `KLLM_SNAP_FILE` and writes with `KLLM_SNAP_SAVE=1`; a 413-token prompt
  drops from 4.18 s of prefill to 3.6 ms after a restart.
- Chat snapshots are cut at the stable prompt prefix, so the next turn
  reuses the cache instead of re-prefilling the system prompt.
- Hybrid prefill uses narrow batch kernels and an 8-token chunk: 4B at
  ctx 2048 goes from 1.4 to 8.8–8.9 tok/s, 2B from 3.1 to 14.9, and 0.8B
  with 12/24 GPU layers from 8.5 to 52–55. Decode is unchanged.
- The loader lifetime was hardened and overflowing tensor sizes are
  rejected in the VRAM probe; `qfmt.c` and `serve.c` were split into
  smaller modules.

## Verification

- Full `make test` on Qwen3.5-0.8B Q4_K_M: exit 0 (GPU, hybrid, CPU, long
  context, snapshots, chat, MCP).
- `tests/test_mcp` with the fake stdio/HTTP server: 0 failures; ASan and
  UBSan clean. SSE in two chunked pieces, JSON replies, pagination,
  `isError`, a 20 KB result, a dropped connection, a timeout, a dead
  endpoint, `https://`, and one DELETE per session.
- `tests/test_chat_compact.py`: repeated compactions at a lowered threshold,
  with no `context full`.
- Live MCP: code-index (14 tools) and tree-sitter (26 tools) answered real
  calls; a PTY run showed `code: ok, 14 tools` and `ast: ok, 26 tools`.
- `test_chat`, `test_lineedit`, `test_agent_tools`, `test_think` and
  `test_chat_config` pass.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

or from a checkout:

```sh
make -j"$(nproc)" && make install
kepler chat
```

The prebuilt archive is `kepler-llm-linux-x86_64.tar.gz` with
`SHA256SUMS`; its `VERSION` file and the chat status line report `0.1.5`.

Images and audio remain out of scope: there is still no CLIP-like encoder
(see `docs/open-issues.md`).
