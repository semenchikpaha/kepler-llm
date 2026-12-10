# kepler-llm v0.1.0 — experimental preview

**2026-12-03**

> **Historical snapshot.** This page describes the `v0.1.0` tag. The prefill
> numbers and the `B=2` limitation below belong to that build; later
> optimizations raised prefill to ~93–95 tok/s. Current figures are in
> [README.md](https://github.com/semenchikpaha/kepler-llm/blob/main/README.md)
> and [docs/history.md](history.md).

The first tagged release. kepler-llm runs Qwen3.5 GGUF models on NVIDIA Kepler
(sm_30) GPUs through `libcuda` and hand-written PTX. It does not need a CUDA
toolkit, `nvcc`, or Vulkan: the 470 driver JIT-compiles the kernels at startup.

This is an experimental preview, not a product. The engine is verified against
llama.cpp and the test suite is green on the reference machine, but the API and
model support may change. Keep backups and check important output.

## What is in the box

- **Qwen3.5 hybrid inference** — gated delta-net layers plus attention, read
  straight from GGUF (Q4_K, Q5_K, Q6_K, Q8_0 and friends).
- **CLI chat** — `kepler chat`, with a chat template, system prompt, `/ctx`,
  `/model`, `/save`, `/reset`, and streaming stats.
- **HTTP server** — `kepler serve` with Ollama-style `/api/chat`,
  `/api/generate`, `/api/tags`, `/api/show`, `/api/embed`, and
  OpenAI-compatible `/v1/chat/completions` (stream and non-stream).
- **Real CPU + GPU split** — a model larger than VRAM keeps the largest suffix
  of layers on the GPU and runs the rest on the CPU. The LM head stays on the
  GPU, so a token crosses PCIe once.
- **No AVX2/FMA requirement** — the default host build is SSE4.1 + AVX; the
  default PTX target is `sm_30`. Newer cards can be selected with `KLLM_SM`.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

Or from a checkout:

```sh
make -j"$(nproc)"
make install
```

Requirements: Linux x86-64, a working NVIDIA driver (470 on Kepler), `gcc`,
`make`, `python3`, and a Qwen3.5 GGUF model. A 0.8B Q4_K_M file fits in 2 GB of
VRAM with an 8192-token context (`q8_0` K/V, tiled prefill attention).

## Verified performance

Reference machine: Core i3-3217U (2C/4T, no AVX2/FMA), 8 GB RAM, GeForce GT
740M 2 GB, Ubuntu 26.04.1, kernel `7.2.6-070206-generic`, NVIDIA `470.256.02`,
GCC 15.2. Qwen3.5-0.8B Q4_K_M:

| path | prefill | decode |
|---|---:|---:|
| `kepler chat`, chat template, ctx 2048 | 31.6 tok/s | 19.3 tok/s |
| `/api/chat`, ctx 2048 | 32.1 tok/s | 19.5 tok/s |
| `/api/generate`, raw, ctx 2048 | 30.2 tok/s | 19.7 tok/s |
| decode-only ceiling, ctx ≈ 0, CUDA graph | — | **21.4 tok/s** |

The 21.4 tok/s figure is the decode-only ceiling at near-zero context with the
CUDA graph enabled; a real chat at ctx 2048 lands at 19.3–19.7 tok/s. Against
llama.cpp on the same laptop, the ceiling is 21.4 vs ~9.5 tok/s (Vulkan) and
8.12 tok/s (CPU, 4 threads). Generation is ~2× faster in every configuration.

Prefill needs two numbers, not one. With stock `ubatch 512`, Vulkan on Kepler
collapses to ~7 tok/s at ~1k tokens (and to 3.8 at pp256): 28.4 vs ~7. With a
hand-set `-ub 64`, the same llama.cpp reaches 61.4 tok/s and beats kepler-llm's
28.4.
The reason is that kepler-llm currently does batched prefill with B=2.
Wide batched prefill is a known limitation and the next step.

Other configurations:

| configuration | decode |
|---|---:|
| Qwen3.5-2B Q4_0, fully on GPU | 10.3 tok/s |
| 2.2 GB f32 model, 20/24 layers on GPU | 6.9 tok/s (Ollama: 5.5) |
| 0.8B Q4_K_M, CPU only | 6.7 tok/s |

The LM head (248320×1024) runs at 22.1 GB/s, about 90% of the measured
24.6 GB/s memory ceiling.

## Correctness gates

- Cosine vs llama.cpp: 0.8B CPU `0.99944` (int16 `0.99972`), GPU `0.99970`;
  2B CPU `0.99867`, GPU `0.99962`.
- Greedy decode matches llama.cpp on the reference prompt (` Paris.`).
- `make test` green: `test_matrix` 32/32, `test_fmt` all tensors OK.
- The published `install.sh` was tested from a clean `$PREFIX`, and the
  installed binary finds its kernels from any working directory.
- CI builds the project on every push to `main`.

## Known limitations

- Only the `qwen35` architecture is supported. Dense Qwen3, Llama and other
  GGUF families are not implemented yet.
- The HTTP server is single-threaded: while one request generates, other
  requests wait in the accept backlog. A client that disconnects mid-stream
  stops generation, so it does not block the next request.
- The 0.8B model is weak at multi-turn dialogue (it may forget a name from the
  history); 2B handles the same test correctly. This is a model limitation.
- Deep testing is limited to Kepler `sm_30`. Other targets (`sm_35`, `sm_50`,
  `sm_52`, `sm_61`, `sm_75`, `sm_86`) build, but have not been verified here.
- Linux x86-64 only; there is no Windows or macOS build.

## Documentation

- [README](https://github.com/semenchikpaha/kepler-llm/blob/main/README.md) — English overview and benchmarks.
- [README.ru.md](https://github.com/semenchikpaha/kepler-llm/blob/main/README.ru.md) — русская версия.
- [INSTALL.md](https://github.com/semenchikpaha/kepler-llm/blob/main/INSTALL.md) — install, configuration, troubleshooting.
- [docs/beginner.ru.md](https://github.com/semenchikpaha/kepler-llm/blob/main/docs/beginner.ru.md) — пошаговая инструкция для новичков.
- [docs/architecture.md](https://github.com/semenchikpaha/kepler-llm/blob/main/docs/architecture.md) — decode step, memory, profile.
- [docs/acceptance.md](https://github.com/semenchikpaha/kepler-llm/blob/main/docs/acceptance.md) — correctness gates.
- [docs/open-issues.md](https://github.com/semenchikpaha/kepler-llm/blob/main/docs/open-issues.md) — known defects and roadmap.
