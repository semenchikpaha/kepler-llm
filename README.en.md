# KeplerAI (kepler-llm)

[Русский](README.md) · **English**

**KeplerAI** is a local AI engine for older NVIDIA Kepler GPUs (`sm_30`,
including the GT 740M) and CPUs. On top of it runs a voice and agent
assistant: local LLMs (GGUF: Qwen3.5, dense Qwen3, Gemma 4), speech recognition and
synthesis (GigaAM-v4, Silero TTS), vision (preview), documents, memory, a
scheduler and desktop tools for Linux and Windows. Inference stays local,
with no cloud; the network is used only by web tools. No CUDA toolkit,
`nvcc`, Vulkan or onnxruntime is needed — just an NVIDIA driver with
`libcuda` (or the CPU path).

> **Status: active development (0.x).** Kepler (`sm_30`) and a handful of
> GGUF quants are tested in depth; the API and config format can still
> change. Fine for personal experiments and small jobs; for production, test
> your own models and workflows first. Detailed benchmarks and checks are in
> [docs/guide.en.md](docs/guide.en.md) and [docs/history.md](docs/history.md).

> **Reports needed:** from other NVIDIA GPUs and from real Windows machines
> running the preview archive. Send results to [GitHub
> Issues](https://github.com/semenchikpaha/kepler-llm/issues) or the [MAX
> community chat](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY).

## Quick start

### Linux x86-64

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
kepler pull qwen3.5-0.8b      # ~533 MB; other models: kepler pull --list
kepler chat
```

The installer uses the prebuilt release archive when available or builds
from source otherwise. Set `KEPLER_PREBUILT=0` to force a source build, or
`PREFIX=/usr/local` for a system-wide install. Only `curl`/`tar` are needed
for the archive, or a C compiler, `make` and `python3` for a source build.
Details, the driver on a modern kernel, updates and troubleshooting are in
[INSTALL.md](INSTALL.md); a beginner walkthrough (in Russian) is in
[docs/beginner.ru.md](docs/beginner.ru.md).

### Windows x64 (preview)

Releases include a preliminary `kepler-llm-windows-x86_64.zip`. Unpack it
preserving `bin\`, `kernels\` and `data\`, then run from PowerShell:

```powershell
.\kepler-llm-windows-x86_64\bin\kepler.exe doctor
.\kepler-llm-windows-x86_64\bin\kepler.exe chat C:\models\model.gguf
```

This is a preview without an installer or self-update: CI builds it and runs
the fast suite and smoke tests (MinGW-w64 + Wine and native MSVC), but it has
not been tried on a wide range of real Windows machines yet. **Please send
reports** (Windows version, CPU/GPU and driver, command, full error output
and `kepler.exe doctor`) to [GitHub
Issues](https://github.com/semenchikpaha/kepler-llm/issues) or the [MAX
community chat](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY).
Instructions, limits and the report template are in `README-WINDOWS.md`
inside the archive.

### From source

```sh
git clone https://github.com/semenchikpaha/kepler-llm.git
cd kepler-llm
make -j"$(nproc)"
make install
```

## What is included

- **Engine:** a C/PTX runtime over `libcuda` with its own PTX kernels and
  GGUF loader; Qwen3.5-0.8B/2B/4B, experimental dense Qwen3 (GPU/CPU/hybrid) and Gemma 4; GPU, CPU or a
  hybrid split for models larger than VRAM; Q4_0/Q4_K/Q5_K/Q6_K/Q8_0 quants,
  f16/Q8_0/Q6_0/Q4_0 KV cache, batched prefill and CUDA graphs.
- **Assistant:** `kepler chat` — a full-screen TUI with
  `chat`/`agent`/`plan` modes, tabs, background tasks, MCP, history and
  `/resume`; local tools for files, search, web/browser, documents, memory,
  sessions, reminders and the task queue.
- **Server:** `kepler serve` — an OpenAI/Ollama-compatible API (chat,
  embeddings, audio), replica pools and model control; `kepler planner` /
  `daemon` — scheduler, task queue and dashboard.
- **Voice and vision:** native TTS (Silero v5.6, VITS fallback), ASR
  (GigaAM-v4 CTC/RNN-T), VAD, hands-free with wake word and barge-in,
  Qwen3.5-VL and Gemma 4 vision preview — on our own ONNX runtime, without
  onnxruntime or Python.
- **Desktop:** Linux and Windows (Win32: windows, clipboard, input, audio,
  notifications, brightness, screenshots, media status) under the tool
  policy.
- **Platforms:** Linux x86-64 is primary; the Windows port builds and passes
  tests in CI; prebuilt Linux and preview Windows archives are in releases.
- **Room to grow:** the provider seam `include/device_provider.h` lets future
  AMD/Intel/Apple GPU backends and other accelerators plug in without
  reworking the engine.

## Documentation

- [INSTALL.md](INSTALL.md) — install, update, troubleshooting.
- [docs/beginner.ru.md](docs/beginner.ru.md) — step-by-step beginner guide
  (in Russian): driver, model, first chat.
- [docs/guide.en.md](docs/guide.en.md) — detailed guide: why the project,
  benchmarks, installation, models and `kepler pull`, running, chat modes,
  systemd, large models, all features, status, environment variables,
  Python and C++.
- [docs/kepler-cli.md](docs/kepler-cli.md) — CLI and HTTP API reference.
- [docs/architecture.md](docs/architecture.md),
  [docs/formats.md](docs/formats.md),
  [docs/model-manifest.md](docs/model-manifest.md),
  [docs/ptx-kepler.md](docs/ptx-kepler.md),
  [docs/libkepler.md](docs/libkepler.md) — architecture, formats, manifests,
  PTX and the library.
- [docs/open-issues.md](docs/open-issues.md) — known limits and plans;
  [docs/history.md](docs/history.md) — changelog and benchmarks;
  [CONTRIBUTING.md](CONTRIBUTING.md) — how to help.

## Help the project

The project is open to any useful PR: a new backend (AMD GPU, CPU, NPU, Mac),
a model or format, a bug fix, an optimization, or an improvement to the
chat, CLI, API, tools, tests or documentation. You do not need to be a CUDA
expert — send what you would like to build: we will review the commits and
run the tests, then merge if everything is fine or help polish it and merge.
Reports from other NVIDIA GPUs and from real Windows machines are also very
welcome (the easiest start is `kepler doctor` and [GitHub
Issues](https://github.com/semenchikpaha/kepler-llm/issues) or the [MAX
community chat](https://max.ru/join/thrZ7gxAAC96pGKUqR_1bMNo417DUMh7VZRB-PrJiSY)).
Details, rules and a checklist are in [CONTRIBUTING.md](CONTRIBUTING.md).

## Contributors and license

Contributors are listed in [CONTRIBUTORS.md](CONTRIBUTORS.md). The project is
released under the [MIT](LICENSE) license.
