// kl_win_paths.h — UTF-8 path/argument seam for MinGW builds.
//
// The Windows CRT and the Win32 "A" entry points interpret narrow strings in
// the ANSI code page, which turns valid UTF-8 paths into mojibake. MinGW
// builds force-include this header (-include include/kl_win_paths.h) so the
// existing narrow call sites route through the wide-API wrappers in
// src/kl_platform.c without touching every caller.
#ifndef KLLM_KL_WIN_PATHS_H
#define KLLM_KL_WIN_PATHS_H

#if defined(_WIN32)
// Force-included before every Windows header (MinGW and MSVC alike): ask the
// SDK headers for the Windows 10 surface (WSAPoll, SRW locks, condition
// variables, STARTUPINFOEXW, InetPtonA, ...). Without it an older MinGW-w64
// header set hides dates past its default and the build fails.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif
#include <stdio.h>
#include <stdlib.h>
#if defined(_MSC_VER)
#include <io.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif
FILE *kl_win_fopen(const char *path, const char *mode);
int kl_win_remove(const char *path);
int kl_win_rename(const char *from, const char *to);
char *kl_win_getenv(const char *name);
int kl_win_main(int argc, char **argv);
#ifdef __cplusplus
}
#endif

// Production tools compile their entry point as kl_win_main; tools/win_main.c
// provides main() with argv rebuilt as UTF-8 from GetCommandLineW().
#ifndef main
#ifndef KL_WIN_NO_MAIN_RENAME
#define main kl_win_main
#endif
#endif

#define fopen(path, mode) kl_win_fopen((path), (mode))
#define remove(path) kl_win_remove((path))
#define rename(from, to) kl_win_rename((from), (to))
#define getenv(name) kl_win_getenv((name))
#endif

#endif
