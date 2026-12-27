// test_platform — the cold-path platform seam: platform name, path rules,
// per-user app dirs and executable resolution. Linux is the reference build;
// the same helpers carry the Windows branches.
#include "kl_platform.h"
#include "test_util.h"
#include "../src/kl_json.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#endif

static int fails;
static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static int atomic_ok(FILE *f, void *ctx) {
    const char *s = ctx;
    return fputs(s, f) < 0 ? -1 : 0;
}

static int atomic_fail(FILE *f, void *ctx) {
    (void)ctx;
    fputs("partial", f);
    return -1;
}

static void *thread_worker(void *arg) {
    int *v = arg;
    *v = 42;
    return NULL;
}

static int g_once_calls;
static void once_probe(void) { g_once_calls++; }
static void *once_worker(void *arg) {
    int *flag = arg;
    kl_once(flag, once_probe);
    return NULL;
}

typedef struct {
    const char *path;
    volatile int stop;
    volatile int failed;
    volatile int reads;
} AtomicReader;

static void *atomic_reader_worker(void *arg) {
    AtomicReader *r = arg;
    while (!r->stop) {
        char *buf = NULL;
        size_t len = 0;
        char err[128] = "";
        int rc = kl_file_read_all(r->path, 4096, 0, &buf, &len, err,
                                  sizeof err);
        if (rc != 0 || !buf || len == 0) r->failed = 1;
        free(buf);
        r->reads++;
        kl_sleep_ms(1);
    }
    return NULL;
}
static volatile sig_atomic_t g_sig_seen;
static void test_sig_handler(int sig) { g_sig_seen = sig; }

// Child helper for the process-seam tests. The suite binary re-executes itself
// with `test_platform --helper <mode> ...` so the tests never depend on a
// POSIX shell, /bin/cat or shell quoting rules.
static int helper_run(int argc, char **argv, int at) {
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    if (at + 1 >= argc) return 2;
    const char *mode = argv[at + 1];
    if (!strcmp(mode, "exit"))
        return at + 2 < argc ? atoi(argv[at + 2]) : 0;
    if (!strcmp(mode, "echo")) {
        if (at + 2 < argc)
            fwrite(argv[at + 2], 1, strlen(argv[at + 2]), stdout);
        if (at + 3 < argc)
            fwrite(argv[at + 3], 1, strlen(argv[at + 3]), stderr);
        return 0;
    }
    if (!strcmp(mode, "outcode")) {
        if (at + 2 < argc)
            fwrite(argv[at + 2], 1, strlen(argv[at + 2]), stdout);
        return at + 3 < argc ? atoi(argv[at + 3]) : 0;
    }
    if (!strcmp(mode, "env")) {
        const char *a = getenv("FOO");
        const char *b = getenv("BAR");
        const char *c = getenv("KEPLER_PROC_TEST");
        printf("%s/%s/%s", a ? a : "", b ? b : "", c ? c : "");
        return 0;
    }
    if (!strcmp(mode, "upper") || !strcmp(mode, "cat") ||
        !strcmp(mode, "readall")) {
        int upper = !strcmp(mode, "upper");
        int discard = !strcmp(mode, "readall");
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) {
            if (discard) continue;
            if (upper)
                for (size_t i = 0; i < n; i++)
                    if (buf[i] >= 'a' && buf[i] <= 'z')
                        buf[i] -= 'a' - 'A';
            fwrite(buf, 1, n, stdout);
        }
        return 0;
    }
    if (!strcmp(mode, "repeat")) {
        int count = at + 2 < argc ? atoi(argv[at + 2]) : 0;
        const char *chunk = at + 3 < argc ? argv[at + 3] : "";
        for (int i = 0; i < count; i++) fputs(chunk, stdout);
        return 0;
    }
    if (!strcmp(mode, "shaped")) {
        fwrite("a\rbOUT-END", 1, 10, stdout);
        fwrite("ERR-1\nerr-tail", 1, 14, stderr);
        return 0;
    }
    if (!strcmp(mode, "cr")) {
        fwrite("x\ry", 1, 3, stdout);
        return 0;
    }
    if (!strcmp(mode, "sleep")) {
        kl_sleep_ms(at + 2 < argc ? atoi(argv[at + 2]) : 1);
        return 0;
    }
    if (!strcmp(mode, "readline")) {
        char buf[256];
        if (fgets(buf, sizeof buf, stdin)) {
            size_t l = strlen(buf);
            while (l && (buf[l - 1] == '\n' || buf[l - 1] == '\r'))
                buf[--l] = 0;
            printf("got:%s", buf);
        }
        return 0;
    }
    return 2;
}

typedef struct {
    char exe[4096];
    char **av;
} HelperArgv;

static int helper_argv_init(HelperArgv *ha, const char *const *extra) {
    if (!ha || kl_platform_self_exe(ha->exe, sizeof ha->exe) != 0) return -1;
    int n = 0;
    while (extra && extra[n]) n++;
    ha->av = malloc((size_t)(n + 4) * sizeof *ha->av);
    if (!ha->av) return -1;
    ha->av[0] = ha->exe;
    ha->av[1] = (char *)"test_platform";
    ha->av[2] = (char *)"--helper";
    for (int i = 0; i < n; i++) ha->av[3 + i] = (char *)extra[i];
    ha->av[3 + n] = NULL;
    return 0;
}
static void helper_argv_free(HelperArgv *ha) {
    if (!ha) return;
    free(ha->av);
    ha->av = NULL;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--helper"))
            return helper_run(argc, argv, i);
    (void)argc;
    (void)argv;
    const char *name = kl_platform_name();
    check(name && (!strcmp(name, "linux") || !strcmp(name, "windows") ||
                   !strcmp(name, "macos") || !strcmp(name, "unknown")),
          "platform name is one of the documented ids");
    check(kl_process_id() > 0, "process id is positive");
    {
        unsigned char rb[32] = {0}, rb2[32] = {0};
        check(kl_random_bytes(rb, sizeof rb) == 0 &&
              memcmp(rb, rb2, sizeof rb) != 0,
              "random seam fills bytes from the OS source");
        check(kl_random_bytes(rb, 0) == 0,
              "random seam accepts an empty request");
        check(kl_random_bytes(NULL, 4) == -1,
              "random seam rejects a missing buffer");
    }
    {
        char tdir[512], fpath[768], ferr[128] = "";
        int built = kl_platform_tmp_dir(tdir, sizeof tdir) == 0 &&
                    snprintf(fpath, sizeof fpath, "%s/kepler-file-seam-%ld.tmp",
                             tdir, kl_process_id()) > 0;
        check(built, "file seam test path resolves under the temp dir");
        if (built) {
            unsigned long long fsz = 0;
            long long fmt = 0;
            kl_file_remove(fpath, NULL, 0);
            check(kl_file_exists(fpath) == 0 && kl_file_readable(fpath) == 0,
                  "file seam reports a missing path as absent");
            FILE *ff = fopen(fpath, "wb");
            int wrote = ff && fputs("x", ff) >= 0;
            if (ff) fclose(ff);
            check(wrote && kl_file_exists(fpath) == 1 &&
                  kl_file_readable(fpath) == 1 &&
                  kl_file_writable(fpath) == 1 &&
                  kl_file_exists_nofollow(fpath) == 1 &&
                  kl_file_regular_nofollow(fpath) == 1 &&
                  kl_file_directory(fpath) == 0 &&
                  kl_file_directory_nofollow(fpath) == 0,
                  "file seam sees a created readable file");
            fsz = 0;
            fmt = 0;
            check(kl_file_size(fpath, &fsz) == 0 && fsz == 1 &&
                  kl_file_mtime(fpath, &fmt) == 0 && fmt > 0,
                  "file metadata probes report size and mtime");
            check(kl_file_truncate(fpath, 0) == 0 &&
                  kl_file_size(fpath, &fsz) == 0 && fsz == 0 &&
                  kl_file_truncate(fpath, 5) == 0 &&
                  kl_file_size(fpath, &fsz) == 0 && fsz == 5 &&
                  kl_file_truncate("/definitely/no/such/file", 1) == -1,
                  "file truncate resizes an existing file");
            char rpath[768];
            int rbuilt = snprintf(rpath, sizeof rpath,
                                  "%s/kepler-file-seam-renamed.tmp", tdir) > 0;
            check(rbuilt && kl_file_rename(fpath, rpath) == 0 &&
                  kl_file_exists(fpath) == 0 && kl_file_exists(rpath) == 1 &&
                  kl_file_rename("", rpath) == -1 &&
                  kl_file_rename(fpath, "") == -1,
                  "file rename moves a file and rejects empty names");
            if (rbuilt) {
                kl_file_remove(rpath, NULL, 0);
                kl_file_remove(fpath, NULL, 0);
            }
            check(kl_file_remove(fpath, ferr, sizeof ferr) == 0 &&
                  kl_file_exists(fpath) == 0,
                  "file remove deletes the file");
            check(kl_file_remove(fpath, NULL, 0) == 0,
                  "file remove treats an absent path as success");
            ferr[0] = 0;
            check(kl_file_exists("") == 0 && kl_file_readable(NULL) == 0 &&
                  kl_file_remove("", ferr, sizeof ferr) == -1 && ferr[0],
                  "file seam rejects empty paths");
            char dpath[768] = "";
            int dbuilt = snprintf(dpath, sizeof dpath,
                                  "%s/kepler-file-seam-dir-%ld", tdir,
                                  kl_process_id()) > 0 &&
                         kl_dir_create_p(dpath, 0700, NULL, 0) == 0;
            check(dbuilt &&
                  kl_file_regular(fpath) == 0 &&
                  kl_file_regular(dpath) == 0 &&
                  kl_file_directory(dpath) == 1 &&
                  kl_file_directory_nofollow(dpath) == 1 &&
                  kl_file_directory(fpath) == 0 &&
                  kl_file_directory_nofollow(fpath) == 0 &&
                  kl_file_writable(fpath) == 0,
                  "regular-file probe rejects missing paths and directories");
            if (dbuilt) kl_dir_remove(dpath, NULL, 0);
            fsz = 99;
            fmt = 0;
            check(kl_file_size(fpath, &fsz) == -1 &&
                  kl_file_mtime(fpath, &fmt) == -1 &&
                  kl_file_exists_nofollow(fpath) == 0 &&
                  kl_file_regular_nofollow(fpath) == 0,
                  "file metadata probes reject missing paths");
            char aerr[128] = "";
            int arc = kl_write_file_atomic_bytes(fpath, "hello", 5, 0600,
                                                 aerr, sizeof aerr);
            unsigned long long asz = 0;
            check(arc == 0 && aerr[0] == 0 &&
                  kl_file_size(fpath, &asz) == 0 && asz == 5 &&
                  kl_write_file_atomic_bytes(fpath, "hi", 2, 0600,
                                             aerr, sizeof aerr) == 0 &&
                  kl_file_size(fpath, &asz) == 0 && asz == 2 &&
                  kl_write_file_atomic_bytes("", "x", 1, 0600, aerr,
                                             sizeof aerr) == -1 && aerr[0],
                  "atomic byte write creates and replaces files");
            KlFileInfo fi;
            char *rd = NULL;
            size_t rlen = 0;
            char rerr[128] = "";
            check(kl_file_info(fpath, &fi) == 0 && fi.size == 2 &&
                  fi.regular && fi.regular_nofollow &&
                  !fi.directory && !fi.directory_nofollow &&
                  fi.mtime_sec > 0 && fi.ctime_sec > 0 &&
                  kl_file_read_all(fpath, 16, 1, &rd, &rlen, rerr,
                                   sizeof rerr) == 0 &&
                  rlen == 2 && rd && !memcmp(rd, "hi", 2) &&
                  kl_file_read_all(fpath, 1, 0, &rd, &rlen, rerr,
                                   sizeof rerr) == -1 &&
                  kl_file_read_all("/", 16, 0, &rd, &rlen, rerr,
                                   sizeof rerr) == -1 &&
                  kl_file_read_all("/definitely/no/such/file", 16, 0, &rd,
                                   &rlen, rerr, sizeof rerr) == -2,
                  "file info and whole-file read report metadata and limits");
            free(rd);
            check(kl_file_chmod("", 0600) == -1 &&
                  kl_file_chmod(fpath, 0600) == 0,
                  "file chmod rejects empty paths and updates files");
            {
                int fmode = -1;
                int mok = kl_file_mode(fpath, &fmode) == 0;
#if defined(_WIN32)
                mok = mok && fmode == 0;
#else
                mok = mok && (fmode & 0777) == 0600;
#endif
                check(kl_file_mode("", &fmode) == -1 &&
                      kl_file_mode(fpath, NULL) == -1 && mok,
                      "file mode reads POSIX bits and rejects bad arguments");
            }
            char tpath[768] = "", terr[128] = "";
            int trc = kl_temp_file_create("kepler-test", ".tmp", tpath,
                                          sizeof tpath, terr, sizeof terr);
            check(trc == 0 && tpath[0] && kl_file_exists(tpath) &&
                  kl_file_regular(tpath),
                  "temp-file seam creates a unique regular file");
            char tpath2[768] = "";
            check(trc == 0 && kl_temp_file_create("kepler-test", ".tmp", tpath2,
                                                  sizeof tpath2, terr,
                                                  sizeof terr) == 0 &&
                  strcmp(tpath, tpath2) != 0,
                  "temp-file seam creates distinct names");
            if (tpath[0]) kl_file_remove(tpath, NULL, 0);
            if (tpath2[0]) kl_file_remove(tpath2, NULL, 0);
            check(kl_temp_file_create("", ".tmp", tpath, sizeof tpath, terr,
                                      sizeof terr) == -1 && terr[0] &&
                  kl_temp_file_create("tag", ".tmp", NULL, 0, terr,
                                      sizeof terr) == -1,
                  "temp-file seam rejects invalid arguments");
            {
                char apath[768] = "", aerr[128] = "";
                int arc = kl_temp_file_create("kepler-append", ".tmp", apath,
                                              sizeof apath, aerr,
                                              sizeof aerr) == 0;
                if (arc) kl_file_remove(apath, NULL, 0);
                FILE *af = arc ? kl_file_open_append(apath, 0600, 1, aerr,
                                                     sizeof aerr) : NULL;
                arc = arc && af && fputs("one", af) >= 0 && fclose(af) == 0;
                af = arc ? kl_file_open_append(apath, 0600, 0, aerr,
                                              sizeof aerr) : NULL;
                arc = arc && af && fputs("two", af) >= 0 && fclose(af) == 0;
                char *abuf = NULL; size_t alen = 0;
                int ard = kl_file_read_all(apath, 16, 0, &abuf, &alen, aerr,
                                           sizeof aerr) == 0 &&
                          alen == 6 && abuf && !memcmp(abuf, "onetwo", 6);
                free(abuf);
                kl_file_remove(apath, NULL, 0);
                aerr[0] = 0;
                check(arc && ard &&
                      kl_file_open_append("", 0600, 1, aerr, sizeof aerr) == NULL,
                      "append seam creates and appends to files");
            }
            char tdir[768] = "", tdir2[768] = "";
            int drc = kl_temp_dir_create("kepler-test-dir", tdir,
                                         sizeof tdir, terr, sizeof terr);
            check(drc == 0 && tdir[0] && kl_file_directory(tdir) &&
                  kl_temp_dir_create("kepler-test-dir", tdir2,
                                     sizeof tdir2, terr, sizeof terr) == 0 &&
                  strcmp(tdir, tdir2) != 0,
                  "temp-dir seam creates distinct private directories");
            check(kl_dir_remove(tdir, terr, sizeof terr) == 0 &&
                  kl_dir_remove(tdir, terr, sizeof terr) == 0 &&
                  !kl_file_exists(tdir) &&
                  kl_dir_remove("", terr, sizeof terr) == -1,
                  "directory removal seam removes empty dirs idempotently");
            if (tdir2[0]) kl_dir_remove(tdir2, NULL, 0);
            check(kl_temp_dir_create("", tdir, sizeof tdir, terr,
                                     sizeof terr) == -1 && terr[0],
                  "temp-dir seam rejects empty tags");
        }
    }
    check(kl_process_exists(kl_process_id()) == 1,
          "process liveness probe sees the current process");
    check(kl_process_exists(0) == 0 && kl_process_exists(-1) == 0,
          "process liveness probe rejects non-positive ids");
    check(kl_process_start_id(kl_process_id()) > 0,
          "process start id is positive for the current process");
    check(kl_process_start_id(0) == 0 && kl_process_start_id(-1) == 0,
          "process start id rejects non-positive ids");
    long long rssmb = kl_process_rss_mb(kl_process_id());
    check(rssmb > 0 && rssmb < 1024 * 1024,
          "process RSS probe reads the current process");
    check(kl_process_rss_mb(0) == 0 && kl_process_rss_mb(-1) == 0,
          "process RSS probe rejects non-positive ids");
    KlProcessInfo *plist = NULL;
    int pcount = 0;
    char plerr[128] = "";
    check(kl_process_list(&plist, &pcount, plerr, sizeof plerr) == 0 &&
          pcount > 0 && plist != NULL,
          "process list returns a non-empty snapshot");
    int self_found = 0;
    for (int i = 0; i < pcount; i++) {
        if (plist && plist[i].pid == kl_process_id() && plist[i].comm[0]) {
            self_found = 1;
            break;
        }
    }
    check(self_found, "process list includes the current process");
    free(plist);
    plerr[0] = 0;
    check(kl_process_list(NULL, &pcount, plerr, sizeof plerr) == -1 && plerr[0],
          "process list rejects missing output");
    kl_sleep_ms(0);
    kl_sleep_ms(-5);
    check(1, "sleep seam accepts zero and negative durations");
    int stok = kl_stderr_silence();
    check(stok >= 0, "stderr silence returns a restore token");
    kl_stderr_restore(stok);
    kl_stderr_restore(-1);
    check(1, "stderr restore accepts a negative token");
#if defined(_WIN32)
    check(kl_path_list_sep() == ';', "Windows uses ';' in path lists");
    check(kl_path_is_abs("C:\\kepler") && kl_path_is_abs("/x") &&
          kl_path_is_abs("\\\\server\\share"), "Windows absolute paths");
    check(!kl_path_is_abs("profiles") && !kl_path_is_abs("C:rel") &&
          !kl_path_is_abs(""), "Windows relative paths are rejected");
#else
    check(kl_path_list_sep() == ':', "POSIX uses ':' in path lists");
    check(kl_path_is_abs("/etc/kepler") && !kl_path_is_abs("profiles") &&
          !kl_path_is_abs("") && !kl_path_is_abs(NULL),
          "POSIX absolute path rule");
#endif

    {
        char d[128], b[128], sib[256];
        check(kl_path_dirname("/a/b/model.gguf", d, sizeof d) == 0 &&
              !strcmp(d, "/a/b"), "dirname strips the final component");
        check(kl_path_basename("/a/b/model.gguf", b, sizeof b) == 0 &&
              !strcmp(b, "model.gguf"), "basename keeps the final component");
        check(kl_path_dirname("/model.gguf", d, sizeof d) == 0 &&
              !strcmp(d, "/"), "dirname keeps the root");
        check(kl_path_dirname("model.gguf", d, sizeof d) == 0 &&
              !strcmp(d, "."), "dirname of a bare name is the cwd");
#if defined(_WIN32)
        check(kl_platform_exe_sibling("/kepler", "chat", sib, sizeof sib) == 0 &&
              !strcmp(sib, "/chat.exe"),
              "sibling helper does not double the root separator");
#else
        check(kl_platform_exe_sibling("/kepler", "chat", sib, sizeof sib) == 0 &&
              !strcmp(sib, "/chat"),
              "sibling helper does not double the root separator");
#endif
#if defined(_WIN32)
        check(kl_path_dirname("C:\\a\\b\\model.gguf", d, sizeof d) == 0 &&
              !strcmp(d, "C:\\a\\b"), "Windows dirname accepts backslashes");
        check(kl_path_dirname("C:\\model.gguf", d, sizeof d) == 0 &&
              !strcmp(d, "C:\\"), "Windows dirname keeps the drive root");
        check(kl_path_basename("C:\\a\\b\\model.gguf", b, sizeof b) == 0 &&
              !strcmp(b, "model.gguf"), "Windows basename accepts backslashes");
        check(kl_platform_exe_sibling("C:\\bin\\kepler.exe", "chat", sib,
                                      sizeof sib) == 0 &&
              !strcmp(sib, "C:\\bin\\chat.exe"),
              "Windows sibling helper appends the executable suffix");
        check(kl_platform_exe_sibling("C:\\kepler.exe", "chat", sib,
                                      sizeof sib) == 0 &&
              !strcmp(sib, "C:\\chat.exe"),
              "Windows sibling helper handles the drive root");
#else
        check(kl_platform_exe_sibling("/opt/bin/kepler", "chat", sib,
                                      sizeof sib) == 0 &&
              !strcmp(sib, "/opt/bin/chat"),
              "POSIX sibling helper joins next to the executable");
#endif
        check(kl_platform_exe_sibling("/bin/kepler", "chat", sib, 5) == -1,
              "sibling helper rejects a too-small buffer");
    }

    char cwdbuf[1024];
    check(kl_platform_cwd(cwdbuf, sizeof cwdbuf) == 0 && cwdbuf[0] &&
          kl_path_is_abs(cwdbuf),
          "current working directory resolves to an absolute path");
    check(kl_platform_cwd(NULL, 10) == -1 && kl_platform_cwd(cwdbuf, 0) == -1 &&
          kl_platform_cwd(cwdbuf, 2) == -1,
          "current working directory rejects bad buffers");

#if !defined(_WIN32)
    {
        char tmp[] = "/tmp/kepler-path-XXXXXX";
        if (mkdtemp(tmp)) {
            char exe[512], found[512], oldp[512] = "";
            const char *op = getenv("PATH");
            if (op) snprintf(oldp, sizeof oldp, "%s", op);
            snprintf(exe, sizeof exe, "%s/kepler-test-tool", tmp);
            FILE *f = fopen(exe, "w");
            if (f) { fputs("#!/bin/sh\nexit 0\n", f); fclose(f); }
            chmod(exe, 0755);
            kl_env_set("PATH", tmp);
            check(kl_path_find_exe("kepler-test-tool", found, sizeof found) == 0 &&
                  !strcmp(found, exe),
                  "path lookup finds an executable in PATH");
            check(kl_path_find_exe("no-such-kepler-tool", found, sizeof found) == -1,
                  "path lookup rejects a missing command");
            check(kl_path_find_exe(exe, found, sizeof found) == 0 &&
                  !strcmp(found, exe),
                  "path lookup accepts an explicit executable path");
            check(kl_path_find_exe("kepler-test-tool", found, 4) == -1,
                  "path lookup rejects a too-small output buffer");
            pid_t tp = fork();
            if (tp == 0) {
                for (;;) pause();
            }
            int tst = 0;
            check(tp > 0 && kl_process_terminate(tp, 1) == 0 &&
                  waitpid(tp, &tst, 0) == tp,
                  "process terminate stops a child process");
            check(kl_process_terminate(0, 0) == -1 &&
                  kl_process_terminate(-5, 1) == -1,
                  "process terminate rejects invalid pids");
            if (oldp[0]) kl_env_set("PATH", oldp); else kl_env_set("PATH", NULL);
            unlink(exe);
            rmdir(tmp);
        }
    }
#endif

    char old_xdg[512] = "", old_home[512] = "";
    const char *xdg = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (xdg) snprintf(old_xdg, sizeof old_xdg, "%s", xdg);
    if (home) snprintf(old_home, sizeof old_home, "%s", home);

    char out[512];
    kl_env_set("HOME", "/home/tester");
    kl_env_set("XDG_DATA_HOME", NULL);
    kl_env_set("XDG_CONFIG_HOME", NULL);
    kl_env_set("XDG_CACHE_HOME", NULL);
    kl_env_set("XDG_STATE_HOME", NULL);
#if defined(_WIN32)
    {
        char old_local[512] = "", old_appdata[512] = "", old_prof[512] = "";
        char old_temp[512] = "";
        const char *v;
        if ((v = getenv("LOCALAPPDATA"))) snprintf(old_local, sizeof old_local, "%s", v);
        if ((v = getenv("APPDATA"))) snprintf(old_appdata, sizeof old_appdata, "%s", v);
        if ((v = getenv("USERPROFILE"))) snprintf(old_prof, sizeof old_prof, "%s", v);
        if ((v = getenv("TEMP"))) snprintf(old_temp, sizeof old_temp, "%s", v);
        kl_env_set("LOCALAPPDATA", "C:\\Users\\tester\\AppData\\Local");
        kl_env_set("APPDATA", "C:\\Users\\tester\\AppData\\Roaming");
        kl_env_set("USERPROFILE", "C:\\Users\\tester");
        check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, "C:\\Users\\tester\\AppData\\Local\\kepler"),
              "Windows data dir: LOCALAPPDATA\\kepler");
        check(kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, "C:\\Users\\tester\\AppData\\Local\\kepler\\cache"),
              "Windows cache dir: LOCALAPPDATA\\kepler\\cache");
        check(kl_platform_app_dir(KLLM_APPDIR_CONFIG, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, "C:\\Users\\tester\\AppData\\Roaming\\kepler"),
              "Windows config dir: APPDATA\\kepler");
        check(kl_platform_app_dir(KLLM_APPDIR_STATE, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, "C:\\Users\\tester\\AppData\\Local\\kepler\\state"),
              "Windows state dir: LOCALAPPDATA\\kepler\\state");
        kl_env_set("LOCALAPPDATA", NULL);
        kl_env_set("APPDATA", NULL);
        check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, "C:\\Users\\tester\\AppData\\Local\\kepler") &&
              kl_platform_app_dir(KLLM_APPDIR_CONFIG, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, "C:\\Users\\tester\\AppData\\Roaming\\kepler"),
              "Windows app dirs fall back to USERPROFILE AppData");
        kl_env_set("USERPROFILE", NULL);
        kl_env_set("TEMP", "C:\\Temp");
        check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, ".\\kepler") &&
              kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", out, sizeof out) == 0 &&
              !strcmp(out, "C:\\Temp\\kepler-0"),
              "Windows app dirs fall back to current dir and temp");
        if (old_local[0]) kl_env_set("LOCALAPPDATA", old_local);
        else kl_env_set("LOCALAPPDATA", NULL);
        if (old_appdata[0]) kl_env_set("APPDATA", old_appdata);
        else kl_env_set("APPDATA", NULL);
        if (old_prof[0]) kl_env_set("USERPROFILE", old_prof);
        else kl_env_set("USERPROFILE", NULL);
        if (old_temp[0]) kl_env_set("TEMP", old_temp);
        else kl_env_set("TEMP", NULL);
    }
#else
    check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/home/tester/.local/share/kepler"),
          "data dir: HOME/.local/share/kepler");
    check(kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/home/tester/.cache/kepler"),
          "cache dir: HOME/.cache/kepler");
    check(kl_platform_app_dir(KLLM_APPDIR_CONFIG, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/home/tester/.config/kepler"),
          "config dir: HOME/.config/kepler");
    check(kl_platform_app_dir(KLLM_APPDIR_STATE, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/home/tester/.local/state/kepler"),
          "state dir: HOME/.local/state/kepler");

    kl_env_set("XDG_DATA_HOME", "/xdg/data");
    kl_env_set("XDG_CACHE_HOME", "/xdg/cache");
    kl_env_set("XDG_CONFIG_HOME", "/xdg/config");
    kl_env_set("XDG_STATE_HOME", "/xdg/state");
    check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/xdg/data/kepler") &&
          kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/xdg/cache/kepler") &&
          kl_platform_app_dir(KLLM_APPDIR_CONFIG, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/xdg/config/kepler") &&
          kl_platform_app_dir(KLLM_APPDIR_STATE, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/xdg/state/kepler"),
          "XDG overrides win for every app dir");
    kl_env_set("XDG_DATA_HOME", "relative/data");
    check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "/home/tester/.local/share/kepler"),
          "relative XDG_DATA_HOME is ignored");
    kl_env_set("XDG_DATA_HOME", NULL);
    kl_env_set("XDG_CACHE_HOME", NULL);
    kl_env_set("XDG_CONFIG_HOME", NULL);
    kl_env_set("XDG_STATE_HOME", NULL);

    kl_env_set("HOME", NULL);
    check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, "./kepler"),
          "without HOME, non-cache dirs fall back to the current directory");
    char expect[128];
    snprintf(expect, sizeof expect, "/tmp/kepler-%ld", (long)getuid());
    check(kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", out, sizeof out) == 0 &&
          !strcmp(out, expect),
          "without HOME, cache falls back to a per-uid temp dir");
#endif

    check(kl_platform_app_dir(KLLM_APPDIR_DATA, "", out, sizeof out) == -1 &&
          kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", NULL, 0) == -1 &&
          kl_platform_app_dir((KllmAppDir)99, "kepler", out, sizeof out) == -1,
          "bad app-dir arguments are rejected");
    check(kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", out, 4) == -1,
          "truncating app dir returns -1");

#if defined(_WIN32)
    kl_env_set("TEMP", "/var/tmp/test-tmp");
    kl_env_set("TMP", NULL);
    check(kl_platform_tmp_dir(out, sizeof out) == 0 &&
          !strcmp(out, "/var/tmp/test-tmp"),
          "TEMP overrides the temp directory");
    kl_env_set("TEMP", NULL);
    check(kl_platform_tmp_dir(out, sizeof out) == 0 && out[0] != 0,
          "temp dir falls back to the system temp directory");
#else
    kl_env_set("TMPDIR", "/var/tmp/test-tmp");
    check(kl_platform_tmp_dir(out, sizeof out) == 0 &&
          !strcmp(out, "/var/tmp/test-tmp"),
          "TMPDIR overrides the temp directory");
    kl_env_set("TMPDIR", NULL);
    check(kl_platform_tmp_dir(out, sizeof out) == 0 && !strcmp(out, "/tmp"),
          "temp dir falls back to /tmp");
    char exe[4096], real[4096];
    ssize_t n = readlink("/proc/self/exe", real, sizeof real - 1);
    if (n > 0) {
        real[n] = 0;
        check(kl_platform_self_exe(exe, sizeof exe) == 0 &&
              !strcmp(exe, real), "self_exe matches /proc/self/exe");
    }
#endif
    check(kl_platform_tmp_dir(NULL, 0) == -1 && kl_platform_self_exe(NULL, 0) == -1,
          "bad temp/exe arguments are rejected");

    // Module directory for an address in the running image.
    {
        char mod[4096] = "";
        check(kl_platform_module_dir((const void *)main, mod, sizeof mod) == 0 &&
              kl_path_is_abs(mod) && mod[0],
              "module_dir resolves the directory of this image");
        check(kl_platform_module_dir(NULL, mod, sizeof mod) == -1 &&
              kl_platform_module_dir((const void *)main, NULL, 0) == -1 &&
              kl_platform_module_dir((const void *)main, mod, 1) == -1,
              "module_dir rejects bad arguments and short buffers");
    }

    // Path canonicalization seam.
    {
        char rp[1024] = "";
        check(kl_path_real(cwdbuf, rp, sizeof rp) == 0 &&
              kl_path_is_abs(rp) &&
              kl_path_real("kepler-no-such-path-xyz", rp, sizeof rp) == -1 &&
              kl_path_real(cwdbuf, NULL, 0) == -1 &&
              kl_path_real("", rp, sizeof rp) == -1,
              "path real resolves existing paths and rejects missing ones");
    }

    kl_signal_ignore_pipe();
    check(1, "SIGPIPE ignore helper is callable on every platform");
    (void)kl_term_is_tty(KL_STDIO_IN);
    (void)kl_term_is_tty(KL_STDIO_OUT);
    (void)kl_term_is_tty(KL_STDIO_ERR);
    check(1, "terminal TTY probe accepts stdin, stdout and stderr");

    // Terminal seam: non-TTY safety and argument validation.
    {
        int tty_in = kl_term_is_tty(KL_STDIO_IN);
        int tty_out = kl_term_is_tty(KL_STDIO_OUT);
        check((tty_in == 0 || tty_in == 1) && (tty_out == 0 || tty_out == 1),
              "terminal seam reports TTY state as boolean");
        kl_term_raw_leave();
        int cols = -1, rows = -1;
        int sz = kl_term_size(&cols, &rows);
        check((sz == 0 || sz == -1) && cols >= 0 && rows >= 0,
              "terminal seam size query fills non-negative dimensions");
        check(kl_stdout_write(NULL, 1) == -1 && kl_stdout_write("", 0) == 0 &&
              kl_stdin_read(NULL, 1, NULL) == -1,
              "terminal seam rejects invalid I/O arguments");
    }

    // Address seam: literal parse/format and hostname resolution.
    {
        int fam = 0;
        unsigned char b[16] = {0};
        char txt[64] = "";
        check(kl_ip_parse("127.0.0.1", &fam, b) == 0 && fam == KL_ADDR_IPV4 &&
              b[0] == 127 && b[3] == 1,
              "address seam parses IPv4 literals");
        check(kl_ip_format(fam, b, txt, sizeof txt) == 0 &&
              !strcmp(txt, "127.0.0.1"),
              "address seam formats IPv4 literals");
        check(kl_ip_parse("::1", &fam, b) == 0 && fam == KL_ADDR_IPV6 &&
              kl_ip_format(fam, b, txt, sizeof txt) == 0 &&
              !strcmp(txt, "::1"),
              "address seam parses and formats IPv6 literals");
        check(kl_ip_parse("not-an-ip", &fam, b) == -1 &&
              kl_ip_format(KL_ADDR_IPV4, b, txt, 2) == -1 &&
              kl_ip_parse(NULL, &fam, b) == -1,
              "address seam rejects malformed literals");
        KlHostAddr addrs[8];
        int cnt = 0;
        char herr[256] = "";
        check(kl_host_resolve("localhost", addrs, 8, &cnt, herr,
                              sizeof herr) == 0 && cnt > 0 &&
              (addrs[0].family == KL_ADDR_IPV4 ||
               addrs[0].family == KL_ADDR_IPV6),
              "address seam resolves localhost");
        cnt = -1;
        check(kl_host_resolve("localhost", NULL, 8, &cnt, herr, sizeof herr) == -1 &&
              kl_host_resolve("localhost", addrs, 0, &cnt, herr, sizeof herr) == -1 &&
              kl_host_resolve(NULL, addrs, 8, &cnt, herr, sizeof herr) == -1,
              "address seam rejects invalid resolve arguments");
    }

    // Dynamic-library seam: concrete loader errors and a real symbol lookup.
    char dl_err[256] = "untouched";
    check(kl_dl_open("", dl_err, sizeof dl_err) == NULL && dl_err[0] &&
          kl_dl_open(NULL, dl_err, sizeof dl_err) == NULL,
          "empty library path fails with a concrete error");
    check(kl_dl_open("/definitely/no/such/libkepler-test.so", dl_err,
                     sizeof dl_err) == NULL && dl_err[0],
          "missing library reports the loader error");
    check(kl_dl_sym(NULL, "x") == NULL && kl_dl_sym((void *)1, NULL) == NULL,
          "bad symbol lookup arguments return NULL");
    const char *sfx = kl_dl_suffix();
    check(sfx && sfx[0] == '.',
          "shared-library suffix is reported");
#if defined(__linux__)
    void *libc = kl_dl_open("libc.so.6", dl_err, sizeof dl_err);
    check(libc != NULL, "dynamic-library seam opens libc");
    if (libc) {
        typedef size_t (*strlen_fn)(const char *);
        strlen_fn f = (strlen_fn)kl_dl_sym(libc, "strlen");
        check(f && f("kepler") == 6, "dynamic-library seam resolves and calls strlen");
        check(kl_dl_sym(libc, "no_such_symbol_kepler") == NULL,
              "missing symbol resolves to NULL");
        kl_dl_close(libc);
    }
    (void)kl_dl_error();
#endif
    kl_dl_close(NULL);

    // Advisory whole-file locks: one exclusive holder, wait/fail semantics.
    char lockpath[768] = "", ltmp_err[128] = "";
    int lt = kl_temp_file_create("kepler-lock", ".lock", lockpath,
                                 sizeof lockpath, ltmp_err,
                                 sizeof ltmp_err) == 0;
    if (lt) kl_file_remove(lockpath, NULL, 0);
    char lerr[256] = "";
    void *lk = lt ? kl_file_lock(lockpath, 1, 0, lerr, sizeof lerr) : NULL;
    check(lk != NULL, "file lock creates and acquires a lock file");
    char lerr2[256] = "";
    void *lk2 = kl_file_lock(lockpath, 1, 1, lerr2, sizeof lerr2);
    check(lk2 == NULL && lerr2[0] && strstr(lerr2, "locked"),
          "second non-blocking exclusive lock reports the holder");
    if (lk2) kl_file_unlock(lk2);
    kl_file_unlock(lk);
    lk = kl_file_lock(lockpath, 1, 1, lerr, sizeof lerr);
    check(lk != NULL, "lock is released after unlock");
    {
        char werr[128] = "";
        int wrc = lk ? kl_file_lock_write(lk, "12345\n", 6, werr, sizeof werr) : -1;
        FILE *rf = fopen(lockpath, "rb");
        char rbuf[32] = {0};
        size_t rn = rf ? fread(rbuf, 1, sizeof rbuf - 1, rf) : 0;
        if (rf) fclose(rf);
        int wrc2 = lk ? kl_file_lock_write(lk, "7\n", 2, werr, sizeof werr) : -1;
        rf = fopen(lockpath, "rb");
        char rbuf2[32] = {0};
        size_t rn2 = rf ? fread(rbuf2, 1, sizeof rbuf2 - 1, rf) : 0;
        if (rf) fclose(rf);
        check(wrc == 0 && rn == 6 && !strcmp(rbuf, "12345\n") &&
              wrc2 == 0 && rn2 == 2 && !strcmp(rbuf2, "7\n"),
              "lock write replaces contents and truncates leftovers");
        check(kl_file_lock_write(NULL, "x", 1, werr, sizeof werr) == -1 &&
              werr[0], "lock write rejects a missing lock");
    }
    kl_file_unlock(lk);
    lk = kl_file_lock(lockpath, 0, 1, lerr, sizeof lerr);
    check(lk != NULL, "shared lock succeeds when uncontended");
#if !defined(_WIN32)
    {
        int lfd = kl_file_lock_fd(lk);
        int dupfd = lfd >= 0 ? dup(lfd) : -1;
        void *adopted = kl_file_lock_adopt(dupfd);
        check(lfd >= 0 && adopted != NULL,
              "lock descriptor can be handed off to a worker");
        if (adopted) kl_file_unlock(adopted);
        else if (dupfd >= 0) close(dupfd);
    }
#else
    check(kl_file_lock_fd(lk) == -1 && kl_file_lock_adopt(-1) == NULL,
          "lock descriptor handoff is unavailable on Windows");
#endif
    kl_file_unlock(lk);
    kl_file_remove(lockpath, NULL, 0);
    check(kl_file_lock("", 1, 1, lerr, sizeof lerr) == NULL && lerr[0],
          "empty lock path fails with a concrete error");
    kl_file_unlock(NULL);

    // Directory listing seam: suffix filter, regular-only and sorted order.
    {
        char *base = test_mkdtemp("kepler-list-test");
        if (base) {
            char f1[1024], f2[1024], f3[1024], sub[1024], lnk[1024];
            snprintf(f1, sizeof f1, "%s/b.json", base);
            snprintf(f2, sizeof f2, "%s/a.json", base);
            snprintf(f3, sizeof f3, "%s/c.txt", base);
            snprintf(sub, sizeof sub, "%s/dir.json", base);
            snprintf(lnk, sizeof lnk, "%s/z.json", base);
            kl_dir_create_p(sub, 0700, NULL, 0);
            FILE *lf;
            lf = fopen(f1, "wb"); if (lf) fclose(lf);
            lf = fopen(f2, "wb"); if (lf) fclose(lf);
            lf = fopen(f3, "wb"); if (lf) fclose(lf);
            int linked = kl_file_symlink(f2, lnk) == 0 &&
                         kl_file_exists(lnk) == 1;
            KlDirList dl;
            char derr2[256] = "";
            int lrc = kl_dir_list(base, ".json", 1, &dl, derr2, sizeof derr2);
            check(lrc == 0 && dl.count == 2 && !strcmp(dl.names[0], "a.json") &&
                  !strcmp(dl.names[1], "b.json"),
                  "dir list filters suffix/regular files and sorts names");
            kl_dir_list_free(&dl);
            check(kl_dir_list(base, NULL, 0, &dl, derr2, sizeof derr2) == 0 &&
                  dl.count == (linked ? 5 : 4),
                  "dir list without filters includes files, symlinks and subdirectories");
            kl_dir_list_free(&dl);
            derr2[0] = 0;
            check(kl_dir_list("/definitely/no/such/dir", NULL, 0, &dl, derr2,
                              sizeof derr2) == -1 && derr2[0],
                  "dir list reports a missing directory");
            check(kl_dir_list(base, NULL, 0, NULL, derr2, sizeof derr2) == -1,
                  "dir list rejects a NULL output");
            check(kl_dir_list("", NULL, 0, &dl, derr2, sizeof derr2) == -1,
                  "dir list rejects an empty path");
            if (linked) kl_file_remove(lnk, NULL, 0);
            kl_file_remove(f1, NULL, 0);
            kl_file_remove(f2, NULL, 0);
            kl_file_remove(f3, NULL, 0);
            test_rmtree(base);
            free(base);
        } else {
            check(0, "dir list temp dir");
        }
        kl_dir_list_free(NULL);
    }

    // Child-process seam: argv without shell, captured output, exit status,
    // environment overrides/unset, timeout and missing executable.
    {
        HelperArgv ha = { 0 };
        KlProcessSpec ps = { 0 };
        ps.timeout_ms = 3000;
        KlProcessResult pr;
        char perr[256] = "";
        const char *ex_ok[] = { "outcode", "out", "3", NULL };
        check(helper_argv_init(&ha, ex_ok) == 0, "process helper argv");
        ps.argv = (const char *const *)ha.av;
        int rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 3 && !pr.timed_out && pr.out &&
              !strcmp(pr.out, "out"),
              "process capture returns output and exit status");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);

        kl_env_set("KEPLER_PROC_TEST", "leak");
        const char *ex_env[] = { "env", NULL };
        const char *env_set[] = { "FOO=bar", "KEPLER_PROC_TEST=kept", NULL };
        const char *env_unset[] = { "BAR", NULL };
        check(helper_argv_init(&ha, ex_env) == 0, "process helper env argv");
        ps.argv = (const char *const *)ha.av;
        ps.env_set = env_set;
        ps.env_unset = env_unset;
        perr[0] = 0;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 0 && pr.out &&
              !strcmp(pr.out, "bar//kept"),
              "process capture applies env overrides and unsets");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);
        kl_env_set("KEPLER_PROC_TEST", NULL);
        ps.env_set = NULL;
        ps.env_unset = NULL;

        const char *av_missing[] = { "definitely-no-such-kepler-exe", NULL };
        ps.argv = av_missing;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 127 && pr.exec_errno != 0,
              "missing executable reports exit code 127 and errno");
        kl_process_result_free(&pr);

        const char *ex_sleep[] = { "sleep", "5000", NULL };
        check(helper_argv_init(&ha, ex_sleep) == 0, "process helper sleep argv");
        ps.argv = (const char *const *)ha.av;
        ps.timeout_ms = 120;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.timed_out == 1 && pr.exit_code == 124,
              "process timeout kills the child and reports 124");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);

        const char *ex_err[] = { "echo", "out", "err", NULL };
        check(helper_argv_init(&ha, ex_err) == 0, "process helper err argv");
        ps.argv = (const char *const *)ha.av;
        ps.timeout_ms = 3000;
        ps.discard_stderr = 1;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 0 && pr.out &&
              !strcmp(pr.out, "out"),
              "process capture can discard stderr instead of merging it");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);
        ps.discard_stderr = 0;

        const char *ex_inh[] = { "exit", "5", NULL };
        check(helper_argv_init(&ha, ex_inh) == 0, "process helper inherit argv");
        ps.argv = (const char *const *)ha.av;
        ps.timeout_ms = 3000;
        ps.inherit_stdio = 1;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 5 && pr.out && !pr.out[0],
              "process capture can inherit stdio without capturing output");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);
        ps.inherit_stdio = 0;

        const char *ex_upper[] = { "upper", NULL };
        const char *sin = "hello stdin\n";
        check(helper_argv_init(&ha, ex_upper) == 0, "process helper upper argv");
        ps.argv = (const char *const *)ha.av;
        ps.timeout_ms = 3000;
        ps.stdin_data = sin;
        ps.stdin_len = strlen(sin);
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 0 && pr.out &&
              !strcmp(pr.out, "HELLO STDIN\n"),
              "process capture feeds stdin to the child");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);

        char big_in[140000];
        for (size_t i = 0; i < sizeof big_in; i++) big_in[i] = (char)('a' + (i % 26));
        const char *ex_cat[] = { "cat", NULL };
        check(helper_argv_init(&ha, ex_cat) == 0, "process helper cat argv");
        ps.argv = (const char *const *)ha.av;
        ps.max_output = sizeof big_in + 1;
        ps.stdin_data = big_in;
        ps.stdin_len = sizeof big_in;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 0 && pr.out_len == sizeof big_in &&
              !memcmp(pr.out, big_in, sizeof big_in),
              "process capture writes large stdin without deadlocking");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);
        ps.stdin_data = NULL;
        ps.stdin_len = 0;
        ps.max_output = 0;

        const char *ex_epipe[] = { "exit", "0", NULL };
        check(helper_argv_init(&ha, ex_epipe) == 0, "process helper epipe argv");
        ps.argv = (const char *const *)ha.av;
        ps.stdin_data = big_in;
        ps.stdin_len = sizeof big_in;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 0,
              "process capture ignores a closed stdin pipe");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);
        ps.stdin_data = NULL;
        ps.stdin_len = 0;

        const char *ex_big[] = { "repeat", "50", "1234567890", NULL };
        check(helper_argv_init(&ha, ex_big) == 0, "process helper big argv");
        ps.argv = (const char *const *)ha.av;
        ps.timeout_ms = 3000;
        ps.max_output = 100;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.truncated == 1 && pr.out_len == 100 &&
              pr.exit_code == 0,
              "process output cap sets truncated and keeps exit status");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);

        const char *ex_tail[] = { "shaped", NULL };
        check(helper_argv_init(&ha, ex_tail) == 0, "process helper shaped argv");
        ps.argv = (const char *const *)ha.av;
        ps.timeout_ms = 3000;
        ps.max_output = 4;
        ps.max_stderr = 4;
        ps.tail_output = 1;
        ps.sanitize_output = 1;
        ps.capture_stderr = 1;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.exit_code == 0 && pr.truncated == 1 &&
              pr.out && !strcmp(pr.out, "-END") &&
              pr.err_truncated == 1 && pr.err_out &&
              !strcmp(pr.err_out, "tail"),
              "process capture keeps shaped output and stderr tails");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);
        ps.max_output = 0;
        ps.max_stderr = 0;
        ps.tail_output = 0;
        ps.sanitize_output = 0;
        ps.capture_stderr = 0;

        const char *ex_cr[] = { "cr", NULL };
        check(helper_argv_init(&ha, ex_cr) == 0, "process helper cr argv");
        ps.argv = (const char *const *)ha.av;
        ps.sanitize_output = 1;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.out && !strcmp(pr.out, "x y"),
              "process capture sanitizes control bytes");
        kl_process_result_free(&pr);
        helper_argv_free(&ha);
        ps.sanitize_output = 0;

        volatile sig_atomic_t cancel = 1;
        const char *ex_cancel[] = { "sleep", "5000", NULL };
        check(helper_argv_init(&ha, ex_cancel) == 0, "process helper cancel argv");
        ps.argv = (const char *const *)ha.av;
        ps.timeout_ms = 1000;
        ps.cancel = &cancel;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.cancelled == 1 && !pr.timed_out &&
              pr.exit_code == 130,
              "process cancel stops the child before the timeout");
        kl_process_result_free(&pr);
        ps.cancel = NULL;
        cancel = 0;
        helper_argv_free(&ha);
        ps.timeout_ms = 3000;

#if !defined(_WIN32)

        const char *av_sig[] = { "/bin/sh", "-c", "kill -TERM $$", NULL };
        ps.argv = av_sig;
        ps.timeout_ms = 3000;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        check(rc == 0 && pr.term_signal == 15 && pr.exit_code == 128 + 15,
              "process signal exit reports term_signal");
        kl_process_result_free(&pr);

        const char *av_pg[] = {
            "/bin/sh", "-c", "sleep 30 & echo $!; wait", NULL
        };
        ps.argv = av_pg;
        ps.timeout_ms = 200;
        ps.process_group = 1;
        rc = kl_process_run_capture(&ps, &pr, perr, sizeof perr);
        int child_pid = pr.out ? atoi(pr.out) : 0;
        int gone = 0;
        for (int i = 0; i < 50 && rc == 0 && child_pid > 0; i++) {
            if (!kl_process_exists(child_pid)) { gone = 1; break; }
            struct timespec ts = { 0, 10 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        check(rc == 0 && pr.timed_out == 1 && pr.exit_code == 124 &&
              pr.term_signal == 9 && child_pid > 0 && gone,
              "process timeout kills the whole process group");
        kl_process_result_free(&pr);
        ps.process_group = 0;
#endif

        ps.argv = NULL;
        ps.timeout_ms = 0;
        check(kl_process_run_capture(&ps, &pr, perr, sizeof perr) == -1 &&
              perr[0], "process capture rejects a missing argv");
        kl_process_result_free(&pr);
        kl_process_result_free(NULL);
    }

    // Streaming child pipe seam: stdin feeding, stdout polling, clean EOF and
    // explicit process-group termination.
    {
        HelperArgv hpipe = { 0 }, hsleep = { 0 };
        const char *ex_pipe[] = { "readline", NULL };
        check(helper_argv_init(&hpipe, ex_pipe) == 0,
              "pipe process helper argv");
        KlPipeSpec pp = { 0 };
        pp.argv = (const char *const *)hpipe.av;
        pp.process_group = 1;
        pp.pipe_stdin = 1;
        pp.pipe_stdout = 1;
        pp.discard_stderr = 1;
        KlPipeChild pc;
        char perr[160] = "";
        int rc = kl_process_spawn_pipes(&pp, &pc, perr, sizeof perr);
        helper_argv_free(&hpipe);
        check(rc == 0 && pc.pid > 0 && pc.in != KL_PIPE_INVALID &&
              pc.out != KL_PIPE_INVALID,
              "pipe process spawn returns both endpoints");
        if (rc == 0) {
            check(kl_pipe_write(pc.in, "hello\n", 6) == 6,
                  "pipe write feeds the child stdin");
            kl_pipe_close(pc.in);
            char pbuf[64] = "";
            size_t got = 0;
            int closed = 0;
            for (int i = 0; i < 100; i++) {
                int pr = kl_pipe_poll(pc.out, 500);
                if (pr == 0) continue;
                if (pr < 0) break;
                long n = kl_pipe_read(pc.out, pbuf + got,
                                      sizeof pbuf - 1 - got);
                if (n == 0) { closed = 1; break; }
                if (n < 0) break;
                got += (size_t)n;
                if (got >= sizeof pbuf - 1) break;
            }
            int pcode = -1;
            int wrc = kl_process_wait_pid(pc.pid, &pcode);
            check(closed && wrc == 0 && pcode == 0 &&
                  !strcmp(pbuf, "got:hello"),
                  "pipe stdout reaches clean EOF and reports exit status");
            kl_pipe_close(pc.out);
        }
        const char *ex_sl[] = { "sleep", "5000", NULL };
        check(helper_argv_init(&hsleep, ex_sl) == 0,
              "pipe sleep helper argv");
        KlPipeSpec ps = { 0 };
        ps.argv = (const char *const *)hsleep.av;
        ps.process_group = 1;
        ps.pipe_stdout = 1;
        KlPipeChild sc;
        perr[0] = 0;
        rc = kl_process_spawn_pipes(&ps, &sc, perr, sizeof perr);
        helper_argv_free(&hsleep);
        if (rc == 0) {
            check(kl_pipe_poll(sc.out, 40) == 0,
                  "pipe poll reports timeout while the child is quiet");
            check(kl_process_terminate_group(sc.pid, 1) == 0,
                  "process group termination stops a piped child");
            int scode = 0;
            check(kl_process_wait_pid(sc.pid, &scode) == 0,
                  "terminated piped child is reaped");
            kl_pipe_close(sc.out);
        } else {
            check(0, "pipe process spawn starts a quiet child");
        }
        KlPipeSpec bad = { 0 };
        KlPipeChild bc;
        check(kl_process_spawn_pipes(&bad, &bc, perr, sizeof perr) == -1 &&
              perr[0], "pipe process spawn rejects a missing argv");
        const char *avmissing[] = { "/nonexistent/kepler-pipe-test", NULL };
        KlPipeSpec missing = { 0 };
        missing.argv = avmissing;
        missing.pipe_stdout = 1;
        missing.pipe_stdin = 1;
        perr[0] = 0;
        check(kl_process_spawn_pipes(&missing, &bc, perr, sizeof perr) == -1 &&
              perr[0] && bc.pid == 0 && bc.in == KL_PIPE_INVALID &&
              bc.out == KL_PIPE_INVALID,
              "pipe process spawn reports exec failure");
        {
            KlPipe pr = KL_PIPE_INVALID, pw = KL_PIPE_INVALID;
            char pe[64] = "";
            int pok = kl_pipe_create(&pr, &pw, 0, pe, sizeof pe) == 0;
#if !defined(_WIN32)
            pok = pok && (fcntl(pr, F_GETFD, 0) & FD_CLOEXEC) &&
                  (fcntl(pw, F_GETFD, 0) & FD_CLOEXEC);
#endif
            check(pok, "standalone pipe descriptors are close-on-exec");
            kl_pipe_close(pr);
            kl_pipe_close(pw);
        }
    }

    // Standalone wake pipe seam: non-blocking creation, poll/read/write/close.
    {
        KlPipe rp = KL_PIPE_INVALID, wp = KL_PIPE_INVALID;
        char pe[256] = "";
        check(kl_pipe_create(&rp, &wp, 1, pe, sizeof pe) == 0 &&
              rp != KL_PIPE_INVALID && wp != KL_PIPE_INVALID,
              "standalone pipe creates a readable and writable end");
        if (rp != KL_PIPE_INVALID && wp != KL_PIPE_INVALID) {
            check(kl_pipe_poll(rp, 0) == 0, "standalone pipe starts idle");
            check(kl_pipe_write(wp, "w", 1) == 1,
                  "standalone pipe accepts a wake byte");
            check(kl_pipe_poll(rp, 100) == 1, "standalone pipe poll wakes");
            char wb = 0;
            check(kl_pipe_read(rp, &wb, 1) == 1 && wb == 'w',
                  "standalone pipe returns the wake byte");
        }
        KlPipe badw = KL_PIPE_INVALID;
        pe[0] = 0;
        check(kl_pipe_create(NULL, &badw, 0, pe, sizeof pe) == -1 && pe[0] &&
              badw == KL_PIPE_INVALID,
              "standalone pipe rejects a missing read endpoint");
        if (rp != KL_PIPE_INVALID) kl_pipe_close(rp);
        if (wp != KL_PIPE_INVALID) kl_pipe_close(wp);
    }

#if !defined(_WIN32)
    // Detached process seam: new session, log redirection, returned pid and
    // no zombie left as a waitable child.
    {
        char logp[256];
        snprintf(logp, sizeof logp, "/tmp/kepler-detach-test-%ld.log",
                 (long)getpid());
        unlink(logp);
        const char *avd[] = { "/bin/sh", "-c", "echo detached-ok", NULL };
        KlSpawnSpec ds = { 0 };
        ds.argv = avd;
        ds.log_path = logp;
        long dpid = 0;
        char derr[128] = "";
        int rc = kl_process_spawn_detached(&ds, &dpid, derr, sizeof derr);
        check(rc == 0 && dpid > 0,
              "detached process spawn returns a positive pid");
        int gone = 0;
        for (int i = 0; i < 100 && rc == 0; i++) {
            if (!kl_process_exists(dpid)) { gone = 1; break; }
            struct timespec ts = { 0, 10 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        char lbuf[128] = "";
        FILE *lf = fopen(logp, "rb");
        if (lf) {
            size_t n = fread(lbuf, 1, sizeof lbuf - 1, lf);
            lbuf[n] = 0;
            fclose(lf);
        }
        check(rc == 0 && dpid > 0 && gone &&
              strstr(lbuf, "detached-ok") != NULL,
              "detached process runs in background and logs output");
        unlink(logp);
        KlSpawnSpec bad = { 0 };
        check(kl_process_spawn_detached(&bad, &dpid, derr, sizeof derr) == -1 &&
              derr[0], "detached process spawn rejects a missing argv");
        const char *ave[] = { "/bin/sh", "-c", "exit 7", NULL };
        pid_t ep = fork();
        if (ep == 0) {
            char xerr[128] = "";
            kl_process_exec_replace(ave, xerr, sizeof xerr);
            _exit(99);
        }
        int est = 0;
        check(ep > 0 && waitpid(ep, &est, 0) == ep &&
              WIFEXITED(est) && WEXITSTATUS(est) == 7,
              "exec replace runs the requested program");
        const char *avbad[] = { "/nonexistent/kepler-exec-test", NULL };
        char xerr[160] = "";
        check(kl_process_exec_replace(avbad, xerr, sizeof xerr) == -1 &&
              xerr[0], "exec replace reports a missing program");
        const char *avspawn[] = { "/bin/sh", "-c", "exit 7", NULL };
        KlProcSpec ks = { 0 };
        ks.argv = avspawn;
        ks.close_extra_fds = 1;
        long kp = 0;
        int kcode = -1;
        int krc = kl_process_start(&ks, &kp, xerr, sizeof xerr);
        if (krc == 0) {
            for (int i = 0; i < 100; i++) {
                int tr = kl_process_try_wait(kp, &kcode);
                if (tr == 1 || tr < 0) break;
                struct timespec ts = { 0, 10 * 1000 * 1000 };
                nanosleep(&ts, NULL);
            }
        }
        check(krc == 0 && kp > 0 && kcode == 7,
              "supervised process start reports exit status");
        long wp = 0;
        int wcode = -1;
        check(kl_process_start(&ks, &wp, xerr, sizeof xerr) == 0 &&
              wp > 0 && kl_process_wait_pid(wp, &wcode) == 0 && wcode == 7,
              "supervised process wait reaps the child");
        KlProcSpec kbad = { 0 };
        long bp = 0;
        check(kl_process_start(&kbad, &bp, xerr, sizeof xerr) == -1 && xerr[0] &&
              kl_process_try_wait(0, &kcode) == -1 &&
              kl_process_wait_pid(0, &kcode) == -1,
              "supervised process start rejects invalid arguments");
        KlProcSpec kmiss = { 0 };
        kmiss.argv = avbad;
        xerr[0] = 0;
        check(kl_process_start(&kmiss, &bp, xerr, sizeof xerr) == -1 &&
              bp == 0 && xerr[0],
              "supervised process start reports exec failure");
        char fdp[256];
        snprintf(fdp, sizeof fdp, "/tmp/kepler-detach-fd-%ld.txt",
                 (long)getpid());
        int ffd = open(fdp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        char fbenv[64] = "";
        if (ffd >= 0) snprintf(fbenv, sizeof fbenv, "KEPLER_TEST_FD=%d", ffd);
        const char *envs[2] = { fbenv, NULL };
        const char *avfd[] = { "/bin/sh", "-c",
            "echo inherited-ok >&$KEPLER_TEST_FD", NULL };
        KlSpawnSpec fs = { 0 };
        fs.argv = avfd;
        fs.env_set = envs;
        fs.inherit_fd = ffd;
        long fpid = 0;
        char ferr[128] = "";
        int frc = ffd >= 0 &&
            kl_process_spawn_detached(&fs, &fpid, ferr, sizeof ferr) == 0;
        if (ffd >= 0) close(ffd);
        for (int i = 0; i < 100 && frc && kl_process_exists(fpid); i++) {
            struct timespec ts = { 0, 10 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        char fbuf[128] = "";
        FILE *ff = fopen(fdp, "rb");
        if (ff) {
            size_t n = fread(fbuf, 1, sizeof fbuf - 1, ff);
            fbuf[n] = 0;
            fclose(ff);
        }
        check(frc && strstr(fbuf, "inherited-ok") != NULL,
              "detached process keeps the requested descriptor open");
        unlink(fdp);
    }
#endif

#if !defined(_WIN32)
    // Supervised child seam: socket pair inheritance, env overrides, wait and
    // termination.
    {
        const char *av_child[] = {
            "/bin/sh", "-c",
            "printf '%s/%s' \"$KLLM_CHILD_ENV\" \"${KLLM_CHILD_UNSET-}\" >&3",
            NULL
        };
        const char *env_set[] = { "KLLM_CHILD_ENV=hello", NULL };
        const char *env_unset[] = { "KLLM_CHILD_UNSET", NULL };
        kl_env_set("KLLM_CHILD_UNSET", "leak");
        KlChildSpec cs = { 0 };
        cs.argv = av_child;
        cs.socket_arg = "--ignored";
        cs.env_set = env_set;
        cs.env_unset = env_unset;
        KlSocket ps = KL_SOCKET_INVALID;
        char cerr[256] = "";
        KlChild *ch = kl_child_spawn_socket(&cs, &ps, cerr, sizeof cerr);
        check(ch != NULL && ps != KL_SOCKET_INVALID && kl_child_pid(ch) > 0,
              "child spawn creates a connected socket pair");
        if (ch && ps != KL_SOCKET_INVALID) {
            char buf[32] = "";
            char rerr[128] = "";
            long n = kl_socket_read(ps, buf, sizeof buf - 1, rerr, sizeof rerr);
            check(n == 6 && !memcmp(buf, "hello/", 6),
                  "child inherits endpoint at fd 3 and sees env overrides");
            check(kl_child_wait(ch, 3000) == 1 && kl_child_poll(ch) == 1,
                  "child wait reaps the exited process");
            check(kl_child_wait(ch, 0) == 1, "child wait is idempotent");
            kl_socket_close(ps);
        }
        kl_env_set("KLLM_CHILD_UNSET", NULL);
        kl_child_free(ch);

        const char *av_sl[] = { "/bin/sleep", "5", NULL };
        KlChildSpec ss = { 0 };
        ss.argv = av_sl;
        KlSocket ps2 = KL_SOCKET_INVALID;
        KlChild *sl = kl_child_spawn_socket(&ss, &ps2, NULL, 0);
        check(sl != NULL, "child spawn without socket arg works");
        if (sl) {
            check(kl_child_wait(sl, 50) == 0, "child wait reports timeout");
            kl_child_terminate(sl, 1);
            check(kl_child_wait(sl, 3000) == 1,
                  "forced termination is reaped by wait");
            kl_child_free(sl);
        }
        kl_socket_close(ps2);
        check(kl_child_spawn_socket(NULL, &ps2, cerr, sizeof cerr) == NULL &&
              cerr[0], "child spawn rejects a missing specification");
        const char *av_missing_child[] = { "/nonexistent/kepler-child-test", NULL };
        KlChildSpec ms = { 0 };
        ms.argv = av_missing_child;
        cerr[0] = 0;
        ps2 = (KlSocket)1;
        check(kl_child_spawn_socket(&ms, &ps2, cerr, sizeof cerr) == NULL &&
              ps2 == KL_SOCKET_INVALID && cerr[0],
              "child spawn reports exec failure");
    }
#endif

    // TCP connect seam: loopback handshake with a timeout, I/O through the
    // shared socket helpers, and concrete errors for bad/refused endpoints.
#if !defined(_WIN32)
    {
        int ls = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        int bound = ls >= 0 && bind(ls, (struct sockaddr *)&a, sizeof a) == 0 &&
                    listen(ls, 4) == 0;
        socklen_t alen = sizeof a;
        if (bound && getsockname(ls, (struct sockaddr *)&a, &alen)) bound = 0;
        int port = bound ? ntohs(a.sin_port) : 0;
        check(bound && port > 0, "TCP test listener binds an ephemeral port");
        if (bound) {
            KlSocket cs = KL_SOCKET_INVALID;
            char terr[256] = "";
            int rc = kl_socket_tcp_connect(&cs, "127.0.0.1", port, 1000, terr,
                                           sizeof terr);
            check(rc == 0 && cs != KL_SOCKET_INVALID,
                  "TCP connect reaches a loopback listener");
            int as = accept(ls, NULL, NULL);
            check(as >= 0, "TCP listener accepts the seam connection");
            if (rc == 0 && as >= 0) {
                check(kl_socket_write(cs, "tcp", 3, terr, sizeof terr) == 3,
                      "TCP socket write transfers the payload");
                char tb[8] = "";
                long n = kl_socket_read((KlSocket)as, tb, sizeof tb, terr,
                                        sizeof terr);
                check(n == 3 && !memcmp(tb, "tcp", 3),
                      "TCP socket read receives the payload");
            }
            if (as >= 0) close(as);
            kl_socket_close(cs);
            close(ls);
            terr[0] = 0;
            check(kl_socket_tcp_connect(&cs, "127.0.0.1", port, 200, terr,
                                        sizeof terr) == -1 && terr[0],
                  "TCP connect to a closed port reports a concrete error");
        } else if (ls >= 0) {
            close(ls);
        }
        char terr[256] = "";
        check(kl_socket_tcp_connect(NULL, "127.0.0.1", 1, 100, terr,
                                    sizeof terr) == -1 && terr[0] &&
              kl_socket_tcp_connect(&(KlSocket){0}, "", 1, 100, terr,
                                    sizeof terr) == -1 &&
              kl_socket_tcp_connect(&(KlSocket){0}, "127.0.0.1", 0, 100, terr,
                                    sizeof terr) == -1,
              "TCP connect rejects bad arguments");
    }
#endif

    // TCP listen seam: ephemeral parameter binding, accept/connect roundtrip
    // and concrete errors for bad arguments.
    {
        KlSocket ls = KL_SOCKET_INVALID, cs = KL_SOCKET_INVALID;
        KlSocket as = KL_SOCKET_INVALID;
        char terr[256] = "";
        int bport = 0;
        int rc = kl_socket_tcp_listen(&ls, "127.0.0.1", 0, 4, &bport, terr,
                                      sizeof terr);
        check(rc == 0 && ls != KL_SOCKET_INVALID && bport > 0,
              "TCP listen binds an ephemeral loopback port");
        if (rc == 0) {
            rc = kl_socket_tcp_connect(&cs, "127.0.0.1", bport, 1000, terr,
                                       sizeof terr);
            check(rc == 0 && cs != KL_SOCKET_INVALID,
                  "TCP connect reaches the seam listener");
            check(kl_socket_accept(ls, &as, terr, sizeof terr) == 0 &&
                  as != KL_SOCKET_INVALID,
                  "TCP listen seam accepts a connection");
            if (cs != KL_SOCKET_INVALID && as != KL_SOCKET_INVALID) {
                check(kl_socket_write(cs, "http", 4, terr, sizeof terr) == 4,
                      "TCP listener I/O write succeeds");
                char tb[8] = "";
                check(kl_socket_read(as, tb, sizeof tb, terr, sizeof terr) == 4 &&
                      !memcmp(tb, "http", 4),
                      "TCP listener I/O read succeeds");
            }
            kl_socket_close(cs); kl_socket_close(as); kl_socket_close(ls);
        }
        terr[0] = 0;
        check(kl_socket_tcp_listen(NULL, "127.0.0.1", 0, 4, NULL, terr,
                                   sizeof terr) == -1 && terr[0] &&
              kl_socket_tcp_listen(&ls, "", 0, 4, NULL, terr,
                                   sizeof terr) == -1 &&
              kl_socket_tcp_listen(&ls, "127.0.0.1", 70000, 4, NULL, terr,
                                   sizeof terr) == -1,
              "TCP listen rejects bad arguments");
    }

    // Stream-socket seam: stale-path cleanup, listen/accept/connect, I/O and
    // concrete errors for a missing endpoint or an overlong path.
    {
        char *sockdir = test_mkdtemp("kepler-sock");
        char spath[1024] = "";
        if (sockdir) snprintf(spath, sizeof spath, "%s/s.sock", sockdir);
        FILE *sf = spath[0] ? fopen(spath, "wb") : NULL;
        if (sf) fclose(sf);
        KlSocket ls = KL_SOCKET_INVALID, cs = KL_SOCKET_INVALID;
        KlSocket as = KL_SOCKET_INVALID;
        char serr[256] = "";
        char sbuf[16] = "";
        int rc = kl_socket_local_listen(&ls, spath, 4, serr, sizeof serr);
        check(rc == 0 && ls != KL_SOCKET_INVALID,
              "local socket listen replaces a stale path and binds");
        if (rc == 0) {
            rc = kl_socket_local_connect(&cs, spath, 500, serr, sizeof serr);
            check(rc == 0 && cs != KL_SOCKET_INVALID,
                  "local socket connect reaches the listener");
            rc = kl_socket_accept(ls, &as, serr, sizeof serr);
            check(rc == 0 && as != KL_SOCKET_INVALID,
                  "local socket accept returns a connected endpoint");
#if !defined(_WIN32)
            check(as != KL_SOCKET_INVALID && (fcntl(as, F_GETFD, 0) & FD_CLOEXEC),
                  "accepted socket is close-on-exec");
#endif
            KlSocketPoll pp[2] = {
                { .sock = as, .events = KL_SOCKET_POLL_READ },
                { .sock = cs, .events = KL_SOCKET_POLL_READ },
            };
            serr[0] = 0;
            check(kl_socket_poll(pp, 2, 20, serr, sizeof serr) == 0 &&
                  pp[0].revents == 0 && pp[1].revents == 0,
                  "socket poll reports a timeout when no endpoint is ready");
            check(kl_socket_write(cs, "ping", 4, serr, sizeof serr) == 4,
                  "socket write transfers the payload");
            serr[0] = 0;
            check(kl_socket_poll(pp, 2, 1000, serr, sizeof serr) >= 1 &&
                  (pp[0].revents & KL_SOCKET_POLL_READ),
                  "socket poll wakes on readable accepted endpoint");
            check(kl_socket_read(as, sbuf, sizeof sbuf, serr, sizeof serr) == 4 &&
                  !memcmp(sbuf, "ping", 4),
                  "socket read receives the payload");
            KlSocketPoll wpp = { cs, KL_SOCKET_POLL_WRITE, 0 };
            check(kl_socket_poll(&wpp, 1, 1000, serr, sizeof serr) >= 1 &&
                  (wpp.revents & KL_SOCKET_POLL_WRITE),
                  "socket poll reports a writable endpoint");
            check(kl_socket_set_timeouts(cs, 30000, 60000, serr,
                                         sizeof serr) == 0,
                  "separate socket receive/send timeouts succeed");
            check(kl_socket_shutdown_write(cs) == 0,
                  "socket write half-close succeeds");
            check(kl_socket_shutdown(cs) == 0, "socket shutdown succeeds");
            check(kl_socket_read(as, sbuf, sizeof sbuf, serr, sizeof serr) == 0,
                  "socket read reports clean EOF after peer shutdown");
            kl_socket_close(cs); kl_socket_close(as); kl_socket_close(ls);
        }
        kl_file_remove(spath, NULL, 0);
        serr[0] = 0;
        check(kl_socket_set_timeouts(KL_SOCKET_INVALID, 1, 1, serr,
                                     sizeof serr) == -1 && serr[0],
              "socket timeouts reject an invalid endpoint");

        serr[0] = 0;
        check(kl_socket_local_connect(&cs, spath, 0, serr, sizeof serr) == -1 &&
              serr[0], "connect to a missing socket reports a concrete error");
        char longpath[300];
        memset(longpath, 'x', sizeof longpath - 1);
        longpath[sizeof longpath - 1] = 0;
        serr[0] = 0;
        check(kl_socket_local_listen(&ls, longpath, 4, serr, sizeof serr) == -1 &&
              serr[0], "listen rejects an overlong socket path");
        serr[0] = 0;
        check(kl_socket_accept(KL_SOCKET_INVALID, &as, serr, sizeof serr) == -1 &&
              serr[0], "accept rejects an invalid listener");
        serr[0] = 0;
        check(kl_socket_read(KL_SOCKET_INVALID, sbuf, 1, serr, sizeof serr) == -1 &&
              serr[0] && kl_socket_write(KL_SOCKET_INVALID, "x", 1, serr,
                                         sizeof serr) == -1,
              "socket I/O rejects an invalid endpoint");
        check(kl_socket_shutdown(KL_SOCKET_INVALID) == -1 &&
              kl_socket_shutdown_write(KL_SOCKET_INVALID) == -1,
              "shutdown rejects an invalid endpoint");
        serr[0] = 0;
        check(kl_socket_poll(NULL, 1, 0, serr, sizeof serr) == -1 && serr[0],
              "socket poll rejects missing items");
        kl_socket_close(KL_SOCKET_INVALID);

        KlSocket sp[2] = { KL_SOCKET_INVALID, KL_SOCKET_INVALID };
        serr[0] = 0;
        check(kl_socket_pair_local(sp, serr, sizeof serr) == 0 &&
              sp[0] != KL_SOCKET_INVALID && sp[1] != KL_SOCKET_INVALID,
              "local socket pair creates connected endpoints");
        if (sp[0] != KL_SOCKET_INVALID && sp[1] != KL_SOCKET_INVALID) {
            check(kl_socket_write(sp[0], "wake", 4, serr, sizeof serr) == 4,
                  "local socket pair write succeeds");
            char wbuf[8] = "";
            check(kl_socket_read(sp[1], wbuf, sizeof wbuf, serr, sizeof serr) == 4 &&
                  !memcmp(wbuf, "wake", 4),
                  "local socket pair read receives the wake byte");
            check(kl_socket_peer_closed(sp[1], serr, sizeof serr) == 0,
                  "socket peer probe reports an open endpoint");
            check(kl_socket_write(sp[0], "drain", 5, serr, sizeof serr) == 5 &&
                  kl_socket_drain(sp[1], 16) == 5,
                  "socket drain discards queued bytes without blocking");
            check(kl_socket_drain(sp[1], 16) == 0,
                  "socket drain returns zero when nothing is queued");
            kl_socket_close(sp[0]);
            check(kl_socket_peer_closed(sp[1], serr, sizeof serr) == 1,
                  "socket peer probe detects a closed peer");
            kl_socket_close(sp[1]);
        }
        check(kl_socket_drain(KL_SOCKET_INVALID, 1) == -1 &&
              kl_socket_peer_closed(KL_SOCKET_INVALID, NULL, 0) == -1,
              "socket drain/probe reject an invalid endpoint");
        serr[0] = 0;
        check(kl_socket_pair_local(NULL, serr, sizeof serr) == -1 && serr[0],
              "local socket pair rejects a missing output");
        if (sockdir) {
            test_rmtree(sockdir);
            free(sockdir);
        }

        // Local datagram send seam: deliver one state line to a bound socket.
#if !defined(_WIN32)
        char dpath[220];
        snprintf(dpath, sizeof dpath, "/tmp/kepler-dgram-test-%ld.sock",
                 (long)getpid());
        unlink(dpath);
        int dg = socket(AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un dsa;
        memset(&dsa, 0, sizeof dsa);
        dsa.sun_family = AF_UNIX;
        snprintf(dsa.sun_path, sizeof dsa.sun_path, "%s", dpath);
        int bound = dg >= 0 &&
                    bind(dg, (struct sockaddr *)&dsa, sizeof dsa) == 0;
        serr[0] = 0;
        check(bound &&
              kl_socket_local_dgram_send(dpath, "READY=1", 7, serr,
                                         sizeof serr) == 0,
              "datagram seam sends a state line");
        if (bound) {
            char dbuf[32] = "";
            ssize_t dn = recv(dg, dbuf, sizeof dbuf - 1, 0);
            check(dn == 7 && !memcmp(dbuf, "READY=1", 7),
                  "datagram seam delivers the exact payload");
        }
        if (dg >= 0) close(dg);
        unlink(dpath);
        serr[0] = 0;
        check(kl_socket_local_dgram_send("/no/such/kepler-dgram.sock", "x", 1,
                                         serr, sizeof serr) == -1 && serr[0],
              "datagram seam reports a missing target");
#else
        serr[0] = 0;
        check(kl_socket_local_dgram_send("/no/such/kepler-dgram.sock", "x", 1,
                                         serr, sizeof serr) == -1 && serr[0],
              "datagram seam reports a missing target");
#endif
    }

    // Thread seam: start, idempotent join, handle free and bad arguments.
    {
        int value = 0;
        char terr[256] = "";
        KlThread *th = kl_thread_start(thread_worker, &value, terr, sizeof terr);
        check(th != NULL, "thread start launches a worker");
        if (th) {
            check(kl_thread_join(th, terr, sizeof terr) == 0 && value == 42,
                  "thread join waits for the worker and observes its result");
            check(kl_thread_join(th, terr, sizeof terr) == 0,
                  "thread join is idempotent");
            kl_thread_free(th);
        }
        terr[0] = 0;
        check(kl_thread_start(NULL, NULL, terr, sizeof terr) == NULL &&
              terr[0], "thread start rejects a NULL function");
        terr[0] = 0;
        check(kl_thread_join(NULL, terr, sizeof terr) == -1 && terr[0],
              "thread join rejects a NULL handle");
        kl_thread_free(NULL);

        volatile int seen = 0;
        KlThread *dth = kl_thread_start(thread_worker, (int *)&seen, terr,
                                        sizeof terr);
        check(dth != NULL, "thread start for detach launches a worker");
        if (dth) {
            kl_thread_detach(dth);
            for (int i = 0; i < 200 && !seen; i++) kl_sleep_ms(5);
            check(seen == 42,
                  "detached thread keeps running after handle release");
        }
        kl_thread_detach(NULL);
    }

    // Mutex/condvar seam: lock/unlock and a monotonic timed wait.
    KlMutex *mu = kl_mutex_new();
    KlCond *cv = kl_cond_new();
    check(mu && cv, "mutex/cond primitives allocate");
    if (mu && cv) {
        kl_mutex_lock(mu);
        int woken = kl_cond_wait_until(cv, mu, 1);
        check(woken == 0, "timed wait returns 0 after the deadline");
        long long tw0 = kl_platform_mono_ms();
        woken = kl_cond_wait_until(cv, mu, tw0 + 25);
        long long tw = kl_platform_mono_ms() - tw0;
        check(woken == 0 && tw >= 5 && tw < 2000,
              "timed wait uses the monotonic deadline clock");
        kl_mutex_unlock(mu);
        kl_cond_broadcast(cv);
    }
    kl_cond_free(cv);
    kl_mutex_free(mu);
    KlMutex *tmu = kl_mutex_new();
    if (tmu) {
        check(kl_mutex_trylock(tmu) == 1, "mutex trylock acquires a free mutex");
        check(kl_mutex_trylock(tmu) == 0, "mutex trylock reports a held mutex");
        kl_mutex_unlock(tmu);
        kl_mutex_free(tmu);
    }
    check(kl_mutex_trylock(NULL) == 0, "mutex trylock rejects NULL");
    kl_mutex_lock(NULL); kl_mutex_unlock(NULL); kl_cond_broadcast(NULL);
    kl_cond_free(NULL); kl_mutex_free(NULL);

    {
        KlMutex *rmu = kl_mutex_new_recursive();
        check(rmu != NULL, "recursive mutex allocates");
        if (rmu) {
            kl_mutex_lock(rmu);
            kl_mutex_lock(rmu);
            kl_mutex_unlock(rmu);
            kl_mutex_unlock(rmu);
            kl_mutex_free(rmu);
        }
    }

    // Once seam: concurrent callers run the initializer exactly once.
    {
        int once_flag = 0;
        g_once_calls = 0;
        KlThread *w[4];
        char terr[128] = "";
        for (int i = 0; i < 4; i++)
            w[i] = kl_thread_start(once_worker, &once_flag, terr, sizeof terr);
        for (int i = 0; i < 4; i++) {
            if (w[i]) { kl_thread_join(w[i], terr, sizeof terr); kl_thread_free(w[i]); }
        }
        kl_once(&once_flag, once_probe);
        check(g_once_calls == 1, "once seam runs the initializer once");
        check(kl_once(NULL, once_probe) == -1 && kl_once(&once_flag, NULL) == -1,
              "once seam rejects invalid arguments");
    }

    // Signal seam: install a stop handler and observe a delivered signal.
    {
        g_sig_seen = 0;
        int rc = kl_signal_set_stop(test_sig_handler);
        check(rc == 0, "stop signal handlers install");
        if (rc == 0) {
            raise(SIGINT);
            check(g_sig_seen == SIGINT, "stop handler receives SIGINT");
        }
        check(kl_signal_set_stop(NULL) == -1, "signal seam rejects NULL handler");
        int wrc = kl_signal_set_winch(test_sig_handler);
#if defined(SIGWINCH)
        check(wrc == 0, "winch handler installs where SIGWINCH exists");
#else
        check(wrc == -1, "winch handler reports unsupported platform");
#endif
    }

    // Environment seam: set, observe and unset without leaking POSIX calls.
    {
        kl_env_set("KEPLER_PLATFORM_TEST_ENV", NULL);
        check(kl_env_set("KEPLER_PLATFORM_TEST_ENV", "yes") == 0 &&
              getenv("KEPLER_PLATFORM_TEST_ENV") &&
              !strcmp(getenv("KEPLER_PLATFORM_TEST_ENV"), "yes"),
              "environment seam sets a value");
        check(kl_env_set("KEPLER_PLATFORM_TEST_ENV", NULL) == 0 &&
              getenv("KEPLER_PLATFORM_TEST_ENV") == NULL,
              "environment seam removes a value");
        check(kl_env_set(NULL, "x") == -1 && kl_env_set("", "x") == -1,
              "environment seam rejects an empty name");
    }

    // Monotonic nanosecond seam and wall clock.
    {
        long long n0 = kl_platform_mono_ns();
        kl_sleep_ms(2);
        long long n1 = kl_platform_mono_ns();
        check(n0 > 0 && n1 >= n0 && kl_platform_real_ms() > 0,
              "monotonic nanosecond and wall clocks advance");
    }

    // Directory creation seam: nested parents, idempotence, and a concrete
    // error when a path component is a regular file.
    char *dbase = test_mkdtemp("kepler-dir-test");
    char dnested[1024], dfile[1024];
    if (dbase) {
        snprintf(dnested, sizeof dnested, "%s/a/b/c", dbase);
        snprintf(dfile, sizeof dfile, "%s/file", dbase);
    } else {
        dnested[0] = dfile[0] = 0;
    }
    char derr[256] = "";
    check(dbase != NULL &&
          kl_dir_create_p(dnested, 0700, derr, sizeof derr) == 0,
          "nested directory tree is created");
    check(dbase != NULL && kl_file_directory(dnested),
          "created directory exists as a directory");
    check(dbase != NULL &&
          kl_dir_create_p(dnested, 0700, derr, sizeof derr) == 0,
          "creating an existing directory succeeds");
    check(kl_dir_create_p(cwdbuf, 0755, derr, sizeof derr) == 0,
          "existing directory path is accepted");
    FILE *df = dbase ? fopen(dfile, "wb") : NULL;
    if (df) { fputs("x", df); fclose(df); }
    derr[0] = 0;
    check(dbase != NULL &&
          kl_dir_create_p(dfile, 0700, derr, sizeof derr) == -1 && derr[0],
          "regular file cannot be used as a directory");
    derr[0] = 0;
    check(kl_dir_create_p("", 0700, derr, sizeof derr) == -1 && derr[0] &&
          kl_dir_create_p(NULL, 0700, derr, sizeof derr) == -1,
          "empty directory path fails with a concrete error");
    if (dbase) {
        test_rmtree(dbase);
        free(dbase);
    }

    // Hard link seam: a new name resolves to the same underlying file.
    {
        char *lbase = test_mkdtemp("kepler-link");
        char lsrc[1024], ldst[1024];
        if (lbase) {
            snprintf(lsrc, sizeof lsrc, "%s/src", lbase);
            snprintf(ldst, sizeof ldst, "%s/dst", lbase);
            FILE *lf = fopen(lsrc, "wb");
            if (lf) { fputs("link", lf); fclose(lf); }
            check(kl_file_hardlink(lsrc, ldst) == 0 &&
                  kl_file_hardlink("", ldst) == -1 &&
                  kl_file_hardlink(lsrc, ldst) == -1,
                  "hardlink seam links existing files and rejects bad calls");
            test_rmtree(lbase);
            free(lbase);
        } else {
            check(0, "hardlink seam temp dir");
        }
    }

    // Atomic replacement: success, overwrite, and a failed writer preserving
    // the previous contents.
    char *abase = test_mkdtemp("kepler-atomic-test");
    char apath[1024];
    if (abase) snprintf(apath, sizeof apath, "%s/atomic.txt", abase);
    else apath[0] = 0;
    char aerr[256] = "";
    check(abase != NULL &&
          kl_write_file_atomic(apath, atomic_ok, (void *)"hello", aerr,
                               sizeof aerr) == 0,
          "atomic write creates a new file");
    char abuf[128] = "";
    FILE *af = fopen(apath, "rb");
    if (af) { size_t n = fread(abuf, 1, sizeof abuf - 1, af); abuf[n] = 0; fclose(af); }
    check(!strcmp(abuf, "hello"), "atomic write stores the full content");
    check(kl_write_file_atomic(apath, atomic_ok, (void *)"world!", aerr,
                               sizeof aerr) == 0,
          "atomic write replaces an existing file");
    abuf[0] = 0;
    af = fopen(apath, "rb");
    if (af) { size_t n = fread(abuf, 1, sizeof abuf - 1, af); abuf[n] = 0; fclose(af); }
    check(!strcmp(abuf, "world!"), "replacement content is visible whole");
    check(kl_write_file_atomic(apath, atomic_fail, NULL, aerr,
                               sizeof aerr) != 0 && aerr[0],
          "failed writer reports an error");
    abuf[0] = 0;
    af = fopen(apath, "rb");
    if (af) { size_t n = fread(abuf, 1, sizeof abuf - 1, af); abuf[n] = 0; fclose(af); }
    check(!strcmp(abuf, "world!"), "failed writer leaves the old file intact");
    check(kl_write_file_atomic("", atomic_ok, NULL, aerr, sizeof aerr) == -1 &&
          kl_write_file_atomic(apath, NULL, NULL, aerr, sizeof aerr) == -1,
          "atomic write rejects bad arguments");
    check(kl_write_file_atomic_mode(apath, atomic_ok, (void *)"hello", 0600,
                                    aerr, sizeof aerr) == 0,
          "atomic write with an explicit mode succeeds");
    {
        char racp[1024] = "";
        int race_ok = abase &&
            snprintf(racp, sizeof racp, "%s/atomic-race.txt", abase) > 0 &&
            kl_write_file_atomic_bytes(racp, "initial", 7, 0600, aerr,
                                       sizeof aerr) == 0;
        AtomicReader rd = { racp, 0, 0, 0 };
        char rterr[128] = "";
        KlThread *rt = race_ok
            ? kl_thread_start(atomic_reader_worker, &rd, rterr,
                              sizeof rterr)
            : NULL;
        race_ok = race_ok && rt != NULL;
        for (int i = 0; race_ok && i < 100; i++) {
            if (kl_write_file_atomic_bytes(racp, "payload", 7, 0600, aerr,
                                           sizeof aerr) != 0)
                race_ok = 0;
        }
        rd.stop = 1;
        if (rt) {
            if (kl_thread_join(rt, rterr, sizeof rterr) != 0) race_ok = 0;
            kl_thread_free(rt);
        }
        race_ok = race_ok && !rd.failed && rd.reads > 0;
        if (racp[0]) kl_file_remove(racp, NULL, 0);
        check(race_ok, "concurrent reads do not block atomic replacement");
    }
#if !defined(_WIN32)
    {
        struct stat mst;
        check(stat(apath, &mst) == 0 && (mst.st_mode & 0777) == 0600,
              "atomic mode write applies the requested permissions");
    }
#endif
    {
        char gpath[1024] = "";
        char gdir[512] = "";
        FILE *gf = NULL;
        if (kl_platform_tmp_dir(gdir, sizeof gdir) == 0) {
            snprintf(gpath, sizeof gpath, "%s/kepler-getline-%ld.tmp",
                     gdir, kl_process_id());
            gf = fopen(gpath, "w+b");
        }
        char *gline = NULL; size_t gcap = 0;
        int gok = gf && fputs("one\n\nlast", gf) >= 0 &&
                  fflush(gf) == 0 && fseek(gf, 0, SEEK_SET) == 0;
        long g1 = gok ? kl_file_getline(&gline, &gcap, gf) : -1;
        long g2 = gok ? kl_file_getline(&gline, &gcap, gf) : -1;
        long g3 = gok ? kl_file_getline(&gline, &gcap, gf) : -1;
        long g4 = gok ? kl_file_getline(&gline, &gcap, gf) : -1;
        check(g1 == 4 && g2 == 1 && g3 == 4 && g4 == -1 &&
              kl_file_getline(&gline, &gcap, NULL) == -1,
              "getline seam reads lines through EOF");
        free(gline);
        if (gf) fclose(gf);
        if (gpath[0]) kl_file_remove(gpath, NULL, 0);
    }
    {
        char spath2[1024] = "";
        char sdir[512] = "";
        FILE *sf = NULL;
        if (kl_platform_tmp_dir(sdir, sizeof sdir) == 0) {
            snprintf(spath2, sizeof spath2, "%s/kepler-seek-%ld.tmp",
                     sdir, kl_process_id());
            sf = fopen(spath2, "w+b");
        }
        int sok = sf && fputs("abcdef", sf) >= 0 && fflush(sf) == 0;
        long long p0 = sok ? kl_file_tell(sf) : -1;
        long long p1 = (sok && kl_file_seek(sf, 2, SEEK_SET) == 0)
                           ? kl_file_tell(sf) : -1;
        int c = sok ? fgetc(sf) : EOF;
        long long p2 = sok ? kl_file_tell(sf) : -1;
        check(sok && p0 == 6 && p1 == 2 && c == 'c' && p2 == 3 &&
              kl_file_tell(NULL) == -1 &&
              kl_file_seek(NULL, 0, SEEK_SET) == -1 &&
              kl_file_seek(sf, -100, SEEK_SET) == -1,
              "tell/seek seam tracks 64-bit offsets and rejects errors");
        if (sf) fclose(sf);
        if (spath2[0]) kl_file_remove(spath2, NULL, 0);
    }
    {
        void *mdata = NULL; size_t msize = 0; int mmapped = 0;
        char merr[128] = "";
        int mrc = kl_file_map_readonly(apath, &mdata, &msize,
                                       &mmapped, merr, sizeof merr);
        check(mrc == 0 && mdata && msize == 5 &&
              !memcmp(mdata, "hello", 5) &&
              kl_file_map_readonly("/definitely/no/such/file", &mdata,
                                   &msize, &mmapped, merr,
                                   sizeof merr) == -1 && merr[0],
              "file mapping seam maps files and reports failures");
        kl_file_unmap(mdata, msize, mmapped);
        check(kl_file_map_readonly("", &mdata, &msize, &mmapped,
                                   merr, sizeof merr) == -1,
              "file mapping seam rejects empty paths");
    }
    check(kl_platform_cpu_count() >= 1 && kl_platform_page_size() > 0 &&
          kl_process_uid() >= 0,
          "platform facts report cpu count, page size and uid");
    if (abase) {
        test_rmtree(abase);
        free(abase);
    }

    // Time seam: known epoch round-trips through UTC and local conversions.
    struct tm tmv;
    memset(&tmv, 0, sizeof tmv);
    check(kl_time_utc((time_t)0, &tmv) == 0 &&
          tmv.tm_year == 70 && tmv.tm_mon == 0 && tmv.tm_mday == 1 &&
          tmv.tm_hour == 0 && tmv.tm_min == 0 && tmv.tm_sec == 0,
          "UTC time conversion reports the Unix epoch");
    struct tm rt = { 0 };
    rt.tm_year = 100; rt.tm_mon = 1; rt.tm_mday = 29; rt.tm_hour = 12;
    rt.tm_min = 34; rt.tm_sec = 56;
    time_t epoch = kl_time_utc_to_epoch(&rt);
    struct tm back;
    memset(&back, 0, sizeof back);
    check(epoch != (time_t)-1 && kl_time_utc(epoch, &back) == 0 &&
          back.tm_year == 100 && back.tm_mon == 1 && back.tm_mday == 29 &&
          back.tm_hour == 12 && back.tm_min == 34 && back.tm_sec == 56,
          "UTC epoch conversion round-trips");
    struct tm local;
    check(kl_time_local(epoch, &local) == 0 &&
          kl_time_local_to_epoch(&local) == epoch,
          "local time conversion round-trips");
    check(kl_time_local(epoch, NULL) == -1 &&
          kl_time_utc(epoch, NULL) == -1 &&
          kl_time_local_to_epoch(NULL) == (time_t)-1 &&
          kl_time_utc_to_epoch(NULL) == (time_t)-1,
          "time seam rejects NULL arguments");

    // Native host facts seam: system identity, memory, disk and optional
    // battery information are all returned through platform-neutral structs.
    KlPlatformSystem ps;
    char perr[128] = "";
    check(kl_platform_system(&ps, perr, sizeof perr) == 0 &&
          ps.host[0] && ps.os[0] && ps.machine[0] && ps.kernel[0],
          "platform system info reports host, os, machine and kernel");
    perr[0] = 0;
    check(kl_platform_system(NULL, perr, sizeof perr) == -1 && perr[0],
          "platform system info rejects NULL output");
    KlPlatformMemory pm;
    check(kl_platform_memory(&pm) == 0 && pm.total_bytes > 0 &&
          pm.available_bytes <= pm.total_bytes,
          "platform memory info reports non-zero totals");
    check(kl_platform_memory(NULL) == -1, "platform memory rejects NULL output");
    long long mono0 = kl_platform_mono_ms();
    kl_sleep_ms(2);
    long long mono1 = kl_platform_mono_ms();
    check(mono0 >= 0 && mono1 >= mono0 && kl_platform_real_ms() > 0,
          "platform clocks report monotonic and wall time");
    long uptime = kl_platform_uptime_sec();
    check(uptime == -1 || uptime >= 0, "platform uptime returns seconds or -1");
    double loads[3] = { -1, -1, -1 };
    int lrc = kl_platform_load_average(loads);
    check((lrc == 0 && loads[0] >= 0 && loads[1] >= 0 && loads[2] >= 0) ||
          (lrc == -1 && kl_platform_load_average(NULL) == -1),
          "platform load average returns three readings or is unavailable");
    char cpumodel[256] = "x";
    int crc = kl_platform_cpu_model(cpumodel, sizeof cpumodel);
    check((crc == 0 && cpumodel[0]) || (crc == -1 && !cpumodel[0]),
          "platform cpu model reports a description or is unavailable");
    check(kl_platform_cpu_model(NULL, 0) == -1 &&
          kl_platform_cpu_model(cpumodel, 1) == -1 && !cpumodel[0],
          "platform cpu model rejects missing output or tiny buffers");
    unsigned long long dt = 0, dfree = 0;
    check(kl_platform_disk(".", &dt, &dfree) == 0 && dt > 0 && dfree <= dt &&
          kl_platform_disk("", &dt, &dfree) == -1 &&
          kl_platform_disk("./", NULL, NULL) == 0,
          "platform disk info reports filesystem totals");
    int bpct = -1;
    char bstat[64] = "x";
    int brc = kl_platform_battery(&bpct, bstat, sizeof bstat);
    check(brc == 0 ? (bpct >= 0 && bpct <= 100) : (brc == -1),
          "platform battery info returns a valid reading or is unavailable");
    char hbuf[2];
    check(kl_platform_home_dir(NULL, 0) == -1 &&
          kl_platform_home_dir(hbuf, sizeof hbuf) == -1,
          "platform home rejects tiny buffers");
    char hbig[4096];
    int hrc = kl_platform_home_dir(hbig, sizeof hbig);
    check(hrc == 0 || hrc == -1, "platform home lookup is safe");

    {
        const char *jnum = " 42 ";
        KlJsonCur jv = { jnum, jnum + strlen(jnum) };
        check(kl_json_ll(jv) == 42, "json integer parser accepts padded number");
        const char *jbad = "123abc";
        jv = (KlJsonCur){ jbad, jbad + strlen(jbad) };
        check(kl_json_ll(jv) == -1, "json integer parser rejects trailing junk");
        const char *jdouble = " 2.5 ";
        jv = (KlJsonCur){ jdouble, jdouble + strlen(jdouble) };
        check(kl_json_double(jv) == 2.5, "json double parser accepts padded number");
        const char *jdbad = "1.5x";
        jv = (KlJsonCur){ jdbad, jdbad + strlen(jdbad) };
        check(kl_json_double(jv) == -1, "json double parser rejects trailing junk");
        const char *jskipbad = "tru";
        const char *jend = NULL;
        check(kl_json_skip(jskipbad, jskipbad + strlen(jskipbad), &jend, 0) == -1,
              "json skip rejects malformed literal");
        const char *jnumlead = "01";
        check(kl_json_skip(jnumlead, jnumlead + strlen(jnumlead), &jend, 0) == -1,
              "json skip rejects leading-zero number");
        const char *jarr = "[1,]";
        KlJsonCur ja = { jarr, jarr + strlen(jarr) }, je;
        int jr = kl_json_arr_next(&ja, &je);
        check(jr == 1 && kl_json_arr_next(&ja, &je) == -1,
              "json array parser rejects trailing comma");
    }

    if (old_xdg[0]) kl_env_set("XDG_DATA_HOME", old_xdg);
    if (old_home[0]) kl_env_set("HOME", old_home);

    printf(fails ? "test_platform: %d failure(s)\n" : "test_platform: all checks passed\n",
           fails);
    return fails ? 1 : 0;
}
