# kepler-llm v0.1.2 — tool calling and honest memory

**2026-12-08**

This release makes the server usable by an agent: it speaks the OpenAI
tool-calling dialect, and a 4B model no longer drags the machine into swap.
Inference speed is unchanged; see [README.md](../README.md) and
[docs/history.md](history.md) for the measured numbers.

## Tool calling

`POST /v1/chat/completions` accepts a `tools` array and returns
`tool_calls` in both the streamed (SSE) and non-streamed body:

- the whole tool block is parsed before anything is sent, so a call is
  emitted once and only when it is complete;
- `finish_reason` is `tool_calls` when a call was produced, `stop` when the
  model ended on its own, and `length` when `max_tokens` or the context
  ended the reply;
- assistant `tool_calls` and `tool` results in the history are rendered back
  into the prompt, so the next turn reads as a real dialogue;
- `tool_choice:"none"` disables tools for one request;
- an oversized prompt returns `413` with the actual token count instead of
  being silently truncated.

The dialect is detected from the rendered tokenizer template
(`--chat-mode auto`): ChatML markers select the Qwen form, everything else
falls back to a neutral JSON form. Both Qwen3.5 models tested here use
ChatML.

## Memory

`qw_load` repacks every layer on the host, and the GPU upload used to keep
those host copies after the weights were in VRAM. They are now released for
offloaded layers: metadata needed by the planner stays, the data does not.

| 4B Q4_K_M, ctx 2048, 14 GPU / 18 CPU | before | after |
|---|---:|---:|
| RSS after requests | 4.04 GB | 3.16–3.26 GB |
| peak `VmHWM` | 4.15 GB | 3.74 GB |
| swap during an agent run | 4.25 GB | 0 |

The remaining difference from llama.cpp on the same model (about 1.9 GB)
comes from the internal weight layout: Q5_K and Q6_K are stored as one byte
per weight plus separate scales, so a 2.55 GB file becomes 3.53 GB in RAM.
That trade is deliberate — it is what the SIMD kernels run on.

`KLLM_KEEP_HOST=1` keeps the old behaviour for CPU-reference debugging.

## Fixes

- A failed upload no longer leaves the allocated VRAM behind; the automatic
  planner can fall back to a smaller number of GPU layers in the same run.
- A repeat request whose prompt exactly matches the cached prefix no longer
  returns `500 generation failed` (prefill with `n = 0` is skipped).
- The snapshot cache now stores and restores the logits of the last prompt
  token, in the device buffer and in the host mirror read by the sampler;
  before, the first token after a restore came from the previous reply.

## Verification

`make test` on the 0.8B model: exit 0 (matrix 40/40, `test_longrun`
cos ≥ 0.999999, `test_offload` and `test_snapshot` clean, the expected
`PREFIX XFAIL` in `test_prefill_hyb`). `tests/test_serve_tools.py` on the
4B model at ctx 2048: every stream, body, history, `stop`, `length` and
`413` check passes.
