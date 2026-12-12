#pragma once

#include "core/globals.h"
#include "ast/ast.h"

TypeEntry *findTypeEntry(const char *name);
void reserveTypePlaceholder(const char *name, VarType kind);
void insertType(const char *name, AST *typeAST);
AST *lookupType(const char *name);
// lookupType with a small per-thread cache, for the VM's hot paths: the same
// answer, without walking the type table each time a store resolves a type by
// name. An entry holds while the type table is the same list
// (pscalTypeTablesGeneration and its head) and the name has the same text.
AST *lookupTypeCached(const char *name);
