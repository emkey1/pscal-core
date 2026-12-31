#pragma once

#include "core/globals.h"
#include "ast/ast.h"

TypeEntry *findTypeEntry(const char *name);
/* A new entry becomes the first of type_table. Every one comes in through here. */
void typeTableAdd(TypeEntry *entry);
/* The type of an entry is this node now (or none), which knows the entry in its turn. */
void typeEntryTakes(TypeEntry *entry, AST *type);
/* The entry whose type is this very node, or NULL. */
TypeEntry *typeEntryOf(const AST *type);
/* Before the entries themselves are freed. */
void typeTableForget(void);
void reserveTypePlaceholder(const char *name, VarType kind);
void insertType(const char *name, AST *typeAST);
/* How many records and arrays a value of this type holds inside each other. A named type has been
 * counted when it was declared; what a pointer points to is not part of the value. */
int typeLevels(const AST *type);
AST *lookupType(const char *name);
// lookupType with a small per-thread cache, for the VM's hot paths: the same
// answer, without walking the type table each time a store resolves a type by
// name. An entry holds while the type table is the same list
// (pscalTypeTablesGeneration and its head) and the name has the same text.
AST *lookupTypeCached(const char *name);
