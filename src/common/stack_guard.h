#ifndef PSCAL_COMMON_STACK_GUARD_H
#define PSCAL_COMMON_STACK_GUARD_H

#include <stdbool.h>
#include <stddef.h>

/*
 * How deep a program may be nested.
 *
 * The compilers read a program with functions that call themselves once for every level of it:
 * brackets, statements, types, `$( )`. How many levels there are is up to the program, and how
 * many fit is up to the thread's stack: 8 MB for a program's own thread on every host and for a
 * tool in the app, where running out of it ended every tab.
 *
 * A function that calls itself for each level asks pscalStackLow() first and reports an error
 * when it says so; one that walks a syntax tree asks through astNoRoomFor() (ast/ast.h). The
 * setters that build the trees also keep them within pscalTreeDepthLimit() levels.
 */

/* The lowest address a function that asks may run at; NULL until this thread has asked. */
extern _Thread_local char *pscal_stack_floor;

/* Works out this thread's floor on its first question. */
bool pscalStackLowAt(char *here);

/* True when what is left of this thread's stack should be kept for reporting the error. */
static inline bool pscalStackLow(void) {
    char *here = (char *)__builtin_frame_address(0);
    return (!pscal_stack_floor || here < pscal_stack_floor) && pscalStackLowAt(here);
}

/* The same for one that leaves other work more room than that. */
static inline bool pscalStackLacks(size_t bytes) {
    return pscalStackLow() || (size_t)((char *)__builtin_frame_address(0) - pscal_stack_floor) < bytes;
}

/* This thread's stack from its lowest address, and its size. False where neither is known. */
bool pscalStackBounds(char **low, size_t *size);

/* The most levels a syntax tree may have on this thread: 24,000, and fewer on a small stack. */
int pscalTreeDepthLimit(void);

/* What every compiler says about it, with the file and the line in its own way. */
#define PSCAL_NESTED_TOO_DEEPLY "the program is nested too deeply"

#endif
