#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char **entries;
    size_t count;
} PscalEnvSnapshot;

/* A copy of the environment to walk, NULL-terminated, so whoever walks it can set and unset as it
 * goes. On iOS libc's is the whole app's and another tab can change it, so there the copy is taken
 * under the lock its writers hold, and nothing is locked after that. */
char **pscalEnvironWalkBegin(void **walk);
void pscalEnvironWalkEnd(void *walk);

/* setenv and unsetenv for whoever does it all day. The C libraries of Linux and macOS keep every value
 * that a name has had, so a loop that sets a variable grew for as long as it ran. These free the old
 * values, not at once: what getenv has given stays good until thousands of names have been set after it.
 * On iOS they are the program's own setenv and unsetenv, which do the same. */
int pscalEnvSet(const char *name, const char *value);
int pscalEnvUnset(const char *name);

bool pscalEnvSnapshotTake(PscalEnvSnapshot *snapshot);
bool pscalEnvSnapshotRestore(PscalEnvSnapshot *snapshot);
void pscalEnvSnapshotClear(PscalEnvSnapshot *snapshot);

#ifdef __cplusplus
}
#endif
