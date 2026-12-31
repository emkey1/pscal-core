#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700 /* putenv */
#endif

#include "common/env_snapshot.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(PSCAL_TARGET_IOS)
#include "runtime/vproc/vproc.h"
#endif

extern char **environ;

#if defined(PSCAL_TARGET_IOS)
int pscalEnvSet(const char *name, const char *value) {
    return setenv(name, value, 1);
}

int pscalEnvUnset(const char *name) {
    return unsetenv(name);
}
#else
/* The NAME=VALUE strings in the environment that are from here, by address: open addressing, a power of
 * two of places. One that something else has replaced or removed stays listed, and is never freed. */
static char **ownedEntries;
static size_t ownedCount, ownedRoom;

/* Those that are out of it, oldest first from retiredAt, in a ring. */
#define RETIRED_MAX 4096
#define RETIRED_MIN 64 /* These stay however much they hold */
#define RETIRED_BYTES (1024 * 1024)
static struct {
    char *entry;
    size_t size;
} retired[RETIRED_MAX];
static size_t retiredAt, retiredCount, retiredBytes;

static pthread_mutex_t environmentLock = PTHREAD_MUTEX_INITIALIZER;

static size_t ownedPlace(char *const *places, size_t room, const char *entry) {
    size_t at = (size_t)(((uintptr_t)entry >> 4) * 0x9E3779B97F4A7C15ull) & (room - 1);
    while (places[at] && places[at] != entry) {
        at = (at + 1) & (room - 1);
    }
    return at;
}

static bool ownedReserve(void) {
    if ((ownedCount + 1) * 2 <= ownedRoom) {
        return true;
    }
    const size_t room = ownedRoom ? ownedRoom * 2 : 64;
    char **places = (char **)calloc(room, sizeof(char *));
    if (!places) {
        return false;
    }
    for (size_t i = 0; i < ownedRoom; ++i) {
        if (ownedEntries[i]) {
            places[ownedPlace(places, room, ownedEntries[i])] = ownedEntries[i];
        }
    }
    free(ownedEntries);
    ownedEntries = places;
    ownedRoom = room;
    return true;
}

static void ownedForget(size_t at) {
    ownedEntries[at] = NULL;
    ownedCount--;
    for (size_t next = (at + 1) & (ownedRoom - 1); ownedEntries[next]; next = (next + 1) & (ownedRoom - 1)) {
        char *moved = ownedEntries[next];
        ownedEntries[next] = NULL;
        ownedEntries[ownedPlace(ownedEntries, ownedRoom, moved)] = moved;
    }
}

/* `entry` has left the environment. */
static void retireEntry(char *entry) {
    if (!entry || ownedRoom == 0) {
        return;
    }
    const size_t at = ownedPlace(ownedEntries, ownedRoom, entry);
    if (!ownedEntries[at]) {
        return;
    }
    ownedForget(at);
    const size_t size = strlen(entry) + 1;
    while (retiredCount == RETIRED_MAX || (retiredCount > RETIRED_MIN && retiredBytes + size > RETIRED_BYTES)) {
        free(retired[retiredAt].entry);
        retiredBytes -= retired[retiredAt].size;
        retiredAt = (retiredAt + 1) % RETIRED_MAX;
        retiredCount--;
    }
    const size_t last = (retiredAt + retiredCount++) % RETIRED_MAX;
    retired[last].entry = entry;
    retired[last].size = size;
    retiredBytes += size;
}

static char *entryOf(const char *name, size_t length) {
    for (char **at = environ; at && *at; ++at) {
        if (strncmp(*at, name, length) == 0 && (*at)[length] == '=') {
            return *at;
        }
    }
    return NULL;
}

int pscalEnvSet(const char *name, const char *value) {
    const size_t length = name ? strlen(name) : 0;
    if (length == 0 || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    const size_t value_size = strlen(value) + 1;
    char *entry = (char *)malloc(length + 1 + value_size);
    if (!entry) {
        return -1;
    }
    memcpy(entry, name, length);
    entry[length] = '=';
    memcpy(entry + length + 1, value, value_size);

    pthread_mutex_lock(&environmentLock);
    char *before = entryOf(name, length);
    const bool set = ownedReserve() && putenv(entry) == 0;
    if (set) {
        ownedEntries[ownedPlace(ownedEntries, ownedRoom, entry)] = entry;
        ownedCount++;
        retireEntry(before);
    }
    pthread_mutex_unlock(&environmentLock);
    if (!set) {
        free(entry);
        return -1;
    }
    return 0;
}

int pscalEnvUnset(const char *name) {
    pthread_mutex_lock(&environmentLock);
    char *before = name && *name ? entryOf(name, strlen(name)) : NULL;
    const int result = unsetenv(name);
    if (result == 0) {
        retireEntry(before);
    }
    pthread_mutex_unlock(&environmentLock);
    return result;
}
#endif

char **pscalEnvironWalkBegin(void **walk) {
#if defined(PSCAL_TARGET_IOS)
    VProcEnv *copy = vprocEnvCapture();
    *walk = copy;
    return vprocEnvEntries(copy);
#else
    size_t count = 0;
    while (environ && environ[count]) {
        count++;
    }
    char **copy = (char **)calloc(count + 1, sizeof(char *));
    for (size_t i = 0; copy && i < count; ++i) {
        copy[i] = strdup(environ[i]);
        if (!copy[i]) {
            break;
        }
    }
    *walk = copy;
    return copy;
#endif
}

void pscalEnvironWalkEnd(void *walk) {
#if defined(PSCAL_TARGET_IOS)
    if (walk) {
        vprocEnvRelease((VProcEnv *)walk);
    }
#else
    char **copy = (char **)walk;
    for (size_t i = 0; copy && copy[i]; ++i) {
        free(copy[i]);
    }
    free(copy);
#endif
}

/* NAME_LEN counts the '=' as well. An entry usually stays where it was, so HINT is tried first. */
static const char *pscalEnvEntryFind(char **entries, size_t count, size_t hint, const char *entry,
                                     size_t name_len) {
    if (hint < count && entries[hint] && strncmp(entries[hint], entry, name_len) == 0) {
        return entries[hint];
    }
    for (size_t i = 0; i < count; ++i) {
        if (entries[i] && strncmp(entries[i], entry, name_len) == 0) {
            return entries[i];
        }
    }
    return NULL;
}

void pscalEnvSnapshotClear(PscalEnvSnapshot *snapshot) {
    if (!snapshot) {
        return;
    }
    if (snapshot->entries) {
        for (size_t i = 0; i < snapshot->count; ++i) {
            free(snapshot->entries[i]);
        }
        free(snapshot->entries);
    }
    snapshot->entries = NULL;
    snapshot->count = 0;
}

bool pscalEnvSnapshotTake(PscalEnvSnapshot *snapshot) {
    if (!snapshot) {
        return false;
    }

    pscalEnvSnapshotClear(snapshot);

    void *walk = NULL;
    char **entries = pscalEnvironWalkBegin(&walk);
    size_t count = 0;
    for (char **cursor = entries; cursor && *cursor; ++cursor) {
        count++;
    }

    char **copy = (char **)calloc(count + 1, sizeof(char *));
    if (!copy) {
        pscalEnvironWalkEnd(walk);
        return false;
    }

    size_t written = 0;
    for (char **cursor = entries; cursor && *cursor; ++cursor) {
        copy[written] = strdup(*cursor);
        if (!copy[written]) {
            snapshot->entries = copy;
            snapshot->count = written;
            pscalEnvSnapshotClear(snapshot);
            pscalEnvironWalkEnd(walk);
            return false;
        }
        written++;
    }
    pscalEnvironWalkEnd(walk);

    copy[written] = NULL;
    snapshot->entries = copy;
    snapshot->count = written;
    return true;
}

/* Only what changed. Every $(...) comes through here, and libc's environment is the whole app's on
 * iOS: unsetting all of it and setting it back left other tabs a moment with no PATH or HOME. */
bool pscalEnvSnapshotRestore(PscalEnvSnapshot *snapshot) {
    if (!snapshot || !snapshot->entries) {
        return true;
    }

    bool ok = true;
    void *walk = NULL;
    char **entries = pscalEnvironWalkBegin(&walk);
    size_t count = 0;
    while (entries && entries[count]) {
        count++;
    }

    for (size_t i = 0; i < count; ++i) {
        const char *entry = entries[i];
        const char *eq = strchr(entry, '=');
        if (!eq || entry == eq ||
            pscalEnvEntryFind(snapshot->entries, snapshot->count, i, entry, (size_t)(eq - entry) + 1)) {
            continue;
        }
        char *name = strndup(entry, (size_t)(eq - entry));
        if (!name || pscalEnvUnset(name) != 0) {
            ok = false;
        }
        free(name);
    }

    for (size_t i = 0; i < snapshot->count; ++i) {
        const char *entry = snapshot->entries[i];
        const char *eq = entry ? strchr(entry, '=') : NULL;
        if (!eq || entry == eq) {
            ok = false;
            continue;
        }
        const char *current = pscalEnvEntryFind(entries, count, i, entry, (size_t)(eq - entry) + 1);
        if (current && strcmp(current, entry) == 0) {
            continue;
        }
        char *name = strndup(entry, (size_t)(eq - entry));
        if (!name || pscalEnvSet(name, eq + 1) != 0) {
            ok = false;
        }
        free(name);
    }
    pscalEnvironWalkEnd(walk);

    pscalEnvSnapshotClear(snapshot);
    return ok;
}
