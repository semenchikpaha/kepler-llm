# KeplerAI (kepler-llm) v0.6.0 — portable platform layer, Windows support and hardening

**2026-12-25**

v0.6.0 follows v0.5.0 with a portable platform layer, native Windows builds and
test coverage in CI, Win32 desktop tools, GPU prefill optimizations and a broad
set of parser, IPC and release-safety fixes. The project remains a 0.x preview.

## Portable platform layer

- `include/kl_platform.h` and `src/kl_platform.c` centralize paths, app
  directories, temp files, atomic writes, file locks, directory listings,
  process capture/spawn/pipes, local sockets and TCP, threads, mutexes and
  condition variables, clocks, signals, dynamic libraries, environment and
  random bytes. Production code in `src/` and `tools/` and portable tests use
  the seam instead of direct POSIX calls.
- Portable compiler shims (`include/kl_compat.h`, `include/kl_atomic.h`) drop
  GNU-only extensions from portable code (`__attribute__`, `typeof`,
  `__int128`, VLAs, GNU atomics).

## Windows and MSVC

- MinGW-w64 CI: strict syntax check of all sources, tools and tests (`295`
  files), cross-building the five production executables and the combined
  `testsuite.exe`, then running the fast suite (`80` checks) under Wine/Xvfb
  plus production smoke tests with a synthetic CPU model (including paths with
  spaces and Cyrillic).
- MSVC CI: `/std:c11 /Zs` syntax check, native build and link of the five
  executables and `testsuite.exe`, Windows smoke tests and the fast suite
  (`80` checks) on `windows-latest`; portable `test_debug_cli`,
  `test_memory_cli` and `test_planner_settings` harnesses now run on Windows.
- UTF-8 Windows paths, argv and environment through wide Win32 APIs and
  `include/kl_win_paths.h`; native `%APPDATA%`/`%LOCALAPPDATA%` locations for
  config, sessions, runs, memory, queue, schedules and caches; `cmd.exe /c` for
  `run_command`; loopback fallback for local sockets; WinMM `waveIn`/`waveOut`
  audio capture and playback; Win32 scheduler notifications and
  `proc`/`power`/`net` event sources; `AUDIO_OUT_CMD` still overrides playback.
- CPU ISA detection via CPUID/OSXSAVE under MSVC; SSE4.1 quantized GEMV and
  repack kernels in `qfmt`; AVX/AVX2 GEMM kernels in `gemm_f32`, and the
  AVX/AVX2 paths in `qfmt`, `forward_cpu.c` and `onnx_exec_cpu*.c`, emitted
  as out-of-line `__declspec(noinline)` helpers so VEX code cannot leak into
  the SSE2 dispatcher. The SSE4.1 `MatMulInteger` fast path is guarded by the
  runtime ISA check under MSVC; the GNU inline-assembly step stays
  GCC/clang-only.
- Win32 desktop tools: `active_window` and `window
  list/focus/close/next/prev` (`EnumWindows`, `SetForegroundWindow`,
  `PostMessageW(WM_CLOSE)`), `open` (`ShellExecuteW`), `type_text`/`press_key`/
  `mouse` and media keys (`SendInput`), `player status` through PowerShell/
  WinRT SMTC, UTF-8 clipboard, volume through Core Audio
  (`IMMDeviceEnumerator`/`IAudioEndpointVolume`), notifications through
  `Shell_NotifyIconW`, brightness through PowerShell WMI, and desktop/active
  window screenshots through GDI `BitBlt` with a built-in PNG writer.
- Missing Windows devices/backends return concrete errors: audio endpoint
  unavailable, Explorer tray or WMI brightness absent, no active SMTC media
  session, and Windows self-update (no archive/installer yet).

## Architecture and diagnostics

- Per-slot GPU launch state, card profiles and autotune cache; trusted
  data-only card-profile overlays; kernel candidate selection from manifests;
  launch-shape validation through resolved plans.
- Weight, activation and KV format contracts, cold-path operation contracts,
  `kepler.json` manifest schema diagnostics, and `kepler debug
  formats|ops|providers|manifest|resolve` commands.
- Contributor guide expanded across chat, CLI, agent tools, HTTP services and
  the platform layer.

## Performance

- Tile GEMM from PR #11 (flamesugar): `BK_S=16` split shared memory (four
  blocks per SM), pure-LOP zero-I2F weight unpack and `grid.y` L2 reuse.
- Batched norm/add/silu and GDN prefill kernels (`gdn_r8`, `gdn_prep_b`,
  hoisted conv/L2-norm): up to 2.28x on GDN prefill.
- Prefill gate/up scratch buffers alias attention buffers once attention
  output is dead, reducing GPU memory use.

## Hardening and fixes

- `serve` rejects local image paths and strips injected image markers.
- Strict JSON primitives, malformed-array checks and growth guards; GGUF and
  tokenizer unaligned-safe parsing, thread-local scanner state and bounds
  checks.
- Close-on-exec descriptors and exec handshakes, bounded file/HTTP/process
  capture, and release updater pinned to the target tag with checksum
  verification.
- Windows file locks use only a high byte so file payload stays readable;
  session journals and queues use binary LF mode; UTF-8 clipboard round-trips
  on Windows.

## Verification

- `make test-fast`: **80/80** model-free checks passed.
- CI jobs `build`, `baseline`, `windows-mingw` (Wine fast suite + smoke) and
  `windows-msvc` (native fast suite + smoke) are green.
- Strict `-Werror -fsyntax-only` compiles, `make mingw-check` (`295` files)
  and `git diff --check` are clean.
- `make release-tarball` builds `kepler-llm-linux-x86_64.tar.gz` whose
  `VERSION` and pkg-config metadata report `0.6.0`.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

or from a checkout:

```sh
make -j"$(nproc)" && make install
kepler chat
```

The prebuilt archive remains `kepler-llm-linux-x86_64.tar.gz` with
`SHA256SUMS`. Windows binaries are built and tested in CI from source; a
prebuilt Windows archive and installation guide are not part of this release.

## Known limits

- No ready Windows archive or installer yet, so Windows self-update reports a
  clear unsupported error. Brightness depends on WMI support, media status on
  PowerShell/WinRT SMTC, notifications need Explorer, and volume needs an audio
  render endpoint.
- GPU validation remains centered on Kepler (`sm_30`); AMD, Intel and Apple
  GPUs are not supported.
- Models and voice/vision packages are not bundled in the archive;
  `mp3/opus` and ZAC-1 audio inputs remain future work.
