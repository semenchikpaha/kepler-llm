// test_update_check — version parsing/comparison and release parsing, no network.
#include "update_check.h"
#include "kl_platform.h"
#include "test_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) failures++;
}

#if !defined(_WIN32)
static void put_exe(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    fputs(text, f);
    fclose(f);
    kl_file_chmod(path, 0755);
}
#endif

typedef struct {
    char latest[64];
    int called;
} Cb;

static void on_found(void *ctx, const char *latest) {
    Cb *cb = ctx;
    snprintf(cb->latest, sizeof cb->latest, "%s", latest);
    cb->called++;
}

int main(void) {
    check(update_version_cmp("0.2.0", "0.1.5") > 0, "cmp: 0.2.0 is newer than 0.1.5");
    check(update_version_cmp("v0.1.5", "0.1.5") == 0, "cmp: leading v ignored");
    check(update_version_cmp("0.1.5", "0.1.4.1") > 0, "cmp: four-component version");
    check(update_version_cmp("0.1.5", "0.1.5") == 0, "cmp: equal");
    check(update_version_cmp("0.2.0-rc1", "0.2.0") < 0,
          "cmp: prerelease is older than the release");
    check(update_version_cmp("0.2.0", "0.10.0") < 0, "cmp: numeric not lexical");
    check(!update_confirm_ignored_key(1), "confirm: printable key is an answer");
    check(!update_confirm_ignored_key(0), "confirm: EOF stops the prompt");
    check(!update_confirm_ignored_key(-1), "confirm: read error stops the prompt");
    check(!update_confirm_ignored_key(-2), "confirm: Ctrl-C stops the prompt");
    check(update_confirm_ignored_key(-3), "confirm: mouse report is ignored");
    check(update_confirm_ignored_key(-4) && update_confirm_ignored_key(-7),
          "confirm: decoded special keys are ignored");

    char v[64];
    check(update_version_normalize(" v0.2.0\n", v, sizeof v) == 0 &&
          !strcmp(v, "0.2.0"), "normalize: strips v and whitespace");
    check(update_version_normalize("garbage", v, sizeof v) < 0,
          "normalize: rejects non-versions");
    check(update_version_normalize("0.2.0-rc1", v, sizeof v) == 0 &&
          !strcmp(v, "0.2.0-rc1"), "normalize: keeps prerelease");

    const char *json = "{\"url\":\"x\",\"tag_name\":\"v0.2.0\",\"name\":\"KeplerAI\"}";
    check(update_check_parse(json, v, sizeof v) == 0 && !strcmp(v, "0.2.0"),
          "parse: GitHub API tag_name");
    const char *atom =
        "<?xml version=\"1.0\"?><feed><entry><title>v0.2.0</title>"
        "<link rel=\"alternate\" href=\"https://github.com/x/y/releases/tag/v0.2.0\"/>"
        "</entry><entry><link href=\"https://github.com/x/y/releases/tag/v0.1.5\"/>"
        "</entry></feed>";
    check(update_check_parse(atom, v, sizeof v) == 0 && !strcmp(v, "0.2.0"),
          "parse: releases.atom first tag");
    check(update_check_parse("nothing here", v, sizeof v) < 0,
          "parse: rejects a body with no release");

    // Disabled by env: start succeeds without launching a checker.
    kl_env_set("KLLM_UPDATE_CHECK", "0");
    UpdateCheck uc;
    Cb cb = {0};
    check(update_check_start(&uc, "0.1.5", on_found, &cb) == 1,
          "start: KLLM_UPDATE_CHECK=0 disables the check");
    update_check_stop(&uc);
    check(!cb.called, "start: disabled check never notifies");

    char err[128] = "";
    check(update_install("not a version", err, sizeof err) < 0 && err[0],
          "install: rejects an invalid version before touching the system");

#if defined(_WIN32)
    // There is no Windows release archive yet; update_install must fail with
    // a clear message instead of spawning sh. The async fetch checks below
    // rely on POSIX shell stubs on PATH, so they stay skipped here.
    char werr[256] = "";
    check(update_install("v9.9.9", werr, sizeof werr) < 0 &&
          strstr(werr, "not supported on Windows") != NULL,
          "install: explains self-update is unsupported on Windows");
    printf("SKIP async fetch checks need POSIX shell stubs on Windows\n");
#else
    // Async path with a stub curl on PATH; no real network is touched.
    char *dir = test_mkdtemp("kepler-update-test");
    if (!dir) { perror("temp dir"); return 1; }
    char bin[512], curl[560];
    snprintf(bin, sizeof bin, "%s/bin", dir);
    kl_dir_create_p(bin, 0755, NULL, 0);
    snprintf(curl, sizeof curl, "%s/curl", bin);
    // Write more than one pipe buffer and exit at once: the parent must drain
    // everything after the child is gone, not just the first 4 KB block.
    // The same stub serves the installer for the update_install check below;
    // it fails unless update_install asks for the target tag's install.sh and
    // passes the tag, prebuilt flag and prefix through to the child shell.
    put_exe(curl,
        "#!/bin/sh\n"
        "for a do url=$a; done\n"
        "case \"$url\" in\n"
        "  */releases.atom)\n"
        "    head -c 100000 /dev/zero | tr '\\0' ' '\n"
        "    printf '%s\\n' '<feed><entry><link href=\"https://github.com/x/y/releases/tag/v0.2.0\"/></entry></feed>'\n"
        "    ;;\n"
        "  */v9.9.9/install.sh|*/v9.9.8/install.sh)\n"
        "    cat <<'SCRIPT'\n"
        "#!/bin/sh\n"
        "set -eu\n"
        "if [ \"$KEPLER_VERSION\" != v9.9.9 ]; then\n"
        "  echo 'simulated install failure' >&2\n"
        "  exit 3\n"
        "fi\n"
        "[ \"$KEPLER_REF\" = v9.9.9 ] || { echo 'bad ref' >&2; exit 4; }\n"
        "[ \"$KEPLER_PREBUILT\" = 1 ] || { echo 'bad prebuilt flag' >&2; exit 5; }\n"
        "[ \"$PREFIX\" = \"$KEPLER_TEST_PREFIX\" ] || { echo 'bad prefix' >&2; exit 6; }\n"
        "[ -z \"${KEPLER_TARBALL:-}\" ] || { echo 'tarball leaked' >&2; exit 7; }\n"
        "mkdir -p \"$PREFIX\"\n"
        "printf '%s\\n' \"$KEPLER_VERSION\" > \"$PREFIX/updated\"\n"
        "echo \"installed $KEPLER_VERSION\"\n"
        "SCRIPT\n"
        "    ;;\n"
        "  *) echo \"unexpected URL: $url\" >&2; exit 22;;\n"
        "esac\n");
    char oldpath[2048];
    snprintf(oldpath, sizeof oldpath, "%s", getenv("PATH") ? getenv("PATH") : "");
    char newpath[2600];
    snprintf(newpath, sizeof newpath, "%s:%s", bin, oldpath);
    kl_env_set("PATH", newpath);
    kl_env_set("KEPLER_UPDATE_URL", "https://example.invalid/releases.atom");
    kl_env_set("KLLM_UPDATE_CHECK", NULL);
    memset(&cb, 0, sizeof cb);
    check(update_check_start(&uc, "0.1.5", on_found, &cb) == 0,
          "start: background check launches");
    char target[64] = "";
    for (int i = 0; i < 100 && !cb.called; i++) kl_sleep_ms(10);
    int have = update_check_target(&uc, target, sizeof target);
    update_check_stop(&uc);
    check(cb.called == 1 && !strcmp(cb.latest, "0.2.0"),
          "async: notifies with the newer release");
    check(have && !strcmp(target, "0.2.0"),
          "async: target is readable while the checker is running");

    // Same version must not trigger a notification.
    memset(&cb, 0, sizeof cb);
    check(update_check_start(&uc, "0.2.0", on_found, &cb) == 0,
          "start: equal-version check launches");
    update_check_stop(&uc);
    check(!cb.called, "async: equal version stays silent");

    // update_install fetches the repository installer and runs it with the
    // target tag and detected prefix; no network touches this stub.
    char pfx[560];
    snprintf(pfx, sizeof pfx, "%s/prefix", dir);
    kl_env_set("KEPLER_PREFIX", pfx);
    kl_env_set("KEPLER_TEST_PREFIX", pfx);
    kl_env_set("KEPLER_TARBALL", "/should/not/leak");
    char ierr[256] = "";
    check(update_install("v9.9.9", ierr, sizeof ierr) == 0,
          "install: runs the repository installer with the target tag");
    char marker[620], got[64] = "";
    snprintf(marker, sizeof marker, "%s/updated", pfx);
    FILE *mf = fopen(marker, "rb");
    if (mf) {
        if (!fgets(got, sizeof got, mf)) got[0] = 0;
        fclose(mf);
    }
    check(!strcmp(got, "v9.9.9\n"), "install: installer saw version, ref and prefix");
    ierr[0] = 0;
    check(update_install("v9.9.8", ierr, sizeof ierr) < 0 &&
          strstr(ierr, "simulated install failure") != NULL,
          "install: reports the installer's last error line");
    kl_file_remove(marker, NULL, 0);
    kl_dir_remove(pfx, NULL, 0);
    kl_env_set("KEPLER_PREFIX", NULL);
    kl_env_set("KEPLER_TEST_PREFIX", NULL);
    kl_env_set("KEPLER_TARBALL", NULL);

    kl_file_remove(curl, NULL, 0);
    kl_dir_remove(bin, NULL, 0);
    kl_dir_remove(dir, NULL, 0);
    free(dir);
#endif
    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
