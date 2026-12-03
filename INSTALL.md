# Installing kepler-llm

> **Absolute beginner?** There is a Russian step-by-step guide with terminal
> basics, driver setup, model download and first chat:
> [docs/beginner.ru.md](docs/beginner.ru.md).

kepler-llm is a from-source project. There are no prebuilt binaries: the build
generates PTX kernels for your target GPU and compiles a small C runtime. You
do **not** need the CUDA toolkit, `nvcc`, Vulkan or a C++ compiler.

> **Experimental status.** The engine works and its forward pass is verified
> against llama.cpp, but it is not a product: the CLI/API may change and only
> one GPU family has been tested deeply. Keep backups.

Reference setup used for the benchmarks: Ubuntu 26.04.1 LTS, mainline kernel
`7.2.6-070206-generic`, a custom DKMS build of NVIDIA `470.256.02`, GCC 15.2,
Core i3-3217U + GeForce GT 740M (2 GB). A stock Ubuntu 22.04 install with the
distribution's 470 driver is the easier path; the custom build is only needed
when a very new kernel no longer accepts the stock package.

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
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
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
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | PREFIX=/usr/local sh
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
ctx = 8192               # or `auto` to fit the remaining VRAM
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

Set `ctx = auto` (or pass `--ctx auto`) to size the context from free VRAM at
startup. The planner already reserves `reserve_mb` for the driver; auto mode
subtracts another 5% for allocator fragmentation. The default is a fixed
8192-token context with `q8_0` K/V and flash attention enabled.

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
`make SM=61` (or `KLLM_SM=61 make`). `make lint` shows which kernel fails.

**Driver 470 does not build on kernel 6.15 or newer.** The stock 470 package
predates those kernels, so `dkms` fails on renamed/removed kernel APIs. Use the
community patch sets (Fedora/Debian packaging by Joan Bruguera Mico and Andreas
Beckmann) and build the module with DKMS:

```sh
sudo dkms add nvidia/470.256.02
sudo dkms build nvidia/470.256.02 -k "$(uname -r)"
sudo dkms install nvidia/470.256.02 -k "$(uname -r)"
```

This is the setup used for the reference machine (Ubuntu 26.04, kernel 7.x). A
working patch table and the exact build steps are in
[this write-up](https://gist.github.com/skyne/fa150c6e4b025903a2dc0d34d1d9065f).
The easier path is still an older LTS whose 470 package matches its kernel.

**`nvidia-smi` works, but CUDA fails with error 802.** Some Kepler cards
(GTX 770 and similar early GK104 boards) hit a known false-positive in the 470
userspace library: the resource manager returns status 2 during `cuInit`, which
`libcuda.so` treats as fatal. The driver module is fine at that point. There is
a well-known five-byte patch to `libcuda.so.470.256.02` that turns that branch
into success; it is unofficial and modifies a proprietary binary, so keep a
backup and read the full write-up first:
[Resurrecting Kepler on kernel 7.x](https://dev.to/skyne/resurrecting-kepler-getting-modern-llms-running-on-a-gtx-770-kernel-7x-4na).
The GT 740M used as the reference here does not need the patch — stock
`libcuda.so.470.256.02` works.

**`graphs unavailable; running eagerly`.** CUDA graph capture is optional. If
the driver cannot capture or instantiate the per-token graph (for example when
VRAM is nearly full), the engine keeps running the same kernels eagerly and
prints this warning once. It is not an error; set `KLLM_NOGRAPH=1` to silence
it deliberately.

**`kepler` cannot find kernels.** Run the real binary from
`$PREFIX/lib/kepler-llm/bin`, or reinstall. The lookup is relative to the
resolved executable: `bin/../kernels`.

**Out of VRAM.** Lower the context (`--ctx 4096`), use a smaller quantization,
or force CPU/partial offload:

```sh
kepler run <model.gguf> --ctx 4096 --n-gpu-layers 0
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
