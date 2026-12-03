#!/bin/sh
# Build and install kepler-llm from source.
#
#   curl -fsSL https://raw.githubusercontent.com/semenchikpaha/kepler-llm/master/install.sh | sh
#   PREFIX=/usr/local sh install.sh
#
# Requirements: Linux x86-64, gcc/clang, make, python3.  The CUDA toolkit is
# not needed: only the installed NVIDIA driver (libcuda) is used at runtime.
set -eu

REPO=${KEPLER_REPO:-semenchikpaha/kepler-llm}
REF=${KEPLER_REF:-master}
PREFIX=${PREFIX:-"$HOME/.local"}
JOBS=${JOBS:-}

say() { printf '%s\n' "$*"; }
die() { printf 'install.sh: %s\n' "$*" >&2; exit 1; }

command -v make >/dev/null 2>&1 || die "make is required"
command -v cc >/dev/null 2>&1 || command -v gcc >/dev/null 2>&1 || die "a C compiler is required"
command -v python3 >/dev/null 2>&1 || die "python3 is required (it generates the PTX kernels)"

if [ -z "$JOBS" ]; then
    if command -v nproc >/dev/null 2>&1; then JOBS=$(nproc); else JOBS=2; fi
fi

tmp=$(mktemp -d 2>/dev/null || mktemp -d -t kepler-llm)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

# If the script is run from a checkout, build that checkout instead of
# downloading a second copy.
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd || true)
if [ -n "$script_dir" ] && [ -f "$script_dir/Makefile" ] && [ -f "$script_dir/src/qfmt.c" ]; then
    src=$script_dir
    say "Building kepler-llm from $src"
elif command -v git >/dev/null 2>&1; then
    say "Cloning https://github.com/$REPO.git ($REF)"
    git clone --depth 1 --branch "$REF" "https://github.com/$REPO.git" "$tmp/src" \
        || die "git clone failed; check the repository name and your network"
    src=$tmp/src
else
    command -v curl >/dev/null 2>&1 || die "git or curl is required"
    say "Downloading https://github.com/$REPO/archive/refs/heads/$REF.tar.gz"
    curl -fsSL "https://github.com/$REPO/archive/refs/heads/$REF.tar.gz" \
        | tar xz -C "$tmp" \
        || die "download failed; check the repository name and your network"
    set -- "$tmp"/kepler-llm-*
    [ -d "$1" ] || die "unexpected archive layout"
    src=$1
fi

say "Building with -j$JOBS"
make -C "$src" -j"$JOBS"

say "Installing into $PREFIX"
make -C "$src" install PREFIX="$PREFIX"

say ""
say "Done. Make sure $PREFIX/bin is on your PATH, then try:"
say "  kepler list"
say "  kepler doctor"
say "  kepler chat <model.gguf>"
