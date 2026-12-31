#include "core/type_registry.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "common/name_index.h"
#include "core/utils.h"

#include <stdint.h>

/* A table is a list with its newest entry first. The names of all its entries are found through the first one, which
 * hands the index on when another comes before it, so tables that a front end swaps in and out keep theirs. */
typedef struct TypeNames {
    NameIndex index;
    TypeEntry **entries;
    int capacity;
} TypeNames;

static void freeTypeNames(TypeNames *names) {
    if (!names) return;
    nameIndexFree(&names->index);
    free(names->entries);
    free(names);
}

TypeEntry *findTypeEntry(const char *name) {
    if (!name) {
        return NULL;
    }

    const TypeNames *names = type_table ? type_table->names : NULL;
    if (names) {
        for (int i = nameIndexNewest(&names->index, name, strlen(name)); i >= 0; i = nameIndexOlder(&names->index, i)) {
            if (strcasecmp(names->entries[i]->name, name) == 0) return names->entries[i];
        }
        return NULL;
    }
    for (TypeEntry *entry = type_table; entry; entry = entry->next) {
        if (entry->name && strcasecmp(entry->name, name) == 0) {
            return entry;
        }
    }

    return NULL;
}

void typeTableAdd(TypeEntry *entry) {
    TypeNames *names = type_table ? type_table->names : calloc(1, sizeof(TypeNames));
    if (type_table) type_table->names = NULL;
    if (names && names->index.count == names->capacity) {
        int capacity = names->capacity ? names->capacity * 2 : 16;
        TypeEntry **grown = realloc(names->entries, (size_t)capacity * sizeof(*grown));
        if (grown) {
            names->entries = grown;
            names->capacity = capacity;
        }
    }
    if (names && (names->index.count == names->capacity ||
                  !nameIndexAdd(&names->index, entry->name, strlen(entry->name)))) {
        freeTypeNames(names); // No memory: this table is walked from here on
        names = NULL;
    }
    if (names) names->entries[names->index.count - 1] = entry;
    entry->names = names;
    entry->next = type_table;
    type_table = entry;
    pscalNoteTypeTablesChanged();
}

void typeEntryTakes(TypeEntry *entry, AST *type) {
    if (entry->typeAST && entry->typeAST->type_entry == entry) entry->typeAST->type_entry = NULL;
    entry->typeAST = type;
    if (type) type->type_entry = entry;
}

TypeEntry *typeEntryOf(const AST *type) {
    return type && type->type_entry && type->type_entry->typeAST == type ? type->type_entry : NULL;
}

void typeTableForget(void) {
    for (TypeEntry *entry = type_table; entry; entry = entry->next) {
        typeEntryTakes(entry, NULL);
        freeTypeNames(entry->names);
        entry->names = NULL;
    }
}

void reserveTypePlaceholder(const char *name, VarType kind) {
    if (!name) {
        return;
    }

    TypeEntry *existing = findTypeEntry(name);
    if (existing) {
        if (!existing->typeAST) {
            AST *placeholder = newASTNode(AST_INTERFACE, NULL);
            setTypeAST(placeholder, kind);
            typeEntryTakes(existing, placeholder);
        } else if (existing->typeAST->var_type == TYPE_UNKNOWN && kind != TYPE_UNKNOWN) {
            setTypeAST(existing->typeAST, kind);
        }
        pscalNoteTypeTablesChanged();
        return;
    }

    TypeEntry *entry = calloc(1, sizeof(TypeEntry));
    if (!entry) {
        EXIT_FAILURE_HANDLER();
        return;
    }

    entry->name = strdup(name);
    if (!entry->name) {
        free(entry);
        EXIT_FAILURE_HANDLER();
        return;
    }

    AST *placeholder = newASTNode(AST_INTERFACE, NULL);
    if (!placeholder) {
        free(entry->name);
        free(entry);
        EXIT_FAILURE_HANDLER();
        return;
    }

    setTypeAST(placeholder, kind);
    typeEntryTakes(entry, placeholder);
    typeTableAdd(entry);
}

int typeLevels(const AST *type) {
    if (!type || astNoRoomFor(type)) return 0;
    int most = 0;
    switch (type->type) {
        case AST_TYPE_REFERENCE:
        case AST_VARIABLE: {
            const TypeEntry *named = type->token ? findTypeEntry(type->token->value) : NULL;
            return named ? named->levels : 0;
        }
        case AST_ARRAY_TYPE:
            return 1 + typeLevels(type->right);
        case AST_RECORD_TYPE:
            for (int i = 0; i < type->child_count; i++) {
                const AST *field = type->children[i];
                if (!field || field->type != AST_VAR_DECL) continue;
                int levels = typeLevels(field->right);
                if (levels > most) most = levels;
            }
            return 1 + most;
        default:
            return 0;
    }
}

void insertType(const char *name, AST *typeAST) {
    if (!name || !typeAST) {
        return;
    }

    TypeEntry *existing = findTypeEntry(name);
    /* A value is made and copied one level of its type inside another. */
    int levels = typeLevels(typeAST);
    if (levels > PSCAL_MAX_RECORD_EMBED_DEPTH) {
        astNoteTooDeep(typeAST->token ? typeAST->token->line : 0);
    }
    AST *copy = copyAST(typeAST);
    if (!copy) {
        EXIT_FAILURE_HANDLER();
        return;
    }

    if (existing) {
        if (existing->typeAST) {
            /* Intentionally an inert call: the entry is still linked and still
             * points at this node, so freeAST() bails out on isNodeInTypeTable()
             * without releasing anything (and, since that guard no longer stamps
             * node->freed, without poisoning it either).
             *
             * Do NOT "fix" this by unlinking first the way freeTypeTableASTNodes
             * does. This branch is mostly placeholder promotion
             * (reserveTypePlaceholder() then insertType()), and anything parsed
             * in between -- forward references, recursive records, Aether class
             * members -- captured the placeholder pointer in a
             * TYPE_REFERENCE->right or a symbol's type_def. Genuinely freeing it
             * here would dangle every one of those. The superseded node is
             * orphaned instead: a small leak bounded by the number of type
             * redefinitions, traded for not handing out dangling pointers. */
            freeAST(existing->typeAST);
        }
        typeEntryTakes(existing, copy);
        existing->levels = levels;
        pscalNoteTypeTablesChanged();
        return;
    }

    TypeEntry *entry = calloc(1, sizeof(TypeEntry));
    if (!entry) {
        freeAST(copy);
        EXIT_FAILURE_HANDLER();
        return;
    }

    entry->name = strdup(name);
    if (!entry->name) {
        free(entry);
        freeAST(copy);
        EXIT_FAILURE_HANDLER();
        return;
    }

    typeEntryTakes(entry, copy);
    entry->levels = levels;
    typeTableAdd(entry);
}

AST *lookupType(const char *name) {
    const TypeEntry *entry = findTypeEntry(name);
    return entry ? entry->typeAST : NULL;
}

/* lookupTypeCached: a direct-mapped cache keyed by the name pointer (the VM
 * passes the same AST token text each time). A hit also needs the same text,
 * so a freed and reused name buffer cannot match, and the same type table:
 * its generation (bumped by every insert and by freeing the table) and its
 * head (front ends that swap whole tables in and out). Misses are cached too:
 * built-in type names such as Integer are not in the table, and those were the
 * slowest lookups, a walk of the whole list.
 *
 * _Thread_local, not PSCAL_THREAD_LOCAL: on desktop builds type_table is one
 * list for every thread but this cache must still be per thread, since entries
 * are written without a lock. Small on purpose (it is per thread). */
#define TYPE_LOOKUP_CACHE_SIZE 256
#define TYPE_LOOKUP_CACHE_NAME 24

typedef struct {
    const char *key;
    AST *result;
    TypeEntry *head;
    uint64_t generation;
    char name[TYPE_LOOKUP_CACHE_NAME];
} TypeLookupCacheEntry;

static _Thread_local TypeLookupCacheEntry tls_type_lookup_cache[TYPE_LOOKUP_CACHE_SIZE];

AST *lookupTypeCached(const char *name) {
    if (!name) {
        return NULL;
    }
    uintptr_t h = (uintptr_t)name;
    h ^= h >> 4;
    h ^= h >> 9;
    TypeLookupCacheEntry *e = &tls_type_lookup_cache[h & (TYPE_LOOKUP_CACHE_SIZE - 1)];
    uint64_t generation = pscalTypeTablesGeneration();
    if (e->key == name && e->generation == generation && e->head == type_table &&
        strcmp(e->name, name) == 0) {
        return e->result;
    }
    AST *result = lookupType(name);
    size_t len = strlen(name);
    if (len < TYPE_LOOKUP_CACHE_NAME) {
        memcpy(e->name, name, len + 1);
        e->key = name;
        e->result = result;
        e->head = type_table;
        e->generation = generation;
    }
    return result;
}
