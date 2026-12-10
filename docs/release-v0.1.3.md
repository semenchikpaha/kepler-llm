# kepler-llm v0.1.3 — CPU prefill at parity and a bigger KV cache

**2026-12-10**

This release is about the CPU path and about fitting more context into the
same VRAM. On the reference laptop, CPU-only prefill now matches llama.cpp
on the same GGUF, and a paired Q6 KV cache buys about 14% more context at a
small prefill cost. GPU decode is unchanged.

## CPU prefill

The whole CPU prefill path was rebuilt around wider batches and SIMD:

- projections run in a layer chunk of 16 tokens, with the int8 GEMV kernel
  staying at 8 rows to avoid register spills;
- activations are quantised once per layer chunk and reused by every
  projection that reads the same input;
- AVX1 GEMV, fused GDN state passes, head-outer GDN over the chunk,
  batched attention by KV group, vectorised silu/softmax and a specialised
  conv1d;
- AVX2 kernels are compiled in and selected at runtime, but only the AVX1
  and SSE4.1 paths have been measured on real hardware here.

0.8B Q4_K_M, 4 threads, CPU only (`tools/bench --prompts 128,512 --gen 32`):

| | prefill p128 | prefill p512 | prefill p1024 | decode |
|---|---:|---:|---:|---:|
| kepler-llm | 28.6–29.1 tok/s | 28.1–28.4 | 27.1–27.2 | 10.1–10.4 |
| llama.cpp, same host | 27.9 | 25.1 ± 2.1 | 26.5 | 7.7 |

CPU prefill is at parity or slightly ahead; decode is about 1.3× faster.
These are numbers from one Ivy Bridge laptop, not a general claim.

## Q6 KV cache

`kv_type = q6_0` (or `KLLM_KV_K=3 KLLM_KV_V=3`) stores both K and V as
6-bit values with one f32 scale per 32 elements. It uses the same format
and kernel path for both caches:

- 14% fewer KV bytes than Q8_0 on 0.8B (5376 vs 6240 bytes/token);
- 4B with 8 layers on the GPU grows from 126k to 144k context before the
  planner falls back to CPU;
- quality: attention output cosine vs f16 is 0.99988 at 300–3001 keys, and
  the PTX kernel matches the CPU reference of the same format to 1.000000.

The cost is real: on 0.8B, prefill drops from 99.6 to 82.0 tok/s (−18%)
and decode is within noise (−2%). Q6 is therefore an option for "more
context, slower reading", not the default; Q8_0 stays the default and the
numerical reference. It requires `head_dim=256`; other models fall back to
Q8 automatically.

On the partially offloaded 4B model the extra capacity costs almost
nothing in speed, because that path is limited by weights rather than KV
traffic.

## Install

Source installs now compile the non-dispatched code with `-march=native`
automatically, because the binary runs on the machine that built it.
`KEPLER_NATIVE=0` opts out. The redistributed prebuilt archive is still
built for the SSE4.1 baseline and never needs a compiler. Runtime AVX2 /
AVX-512 selection is unaffected.

## Fixes and internals

- The CPU int8/256 GEMV kept its integer subscale tables in the original row
  order while Qwen3.5's attention q|gate matrix was deinterleaved per head.
  CPU and hybrid runs therefore read the wrong subscales for `attn_q`; full
  GPU runs were unaffected. The tables are now permuted with the rows, and
  `test_gemv_cpu_b` compares the int8 kernel against the exact int16 path so
  this cannot regress silently.
- The prepared-activation prefill path used the wrong per-row offset for the
  output and for the q8_K integer sums when a 16-token chunk was split into
  two 8-row GEMV passes, so the second half of a chunk was computed with
  another row's data. Both offsets are now applied, and a one-row batch is
  left to the single-row path instead of entering the worker dispatch.
- The batched prefix used the vectorised SiLU for the gated SSM norm while
  the token-sequential path still called `expf`. The two hybrid-prefill arms
  then diverged enough for `test_prefill_hyb` to miss its logits gate. Both
  paths now use the same elementwise kernel, and batched and sequential
  prefixes are bit-identical on the 0.8B model.
- The KV planner, GPU allocator, runtime accounting and snapshot sizes now
  share one format description (`include/kv_fmt.h`), which also fixes two
  Q6 accounting holes (K was counted as Q8, and snapshot sizes omitted the
  per-32 scales).
- The PTX generator lost several large verbatim copies (Q6 K/V quantise and
  pack, the Q8/Q6 V tail, warp reductions). Generated PTX is byte-identical
  apart from its source hash.
- `kepler_version()` is now tied to the Makefile version instead of a stale
  hard-coded string.

## Verification

`make test` on the 0.8B model: exit 0 (matrix, batched GEMV, attention,
GDN, snapshot, embedding, prefill and offload checks). `make lint`: 152
kernels, 0 failures. Q6 additionally passed `test_attn_q8` at
300/511/1024/3001 keys, `test_prefill_b` (cos 0.999999 at n=201) and
`test_snapshot` at H=24. CPU gates: `test_decode_cpu` 84/0 on AVX1 and
SSE4.1, `test_gemv_cpu_b` bitwise against the exact int16 path,
`make baseline` builds. AVX2 and AVX-512 paths remain unverified on real
hardware.
