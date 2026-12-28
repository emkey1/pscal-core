#ifndef PSCAL_HTTP_CALL_H
#define PSCAL_HTTP_CALL_H

#include <curl/curl.h>
#include "core/types.h"
#include "runtime/vproc/vproc.h"

struct VM_s;

/* One transfer for a program. It ends when the program, or the thread that asked, is to end: by
 * Ctrl-C, a kill, a cancel. The result is then CURLE_ABORTED_BY_CALLBACK. */
CURLcode pscalHttpPerform(struct VM_s *vm, CURL *easy);

/* The builtin `name` that does `body`. curl can't be left half way: its locks are for every
 * program in the app. So a kill waits until the body is through. */
#define PSCAL_CURL_BUILTIN(name, body)                              \
    Value name(struct VM_s *vm, int arg_count, Value *args) {       \
        int kills = vprocKillsWait();                               \
        Value result = body(vm, arg_count, args);                   \
        vprocKillsAct(kills);                                       \
        return result;                                              \
    }

#endif
