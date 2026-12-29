// agent_graph.h — local knowledge graph (entities, relations, provenance).
//
// Stored as a private JSON Lines file under $KEPLER_MEMORY_DIR alongside
// memory.jsonl: knowledge-graph.jsonl (0600 in a 0700 directory). Nodes have
// one of the canonical types person/device/room/place/event/task/thing/fact/
// source; edges carry provenance (source, ts, confidence, note).
#ifndef KLLM_AGENT_GRAPH_H
#define KLLM_AGENT_GRAPH_H

// Create/update a relation edge between two entities. Missing nodes are
// created; `from_type`/`to_type` default to an existing node's type or
// "thing". Returns 0 and a short report in *out (malloc'd), or -1 with an
// "ERROR: ..." message in *err.
int agent_graph_link(const char *from, const char *to, const char *rel,
                     const char *from_type, const char *to_type,
                     const char *source, double confidence, const char *note,
                     char **out, char **err);

// Forget a node (entity id/name or explicit `entity`) and its incident edges,
// or remove edges matching from/to/rel filters (NULL/empty = wildcard).
int agent_graph_forget(const char *entity, const char *from, const char *to,
                       const char *rel, char **out, char **err);

// Read-only search over nodes and edges. Filters are optional; query matches
// any field case-insensitively. limit 0 = default 20, capped at 100.
int agent_graph_query(const char *query, const char *type, const char *entity,
                      const char *rel, int limit, char **out, char **err);

// Sync a saved memory entry into the graph as a fact node with `about`
// (person) and `source` edges. Best effort, no user-facing output.
int agent_graph_memory_save(const char *scope, const char *key,
                            const char *content, const char *tags,
                            const char *speaker, char **err);
int agent_graph_memory_forget(const char *scope, const char *key,
                              const char *speaker);

// Lazily mirror the configured device registry as device/room nodes with
// in_room edges. Safe to call repeatedly; the file is rewritten only on
// changes.
int agent_graph_sync_devices(void);

// Compact relevant card for the turn prompt (malloc'd, may be empty string).
// Includes matching nodes/edges and the active speaker's person neighborhood.
char *agent_graph_prompt_card(const char *query, const char *speaker,
                              int max_chars);

#endif
