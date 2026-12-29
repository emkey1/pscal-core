#ifndef PSCAL_SDL_IOS_DISPATCH_H
#define PSCAL_SDL_IOS_DISPATCH_H

#if defined(SDL) && defined(PSCAL_TARGET_IOS)

#include <stdarg.h>
#include <stdbool.h>
#include <string.h>
#include "core/types.h"

struct VM_s;

/* In the apps SDL's work is done on the main thread, which is no task and has no terminal. So it knows whose work it does, and
 * keeps what that has to say until the program's own thread is back. */
typedef struct {
    int task;
    bool failed;
    char said[1024];
} PscalSdlCaller;

/* The task that is the program on this thread. A shell gives each of its commands a task, but what its builtins open is its own. */
int pscalSdlProgram(void);

/* On the main thread: the program that it works for, or NULL. */
extern PscalSdlCaller* gPscalSdlCaller;

void pscalSdlOnMain(struct VM_s* vm, void (*work)(void*), void* arg);
/* What runtimeError would print, or a warning. False if this isn't the main thread at work for a program: the caller prints. */
bool pscalSdlKeep(bool failed, const char* format, va_list args);

typedef Value (*PscalSdlVmBuiltin)(struct VM_s* vm, int arg_count, Value* args);

typedef struct {
    PscalSdlVmBuiltin function;
    struct VM_s* vm;
    int arg_count;
    Value* args;
    Value result;
} PscalSdlDispatchContext;

static inline void pscalInvokeSdlBuiltin(void* context_ptr) {
    PscalSdlDispatchContext* context = (PscalSdlDispatchContext*)context_ptr;
    context->result = context->function(context->vm, context->arg_count, context->args);
}

static inline Value pscalRunSdlBuiltinOnMainQueue(PscalSdlVmBuiltin function,
                                                  struct VM_s* vm,
                                                  int arg_count,
                                                  Value* args) {
    PscalSdlDispatchContext context = {
        .function = function,
        .vm = vm,
        .arg_count = arg_count,
        .args = args,
    };
    memset(&context.result, 0, sizeof(context.result));
    pscalSdlOnMain(vm, pscalInvokeSdlBuiltin, &context);
    return context.result;
}

#define PSCAL_DEFINE_IOS_SDL_BUILTIN(name) \
    static Value name##Impl(struct VM_s* vm, int arg_count, Value* args); \
    Value name(struct VM_s* vm, int arg_count, Value* args) { \
        return pscalRunSdlBuiltinOnMainQueue(name##Impl, vm, arg_count, args); \
    } \
    static Value name##Impl(struct VM_s* vm, int arg_count, Value* args)

#else
#define PSCAL_DEFINE_IOS_SDL_BUILTIN(name) \
    Value name(struct VM_s* vm, int arg_count, Value* args)
#endif

#endif // PSCAL_SDL_IOS_DISPATCH_H
