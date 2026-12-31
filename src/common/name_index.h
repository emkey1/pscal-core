#ifndef PSCAL_NAME_INDEX_H
#define PSCAL_NAME_INDEX_H

/* Finds the entries of a growing list by name without a walk through the list. The list itself stays its owner's;
 * the index knows entry 0, 1, 2 ... of it by the hash of a name, with no regard to case. An entry it gives has the
 * same hash, so the owner still compares the names (and minds the case, where that counts).
 *
 *     for (int i = nameIndexNewest(&index, name, length); i >= 0; i = nameIndexOlder(&index, i))
 *         if (strcmp(items[i].name, name) == 0) return &items[i];
 *
 * An index of zeros is an empty one. */

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned hash;
    int older; /* The entry before this one in its bucket, or -1 */
} NameIndexEntry;

typedef struct {
    NameIndexEntry *entries;
    int count;
    int capacity;
    int *buckets; /* The newest entry of each, or -1; as many as there is room for entries */
} NameIndex;

static inline unsigned nameIndexHash(const char *name, size_t length) {
    unsigned hash = 2166136261u;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + ('a' - 'A'));
        hash = (hash ^ c) * 16777619u;
    }
    return hash ^ (hash >> 15);
}

static inline void nameIndexFree(NameIndex *index) {
    free(index->entries);
    free(index->buckets);
    memset(index, 0, sizeof(*index));
}

/* The list has one entry more, with this name. False without memory: then it must not have it. */
static inline bool nameIndexAdd(NameIndex *index, const char *name, size_t length) {
    if (index->count == index->capacity) {
        int capacity = index->capacity ? index->capacity * 2 : 16;
        int *buckets = (int *)malloc((size_t)capacity * sizeof(int));
        NameIndexEntry *entries =
            buckets ? (NameIndexEntry *)realloc(index->entries, (size_t)capacity * sizeof(*entries)) : NULL;
        if (!entries) {
            free(buckets);
            return false;
        }
        for (int i = 0; i < capacity; i++) buckets[i] = -1;
        for (int i = 0; i < index->count; i++) {
            int *newest = &buckets[entries[i].hash & (unsigned)(capacity - 1)];
            entries[i].older = *newest;
            *newest = i;
        }
        free(index->buckets);
        index->buckets = buckets;
        index->entries = entries;
        index->capacity = capacity;
    }
    unsigned hash = nameIndexHash(name, length);
    int *newest = &index->buckets[hash & (unsigned)(index->capacity - 1)];
    index->entries[index->count].hash = hash;
    index->entries[index->count].older = *newest;
    *newest = index->count++;
    return true;
}

/* The list has only its first `count` entries left. */
static inline void nameIndexCut(NameIndex *index, int count) {
    while (index->count > count) {
        const NameIndexEntry *last = &index->entries[--index->count];
        index->buckets[last->hash & (unsigned)(index->capacity - 1)] = last->older;
    }
}

static inline int nameIndexSame(const NameIndex *index, int entry, unsigned hash) {
    while (entry >= 0 && index->entries[entry].hash != hash) entry = index->entries[entry].older;
    return entry;
}

/* The newest entry that may have the name, and from one such to the next older one; -1 at the end. */
static inline int nameIndexNewest(const NameIndex *index, const char *name, size_t length) {
    if (!index->count) return -1;
    unsigned hash = nameIndexHash(name, length);
    return nameIndexSame(index, index->buckets[hash & (unsigned)(index->capacity - 1)], hash);
}

static inline int nameIndexOlder(const NameIndex *index, int entry) {
    return nameIndexSame(index, index->entries[entry].older, index->entries[entry].hash);
}

#endif
