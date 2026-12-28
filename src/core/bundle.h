#ifndef PSCAL_BUNDLE_H
#define PSCAL_BUNDLE_H

/* A program as one executable: `<frontend> --bundle prog -o out` copies the
 * running frontend and appends the program's bytecode (a PSB3 container, as
 * saveBytecodeToFile() writes), optionally the program's text, and a trailer
 * at the very end of the file. A frontend's main() checks its own executable
 * for that trailer first; when it finds one, it runs the bundled program with
 * the whole command line as the program's arguments.
 *
 * Distribution, not protection: the bytecode keeps every string, routine name
 * and line number, and an exsh bundle carries the script's text verbatim.
 *
 * Not on iOS: the app never writes or runs an executable of its own, so there
 * pscalBundleOpenSelf() finds nothing and pscalBundleWrite() refuses. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "compiler/bytecode.h"

typedef struct PscalBundle {
    uint8_t *chunk_data;   /* the PSB3 container */
    size_t chunk_size;
    char *source;          /* NUL-terminated program text, or NULL */
    size_t source_size;
    uint8_t *native_data;  /* the program translated to C, a shared library (--build), or NULL */
    size_t native_size;
    int frontend_kind;     /* FrontendKind of the frontend that wrote it */
    char *exe_path;        /* the executable it was read from */
    char *source_name;     /* the source's file name, no directory, or NULL */
} PscalBundle;

/* 1: the running executable carries a program, now in *out (release it with
 * pscalBundleFree()). 0: it does not, or this is iOS. -1: it carries one that
 * is damaged or written by another frontend; the reason is on stderr. */
int pscalBundleOpenSelf(int expected_frontend_kind, PscalBundle *out);

/* The running executable's path (malloc'd), or NULL. */
char *pscalExecutablePath(void);

/* Loads the bundled bytecode as loadBytecodeFromFile() loads a file: link,
 * verify, and the procedure table restored. Prints the reason on failure. */
bool pscalBundleLoadChunk(const PscalBundle *bundle, BytecodeChunk *chunk);

void pscalBundleFree(PscalBundle *bundle);

/* Writes `out_path`: a copy of the running executable, `chunk` (pre-link, as
 * the cache stores it), and `source` when not NULL. Mode 0755, written beside
 * the destination and renamed over it. Prints the reason on failure. */
bool pscalBundleWrite(const char *out_path, const char *source_path,
                      const BytecodeChunk *chunk,
                      const char *source, size_t source_size);

/* `--build`: appends the shared library at `lib_path` (the program translated
 * to C, built against this executable) to the bundle `out_path` has just been
 * written as. Prints the reason on failure; the bundle is then unusable. */
bool pscalBundleAttachNative(const char *out_path, const char *lib_path);

/* The output a `--bundle` without `-o` writes: the source's file name without
 * its extension, in the working directory ("a.out" if that leaves nothing).
 * Caller frees. */
char *pscalBundleDefaultOutput(const char *source_path);

/* For a frontend that stops parsing options at the program's path: the words
 * after it may be only `-o <path>`. Sets *out_path when one is there. Returns
 * false, with a message naming `tool`, for anything else. */
bool pscalBundleTrailingArgs(const char *tool, int argc, char **argv, int start,
                             const char **out_path);

#endif /* PSCAL_BUNDLE_H */
