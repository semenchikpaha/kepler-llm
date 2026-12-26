#!/usr/bin/env python3
"""Write a tiny synthetic qwen35 GGUF for CPU smoke tests.

The model has one full-attention layer (E=32, F=64, one head) and a byte-level
GPT-2 vocabulary, so it needs no external weights and can be loaded by both
POSIX and Windows builds. Smoke tests write it into a temporary directory and
generate a token on CPU in milliseconds.
"""
import os
import struct

BYTE_TO_UNICODE = {}


def _init_byte_map():
    if BYTE_TO_UNICODE:
        return
    direct = (list(range(ord("!"), ord("~") + 1)) +
              list(range(0xA1, 0xAC + 1)) +
              list(range(0xAE, 0xFF + 1)))
    codepoints = list(direct)
    n = 0
    for byte in range(256):
        if byte not in direct:
            codepoints.append(256 + n)
            n += 1
    for byte, cp in zip(direct + [b for b in range(256) if b not in direct],
                        codepoints):
        BYTE_TO_UNICODE[byte] = chr(cp)


def _w8(f, value):
    f.write(struct.pack("<Q", value))


def _w4(f, value):
    f.write(struct.pack("<I", value))


def _wstr(f, text):
    data = text.encode("utf-8")
    _w8(f, len(data))
    f.write(data)


def _wkv_u32(f, key, value):
    _wstr(f, key)
    _w4(f, 4)
    _w4(f, value)


def _wkv_f32(f, key, value):
    _wstr(f, key)
    _w4(f, 6)
    f.write(struct.pack("<f", value))


def _wkv_bool(f, key, value):
    _wstr(f, key)
    _w4(f, 7)
    f.write(bytes([1 if value else 0]))


def _wkv_str(f, key, value):
    _wstr(f, key)
    _w4(f, 8)
    _wstr(f, value)


def _wkv_arr_u32(f, key, values):
    _wstr(f, key)
    _w4(f, 9)
    _w4(f, 4)
    _w8(f, len(values))
    for value in values:
        _w4(f, value)


def _wkv_arr_str(f, key, values):
    _wstr(f, key)
    _w4(f, 9)
    _w4(f, 8)
    _w8(f, len(values))
    for value in values:
        _wstr(f, value)


def _f16(value):
    if value == 1.0:
        return 0x3C00
    if value == 2.0:
        return 0x4000
    return 0


def _write_q8(f, rows, cols, value):
    scale = struct.pack("<H", _f16(value))
    blocks = cols // 32
    for _ in range(rows):
        for _ in range(blocks):
            f.write(scale)
            f.write(b"\x01" * 32)


def _write_f32(f, count, value):
    f.write(struct.pack("<f", value) * count)


def _align32(n):
    return (n + 31) & ~31


def write_tiny_qwen35(path, context_length=2048):
    """Write a deterministic single-layer qwen35 GGUF to `path`."""
    _init_byte_map()
    emb, ffn, head_dim = 32, 64, 32
    qdim, kdim = head_dim * 2, head_dim
    tokens = [BYTE_TO_UNICODE[b] for b in range(256)]
    tokens += ["<|eos|>", "<|bos|>"]
    tokens += [f"<|extra{i}|>" for i in range(30)]
    vocab = len(tokens)
    token_types = [1] * 256 + [3] * 32

    tensors = []

    def add(name, ndim, dim0, dim1, typ, rows, cols):
        nbytes = rows * (cols // 32) * 34 if typ == 8 else rows * cols * 4
        tensors.append([name, ndim, [dim0, dim1], typ, nbytes, 0])

    add("token_embd.weight", 2, emb, vocab, 8, vocab, emb)
    add("output.weight", 2, emb, vocab, 8, vocab, emb)
    add("output_norm.weight", 1, emb, 0, 0, 1, emb)
    add("blk.0.attn_norm.weight", 1, emb, 0, 0, 1, emb)
    add("blk.0.post_attention_norm.weight", 1, emb, 0, 0, 1, emb)
    add("blk.0.attn_q.weight", 2, emb, qdim, 8, qdim, emb)
    add("blk.0.attn_k.weight", 2, emb, kdim, 8, kdim, emb)
    add("blk.0.attn_v.weight", 2, emb, kdim, 8, kdim, emb)
    add("blk.0.attn_output.weight", 2, kdim, emb, 8, emb, kdim)
    add("blk.0.attn_q_norm.weight", 1, head_dim, 0, 0, 1, head_dim)
    add("blk.0.attn_k_norm.weight", 1, head_dim, 0, 0, 1, head_dim)
    add("blk.0.ffn_gate.weight", 2, emb, ffn, 8, ffn, emb)
    add("blk.0.ffn_up.weight", 2, emb, ffn, 8, ffn, emb)
    add("blk.0.ffn_down.weight", 2, ffn, emb, 8, emb, ffn)

    offset = 0
    for tensor in tensors:
        tensor[5] = offset
        offset = _align32(offset + tensor[4])

    kv = [
        (_wkv_str, "general.architecture", "qwen35"),
        (_wkv_u32, "qwen35.embedding_length", emb),
        (_wkv_u32, "qwen35.block_count", 1),
        (_wkv_u32, "qwen35.feed_forward_length", ffn),
        (_wkv_u32, "qwen35.attention.head_count", 1),
        (_wkv_u32, "qwen35.attention.head_count_kv", 1),
        (_wkv_u32, "qwen35.attention.key_length", head_dim),
        (_wkv_u32, "qwen35.rope.dimension_count", head_dim),
        (_wkv_f32, "qwen35.rope.freq_base", 10000.0),
        (_wkv_f32, "qwen35.attention.layer_norm_rms_epsilon", 1e-6),
        (_wkv_u32, "qwen35.ssm.conv_kernel", 4),
        (_wkv_u32, "qwen35.ssm.inner_size", emb),
        (_wkv_u32, "qwen35.ssm.state_size", 4),
        (_wkv_u32, "qwen35.ssm.time_step_rank", 1),
        (_wkv_u32, "qwen35.ssm.group_count", 1),
        (_wkv_u32, "qwen35.full_attention_interval", 1),
        (_wkv_u32, "qwen35.context_length", context_length),
        (_wkv_str, "general.name", "tiny-test"),
        (_wkv_str, "tokenizer.ggml.model", "gpt2"),
        (_wkv_arr_str, "tokenizer.ggml.tokens", tokens),
        (_wkv_arr_str, "tokenizer.ggml.merges", []),
        (_wkv_arr_u32, "tokenizer.ggml.token_type", token_types),
        (_wkv_u32, "tokenizer.ggml.eos_token_id", 256),
        (_wkv_u32, "tokenizer.ggml.bos_token_id", 257),
        (_wkv_bool, "tokenizer.ggml.add_bos_token", False),
    ]

    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as f:
        f.write(b"GGUF")
        _w4(f, 3)
        _w8(f, len(tensors))
        _w8(f, len(kv))
        for fn, key, value in kv:
            fn(f, key, value)
        for name, ndim, dims, typ, _nbytes, off in tensors:
            _wstr(f, name)
            _w4(f, ndim)
            for dim in range(ndim):
                _w8(f, dims[dim])
            _w4(f, typ)
            _w8(f, off)
        pos = f.tell()
        f.write(b"\x00" * (_align32(pos) - pos))
        data_start = f.tell()
        for name, _ndim, dims, typ, nbytes, off in tensors:
            while f.tell() < data_start + off:
                f.write(b"\x00")
            if name == "token_embd.weight":
                _write_q8(f, vocab, emb, 1.0)
            elif name == "output.weight":
                _write_q8(f, vocab, emb, 2.0)
            elif typ == 8:
                _write_q8(f, dims[1], dims[0], 1.0)
            else:
                _write_f32(f, nbytes // 4, 1.0)
    return path


def write_tiny_llama(path, context_length=256):
    """Write a small Llama-compatible dense GGUF without external weights."""
    _init_byte_map()
    emb, ffn, head_dim = 32, 64, 32
    vocab = 288

    def q8_bytes(rows, cols):
        return rows * (cols // 32) * 34

    tokens = [BYTE_TO_UNICODE[b] for b in range(256)]
    tokens += ["<|eos|>", "<|bos|>"]
    tokens += [f"<|extra{i}|>" for i in range(30)]
    token_types = [1] * 256 + [3] * 32
    tensors = [
        ["token_embd.weight", 2, [emb, vocab], 8, q8_bytes(vocab, emb), 0],
        ["output.weight", 2, [emb, vocab], 8, q8_bytes(vocab, emb), 0],
        ["output_norm.weight", 1, [emb, 0], 0, emb * 4, 0],
        ["blk.0.attn_norm.weight", 1, [emb, 0], 0, emb * 4, 0],
        ["blk.0.ffn_norm.weight", 1, [emb, 0], 0, emb * 4, 0],
        ["blk.0.attn_q.weight", 2, [emb, head_dim], 8, q8_bytes(head_dim, emb), 0],
        ["blk.0.attn_k.weight", 2, [emb, head_dim], 8, q8_bytes(head_dim, emb), 0],
        ["blk.0.attn_v.weight", 2, [emb, head_dim], 8, q8_bytes(head_dim, emb), 0],
        ["blk.0.attn_output.weight", 2, [head_dim, emb], 8, q8_bytes(emb, head_dim), 0],
        ["blk.0.ffn_gate.weight", 2, [emb, ffn], 8, q8_bytes(ffn, emb), 0],
        ["blk.0.ffn_up.weight", 2, [emb, ffn], 8, q8_bytes(ffn, emb), 0],
        ["blk.0.ffn_down.weight", 2, [ffn, emb], 8, q8_bytes(emb, ffn), 0],
    ]
    offset = 0
    for tensor in tensors:
        tensor[5] = offset
        offset = _align32(offset + tensor[4])

    kv = [
        (_wkv_str, "general.architecture", "llama"),
        (_wkv_u32, "llama.embedding_length", emb),
        (_wkv_u32, "llama.block_count", 1),
        (_wkv_u32, "llama.feed_forward_length", ffn),
        (_wkv_u32, "llama.attention.head_count", 1),
        (_wkv_u32, "llama.attention.head_count_kv", 1),
        (_wkv_u32, "llama.attention.key_length", head_dim),
        (_wkv_u32, "llama.rope.dimension_count", head_dim),
        (_wkv_f32, "llama.rope.freq_base", 100000.0),
        (_wkv_f32, "llama.attention.layer_norm_rms_epsilon", 1e-5),
        (_wkv_u32, "llama.context_length", context_length),
        (_wkv_str, "general.name", "tiny-llama"),
        (_wkv_str, "tokenizer.ggml.model", "gpt2"),
        (_wkv_arr_str, "tokenizer.ggml.tokens", tokens),
        (_wkv_arr_str, "tokenizer.ggml.merges", []),
        (_wkv_arr_u32, "tokenizer.ggml.token_type", token_types),
        (_wkv_u32, "tokenizer.ggml.eos_token_id", 256),
        (_wkv_u32, "tokenizer.ggml.bos_token_id", 257),
        (_wkv_bool, "tokenizer.ggml.add_bos_token", False),
    ]

    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as f:
        f.write(b"GGUF")
        _w4(f, 3)
        _w8(f, len(tensors))
        _w8(f, len(kv))
        for fn, key, value in kv:
            fn(f, key, value)
        for name, ndim, dims, typ, _nbytes, off in tensors:
            _wstr(f, name)
            _w4(f, ndim)
            for dim in range(ndim):
                _w8(f, dims[dim])
            _w4(f, typ)
            _w8(f, off)
        pos = f.tell()
        f.write(b"\x00" * (_align32(pos) - pos))
        data_start = f.tell()
        for name, _ndim, dims, typ, nbytes, off in tensors:
            while f.tell() < data_start + off:
                f.write(b"\x00")
            if name == "token_embd.weight":
                _write_q8(f, vocab, emb, 1.0)
            elif name == "output.weight":
                _write_q8(f, vocab, emb, 2.0)
            elif typ == 8:
                _write_q8(f, dims[1], dims[0], 1.0)
            else:
                _write_f32(f, nbytes // 4, 1.0)
    return path


if __name__ == "__main__":
    import sys

    out = sys.argv[1] if len(sys.argv) > 1 else "tiny.gguf"
    print(write_tiny_qwen35(out))
