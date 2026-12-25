// test_launch — per-slot launch state, card profiles and cache envelopes.
// The pure helpers need no GPU; hardware-dependent checks are skipped cleanly
// when no CUDA device is available.
#include "gpu.h"
#include "kl_platform.h"
#include "test_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) {
    printf("%-64s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static void make_strict(char *buf, size_t cap, const GpuCacheIdentity *id,
                        const char *rules) {
    snprintf(buf, cap,
             "{\"schema\": %d, \"platform\": \"%s\", \"gpu\": \"%s\", "
             "\"pci\": \"%s\", \"sm\": %d, \"n_sm\": %d, \"driver\": %d, "
             "\"kernel_hash\": \"%s\", \"profile\": \"%s\", \"rules\": [%s]}",
             id->schema, id->platform, id->gpu, id->pci, id->sm, id->n_sm,
             id->driver, id->kernel_hash, id->profile, rules);
}

int main(void) {
    char *dir = test_mkdtemp("test_launch");
    check(dir != NULL, "temp dir");
    if (!dir) return 1;

    // Path naming: device name is sanitised, the per-user cache root wins,
    // the home directory is the fallback and the file carries gpu, driver
    // and sm.
#if defined(_WIN32)
    const char *cache_env = "LOCALAPPDATA";
    const char *home_env = "USERPROFILE";
#else
    const char *cache_env = "XDG_CACHE_HOME";
    const char *home_env = "HOME";
#endif
    char path[1024], cache_base[1024], want_path[1200];
    kl_env_set(cache_env, dir);
    kl_env_set("KLLM_AUTOTUNE_FILE", NULL);
    check(gpu_autotune_cache_path(path, sizeof path, "GeForce GT 740M", 12345, 30) == 0,
          "cache path: formats");
    check(kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", cache_base,
                              sizeof cache_base) == 0 &&
          snprintf(want_path, sizeof want_path,
                   "%s/autotune-GeForce_GT_740M-12345-30.json", cache_base) > 0 &&
          !strcmp(path, want_path),
          "cache path: cache root + sanitised gpu/driver/sm");
    check(gpu_autotune_cache_path(path, sizeof path, "a/b:c", 0, 86) == 0 &&
          strstr(path, "autotune-a_b_c-0-86.json") != NULL,
          "cache path: punctuation becomes underscore");
    kl_env_set(cache_env, NULL);
    kl_env_set(home_env, dir);
    check(kl_platform_app_dir(KLLM_APPDIR_CACHE, "kepler", cache_base,
                              sizeof cache_base) == 0 &&
          gpu_autotune_cache_path(path, sizeof path, "Card", 1, 61) == 0 &&
          !strncmp(path, dir, strlen(dir)) &&
          snprintf(want_path, sizeof want_path,
                   "%s/autotune-Card-1-61.json", cache_base) > 0 &&
          !strcmp(path, want_path),
          "cache path: HOME fallback");
    kl_env_set(cache_env, dir);

    // Legacy parser (sm/driver only) remains available for old callers.
    char fpath[1200];
    snprintf(fpath, sizeof fpath, "%s/cache.json", dir);
    const char *legacy =
        "{\n"
        "  \"sm\": 30, \"gpu\": \"GeForce GT 740M\", \"driver\": 12345,\n"
        "  \"rules\": [\n"
        "    {\"fmt\": \"Q6_K\", \"M\": 248320, \"K\": 1024, \"R\": 8, \"W\": 2},\n"
        "    {\"fmt\": \"Q4_K\", \"M\": 1024, \"K\": 3584, \"R\": 4, \"W\": 8}\n"
        "  ]\n"
        "}\n";
    put(fpath, legacy);
    gpu_clear_shapes();
    int n = gpu_load_launch_cache(fpath, 30, 12345);
    int R = 0, W = 0;
    const char *src = gpu_shape_cfg(QF_Q6K, 248320, 1024, &R, &W);
    check(n == 2, "legacy cache: two rules applied");
    check(src && !strcmp(src, "tuned") && R == 8 && W == 2,
          "legacy cache: overrides per-shape Q6_K geometry");
    check(gpu_shape_cfg(QF_Q4K, 1024, 3584, &R, &W) != NULL && R == 4 && W == 8,
          "legacy cache: second rule present");
    check(gpu_load_launch_cache(fpath, 50, 12345) < 0, "legacy cache: wrong sm rejected");
    check(gpu_load_launch_cache(fpath, 30, 999) < 0, "legacy cache: wrong driver rejected");
    check(gpu_load_launch_cache("/no/such/autotune.json", 30, 12345) < 0,
          "legacy cache: missing file rejected");

    put(fpath, "{\"sm\": 30, \"driver\": 12345, \"rules\": [{\"fmt\": \"Q6_K\", \"M\": 1, \"K\": 2, \"R\": 4, \"W\": 4}");
    gpu_clear_shapes();
    check(gpu_load_launch_cache(fpath, 30, 12345) < 0 &&
          gpu_shape_cfg(QF_Q6K, 1, 2, &R, &W) == NULL,
          "cache: truncated JSON rejected without partial rules");

    put(fpath, "{\"sm\": 30, \"rules\": [{\"fmt\": \"BOGUS\", \"M\": 1, \"K\": 2, \"R\": 4, \"W\": 4},"
               "{\"fmt\": \"Q6_K\", \"M\": 1, \"K\": 2, \"R\": 99, \"W\": 4}]}");
    gpu_clear_shapes();
    check(gpu_load_launch_cache(fpath, 30, 12345) == 0, "cache: invalid rules skipped");

    // Strict envelope: every identity field is required and must match.
    GpuCacheIdentity id;
    memset(&id, 0, sizeof id);
    id.schema = GPU_CACHE_SCHEMA;
    snprintf(id.platform, sizeof id.platform, "linux");
    snprintf(id.gpu, sizeof id.gpu, "GeForce GT 740M");
    snprintf(id.pci, sizeof id.pci, "0000:01:00.0");
    id.sm = 30; id.n_sm = 2; id.driver = 12345;
    snprintf(id.kernel_hash, sizeof id.kernel_hash, "0123456789abcdef");
    snprintf(id.profile, sizeof id.profile, "gt-740m");
    char jb[2048];
    make_strict(jb, sizeof jb, &id,
                "{\"fmt\": \"Q6_K\", \"M\": 248320, \"K\": 1024, \"R\": 8, \"W\": 2}");
    put(fpath, jb);
    gpu_clear_shapes();
    check(gpu_load_launch_cache_for(fpath, &id) == 1 &&
          gpu_shape_cfg(QF_Q6K, 248320, 1024, &R, &W) != NULL && R == 8 && W == 2,
          "envelope: matching cache applied");

    GpuCacheIdentity bad = id;
    bad.schema = GPU_CACHE_SCHEMA - 1;
    check(gpu_load_launch_cache_for(fpath, &bad) < 0, "envelope: wrong schema rejected");
    bad = id; snprintf(bad.platform, sizeof bad.platform, "windows");
    check(gpu_load_launch_cache_for(fpath, &bad) < 0, "envelope: wrong platform rejected");
    bad = id; snprintf(bad.gpu, sizeof bad.gpu, "GeForce GTX 880M");
    check(gpu_load_launch_cache_for(fpath, &bad) < 0, "envelope: wrong gpu rejected");
    bad = id; snprintf(bad.pci, sizeof bad.pci, "0000:02:00.0");
    check(gpu_load_launch_cache_for(fpath, &bad) < 0, "envelope: wrong pci rejected");
    bad = id; bad.n_sm = 4;
    check(gpu_load_launch_cache_for(fpath, &bad) < 0, "envelope: wrong n_sm rejected");
    bad = id; bad.driver = 999;
    check(gpu_load_launch_cache_for(fpath, &bad) < 0, "envelope: wrong driver rejected");
    bad = id; snprintf(bad.kernel_hash, sizeof bad.kernel_hash, "fedcba9876543210");
    check(gpu_load_launch_cache_for(fpath, &bad) < 0, "envelope: wrong kernel_hash rejected");

    // Card identity is the normalized name + hardware facts, not the sm.
    // Disable external overlays for deterministic built-in checks.
    kl_env_set("KLLM_PROFILES", "off");
    check(gpu_profile_for_device("NVIDIA GeForce GT 740M", 30, 2) != NULL &&
          !strcmp(gpu_profile_for_device("NVIDIA GeForce GT 740M", 30, 2), "gt-740m"),
          "profile: GT 740M matched by normalized name");
    check(gpu_profile_for_device("GeForce GT 740M", 30, 2) != NULL,
          "profile: vendor prefix is optional");
    check(gpu_profile_for_device("NVIDIA GeForce GTX 880M", 30, 8) == NULL,
          "profile: GTX 880M does not inherit sm_30 GT 740M rows");
    check(gpu_profile_for_device("NVIDIA GeForce GT 740M", 30, 8) == NULL,
          "profile: same name with different n_sm rejected");
    kl_env_set("KLLM_PROFILE", "generic");
    check(gpu_profile_for_device("NVIDIA GeForce GT 740M", 30, 2) == NULL,
          "profile: KLLM_PROFILE=generic disables matching");
    kl_env_set("KLLM_PROFILE", NULL);

    gpu_clear_shapes();
    check(gpu_apply_builtin_plan("gt-740m") == 3 &&
          gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) != NULL && R == 8 && W == 2,
          "plan: built-in rows apply only to their profile");
    gpu_clear_shapes();
    check(gpu_apply_builtin_plan("gtx-880m") == 0 &&
          gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) == NULL,
          "plan: unknown profile gets no built-in rows");

    // Trusted external overlays: data-only JSON with aliases and rows.
    char pdir[1200], pdir2[1200], pbad[1200], pfile[1300], pfile2[1300];
    snprintf(pdir, sizeof pdir, "%s/prof-a", dir);
    snprintf(pdir2, sizeof pdir2, "%s/prof-b", dir);
    snprintf(pbad, sizeof pbad, "%s/prof-bad", dir);
    kl_dir_create_p(pdir, 0700, NULL, 0); kl_dir_create_p(pdir2, 0700, NULL, 0); kl_dir_create_p(pbad, 0700, NULL, 0);
    snprintf(pfile, sizeof pfile, "%s/gtx.json", pdir);
    put(pfile,
        "{\"schema\": 1, \"id\": \"gtx-880m\","
        " \"aliases\": [\"NVIDIA GeForce GTX 880M\", \"GTX 880M\"],"
        " \"status\": \"reported\", \"source\": \"test\","
        " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024,"
        " \"R\": 4, \"W\": 8}]}");
    kl_env_set("KLLM_PROFILES", NULL);
    kl_env_set("KLLM_PROFILES_DIR", pdir);
    const char *oid = gpu_profile_for_device("NVIDIA GeForce GTX 880M", 30, 8);
    check(oid && !strcmp(oid, "gtx-880m"),
          "overlay: alias matches a new card profile");
    oid = gpu_profile_for_device("NVIDIA GeForce GT 740M", 30, 2);
    check(oid && !strcmp(oid, "gt-740m"),
          "overlay: built-in profile still wins by exact name");
    gpu_clear_shapes();
    check(gpu_apply_overlay_plan("gtx-880m") == 1 &&
          gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) != NULL &&
          R == 4 && W == 8,
          "overlay: rows apply only for their profile");
    check(gpu_shape_kernel(QF_Q6K, 512, 1024) != NULL &&
          !strcmp(gpu_shape_kernel(QF_Q6K, 512, 1024), "ptx-gemv"),
          "kernel: rows name the default trusted candidate");
    check(gpu_set_launch_shape_kernel(QF_Q6K, 512, 1024, 4, 4, "evil") < 0 &&
          gpu_set_launch_shape_kernel(QF_Q6K, 512, 1024, 9, 4,
                                      "ptx-gemv") < 0,
          "kernel: unknown id or out-of-range R/W rejected");
    check(gpu_set_launch_shape_kernel(QF_Q6K, 512, 1024, 4, 4,
                                      "ptx-gemv") == 0 &&
          gpu_shape_kernel(QF_Q6K, 512, 1024) != NULL,
          "kernel: known trusted id accepted");
    gpu_clear_shapes();
    check(gpu_apply_overlay_plan("gt-740m") == 0 &&
          gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) == NULL,
          "overlay: another profile gets no foreign rows");
    int orows = -1, ofiles = -1;
    check(gpu_profile_overlay_stats("gtx-880m", &orows, &ofiles) == 0 &&
          orows == 1 && ofiles == 1,
          "overlay: stats count rows and files for the profile");
    check(gpu_profile_overlay_stats("gt-740m", &orows, &ofiles) == 0 &&
          orows == 0 && ofiles == 0,
          "overlay: stats exclude other profiles");
    kl_env_set("KLLM_PROFILE", "gtx-880m");
    oid = gpu_profile_for_device("some unrelated adapter", 30, 8);
    check(oid && !strcmp(oid, "gtx-880m"),
          "overlay: KLLM_PROFILE selects an overlay id");
    kl_env_set("KLLM_PROFILE", "no-such-profile");
    check(gpu_profile_for_device("NVIDIA GeForce GTX 880M", 30, 8) == NULL,
          "profile: unknown KLLM_PROFILE falls back to generic");
    kl_env_set("KLLM_PROFILE", NULL);
    kl_env_set("KLLM_PROFILES", "off");
    check(gpu_profile_for_device("NVIDIA GeForce GTX 880M", 30, 8) == NULL,
          "overlay: KLLM_PROFILES=off disables external files");
    kl_env_set("KLLM_PROFILES", NULL);

    // Directory order is explicit: later trusted dirs override earlier rows.
    snprintf(pfile, sizeof pfile, "%s/gt.json", pdir);
    put(pfile,
        "{\"schema\": 1, \"id\": \"gt-740m\","
        " \"aliases\": [\"NVIDIA GeForce GT 740M\"],"
        " \"status\": \"verified\","
        " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024,"
        " \"R\": 4, \"W\": 4}]}");
    snprintf(pfile2, sizeof pfile2, "%s/gt.json", pdir2);
    put(pfile2,
        "{\"schema\": 1, \"id\": \"gt-740m\","
        " \"aliases\": [\"NVIDIA GeForce GT 740M\"],"
        " \"status\": \"verified\","
        " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024,"
        " \"R\": 2, \"W\": 2}]}");
    char pdirs[2600];
    snprintf(pdirs, sizeof pdirs, "%s%c%s", pdir, kl_path_list_sep(), pdir2);
    kl_env_set("KLLM_PROFILES_DIR", pdirs);
    gpu_clear_shapes();
    check(gpu_apply_builtin_plan("gt-740m") == 3 &&
          gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) != NULL &&
          R == 8 && W == 2,
          "overlay: built-in rows form the baseline");
    check(gpu_apply_overlay_plan("gt-740m") == 2 &&
          gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) != NULL &&
          R == 2 && W == 2,
          "overlay: later trusted dir wins on the same shape");
    check(gpu_profile_overlay_stats("gt-740m", &orows, &ofiles) == 0 &&
          orows == 2 && ofiles == 2,
          "overlay: layered files accumulate in stats");

    // Invalid or forbidden files are rejected as a whole; symlinks and
    // non-.json files are not loaded from a trusted directory.
    kl_env_set("KLLM_PROFILES_DIR", pbad);
    snprintf(pfile, sizeof pfile, "%s/bad.json", pbad);
    const char *bad_alias = "NVIDIA GeForce Overlay Bad";
    put(pfile,
        "{\"schema\": 1, \"id\": \"bad-card\","
        " \"aliases\": [\"NVIDIA GeForce Overlay Bad\"], \"sm\": 30,"
        " \"rows\": []}");
    check(gpu_profile_for_device(bad_alias, 30, 2) == NULL,
          "overlay: forbidden hardware field rejects the file");
    put(pfile,
        "{\"schema\": 2, \"id\": \"bad-card\","
        " \"aliases\": [\"NVIDIA GeForce Overlay Bad\"], \"rows\": []}");
    check(gpu_profile_for_device(bad_alias, 30, 2) == NULL,
          "overlay: unsupported schema rejected");
    put(pfile,
        "{\"schema\": 1, \"id\": \"bad-card\","
        " \"aliases\": [\"NVIDIA GeForce Overlay Bad\"],"
        " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 1, \"K\": 2,"
        " \"R\": 99, \"W\": 4}]}");
    check(gpu_profile_for_device(bad_alias, 30, 2) == NULL,
          "overlay: out-of-range row rejects the file");
    put(pfile,
        "{\"schema\": 1, \"id\": \"bad-card\","
        " \"aliases\": [\"NVIDIA GeForce Overlay Bad\"],"
        " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 1, \"K\": 2,"
        " \"R\": 4, \"W\": 4, \"kernel\": \"evil\"}]}");
    check(gpu_profile_for_device(bad_alias, 30, 2) == NULL,
          "overlay: unknown kernel candidate rejects the file");
    put(pfile,
        "{\"schema\": 1, \"id\": \"bad-card\","
        " \"aliases\": [\"NVIDIA GeForce Overlay Bad\"],"
        " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 1, \"K\": 2,"
        " \"R\": 4, \"W\": 4, \"ptx\": \"evil.ptx\"}]}");
    check(gpu_profile_for_device(bad_alias, 30, 2) == NULL,
          "overlay: raw ptx path field rejects the file");
    put(pfile,
        "{\"schema\": 1, \"id\": \"ok-card\","
        " \"aliases\": [\"NVIDIA GeForce Overlay Good\"],"
        " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 1, \"K\": 2,"
        " \"R\": 4, \"W\": 4, \"kernel\": \"ptx-gemv\"}]}");
    check(gpu_profile_for_device("NVIDIA GeForce Overlay Good", 30, 2) != NULL &&
          gpu_apply_overlay_plan("ok-card") == 1 &&
          gpu_shape_kernel(QF_Q6K, 1, 2) != NULL &&
          !strcmp(gpu_shape_kernel(QF_Q6K, 1, 2), "ptx-gemv"),
          "overlay: known trusted kernel id is accepted");
    remove(pfile);
    put(pfile,
        "{\"schema\": 1, \"id\": \"bad-card\","
        " \"aliases\": [\"NVIDIA GeForce Overlay Bad\"], \"rows\": [");
    check(gpu_profile_for_device(bad_alias, 30, 2) == NULL,
          "overlay: truncated JSON rejected");
    remove(pfile);
    snprintf(pfile, sizeof pfile, "%s/target-card.json", dir);
    put(pfile,
        "{\"schema\": 1, \"id\": \"symlink-card\","
        " \"aliases\": [\"NVIDIA GeForce Symlink Card\"], \"rows\": []}");
    snprintf(pfile2, sizeof pfile2, "%s/link.json", pbad);
    if (kl_file_symlink(pfile, pfile2) == 0) {
        check(gpu_profile_for_device("NVIDIA GeForce Symlink Card", 30, 2) == NULL,
              "overlay: symlinked profile file ignored");
        remove(pfile2);
    }
    snprintf(pfile2, sizeof pfile2, "%s/ignored.txt", pbad);
    put(pfile2,
        "{\"schema\": 1, \"id\": \"txt-card\","
        " \"aliases\": [\"NVIDIA GeForce Text File\"], \"rows\": []}");
    check(gpu_profile_for_device("NVIDIA GeForce Text File", 30, 2) == NULL,
          "overlay: non-json files ignored");
    // Autotune cache rows may also pin a trusted kernel candidate; an unknown
    // id is dropped without breaking the rest of the envelope.
    put(fpath,
        "{\"sm\": 30, \"gpu\": \"GeForce GT 740M\", \"driver\": 12345,"
        " \"rules\": [{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024,"
        " \"R\": 4, \"W\": 4, \"kernel\": \"ptx-gemv\"}]}");
    gpu_clear_shapes();
    check(gpu_load_launch_cache(fpath, 30, 12345) == 1 &&
          gpu_shape_kernel(QF_Q6K, 512, 1024) != NULL &&
          !strcmp(gpu_shape_kernel(QF_Q6K, 512, 1024), "ptx-gemv"),
          "cache: trusted kernel id accepted and stored");
    put(fpath,
        "{\"sm\": 30, \"gpu\": \"GeForce GT 740M\", \"driver\": 12345,"
        " \"rules\": [{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024,"
        " \"R\": 4, \"W\": 4, \"kernel\": \"evil\"}]}");
    gpu_clear_shapes();
    check(gpu_load_launch_cache(fpath, 30, 12345) == 0 &&
          gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) == NULL,
          "cache: unknown kernel candidate row is dropped");
    kl_env_set("KLLM_PROFILES_DIR", NULL);
    kl_env_set("KLLM_PROFILES", NULL);

    // Hardware-backed checks: profile selection, strict cache via env, and
    // isolation between two slots on the same physical card.
    kl_env_set("KLLM_PROFILES", "off");
    int have_gpu = gpu_init() == 0;
    if (have_gpu) {
        GpuCacheIdentity cur;
        check(gpu_cache_identity(&cur) == 0 && cur.schema == GPU_CACHE_SCHEMA &&
              cur.sm > 0 && cur.kernel_hash[0] && cur.pci[0],
              "identity: current slot envelope populated");
        check(cur.sm != 30 || strcmp(cur.gpu, "NVIDIA GeForce GT 740M") ||
              !strcmp(cur.profile, "gt-740m"),
              "identity: GT 740M selects its profile");

        char custom[1200];
        snprintf(custom, sizeof custom, "%s/custom.json", dir);
        make_strict(jb, sizeof jb, &cur,
                    "{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024, \"R\": 8, \"W\": 2}");
        put(custom, jb);
        kl_env_set("KLLM_AUTOTUNE_FILE", custom);
        kl_env_set("KLLM_LAUNCH_PLAN", "off");
        kl_env_set("KLLM_AUTOTUNE", NULL);
        gpu_clear_shapes();
        int an = gpu_apply_launch_plan();
        check(an == 1 && gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) != NULL &&
              R == 8 && W == 2, "apply: envelope-matched cache is applied");
        GpuTuningReport tr;
        check(gpu_tuning_report(&tr) == 0 &&
              tr.cache_state == GPU_TUNING_CACHE_VALID && tr.cache_rules == 1 &&
              tr.id.sm == cur.sm && tr.kernel_dir[0] &&
              tr.kernel_candidates >= 1 &&
              !strcmp(tr.default_kernel, "ptx-gemv") &&
              (!strcmp(cur.profile, "generic") || tr.builtin_rows > 0),
              "report: valid cache + pack + kernel manifest + profile facts");

        // Runtime apply combines the matched profile's built-in and overlay
        // rows; a later autotune cache still wins because it is loaded after.
        char ovdir[1200], ovfile[1300];
        snprintf(ovdir, sizeof ovdir, "%s/overlay-current", dir);
        kl_dir_create_p(ovdir, 0700, NULL, 0);
        snprintf(ovfile, sizeof ovfile, "%s/card.json", ovdir);
        const char *ov_id = strcmp(cur.profile, "generic")
                          ? cur.profile : "test-overlay";
        char ovjson[1024];
        snprintf(ovjson, sizeof ovjson,
                 "{\"schema\": 1, \"id\": \"%s\","
                 " \"aliases\": [\"%s\"], \"status\": \"verified\","
                 " \"rows\": [{\"fmt\": \"Q6_K\", \"M\": 512,"
                 " \"K\": 1024, \"R\": 1, \"W\": 1}]}",
                 ov_id, cur.gpu);
        put(ovfile, ovjson);
        kl_env_set("KLLM_PROFILES_DIR", ovdir);
        kl_env_set("KLLM_PROFILES", NULL);
        kl_env_set("KLLM_LAUNCH_PLAN", NULL);
        kl_env_set("KLLM_AUTOTUNE", "off");
        gpu_clear_shapes();
        int applied = gpu_apply_launch_plan();
        check(applied >= 1 &&
              gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) != NULL &&
              R == 1 && W == 1,
              "apply: matched profile combines built-in and overlay rows");
        GpuTuningReport otr;
        check(gpu_tuning_report(&otr) == 0 && otr.overlay_rows == 1 &&
              otr.overlay_files == 1,
              "report: overlay rows/files counted for the current profile");
        kl_env_set("KLLM_PROFILES", "off");
        kl_env_set("KLLM_PROFILES_DIR", NULL);
        kl_env_set("KLLM_LAUNCH_PLAN", "off");
        kl_env_set("KLLM_AUTOTUNE", NULL);

        GpuCacheIdentity foreign = cur;
        snprintf(foreign.pci, sizeof foreign.pci, "0000:ff:00.0");
        make_strict(jb, sizeof jb, &foreign,
                    "{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024, \"R\": 8, \"W\": 2}");
        put(custom, jb);
        gpu_clear_shapes();
        check(gpu_apply_launch_plan() == 0 &&
              gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) == NULL,
              "apply: foreign-PCI cache ignored");
        check(gpu_tuning_report(&tr) == 0 &&
              tr.cache_state == GPU_TUNING_CACHE_REJECTED,
              "report: foreign cache reported as rejected");

        make_strict(jb, sizeof jb, &cur,
                    "{\"fmt\": \"Q6_K\", \"M\": 512, \"K\": 1024, \"R\": 8, \"W\": 2}");
        put(custom, jb);
        kl_env_set("KLLM_AUTOTUNE", "off");
        gpu_clear_shapes();
        check(gpu_apply_launch_plan() == 0 &&
              gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) == NULL,
              "apply: KLLM_AUTOTUNE=off disables cache");

        // Per-slot state: slot 1 must not see slot 0's geometry or rules.
        int dev = gpu_device_index();
        if (gpu_slot_init(1, dev) == 0) {
            gpu_slot_select(0);
            gpu_set_launch_fmt(QF_Q6K, 8, 2);
            gpu_clear_shapes();
            gpu_set_launch_shape(QF_Q6K, 512, 1024, 8, 2);
            gpu_slot_select(1);
            gpu_set_launch_fmt(QF_Q6K, 2, 4);
            gpu_clear_shapes();
            int r1 = 0, w1 = 0, r0 = 0, w0 = 0;
            int ok1 = gpu_get_launch_fmt(QF_Q6K, &r1, &w1) == 0 &&
                      r1 == 2 && w1 == 4 &&
                      gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) == NULL;
            gpu_slot_select(0);
            int ok0 = gpu_get_launch_fmt(QF_Q6K, &r0, &w0) == 0 &&
                      r0 == 8 && w0 == 2 &&
                      gpu_shape_cfg(QF_Q6K, 512, 1024, &R, &W) != NULL &&
                      R == 8 && W == 2;
            check(ok1 && ok0, "slots: geometry and shape rules are per-slot");
            gpu_clear_shapes();
        }
        kl_env_set("KLLM_AUTOTUNE_FILE", NULL);
        kl_env_set("KLLM_LAUNCH_PLAN", NULL);
        kl_env_set("KLLM_AUTOTUNE", NULL);
    } else {
        printf("gpu unavailable: hardware-backed launch checks skipped\n");
    }
    kl_env_set("KLLM_PROFILES", NULL);
    free(dir);

    printf("\n%s (%d failures)\n", fails ? "launch: FAILED" : "launch: passed", fails);
    return fails ? 1 : 0;
}
