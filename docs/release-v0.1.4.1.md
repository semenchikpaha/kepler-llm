# kepler-llm v0.1.4.1 — full-screen chat, no duplicate output

**2026-12-11**

A patch release for the terminal frontend. The engine, quantisation and the
GPU/CPU kernels are unchanged from v0.1.4.

## Full-screen interface

`kepler chat` now uses the alternate screen and one frame renderer, in the
style of modern terminal agents:

- a start screen with the block `kepler` wordmark, the model, backend and
  context size;
- the transcript as styled blocks (user, assistant, thinking, tools, notes,
  stats) that are re-flowed when the window changes size;
- a framed input line with a cursor, a `Build · model · backend · ctx · mode`
  line, keyboard hints and a bottom bar;
- `Ctrl+P` opens a command palette with descriptions; typing `/` filters it
  by prefix, Enter runs the command or completes one that needs an argument;
- `Shift+Tab` cycles `chat → agent → plan`;
- the mouse wheel scrolls the transcript (with an `↑ N lines` indicator),
  clicking the input line moves the cursor, and clicking a palette row runs
  it.

The bottom bar has a `settings` button and the version. There is no separate
**Kepler Settings** desktop entry any more: settings live inside the chat and
open with the button, `/settings`, or `kepler chat --settings` (CLI, no model
loaded).

## Fixed output duplication

The old footer/scroll-region renderer could print the same assistant reply
twice and paint new text over old lines. The transcript is now append-only
and every redraw paints a complete frame, so:

- streamed tokens appear exactly once;
- finished answers are not printed again over the transcript;
- terminal control bytes from model output cannot move the cursor;
- a resize triggers a full reflow instead of stale fragments.

Non-TTY runs (`-p`, pipes, scripts) keep the old line-oriented output on
stdout; the UI is only used when both stdin and stdout are terminals.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

or from a checkout:

```sh
make -j"$(nproc)" && make install
kepler chat
```

`make install` installs one **Kepler Chat** launcher whose `Exec` is the
absolute path of the installed binary. `install.sh` rewrites the same path
when it copies a prebuilt archive and removes any old
`kepler-settings.desktop` left by v0.1.4.

## Verification

- `make test` (0.8B): exit 0, including GPU, hybrid, CPU decode and
  long-context checks; PTX kernels unchanged.
- `test_chat`, `test_lineedit`, `test_agent_tools`, `test_think`,
  `test_chat_config` pass.
- PTY/tmux runs: start screen, `/` filtering and `Ctrl+P`, palette
  Enter/arrows, `Shift+Tab` mode cycle, settings button and `/settings`,
  resize from 100×32 to 80×24, wheel scroll, and a streamed answer rendered
  once (`Hello!`, not `Hello!Hello!`).
- Built with `-Wall -Wextra` without warnings.

Images and audio remain out of scope: there is still no CLIP-like encoder
(see `docs/open-issues.md`).
