# KeplerAI (kepler-llm)

[Русский](README.md) · **English**

**KeplerAI** is the human-facing project name; the repository, `kepler`
binary, packages and install paths stay `kepler-llm` / `kepler` so existing
installs and links keep working.

**A local AI engine for old NVIDIA Kepler GPUs (sm_30, including the GT 740M)
and CPU — and a voice and agent assistant built on it: local LLMs (GGUF,
Qwen3.5, Gemma 4), speech recognition and synthesis (GigaAM-v4, TTS), vision
(preview), and tools for files, the web, documents and the Linux/Windows
(Win32) desktop.
With no CUDA toolkit, nvcc, Vulkan or onnxruntime.**

The foundation is the engine: a small, readable C/PTX runtime that talks to
`libcuda` directly and ships its own PTX kernels, which the driver JIT-compiles
at startup; it also runs on the CPU, just slower. It is built for old GPUs that
modern stacks no longer support well.

The local assistant is built on top: `kepler serve` owns the models and the
OpenAI-compatible API, `kepler chat` is a full-screen TUI with tabs and
background tasks, `kepler voice` and hands-free mode cover speech input and
spoken replies, `kepler daemon`/`kepler planner` provide scheduling, a task
queue and a dashboard, and the `agent`/`plan` modes use tools under an access
policy. Inference runs locally, with no cloud; only the web tools need the
internet.

> This README is available in English (this file) and Russian
> ([README.md](README.md)).
>
> **Русская версия:** [README.md](README.md).
>
> New to Linux or LLMs? Step-by-step beginner guide (in Russian):
> [docs/beginner.ru.md](docs/beginner.ru.md).

> **Status: an engine for old GPUs and a local assistant built on it, under
> active development.** It already runs Qwen3.5-0.8B/2B/4B, serves an
> OpenAI-compatible endpoint and includes a full-screen terminal chat with tabs
> and background tasks, including a CPU-only path; native TTS/ASR, a hands-free
> voice mode, a scheduler daemon and a Qwen3.5-VL vision preview are included
> too. The project is young: Kepler (sm_30) and a handful of GGUF quants are tested in
> depth, the API and config format can still change, and unusual drivers may
> expose rough edges.
> Fine for personal experiments and small jobs; for production, test your own
> models and workflows first.
>
> **You can help without writing kernels:** reports from other GPUs, Windows
> testing, new models, bug reports and questions are all useful. Community
> chat (in Russian, MAX messenger):
> [join](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY).

## Why

Running a neural network on an old graphics card usually hits the same wall:
new CUDA toolkits dropped `sm_30`, and many inference engines now require
Vulkan/Metal/CUDA 12. Old Kepler cards (GT 640/740M, K80, …) still have useful
memory bandwidth, and this project keeps them usable for local LLM inference
with a plain C runtime, hand-written PTX and a GGUF loader — and leaves the
door open for other legacy GPUs.

It started with an old laptop and a stubborn question: why should a 2 GB
GT 740M be useless for local LLMs? Modern stacks either did not see the card
or crawled through Vulkan, so the runtime was rebuilt from `libcuda`, PTX and
measurements. It was built by a human and an AI agent in a tight loop: every
kernel was checked against a reference, not against a feeling that it looked
right.

It also runs models that are larger than VRAM. If the whole model does not
fit, the engine picks between the largest layer suffix that does fit and a
priority split that keeps every layer's attention/GDN on the GPU while placing
FFNs in the remaining VRAM (the rest of the FFNs run on the CPU). The GPU still
owns the LM head, so a token crosses PCIe only a few times.

The reference machine is a 2012 laptop: Intel Core i3-3217U (Ivy Bridge,
2C/4T, SSE4.1 + AVX, **no AVX2/FMA**), 8 GB RAM, and GeForce GT 740M (GK107,
2 GB). It runs Ubuntu 26.04.1 LTS on the mainline `7.2.6-070206-generic` kernel
with a custom DKMS build of the NVIDIA `470.256.02` driver (the stock 470
package predates that kernel), and GCC 15.2. The default build targets that
baseline — SSE4.1 on the host and autodetected PTX on the GPU. AVX2 and
`sm_35` are not required; the Makefile probes the local card and `KLLM_SM`
still overrides the target.

Verified on this machine with Qwen3.5-0.8B Q4_K_M and Qwen3.5-2B Q4_0 after a
fresh build with the tiled GEMM and prefill optimisations from PR #11 (thanks
flamesugar). `llama.cpp` build `b12774` (Vulkan) was not left at defaults: it
ran with tuned flags `-b 128 -ub 64 -fa off`, KV `f16`, `ngl 99`, `mlock`,
2 threads. kepler-llm used `KLLM_THREADS=2`, the CUDA graph and compressed KV.

| model | prompt | kepler prefill | llama.cpp prefill | kepler decode | llama.cpp decode |
|---|---:|---:|---:|---:|---:|
| 0.8B Q4_K_M | 128 | **166.4** | 65.1 | **21.5** | 9.4 |
| 0.8B Q4_K_M | 512 | **177.4** | 64.0 | **20.1** | 9.4 |
| 0.8B Q4_K_M | 1024 | **171.1** | 61.4 | **18.2** | 9.4 |
| 0.8B Q4_K_M | 2048 | **158.1** | 57.0 | **15.8** | 9.4 |
| 2B Q4_0 | 128 | **75.7** | 34.1 | **14.5** | 4.4 |
| 2B Q4_0 | 512 | **78.4** | 33.7 | **13.8** | 4.4 |
| 2B Q4_0 | 1024 | **77.3** | 33.0 | **12.9** | 4.4 |
| 2B Q4_0 | 2048 | **74.6** | 31.7 | **11.7** | 4.4 |

Units are tokens per second (tok/s), measured with `tools/bench` (cold prefill,
then 32 greedy tokens). kepler-llm is 2.3–2.8× faster at prefill and 2.0–3.3×
faster at decode, and the gap does not collapse at 2048 tokens. The reason is
architectural: its own PTX kernels, 64-token tiled GEMM, a CUDA graph per
token, compressed KV and no Vulkan layer.

For reference, with default flags (`ubatch 512`) Vulkan on this Kepler card
reads at ~7 tok/s at 1k tokens while generation stays around 9.5 tok/s — which
is why the fair comparison is against tuned llama.cpp.

The 21.5 tok/s for 0.8B is the forward-only decode ceiling at near-zero context
with the CUDA graph enabled (`tests/test_logits`, no sampler or CLI overhead).
A real short chat at context 2048: `kepler chat` measures **94.0 tok/s prefill
/ 21.7 tok/s decode** on 0.8B and **41.5 / 14.5 tok/s** on 2B (~68-token
prompt, greedy). The CPU path on 0.8B Q4_K_M (4 threads) is about 28 tok/s
prefill and 10 tok/s decode.

A Qwen3.5-2B Q4_0 model also fits entirely in the same 2 GB and decodes at
11.7–14.5 tok/s depending on context length. The LM head (248320×1024) runs at
22.1 GB/s, ~90% of the measured 24.6 GB/s memory ceiling. Full profile:
[docs/architecture.md](docs/architecture.md).

Real workloads on 2B (ctx 2048, greedy): rewriting a long text into 180 tokens
takes **17.8 s** in kepler vs ~53 s of response (~58 s including model load) in
llama.cpp; solving a math problem with a 512-token budget takes **37.9 s** vs
~124 s; translating a paragraph takes **4.0 s** vs ~10 s. A small agent loop
`search_text` → `read_file` → answer takes **19.2 s** on 2B (~1.4 GB RSS) and
**11.3 s** on 0.8B (~0.87 GB). llama.cpp has no built-in tool loop in its CLI;
agent behaviour there is assembled externally.

The CLI and the API return the same text for the same prompt, seed and
temperature (checked byte-for-byte on greedy prompts). A client that closes a
streaming response stops generation instead of blocking the next request.

## FAQ

**Can I run an LLM on an old NVIDIA graphics card?** Yes, if it is Kepler
(`sm_30`): GT 640/650/660/740M, GTX 660/680, Tesla K40/K80 and similar. The
engine talks to `libcuda` and ships its own PTX, so no CUDA toolkit, nvcc or
Vulkan is needed — just driver 470 and ~2 GB of VRAM. On a GT 740M,
Qwen3.5-2B Q4_0 fits entirely.

**Is a GT 740M or GT 700 series good for local LLM inference?** That is exactly
what the project is for: on an i3-3217U + GT 740M, 0.8B Q4_K_M runs at about
21 tok/s and 2B Q4_0 at 12–14 tok/s. See the table above for details.

**Do I need CUDA 12, Vulkan or AVX2?** No. The default build targets SSE4.1
(Nehalem, 2008) and PTX for the local card, so Ivy Bridge without AVX2 works.
No GPU? There is a CPU path.

**Is this a replacement for llama.cpp?** For old Kepler cards it is a working
and faster alternative; on modern hardware llama.cpp remains the more general
choice. Logit agreement with llama.cpp is covered in the Status section.

## Install

Requirements: Linux x86-64. The GPU path needs an NVIDIA driver with
`libcuda` (Kepler or newer); without a GPU the CPU path works, just slower.
**The CUDA toolkit is not required.** The one-command installer uses a
prebuilt archive when the release publishes one, which only needs `curl` and
`tar`; otherwise it builds from source, which additionally needs a C compiler
(`gcc`/`clang`), `make` and `python3`.

The default host build uses SSE4.1 (every x86-64 CPU since Nehalem, 2008).
`make baseline` targets SSE2 and falls back to the scalar dot path at
runtime on CPUs without SSE4.1; `make avx` builds for AVX hosts (no
measurable gain on the reference Ivy Bridge). A source install tunes the
non-dispatched code with `-march=native` automatically, since it runs on the
machine that built it; `KEPLER_NATIVE=0` opts out. The redistributed prebuilt
archive stays on the SSE4.1 baseline and needs no compiler. PTX targets the
local GPU by default: the
Makefile asks `libcuda` for its compute capability (device `KLLM_DEVICE`,
default 0) and falls back to `sm_30`.
Override with `make SM=61` (or `KLLM_SM=61 make`) for a newer card.

### Driver on a modern kernel

The official NVIDIA 470.256.02 installer no longer builds on kernels newer
than 6.8, and 470 is the last branch that supports Kepler. Install a patched
driver first; a ready DKMS installer with patches for 6.8 – 7.4 lives here:
[nvidia-470-modern-linux](https://github.com/semenchikpaha/nvidia-470-modern-linux).

Driver and engine, two commands (reboot in between):

```sh
# 1. driver: patches, build, DKMS; asks for sudo
git clone --depth=1 https://github.com/semenchikpaha/nvidia-470-modern-linux.git \
  && cd nvidia-470-modern-linux && ./install.sh

# 2. after reboot — the engine
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

On Debian/Ubuntu use `nvidia-tesla-470-driver` from Sid instead of step 1;
on Fedora, `akmod-nvidia-470xx` from RPM Fusion. Secure Boot, X11/Wayland
and troubleshooting notes are in the installer's README.

### One command (prebuilt or source)

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

It installs the Linux x86-64 archive attached to the latest release when one
is available, or builds from source otherwise. Set `KEPLER_PREBUILT=0` to
force a source build, or `KEPLER_TARBALL=./archive.tar.gz` for an offline
install.

Installs into `~/.local` by default. Use `PREFIX=/usr/local` for a system-wide
install:

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | PREFIX=/usr/local sh
```

### Manual

```sh
git clone https://github.com/semenchikpaha/kepler-llm.git
cd kepler-llm
make -j"$(nproc)"          # generate PTX + build
make install               # PREFIX=~/.local by default
```

`make install` copies the binaries and PTX kernels into
`$PREFIX/lib/kepler-llm/` and links `kepler`, `chat`, `serve`, `engine` and
`tokenize` into `$PREFIX/bin`. It also adds **Kepler Chat** (plain
`kepler chat`) to the application menu, with the `kepler` icon. Settings
open inside the chat: the `settings` button in the bottom bar or
`/settings`.

More options and troubleshooting: [INSTALL.md](INSTALL.md).

## Get a model

Text LLMs are standard GGUF files with `general.architecture = qwen35` (the
Qwen3.5 family, GPU/CPU/hybrid) or `gemma4` (the Gemma 4 text backbone: E2B is
checked, CPU-only for now and experimental; Gemma 4 image inputs via a
`gemma4v` `mmproj` and audio via a `gemma4a` `mmproj` are wired). TTS/ASR models are separate ONNX
graphs (optionally with a `kepler.json` manifest), and vision uses a separate
`mmproj*.gguf`. Models are not bundled in the repository or the release
archive. The fastest way to get a text model:

```sh
kepler pull qwen3.5-0.8b      # ~533 MB, good default for a 2 GB card
kepler pull --list            # the built-in list
```

`kepler pull` downloads from Hugging Face, resumes an interrupted download,
checks the GGUF signature, and saves into `[model].dir` (default `~/models`).
It also accepts any file: `kepler pull hf:owner/repo/file.gguf` (or simply
`kepler pull owner/repo/file.gguf`), a normal Hugging Face file link
(`.../blob/main/...` or `.../resolve/main/...`), or a direct `https://` URL.
The built-in list is `qwen3.5-0.8b`, `qwen3.5-2b` and
`qwen3.5-4b` (4B expects a bigger card or GPU+CPU offload). Each built-in
Qwen3.5 entry also downloads the matching vision projector
`mmproj-Qwen3.5-<size>-F16.gguf`, so images work out of the box.

See what is already in the model directory with `kepler list` and
`kepler models` (the latter reads the GGUF header and adds architecture,
`ctx`, layers, embedding size and whether a compatible vision `mmproj` is
available; `--json` for scripts). `kepler list` marks the selected default
(`selected`) and the model resident in the engine (`loaded`). Short engine
commands: `kepler use [model]` selects the default model (writes
`model.file` to `kepler.conf` and updates a running engine without switching
the loaded model), `kepler serve start [model]` starts the resident engine
(optionally preloading a model), `kepler serve status` shows its state,
`kepler unload [model]` / `kepler serve stop <model>` unload only the model
while the engine keeps running, and `kepler serve stop` stops the engine
itself. On a multi-GPU host `kepler serve start --workers N --devices 0,1`
keeps N HTTP `serve` replicas of the model (each pinned to its card via
`KLLM_DEVICE`) and routes every request to the least busy one. The old
`kepler start` is an alias for `kepler serve start`; the
engine control API (`/api/kepler/status`, `/api/kepler/load`,
`/api/kepler/unload`, `/api/kepler/default`,
`/api/kepler/snapshot/save|load`) is documented in `docs/kepler-cli.md`. `kepler debug paths|config|agents|tuning|formats|ops|providers|manifest|resolve`
prints the resolved paths, effective config, chat modes, profiles/cache,
format and operation contracts, providers, `kepler.json` diagnostics and the
selected kernel — handy for bug reports.

Voice and vision are configured separately: TTS looks in
`~/.local/share/kepler/tts/silero_v5_6_ru` by default (fallbacks `ru_vits`
and `mms_rus`), ASR uses GigaAM-v4 from the Hugging Face cache or
`~/.local/share/kepler/asr`, and
vision uses `mmproj*.gguf` next to the model (or in its immediate
subdirectories) or an installed model under `~/.local/share/kepler/vision`
via `kepler.json`; the projector must match the text model embedding width
and architecture (`qwen3vl` or `gemma4v`). Gemma 4 audio (`gemma4a`) is
library-only for now (`audio_load`/`audio_encode` and `rt_feed_audio`):
the audio `mmproj*.gguf` comes from `KEPLER_AUDIO_MMPROJ` or
`~/.local/share/kepler/audio` via `kepler.json`; the WAV must be 16 kHz
PCM16 mono or stereo.
Check discovered pipelines
with `tools/model_info --scan ~/.local/share/kepler`; step-by-step notes are
in [docs/kepler-cli.md](docs/kepler-cli.md) and
[docs/model-manifest.md](docs/model-manifest.md).
Voice packages are installed and verified with `kepler voice`: `status
[--json]` reports discovered ASR/TTS/VAD engines and readiness without loading
them, `list` shows the package catalogue and installed directories, `check
[asr|tts|vad]` returns exit code 0/1, and `pull gigaam-v4-ctc|gigaam-v4-rnnt|gigaam-v4-rnnt-stream|
gigaam-vad|silero-v5-6-ru|ru-vits|all [--dry-run] [--force] [--mirror URL]`
fetches pinned Hugging Face revisions (resumable, via `.part` and `rename`,
with size checks, SHA-256 for Silero/the local dictionary/archives and `kepler.json`) into
`~/.local/share/kepler/{asr,tts,vad}/`. The ASR 64-mel
matrix is embedded in the binary, so Python/numpy and `asr_export.py` are
not needed for installation; an explicit `KEPLER_ASR_MEL` or
`gigaam_v4_mel.f32` file still wins. The `gigaam-v4-rnnt` package installs
the encoder as `model.onnx` plus `decoder`/`joint` graphs and its own vocab;
`status`/`check --json` report the selected mode (`ctc`/`rnnt`), and an
installed RNN-T model is selected with
`KEPLER_ASR_ONNX=~/.local/share/kepler/asr/gigaam-v4-rnnt` (otherwise
discovery prefers `gigaam-v4-ctc`). The `gigaam-v4-rnnt-stream` package
(`Tdhdcd/gigaam-v4-rnnt-stream-int8-onnx@8bfa195d…`) ships one tar archive
pinned by size and SHA-256 (frontend/step/decoder/joint + `pieces.txt`),
extracts only the pinned regular members with per-member SHA-256 checks into
the package directory, and writes a manifest with `frontend`/
`future_context_ms`; `voice status|check --json` expose `streaming`,
`frontend` and `context_ms`. The `gigaam-vad` package
(`istupakov/gigaam-vad-onnx@17f30d12…`, `vad.onnx` 8 MB, `config.json`,
`vad.yaml`) provides native GigaAM-v4 VAD on the same 64-mel frontend and
ONNX executor; `voice check vad` reports readiness and
`KEPLER_VAD_ONNX`/`KEPLER_VAD_MANIFEST` override the path.
The streaming `VadStream` (sliding window, contiguous probabilities, early
endpoint) is checked with `tools/vad_probe --stream`.
The `silero-v5-6-ru` package (`aiparkmsg/silero-tts-v5_6_ru@e292af96…`, CC
BY-NC-SA 4.0) is the primary TTS: four CPU graphs (acoustic/duration/pitch/
vocoder), `ngram_core.onnx` and `silero_ru.json` pinned by size and SHA-256,
plus the local `data/silero_ngrams.tsv` dictionary shipped with the install;
`pull silero-v5-6-ru` (alias `tts`) installs 48 kHz speech with 5 voices
(`aidar`, `baya`, `kseniya`, `eugene`, `xenia`), selected by name or id via
`KEPLER_TTS_SPEAKER`, with stress, ё and homograph handling. VITS (`ru-vits`,
`mms_rus`) remains the fallback.
`tools/asr_native --info` prints the resolved
mode, helper graph paths and streaming context.

The same file can be fetched with the Hugging Face CLI:

```sh
pip install -U "huggingface_hub[cli]"

# change the include pattern for Q5_K_M / Q6_K / Q8_0 if you prefer
huggingface-cli download unsloth/Qwen3.5-0.8B-GGUF \
    --include "*Q4_K_M.gguf" --local-dir models
```

A 0.8B Q4_K_M file needs roughly 0.7 GB of VRAM for weights; CPU-only mode
works too (`--n-gpu-layers 0`).

## Run

```sh
# interactive chat
kepler chat -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf

# one-shot, raw prompt (no chat template)
chat -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf --raw --greedy \
     -p "The capital of France is" -n 32

# same via the wrapper: no REPL, answer only (or -f json for scripts)
kepler chat -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf -q -p "Hello!"

# OpenAI/Ollama-compatible HTTP server (stream and tools)
serve -m ~/models/Qwen3.5-0.8B-Q4_K_M.gguf --ctx 4096
```

Check the host and the chosen backend:

```sh
kepler doctor ~/models/Qwen3.5-0.8B-Q4_K_M.gguf
kepler info   ~/models/Qwen3.5-0.8B-Q4_K_M.gguf
```

Context defaults to **8192 tokens**, with `q8_0` K/V cache and tiled prefill
attention enabled. On a 2 GB card that leaves plenty of headroom. If you prefer to use
the free VRAM instead, `--ctx auto` (or `ctx = auto` in the config) picks the
largest context that fits after weights, state and the reserve (by default
5% of VRAM, clamped to 64..512 MB), then keeps an extra 5% margin for
allocation fragmentation:

```sh
kepler chat model.gguf --ctx auto
```

### Chat: modes and settings

`kepler chat` is a full-screen TUI in a terminal and a one-shot CLI (`-p`,
`-q`, `--format json`). Three modes switch with `--mode`, `/mode` or
`Shift+Tab`:

- `chat` — ordinary dialogue without tools;
- `agent` — local tools: files and search (`read_file`, `write_file`,
  `find_files`, `search_text`, `run_command`), web and browser (`web_search`,
  `fetch_url`, `read_page`), memory, sessions, reminders and the queue, office
  documents (`write_doc`, `write_report`), the Linux and Windows (Win32:
  windows, clipboard, input, audio, notifications, brightness, screenshots,
  media status) desktop, and vision (`view_image`, `screenshot`);
- `plan` — read-only: files, search, web, memory, sessions, reminders and safe
  checks, without writes or commands.

Writes, commands and desktop actions ask for confirmation; `--allow-tools`
removes prompts for scripts, `--auto` confirms only `ask` (never `deny`).
Rules are set with `policy <tool> <pattern> allow|ask|deny` in `chat.conf`,
via `/policy` or with `--policy`; the last matching rule wins. Without a TTY,
`ask` calls are denied unless allowed by `--allow-tools`, `--auto` or an
`allow` rule. The step limit is `--max-steps N`.

Headless agent one-shot for scripts:

```sh
kepler chat -m model.gguf --mode agent --allow-tools --max-steps 6 \
  -p "find the number in the notes and name it"
# stdout: only the final answer or JSON; the tool trace goes to stderr
```

Model, context and sessions:

- `/model [path]`, `/models`, `/ctx [N]` switch the model and context live;
  on failure the previous model/context are restored. `llama://host:port`
  connects an external llama.cpp, `kepler serve` a resident engine, and
  `cloud://...` a model via the local OFM gateway.
- `/sessions`, `/resume` — saved dialogs and KV snapshots; `/tab`, `/tabs` —
  tabs; `/compact` — manual context compaction (automatic at 75% of the window).
- In the TUI, model loading and generation run in the background: queue
  requests, interrupt with `Esc`/`Ctrl+C`/`/stop`, check `/status`; the journal
  survives restarts.
- Voice: `Ctrl+G` — streaming dictation into the input line, `--mic` — one
  voice turn, `--hands-free` — a wake-word + VAD loop; `Ctrl+T`/`/speak last`
  speak the last answer, `--speak-auto` speaks every reply. `--asr-list` shows
  recognisers.

Settings live in `~/.config/kepler/chat.conf` (`/set temp 0.6`, `/settings`,
`kepler chat --settings`); model and language are `/model` and `/lang`. MCP
servers for `agent` are configured in `~/.config/kepler/mcp.conf` (one line per
server: `name command` for stdio or `name http://host:port/path`); `/mcp`
shows status, `/mcp tools` lists tools. The LLM/ASR/TTS layout is set by
`place` or `--place`. If voice packages are missing, the first launch offers to
download them. Chat checks for updates (`/update`), while `--no-stats`, `--raw`,
`--greedy` and `--quiet` control output and generation.

Full details on tools, policies, sessions, reminders, the queue, MCP and voice:
[docs/kepler-cli.md](docs/kepler-cli.md).

### systemd user service

The optional [`contrib/kepler-serve.service`](contrib/kepler-serve.service)
runs the resident engine at login (`kepler serve start --foreground`,
`Type=notify`) and restarts it after a failure. The engine reports `READY=1`
to systemd once its port is open and `STOPPING=1` on shutdown. Select the
default model with `kepler use <model>` (or uncomment `ExecStartPost` in the
unit to preload it right after startup). Copy it into your user units
directory and adjust `--port`/`--ctx`/`--idle` in `ExecStart` if needed:

```sh
mkdir -p ~/.config/systemd/user
cp contrib/kepler-serve.service ~/.config/systemd/user/
${EDITOR:-vi} ~/.config/systemd/user/kepler-serve.service
systemctl --user daemon-reload
systemctl --user enable --now kepler-serve
```

The engine keeps the port open (11435 by default, so it does not clash with
Ollama), loads a model on demand, and unloads it after `--idle` seconds of
inactivity (`0` keeps it loaded). Manage it with `kepler serve status`,
`kepler serve start <model>`, `kepler unload` and `kepler use <model>`;
`systemctl --user stop kepler-serve` (or `kepler serve stop`) stops the whole
engine. Check its status and logs with
`systemctl --user status kepler-serve` and
`journalctl --user -u kepler-serve -f`. Replace an old unit that started
`serve -m ...` directly with this one: the port and model loading are now
owned by `kepler serve`.

To start the service after a reboot even when you are not logged in, enable
lingering once for your account:

```sh
loginctl enable-linger "$USER"
```

`serve` and the engine bind `127.0.0.1` by default. To expose them on the LAN,
set `host = 0.0.0.0` in `kepler.conf` or pass `--host 0.0.0.0`; only do that
on a trusted network and restrict the port with a firewall.

Local reminders have their own unit,
[`contrib/kepler-daemon.service`](contrib/kepler-daemon.service): it runs
`kepler daemon` (`Type=notify`, `WatchdogSec=120`, restarts after a failure)
and delivers due reminders and runs `kepler queue` tasks in the background
without an open terminal. Install it the same way:

```sh
cp contrib/kepler-daemon.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now kepler-daemon
```

The daemon reports `READY=1` once `daemon.lock` is held, sends `WATCHDOG=1`
including while sleeping between ticks, and `STOPPING=1` on exit; change the
poll interval in `ExecStart` (`--interval 10s`). `notify-send` delivers
notifications when a D-Bus session bus is available. Status and logs:
`systemctl --user status kepler-daemon`,
`journalctl --user -u kepler-daemon -f`.

## Bigger models than VRAM

When the model fits, the whole forward pass stays on the GPU. When it does
not, kepler-llm switches automatically between the largest layer suffix that
fits and a priority split: attention/GDN of every layer stays on the GPU, FFNs
are placed in the remaining VRAM, and any FFN that does not fit runs on the
CPU — no flags needed:

```sh
kepler run model.gguf

# or pin the split explicitly: keep the last N layers on the GPU
kepler run model.gguf --n-gpu-layers 20
```

The GPU still holds the LM head, so only the hidden state (plus the FFNs that
stayed on the host) crosses PCIe per token. On the 2 GB GT 740M a 2.2 GB f32
model runs with 20/24 layers on the GPU at 6.9 tok/s (Ollama: 5.5 tok/s on the
same machine).

## Features

- Hybrid Qwen3.5 forward: full attention + gated delta-net (GDN) layers.
- Gemma 4 text backbone (experimental, CPU): sliding/full attention with
  shared K/V, PLE, its native chat template and a tool-call DSL
  (`<|tool_call>`).
- Gemma 4 vision (experimental, CPU/GPU): a `gemma4v` tower (patch 48, 3×3
  average pooling, GELU projector) through a separate `mmproj`, with
  `<|image>`/`<image|>` markers; the encoder picks CPU or GPU from the patch
  grid (the card from 256 patch tokens, `KEPLER_VISION_GPU=1/0` forces it).
- Quantization: Q4_0, Q4_K, Q5_K, Q6_K, Q8_0 for matrices, F16/F32 for norms
  and other small tensors; GGUF tensor types are repacked into GPU-native
  layouts at load time.
- Whole model on GPU, CPU-only, or an automatic GPU+CPU layer split for
  models larger than VRAM (`--n-gpu-layers N` to pin it).
- Batched prefill, CUDA graphs per token, argmax LM head on device.
- KV cache in f16, Q8_0, Q6_0 (K+V) or Q4_0 (V); prefix snapshots for fast
  follow-up prompts. Q6_0 stores both K and V as 6-bit with one scale per 32
  values: ~14% fewer KV bytes than Q8_0, at a small prefill/decode cost and
  only on the GPU path (hd=256).
- Tokenizer, sampler, JSON grammar, embeddings.
- Native ONNX executor for TTS/ASR/vision on CPU and GPU (no onnxruntime, no
  Python): `kepler.json` manifests, model discovery, `tools/onnx_probe`,
  `tools/onnx_run`, and `make conform` against ONNX Runtime.
- Speech: native TTS on the same ONNX executor, no onnxruntime and no
  Python: Silero v5.6 (four CPU graphs, 48 kHz, 5 voices, stress/ё/homographs,
  RTF ~0.11 on an AVX CPU) and fallback VITS (`ru_vits`/MMS-TTS-RUS, RTF ~1.0 on a
  GT 740M). Spoken chat replies,
  `/v1/audio/speech` (wav/pcm, chunked), `tools/tts_native` (in the source
  tree). A new voice is added with a `kepler.json` manifest —
  [docs/model-manifest.md](docs/model-manifest.md).
- Recognition: native GigaAM-v4 CTC and RNN-T (encoder+decoder+joint, greedy
  transducer) with its own 64-mel frontend; the mel filterbank is embedded in
  the binary, so no Python/numpy side files are needed; on this card a 4.5 s
  phrase transcribes in about 1 s (CPU ~5 s), no onnxruntime. The tiny RNN-T
  decoder/joint graphs always run on CPU and use no VRAM. The
  `gigaam-v4-rnnt-stream` package provides true streaming RNN-T: stateful
  `frontend`/`step` caches and persistent decoder state process chunks of
  4×context mel frames (64 frames at 640 ms context); `AsrStream` publishes
  cumulative partials after each chunk and flushes the tail with the actual
  `feature_lengths` (steady CPU step ~0.5 s per 640 ms chunk, first chunk
  ~0.7 s while the weight cache is packed; 2.35 s phrase ~2.3–2.4 s). `Ctrl+G` in chat
  (streamed dictation), `--mic`/`--mic-file`, hands-free
  `--hands-free` (`/hands-free`, optional `--wake-word`, barge-in
  `--barge-in`),
  `/v1/audio/transcriptions` and `input_audio` in `/v1/chat/completions`,
  `tools/asr_native` (in the source tree). Native GigaAM-v4 VAD
  (`src/vad.c`, package `gigaam-vad`, `tools/vad_probe`) shares the 64-mel
  frontend (`src/gigaam_mel.c`), runs 10 s windows on a 40 ms grid and uses
  the hysteresis/20 s split/30 ms padding segmenter; on CPU 2.35 s of audio
  takes ~0.19 s and spans match onnx-asr. The streaming `VadStream` scores
  probabilities over a sliding 2000 ms window on an 80 ms hop and, after
  900 ms of energy silence, stops `--mic`/`--hands-free` capture when the
  400 ms tail stays below the negative threshold after speech (a pause after
  the bare wake word does not end the turn); this is earlier than the
  1600 ms `dict_silence` hang, while wake-gated turns fall back at 3000 ms.
  When capture starts with a large DC offset (an HDA/PipeWire thump),
  `audio_capture` mutes the first 260 ms, high-passes the input at 400 Hz
  and raises the gate until speech is confirmed; verify with
  `tools/vad_probe --stream` and `test_audio`.
- Vision: Qwen3.5-VL and (experimentally) Gemma 4 images via a
  separate `mmproj*.gguf` (our own encoders, no llama.cpp; preview).
  `chat --image photo.png --mmproj mmproj.gguf -p "what is this?"` (or
  `--image` with an installed vision model). `chat` picks a `mmproj` whose
  output width and architecture (`qwen3vl`/`gemma4v`) match the text model
  and suggests a matching model on a mismatch. The Qwen3.5-VL encoder
  chooses CPU or GPU from the patch grid (the card from 96 patch tokens;
  `KEPLER_VISION_GPU=1/0` forces the choice); patch embeddings replace
  `<|image_pad|>` with mrope row/column positions, and interleaved mrope
  (`rope_sections`) runs on both CPU and GPU, so a Qwen3.5 text model with
  images uses the selected backend. Large photos are downscaled to 131,072
  pixels, about 352×352 (override with `KEPLER_VISION_MAX_PIXELS`), and
  encoder attention runs in query blocks on GPU and CPU without a quadratic
  score buffer. The Gemma 4 encoder can use the GPU too
  (auto from 256 patch tokens, same `KEPLER_VISION_GPU`), while its text
  model still runs on the CPU path for images (`KLLM_CPU=1` is set only for
  a Gemma 4 mmproj); its embeddings sit between `<|image>` and `<image|>`
  without a pad token.
  In `agent` mode `view_image`, `screenshot` (including `target=active`) and
  native desktop tools (`open`, `volume`, `player`, `brightness`, `notify`,
  `find_files`, `search_text`, `fetch_url`, `web_search`, `read_page`, `browser_action`, `memory_save`, `memory_recall`, `memory_extract`, `schedule_add`, `schedule_list`, `schedule_cancel`, `queue_list`, `queue_add`, `queue_cancel`, `write_doc`, `write_report`, `system_info`, `list_processes`, `kill_process`,
  `list_windows`, `window`, `active_window`, clipboard, typing, keys, mouse)
  are available under the permission policy.
- Interactive chat with `chat`/`agent`/`plan` modes, local tools, MCP
  servers, automatic context compaction, session journal/`/resume`, remote
  llama.cpp engine support, a separate settings file, voice, mouse support
  and a desktop launcher.
- HTTP endpoints: `/api/generate`, `/api/chat`, `/v1/chat/completions`
  (stream, `tools`, images and `input_audio`), `/api/embed`,
  `/api/embeddings`, `/v1/embeddings`, `/v1/audio/transcriptions`,
  `/v1/audio/speech` (wav/pcm, chunked), `/v1/models`, `/api/tags`,
  `/api/ps`, `/api/version` (Ollama/OpenAI style), llama.cpp-compatible
  `/props`, `/tokenize`, `/completion` and path-based
  `/api/kepler/snapshot/save|load` for session KV snapshots; the
  `kepler serve` engine answers `/props` immediately from state/config and
  routes the other requests to the active model, and `kepler chat` attaches
  to the running engine automatically.
- No CUDA toolkit, no nvcc: PTX is generated by Python scripts and
  JIT-compiled by the installed driver; ONNX graphs run through the same
  executor on its own kernels.

## Status

**A working engine for old GPUs and a local assistant built on it, under
active development.** Not a release candidate, but not a demo either: it runs
real models on a 12-year-old laptop, with a voice and agent assistant built
around the engine.

What works today:

- Qwen3.5-0.8B/2B/4B in GGUF (Q4/Q5/Q6/Q8) on GPU, CPU, or hybrid when
  weights do not fit in VRAM; experimental Gemma 4 E2B (text, chat, tool
  calls and images via `mmproj`, including the GPU vision encoder) with the
  text path on CPU;
- `kepler serve` as the single owner of models and an OpenAI/Ollama-compatible
  endpoint for scripts and apps (control API, HTTP replica pool, KV snapshots);
- `kepler chat` with a responsive TUI, background loading, queue, tabs and a
  background session runtime, chat/agent/plan modes, model picker, history,
  settings, MCP tools, automatic context compaction, session journal/`/resume`
  and a remote llama.cpp engine; saved sessions, reminders, the task queue and
  the planner are also available from the CLI (`kepler sessions
  list|export|delete`, `kepler schedule ...`, `kepler planner ...`, `kepler
  queue ...`, `kepler daemon`, `--json`), and one-shot prompts can return a
  single JSON document (`kepler chat -p ... --format json --file ...`);
- native TTS/ASR (spoken replies, streamed `Ctrl+G` dictation, hands-free with
  a wake word and opt-in barge-in), a Qwen3.5-VL / Gemma 4 vision preview via
  `--image`, and agent tools for files, the web, documents, memory and the
  Linux desktop;
- the Windows port builds and passes the model-free suite in CI (MinGW-w64 +
  Wine and native MSVC): the platform seam covers paths, processes, sockets,
  threads, files and locks, and Win32 desktop tools are available to the
  assistant; there is no ready Windows archive or installer yet;
- quality gates: `make test` compares logits with llama.cpp, with separate
  tests for quants, offload, long context and HTTP; `make test-fast` runs the
  model-free suite (80 checks, including Windows CI and the ported
  `test_debug_cli`, `test_memory_cli` and `test_planner_settings` harnesses).

Where it is still rough:

- one GPU family (Kepler, sm_30) and a narrow model set are tested in depth;
  other cards and drivers may surprise you;
- the API, `chat.conf` format and flags may still change;
- voice and vision are previews: verified on Silero v5.6, `ru_vits`/MMS, GigaAM-v4,
  Qwen3.5-VL and Gemma 4, but there is no image or music generation yet, and
  vision has seen less testing than text; Gemma 4 text and audio are
  CPU-only for now (audio is library-only), although its vision tower
  already runs on the GPU; barge-in is opt-in, has no echo cancellation, and
  has not been tested on every speaker/microphone;
- there are no production guarantees: backups, output checks and your own
  tests remain your responsibility.

The project is moving, not frozen: CI builds it, runs the CPU tests and
`make memcheck`; recent work added the portable platform layer and
Windows/MSVC port, a native ONNX runtime, TTS/ASR and VAD, vision preview, the
full-screen chat, an engine with model control and a replica pool, tabs and a
background session runtime, hands-free voice mode, a scheduler daemon with a
task queue and web planner, agent tools, memory and native documents. The
current release is **v0.6.0**; see [docs/history.md](docs/history.md) for the
changelog and reproducible numbers.

Validated against llama.cpp tensor dumps on the same GGUF and prompt:

| model | CPU logits cosine | GPU logits cosine | greedy continuation |
|---|---:|---:|---|
| Qwen3.5-0.8B Q4_K_M | 0.99944 (int16: 0.99972) | 0.99970 | ` Paris.` |
| Qwen3.5-2B Q4_0 | 0.99867 | 0.99962 | ` Paris. The capital…` |

`test_matrix` 40/40, `test_fmt` all tensors OK. See
[docs/history.md](docs/history.md) and [docs/open-issues.md](docs/open-issues.md).

## Hardware compatibility

The reference target is a GT 740M (GK107, `sm_30`, driver 470). The engine is
not tied to that chip: the build probes the local GPU through `libcuda` and
targets its compute capability, without changing the C code. `KLLM_SM`
overrides the probe. Use `35` for Tesla K80, `50` for GTX 750 Ti, `52` for
GTX 960, `61` for GTX 1060 / 1080 Ti / P102-100 / P106, and `75`/`86` for
newer cards (with a matching newer driver). Only `sm_30` is validated on real
hardware here; reports from other cards are very welcome.

The main platform is Linux x86-64. The Windows port builds and passes tests
in CI (MinGW-w64 + Wine and native MSVC): five executables, the fast suite
(80 checks) and smoke scenarios with a synthetic CPU model; the `kl_platform`
seam covers paths, processes, sockets, threads, files and locks, and Win32
desktop tools cover the clipboard, `SendInput`, Core Audio, Shell_NotifyIcon,
WMI and GDI. There is no ready Windows archive or installation guide yet.
AMD, Intel and Apple GPUs are not supported — the engine talks to `libcuda`
and uses NVIDIA PTX.

On a multi-GPU host `kepler doctor` lists every CUDA device and marks the one
`KLLM_DEVICE` selects. By default one process drives one card (`--device N` or
`KLLM_DEVICE=N`). To use several cards as replicas of one model,
`kepler serve start --workers N --devices 0,1` spawns N `serve` backends
(round-robin pin via `KLLM_DEVICE`) and routes each request to the least busy
worker; `kepler serve status` reports `workers`/`worker_pids`/`worker_ports`
and `serve stop` gracefully stops all replicas. For one model across several
cards there is **layer split / pipeline**: `KLLM_DEVICES=0,1` partitions layers over
the listed devices (one CUDA context per slot), `KLLM_SPLIT=8,16` sets layer
boundaries explicitly, and without `KLLM_SPLIT` the plan is sized in
proportion to each card's free VRAM (works for mixed card sets). There is no
tensor parallelism: on Pascal/P102 without NVLink it is not planned. Repeating
an index (`KLLM_DEVICES=0,0`) creates virtual slots on one card for testing
the split path.

## Help the project

The project is open to contributions beyond GPU kernels. These are the areas
where help is most useful now; if something is missing from the list but you
see a gap, open an issue or ask in the chat.

| area | where it stands | what would help |
|---|---|---|
| Other NVIDIA GPUs | the `sm_XX` target is probed through `libcuda`; only Kepler `sm_30` is tested in depth | run `kepler doctor`, `make test-fast` and a model on Maxwell/Pascal/Turing/Ampere; send the card, driver, OS and result |
| Windows | the port builds and passes 80 checks in CI (MinGW/Wine, MSVC), with Win32 desktop tools | run reports from Windows, packaging and docs, remaining POSIX test harnesses |
| Other models | Qwen3.5 and experimental Gemma 4 | new families (Onyx, Llama, Mistral, dense Qwen3 and others), `kepler.json` manifests, logit tests |
| Chat, agent, API | TUI, chat/agent/plan modes, MCP, OpenAI/Ollama API | bug reports, tests, tools, TUI and documentation improvements |
| Voice and vision | TTS/ASR, hands-free, Qwen3.5-VL and Gemma 4 vision preview | testing on more hardware, new ONNX models and operators |
| No code needed | — | run reports, benchmarks, README/docs fixes, translations, questions and examples |

Not there yet: a ready Windows build, AMD/Intel/Apple GPU support, or a promise
that any model will work out of the box. If you want a small first step, send a
`kepler doctor` report from your GPU or fix an inaccuracy in the docs.

**Community:** the [kepler-llm chat in MAX](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY) (Russian-speaking) is the
place for questions, hardware reports, roadmap talks and first-PR help. Tasks
and bugs live in [issues](https://github.com/semenchikpaha/kepler-llm/issues);
rules and the checklist are in [CONTRIBUTING.md](CONTRIBUTING.md).

## Environment variables

| variable | meaning |
|---|---|
| `KLLM_CFG="Q6_K=2:4,Q4_K=4:4"` | per-format launch config (R:W) |
| `KLLM_CFG_SHAPE=off` | ignore the per-shape launch table |
| `KLLM_LAUNCH_PLAN=on\|off` | use the Kepler (sm_30) launch table on another card / disable the built-in table |
| `KLLM_AUTOTUNE=off` | do not load the autotuned launch-config cache |
| `KLLM_AUTOTUNE_FILE=FILE` | explicit autotune cache file instead of `~/.cache/kepler/autotune-<gpu>-<driver>-<sm>.json` |
| `KLLM_UNROLL=2` | k-unroll depth for generated PTX |
| `KLLM_QMOD=lu` | weight load cache modifier (`.lu`/`cg`/`cs`) |
| `KLLM_NOGRAPH=1` | disable the CUDA graph |
| `KLLM_PROF=1` / `2` | token time / per-stage profile |
| `KLLM_SM=30` | override the probed PTX target (`35`/`50`/`52`/`61`/`75`/`86`) |
| `KLLM_DEVICE=N` | CUDA device index to use (default 0) |
| `KLLM_DEVICES=0,1` | layer split over the device list: one slot (own CUDA context) per device; repeat an index (`0,0`) for virtual slots used in tests; boundaries auto-sized by VRAM |
| `KLLM_SPLIT=8,16` | explicit layer boundaries for `KLLM_DEVICES` (n-1 cuts for n slots, e.g. `12` for `0,0`) |
| `KLLM_NOPIPE=1` | disable layer-split pipelined prefill (keep the sequential stage handoff) |
| `KLLM_SPEC=ngram` | greedy speculative decoding with n-gram drafts (`1` is an alias): `rt_greedy`/`rt_feed` verify a draft in one batch (optional `KLLM_SPEC_CTX=N`, default 4; `KLLM_SPEC_K=N`, default 8; tokens are bit-identical to non-speculative decoding) |
| `KLLM_SM_PACK=N` | force `kernels/sm_<N>` instead of the card's own SM |
| `KLLM_KERNELS=DIR` | explicit kernel directory (disables SM pack selection) |
| `KLLM_CPU=1` | CPU only (planner-aware; outranks every other plan) |
| `KLLM_GPU_LAYERS=N` | layers kept on the GPU (`0` = CPU only) |
| `KLLM_STREAM=N` | host-RAM streaming: N layers resident in VRAM, the rest copied layer by layer from the model's existing host weight copies into two VRAM slots (all layers still run on the GPU); outranks `KLLM_GPU_LAYERS` |
| `KLLM_NO_STREAM=1` | disable the automatic streaming plan when the model does not fit VRAM (falls back to the CPU/GPU split); an explicit `KLLM_STREAM=N` still runs |
| `KLLM_HOST_RESERVE_MB=N` | host RAM kept free by the streaming planner (default 128) |
| `KLLM_HOST_BUDGET_MB=N` | override the `MemAvailable` reading used by the streaming planner |
| `KLLM_PREFILL_B=N` | CPU prefill chunk size (1..16) |
| `KLLM_GBATCH_B=N` | GPU prefill batch width, default 64 (1..64) |
| `KLLM_GBATCH=1/0` | force GPU batched prefill on/off |
| `KLLM_CPU_ACCURATE=1` | use the exact int16 CPU GEMV path |
| `KLLM_CPU_NO_SIMD=1` | force the scalar CPU dot path (no SSE4.1/SSSE3) |
| `KLLM_HEADER_TIMEOUT=N` | total seconds allowed to read HTTP headers (default 30) |
| `KLLM_BODY_TIMEOUT=N` | total seconds allowed to read an HTTP body (default 120) |
| `KLLM_QUEUE_MAX=N` | `serve` request queue size (8, max 32; excess requests get 503 immediately) |
| `KLLM_QUEUE_TIMEOUT=N` | seconds a `serve` request may wait in the queue (60; 0 disables the timeout) |
| `KLLM_PREWARM=asr,tts,vision` | `serve` preloads the listed optional engines after being idle (off by default; `all` selects all three) |
| `KLLM_PREWARM_IDLE_MS=N` | milliseconds of quiet before idle prewarm starts (default 5000) |
| `KLLM_HEAD_Q4=1` | Q4_0 copy of the tied LM head (opt-in, −137 MB VRAM) |
| `KLLM_DIET_Q4=ffn_down,...` | Q4_0 for the listed tensors on the GPU only (off by default) |
| `KLLM_CHAT_PREFIX=0` | disable the shared system+tools cache between chat sessions |
| `KLLM_CHAT_PREFIX_DIR=DIR` | prefix cache directory (default `~/.cache/kepler/prefix`) |
| `KLLM_CHAT_SNAP=0` | do not write the KV snapshot next to the journal (`/resume`) |
| `KLLM_CHAT_SNAP_EVERY=N` | turns between snapshots (default 4) |
| `KLLM_CHAT_ENGINE=0` | do not attach `chat` to a running `kepler serve` engine; run in-process |
| `KLLM_MODEL=PATH` | default model for `chat`/`serve` |
| `KEPLER_CONFIG=FILE` | alternate `kepler.conf` path |
| `KEPLER_PLACE=auto\|voice_gpu\|voice_cpu\|llm_cpu\|sequential` | LLM/ASR/TTS device placement |
| `KEPLER_RAM_BUDGET_MB=N`, `KEPLER_VRAM_BUDGET_MB=N` | `serve` resident-pool budgets |
| `KEPLER_ENGINE_WORKERS=N`, `KEPLER_ENGINE_DEVICES=0,1` | engine replica count (1..8) and CUDA device list for round-robin pinning (default one unpinned worker; `--devices` without `--workers` sets workers to the number of entries) |
| `KLLM_CHAT_CONFIG=FILE`, `KLLM_CHAT_LOG_DIR=DIR` | chat config path and session journal directory |
| `KEPLER_TABS_DIR=DIR` | where `tabs.state` lives (default: beside the session journals) |
| `KEPLER_CHAT_BIN=PATH` | `chat` executable for background queue tasks and the session worker (default: sibling `chat`) |
| `KLLM_UPDATE_CHECK=0` | do not check GitHub for new releases on chat start |
| `KEPLER_UPDATE_URL=URL` | alternate release feed URL for the update check |
| `KLLM_MCP_CONFIG=FILE` | `mcp.conf` path |
| `KLLM_ENGINE_PORTS=8080,18081` | ports scanned for remote llama.cpp engines |
| `KEPLER_CLOUD_URL=URL` | base URL of an OpenAI-compatible cloud gateway (default OFM `http://127.0.0.1:18900/v1`) |
| `KEPLER_CLOUD_KEY=KEY` | cloud gateway key (defaults to OFM `forwardKey`) |
| `KEPLER_PDF_FONT=FILE` | TrueType font path for `write_doc`/`write_report` PDF output (defaults to DejaVu Sans and other system fonts) |
| `KEPLER_PDFTOPPM=FILE` | `pdftoppm` path for rendering scanned PDFs in `read_file` (default from PATH) |
| `KEPLER_PDF_RENDER=0` | disable scanned PDF rendering in `read_file` |
| `KEPLER_OCR_HELPER=FILE` | OCR helper path (`tesseract`) for scanned PDFs in `read_file` (default from PATH) |
| `KEPLER_OCR_LANG=LANG` | OCR language(s) for scans, e.g. `rus+eng` (default: tesseract default) |
| `KEPLER_PDF_OCR=0` | disable OCR for scanned PDFs in `read_file` (pages remain images for vision) |
| `KEPLER_CDP_URL=URL` | loopback CDP endpoint for `read_page` (default `http://127.0.0.1:9222`) |
| `KEPLER_WEB_SEARCH_URL=URL` | `web_search` URL template with `{query}` (default DuckDuckGo Lite HTML; SearXNG JSON with `format=json` works too) |
| `KEPLER_WEB_CACHE=0` | disable the `$XDG_CACHE_HOME/kepler/web` page cache and offline `fetch_url`/`web_search` mode |
| `KEPLER_MEMORY_DIR=DIR` | built-in memory directory (default `$XDG_DATA_HOME/kepler/memory` or `~/.local/share/kepler/memory`) |
| `KEPLER_MEMORY_EMBED=0` | disable hybrid semantic memory recall (default `auto`) |
| `KEPLER_EMBED_URL=URL` | full OpenAI-compatible `/v1/embeddings` URL (otherwise the local engine from `KEPLER_ENGINE_PORT`/`engine.json`) |
| `KEPLER_EMBED_MODEL=NAME`, `KEPLER_EMBED_API_KEY=KEY` | embedding model and bearer token (never passed in argv) |
| `KEPLER_EMBED_PREFIXES=auto\|1\|0`, `KEPLER_EMBED_MIN_SIM=0.75` | `query: `/`passage: ` prefixes (auto for e5) and semantic cosine threshold |
| `KEPLER_TTS_ONNX=PATH`, `KEPLER_TTS_GPU=1/0` | TTS model path and backend |
| `KEPLER_SCHEDULE_SPEAK=1` | speak fired reminders in `schedule run`/`daemon` |
| `KEPLER_ASR_ONNX=PATH`, `KEPLER_ASR_NATIVE=0` | ASR model path; force the `kepler-asr` bridge |
| `KEPLER_ASR_GPU=1/0`, `KEPLER_VISION_GPU=1/0` | ASR and vision backend (CPU/GPU) |
| `KEPLER_VISION_MMPROJ=PATH` | default vision projector |
| `KEPLER_VISION_MAX_PIXELS=N` | pixel cap for Qwen3.5-VL photos before encoding (default 131072) |
| `AUDIO_OUT_CMD=CMD` | PCM playback command (tests or a custom player) |

The full list of variables, `kepler.conf`/`chat.conf` keys and model paths is
in [docs/kepler-cli.md](docs/kepler-cli.md).

## Python

`python/kepler` is a ctypes wrapper over the same `libkepler.so` (no
extension module, no build step):

```python
import sys; sys.path.insert(0, "python")
from kepler import Model, device_info

print(device_info())                # card 0: name, SM, VRAM
with Model("model.gguf", n_ctx=4096) as m:
    with m.session(n_ctx=2048) as s:
        print(s.generate("The capital of France is", max_tokens=16))
```

Set `KEPLER_LIB` to an installed `libkepler.so`; in a build tree it is found
automatically. After `make install`, add `$(PREFIX)/lib/kepler-llm/python` to
`PYTHONPATH` (and `$(PREFIX)/lib/kepler-llm/lib` to `LD_LIBRARY_PATH` if the
prefix is not a system one). `make python-test` runs the CPU-only checks.

## C++

`include/kepler.hpp` is a header-only C++17 wrapper over the same C API. The
handles are move-only and errors throw `kepler::Error` carrying the
`kl_status` code:

```cpp
#include <kepler.hpp>

kepler::Model model("model.gguf");
kepler::Session s(model);
auto ids = s.encode("The capital of France is");
std::string out = s.generate(ids, kepler::sample_params(0.0f), 16);

s.set_timeout(5000);        // 0 disables the deadline
s.cancel();                 // from another thread or the token callback
std::string be = s.backend(); // "cpu" | "cuda" | "hybrid"
kl_caps caps = kepler::device_caps(0);
```

`make test` runs `tests/test_kepler_cpp` (no GPU or model required), and
`make install` ships the header next to `kepler.h`. `make memcheck` runs the
fast CPU tests under valgrind (used in CI; install valgrind to run it locally).

## Documentation

| file | contents |
|---|---|
| [docs/kepler-cli.md](docs/kepler-cli.md) | CLI, config, voice, vision, API |
| [docs/beginner.ru.md](docs/beginner.ru.md) | step-by-step beginner guide (Russian) |
| [docs/libkepler.md](docs/libkepler.md) | C/C++/Python library API |
| [docs/architecture.md](docs/architecture.md) | decode step, memory, graph, profile |
| [docs/model-manifest.md](docs/model-manifest.md) | `kepler.json`: pipeline and edges as data |
| [docs/formats.md](docs/formats.md) | quant formats, internal layouts, byte budget |
| [docs/target-model.md](docs/target-model.md) | what the engine reads from GGUF |
| [docs/acceptance.md](docs/acceptance.md) | correctness gates before any tok/s claim |
| [docs/ptx-kepler.md](docs/ptx-kepler.md) | sm_30 / PTX / driver 470 pitfalls |
| [docs/open-issues.md](docs/open-issues.md) | known defects and roadmap |

## Contributors

Fixes, tests, benchmarks and hardware reports come from the community; the
list is in [CONTRIBUTORS.md](CONTRIBUTORS.md).

## Contributing

Contributions are welcome — not only kernels, quant formats and old-driver
workarounds, but also platform/Windows work, models and multimodality, the chat
and CLI, agent tools, HTTP, tests, documentation and hardware reports. Start
with [Help the project](#help-the-project), then see
[docs/open-issues.md](docs/open-issues.md) and
[docs/extending.md](docs/extending.md). To discuss a task or ask for advice,
use the [community chat in MAX](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY). Before a PR, read
[CONTRIBUTING.md](CONTRIBUTING.md) (in Russian): it covers build and test
commands, PR expectations, review before merge and style rules. Correctness
gates come before performance numbers.

## License

MIT — see [LICENSE](LICENSE). Same spirit as llama.cpp: use it,
embed it, fork it, ship it, and send improvements back.
