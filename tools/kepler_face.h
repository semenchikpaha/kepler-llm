// kepler_face.h — `kepler face`: explicit face book management (SFace).
//
// Commands operate on the private 0600 face book (~/.local/share/kepler/
// faces/reference.json, KEPLER_FACE_PROFILE overrides the path). Enrolment
// runs YuNet + SFace through the installed perception heads; list/forget/role/
// transfer only touch the book. Embeddings are never printed.
#ifndef KLLM_KEPLER_FACE_H
#define KLLM_KEPLER_FACE_H

// `kepler face [list|enroll|identify|forget|role|transfer] ...`; argv[0] is
// the subcommand. `json` comes from the global --json flag. Returns a process
// exit code.
int face_cmd(int argc, char **argv, int json);

#endif // KLLM_KEPLER_FACE_H
