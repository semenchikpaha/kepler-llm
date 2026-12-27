// perception.h — installed lightweight perception models (ONNX heads).
//
// These are the small always-on heads (face detection, face embedding,
// person/object detection) installed under ~/.local/share/kepler/perception
// by `kepler vision pull`. Discovery is model-independent: it only reads
// kepler.json and checks that the graph file exists, so status/check never
// opens an ONNX session.
#ifndef KLLM_PERCEPTION_H
#define KLLM_PERCEPTION_H

#include <stddef.h>

#define PERCEPTION_FAMILY_MAX 32
#define PERCEPTION_PATH_MAX 1024

// Canonical families: "yunet" (face detection), "sface" (face embedding),
// "mediapipe-person" (person detection) and "nanodet" (COCO objects).
#define PERCEPTION_FAMILY_COUNT 4

typedef struct {
    int found;                        // a candidate directory/file exists
    int ready;                        // manifest and graph are usable
    char key[16];                     // short CLI key: yunet/sface/person/nanodet
    char family[PERCEPTION_FAMILY_MAX];
    char model[PERCEPTION_PATH_MAX];  // graph file or directory selected
    char dir[PERCEPTION_PATH_MAX];    // installed directory when known
    char graph[PERCEPTION_PATH_MAX];
    char manifest[PERCEPTION_PATH_MAX];
    int input_width;
    int input_height;
    int output_dim;
    char problem[256];
} PerceptionStatus;

// Canonical family name for a CLI/package key or alias, or NULL.
const char *perception_family_for_key(const char *key);
// Short CLI key for a canonical family, or NULL.
const char *perception_key_for_family(const char *family);
// Canonical family of index 0..PERCEPTION_FAMILY_COUNT-1, or NULL.
const char *perception_family_at(int i);

// Resolve one family: $KEPLER_<KEY>_MODEL override, then an installed
// directory whose kepler.json names kind "perception" and this family.
// Never returns NULL; fills `st` (status fields set, problem on failure).
void perception_resolve(const char *family, PerceptionStatus *st);

// 1 when the graph for `family` is installed and ready; writes the model dir
// (or the graph file's directory) into out when non-NULL.
int perception_find_dir(const char *family, char *out, size_t cap);

#endif // KLLM_PERCEPTION_H
