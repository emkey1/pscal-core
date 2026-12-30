#ifndef PSCAL_CACHE_H
#define PSCAL_CACHE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "compiler/bytecode.h"
#include "symbol/symbol.h"

// The number of the file format that this build reads and writes.
unsigned pscalBytecodeFileFormat(void);

bool loadBytecodeFromCache(const char* source_path,
                           const char* compiler_id,
                           const char* frontend_path,
                           const char** dependencies,
                           int dep_count,
                           BytecodeChunk* chunk);
void saveBytecodeToCache(const char* source_path, const char* compiler_id, const BytecodeChunk* chunk);
// For a frontend that passes dependencies to loadBytecodeFromCache(): the entry is only good for
// these files as they are now, so pass the same list in the same order, or the load misses.
void saveBytecodeToCacheWithDependencies(const char* source_path,
                                         const char* compiler_id,
                                         const char** dependencies,
                                         int dep_count,
                                         const BytecodeChunk* chunk);
// A program to run elsewhere: no META section, so no local paths, and of each
// module only the file's name (a FILE section), for run-time errors.
bool saveBytecodeToFile(const char* file_path, const char* source_path, const BytecodeChunk* chunk);
bool loadBytecodeFromFile(const char* file_path, BytecodeChunk* chunk);
// As saveBytecodeToFile(), onto an open stream at its current position; the
// container's offsets are relative to where it starts. Returns false if a
// write failed.
bool saveBytecodeToStream(FILE* f, const char* source_path, const BytecodeChunk* chunk);
// As loadBytecodeFromFile(), from a container already in memory (the bytes
// are copied). `label` names it in the messages printed on failure.
bool loadBytecodeFromMemory(const void* data, size_t size, const char* label, BytecodeChunk* chunk);

// Reads a chunk straight off disk without running the Phase 2b global-slot
// link step or the Phase 1e verifier -- the raw, pre-link encoding a fresh
// compile would have produced (DEFINE_GLOBAL_SLOT/GET_GSLOT/SET_GSLOT/
// GET_GSLOT_ADDRESS operands are still constant-pool NAME indices, not
// slots). For tools that need to round-trip bytecode byte-for-byte, e.g.
// pscald --emit-asm: linking is an in-memory rewrite of those operand
// fields, so disassembling post-link output and reassembling it verbatim
// would bake resolved slot indices back in as if they were name indices.
bool loadBytecodeFromFileUnlinked(const char* file_path, BytecodeChunk* chunk);

// Why the most recent loadBytecodeFromCache(), loadBytecodeFromFile() or
// loadBytecodeFromFileUnlinked() call on this thread returned false: a
// stale or missing cache entry, or which section and value of the file its
// reader rejected. Empty after a call that succeeded. Frontends print it
// under --verbose to explain a recompile.
const char* pscalCacheLastLoadError(void);
// Why the most recent save on this thread failed when the chunk itself was the
// reason (a value with no bytecode encoding); empty otherwise.
const char* pscalCacheLastSaveError(void);

// Build the canonical path for the cache file corresponding to a source path.
// Caller is responsible for freeing the returned string.
char* buildCachePath(const char* source_path, const char* compiler_id);
// The frontends' --prune-cache: removes every entry in $HOME/.pscal/bc_cache
// whose recorded source file no longer exists, for every compiler and every
// container format up to this build's, and judges nothing else. Entries it
// cannot check are kept. Prints a summary to `out` (with `verbose`, one line
// per entry removed or kept unchecked). Returns an exit status: 0, or 1 when
// the directory could not be read or an entry could not be removed.
int pruneBytecodeCache(FILE* out, bool verbose);

// Rebuild constructor aliases in procedure tables so fresh-compile and
// cache-loaded execution paths share identical callable symbol aliases.
void restoreProcedureConstructorAliases(HashTable* table);

// VM 2.0 Phase 6 (Docs/pscal_vm2_plan.md §6.3): expose the PSB3 value codec
// (writeValue/readValue) as a self-framed (length-prefixed) record for the
// record/replay journal, so the journal reuses the same Value serialization
// as the bytecode cache instead of inventing a second scheme. Returns false
// on an unsupported Value variant (write) or a truncated/corrupt frame
// (read); the caller decides how to degrade (record: skip journaling this
// call's result; replay: abort cleanly).
bool pscalCacheWriteValueFramed(FILE* out, const Value* v);
bool pscalCacheReadValueFramed(FILE* in, Value* out);

// A hash of everything but the code that a saved file of the program would
// hold: its constants, routines, types and globals, and the settings it was
// compiled under. What is made from a program can be kept under this and its
// code (vm_native.inc). A shell function's own chunk is left out.
uint64_t pscalCacheContentsHash(const BytecodeChunk* chunk);

#endif // PSCAL_CACHE_H
