// kepler_person.h — `kepler person`: unified person profiles (face, voice,
// memory and presence share one person_id).
//
// Commands operate on the private 0600 store (~/.local/share/kepler/persons/
// persons.json, KEPLER_PERSONS_FILE overrides the path). Embeddings stay in
// the face/voice books; this command only shows identities and metadata.
#ifndef KLLM_KEPLER_PERSON_H
#define KLLM_KEPLER_PERSON_H

// `kepler person [list|show|sync|merge|forget|role|status|note|alias|help] ...`;
// argv[0] is the subcommand. `json` comes from the global --json flag.
// Returns a process exit code.
int person_cmd(int argc, char **argv, int json);

#endif // KLLM_KEPLER_PERSON_H
