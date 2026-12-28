#include "backend_ast/builtin.h"
#include "core/utils.h"
#include "vm/vm.h"
#include "core/globals.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct {
    int x1;
    int y1;
    int x2;
    int y2;
    int x3;
    int y3;
    int level;
    char drawChar;
} SierpinskiWorkerTask;

static pthread_mutex_t gSierpinskiStartMutex = PSCAL_WAIT_LOCK;
static pthread_cond_t gSierpinskiStartCond = PTHREAD_COND_INITIALIZER;
static int gSierpinskiPendingWorkers = 0;
static bool gSierpinskiWorkersReleased = false;

/* False when the program ends first. */
static bool sierpinskiWorkerAwaitRelease(VM *vm) {
    for (;;) {
        struct timespec soon;
        clock_gettime(CLOCK_REALTIME, &soon);
        soon.tv_nsec += 100000000L;
        if (soon.tv_nsec >= 1000000000L) {
            soon.tv_sec++;
            soon.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&gSierpinskiStartMutex);
        if (!gSierpinskiWorkersReleased) {
            (void)pscalCondWait(&gSierpinskiStartCond, &gSierpinskiStartMutex, &soon);
        }
        const bool released = gSierpinskiWorkersReleased;
        pthread_mutex_unlock(&gSierpinskiStartMutex);
        if (released || vmCallInterrupted(vm)) {
            return released;
        }
    }
}

static void sierpinskiWorkerFinished(void) {
    pthread_mutex_lock(&gSierpinskiStartMutex);
    if (gSierpinskiPendingWorkers > 0) {
        gSierpinskiPendingWorkers--;
        if (gSierpinskiPendingWorkers == 0) {
            gSierpinskiWorkersReleased = false;
        }
    }
    pthread_mutex_unlock(&gSierpinskiStartMutex);
}

static void sierpinskiDrawPoint(int x, int y, char drawChar) {
    int absX = gWindowLeft + x - 1;
    int absY = gWindowTop + y - 1;

    if (absX < 1) {
        absX = 1;
    }
    if (absY < 1) {
        absY = 1;
    }

    char point[40]; /* in one print, so that the threads' points don't mix */
    snprintf(point, sizeof(point), "\x1B[%d;%dH%c", absY, absX, drawChar);
    fputs(point, stdout);
    fflush(stdout);
}

static void sierpinskiDrawRecursive(VM *vm,
                                    int x1,
                                    int y1,
                                    int x2,
                                    int y2,
                                    int x3,
                                    int y3,
                                    int level,
                                    char drawChar) {
    if (vmCallInterrupted(vm)) {
        return;
    }
    if (level <= 0) {
        sierpinskiDrawPoint(x1, y1, drawChar);
        sierpinskiDrawPoint(x2, y2, drawChar);
        sierpinskiDrawPoint(x3, y3, drawChar);
        return;
    }

    int mx1 = (x1 + x2) / 2;
    int my1 = (y1 + y2) / 2;
    int mx2 = (x2 + x3) / 2;
    int my2 = (y2 + y3) / 2;
    int mx3 = (x3 + x1) / 2;
    int my3 = (y3 + y1) / 2;
    int nextLevel = level - 1;

    sierpinskiDrawRecursive(vm, x1, y1, mx1, my1, mx3, my3, nextLevel, drawChar);
    sierpinskiDrawRecursive(vm, mx1, my1, x2, y2, mx2, my2, nextLevel, drawChar);
    sierpinskiDrawRecursive(vm, mx3, my3, mx2, my2, x3, y3, nextLevel, drawChar);
}

static void sierpinskiThreadCleanup(void *user_data) {
    free(user_data);
    sierpinskiWorkerFinished();
}

static void sierpinskiThreadEntry(VM *threadVm, void *user_data) {
    SierpinskiWorkerTask *task = (SierpinskiWorkerTask *)user_data;
    pthread_cleanup_push(sierpinskiThreadCleanup, task); /* a kill ends the thread without the job's own cleanup */
    if (sierpinskiWorkerAwaitRelease(threadVm)) {
        int level = task->level >= 0 ? task->level : 0;
        sierpinskiDrawRecursive(threadVm,
                                task->x1,
                                task->y1,
                                task->x2,
                                task->y2,
                                task->x3,
                                task->y3,
                                level,
                                task->drawChar);
    }
    pthread_cleanup_pop(0);
}

static char coerceDrawChar(const Value *value) {
    if (!value) {
        return '+';
    }
    if (VALUE_TYPE(*value) == TYPE_CHAR) {
        return (char)AS_CHAR(*value);
    }
    if (IS_INTLIKE(*value)) {
        return (char)AS_INTEGER(*value);
    }
    if (VALUE_TYPE(*value) == TYPE_STRING && AS_STRING(*value) && AS_STRING(*value)[0] != '\0') {
        return AS_STRING(*value)[0];
    }
    return '+';
}

Value vmBuiltinSierpinskiSpawnWorker(VM *vm, int arg_count, Value *args) {
    if (arg_count != 7 && arg_count != 8) {
        runtimeError(vm, "SierpinskiSpawnWorker expects 7 or 8 arguments.");
        return makeInt(-1);
    }

    for (int i = 0; i < 7; ++i) {
        if (!IS_INTLIKE(args[i])) {
            runtimeError(vm, "SierpinskiSpawnWorker argument %d must be integral.", i + 1);
            return makeInt(-1);
        }
    }

    SierpinskiWorkerTask *task = (SierpinskiWorkerTask *)calloc(1, sizeof(SierpinskiWorkerTask));
    if (!task) {
        runtimeError(vm, "SierpinskiSpawnWorker failed to allocate task.");
        return makeInt(-1);
    }

    task->x1 = (int)AS_INTEGER(args[0]);
    task->y1 = (int)AS_INTEGER(args[1]);
    task->x2 = (int)AS_INTEGER(args[2]);
    task->y2 = (int)AS_INTEGER(args[3]);
    task->x3 = (int)AS_INTEGER(args[4]);
    task->y3 = (int)AS_INTEGER(args[5]);
    task->level = (int)AS_INTEGER(args[6]);
    task->drawChar = (arg_count == 8) ? coerceDrawChar(&args[7]) : '+';

    VM *targetVm = vm;
    if (targetVm && targetVm->threadOwner) {
        targetVm = targetVm->threadOwner;
    }

    pthread_mutex_lock(&gSierpinskiStartMutex);
    if (gSierpinskiPendingWorkers++ == 0) {
        gSierpinskiWorkersReleased = false;
    }
    pthread_mutex_unlock(&gSierpinskiStartMutex);

    int id = vmSpawnCallbackThread(targetVm, sierpinskiThreadEntry, task, sierpinskiThreadCleanup);
    if (id < 0) {
        sierpinskiThreadCleanup(task);
        runtimeError(vm, "SierpinskiSpawnWorker failed to spawn thread.");
        return makeInt(-1);
    }

    return makeInt(id);
}

Value vmBuiltinSierpinskiReleaseWorkers(VM *vm, int arg_count, Value *args) {
    (void)args;

    if (arg_count != 0) {
        runtimeError(vm, "SierpinskiReleaseWorkers expects no arguments.");
        return makeVoid();
    }

    pthread_mutex_lock(&gSierpinskiStartMutex);
    gSierpinskiWorkersReleased = true;
    pthread_cond_broadcast(&gSierpinskiStartCond);
    pthread_mutex_unlock(&gSierpinskiStartMutex);

    return makeVoid();
}

void registerSierpinskiBuiltins(void) {
    registerVmBuiltin("SierpinskiSpawnWorker", vmBuiltinSierpinskiSpawnWorker,
                      BUILTIN_TYPE_FUNCTION, NULL, FX_PROC);
    registerVmBuiltin("SierpinskiReleaseWorkers", vmBuiltinSierpinskiReleaseWorkers,
                      BUILTIN_TYPE_PROCEDURE, NULL, FX_PROC);
}
