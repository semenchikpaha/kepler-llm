// kepler_vision.h — `kepler vision`: perception-package status and download.
//
// Installs the small ONNX perception heads (YuNet face detection, SFace face
// embedding, MediaPipe person, NanoDet objects) under
// ~/.local/share/kepler/perception/<pkg>/ with a flat kepler.json. No model is
// opened here: status/check only verify the installed files and manifest.
#ifndef KLLM_KEPLER_VISION_H
#define KLLM_KEPLER_VISION_H

// `kepler vision [status|list|check|pull] ...`; argv[0] is the subcommand.
// `json` comes from the global --json flag. Returns a process exit code.
int vision_cmd(int argc, char **argv, int json);

#endif // KLLM_KEPLER_VISION_H
