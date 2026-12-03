# Installing kepler-llm

kepler-llm is a from-source project. There are no prebuilt binaries: the build
generates PTX kernels for your target GPU and compiles a small C runtime. You
do **not** need the CUDA toolkit, `nvcc`, Vulkan or a C++ compiler.

## Requirements

- Linux x86-64.
- An NVIDIA GPU supported by the installed driver. Kepler (`sm_30`) is the
  primary target; newer cards work with `KLLM_SM=...`.
- The NVIDIA driver and `libcuda.so` (driver 470 works on Kepler).
- `gcc` (or another C99 compiler), `make`, `python3`.
- A GGUF model with `general.architecture = qwen35` (for example a Qwen3.5
  quantization). Models are not bundled.

CPU-only mode is available with `--n-gpu-layers 0` / `KLLM_CPU=1`; it does not
need a working GPU at runtime.

## One-command install

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/master/install.sh | sh
```

This clones the repository into a temporary directory, builds it, and installs
into `~/.local`:

| path | contents |
|---|---|
| `~/.local/bin/kepler` | manager / launcher |
| `~/.local/bin/chat` | terminal chat |
| `~/.local/bin/serve` | HTTP API server |
| `~/.local/lib/kepler-llm/bin/` | the real binaries |
| `~/.local/lib/kepler-llm/kernels/` | generated PTX kernels |

The binaries are symlinked into `~/.local/bin`, and resolve their kernels from
`../kernels` next to the real executable — so they work from any directory.

For a system-wide install:

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/master/install.sh | PREFIX=/usr/local sh
```

If `~/.local/bin` is not on your `PATH`, add it:

```sh
echo 'export PATH="$HOME/.local/bin:$PATH"' >> ~/.profile
. ~/.profile
```

## Manual install from a checkout

```sh
git clone https://github.com/semenchikpaha/kepler-llm.git
cd kepler-llm
make -j"$(nproc)"
make install                 # PREFIX=~/.local by default
```

`make install` does the same layout as `install.sh`. To build only the
binaries: `make`. To check every PTX kernel is valid for the installed driver:
`make lint`. To run the correctness tests: `make test`.

If you run `./install.sh` from inside a checkout, it builds that checkout
instead of downloading a second copy.

## Get a model

The default model directory is `~/models`. Put any compatible GGUF there, or
set another directory:

```sh
kepler config init
kepler config set model.dir /data/models
kepler list
```

Example download (Unsloth Qwen3.5 quantizations):

```sh
pip install -U "huggingface_hub[cli]"
huggingface-cli download unsloth/Qwen3.5-0.8B-GGUF \
    --include "*Q4_K_M.gguf" --local-dir ~/models
```

You can also pass a path directly:

```sh
kepler chat ~/models/Qwen3.5-0.8B-Q4_K_M.gguf
kepler run  ~/models/Qwen3.5-0.8B-Q4_K_M.gguf
```

## First run

```sh
kepler doctor                 # driver, VRAM, CPU threads, context fit
kepler list                   # models in the configured directory
kepler chat <model.gguf>      # interactive chat
kepler serve <model.gguf>     # OpenAI/Ollama-compatible API on :11435
```

`kepler` without arguments opens a small command overview. The standalone
`chat` and `serve` binaries accept `-m PATH` / `--model PATH`, or the
`KLLM_MODEL` environment variable.

## Configuration

Configuration lives in `~/.config/kepler/kepler.conf` (or
`$KEPLER_CONFIG`). Useful keys:

```ini
[model]
dir = /home/you/models
file = Qwen3.5-0.8B-Q4_K_M.gguf
ctx = 2048
n_gpu_layers = -1       # -1 = auto, 0 = CPU only
backend = auto

[runtime]
threads = 0             # 0 = auto

[sampling]
temperature = 0.7
top_k = 20
top_p = 0.8
min_p = 0.0

[server]
host = 127.0.0.1
port = 11435
```

Use `kepler config show`, `kepler config set <key> <value>` and
`kepler config path`.

## Updating

Re-run `install.sh`, or in a checkout:

```sh
git pull
make -j"$(nproc)"
make install
```

## Troubleshooting

**`libcuda.so` not found / GPU not usable.** Install or repair the NVIDIA
driver. The build itself does not need a GPU; CPU mode is still available:

```sh
KLLM_CPU=1 kepler chat <model.gguf>
```

**PTX fails to load on an old driver.** The default target is `sm_30` with PTX
the 470 driver accepts. For a newer card, rebuild with, for example,
`KLLM_SM=61 make`. `make lint` shows which kernel fails.

**`kepler` cannot find kernels.** Run the real binary from
`$PREFIX/lib/kepler-llm/bin`, or reinstall. The lookup is relative to the
resolved executable: `bin/../kernels`.

**Out of VRAM.** Lower the context (`--ctx 2048`), use a smaller quantization,
or force CPU/partial offload:

```sh
kepler run <model.gguf> --ctx 2048 --n-gpu-layers 0
```

`kepler doctor <model.gguf>` prints the memory plan and a suggested context.

**The model is not recognised.** The architecture must be `qwen35` (hybrid
attention + gated delta-net, as in Qwen3.5). `kepler info <model.gguf>` prints
the parsed metadata.

## Uninstall

```sh
make uninstall               # from the checkout, with the same PREFIX
# or:
rm -rf ~/.local/lib/kepler-llm
rm -f ~/.local/bin/{kepler,chat,serve,engine,tokenize}
```

---

Русская версия README: [README.ru.md](README.ru.md). Кратко: `./install.sh`
или `make && make install`, модели кладутся в `~/models`, запуск —
`kepler chat <model.gguf>`.
