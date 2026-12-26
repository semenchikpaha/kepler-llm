# OpenTUI C ABI (vendored header)

`opentui.h` is the public C header from OpenTUI v0.9.19
(https://github.com/anomalyco/opentui, release tag `v0.9.19`,
`packages/native/include/opentui.h`). It is used only at compile time to
declare the ABI that `src/chat_ui_opentui.c` loads at runtime from
`libopentui.so` / `libopentui.dylib` / `opentui.dll`; no OpenTUI code is
linked into Kepler by default.

OpenTUI is Copyright (c) the OpenTUI contributors and is distributed under
the MIT License (see `LICENSE`). The runtime library also carries third-party
notices (Yoga, Zig, LLVM libc++, and for video FFmpeg); a redistributor of the
shared library must ship those notices from the official release archive.

The C ABI is marked experimental (version 2): update this header and the
backend in `src/chat_ui_opentui.c` together when moving to a newer release.
