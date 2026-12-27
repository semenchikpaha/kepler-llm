# KeplerAI (kepler-llm) v0.6.1 — TUI polish, `@file` attachments, reliable agent turns and dense Qwen3

**2026-12-27**

v0.6.1 follows v0.6.0 with a polished terminal chat (Markdown rendering, tabs, a three-row composer), prompt attachments, a persistent shell for `run_command`, durable agent task state, and dense Qwen3 inference on CPU and GPU. The project remains a 0.x preview.

## Chat TUI

- OpenTUI is `auto` by default when `libopentui` can be loaded; without the library the built-in ANSI renderer is used. `KEPLER_TUI_OPENTUI=0` disables it, `KEPLER_OPENTUI_LIB` / `OPENTUI_LIB_DIR` point to the shared library. The renderer now drives OpenTUI with the same frame protocol as the ANSI path.
- Assistant answers render Markdown: headings (`#` → `◆`), bullets (`-`/`*` → `•`), fenced code blocks with borders, inline `**bold**` and `` `code` `` spans. The inline delimiters are drawn as styling and are hidden from the text, and selection/copy sees the same text as the screen. A code fence opens only on a fence line (an inline ```` ```code``` ```` line does not swallow the rest) and closes on a matching backtick run.
- Role labels (`◆ Вы` / `◆ Kepler`), a collapsible shell-command card with the command line, a scrollbar, an adaptive header/sidebar and a light theme (`KEPLER_TUI_THEME=light`).
- The composer is three rows tall with scrolling to the cursor, the status bar is compact (short model name, context percent), and the `+` button in the tab row opens a new session.
- Mouse selection, clipboard copy and scroll wheel keep working with the reflowed transcript.

## Prompt attachments and self-update

- `@file` and `@file#a-b` in a user message attach the file (or line range) to the request; the TUI picker completes paths after `@`.
- The update badge reacts on mouse release, the confirmation ignores mouse events and special keys, and a cancelled `/update` keeps the cached version target instead of refetching it.

## Agent turns

- Empty model answers and interrupted turns that produced nothing are reported visibly and spoken instead of ending in silence: «Модель вернула пустой ответ.» / «Ответ прерван…». In headless mode an empty answer fails with `empty model answer`.
- Agent mode steers live facts (weather, news, prices, current events) to `web_search` first, then `fetch_url`, and does not claim no internet access or use `run_command`/`system_info` for them.
- `run_command` reuses a persistent shell (POSIX `bash --noprofile --norc -s` with a nonce marker protocol): `cd`, exported variables and the environment persist between calls, timeouts and interrupts kill the process group, output is truncated at 64 KiB and the call is audited with exit code, cwd and fingerprints. It is a pipe protocol, not a TTY.
- Tool approvals are bound to the exact call (`tool+args` fingerprint), read-only calls of mixed tools are classified by arguments, and `agent_task` persists a durable task state machine with budgets, request freshness checks and an uncertain-call ledger.

## Inference

- Q4_K and Q6_K use the same SoA-8 row-interleaved GPU layout as Q4_0 for
  single-token (`R=8 W=4`), batched B=2..8 (`R=2 W=32` shared-memory) and
  B=64 tiled prefill kernels; row-major fallbacks stay available via
  `KLLM_NO_Q4K_SOA` / `KLLM_NO_Q6K_SOA` / `KLLM_NO_SOA`.
- Dense Qwen3 works on the CPU path and the GPU/hybrid path with f16 KV by default.
- Experimental CPU-only dense Llama GGUF loader/forward path (PR #18): output gate fixed, `llama.attention.key_length` defaults to `n_embd / n_head`, optional q/k norms handled. Real SmolLM2 is not supported yet (`tokenizer.ggml.pre=smollm`).

## Windows

- The preview `kepler-llm-windows-x86_64.zip` (MinGW-w64) is built by the release workflow next to the Linux tarball; MSVC and MinGW CI jobs lint, build and run the fast suite. Windows self-update, installers, POSIX-only test harnesses and optional pull/use/fonts/PDF/CUDA paths remain gaps.

## Verification

- `make test-fast` — **86/86** model-free checks passed.
- Strict `-Werror -fsyntax-only -std=gnu11` on the changed files and `git diff --check` are clean.
- `tests/test_soa` covers Q4_0/Q4_K/Q6_K SoA-8 parity for B=1, B=2..8, B=64
  tile and row-major rollback against the CPU reference.
- `tests/test_chat_ui` covers the Markdown rendering headlessly (markers hidden, backtick runs matched, fences); a PTY run with a fake engine confirmed the rendered frame.
- `make release-tarball` builds `kepler-llm-linux-x86_64.tar.gz` whose `VERSION` reports `0.6.1`.
