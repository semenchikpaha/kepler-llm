# KeplerAI (kepler-llm) v0.5.0 — browser control, memory plugins and faster GPU decode

**2026-12-23**

v0.5.0 follows v0.4.1 with a broad agent and runtime update: the local
memory gains pluggable storage and semantic search, the browser agent can
extract main text and act on tabs under approval, scanned PDFs are OCRed,
GPU GEMV kernels decode faster on Kepler, and background/session tooling
grew up. The project remains a 0.x preview.

## Browser and documents

- `read_page` (native CDP client, loopback-only) gained `main=true` to
  extract the main article text (`article`/`main`/`role=main`, otherwise a
  paragraph/link heuristic) and `errors=true` to surface console and
  network errors through CDP `Log.enable` (`console_errors: N`, up to 20
  lines).
- New `browser_action` tool under approval and policy resource
  `tab:<N>:<action>`: `navigate` (http(s) URLs only, reports navigation
  `errorText`), `reload`, `back`, `forward`, `click` and `fill` by CSS
  selector. Strings are passed as JSON literals; missing selectors and CDP
  errors return concrete messages.
- Scanned PDF pages: optional Tesseract OCR with cached text beside the
  page PNG; when OCR is unavailable/fails, rendered page images are
  returned for vision models. `read_file` still extracts native PDF text.

## Memory

- Optional storage backend plugin ABI (`include/memory_backend.h`,
  `KEPLER_MEMORY_BACKEND`): the built-in JSONL backend stays the default;
  backend plugins are resolved from a path, `KEPLER_MEMORY_PLUGIN_DIR`,
  dynamic loader paths or `~/.local/lib/kepler-llm/plugins/`.
- Optional SQLite backend plugin (`plugins/memory_sqlite.c` →
  `memory_sqlite.so`): loads `libsqlite3.so.0` at runtime only when
  selected, stores `memory.sqlite3` (0600, one transaction per save), and
  adds no build/install dependency on SQLite.
- Hybrid semantic recall (`KEPLER_EMBED_URL` or local engine) with a
  0600 `vectors.jsonl` cache, lexical-first ranking and similarity
  annotations; lexical-only remains the default with
  `KEPLER_MEMORY_EMBED=0`.
- Deterministic fact extraction from dialogue: explicit remember/profile
  patterns (RU/EN), `memory_extract` tool, `kepler memory suggest` and
  chat suggestion notes; `memory_extract=0` disables the extractor.

## Sessions, background work and chat

- Session journal search tools `session_search`/`session_read` for prior
  conversation logs; headless child sessions link to parent journals and
  append `task_result`.
- Persistent AF_UNIX `chatd` voice-agent service and CLI.
- Local `calculate` tool for safe arithmetic expressions (read-only, in
  `agent` and `plan`, no shell/eval).
- Compact English tool signatures in agent prompts (all 44 agent tools,
  worse-case prompt well under 8 KB) and a 180 s remote completion timeout.
- Locale-based default chat language, voice-pack onboarding on first run,
  adaptive local time in prompts, spoken approval/failure feedback and
  improved hands-free capture/cancel behavior.

## GPU and performance

- Q4_0 SoA-8 row-interleaved GEMV and pure-LOP zero-I2F weight unpacking
  for Q8_0/Q6_K/Q5_K/Q4_K (bit-exact), v2.u32 fast paths for Q6_K/Q5_K,
  `cvt.f32.f16` scale decode and R=4 default for Q8_0: +18–29% decode on
  Kepler sm_30, lossless.
- Earlier small-model decode/prefill tuning, GPU prefix cache and
  `GG_Q4_1` → `QF_Q4K` repack from the same series are included.

## Verification

- `make test-fast`: **73/73** model-free checks passed.
- Strict `-Werror -fsyntax-only` compiles and `git diff --check` are clean.
- `make release-tarball` builds `kepler-llm-linux-x86_64.tar.gz`; its
  `VERSION` and pkg-config metadata report `0.5.0`.

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

or from a checkout:

```sh
make -j"$(nproc)" && make install
kepler chat
```

The prebuilt archive is `kepler-llm-linux-x86_64.tar.gz` with
`SHA256SUMS`; its `VERSION` file and chat status line report `0.5.0`.

## Known limits

- GPU GEMV measurements are on GTX 880M (sm_30, driver 425.31); newer
  AVX2-only hosts remain unvalidated.
- Memory plugins are optional shared objects; unavailable plugins or
  `libsqlite3` produce concrete errors. Hybrid recall depends on an
  embedding endpoint and stays lexical-first.
- AT-SPI2/D-Bus accessibility-tree reading and local wake-word/AEC work
  remain future slices; models and voice/vision packages are not bundled
  in the archive.
