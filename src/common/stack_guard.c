#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "common/stack_guard.h"

#include <pthread.h>
#include <stdint.h>

#if defined(__linux__)
extern int pthread_getattr_np(pthread_t, pthread_attr_t *);
#endif

_Thread_local char *pscal_stack_floor = NULL;
static _Thread_local int gTreeDepthLimit = 0;

/* Left for reporting the error. The largest frames below a question are Aether's hints, about
 * 30 KB each; a small stack keeps a quarter. */
#define STACK_RESERVE ((size_t)256 * 1024)
/* Where the bounds are not known. */
#define STACK_GUESS ((size_t)128 * 1024)

/* A level of a finished tree costs the walks that do not ask up to 200 bytes of stack; the rest
 * is for what called them. */
#define TREE_DEPTH_MOST 24000
#define TREE_BYTES_A_LEVEL 350

bool pscalStackBounds(char **low, size_t *size) {
#if defined(__APPLE__)
    pthread_t self = pthread_self();
    char *top = (char *)pthread_get_stackaddr_np(self);
    size_t bytes = pthread_get_stacksize_np(self);
    if (top && bytes && (uintptr_t)top > bytes) {
        *low = top - bytes;
        *size = bytes;
        return true;
    }
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void *addr = NULL;
        size_t bytes = 0;
        bool known = pthread_attr_getstack(&attr, &addr, &bytes) == 0 && addr && bytes;
        pthread_attr_destroy(&attr);
        if (known) {
            *low = (char *)addr;
            *size = bytes;
            return true;
        }
    }
#endif
    return false;
}

bool pscalStackLowAt(char *here) {
    if (!pscal_stack_floor) {
        char *low = NULL;
        size_t size = 0;
        if (pscalStackBounds(&low, &size) && here > low) {
            pscal_stack_floor = low + (size / 4 < STACK_RESERVE ? size / 4 : STACK_RESERVE);
        } else {
            pscal_stack_floor = (uintptr_t)here > STACK_GUESS ? here - STACK_GUESS : (char *)1;
        }
    }
    return here < pscal_stack_floor;
}

int pscalTreeDepthLimit(void) {
    if (!gTreeDepthLimit) {
        char *low = NULL;
        size_t size = 0;
        gTreeDepthLimit = TREE_DEPTH_MOST;
        if (pscalStackBounds(&low, &size) && size / TREE_BYTES_A_LEVEL < TREE_DEPTH_MOST) {
            gTreeDepthLimit = (int)(size / TREE_BYTES_A_LEVEL);
        }
    }
    return gTreeDepthLimit;
}
