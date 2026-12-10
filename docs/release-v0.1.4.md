# kepler-llm v0.1.4 — chat modes, local tools and settings

**2026-12-11**

This release is about the terminal chat. The engine, quantisation and the
GPU/CPU kernels are unchanged from v0.1.3; all changes are in the frontend
(`tools/chat`, `tools/kepler`) and its documentation.

## Modes: chat, agent, plan

`kepler chat` starts in plain `chat` mode, with no system prompt and no
tools. Two more modes are available with `--mode` or `/mode`:

| mode | tools | behaviour |
|---|---|---|
| `chat` | none | normal dialogue, streamed as it is generated |
| `agent` | `read_file`, `list_dir`, `write_file`, `run_command` | reads files, edits them and runs commands in the current directory |
| `plan` | `read_file`, `list_dir` | read-only: collects context and proposes a plan |

`write_file` and `run_command` ask `[y]es / [n]o / [a]lways` before running;
`a` allows that tool until the end of the session. `--allow-tools` skips the
questions for sandboxes and scripts. A tool that is not part of the current
mode is refused even if the model calls it. Each turn is limited to
`--max-steps` tool rounds (default 8), and `Ctrl+C` stops generation and
kills a running command with its process group.

Tool calls are rendered as a compact card instead of raw markup; the
streaming path holds back a suffix that could be the beginning of
`<tool_call>`. The assistant reply (including the call text) stays in the
KV cache, tool results are appended as one user turn, and the next request
starts with `\n`, so an agent turn does not re-prefill the conversation.

## Settings

Chat settings moved into their own layered file, independent of
`kepler.conf`:

1. built-in values (with `[sampling]` and model/ctx from `kepler.conf` as a
   fallback, so existing configs keep working);
2. `/etc/kepler/chat.conf` (`$KLLM_CHAT_SYS_CONFIG`);
3. `~/.config/kepler/chat.conf` (`$XDG_CONFIG_HOME`, `$KLLM_CHAT_CONFIG`);
4. command-line flags.

Writes always go to the user file, atomically (temporary file + `rename`),
so a system-wide file and parallel sessions are never damaged. `/set key
value` validates, applies and saves one setting; `/settings` opens an
inline panel with arrows, Enter, `s` and Esc, and
`kepler chat --settings` opens the same panel without loading a model.
`model` and `ctx` take effect on the next start; everything else applies
immediately.

## Mouse and desktop launchers

In a TTY the chat enables SGR mouse reporting by default: clicking a
command suggestion fills the input, clicking the input line moves the
cursor, and the wheel walks the input history. The mouse is disabled while
tokens stream so the terminal can scroll normally, and `mouse off` in the
settings or `/set mouse off` turns it off for good.

`make install` now also installs **Kepler Chat** (exactly `kepler chat`)
and **Kepler Settings** (`kepler chat --settings`) into the application
menu, plus the `kepler` SVG icon. Both entries open in a terminal; running
`kepler chat` from an existing terminal does not spawn another window.
`make uninstall` removes them.

## Verification

`make test` on the 0.8B model: exit 0 (including GPU, hybrid, CPU decode
and long-context checks). `tests/test_chat_config` — 30 checks covering
layering, precedence, rejected values, tilde expansion, atomic save and
round-trip, 0 failures. PTY runs covered the settings panel, mouse
selection and wheel, `--settings`, click-to-cursor and the shell-style
command palette. `test_chat`, `test_lineedit`, `test_agent_tools` and
`test_think` also pass.

## Install

Source and prebuilt installs are unchanged:

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

or from a checkout:

```sh
make -j"$(nproc)" && make install
kepler chat
```

Images and audio are not part of this release: there is still no
CLIP-like encoder (see `docs/open-issues.md`).
