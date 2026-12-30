// sensor_cli.h — `kepler sensor` frontend: register sensors/zones, submit
// detector events to the daemon inbox, and inspect recent fast-memory events.
#ifndef KLLM_SENSOR_CLI_H
#define KLLM_SENSOR_CLI_H

// `kepler sensor [list|add|remove|link|mute|emit|events|path] ...`;
// argv[0] is the subcommand. `json` comes from the global --json flag.
// Returns a process exit code.
int sensor_cmd(int argc, char **argv, int json);

#endif // KLLM_SENSOR_CLI_H
