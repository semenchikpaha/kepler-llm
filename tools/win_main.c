// win_main.c — Windows entry point for the production MinGW binaries.
//
// The MinGW CRT builds main()'s argv through the ANSI code page, losing
// non-ASCII characters. Rebuild argv from GetCommandLineW() as UTF-8 and call
// the tool's real entry point (renamed kl_win_main by kl_win_paths.h).
#include "kl_win_paths.h"

#if defined(_WIN32)
#include <string.h>
#include <windows.h>
#include <shellapi.h>

#undef main

int main(int argc, char **argv) {
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) return kl_win_main(argc, argv);
    char **uargv = calloc((size_t)wargc + 1, sizeof *uargv);
    if (!uargv) {
        LocalFree(wargv);
        return kl_win_main(argc, argv);
    }
    for (int i = 0; i < wargc; i++) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0,
                                    NULL, NULL);
        if (n <= 0) {
            uargv[i] = _strdup("");
            continue;
        }
        uargv[i] = malloc((size_t)n);
        if (uargv[i] &&
            WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, uargv[i], n,
                                NULL, NULL) <= 0) {
            free(uargv[i]);
            uargv[i] = _strdup("");
        }
    }
    LocalFree(wargv);
    int rc = kl_win_main(wargc, uargv);
    for (int i = 0; i < wargc; i++) free(uargv[i]);
    free(uargv);
    return rc;
}
#else
int kl_win_main_unused;
#endif
