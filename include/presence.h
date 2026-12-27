// presence.h — small shared presence snapshot and event ring for vision.
//
// The perception worker is the only writer of the camera/face section; chat
// or the daemon may record which voice is currently speaking. Both sides
// update their own section through an advisory lock and atomic rename so a
// reader (chat turn, scheduler, tool) never sees a partial file. Raw camera
// frames are never stored here.
//
// Files live in ~/.local/share/kepler/ (KEPLER_PRESENCE_DIR overrides the
// directory for tests/portable setups):
//   presence.json         current snapshot, mode 0600
//   presence-events.json  bounded newest-last event ring, mode 0600
#ifndef KLLM_PRESENCE_H
#define KLLM_PRESENCE_H

#include <stddef.h>

#define PRESENCE_SCHEMA 1
#define PRESENCE_MAX_FACES 16
#define PRESENCE_MAX_EVENTS 64
#define PRESENCE_NAME_MAX 64
#define PRESENCE_ROLE_MAX 16
#define PRESENCE_SOURCE_MAX 96

// A camera update older than this is stale for fusion/reminder decisions.
#define PRESENCE_FRESH_MS 15000
// A recent voice identity stays usable for speaker-targeted reminders.
#define PRESENCE_VOICE_FRESH_MS 120000

typedef struct {
    int active;                    // camera worker is currently running
    char source[PRESENCE_SOURCE_MAX];
    int width, height, fps;
    unsigned long long seq;        // newest processed frame sequence
    long long updated_ms;          // wall-clock epoch ms of the publication
} PresenceCamera;

typedef struct {
    int track;                     // ephemeral track id from the worker
    int known;                     // matched an enrolled face
    char name[PRESENCE_NAME_MAX];  // empty for unknown faces
    char role[PRESENCE_ROLE_MAX];
    float score;                   // detector confidence
    float match_score;             // face-book cosine (0 when unknown)
    float x, y, w, h;              // bounding box in source pixels
    long long first_seen_ms;
    long long last_seen_ms;
} PresenceFace;

typedef struct {
    int speaking;                  // voice turn active or just finished
    int identified;                // voice matched a profile
    char name[PRESENCE_NAME_MAX];
    char role[PRESENCE_ROLE_MAX];
    float score;
    long long updated_ms;
} PresenceVoice;

typedef struct {
    PresenceCamera camera;
    PresenceFace faces[PRESENCE_MAX_FACES];
    int nfaces;
    PresenceVoice voice;
} PresenceSnapshot;

typedef struct {
    long long ts_ms;
    char type[32];                 // person_entered, face_recognized, ...
    char name[PRESENCE_NAME_MAX];
    char role[PRESENCE_ROLE_MAX];
    int track;
} PresenceEvent;

// Directory / file paths (env override, else the kepler app data dir).
const char *presence_dir(void);
const char *presence_path(void);
const char *presence_events_path(void);

// Read the snapshot. A missing file yields a zeroed snapshot and returns 0;
// a malformed file returns -1 (err filled when present).
int presence_read(PresenceSnapshot *out, char *err, size_t cap);
// Replace the camera/face sections, preserving the voice section.
int presence_write_camera(const PresenceCamera *cam, const PresenceFace *faces,
                          int nfaces, char *err, size_t cap);
// Replace the voice section, preserving camera/faces.
int presence_write_voice(const PresenceVoice *voice, char *err, size_t cap);

// Append one event to the bounded ring (oldest events drop first).
int presence_event_add(const char *type, const char *name, const char *role,
                       int track);
// Copy up to `max` recent events, newest first. Returns the count, or -1 on
// a malformed store.
int presence_events_read(PresenceEvent *out, int max);
int presence_events_clear(void);

// 1 when the snapshot is an active, recent camera update.
int presence_is_fresh(const PresenceSnapshot *s, long long now_ms,
                      int fresh_ms);

// 1 when `name` matches a recent identified voice turn or a known face in a
// fresh camera snapshot (case-insensitive). Used only to decide whether a
// speaker-targeted reminder may be delivered now; a face match remains a
// presence hint and never authorizes owner-only actions.
int presence_speaker_present(const PresenceSnapshot *s, long long now_ms,
                             const char *name);

// Format a concise per-turn note for a fresh camera snapshot, fusing visible
// faces with the current turn's voice identity. `voice_name` is non-empty when
// the turn's voice speaker was identified; `voice_unmatched` is 1 when voice
// input existed but could not be identified. Writes a single-line note (ending
// in a newline) and returns 1 when written, 0 when the snapshot is missing,
// stale or the camera is inactive, -1 on invalid arguments. Faces are presence
// hints only, never authorization.
int presence_format_note(const PresenceSnapshot *s, long long now_ms,
                         const char *voice_name, const char *voice_role,
                         int voice_unmatched, char *out, size_t cap);

#endif // KLLM_PRESENCE_H
