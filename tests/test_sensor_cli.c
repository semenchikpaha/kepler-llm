// test_sensor_cli — `kepler sensor` registry/inbox commands through the C
// entry point (no subprocess): add/list/link/mute/emit/events/path/remove.
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sensor_cli.h"
#include "sensor_event.h"
#include "sensor_ingest.h"
#include "sensor_registry.h"
#include "test_util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

static void check(int ok, const char *what) {
    printf("%-64s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

// Run one `kepler sensor ...` command from a NULL-terminated argv array.
static int run(int json, ...) {
    char *av[32];
    int n = 0;
    va_list ap;
    va_start(ap, json);
    const char *arg;
    while ((arg = va_arg(ap, const char *)) != NULL && n < 31) av[n++] = (char *)arg;
    va_end(ap);
    return sensor_cmd(n, av, json);
}

static size_t inbox_count(void) {
    KlDirList list;
    if (kl_dir_list(sensor_ingest_inbox_dir(), ".json", 1, &list, NULL, 0) != 0)
        return 0;
    size_t n = list.count;
    kl_dir_list_free(&list);
    return n;
}

int main(void) {
    char *root = test_mkdtemp("sensorcli");
    if (!root) return 1;
    char sdir[1200], fdir[1200];
    snprintf(sdir, sizeof sdir, "%s/sensors", root);
    snprintf(fdir, sizeof fdir, "%s/fast", root);
    kl_env_set("KEPLER_SENSORS_DIR", sdir);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", fdir);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    kl_atrest_clear_session();

    char err[256] = "";
    SensorRegistry reg;
    check(run(0, "help", NULL) == 0, "sensor help exits 0");
    check(run(0, "add", "--kind", "smoke", "--alias", "k-smoke",
              "--zone", "kitchen", "--raw-ttl", "30", NULL) == 0 &&
              sensors_load(&reg, err, sizeof err) == 0 && reg.nsensors == 1 &&
              !strcmp(reg.sensors[0].kind, "smoke") &&
              !strcmp(reg.sensors[0].alias, "k-smoke") &&
              !strcmp(reg.sensors[0].zone, "kitchen") &&
              reg.sensors[0].raw_ttl_sec == 30 &&
              !strncmp(reg.sensors[0].sensor_id, "s-", 2),
          "add registers a sensor with stable id and raw TTL");
    check(run(1, "add", "--kind", "speaker", "--alias", "hall-spk",
              "--zone", "hall", NULL) == 0 &&
              run(0, "add", "--kind", "camera", NULL) != 0,
          "add accepts speakers and rejects missing alias");
    check(run(0, "link", "kitchen", "hall", NULL) == 0 &&
              sensors_load(&reg, err, sizeof err) == 0 && reg.nlinks == 1 &&
              sensor_zones_connected(&reg, "kitchen", "hall") == 1,
          "link joins two zones in the adjacency graph");
    check(run(0, "mute", "k-smoke", "on", NULL) == 0 &&
              sensors_load(&reg, err, sizeof err) == 0 &&
              reg.sensors[sensor_find(&reg, "k-smoke")].muted == 1,
          "mute toggles the sensor kill-switch on");
    check(run(0, "mute", "k-smoke", "off", NULL) == 0 &&
              sensors_load(&reg, err, sizeof err) == 0 &&
              reg.sensors[sensor_find(&reg, "k-smoke")].muted == 0,
          "mute off clears the kill-switch");
    check(run(0, "emit", "k-smoke", "contact", "smoke",
              "--confidence", "0.81", "--detail", "test puff", NULL) == 0 &&
              inbox_count() == 1,
          "emit writes one JSON event into the daemon inbox");
    KlDirList list;
    SensorEvent ev;
    memset(&ev, 0, sizeof ev);
    int parsed = 0;
    if (kl_dir_list(sensor_ingest_inbox_dir(), ".json", 1, &list, NULL, 0) == 0) {
        if (list.count == 1) {
            char path[1400];
            snprintf(path, sizeof path, "%s/%s", sensor_ingest_inbox_dir(),
                     list.names[0]);
            char *text = NULL;
            size_t len = 0;
            if (kl_atrest_read_file(path, 65536, 1, &text, &len, err,
                                    sizeof err) == 0 &&
                sensor_event_from_json(text, len, &ev) == 0)
                parsed = 1;
            free(text);
        }
        kl_dir_list_free(&list);
    }
    check(parsed && !strcmp(ev.type, "smoke") &&
              !strcmp(ev.modality, "contact") &&
              !strcmp(ev.detail, "test puff") &&
              ev.confidence > 0.80f && ev.confidence < 0.82f,
          "queued event round-trips with confidence and detail");
    check(run(0, "emit", "missing", "contact", "smoke", NULL) != 0,
          "emit rejects an unknown sensor");
    check(run(0, "events", "--limit", "5", NULL) == 0 &&
              run(1, "events", "--limit", "5", NULL) == 0 &&
              run(0, "events", "--limit", "0", NULL) != 0,
          "events lists fast memory and rejects bad limits");
    check(run(1, "list", NULL) == 0 && run(1, "path", NULL) == 0,
          "list and path render JSON output");
    check(run(0, "remove", "k-smoke", NULL) == 0 &&
              sensors_load(&reg, err, sizeof err) == 0 && reg.nsensors == 1 &&
              sensor_find(&reg, "k-smoke") < 0 &&
              run(0, "remove", "k-smoke", NULL) != 0,
          "remove deletes a sensor and rejects a second removal");

    test_rmtree(root);
    free(root);
    if (fails) printf("test_sensor_cli: FAILED (%d)\n", fails);
    else puts("test_sensor_cli: OK");
    return fails ? 1 : 0;
}
