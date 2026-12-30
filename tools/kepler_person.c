// kepler_person.c — `kepler person`: unified person profile management.
//
// One record per person (stable id) unites the face book, voice book, agent
// memory and presence. Commands here migrate existing books (sync), merge a
// duplicate into a canonical identity, update metadata and forget a person
// everywhere.
#define _GNU_SOURCE
#include "kl_platform.h"
#include "kl_util.h"
#include "kl_crypto.h"
#include "kepler_person.h"

#include "face_profile.h"
#include "person_store.h"
#include "presence.h"
#include "sensor_registry.h"
#include "sensor_policy.h"
#include "fast_memory.h"
#include "voice_profile.h"
#include "session_log.h"
#include "../src/agent_tools_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void jstr(FILE *f, const char *s) {
    fputc('"', f);
    kl_json_fput(f, s ? s : "");
    fputc('"', f);
}

static void print_record_json(FILE *f, const PersonRecord *r) {
    fputs("{\"id\":", f);
    jstr(f, r->id);
    fputs(",\"name\":", f);
    jstr(f, r->name);
    fputs(",\"role\":", f);
    jstr(f, r->role);
    fputs(",\"status\":", f);
    jstr(f, r->status);
    fputs(",\"aliases\":[", f);
    for (int i = 0; i < r->nalias; i++) {
        if (i) fputc(',', f);
        jstr(f, r->aliases[i]);
    }
    fputs("],\"notes\":", f);
    jstr(f, r->notes);
    fprintf(f, ",\"first_seen\":%lld,\"last_seen\":%lld}", r->first_seen,
            r->last_seen);
}

static void print_record_text(const PersonRecord *r) {
    printf("%s  %s  role=%s  status=%s", r->id, r->name, r->role,
           r->status);
    if (r->nalias > 0) {
        fputs("  aliases=", stdout);
        for (int i = 0; i < r->nalias; i++)
            printf("%s%s", i ? "," : "", r->aliases[i]);
    }
    if (r->notes[0]) printf("  notes=%s", r->notes);
    putchar('\n');
}

static int list_cmd(int argc, char **argv, int json) {
    (void)argv;
    if (argc > 1) {
        fprintf(stderr, "usage: kepler person list\n");
        return 1;
    }
    char err[512] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler person list: %s\n", err);
        return 1;
    }
    int n = person_store_count(b);
    if (json) {
        fputs("{\"persons\":[", stdout);
        for (int i = 0; i < n; i++) {
            if (i) fputc(',', stdout);
            print_record_json(stdout, person_store_at(b, i));
        }
        fputs("]}\n", stdout);
    } else if (!n) {
        printf("no persons stored (run: kepler person sync)\n");
    } else {
        for (int i = 0; i < n; i++)
            print_record_text(person_store_at(b, i));
    }
    person_store_free(b);
    return 0;
}

static int show_cmd(int argc, char **argv, int json) {
    if (argc != 2) {
        fprintf(stderr, "usage: kepler person show NAME|ID\n");
        return 1;
    }
    char err[512] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler person show: %s\n", err);
        return 1;
    }
    const PersonRecord *r = person_find(b, argv[1]);
    if (!r) {
        fprintf(stderr, "kepler person show: unknown person '%s'\n", argv[1]);
        person_store_free(b);
        return 1;
    }
    if (json) {
        print_record_json(stdout, r);
        putchar('\n');
    } else {
        print_record_text(r);
    }
    person_store_free(b);
    return 0;
}

static int sync_cmd(int argc, char **argv, int json) {
    (void)argv;
    if (argc > 1) {
        fprintf(stderr, "usage: kepler person sync\n");
        return 1;
    }
    char err[512] = "";
    if (person_store_sync(err, sizeof err) != 0) {
        fprintf(stderr, "kepler person sync: %s\n", err);
        return 1;
    }
    PersonBook *b = person_store_load(err, sizeof err);
    int n = b ? person_store_count(b) : 0;
    person_store_free(b);
    if (json)
        printf("{\"ok\":true,\"persons\":%d}\n", n);
    else
        printf("synced %d %s\n", n, n == 1 ? "person" : "persons");
    return 0;
}

static int merge_cmd(int argc, char **argv, int json) {
    if (argc != 3) {
        fprintf(stderr, "usage: kepler person merge FROM TO\n");
        return 1;
    }
    char err[512] = "";
    if (person_store_merge(argv[1], argv[2], err, sizeof err) != 0) {
        fprintf(stderr, "kepler person merge: %s\n", err);
        return 1;
    }
    if (json) {
        fputs("{\"ok\":true,\"from\":", stdout);
        jstr(stdout, argv[1]);
        fputs(",\"to\":", stdout);
        jstr(stdout, argv[2]);
        fputs("}\n", stdout);
    } else {
        printf("merged '%s' into '%s'\n", argv[1], argv[2]);
    }
    return 0;
}

static int forget_cmd(int argc, char **argv, int json) {
    if (argc != 2) {
        fprintf(stderr, "usage: kepler person forget NAME|ID\n");
        return 1;
    }
    char err[512] = "";
    int removed = 0;
    if (person_store_forget(argv[1], &removed, err, sizeof err) != 0) {
        fprintf(stderr, "kepler person forget: %s\n", err);
        return 1;
    }
    if (!removed) {
        fprintf(stderr, "kepler person forget: no such person '%s'\n", argv[1]);
        return 1;
    }
    if (json) {
        fputs("{\"ok\":true,\"forgot\":", stdout);
        jstr(stdout, argv[1]);
        printf(",\"removed\":%d}\n", removed);
    } else {
        printf("forgot '%s' (%d components)\n", argv[1], removed);
    }
    return 0;
}

static int role_valid(const char *r) {
    return r && (!strcmp(r, "owner") || !strcmp(r, "member") ||
                 !strcmp(r, "guest"));
}

static int role_cmd(int argc, char **argv, int json) {
    if (argc != 3) {
        fprintf(stderr, "usage: kepler person role NAME|ID owner|member|guest\n");
        return 1;
    }
    if (!role_valid(argv[2])) {
        fprintf(stderr, "kepler person role: role must be owner, member or guest\n");
        return 1;
    }
    char err[512] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler person role: %s\n", err);
        return 1;
    }
    const PersonRecord *r = person_find(b, argv[1]);
    if (!r) {
        fprintf(stderr, "kepler person role: unknown person '%s'\n", argv[1]);
        person_store_free(b);
        return 1;
    }
    char name[PERSON_NAME_MAX];
    snprintf(name, sizeof name, "%s", r->name);
    if (person_set_role(b, argv[1], argv[2], err, sizeof err) != 0 ||
        person_store_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler person role: %s\n", err);
        person_store_free(b);
        return 1;
    }
    person_store_free(b);
    // Keep the face and voice books in step where the person has templates.
    FaceBook *fb = face_book_load(err, sizeof err);
    if (fb) {
        if (face_book_role(fb, name) &&
            face_book_set_role(fb, name, argv[2], err, sizeof err) == 0)
            (void)face_book_save(fb, err, sizeof err);
        face_book_free(fb);
    }
    VoiceBook *vb = voice_book_load(err, sizeof err);
    if (vb) {
        if (voice_book_role(vb, name) &&
            voice_book_set_role(vb, name, argv[2], err, sizeof err) == 0)
            (void)voice_book_save(vb, err, sizeof err);
        voice_book_free(vb);
    }
    if (json) {
        fputs("{\"ok\":true,\"name\":", stdout);
        jstr(stdout, name);
        fputs(",\"role\":", stdout);
        jstr(stdout, argv[2]);
        fputs("}\n", stdout);
    } else {
        printf("role '%s' -> %s\n", name, argv[2]);
    }
    return 0;
}

static int status_cmd(int argc, char **argv, int json) {
    if (argc != 3) {
        fprintf(stderr, "usage: kepler person status NAME|ID confirmed|provisional\n");
        return 1;
    }
    char err[512] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler person status: %s\n", err);
        return 1;
    }
    if (person_set_status(b, argv[1], argv[2], err, sizeof err) != 0 ||
        person_store_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler person status: %s\n", err);
        person_store_free(b);
        return 1;
    }
    const PersonRecord *r = person_find(b, argv[1]);
    char name[PERSON_NAME_MAX] = "";
    if (r) snprintf(name, sizeof name, "%s", r->name);
    person_store_free(b);
    if (json) {
        fputs("{\"ok\":true,\"name\":", stdout);
        jstr(stdout, name);
        fputs(",\"status\":", stdout);
        jstr(stdout, argv[2]);
        fputs("}\n", stdout);
    } else {
        printf("status '%s' -> %s\n", name, argv[2]);
    }
    return 0;
}

static int note_cmd(int argc, char **argv, int json) {
    if (argc < 3) {
        fprintf(stderr, "usage: kepler person note NAME|ID TEXT...\n");
        return 1;
    }
    char notes[PERSON_NOTES_MAX];
    size_t off = 0;
    notes[0] = 0;
    for (int i = 2; i < argc; i++) {
        size_t n = strlen(argv[i]);
        if (off && off + 1 < sizeof notes) notes[off++] = ' ';
        if (off + n >= sizeof notes) n = sizeof notes - 1 - off;
        memcpy(notes + off, argv[i], n);
        off += n;
        notes[off] = 0;
    }
    char err[512] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler person note: %s\n", err);
        return 1;
    }
    if (person_set_notes(b, argv[1], notes, err, sizeof err) != 0 ||
        person_store_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler person note: %s\n", err);
        person_store_free(b);
        return 1;
    }
    const PersonRecord *r = person_find(b, argv[1]);
    char name[PERSON_NAME_MAX] = "";
    if (r) snprintf(name, sizeof name, "%s", r->name);
    person_store_free(b);
    if (json) {
        fputs("{\"ok\":true,\"name\":", stdout);
        jstr(stdout, name);
        fputs(",\"notes\":", stdout);
        jstr(stdout, notes);
        fputs("}\n", stdout);
    } else {
        printf("notes for '%s' updated\n", name);
    }
    return 0;
}

static int alias_cmd(int argc, char **argv, int json) {
    if (argc != 3) {
        fprintf(stderr, "usage: kepler person alias NAME|ID ALIAS\n");
        return 1;
    }
    char err[512] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler person alias: %s\n", err);
        return 1;
    }
    if (person_add_alias(b, argv[1], argv[2], err, sizeof err) != 0 ||
        person_store_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler person alias: %s\n", err);
        person_store_free(b);
        return 1;
    }
    person_store_free(b);
    if (json) {
        fputs("{\"ok\":true,\"name\":", stdout);
        jstr(stdout, argv[1]);
        fputs(",\"alias\":", stdout);
        jstr(stdout, argv[2]);
        fputs("}\n", stdout);
    } else {
        printf("alias '%s' -> '%s'\n", argv[2], argv[1]);
    }
    return 0;
}

static int convert_store_path(const char *path, size_t max, int encrypt,
                              int *total, char *err, size_t cap) {
    int c = 0;
    char e[256] = "";
    if (kl_atrest_convert_file(path, encrypt, max, &c, e, sizeof e) != 0) {
        snprintf(err, cap, "%s: %s", path, e[0] ? e : "conversion failed");
        return -1;
    }
    *total += c;
    return 0;
}

static int convert_all_stores(int encrypt, int *changed, char *err,
                              size_t cap) {
    int total = 0;
    if (convert_store_path(person_store_path(), 4u << 20, encrypt, &total,
                           err, cap) != 0 ||
        convert_store_path(face_profile_path(), 16u << 20, encrypt, &total,
                           err, cap) != 0 ||
        convert_store_path(voice_profile_path(), 16u << 20, encrypt, &total,
                           err, cap) != 0 ||
        convert_store_path(presence_path(), 1u << 20, encrypt, &total, err,
                           cap) != 0 ||
        convert_store_path(presence_events_path(), 1u << 20, encrypt, &total,
                           err, cap) != 0 ||
        convert_store_path(sensors_path(), 1u << 20, encrypt, &total, err,
                           cap) != 0 ||
        convert_store_path(sensor_policy_path(), 1u << 20, encrypt, &total,
                           err, cap) != 0 ||
        convert_store_path(fast_memory_path(), 2u << 20, encrypt, &total, err,
                           cap) != 0)
        return -1;
    char *e = NULL;
    int c = 0;
    if (agent_memory_convert_atrest(encrypt, &c, &e) != 0) {
        snprintf(err, cap, "%s", e ? e : "memory store conversion failed");
        free(e);
        return -1;
    }
    free(e);
    total += c;
    e = NULL;
    c = 0;
    if (agent_graph_convert_atrest(encrypt, &c, &e) != 0) {
        snprintf(err, cap, "%s", e ? e : "knowledge graph conversion failed");
        free(e);
        return -1;
    }
    free(e);
    total += c;
    c = 0;
    if (slog_convert_atrest(encrypt, &c, err, cap) != 0) return -1;
    total += c;
    e = NULL;
    c = 0;
    if (agent_queue_convert_atrest(encrypt, &c, &e) != 0) {
        snprintf(err, cap, "%s", e ? e : "queue store conversion failed");
        free(e);
        return -1;
    }
    free(e);
    total += c;
    e = NULL;
    c = 0;
    if (agent_schedule_convert_atrest(encrypt, &c, &e) != 0) {
        snprintf(err, cap, "%s", e ? e : "schedule store conversion failed");
        free(e);
        return -1;
    }
    free(e);
    total += c;
    if (changed) *changed = total;
    return 0;
}

static int atrest_cmd(int argc, char **argv, int json, int encrypt) {
    (void)argv;
    const char *name = encrypt ? "encrypt" : "decrypt";
    if (argc > 1) {
        fprintf(stderr, "usage: kepler person %s\n", name);
        return 1;
    }
    char err[512] = "";
    int rc = encrypt ? kl_atrest_prompt_new(err, sizeof err)
                     : kl_atrest_unlock(err, sizeof err);
    if (rc != 0) {
        fprintf(stderr, "kepler person %s: %s\n", name,
                err[0] ? err : "passphrase required");
        return 1;
    }
    int changed = 0;
    rc = convert_all_stores(encrypt, &changed, err, sizeof err);
    kl_atrest_clear_session();
    if (rc != 0) {
        fprintf(stderr, "kepler person %s: %s\n", name,
                err[0] ? err : "conversion failed");
        return 1;
    }
    if (json) {
        printf("{\"ok\":true,\"action\":\"%s\",\"changed\":%d}\n", name,
               changed);
    } else {
        printf("%sed personal stores (%d files updated)\n", name, changed);
    }
    return 0;
}

static void person_help(FILE *f) {
    fputs(
        "usage: kepler person [list|show|sync|merge|forget|role|status|note|alias|encrypt|decrypt]\n"
        "\n"
        "  list                           all person profiles (id, name, role, status)\n"
        "  show NAME|ID                   one profile with aliases and notes\n"
        "  sync                           link face/voice books and memory to person ids\n"
        "  merge FROM TO                  merge duplicate FROM into TO everywhere\n"
        "  forget NAME|ID                 remove record, face/voice prints, memories\n"
        "  role NAME|ID ROLE              set owner, member or guest (store + books)\n"
        "  status NAME|ID confirmed|provisional\n"
        "  note NAME|ID TEXT...           set free-form profile notes\n"
        "  alias NAME|ID ALIAS            add an alias for lookups/merges\n"
        "  encrypt                        encrypt person/face/voice/memory/presence/sensor stores\n"
        "  decrypt                        decrypt the personal stores back to plaintext\n"
        "  help                           this text\n"
        "\n"
        "The store lives in ~/.local/share/kepler/persons/persons.json\n"
        "(KEPLER_PERSONS_FILE overrides it). Face and voice embeddings are never\n"
        "printed; --json is honoured by all subcommands.\n",
        f);
}

int person_cmd(int argc, char **argv, int json) {
    const char *sub = argc > 0 ? argv[0] : NULL;
    if (!sub || !strcmp(sub, "help") || !strcmp(sub, "--help") ||
        !strcmp(sub, "-h")) {
        person_help(stdout);
        return 0;
    }
    if (!strcmp(sub, "list") || !strcmp(sub, "ls"))
        return list_cmd(argc, argv, json);
    if (!strcmp(sub, "show") || !strcmp(sub, "get"))
        return show_cmd(argc, argv, json);
    if (!strcmp(sub, "sync"))
        return sync_cmd(argc, argv, json);
    if (!strcmp(sub, "merge"))
        return merge_cmd(argc, argv, json);
    if (!strcmp(sub, "forget") || !strcmp(sub, "delete") || !strcmp(sub, "rm"))
        return forget_cmd(argc, argv, json);
    if (!strcmp(sub, "role"))
        return role_cmd(argc, argv, json);
    if (!strcmp(sub, "status"))
        return status_cmd(argc, argv, json);
    if (!strcmp(sub, "note") || !strcmp(sub, "notes"))
        return note_cmd(argc, argv, json);
    if (!strcmp(sub, "alias"))
        return alias_cmd(argc, argv, json);
    if (!strcmp(sub, "encrypt"))
        return atrest_cmd(argc, argv, json, 1);
    if (!strcmp(sub, "decrypt"))
        return atrest_cmd(argc, argv, json, 0);
    fprintf(stderr, "kepler person: unknown subcommand '%s'\n\n", sub);
    person_help(stderr);
    return 1;
}
