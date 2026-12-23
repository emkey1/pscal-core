// src/compiler/explore.h
// Copyright 2026 Mike Miller
// SPDX-License-Identifier: Apache-2.0
//
// What a compile did, step by step, as data: the tokens, the tree after each
// pass, the bytecode, and that bytecode as the VM loads it. A front end's
// --explore=FILE writes it, and the Mac app's Code Explorer reads it.
//
// FILE holds one JSON object to a line, written as soon as its step is done, so
// a program that doesn't compile still leaves every step up to the error:
//
//   {"explore":1, "language":, "file":, "text":}   first; text is what the lexer read
//   {"tokens":[{line, column, at, length, kind, text}...]}
//   {"tree":STAGE, "nodes":[{depth, node, role, line, column, text, type}...]}
//                                                  the root first, each node before its children
//   {"code":"compiled", "routines":, "instructions":, "constants":, "globals":, "locals":}
//   {"code":"loaded", "fused":[{at, op, length}...]}   the runs the VM makes one of
//   {"end":true, "ok":true|false}                  last; missing when the front end stopped at once
//
// Lines and columns count from 1, `at` from 0 in text; an unknown one is left
// out. A reader ignores keys it doesn't know; "explore" goes up when one it
// may know changes meaning.

#ifndef PSCAL_EXPLORE_H
#define PSCAL_EXPLORE_H

#include "ast/ast.h"
#include "compiler/bytecode.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

// "-" writes to standard output. False, with the reason on standard error, when
// FILE can't be written. Everything below does nothing without an open export.
bool pscalExploreOpen(const char *out_path, const char *language, const char *source_path, const char *text);
bool pscalExploreActive(void);
void pscalExploreClose(bool ok);

// Where a line and column are in the text, or -1.
int pscalExploreOffset(int line, int column);

void pscalExploreTokensBegin(void);
void pscalExploreToken(int line, int column, int at, int length, const char *kind);
void pscalExploreTokensEnd(void);

// The shared tree.
void pscalExploreTree(const char *stage, const AST *root);
// A front end's own tree, node by node from the root; each Begin has its End.
void pscalExploreTreeBegin(const char *stage);
void pscalExploreNodeBegin(const char *node, const char *role, int line, int column,
                           const char *text, size_t length, const char *type);
void pscalExploreNodeEnd(void);
void pscalExploreTreeEnd(void);

// A linked chunk that hasn't run.
void pscalExploreCode(BytecodeChunk *chunk, HashTable *procedures);

// The names of the routines' variables, which the bytecode knows by number. The compiler
// gives them all; they are kept for an export, or once asked for (step.h), until the next compile's.
void pscalExploreKeepLocals(void);
void pscalExploreForgetLocals(void);
void pscalExploreLocal(int routine, int slot, const char *name, int line);
// A block's variables take the numbers of an earlier block's, so the line matters. NULL when
// it has no name in the source.
const char *pscalExploreLocalName(int routine, int slot, int line);

void pscalWriteJsonString(FILE *out, const char *text, size_t length);

#endif
