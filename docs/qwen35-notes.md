# Qwen3.5 implementation notes for other engineers

Not about this engine's internals — this is what a port (llama.cpp, MLX,
vLLM, a fork of any of them) has to know about the architecture, as found
while writing a from-scratch forward pass against the graph in
`Qwen3.5-4B-Q4_K_M.gguf`. Everything here was checked against the reference
*talker* (`tools/llama-talker`), llama.cpp's word order and real weights, not
assumed.

## 1. Block order matters

A "transformer block" in Qwen3.5 is not always attention + FFN. The model is
hybrid: some layers run full attention, the rest run a gated delta-net (GDN)
recurrence. Which is which comes from `{arch}.full_attention_interval`:

    attn_indices   = { i : (i + 1) % interval == 0 }        // 4B: 3, 7, …, 31
    linear_indices = all others                             // 4B: 0,1,2, 4,5,6, …

The four attention layers at the end of the 4B model (28..31) are not a
separate stack — they are just the last four full-attention block indices.
A port that reads `full_attention_interval` and forgets that the *last* layer
is in the pattern gets subtly worse logits, not an error.

## 2. GDN layer, exact shapes

Per GDN layer, with `h` hidden, `nk` key heads, `nv` value heads,
`dk` head dim, `each nv/nk` value heads per key head:

    qkv   = X Wqkv                     -> nk*dk + nk*dk + nv*dk
    z     = X Wz                       -> nv*dk          (gate)
    a,b   = X Wab                      -> 2*nv
    q,k,v = split(qkv)
    q,k   = l2norm(q), l2norm(k)
    beta  = sigmoid(b)
    g     = -softplus(a) * exp(A_log)  (per value head, A_log learned)
    s     = decay(g) applied to S      (per value head, in exp domain)
    S    += beta * k^T (v - S k)       (rank-1 update; S is {dk, dk})
    y     = S q                        (per value head)
    y     = y * silu(z)
    out   = y Wo

Two details that cost real time to debug:

* `g` is computed **per value head** from `a` and `A_log`, not per channel.
  Setting `A_log = 0` (or ignoring it) gives plausible output that drifts.
* The decay is applied to `S` *before* the rank-1 update and is `exp(g)` —
  the recurrence is `S_t = exp(g_t) S_{t-1} + beta_t k_t (v_t - S_{t-1} k_t)`.
  Doing the update first shifts every later layer.

The conv state is a short causal convolution (`conv_kernel` taps) over `qkv`,
applied before the norm. In the checkpoint it is stored as a single tensor
per layer, not as `conv_q / conv_k / conv_v`.

## 3. Head layout

Attention is GQA with `n_head` query heads and `n_head_kv` key/value heads,
`head_dim` for both. Qwen3.5 uses the **Qwen3 rotary layout**, i.e. the
interleaved pairs layout (RoPE applied to (x0,x1), (x2,x3)…), not the
half-split (GPT-NeoX) layout that Qwen2 used. If you copy a Qwen2 attention
kernel and change the shapes, you get the interleaved convention and then
"surprisingly bad" output — this is the classic porting bug.

`rope_theta` is `{arch}.rope_theta` (1e6 for 4B). There is no partial RoPE.

## 4. Tied embeddings and `output.weight`

The 4B checkpoint ties the embedding table to the LM head: there is no
`output.weight`, and the head is `X @ embed.T`. A loader must accept the
missing tensor and reuse `token_embd.weight`. A larger untied checkpoint
carries `output.weight` with its own type, so read the tensor's own type
rather than assuming one file-wide head layout.

## 5. Tokenizer and chat template

* Vocabulary is BPE with the Qwen3.5 merges; `tokenizer.ggml.add_bos_token` is
  false. Do not prepend BOS.
* The model ships a Jinja chat template in `tokenizer.chat_template`. Use it
  verbatim (llama.cpp's `--jinja`). The template's own `<tool_call>` format is
  what the model was trained on for function calling: tools go into a system
  block, a call is `<tool_call>\n<function=NAME>\n<parameter=K>\nV\n</parameter>\n</function>\n</tool_call>`,
  and a result comes back as a user turn holding `<tool_response>…</tool_response>`.
  A hand-written "reply with JSON" prompt (the OpenAI-style implicit format)
  produces much worse calls on the 4B.
* `enable_thinking=false` closes the reasoning block as
  `<think>\n\n</think>\n\n`; leave it on and the model writes a rationale first.
  Reasoning and answer are separated only by that block: text before
  `</think>` is reasoning, text after is the answer.

## 6. GGUF specifics

* Architectures with the same graph share tensor names; the metadata key
  `general.architecture` is `qwen35` and every hyperparameter is under
  `qwen35.*`.
* The `full_attention_interval` key exists only on hybrid checkpoints. When it
  is absent, treat every layer as attention.
* Quant files may contain a `qwen35.rope.*` block; the per-layer attention
  only needs `rope_theta` and `full_attention_interval`.

## 7. What "correct" looks like

A useful acceptance test for a port: greedy-decode the same 64-token
continuation from the same prompt with exactly the same tokenizer, and compare
with llama.cpp token by token. Agreement for the first 32 tokens on a Q4_K
file is the normal target (quantization noise can flip a token later). If the
first tokens differ, the order of operations in some layer differs; if they
agree for 5–10 tokens and then diverge, the sampler settings (temperature 0
still has ties) are the first suspect, then KV cache type.

For the GDN half in isolation, feed `X = 0` for one layer and check that the
state decays monotonically toward zero; a non-decaying state means `A_log`
was dropped or `g` applied after the update.
