# kepler-llm v0.1.1 — prebuilt install and model download

**2026-12-07**

A small release about getting the engine onto a machine with less friction.
Inference speed is unchanged: the honest numbers remain ~20 tok/s decode and
93–95 tok/s prefill on the reference GT 740M; see [README.md](../README.md)
and [docs/history.md](history.md).

## Install without a compiler

The release now ships `kepler-llm-linux-x86_64.tar.gz` (built on Ubuntu 22.04
for an older glibc) plus `SHA256SUMS`. `install.sh` installs that archive when
it is available and falls back to a source build otherwise:

```sh
curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/main/install.sh | sh
```

The prebuilt path needs only `curl` and `tar`. `KEPLER_PREBUILT=0` forces a
source build; `KEPLER_TARBALL=./archive.tar.gz` installs offline.

## `kepler pull`

Downloading a model no longer requires the Hugging Face CLI:

```sh
kepler pull qwen3.5-0.8b
kepler pull --list
```

It understands the built-in names, `hf:owner/repo/file.gguf` and direct URLs,
resumes a `.part` file after a broken connection, checks the `GGUF` magic and
skips a file that is already complete. Files go to `[model].dir`
(`~/models` by default).

## Fixes

- The C++ wrapper test is no longer part of the default build: `make` and
  `make install` need only a C compiler, as `INSTALL.md` promises.
- `make install` uses relative symlinks, so a prefix can be moved or packed
  into an archive.
- Documentation corrections: `serve` binds `127.0.0.1` by default, the host
  build is SSE4.1 (not SSE4.1+AVX), `API_VERSION` is 2, and the v0.1.0
  benchmark table is marked as a historical snapshot.
- `make install`/`make dist` no longer copy `__pycache__`, and they include
  `contrib/` so the systemd unit link in the README resolves.

## Verification

Before the tag: `make` from a clean tree, `make test` (matrix 40/40, longrun
cos ≥ 0.999999, prefill 1509 ≈ 93.8 tok/s), `make lint` (151 kernels, 0
failures), the C++ wrapper test, an install into a temporary prefix, the
Python import, and the new `make pull-test`.
