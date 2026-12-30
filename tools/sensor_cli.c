// sensor_cli.c — see tools/sensor_cli.h.
#include "sensor_cli.h"

#include "fast_memory.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "sensor_event.h"
#include "sensor_ingest.h"
#include "sensor_policy.h"
#include "sensor_registry.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void serr(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("kepler sensor: ", stderr);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void jstr(FILE *f, const char *s) {
    fputc('"', f);
    kl_json_fput(f, s ? s : "");
    fputc('"', f);
}

static void jbool(FILE *f, int v) {
    fputs(v ? "true" : "false", f);
}

static void print_usage(FILE *f) {
    fputs("usage: kepler sensor list [--json]\n"
          "       kepler sensor add --kind K --alias A [--zone Z]\n"
          "                        [--caps TEXT] [--private ZONES]\n"
          "                        [--raw-ttl SEC] [--id ID]\n"
          "       kepler sensor remove <id|alias>\n"
          "       kepler sensor link <zoneA> <zoneB>\n"
          "       kepler sensor mute <id|alias> [on|off]\n"
          "       kepler sensor emit <id|alias> <modality> <type>\n"
          "                        [--confidence F] [--detail TEXT]\n"
          "       kepler sensor events [--limit N]\n"
          "       kepler sensor path\n"
          "\n"
          "Sensors carry a stable sensor_id, kind, alias and zone; emit writes\n"
          "a detector event to the daemon inbox (kepler daemon --sensors drains\n"
          "it through sentinel -> deliberator -> hooks).\n", f);
}

static int cmd_list(int argc, char **argv, int json) {
    (void)argc;
    (void)argv;
    SensorRegistry reg;
    char err[256] = "";
    if (sensors_load(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot load sensor registry");
        return 1;
    }
    if (json) {
        fputs("{\"schema\":1,\"sensors\":[", stdout);
        for (int i = 0; i < reg.nsensors; i++) {
            const SensorInfo *s = &reg.sensors[i];
            if (i) fputc(',', stdout);
            fputs("{\"sensor_id\":", stdout);
            jstr(stdout, s->sensor_id);
            fputs(",\"kind\":", stdout);
            jstr(stdout, s->kind);
            fputs(",\"alias\":", stdout);
            jstr(stdout, s->alias);
            fputs(",\"zone\":", stdout);
            jstr(stdout, s->zone);
            fputs(",\"caps\":", stdout);
            jstr(stdout, s->caps);
            fputs(",\"private_zones\":", stdout);
            jstr(stdout, s->private_zones);
            fputs(",\"muted\":", stdout);
            jbool(stdout, s->muted);
            fputs(",\"disabled\":", stdout);
            jbool(stdout, s->disabled);
            fputs(",\"raw_ttl_sec\":", stdout);
            printf("%d", s->raw_ttl_sec);
            fputs(",\"health\":", stdout);
            jstr(stdout, s->health);
            fputs(",\"last_seen_ms\":", stdout);
            printf("%lld}", s->last_seen_ms);
        }
        fputs("]}\n", stdout);
        return 0;
    }
    if (reg.nsensors == 0) {
        puts("no sensors registered");
        return 0;
    }
    for (int i = 0; i < reg.nsensors; i++) {
        const SensorInfo *s = &reg.sensors[i];
        printf("%s\t%s\t\"%s\"\tzone=%s\t%s%s%s\n", s->sensor_id, s->kind,
               s->alias, s->zone, s->muted ? "muted " : "",
               s->disabled ? "disabled " : "",
               s->health[0] ? s->health : "unknown");
    }
    return 0;
}

static int cmd_add(int argc, char **argv, int json) {
    SensorInfo s;
    memset(&s, 0, sizeof s);
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--kind") && i + 1 < argc)
            snprintf(s.kind, sizeof s.kind, "%s", argv[++i]);
        else if (!strcmp(a, "--alias") && i + 1 < argc)
            snprintf(s.alias, sizeof s.alias, "%s", argv[++i]);
        else if (!strcmp(a, "--zone") && i + 1 < argc)
            snprintf(s.zone, sizeof s.zone, "%s", argv[++i]);
        else if (!strcmp(a, "--caps") && i + 1 < argc)
            snprintf(s.caps, sizeof s.caps, "%s", argv[++i]);
        else if (!strcmp(a, "--private") && i + 1 < argc)
            snprintf(s.private_zones, sizeof s.private_zones, "%s", argv[++i]);
        else if (!strcmp(a, "--id") && i + 1 < argc)
            snprintf(s.sensor_id, sizeof s.sensor_id, "%s", argv[++i]);
        else if (!strcmp(a, "--raw-ttl") && i + 1 < argc) {
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!end || *end || v < 0 || v > 86400 * 30) {
                serr("--raw-ttl must be 0..2592000");
                return 1;
            }
            s.raw_ttl_sec = (int)v;
        } else {
            serr("add: unknown or incomplete option: %s", a);
            return 1;
        }
    }
    if (!s.kind[0] || !s.alias[0]) {
        serr("add: --kind and --alias are required");
        return 1;
    }
    SensorRegistry reg;
    char err[256] = "";
    if (sensors_load(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot load sensor registry");
        return 1;
    }
    if (sensor_add(&reg, &s, err, sizeof err) < 0) {
        serr("%s", err[0] ? err : "cannot add sensor");
        return 1;
    }
    if (sensors_save(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot save sensor registry");
        return 1;
    }
    if (json) {
        fputs("{\"ok\":true,\"sensor_id\":", stdout);
        jstr(stdout, s.sensor_id);
        fputs("}\n", stdout);
    } else {
        printf("added %s (%s \"%s\" zone=%s)\n", s.sensor_id, s.kind, s.alias,
               s.zone[0] ? s.zone : "default");
    }
    return 0;
}

static int cmd_remove(int argc, char **argv, int json) {
    if (argc < 1) {
        serr("remove: sensor id or alias required");
        return 1;
    }
    SensorRegistry reg;
    char err[256] = "";
    if (sensors_load(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot load sensor registry");
        return 1;
    }
    if (sensor_remove(&reg, argv[0]) != 0) {
        serr("unknown sensor: %s", argv[0]);
        return 1;
    }
    if (sensors_save(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot save sensor registry");
        return 1;
    }
    if (json) puts("{\"ok\":true}");
    else printf("removed %s\n", argv[0]);
    return 0;
}

static int cmd_link(int argc, char **argv, int json) {
    if (argc < 2 || !argv[0][0] || !argv[1][0]) {
        serr("link: two zone names required");
        return 1;
    }
    SensorRegistry reg;
    char err[256] = "";
    if (sensors_load(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot load sensor registry");
        return 1;
    }
    int rc = sensor_zone_link(&reg, argv[0], argv[1]);
    if (rc < 0) {
        serr("cannot link zones %s and %s (same zone, invalid or graph full)",
             argv[0], argv[1]);
        return 1;
    }
    if (rc == 0 && sensors_save(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot save sensor registry");
        return 1;
    }
    if (json) puts(rc == 0 ? "{\"ok\":true,\"linked\":true}"
                           : "{\"ok\":true,\"linked\":false}");
    else printf("%s %s <-> %s\n", rc == 0 ? "linked" : "already linked",
                argv[0], argv[1]);
    return 0;
}

static int cmd_mute(int argc, char **argv, int json) {
    if (argc < 1) {
        serr("mute: sensor id or alias required");
        return 1;
    }
    int on = 1;
    if (argc >= 2) {
        if (!strcmp(argv[1], "on") || !strcmp(argv[1], "1") ||
            !strcmp(argv[1], "true"))
            on = 1;
        else if (!strcmp(argv[1], "off") || !strcmp(argv[1], "0") ||
                 !strcmp(argv[1], "false"))
            on = 0;
        else {
            serr("mute: expected on or off, got %s", argv[1]);
            return 1;
        }
    }
    SensorRegistry reg;
    char err[256] = "";
    if (sensors_load(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot load sensor registry");
        return 1;
    }
    int idx = sensor_find(&reg, argv[0]);
    if (idx < 0) {
        serr("unknown sensor: %s", argv[0]);
        return 1;
    }
    reg.sensors[idx].muted = on;
    if (sensors_save(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot save sensor registry");
        return 1;
    }
    if (json) printf("{\"ok\":true,\"muted\":%s}\n", on ? "true" : "false");
    else printf("%s %s\n", on ? "muted" : "unmuted",
                reg.sensors[idx].sensor_id);
    return 0;
}

static int cmd_emit(int argc, char **argv, int json) {
    if (argc < 3) {
        serr("emit: <id|alias> <modality> <type> required");
        return 1;
    }
    const char *ref = argv[0], *modality = argv[1], *type = argv[2];
    double conf = 0.9;
    const char *detail = "";
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--confidence") && i + 1 < argc) {
            char *end = NULL;
            errno = 0;
            conf = strtod(argv[++i], &end);
            if (errno || !end || *end || !isfinite(conf) || conf < 0.0 ||
                conf > 1.0) {
                serr("--confidence must be within 0..1");
                return 1;
            }
        } else if (!strcmp(argv[i], "--detail") && i + 1 < argc) {
            detail = argv[++i];
        } else {
            serr("emit: unknown or incomplete option: %s", argv[i]);
            return 1;
        }
    }
    SensorRegistry reg;
    char err[256] = "";
    if (sensors_load(&reg, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot load sensor registry");
        return 1;
    }
    int idx = sensor_find(&reg, ref);
    if (idx < 0) {
        serr("unknown sensor: %s (register it with `kepler sensor add`)", ref);
        return 1;
    }
    SensorEvent ev;
    sensor_event_init(&ev, &reg.sensors[idx], modality, type, (float)conf);
    if (detail && *detail)
        snprintf(ev.detail, sizeof ev.detail, "%s", detail);
    if (sensor_ingest_submit(&ev, err, sizeof err) != 0) {
        serr("%s", err[0] ? err : "cannot submit event");
        return 1;
    }
    if (json) {
        fputs("{\"ok\":true,\"event_id\":", stdout);
        jstr(stdout, ev.event_id);
        fputs(",\"sensor_id\":", stdout);
        jstr(stdout, ev.sensor_id);
        fputs("}\n", stdout);
    } else {
        printf("queued %s from %s (%s)\n", ev.event_id, ev.sensor_id, ev.type);
    }
    return 0;
}

static int cmd_events(int argc, char **argv, int json) {
    int limit = 20;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--limit") && i + 1 < argc) {
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!end || *end || v < 1 || v > FAST_MEMORY_MAX_EVENTS) {
                serr("--limit must be within 1..%d", FAST_MEMORY_MAX_EVENTS);
                return 1;
            }
            limit = (int)v;
        } else {
            serr("events: unknown or incomplete option: %s", argv[i]);
            return 1;
        }
    }
    SensorEvent *evs = calloc((size_t)limit, sizeof *evs);
    if (!evs) {
        serr("out of memory");
        return 1;
    }
    char err[256] = "";
    int n = fast_memory_read(evs, limit, kl_real_ms(), err, sizeof err);
    if (n < 0) {
        serr("%s", err[0] ? err : "cannot read fast memory");
        free(evs);
        return 1;
    }
    SensorRegistry reg;
    if (sensors_load(&reg, err, sizeof err) != 0) memset(&reg, 0, sizeof reg);
    if (json) {
        fputs("{\"schema\":1,\"events\":[", stdout);
        for (int i = 0; i < n; i++) {
            char *j = sensor_event_to_json(&evs[i]);
            if (i) fputc(',', stdout);
            fputs(j ? j : "null", stdout);
            free(j);
        }
        fputs("]}\n", stdout);
    } else {
        for (int i = 0; i < n; i++) {
            char line[512];
            if (sensor_event_prompt_note(&reg, &evs[i], line, sizeof line) < 0)
                snprintf(line, sizeof line, "%s %s", evs[i].sensor_id,
                         evs[i].type);
            printf("%lld %s\n", evs[i].wall_ms, line);
        }
    }
    free(evs);
    return 0;
}

static int cmd_path(int json) {
    if (json) {
        fputs("{\"sensors\":", stdout);
        jstr(stdout, sensors_path());
        fputs(",\"policy\":", stdout);
        jstr(stdout, sensor_policy_path());
        fputs(",\"inbox\":", stdout);
        jstr(stdout, sensor_ingest_inbox_dir());
        fputs(",\"fast_memory\":", stdout);
        jstr(stdout, fast_memory_path());
        fputs("}\n", stdout);
    } else {
        printf("sensors: %s\npolicy: %s\ninbox: %s\nfast-memory: %s\n",
               sensors_path(), sensor_policy_path(), sensor_ingest_inbox_dir(),
               fast_memory_path());
    }
    return 0;
}

int sensor_cmd(int argc, char **argv, int json) {
    if (argc < 1 || !strcmp(argv[0], "help") || !strcmp(argv[0], "--help") ||
        !strcmp(argv[0], "-h")) {
        print_usage(argc < 1 ? stderr : stdout);
        return argc < 1 ? 1 : 0;
    }
    const char *sub = argv[0];
    if (!strcmp(sub, "list") || !strcmp(sub, "ls"))
        return cmd_list(argc - 1, argv + 1, json);
    if (!strcmp(sub, "add")) return cmd_add(argc - 1, argv + 1, json);
    if (!strcmp(sub, "remove") || !strcmp(sub, "rm"))
        return cmd_remove(argc - 1, argv + 1, json);
    if (!strcmp(sub, "link")) return cmd_link(argc - 1, argv + 1, json);
    if (!strcmp(sub, "mute")) return cmd_mute(argc - 1, argv + 1, json);
    if (!strcmp(sub, "emit") || !strcmp(sub, "submit"))
        return cmd_emit(argc - 1, argv + 1, json);
    if (!strcmp(sub, "events") || !strcmp(sub, "recent"))
        return cmd_events(argc - 1, argv + 1, json);
    if (!strcmp(sub, "path")) return cmd_path(json);
    serr("unknown subcommand: %s (try `kepler sensor help`)", sub);
    return 1;
}
