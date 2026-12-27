# KeplerAI (kepler-llm) v0.6.2 — voice and vision perception, Q4_K/Q6_K SoA-8 GPU kernels, Windows CI fixes

**2026-12-28**

v0.6.2 follows v0.6.1 with speaker profiles and native voice embeddings, Silero VAD v5 and stronger microphone/ASR filtering, the tiered camera perception stack with `kepler vision`, `kepler face`, presence-aware reminders and the `view_camera` tool, plus SoA-8 GPU kernels for Q4_K and Q6_K. The project remains a 0.x preview.

## Voice and speakers

- Native CAM++ speaker embeddings, clustering and `kepler voice enroll/speakers/forget` manage private speaker profiles. Dialog turns can enrol speakers automatically, keep speaker-scoped memory with an adaptive centroid, and enforce the `--voice` / `voice_only` captured-speech access gate.
- Native Silero VAD v5 with the required ONNX `Log` and reflect-`Pad` ops, ASR confidence checks, VAD speech windows and spoken-echo filtering, phrase filter, echo detection, gain normalisation, energy segmentation and quiet-microphone normalisation.

## Vision, faces and camera

- Tiered perception packages and `kepler vision`: YuNet/SFace via the native ONNX runtime, a private `0600` face-profile book with `kepler face enroll/identify/forget/role/transfer`, presence store, tracking worker, synthetic/ffmpeg capture with a latest-frame ring, and ONNX `MaxPool`/`Resize`/`PRelu`/`DepthToSpace`/`Dropout` plus fast `Conv2d`.
- Presence and known-face hints are fused into the per-turn user message for voice turns while keeping the system prompt byte-stable. Speaker-targeted reminders defer until the speaker appears; `kepler daemon --camera` owns the perception worker.
- `view_camera` captures one fresh 640x480 frame under cooldown/sliding-window budgets, returns an ephemeral BMP to the existing image/VLM path, and scrubs the temporary frame from history and journal.

## GPU and inference

- Q4_K and Q6_K use SoA-8 row-interleaved GPU layout: `gemv_{q4k,q6k}_soa8_R8W4` for B=1, shared-memory B=2..8 (`R=2 W=32`), and `gemm_tile_{q4k,q6k}_soa8` for B=64. VRAM bytes equal the row-major upload (`K % 256 == 0 && Mp % 8 == 0`); rollback via `KLLM_NO_Q4K_SOA`, `KLLM_NO_Q6K_SOA`, or `KLLM_NO_SOA=1`. Streamed layers remain row-major.
- Qwen2/Qwen2.5 on CPU and GPU with a no-think chat template; Q5_0/Q5_1 rows transcode to the Q8 layout; Gemma 4 GPU-resident quantized layer GEMVs and LM head.

## Windows and CI

- Windows CLI links include the vision and face sources; camera source validation happens before ffmpeg lookup; `kl_cond_wait_until` uses the QPC monotonic clock deadline; portable temporary directories and environment handling keep the perception and SoA tests building under MinGW and MSVC. Whole-file reads share delete access and atomic replacement retries transient sharing conflicts, so concurrent presence reads no longer drop worker snapshots on Windows.

## Verification

- `make test-fast` — **94/94** model-free checks passed; the same suite passed on MinGW/Wine, including `test_perception` and a concurrent atomic-replacement check in `test_platform`.
- `tests/test_soa` — **38 checks, 0 failures** across Q4_0/Q4_K/Q6_K for B=1, B=2..8, B=64 tile and row-major rollback.
- Strict `-Werror -fsyntax-only -std=gnu11` on changed files, `make baseline` (SSE2), and `git diff --check` are clean.
- `tools/lint_ptx` accepts all 18 new SoA-8 PTX kernels with no local memory; `test_gemv_b` (B=2 and B=64) and `test_prefill_b` pass.
- `make release-tarball` builds `kepler-llm-linux-x86_64.tar.gz` whose `VERSION` and pkg-config metadata report `0.6.2`.
