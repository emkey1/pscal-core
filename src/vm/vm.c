// vm.c is compiled twice over: the second pass (VM_INTERPRET_SECOND_PASS,
// from the include at the end of this file) compiles only the dispatch
// function again, as vmInterpretStep, which runs a single instruction for
// translated code (vm_native_spike.inc). The normal VM carries no test for it.
#ifndef VM_INTERPRET_SECOND_PASS
// src/vm/vm.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <stdbool.h> // For bool, true, false
#include <ctype.h>
#include <pthread.h>
#include <limits.h>
#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <sched.h>

#include "vm/vm.h"
#include "vm/step.h"
#include "compiler/bytecode.h"
#include "compiler/compiler.h"
#include "core/types.h"
#include "core/cache.h"
#include "core/obj_header.h" // VM 2.0 Phase 4a: pointer-width startup canary
#include "core/utils.h"    // For runtimeError, printValueToStream, makeNil, freeValue, Type helper macros
#include "core/wide_int.h"
#include "symbol/symbol.h" // For HashTable, createHashTable, hashTableLookup, hashTableInsert
#include "core/globals.h"
#include "common/frontend_kind.h"
#include "common/runtime_tty.h"
#include "backend_ast/audio.h"
#include "ast/ast.h"
#include "vm/string_sentinels.h"
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h> // For the operand stack's mmap/mprotect-backed growable storage (VM 2.0 Phase 3)
#include "backend_ast/builtin.h"
#include "backend_ast/runtime_signal_flags.h"
#include "vm/vm_fx_policy.h"
#ifdef SDL
#include "backend_ast/pscal_sdl_runtime.h"
#include "backend_ast/sdl_ios_dispatch.h"
#endif
#if defined(__APPLE__)
#include <dlfcn.h>
#endif

/* ---- Deep array equality ---------------------------------------------------
 * The EQUAL/NOT_EQUAL opcode used to reject two array operands outright
 * ("Operands not comparable"), which made `xs == ys` a runtime error in every
 * front end. Two arrays are equal when they have the same rank and bounds and
 * every element pair is equal under the same rules the scalar comparison
 * applies; nested arrays recurse. Return values: 1 equal, 0 not equal, -1 when
 * an element pair has no defined equality (the caller then reports exactly what
 * it would for those scalars on their own). */
int calculateArrayTotalSize(const Value* array_val);
typedef struct PscalEqMemo PscalEqMemo;
static int pscalValuesDeepEqualD(const Value *a, const Value *b, int depth, PscalEqMemo *memo);

/* ---- Aether record equality (D24) -------------------------------------------
 * Under Aether, `==` / `<>` on two records (and tuples, which are records)
 * compares them field by field, recursing into nested records and arrays; the
 * identity comparison is the `same(a, b)` builtin. Records are pointers to a
 * TYPE_RECORD value, so this replaces the pointer-identity compare for two
 * non-nil record pointers. The front end rejects `==` on a self-referential
 * record type (REC-001), but not one that reaches itself through a map, so the
 * graph compared here can share substructure and even be cyclic. Past a small
 * depth, every pair of records being compared is remembered and a pair met
 * again counts as equal: it is either already proven equal or still being
 * compared further up (a cycle, which is equal if nothing else differs). That
 * keeps the walk linear in the size of the graph -- without it a DAG whose
 * nodes are each reached twice took time exponential in its depth -- and lets
 * cycles compare instead of hitting the depth cap. Results on acyclic data are
 * unchanged, since any difference ends the whole comparison the moment it is
 * found. The depth cap remains a backstop that reports "no defined equality"
 * (-1). Other front ends keep pointer identity. */
#define PSCAL_DEEP_EQUAL_MAX_DEPTH 512
#define PSCAL_DEEP_EQUAL_MEMO_DEPTH 8

typedef struct {
    const void *a;
    const void *b;
} PscalEqPair;

struct PscalEqMemo {
    PscalEqPair *slots; /* open addressing; a == NULL marks an empty slot */
    size_t cap;         /* a power of two, or 0 before first use */
    size_t count;
};

static size_t pscalEqPairHash(const void *a, const void *b) {
    uint64_t h = (uint64_t)(uintptr_t)a * 0x9E3779B97F4A7C15ULL;
    h ^= (uint64_t)(uintptr_t)b * 0xC2B2AE3D27D4EB4FULL;
    h ^= h >> 29;
    return (size_t)h;
}

/* Records the record pair (a, b); true if it was already recorded. If the
 * table cannot grow the pair simply goes unrecorded (the walk is then only
 * slower, and a cycle falls back to the depth cap). */
static bool pscalEqMemoSeen(PscalEqMemo *m, const void *a, const void *b) {
    if (m->count + 1 > m->cap / 2) {
        size_t new_cap = m->cap ? m->cap * 2 : 64;
        PscalEqPair *grown = (PscalEqPair *)calloc(new_cap, sizeof(PscalEqPair));
        if (!grown) {
            return false;
        }
        for (size_t i = 0; i < m->cap; i++) {
            if (!m->slots[i].a) continue;
            size_t j = pscalEqPairHash(m->slots[i].a, m->slots[i].b) & (new_cap - 1);
            while (grown[j].a) j = (j + 1) & (new_cap - 1);
            grown[j] = m->slots[i];
        }
        free(m->slots);
        m->slots = grown;
        m->cap = new_cap;
    }
    size_t j = pscalEqPairHash(a, b) & (m->cap - 1);
    while (m->slots[j].a) {
        if (m->slots[j].a == a && m->slots[j].b == b) return true;
        j = (j + 1) & (m->cap - 1);
    }
    m->slots[j].a = a;
    m->slots[j].b = b;
    m->count++;
    return false;
}

static int pscalRecordFieldsDeepEqual(const FieldValue *fa, const FieldValue *fb, int depth,
                                      PscalEqMemo *memo) {
    if (depth > PSCAL_DEEP_EQUAL_MEMO_DEPTH && fa && fb && pscalEqMemoSeen(memo, fa, fb)) {
        return 1;
    }
    while (fa && fb) {
        /* Compiler-owned fields (the hidden __vtable) are not data. A record's
         * field names are filled in lazily: a fresh `new T()` carries none, and
         * the first method call names them. So one side's name decides, and a
         * named __vtable against an unnamed one is the same hidden slot: `a == b`
         * was false for two equal records once a method had run on one of them
         * (a model tester, 2026-12-01). The walk stays in lockstep, so the
         * slots still pair up by position. */
        bool hiddenA = fa->name && fa->name[0] == '_' && fa->name[1] == '_';
        bool hiddenB = fb->name && fb->name[0] == '_' && fb->name[1] == '_';
        if (!hiddenA && !hiddenB) {
            if (fa->name && fb->name && strcasecmp(fa->name, fb->name) != 0) return 0;
            const Value *va = fieldValueStorageConst(fa);
            const Value *vb = fieldValueStorageConst(fb);
            if (!va || !vb) {
                if (va != vb) return 0;
            } else {
                int r = pscalValuesDeepEqualD(va, vb, depth, memo);
                if (r != 1) return r;
            }
        }
        fa = fa->next;
        fb = fb->next;
    }
    return (fa == NULL && fb == NULL) ? 1 : 0;
}

/* Two record pointers under Aether: identical, both nil, or field-wise equal. */
static int pscalRecordPointersDeepEqualD(const Value *a, const Value *b, int depth, PscalEqMemo *memo) {
    Value *pa = AS_POINTER(*a);
    Value *pb = AS_POINTER(*b);
    if (pa == pb) return 1;
    if (!pa || !pb) return 0;
    if (depth > PSCAL_DEEP_EQUAL_MAX_DEPTH) return -1;
    if (VALUE_TYPE(*pa) == TYPE_RECORD && VALUE_TYPE(*pb) == TYPE_RECORD)
        return pscalRecordFieldsDeepEqual(AS_RECORD(*pa), AS_RECORD(*pb), depth + 1, memo);
    return 0;
}

static const char *pscalTextForCompare(const Value *v, char *buf /* >= 5 bytes */) {
    if (IS_STRING(*v)) {
        return AS_STRING(*v) ? AS_STRING(*v) : "";
    }
    if (VALUE_TYPE(*v) == TYPE_WIDECHAR) {
        encodeUtf8Codepoint((uint32_t)AS_CHAR(*v), buf);
        return buf;
    }
    buf[0] = (char)AS_CHAR(*v);
    buf[1] = '\0';
    return buf;
}

static bool pscalAetherListIsEmpty(const ArrayObj *a) {
    if (!a || a->dimensions <= 0) return true;
    if (!a->lower_bounds || !a->upper_bounds) return true;
    return a->upper_bounds[0] < a->lower_bounds[0];
}

static int pscalArraysDeepEqualD(const Value *a, const Value *b, int depth, PscalEqMemo *memo) {
    ArrayObj *pa = PSCAL_VALUE_PTR(*a, ArrayObj);
    ArrayObj *pb = PSCAL_VALUE_PTR(*b, ArrayObj);
    if (pa == pb) return 1;
    /* Aether: two empty lists are equal, however each became empty (W5-08). A
     * list that went through setlength (a slice, a call's copy) has other
     * bounds than `[]`. */
    if (frontendIsAether() && pscalAetherListIsEmpty(pa) && pscalAetherListIsEmpty(pb)) return 1;
    if (!pa || !pb) return 0;
    if (pa->dimensions != pb->dimensions) return 0;
    if (pa->dimensions > 0 && (!pa->lower_bounds || !pb->lower_bounds ||
                               !pa->upper_bounds || !pb->upper_bounds)) {
        return 0;
    }
    for (int d = 0; d < pa->dimensions; d++) {
        if (pa->lower_bounds[d] != pb->lower_bounds[d] ||
            pa->upper_bounds[d] != pb->upper_bounds[d]) {
            return 0;
        }
    }
    int total = calculateArrayTotalSize(a);
    if (total != calculateArrayTotalSize(b)) return 0;
    if (total <= 0) return 1;
    if (pa->is_packed && pb->is_packed) {
        if (!pa->raw || !pb->raw) return (pa->raw == pb->raw) ? 1 : 0;
        return memcmp(pa->raw, pb->raw, (size_t)total) == 0 ? 1 : 0;
    }
    if (pa->is_packed || pb->is_packed) {
        /* One packed byte buffer against one boxed buffer: compare as integers. */
        const ArrayObj *packed = pa->is_packed ? pa : pb;
        const ArrayObj *boxed = pa->is_packed ? pb : pa;
        if (!packed->raw || !boxed->elements) return 0;
        for (int i = 0; i < total; i++) {
            const Value *e = &boxed->elements[i];
            if (!IS_INTLIKE(*e) && !IS_CHAR(*e) && !IS_BOOLEAN(*e)) return -1;
            if ((long long)packed->raw[i] != asI64(*e)) return 0;
        }
        return 1;
    }
    if (!pa->elements || !pb->elements) return (pa->elements == pb->elements) ? 1 : 0;
    for (int i = 0; i < total; i++) {
        int r = pscalValuesDeepEqualD(&pa->elements[i], &pb->elements[i], depth + 1, memo);
        if (r != 1) return r;
    }
    return 1;
}

static int pscalArraysDeepEqual(const Value *a, const Value *b) {
    PscalEqMemo memo = {0};
    int r = pscalArraysDeepEqualD(a, b, 0, &memo);
    free(memo.slots);
    return r;
}

/* Aether maps (D68, D24): the same key set and equal values, order ignored;
 * values compare by the same structural rules (records field by field). */
static int pscalMapsDeepEqualD(const Value *a, const Value *b, int depth, PscalEqMemo *memo) {
    MapObj *ma = PSCAL_VALUE_PTR(*a, MapObj);
    MapObj *mb = PSCAL_VALUE_PTR(*b, MapObj);
    if (ma == mb) return 1;
    int na = ma ? ma->live_count : 0, nb = mb ? mb->live_count : 0;
    if (na != nb) return 0;
    if (na == 0) return 1;
    if (depth > PSCAL_DEEP_EQUAL_MAX_DEPTH) return -1;
    for (int i = 0; i < ma->entry_count; i++) {
        const MapEntry *e = &ma->entries[i];
        if (!e->live) continue;
        Value *other = pscalMapFind(mb, e->key, e->key_len);
        if (!other) return 0;
        int r = pscalValuesDeepEqualD(e->value, other, depth + 1, memo);
        if (r != 1) return r;
    }
    return 1;
}

static int pscalMapsDeepEqual(const Value *a, const Value *b) {
    PscalEqMemo memo = {0};
    int r = pscalMapsDeepEqualD(a, b, 0, &memo);
    free(memo.slots);
    return r;
}

static int pscalRecordPointersDeepEqual(const Value *a, const Value *b) {
    PscalEqMemo memo = {0};
    int r = pscalRecordPointersDeepEqualD(a, b, 0, &memo);
    free(memo.slots);
    return r;
}

static int pscalValuesDeepEqualD(const Value *a, const Value *b, int depth, PscalEqMemo *memo) {
    VarType ta = VALUE_TYPE(*a), tb = VALUE_TYPE(*b);
    if (depth > PSCAL_DEEP_EQUAL_MAX_DEPTH) return -1;
    if (ta == TYPE_ARRAY && tb == TYPE_ARRAY) return pscalArraysDeepEqualD(a, b, depth, memo);
    if (ta == TYPE_MAP && tb == TYPE_MAP) return pscalMapsDeepEqualD(a, b, depth, memo);
    if (ta == TYPE_NIL && tb == TYPE_NIL) return 1;
    if (ta == TYPE_NIL || tb == TYPE_NIL) {
        const Value *other = (ta == TYPE_NIL) ? b : a;
        if (VALUE_TYPE(*other) == TYPE_POINTER) return AS_POINTER(*other) == NULL ? 1 : 0;
        return 0;
    }
    if (IS_NUMERIC(*a) && IS_NUMERIC(*b)) {
        if (ta == TYPE_LONG_DOUBLE || tb == TYPE_LONG_DOUBLE) return asLd(*a) == asLd(*b) ? 1 : 0;
        if (isRealType(ta) || isRealType(tb)) return asDbl(*a) == asDbl(*b) ? 1 : 0;
        return asI64(*a) == asI64(*b) ? 1 : 0;
    }
    if (IS_BOOLEAN(*a) && IS_BOOLEAN(*b)) return AS_BOOLEAN(*a) == AS_BOOLEAN(*b) ? 1 : 0;
    if ((IS_STRING(*a) || IS_CHAR(*a)) && (IS_STRING(*b) || IS_CHAR(*b))) {
        char abuf[5] = {0}, bbuf[5] = {0};
        return strcmp(pscalTextForCompare(a, abuf), pscalTextForCompare(b, bbuf)) == 0 ? 1 : 0;
    }
    if (ta == TYPE_POINTER && tb == TYPE_POINTER) {
        if (frontendIsAether()) return pscalRecordPointersDeepEqualD(a, b, depth, memo);
        return AS_POINTER(*a) == AS_POINTER(*b) ? 1 : 0;
    }
    if (ta == TYPE_RECORD && tb == TYPE_RECORD && frontendIsAether())
        return pscalRecordFieldsDeepEqual(AS_RECORD(*a), AS_RECORD(*b), depth + 1, memo);
    if (ta == TYPE_MEMORYSTREAM && tb == TYPE_MEMORYSTREAM) return AS_MSTREAM(*a) == AS_MSTREAM(*b) ? 1 : 0;
    return -1;
}

#if defined(PSCAL_TARGET_IOS)
#include <os/log.h>
#endif
#include "runtime/vproc/vproc.h"

static bool vmHandleGlobalInterrupt(VM* vm);
static bool vmConsumeSuspendRequest(VM* vm);
static bool vmIsRootExecutor(const VM* vm);
static void vmConvertToDeclared(VM* vm, Value* v, VarType want);

static char* vmStringifyValueForConcat(const Value* value) {
    if (!value) {
        return strdup("");
    }

    FILE* stream = NULL;
    char* buffer = NULL;
    size_t size = 0;

#if defined(__APPLE__) || defined(_GNU_SOURCE) || defined(__linux__)
    stream = open_memstream(&buffer, &size);
#endif
    if (!stream) {
        return NULL;
    }

    printValueToStream(*value, stream);
    if (fclose(stream) != 0) {
        free(buffer);
        return NULL;
    }

    if (!buffer) {
        return strdup("");
    }
    return buffer;
}

#define VM_PROC_REGISTRY_CAPACITY 1024

static pthread_mutex_t gVmProcRegistryLock = PTHREAD_MUTEX_INITIALIZER;
// Not static: VM 2.0 Phase 4j's valueEnsureUnique() (core/utils.c) shares
// this same mutex -- see the extern declaration and comment in
// core/utils.h.
pthread_mutex_t value_cell_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Thread jobs running now, in every VM of the process. While there is one,
 * copyValueForStack copies a copy-on-write payload instead of sharing it.
 *
 * A share makes the next write to the cell clone: valueEnsureUnique gives the
 * cell new storage and leaves the old to the sharer. That check and the write
 * it guards are not one step, so a second thread that had passed the check
 * was still writing into the old storage -- its writes never reached the
 * cell, and the storage was freed under it when the sharer let go. Four
 * workers filling a global pixel array while the main loop passed it to
 * UpdateTexture did this (a segmentation fault in the interpreter on an
 * iPad). A cell that is never shared while threads run keeps its storage,
 * so there is nothing to clone. The copy is what a clone would have cost.
 *
 * A job cancelled outside its cleanup would leave this raised, which only
 * costs copies. */
static atomic_int gVmThreadJobsRunning = 0;

static void vmThreadJobRunEnded(void *unused) {
    (void)unused;
    atomic_fetch_sub(&gVmThreadJobsRunning, 1);
}

/* The types valueEnsureUnique clones on a write, less the map: an Aether map
 * shares through its own calls (pscalMapShareValue). A dynamic array stays a
 * reference: makeCopyOfValue shares it. */
static inline bool vmTypeClonesOnWrite(VarType t) {
    switch (t) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING:
        case TYPE_SET:
        case TYPE_RECORD:
        case TYPE_ENUM:
        case TYPE_ARRAY:
            return true;
        default:
            return false;
    }
}
static VM* gVmProcRegistry[VM_PROC_REGISTRY_CAPACITY];
static size_t gVmProcRegistryCount = 0;
// Every VM between initVM and freeVM, guarded by gVmProcRegistryLock. The
// registry above stops at VM_PROC_REGISTRY_CAPACITY (a diagnostic listing),
// while a pool can run up to PSCAL_VM_MAX_THREADS worker VMs, so its count
// cannot say whether any VM is still alive.
static size_t gVmLiveCount = 0;

static size_t vmCountTableSymbols(const HashTable* table) {
    if (!table) {
        return 0;
    }
    size_t count = 0;
    for (int i = 0; i < HASHTABLE_SIZE; ++i) {
        for (const Symbol* sym = table->buckets[i]; sym; sym = sym->next) {
            count++;
        }
    }
    return count;
}

static void vmProcRegister(VM* vm) {
    if (!vm) {
        return;
    }
    pthread_mutex_lock(&gVmProcRegistryLock);
    if (!vm->liveCounted) {
        vm->liveCounted = true;
        gVmLiveCount++;
    }
    for (size_t i = 0; i < gVmProcRegistryCount; ++i) {
        if (gVmProcRegistry[i] == vm) {
            pthread_mutex_unlock(&gVmProcRegistryLock);
            return;
        }
    }
    if (gVmProcRegistryCount < VM_PROC_REGISTRY_CAPACITY) {
        gVmProcRegistry[gVmProcRegistryCount++] = vm;
    }
    pthread_mutex_unlock(&gVmProcRegistryLock);
}

static void vmProcUnregister(VM* vm) {
    if (!vm) {
        return;
    }
    pthread_mutex_lock(&gVmProcRegistryLock);
    if (vm->liveCounted) {
        vm->liveCounted = false;
        if (gVmLiveCount > 0) {
            gVmLiveCount--;
        }
    }
    for (size_t i = 0; i < gVmProcRegistryCount; ++i) {
        if (gVmProcRegistry[i] == vm) {
            gVmProcRegistry[i] = gVmProcRegistry[gVmProcRegistryCount - 1];
            gVmProcRegistry[gVmProcRegistryCount - 1] = NULL;
            gVmProcRegistryCount--;
            break;
        }
    }
    pthread_mutex_unlock(&gVmProcRegistryLock);
}

static void vmProcFillSnapshot(const VM* vm, VMProcSnapshot* out) {
    if (!vm || !out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->vm_address = (uintptr_t)vm;
    out->thread_owner_address = (uintptr_t)(vm->threadOwner ? vm->threadOwner : vm);
    out->frontend_context_address = (uintptr_t)vm->frontendContext;
    out->chunk_address = (uintptr_t)vm->chunk;
    out->globals_address = (uintptr_t)vm->vmGlobalSymbols;
    out->const_globals_address = (uintptr_t)vm->vmConstGlobalSymbols;
    out->procedures_address = (uintptr_t)vm->procedureTable;
    out->mutex_owner_address = (uintptr_t)(vm->mutexOwner ? vm->mutexOwner : vm);
    out->thread_id = vm->threadId;
    out->thread_count = vm->threadCount;
    out->worker_count = vm->workerCount;
    out->available_workers = vm->availableWorkers;
    out->mutex_count = vm->mutexCount;
    out->frame_count = vm->frameCount;
    out->trace_head_instructions = vm->trace_head_instructions;
    out->trace_executed = vm->trace_executed;
    out->chunk_bytecode_count = vm->chunk ? vm->chunk->count : 0;
    out->stack_depth = (vm->stackTop > vm->stack) ? (size_t)(vm->stackTop - vm->stack) : 0;
    out->global_symbol_count = vmCountTableSymbols(vm->vmGlobalSymbols);
    out->const_symbol_count = vmCountTableSymbols(vm->vmConstGlobalSymbols);
    out->procedure_symbol_count = vmCountTableSymbols(vm->procedureTable);
    out->is_root_vm = (vm->threadOwner == NULL || vm->threadOwner == vm);
    out->has_job_queue = (vm->jobQueue != NULL);
    out->shell_indexing = vm->zeroBasedIndexing;
    out->exit_requested = vm->exit_requested;
    out->abort_requested = vm->abort_requested;
    out->suspend_unwind_requested = vm->suspend_unwind_requested;
}

#if defined(PSCAL_TARGET_IOS)
static uint64_t vmNowMonoNs(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
    return 0;
}

static bool vmIosDebugEnabled(void) {
    const char* env = getenv("PSCALI_VM_DEBUG");
    if (!env || env[0] == '\0' || strcmp(env, "0") == 0) {
        return false;
    }
    return true;
}

static bool vmIosMutexDebugEnabled(void) {
    const char* env = getenv("PSCALI_VM_MUTEX_DEBUG");
    if (!env || env[0] == '\0' || strcmp(env, "0") == 0) {
        return false;
    }
    return true;
}

static bool vmRuntimeSignalAppliesToCurrentVproc(VM* vm);

static bool vmRuntimeScopeFilterEnabled(void) {
    const char* env = getenv("PSCALI_VM_SCOPE_FILTER");
    if (!env || env[0] == '\0') {
        return false;
    }
    return strcmp(env, "0") != 0;
}

static void vmIosDebugLogf(const char* format, ...) {
    if (!vmIosDebugEnabled() || !format) {
        return;
    }
    char buf[512];
    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    size_t len = strlen(buf);
    if (len == 0) {
        return;
    }
    if (buf[len - 1] == '\n') {
        buf[len - 1] = '\0';
    }
#if defined(__APPLE__)
#if defined(PSCAL_TARGET_IOS)
    os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "%{public}s", buf);
#endif
    static void (*log_line)(const char *message) = NULL;
    static int log_line_checked = 0;
    static void (*debug_log)(const char *message) = NULL;
    static int debug_log_checked = 0;
    if (!log_line_checked) {
        log_line_checked = 1;
        log_line = (void (*)(const char *))dlsym(RTLD_DEFAULT, "PSCALRuntimeLogLine");
    }
    if (log_line) {
        log_line(buf);
    }
    if (!debug_log_checked) {
        debug_log_checked = 1;
        debug_log = (void (*)(const char *))dlsym(RTLD_DEFAULT, "pscalRuntimeDebugLog");
    }
    if (debug_log) {
        debug_log(buf);
    }
#endif
#if !defined(PSCAL_TARGET_IOS)
    fprintf(stderr, "%s\n", buf);
#endif
}

static bool vmRuntimeSignalAppliesCached(VM* vm, const char* tag) {
    if (!vmRuntimeScopeFilterEnabled()) {
        return true;
    }
    static _Thread_local uint64_t tlsLastScopeSampleNs = 0;
    static _Thread_local bool tlsLastScopeAllowed = true;
    static _Thread_local uint64_t tlsLastScopeLogNs = 0;

    uint64_t scope_start_ns = vmNowMonoNs();
    if (scope_start_ns == 0 ||
        tlsLastScopeSampleNs == 0 ||
        scope_start_ns - tlsLastScopeSampleNs >= 100000000ull) {
        tlsLastScopeAllowed = vmRuntimeSignalAppliesToCurrentVproc(vm);
        tlsLastScopeSampleNs = vmNowMonoNs();
        if (tlsLastScopeSampleNs == 0) {
            tlsLastScopeSampleNs = scope_start_ns;
        }
    }

    uint64_t scope_end_ns = vmNowMonoNs();
    if (scope_start_ns > 0 && scope_end_ns >= scope_start_ns) {
        uint64_t scope_elapsed_ns = scope_end_ns - scope_start_ns;
        if (scope_elapsed_ns >= 5000000ull &&
            (tlsLastScopeLogNs == 0 || scope_end_ns - tlsLastScopeLogNs >= 250000000ull)) {
            vmIosDebugLogf("[vm-int] scope-check slow tag=%s vm=%p elapsed_ms=%" PRIu64 " allow=%d",
                           tag ? tag : "?",
                           (void*)vm,
                           scope_elapsed_ns / 1000000ull,
                           tlsLastScopeAllowed ? 1 : 0);
            tlsLastScopeLogNs = scope_end_ns;
        }
    }
    return tlsLastScopeAllowed;
}

static bool vmRuntimeSignalAppliesToCurrentVproc(VM* vm) {
    int fg_pgid = -1;
    if (!vprocGetShellJobControlState(NULL, NULL, NULL, &fg_pgid)) {
        return true;
    }
    if (fg_pgid <= 0) {
        return true;
    }

    int pid = (int)vprocGetPidShim();
    if (pid <= 0) {
        pid = vprocGetShellSelfPid();
    }
    if (pid <= 0) {
        return true;
    }

    int pgid = vprocGetPgid(pid);
    if (pgid <= 0) {
        return true;
    }

    if (pgid == fg_pgid) {
        return true;
    }

    /* Always honor explicit VM-local abort/exit flags. */
    if (vm && (vm->abort_requested || vm->exit_requested)) {
        return true;
    }
    return false;
}

static bool vmShouldUseCooperativeSuspendForCurrentVproc(void) {
    if (vprocIsShellSelfThread()) {
        return true;
    }
    int pid = (int)vprocGetPidShim();
    int shell_pid = vprocGetShellSelfPid();
    if (pid <= 0) {
        pid = shell_pid;
    }
    if (pid <= 0) {
        return true;
    }
    if (shell_pid > 0 && pid == shell_pid) {
        return true;
    }
    return vprocGetStopUnsupported(pid);
}

static bool vmRequestHardSuspendCurrentVproc(void) {
    int pid = (int)vprocGetPidShim();
    int shell_pid = vprocGetShellSelfPid();
    if (pid <= 0) {
        pid = shell_pid;
    }
    int pgid = (pid > 0) ? vprocGetPgid(pid) : -1;

    if (vprocRequestControlSignal(SIGTSTP)) {
        return true;
    }
    if (pgid > 0 && vprocKillLive(-pgid, SIGTSTP) == 0) {
        return true;
    }
    if (pid > 0 && vprocKillLive(pid, SIGTSTP) == 0) {
        return true;
    }
    return false;
}
#endif

#if defined(__GNUC__) || defined(__clang__)
#define VM_USE_COMPUTED_GOTO 1
#else
#define VM_USE_COMPUTED_GOTO 0
#endif

// The opcode list is generated from compiler/opcodes.def (the single source
// of truth for the opcode page).  kOpcodeNames, the computed-goto dispatch
// table and its labels below all include that file.

static unsigned long long gVmOpcodeCounts[OPCODE_COUNT];
static bool gVmOpcodeProfileEnabled = false;
static FILE *gVmOpcodeProfileStream = NULL;
static pthread_once_t gVmOpcodeProfileOnce = PTHREAD_ONCE_INIT;
static bool gVmOpcodeProfileHeaderPrinted = false;
static bool gVmOpcodeProfileStreamOwned = false;
static bool gVmBuiltinProfileEnabled = false;
static unsigned long long gVmBuiltinCallCounts[UINT16_MAX + 1];
typedef struct {
    char *name;
    unsigned long long count;
} VmShellBuiltinProfileEntry;

static VmShellBuiltinProfileEntry *gVmShellBuiltinProfiles = NULL;
static size_t gVmShellBuiltinProfileCount = 0;
static size_t gVmShellBuiltinProfileCapacity = 0;

static void vmOpcodeProfileInitOnce(void);
static void vmOpcodeProfileRecord(uint8_t opcode);
static void vmOpcodeProfileAtExit(void);

static PSCAL_THREAD_LOCAL bool s_vmVerboseErrors = false;

static const char *const kOpcodeNames[OPCODE_COUNT] = {
#define OP(name, value, operands, stack_in, stack_out) [value] = #name,
#include "compiler/opcodes.def"

#undef OP
};

static void vmOpcodeProfileInitOnce(void) {
    const char *spec = getenv("EXSH_PROFILE_OPCODES");
    if (!spec || *spec == '\0') {
        gVmOpcodeProfileEnabled = false;
        gVmBuiltinProfileEnabled = false;
        return;
    }

    gVmOpcodeProfileEnabled = true;
    gVmBuiltinProfileEnabled = true;
    if (strcmp(spec, "stderr") == 0 || strcmp(spec, "2") == 0 || strcmp(spec, "true") == 0) {
        gVmOpcodeProfileStream = stderr;
    } else if (strcmp(spec, "stdout") == 0) {
        gVmOpcodeProfileStream = stdout;
    } else if (strcmp(spec, "1") == 0) {
        gVmOpcodeProfileStream = stderr;
    } else {
        FILE *fp = fopen(spec, "a");
        if (fp) {
#if defined(PSCAL_TARGET_IOS)
            vprocStreamForget(fp);
#endif
            gVmOpcodeProfileStream = fp;
            gVmOpcodeProfileStreamOwned = true;
            atexit(vmOpcodeProfileAtExit);
        } else {
            gVmOpcodeProfileStream = stderr;
        }
    }

    if (!gVmOpcodeProfileStream) {
        gVmOpcodeProfileStream = stderr;
    }
}

static void vmOpcodeProfileAtExit(void) {
    if (gVmOpcodeProfileStreamOwned && gVmOpcodeProfileStream &&
        gVmOpcodeProfileStream != stdout && gVmOpcodeProfileStream != stderr) {
        fclose(gVmOpcodeProfileStream);
        gVmOpcodeProfileStream = NULL;
        gVmOpcodeProfileStreamOwned = false;
    }
}

static void vmFreeShellBuiltinProfiles(void) {
    for (size_t i = 0; i < gVmShellBuiltinProfileCount; ++i) {
        free(gVmShellBuiltinProfiles[i].name);
        gVmShellBuiltinProfiles[i].name = NULL;
        gVmShellBuiltinProfiles[i].count = 0;
    }
    free(gVmShellBuiltinProfiles);
    gVmShellBuiltinProfiles = NULL;
    gVmShellBuiltinProfileCount = 0;
    gVmShellBuiltinProfileCapacity = 0;
}

static void vmOpcodeProfileRecord(uint8_t opcode) {
    if (!gVmOpcodeProfileEnabled || opcode >= OPCODE_COUNT) {
        return;
    }
    gVmOpcodeCounts[opcode]++;
}

void vmOpcodeProfileDump(void) {
    if (!vmOpcodeProfileIsEnabled() || !gVmOpcodeProfileStream) {
        return;
    }

    uint64_t total = 0;
    for (size_t i = 0; i < OPCODE_COUNT; ++i) {
        total += gVmOpcodeCounts[i];
    }
    if (total == 0) {
        return;
    }

    FILE *out = gVmOpcodeProfileStream;
    if (!gVmOpcodeProfileHeaderPrinted) {
        fprintf(out, "== exsh opcode profile ==\n");
        gVmOpcodeProfileHeaderPrinted = true;
    }
    for (size_t i = 0; i < OPCODE_COUNT; ++i) {
        if (gVmOpcodeCounts[i] == 0) {
            continue;
        }
        fprintf(out, "%-24s %" PRIu64 "\n", kOpcodeNames[i], (uint64_t)gVmOpcodeCounts[i]);
    }
    fprintf(out, "%-24s %" PRIu64 "\n\n", "TOTAL", total);
    fflush(out);
    memset(gVmOpcodeCounts, 0, sizeof(gVmOpcodeCounts));

    if (gVmBuiltinProfileEnabled) {
        bool printed_header = false;
        for (size_t i = 0; i < sizeof(gVmBuiltinCallCounts) / sizeof(gVmBuiltinCallCounts[0]); ++i) {
            uint64_t count = gVmBuiltinCallCounts[i];
            if (count == 0) {
                continue;
            }
            if (!printed_header) {
                fprintf(out, "== exsh builtin profile ==\n");
                printed_header = true;
            }
            const char *name = getVmBuiltinNameById((int)i);
            if (!name || !*name) {
                fprintf(out, "builtin#%zu           %" PRIu64 "\n", i, count);
            } else {
                fprintf(out, "%-24s %" PRIu64 "\n", name, count);
            }
        }
        if (printed_header) {
            fprintf(out, "\n");
            fflush(out);
        }
        memset(gVmBuiltinCallCounts, 0, sizeof(gVmBuiltinCallCounts));

        if (gVmShellBuiltinProfileCount > 0) {
            fprintf(out, "== exsh shell builtin profile ==\n");
            for (size_t i = 0; i < gVmShellBuiltinProfileCount; ++i) {
                VmShellBuiltinProfileEntry *entry = &gVmShellBuiltinProfiles[i];
                if (!entry->name) {
                    continue;
                }
                fprintf(out, "%-24s %" PRIu64 "\n", entry->name, (uint64_t)entry->count);
                entry->count = 0;
            }
            fprintf(out, "\n");
            fflush(out);
        }
    }
}

void vmSetVerboseErrors(bool enabled) {
    s_vmVerboseErrors = enabled;
}

static bool isDumpForced(void) {
    const char* wish = getenv("PSCAL_VM_DUMP");
    return wish && *wish && strcmp(wish, "0") != 0;
}

bool vmDumpsStateOnError(void) { return s_vmVerboseErrors || isDumpForced(); }

// --- VM Helper Functions ---
static void resetStack(VM* vm) {
    vm->stackTop = vm->stack;
}

// --- VM 2.0 Phase 3: growable, never-relocated stack storage ---
//
// Effective ceilings are read once per process (consistent with the
// PSCAL_VM_SKIP_VERIFY convention from the Phase 1e verifier) so the runtime
// and the load-time verifier (bytecode_verify.c) always agree on the same
// bound rather than drifting if only one of them were made configurable.
size_t pscalVmStackCeilingValues(void) {
    static size_t cached = 0;
    if (cached == 0) {
        size_t v = (size_t)VM_STACK_MAX;
        const char* env = getenv("PSCAL_VM_MAX_STACK_VALUES");
        if (env && *env) {
            char* end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end && *end == '\0' && parsed > 0) v = (size_t)parsed;
        }
        cached = v;
    }
    return cached;
}

size_t pscalVmCallFrameCeiling(void) {
    static size_t cached = 0;
    if (cached == 0) {
        size_t v = (size_t)VM_CALL_STACK_MAX;
        const char* env = getenv("PSCAL_VM_MAX_CALL_FRAMES");
        if (env && *env) {
            char* end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end && *end == '\0' && parsed > 0) v = (size_t)parsed;
        }
        cached = v;
    }
    return cached;
}

static size_t vmPageRoundUp(size_t nbytes) {
    static size_t page_size = 0;
    if (page_size == 0) {
        long ps = sysconf(_SC_PAGESIZE);
        page_size = (ps > 0) ? (size_t)ps : 4096;
    }
    return ((nbytes + page_size - 1) / page_size) * page_size;
}

// Reserve the operand stack's full virtual address range up front
// (PROT_NONE — costs address space, not physical memory) and commit only a
// small initial prefix (PROT_READ|PROT_WRITE). `vm->stack` is fixed for the
// life of the VM: GET_LOCAL_ADDRESS/GET_GSLOT_ADDRESS and VAR-parameter
// passing push real `Value*` pointers into this region (see manual ch1 §1.2
// and CallFrame.slots), so the base address must never move or be freed
// until freeVM(). Returns false on allocation failure (fatal in initVM()).
static bool vmAllocStackStorage(VM* vm) {
    size_t ceiling = pscalVmStackCeilingValues();
    size_t initial = VM_STACK_INITIAL_VALUES;
    if (initial > ceiling) initial = ceiling;

    size_t reserve_bytes = vmPageRoundUp(ceiling * sizeof(Value));
    void* mapped = mmap(NULL, reserve_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) {
        return false;
    }

    size_t commit_bytes = vmPageRoundUp(initial * sizeof(Value));
    if (commit_bytes > reserve_bytes) commit_bytes = reserve_bytes;
    if (commit_bytes > 0 && mprotect(mapped, commit_bytes, PROT_READ | PROT_WRITE) != 0) {
        munmap(mapped, reserve_bytes);
        return false;
    }

    vm->stack = (Value*)mapped;
    vm->stackTop = vm->stack;
    vm->stackMappedBytes = reserve_bytes;
    vm->stackReservedValues = reserve_bytes / sizeof(Value);
    vm->stackCommittedValues = commit_bytes / sizeof(Value);
    return true;
}

static void vmFreeStackStorage(VM* vm) {
    if (vm->stack) {
        munmap(vm->stack, vm->stackMappedBytes);
    }
    vm->stack = NULL;
    vm->stackTop = NULL;
    vm->stackMappedBytes = 0;
    vm->stackReservedValues = 0;
    vm->stackCommittedValues = 0;
}

// Extend the accessible prefix in place (mprotect only — never mmap/munmap
// the base) so `neededValues` Values are usable. Doubles the committed
// region each time to keep amortized growth cost low. Returns false only
// when `neededValues` exceeds the hard ceiling (stackReservedValues) or the
// mprotect() call itself fails — both are reported as a clean stack-overflow
// runtime error by the caller, never a crash.
static bool vmGrowStackStorage(VM* vm, size_t neededValues) {
    if (neededValues <= vm->stackCommittedValues) return true;
    if (neededValues > vm->stackReservedValues) return false;

    size_t newCommitted = vm->stackCommittedValues * 2;
    if (newCommitted < neededValues) newCommitted = neededValues;
    if (newCommitted > vm->stackReservedValues) newCommitted = vm->stackReservedValues;

    size_t oldCommitBytes = vmPageRoundUp(vm->stackCommittedValues * sizeof(Value));
    size_t newCommitBytes = vmPageRoundUp(newCommitted * sizeof(Value));
    if (newCommitBytes > oldCommitBytes) {
        if (mprotect((char*)vm->stack + oldCommitBytes, newCommitBytes - oldCommitBytes,
                     PROT_READ | PROT_WRITE) != 0) {
            return false;
        }
    }
    vm->stackCommittedValues = newCommitted;
    return true;
}

// Grow frames[] via ordinary realloc (see vm.h: no long-lived CallFrame*
// escapes, so relocation on growth is safe). Returns false only when
// frameCount has reached the hard ceiling or the realloc itself fails.
static bool vmGrowFrames(VM* vm) {
    size_t ceiling = pscalVmCallFrameCeiling();
    if ((size_t)vm->frameCount >= ceiling) return false;

    size_t newCap = vm->frameCapacity ? vm->frameCapacity * 2 : VM_CALL_FRAME_INITIAL_CAPACITY;
    if (newCap > ceiling) newCap = ceiling;
    if (newCap <= vm->frameCapacity) return false;

    CallFrame* newFrames = (CallFrame*)realloc(vm->frames, newCap * sizeof(CallFrame));
    if (!newFrames) return false;

    memset(newFrames + vm->frameCapacity, 0, (newCap - vm->frameCapacity) * sizeof(CallFrame));
    vm->frames = newFrames;
    vm->frameCapacity = newCap;
    return true;
}

static inline bool vmEnsureFrameCapacity(VM* vm) {
    if ((size_t)vm->frameCount < vm->frameCapacity) return true;
    return vmGrowFrames(vm);
}

// Resolve a value to its underlying record by chasing pointer chains.
// Returns NULL if a nil pointer is encountered.  If the original value is
// neither a pointer nor a record, *invalid_type is set to true.
static inline void push(VM* vm, Value value);
static Value copyValueForStack(const Value* src);

// --- dispose() quarantine (see vmDisposeValueCell in vm.h) ---
// dispose(p) can only nil the copies of p that vmNullifyAliases finds
// (globals and stack slots); one stored in a record field, an array element
// or another heap cell keeps the old address. Keeping the disposed cell as a
// tombstone makes a later p^ through such a copy a clean runtime error. The
// quarantine is bounded: once VM_DISPOSE_QUARANTINE newer cells have been
// disposed, the oldest tombstone is freed for real.
#define VM_DISPOSED_CELL_BITS 0xD15D05EDD15D05EDull
#define VM_DISPOSE_QUARANTINE 4096
static Value* s_disposeQuarantine[VM_DISPOSE_QUARANTINE];
static size_t s_disposeQuarantineNext = 0;
static pthread_mutex_t s_disposeQuarantineMutex = PTHREAD_MUTEX_INITIALIZER;

bool vmValueIsDisposed(const Value* cell) {
    return cell && cell->type == TYPE_VOID && cell->bits == VM_DISPOSED_CELL_BITS;
}

/* Pascal's Pointer(i): a pointer that carries an integer, as a program passes
 * one to a thread. Its address is a cell of its own, one per distinct number
 * (so equal numbers compare equal), that reads as disposed everywhere: every
 * use of the pointer as an address stops with an error, never touches memory.
 * The cells live as long as the process. */
typedef struct {
    Value cell;                 /* first: its address is the pointer */
    unsigned long long number;
} VmIntegerAddress;

#define VM_INTEGER_ADDRESS_BLOCK 256
typedef struct VmIntegerAddressBlock {
    struct VmIntegerAddressBlock* next;
    size_t used;
    VmIntegerAddress items[VM_INTEGER_ADDRESS_BLOCK];
} VmIntegerAddressBlock;

static pthread_mutex_t s_integerAddressMutex = PTHREAD_MUTEX_INITIALIZER;
static VmIntegerAddressBlock* s_integerAddressBlocks = NULL;
static VmIntegerAddress** s_integerAddressTable = NULL; /* open addressing by number */
static size_t s_integerAddressCapacity = 0;
static size_t s_integerAddressCount = 0;

static size_t vmIntegerAddressSlot(VmIntegerAddress** table, size_t capacity, unsigned long long number) {
    size_t at = (size_t)((number * 0x9E3779B97F4A7C15ull) >> 20) & (capacity - 1);
    while (table[at] && table[at]->number != number) {
        at = (at + 1) & (capacity - 1);
    }
    return at;
}

/* The address for `number`, NULL for 0 (nil), or NULL when out of memory. */
Value* vmIntegerAddress(unsigned long long number) {
    if (number == 0) return NULL;
    Value* result = NULL;
    pthread_mutex_lock(&s_integerAddressMutex);
    if ((s_integerAddressCount + 1) * 2 > s_integerAddressCapacity) {
        size_t capacity = s_integerAddressCapacity ? s_integerAddressCapacity * 2 : 64;
        VmIntegerAddress** table = (VmIntegerAddress**)calloc(capacity, sizeof(*table));
        if (!table) goto done;
        for (size_t i = 0; i < s_integerAddressCapacity; i++) {
            VmIntegerAddress* item = s_integerAddressTable[i];
            if (item) table[vmIntegerAddressSlot(table, capacity, item->number)] = item;
        }
        free(s_integerAddressTable);
        s_integerAddressTable = table;
        s_integerAddressCapacity = capacity;
    }
    size_t at = vmIntegerAddressSlot(s_integerAddressTable, s_integerAddressCapacity, number);
    if (!s_integerAddressTable[at]) {
        VmIntegerAddressBlock* block = s_integerAddressBlocks;
        if (!block || block->used == VM_INTEGER_ADDRESS_BLOCK) {
            block = (VmIntegerAddressBlock*)calloc(1, sizeof(*block));
            if (!block) goto done;
            block->next = s_integerAddressBlocks;
            s_integerAddressBlocks = block;
        }
        VmIntegerAddress* item = &block->items[block->used++];
        item->cell.type = TYPE_VOID;
        item->cell.bits = VM_DISPOSED_CELL_BITS;
        item->number = number;
        s_integerAddressTable[at] = item;
        s_integerAddressCount++;
    }
    result = &s_integerAddressTable[at]->cell;
done:
    pthread_mutex_unlock(&s_integerAddressMutex);
    return result;
}

/* Whether `address` came from vmIntegerAddress, and the number it carries. */
bool vmAddressIsInteger(const void* address, unsigned long long* out_number) {
    if (!address) return false;
    bool found = false;
    pthread_mutex_lock(&s_integerAddressMutex);
    for (VmIntegerAddressBlock* b = s_integerAddressBlocks; b && !found; b = b->next) {
        uintptr_t at = (uintptr_t)address, first = (uintptr_t)b->items;
        if (at >= first && at < first + b->used * sizeof(VmIntegerAddress) &&
            (at - first) % sizeof(VmIntegerAddress) == 0) {
            if (out_number) *out_number = ((const VmIntegerAddress*)address)->number;
            found = true;
        }
    }
    pthread_mutex_unlock(&s_integerAddressMutex);
    return found;
}

static const char* vmBadAddressReason(const void* address) {
    return vmAddressIsInteger(address, NULL) ? "it was made from an integer, Pointer(n), and has no target"
                                             : "its target was disposed";
}

void vmDisposeValueCell(Value* cell) {
    if (!cell) {
        return;
    }
    freeValue(cell);
    cell->type = TYPE_VOID;
    cell->bits = VM_DISPOSED_CELL_BITS;
    pthread_mutex_lock(&s_disposeQuarantineMutex);
    Value* evicted = s_disposeQuarantine[s_disposeQuarantineNext];
    s_disposeQuarantine[s_disposeQuarantineNext] = cell;
    s_disposeQuarantineNext = (s_disposeQuarantineNext + 1) % VM_DISPOSE_QUARANTINE;
    pthread_mutex_unlock(&s_disposeQuarantineMutex);
    free(evicted);
}

// Longest pointer-to-pointer chain resolveRecord follows; anything longer is
// a cycle (q := @q).
#define VM_MAX_POINTER_CHAIN 64

// Stops at a disposed cell (vmValueIsDisposed) or, for a cyclic chain, at the
// pointer where the hop limit ran out; callers see a non-record either way.
static Value* resolveRecord(Value* base, bool* invalid_type) {
    if (invalid_type) *invalid_type = false;
    if (VALUE_TYPE(*base) != TYPE_POINTER && VALUE_TYPE(*base) != TYPE_RECORD) {
        if (invalid_type) *invalid_type = true;
        return NULL;
    }
    Value* current = base;
    int hops = 0;
    while (current && VALUE_TYPE(*current) == TYPE_POINTER && hops++ < VM_MAX_POINTER_CHAIN) {
        current = AS_POINTER(*current);
    }
    return current;
}

// The error for a field access whose base resolved (resolveRecord) to
// something other than a record.
static void vmReportFieldBaseNotRecord(VM* vm, const Value* resolved) {
    if (vmValueIsDisposed(resolved)) {
        runtimeError(vm, "VM Error: Cannot access field through a dangling pointer (%s).", vmBadAddressReason(resolved));
    } else if (VALUE_TYPE(*resolved) == TYPE_POINTER) {
        runtimeError(vm, "VM Error: Cannot access field: the pointer chain is cyclic.");
    } else {
        runtimeError(vm, "VM Error: Internal - expected to resolve to a record for field access.");
    }
}

static Value* resolveRecordForField(VM* vm, Value* base_val_ptr) {
    bool invalid_type = false;
    Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
    if (invalid_type) {
        runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
        return NULL;
    }
    if (record_struct_ptr == NULL) {
        runtimeError(vm, "VM Error: Cannot access field on a nil pointer.");
        return NULL;
    }
    if (VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
        vmReportFieldBaseNotRecord(vm, record_struct_ptr);
        return NULL;
    }
    return record_struct_ptr;
}

// The length vmResolveStringIndex is given for raw_index: the string is
// measured only as far as the index needs when it holds that many
// characters (the bounds check then passes, as with the whole length), and
// to its end otherwise or for s[0]. A loop over s[i] measured the whole
// string on every access.
static inline size_t vmStringLenForIndex(VM* vm, const char* str, long long raw_index) {
    bool zero_based = vm ? vm->zeroBasedIndexing : frontendIsZeroBasedStrings();
    long long need = zero_based ? raw_index + 1 : raw_index;
    if (need >= 1 && need <= INT_MAX) {
        size_t n = strnlen(str, (size_t)need);
        if (n == (size_t)need) return n;
    }
    return strlen(str);
}

/* The size of a Pascal string's buffer as a ShortString sees it: N for a
 * string[N], 255 for a plain string, which is a ShortString unless {$H+}
 * makes it an AnsiString (then an index past the length is a bug fpc
 * does not catch either, and {$R+} catches: vmTakeStrictStringIndex).
 * 0 when the string is not one Pascal indexes so. */
static int vmPascalShortCapacity(const Value* sv) {
    if (!frontendIsPascal() || !sv || VALUE_TYPE(*sv) != TYPE_STRING) return 0;
    const StringObj* so = PSCAL_VALUE_PTR(*sv, StringObj);
    int cap = (so && so->max_length > 0) ? so->max_length : 255;
    return cap > 255 ? 0 : cap;
}

/* {$R+} under {$H+} asked (__pas_ansi_index) that the string index about
 * to be used be checked as an AnsiString's, 1..Length. One index takes it. */
static inline bool vmTakeStrictStringIndex(VM* vm) {
    if (!vm || !vm->pas_strict_string_index) return false;
    vm->pas_strict_string_index = false;
    return true;
}

/* Reading s[i] of a Pascal ShortString past its length but inside its
 * capacity reads the string's own buffer, as in Free Pascal: a character
 * cut off by s[0] := Chr(n) or written there (kept in short_tail), else #0,
 * the byte a string never written that far holds. `while s[1] = ',' do` on
 * an empty string is such a read. False when i is not such a position. */
static bool vmShortStringByteAt(const Value* sv, long long raw_index, char* out, bool strict) {
    int cap = vmPascalShortCapacity(sv);
    if (strict || cap <= 0 || raw_index < 1 || raw_index > cap) return false;
    const StringObj* so = PSCAL_VALUE_PTR(*sv, StringObj);
    const char* cur = (so && so->buffer) ? so->buffer : "";
    size_t len = strlen(cur);
    if ((size_t)raw_index <= len) return false;
    size_t past = (size_t)raw_index - len - 1;
    *out = (so && past < so->short_tail_len) ? so->short_tail[past] : '\0';
    return true;
}

/* s[i] := c past a ShortString's length, inside its capacity: the character
 * goes into the buffer and the length stays, as in Free Pascal; a later
 * s[0] := Chr(n) takes it in. */
static bool vmStoreShortStringPastLength(VM* vm, Value* sv, size_t raw_index, const Value* cv) {
    char c;
    if (VALUE_TYPE(*cv) == TYPE_CHAR) c = (char)AS_CHAR(*cv);
    else if (isPascalStringType(VALUE_TYPE(*cv)) && AS_STRING(*cv) && strlen(AS_STRING(*cv)) == 1) c = AS_STRING(*cv)[0];
    else { runtimeError(vm, "VM Error: Type mismatch for character assignment."); return false; }
    if (c == '\0') {
        runtimeError(vm, "Runtime Error: a string cannot hold #0 (s[%zu] := #0).", raw_index);
        return false;
    }
    vmOwnCellForWrite(vm, sv);
    pscalStringEnsureObj(sv);
    StringObj* so = PSCAL_VALUE_PTR(*sv, StringObj);
    size_t len = so->buffer ? strlen(so->buffer) : 0;
    if (raw_index <= len) { so->buffer[raw_index - 1] = c; return true; }
    size_t past = raw_index - len - 1;
    if (past >= so->short_tail_len) {
        char* tail = realloc(so->short_tail, past + 1);
        if (!tail) { runtimeError(vm, "Runtime Error: out of memory."); return false; }
        memset(tail + so->short_tail_len, 0, past + 1 - so->short_tail_len);
        so->short_tail = tail;
        so->short_tail_len = past + 1;
    }
    so->short_tail[past] = c;
    return true;
}

static bool vmResolveStringIndex(VM* vm, long long raw_index, size_t len, size_t* out_offset,
                                 bool allow_length_query, bool* out_length_query);

// The byte a STRING_CHAR_PTR_SENTINEL pointer names. One made by
// makeStringCharPointer re-indexes its pinned StringObj's current buffer, with
// a bounds check: the string may have been reassigned (the pin keeps the old
// one alive) or shortened in place since the address was taken. A raw one
// made elsewhere uses its address. Reports and returns NULL when there is no
// such character any more.
/* A PChar's character position in its string. Stored unsigned, it may be
 * before the first character (Dec(p) from the start), so read it signed. */
static inline long long vmPCharPosition(const PointerObj* po) {
    return (long long)(ptrdiff_t)po->string_index;
}
static char* vmStringCharTargetFor(VM* vm, const Value* pointer, const char* null_message, bool for_read);
static char* vmStringCharTarget(VM* vm, const Value* pointer, const char* null_message) {
    return vmStringCharTargetFor(vm, pointer, null_message, false);
}
/* For a read, the string's terminating #0 is a character too: a PChar
 * walked to the end of a string (while p^ <> #0 do Inc(p)) reads it. */
static char* vmStringCharTargetFor(VM* vm, const Value* pointer, const char* null_message, bool for_read) {
    PointerObj* po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    if (!po || !po->retained_string) {
        char* addr = po ? (char*)po->address : NULL;
        if (!addr) {
            runtimeError(vm, "%s", null_message);
        }
        return addr;
    }
    char* buf = po->retained_string->buffer;
    /* A PChar may be stepped before or past its string, as in Free Pascal;
     * only a character it reads or writes must be there. memchr finds a
     * terminator at or before the position iff the string is too short to
     * hold that character. */
    long long pos = vmPCharPosition(po);
    if (!buf || pos < 0 || memchr(buf, '\0', (size_t)pos + (for_read ? 0 : 1)) != NULL) {
        long long len = buf ? (long long)strlen(buf) : 0;
        if (pos < 0) {
            runtimeError(vm, "Runtime Error: PChar position %lld is before the start of its string.", pos);
        } else if (!for_read && pos == len) {
            runtimeError(vm, "Runtime Error: a PChar cannot write the #0 after its string's last character (position %lld).", pos);
        } else {
            runtimeError(vm, "Runtime Error: String index out of range: position %lld is past the end of the string (%lld characters); "
                             "the string was shortened after the character was addressed, or the pointer was moved past its end.",
                         pos, len);
        }
        return NULL;
    }
    return buf + pos;
}

static int vmViewWidth(VarType t);
static int vmPointerStepWidth(const Value* p);
static AST* vmResolveTypeAlias(AST* type_node);
/* A PChar into a string's bytes, moved `delta` characters along (Inc(p),
 * p[i]): the same string, still pinned, at a checked position. Positions run
 * from the first character to the terminating #0. A pointer cast to a wider
 * type over the bytes (PWord(@s[i])) moves that many bytes a step, and stays
 * such a pointer. */
static bool vmStringCharPointerStep(VM* vm, const Value* pointer, long long delta, Value* out) {
    PointerObj* po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    if (!po || !po->retained_string || po->string_index_is_codepoint) {
        runtimeError(vm, "Runtime Error: this character pointer cannot be moved: it does not point into a string's bytes.");
        return false;
    }
    uint8_t view = po->view_type;
    delta *= vmPointerStepWidth(pointer);
    const char* buf = po->retained_string->buffer;
    long long len = buf ? (long long)strlen(buf) : 0;
    long long pos = vmPCharPosition(po) + delta;
    /* Free Pascal lets a PChar move anywhere; reading or writing through it
     * is checked (vmStringCharTargetFor). Far outside is surely a bug. */
    if (pos < -len - 1 || pos > 2 * len + 1) {
        runtimeError(vm, "Runtime Error: PChar position %lld is far outside its string (%lld characters and the #0 after them).",
                     pos, len);
        return false;
    }
    *out = makeStringObjCharPointer(po->retained_string, (size_t)(ptrdiff_t)pos);
    PointerObj* opo = PSCAL_VALUE_PTR(*out, PointerObj);
    if (opo) opo->view_type = view;
    return true;
}

static long long vmArrayElementTotal(const ArrayObj* a);
static long long vmArraySlotTotal(const ArrayObj* a);
/* A pointer to a byte of an array kept packed (a byte array's element, or a
 * view of one): its target is raw storage, never read as a Value. */
static bool vmPointerToRawByte(const Value* v) {
    if (!v || VALUE_TYPE(*v) != TYPE_POINTER) return false;
    if (PTR_BASE_TYPE_NODE(*v) == BYTE_ARRAY_PTR_SENTINEL) return true;
    PointerObj* po = PSCAL_VALUE_PTR(*v, PointerObj);
    ArrayObj* a = po ? po->retained_array : NULL;
    if (!a || !a->is_packed || !a->raw || !po->address || !a->lower_bounds || !a->upper_bounds) return false;
    const uint8_t* at = (const uint8_t*)po->address;
    return at >= a->raw && at <= a->raw + vmArraySlotTotal(a);
}
static bool vmIsStringBytePointer(const Value* v) {
    if (!v || VALUE_TYPE(*v) != TYPE_POINTER || PTR_BASE_TYPE_NODE(*v) != STRING_CHAR_PTR_SENTINEL) return false;
    PointerObj* po = PSCAL_VALUE_PTR(*v, PointerObj);
    return po && po->retained_string && !po->string_index_is_codepoint;
}


/* ---- typed pointers over bytes ----
 * Free Pascal reads and writes a PWord(@s[i])^ or PUInt64(@buf[k])^ as that
 * many bytes, little-endian. PSCAL keeps bytes only in a string's characters
 * and in packed byte arrays, so a view works over those; a view of anything
 * else is an error when it is read or written, never a wrong value. */
static int vmViewWidth(VarType t) {
    switch (t) {
        case TYPE_BYTE: case TYPE_UINT8: case TYPE_INT8: case TYPE_BOOLEAN: case TYPE_CHAR:
            return 1;
        case TYPE_WORD: case TYPE_UINT16: case TYPE_INT16:
            return 2;
        case TYPE_INT32: case TYPE_UINT32: case TYPE_FLOAT:
            return 4;
        case TYPE_INT64: case TYPE_UINT64: case TYPE_DOUBLE:
            return 8;
        default:
            return 0;
    }
}

/* The fixed-size type a pointer variable's declared target names (^Word,
 * PLongWord's longword), or TYPE_UNKNOWN for a record, string, array... */
static VarType vmDeclaredViewType(AST* base) {
    AST* t = vmResolveTypeAlias(base);
    if (t && (t->type == AST_RECORD_TYPE || t->type == AST_ARRAY_TYPE || t->type == AST_POINTER_TYPE)) return TYPE_UNKNOWN;
    if (t && vmViewWidth(t->var_type) > 0) return t->var_type;
    AST* named = t ? t : base;
    if (named && named->token && named->token->value) {
        VarType vt = lookupBuiltinPascalTypeName(named->token->value);
        if (vmViewWidth(vt) > 0) return vt;
    }
    return TYPE_UNKNOWN;
}

/* `p` must be a pointer: what any other value holds is not one of these objects. */
static inline VarType vmPointerViewType(const Value* p) {
    PointerObj* po = PSCAL_VALUE_PTR(*p, PointerObj);
    return po ? (VarType)po->view_type : TYPE_UNKNOWN;
}

/* The bytes a view of `width` reads or writes, checked to be inside the
 * string or byte array; NULL (reported) otherwise. */
static uint8_t* vmViewBytes(VM* vm, const Value* p, int width, bool for_write) {
    PointerObj* po = PSCAL_VALUE_PTR(*p, PointerObj);
    if (vmIsStringBytePointer(p)) {
        char* buf = po->retained_string->buffer;
        long long pos = vmPCharPosition(po);
        long long len = buf ? (long long)strlen(buf) : 0;
        if (!buf || pos < 0 || pos + width > len) {
            runtimeError(vm, "Runtime Error: %s %d bytes at character %lld of a string of %lld characters goes past its end.",
                         for_write ? "writing" : "reading", width, pos + 1, len);
            return NULL;
        }
        return (uint8_t*)buf + pos;
    }
    if (vmPointerToRawByte(p)) {
        uint8_t* at = (uint8_t*)po->address;
        long long left = pscalPointerExtent(po);
        if (!at || (left >= 0 && left < width)) {
            runtimeError(vm, "Runtime Error: %s %d bytes through this pointer goes past the end of its byte array.",
                         for_write ? "writing" : "reading", width);
            return NULL;
        }
        return at;
    }
    /* A pointer to a whole byte array (LongInt(buf) for an untyped
     * parameter, PLongInt(@buf)^): its first bytes. */
    if (po && po->address && !isPointerSentinel(po->base_type_node) && VALUE_TYPE(*po->address) == TYPE_ARRAY) {
        ArrayObj* a = PSCAL_VALUE_PTR(*po->address, ArrayObj);
        if (a && a->is_packed && a->raw) {
            long long total = vmArrayElementTotal(a);
            if (total < width) {
                runtimeError(vm, "Runtime Error: %s %d bytes goes past the end of a %lld-byte array.",
                             for_write ? "writing" : "reading", width, total);
                return NULL;
            }
            return a->raw;
        }
    }
    runtimeError(vm, "Runtime Error: a pointer cast to %d-byte values can be read or written only over a string's characters "
                     "or a byte array; PSCAL keeps other values as values, not raw bytes.", width);
    return NULL;
}

/* Whether a viewed pointer's own target already has the view's type (PInteger(@i)
 * for an Integer i), so the ordinary read or write is the right one. */
static bool vmViewIsNatural(const Value* p, VarType t) {
    if (vmIsStringBytePointer(p)) return t == TYPE_CHAR;
    if (vmPointerToRawByte(p)) return t == TYPE_BYTE || t == TYPE_UINT8;
    PointerObj* po = PSCAL_VALUE_PTR(*p, PointerObj);
    if (!po || isPointerSentinel(po->base_type_node) || !po->address) return true;
    VarType have = VALUE_TYPE(*po->address);
    return have == t || (vmViewWidth(have) == vmViewWidth(t) && isIntegerFamilyType(have) && isIntegerFamilyType(t));
}

/* Bytes one step of a pointer moves over a string's characters or a byte
 * array: the view's size for a cast pointer (PWord over bytes moves 2), 1
 * otherwise. */
static int vmPointerStepWidth(const Value* p) {
    PointerObj* po = PSCAL_VALUE_PTR(*p, PointerObj);
    int w = po ? vmViewWidth((VarType)po->view_type) : 0;
    return w > 0 ? w : 1;
}

static bool vmLoadPointerView(VM* vm, const Value* p, VarType t, Value* out) {
    int width = vmViewWidth(t);
    const uint8_t* b = vmViewBytes(vm, p, width, false);
    if (!b) return false;
    uint64_t u = 0;
    for (int i = width - 1; i >= 0; i--) u = (u << 8) | b[i];
    switch (t) {
        case TYPE_CHAR: *out = makeChar((char)u); return true;
        case TYPE_BOOLEAN: *out = makeBoolean(u != 0); return true;
        case TYPE_FLOAT: { uint32_t w = (uint32_t)u; float f; memcpy(&f, &w, 4); *out = makeFloat(f); return true; }
        case TYPE_DOUBLE: { double d; memcpy(&d, &u, 8); *out = makeDouble(d); return true; }
        default: break;
    }
    long long v;
    switch (t) {
        case TYPE_INT8: v = (int8_t)u; break;
        case TYPE_INT16: v = (int16_t)u; break;
        case TYPE_INT32: v = (int32_t)u; break;
        default: v = (long long)u; break;
    }
    Value r;
    memset(&r, 0, sizeof(r));
    SET_VALUE_TYPE(&r, t);
    SET_INT_VALUE(&r, v);
    *out = r;
    return true;
}

static bool vmStorePointerView(VM* vm, const Value* p, VarType t, const Value* v) {
    int width = vmViewWidth(t);
    uint64_t u;
    if (t == TYPE_FLOAT || t == TYPE_DOUBLE) {
        if (!IS_NUMERIC(*v)) {
            runtimeError(vm, "Runtime Error: a real is written through this pointer, not a(n) %s.", varTypeToString(VALUE_TYPE(*v)));
            return false;
        }
        if (t == TYPE_FLOAT) { float f = asFlt(*v); uint32_t w; memcpy(&w, &f, 4); u = w; }
        else { double d = asDbl(*v); memcpy(&u, &d, 8); }
    } else if (VALUE_TYPE(*v) == TYPE_CHAR) {
        u = (uint8_t)AS_CHAR(*v);
    } else if (VALUE_TYPE(*v) == TYPE_BOOLEAN) {
        u = AS_BOOLEAN(*v) ? 1 : 0;
    } else if (IS_INTLIKE(*v)) {
        u = (uint64_t)AS_INTEGER(*v);
    } else {
        runtimeError(vm, "Runtime Error: a(n) %s cannot be written through a pointer to %s.",
                     varTypeToString(VALUE_TYPE(*v)), varTypeToString(t));
        return false;
    }
    uint8_t* b = vmViewBytes(vm, p, width, true);
    if (!b) return false;
    if (vmIsStringBytePointer(p)) {
        for (int i = 0; i < width; i++) {
            if (((u >> (8 * i)) & 0xFF) == 0) {
                runtimeError(vm, "Runtime Error: this write would put a #0 byte inside a string, which PSCAL strings cannot hold.");
                return false;
            }
        }
    }
    for (int i = 0; i < width; i++) b[i] = (uint8_t)(u >> (8 * i));
    return true;
}

static bool vmViewPointerIndex(VM* vm, const Value* p, long long index, Value* out);

/* Where a pointer into an array's elements is: its element number in the
 * array it keeps alive, or -1. */
static long long vmArrayPointerPosition(const Value* v, ArrayObj** owner_out) {
    if (!v || VALUE_TYPE(*v) != TYPE_POINTER) return -1;
    PointerObj* po = PSCAL_VALUE_PTR(*v, PointerObj);
    if (!po || (isPointerSentinel(po->base_type_node) && po->base_type_node != BYTE_ARRAY_PTR_SENTINEL)) return -1;
    long long total;
    long long pos = pscalPointerElement(po, &total);
    if (pos >= 0) *owner_out = po->retained_array;
    return pos;
}

/* p moved `index` steps (each the view's size in bytes) over a string's
 * characters or a byte array: Inc(p, index), @p[index]. */
static bool vmViewPointerIndex(VM* vm, const Value* p, long long index, Value* out) {
    if (vmIsStringBytePointer(p)) {
        return vmStringCharPointerStep(vm, p, index, out);
    }
    long long delta = index * vmPointerStepWidth(p);
    PointerObj* po = PSCAL_VALUE_PTR(*p, PointerObj);
    ArrayObj* owner = NULL;
    long long pos = vmArrayPointerPosition(p, &owner);
    if (pos >= 0 && owner && owner->is_packed && owner->raw) {
        long long total = vmArrayElementTotal(owner);
        if (pos + delta < 0 || pos + delta > total) {
            runtimeError(vm, "Runtime Error: pointer index %lld leaves the byte array it points into (byte %lld of %lld).",
                         index, pos + delta, total);
            return false;
        }
        *out = makeCopyOfValue(p);
        PointerObj* npo = PSCAL_VALUE_PTR(*out, PointerObj);
        npo->address = (Value*)(owner->raw + pos + delta);
        return true;
    }
    long long left = po && po->address ? pscalPointerExtent(po) : -1;
    if (delta >= 0 && delta <= left) {
        *out = makeCopyOfValue(p);
        PointerObj* npo = PSCAL_VALUE_PTR(*out, PointerObj);
        npo->address = (Value*)((uint8_t*)po->address + delta);
        pscalPointerSetExtent(npo, left - delta);
        return true;
    }
    runtimeError(vm, "Runtime Error: this pointer cannot be moved %lld bytes: it would leave the bytes it points into.", delta);
    return false;
}

/* A pointer into an array's elements that was moved out of them, before the
 * first or past the last (made by @a[High(a)+1] or by stepping): it may be
 * indexed back into the array but not read or written through as it is. */
static inline __attribute__((always_inline)) bool vmPointerOutsideArray(const Value* v) {
    if (!v || VALUE_TYPE(*v) != TYPE_POINTER) return false;
    PointerObj* po = PSCAL_VALUE_PTR(*v, PointerObj);
    ArrayObj* a = po ? po->retained_array : NULL;
    if (!a || !po->address || po->inside_element || a->dimensions < 1 || !a->lower_bounds || !a->upper_bounds) return false;
    const char* first = a->is_packed ? (const char*)a->raw : (const char*)a->elements;
    if (!first) return false;
    size_t step = a->is_packed ? 1 : sizeof(Value);
    const char* at = (const char*)po->address;
    return (size_t)(at - first) >= (size_t)vmArraySlotTotal(a) * step;
}

static void vmReportPointerOutsideArray(VM* vm, const Value* v, const char* what) {
    PointerObj* po = PSCAL_VALUE_PTR(*v, PointerObj);
    bool before = (const char*)po->address < (const char*)po->retained_array->elements;
    runtimeError(vm, "Runtime Error: %s through a pointer %s of its array.", what, before ? "before the start" : "past the end");
}

/* Free Pascal's pointer arithmetic, for a typed pointer into a string's bytes
 * (a PChar) or into an array: p + n and p - n move n elements, q - p is how
 * many elements apart two such pointers into the same string or array are.
 * 1 when done, 0 when the operands are not such pointers, -1 on an error. */
static int vmPascalPointerArith(VM* vm, int op, const Value* a, const Value* b, Value* out) {
    bool ap = VALUE_TYPE(*a) == TYPE_POINTER, bp = VALUE_TYPE(*b) == TYPE_POINTER;
    if (ap && bp) {
        if (op != SUBTRACT) return 0;
        if (vmIsStringBytePointer(a) && vmIsStringBytePointer(b)) {
            PointerObj* pa = PSCAL_VALUE_PTR(*a, PointerObj);
            PointerObj* pb = PSCAL_VALUE_PTR(*b, PointerObj);
            if (pa->retained_string != pb->retained_string) {
                runtimeError(vm, "Runtime Error: subtracting two PChars that point into different strings.");
                return -1;
            }
            *out = makeInt64(vmPCharPosition(pa) - vmPCharPosition(pb));
            return 1;
        }
        ArrayObj *oa = NULL, *ob = NULL;
        long long ia = vmArrayPointerPosition(a, &oa), ib = vmArrayPointerPosition(b, &ob);
        if (ia < 0 && ib < 0 && AS_POINTER(*a) == AS_POINTER(*b)) {
            *out = makeInt64(0);
            return 1;
        }
        if (ia < 0 || ib < 0) {
            runtimeError(vm, "Runtime Error: these two pointers do not point into one array.");
            return -1;
        }
        if (oa != ob) {
            runtimeError(vm, "Runtime Error: subtracting two pointers that point into different arrays.");
            return -1;
        }
        *out = makeInt64(ia - ib);
        return 1;
    }
    const Value* ptr = ap ? a : b;
    const Value* num = ap ? b : a;
    if (!IS_INTLIKE(*num) || (!ap && op == SUBTRACT)) return 0;
    long long delta = AS_INTEGER(*num);
    if (op == SUBTRACT) delta = -delta;
    if (vmIsStringBytePointer(ptr)) {
        return vmStringCharPointerStep(vm, ptr, delta, out) ? 1 : -1;
    }
    ArrayObj* owner = NULL;
    long long pos = vmArrayPointerPosition(ptr, &owner);
    if (pos < 0) {
        if (delta == 0) {
            *out = makeCopyOfValue(ptr);
            return 1;
        }
        runtimeError(vm, "Runtime Error: this pointer cannot be moved: it does not point into an array or a string.");
        return -1;
    }
    if (owner->is_packed) delta *= vmPointerStepWidth(ptr);
    long long total = vmArrayElementTotal(owner);
    if (pos + delta < 0 || pos + delta > total) {
        runtimeError(vm, "Runtime Error: pointer arithmetic leaves the array it points into (element %lld of %lld).",
                     pos + delta, total);
        return -1;
    }
    *out = makeCopyOfValue(ptr);
    PointerObj* npo = PSCAL_VALUE_PTR(*out, PointerObj);
    npo->address = owner->is_packed ? (Value*)((uint8_t*)owner->raw + pos + delta)
                                    : owner->elements + pos + delta;
    return 1;
}

// Byte span of character `index` of a UnicodeString's UTF-8 `buf`. Text that is
// all ASCII or not valid UTF-8 is indexed by byte, like utf8CodepointCount and
// GET_CHAR_FROM_STRING do.
static bool vmUnicodeCharSpan(const char* buf, size_t index, size_t* out_offset, size_t* out_len) {
    size_t blen = strlen(buf);
    if (utf8CodepointCount(buf, blen) == blen) {
        if (index >= blen) return false;
        *out_offset = index;
        *out_len = 1;
        return true;
    }
    size_t offset = utf8ByteOffsetForCodepointIndex(buf, blen, index);
    if (offset >= blen) return false;
    uint32_t codepoint = 0;
    size_t advance = 1;
    if (!decodeUtf8Codepoint(buf + offset, blen - offset, &codepoint, &advance)) {
        advance = 1;
    }
    *out_offset = offset;
    *out_len = advance;
    return true;
}

// Reads the character a code-point-indexed (UnicodeString) char pointer names.
static bool vmLoadUnicodeChar(VM* vm, const PointerObj* po, Value* out) {
    const char* buf = po->retained_string->buffer;
    size_t offset = 0, len = 0;
    if (!buf || !vmUnicodeCharSpan(buf, po->string_index, &offset, &len)) {
        runtimeError(vm, "Runtime Error: String index out of range: the string was shortened after the character was addressed.");
        return false;
    }
    uint32_t codepoint = 0;
    size_t advance = 0;
    if (!decodeUtf8Codepoint(buf + offset, len, &codepoint, &advance)) {
        codepoint = (unsigned char)buf[offset];
    }
    *out = makeWideChar((int)codepoint);
    return true;
}

// Stores `value` as character po->string_index of a UnicodeString: encodes it
// as UTF-8 and splices it over the old character's bytes (their lengths can
// differ), so the text stays valid UTF-8.
static bool vmStoreUnicodeChar(VM* vm, PointerObj* po, const Value* value) {
    uint32_t codepoint = 0;
    if (VALUE_TYPE(*value) == TYPE_CHAR) {
        codepoint = (unsigned char)AS_CHAR(*value);
    } else if (VALUE_TYPE(*value) == TYPE_WIDECHAR || isIntegerFamilyType(VALUE_TYPE(*value))) {
        /* An integer is a character code: CLike's 'x' is an int, as in C. */
        long long wide = VALUE_TYPE(*value) == TYPE_WIDECHAR ? AS_CHAR(*value) : AS_INTEGER(*value);
        if (wide < 0 || wide > 0x10FFFF) {
            runtimeError(vm, "VM Error: Invalid character code point %lld.", wide);
            return false;
        }
        codepoint = (uint32_t)wide;
    } else if (isPascalStringType(VALUE_TYPE(*value)) && AS_STRING(*value)) {
        const char* text = AS_STRING(*value);
        size_t text_len = strlen(text);
        size_t advance = 0;
        if (text_len == 0 || !decodeUtf8Codepoint(text, text_len, &codepoint, &advance) || advance != text_len) {
            runtimeError(vm, "VM Error: Cannot assign multi-character or empty string to a single character location.");
            return false;
        }
    } else {
        runtimeError(vm, "VM Error: Type mismatch for character assignment. Expected CHAR or single-char STRING, got %s.",
                     varTypeToString(VALUE_TYPE(*value)));
        return false;
    }

    StringObj* so = po->retained_string;
    size_t offset = 0, old_len = 0;
    if (!so->buffer || !vmUnicodeCharSpan(so->buffer, po->string_index, &offset, &old_len)) {
        runtimeError(vm, "Runtime Error: String index out of range: the string was shortened after the character was addressed.");
        return false;
    }
    char encoded[5] = {0};
    size_t encoded_len = encodeUtf8Codepoint(codepoint, encoded);
    if (encoded_len == old_len) {
        memcpy(so->buffer + offset, encoded, encoded_len);
        return true;
    }
    size_t old_total = strlen(so->buffer);
    size_t new_total = old_total - old_len + encoded_len;
    if (so->max_length > 0 && new_total > (size_t)so->max_length) {
        runtimeError(vm, "Runtime Error: Character does not fit in string[%d].", so->max_length);
        return false;
    }
    // A string[N] buffer keeps its N+1 capacity; other code writes up to it.
    size_t capacity = (so->max_length > 0 && (size_t)so->max_length > new_total) ? (size_t)so->max_length : new_total;
    char* spliced = (char*)calloc(capacity + 1, 1);
    if (!spliced) {
        runtimeError(vm, "VM Error: Out of memory writing a string character.");
        return false;
    }
    memcpy(spliced, so->buffer, offset);
    memcpy(spliced + offset, encoded, encoded_len);
    memcpy(spliced + offset + encoded_len, so->buffer + offset + old_len, old_total - offset - old_len);
    free(so->buffer);
    so->buffer = spliced;
    return true;
}

/* A list literal of plain letters has TYPE_STRING cells, and `xs[0][3] = emoji;`
 * stopped with "Cannot assign multi-byte character"; a smaller
 * accent became one raw byte (2026-12-02). An Aether Text counts characters. */
static void aetherTextCell(Value* cell) {
    if (!frontendIsAether() || VALUE_TYPE(*cell) != TYPE_STRING || STRING_MAX_LENGTH(*cell) > 0) return;
    StringObj* text = PSCAL_VALUE_PTR(*cell, StringObj);
    SET_VALUE_TYPE(cell, TYPE_UNICODE_STRING);
    pscalValueSetHeapPtrBits(cell, text);
}

// Character `raw_index` (as the program wrote it) of the string in
// *string_val, as a pinned char pointer (makeStringCharPointer): bounds-
// checked by byte, or by code point for a UnicodeString. Pushes it, or a
// STRING_LENGTH_SENTINEL pointer for Pascal's s[0], and returns false after
// reporting an out-of-range index. The string must already be unique.
/* Pascal's s[0] := Chr(n): sets a string's length as a ShortString's length
 * byte does. Characters a shorter length cuts off are kept, as the
 * ShortString keeps them past its length byte, and a longer one brings them
 * back with any written past the length. A length taking in a position never
 * written is refused: Free Pascal's byte there is whatever the memory held,
 * and a PSCAL string cannot hold the #0 a fresh one has. */
static bool vmSetPascalStringLength(VM* vm, Value* sv, const Value* nv) {
    if (!frontendIsPascal() || !sv || VALUE_TYPE(*sv) != TYPE_STRING) {
        runtimeError(vm, "VM Error: Cannot assign to string length.");
        return false;
    }
    long long n;
    if (VALUE_TYPE(*nv) == TYPE_CHAR) n = (unsigned char)AS_CHAR(*nv);
    else if (IS_INTLIKE(*nv)) n = AS_INTEGER(*nv);
    else { runtimeError(vm, "Runtime Error: s[0] takes a Char."); return false; }
    vmOwnCellForWrite(vm, sv);
    pscalStringEnsureObj(sv);
    StringObj* so = PSCAL_VALUE_PTR(*sv, StringObj);
    const char* cur = so->buffer ? so->buffer : "";
    size_t len = strlen(cur);
    int maxlen = so->max_length > 0 ? so->max_length : 255;
    if (n < 0 || n > maxlen) {
        runtimeError(vm, "Runtime Error: s[0] := Chr(%lld) is past the string's size of %d.", n, maxlen);
        return false;
    }
    size_t tail_len = so->short_tail_len;
    if ((size_t)n == len) return true;
    if ((size_t)n < len) {
        size_t cut = len - (size_t)n;
        char* tail = malloc(cut + tail_len + 1);
        if (!tail) { runtimeError(vm, "Runtime Error: out of memory."); return false; }
        memcpy(tail, cur + n, cut);
        if (tail_len) memcpy(tail + cut, so->short_tail, tail_len);
        tail[cut + tail_len] = '\0';
        free(so->short_tail);
        so->short_tail = tail;
        so->short_tail_len = cut + tail_len;
        so->buffer[n] = '\0';
        return true;
    }
    size_t grow = (size_t)n - len;
    const char* hole = grow <= tail_len ? memchr(so->short_tail, '\0', grow) : NULL;
    if (grow > tail_len || hole) {
        size_t first = hole ? len + (size_t)(hole - so->short_tail) + 1 : len + tail_len + 1;
        runtimeError(vm, "Runtime Error: s[0] := Chr(%lld) takes in s[%zu], which was never written.", n, first);
        return false;
    }
    /* A string[N] buffer holds N + 1 bytes; assignments may rely on it. */
    size_t cap = (size_t)n;
    if (so->max_length > 0 && (size_t)so->max_length > cap) cap = (size_t)so->max_length;
    char* buf = malloc(cap + 1);
    if (!buf) { runtimeError(vm, "Runtime Error: out of memory."); return false; }
    memcpy(buf, cur, len);
    memcpy(buf + len, so->short_tail, grow);
    buf[n] = '\0';
    memmove(so->short_tail, so->short_tail + grow, tail_len - grow);
    so->short_tail_len = tail_len - grow;
    free(so->buffer);
    so->buffer = buf;
    return true;
}

static bool vmPushStringCharAddress(VM* vm, Value* string_val, long long raw_index, bool allow_length_query) {
    aetherTextCell(string_val);
    const char* str = AS_STRING(*string_val) ? AS_STRING(*string_val) : "";
    bool unicode = VALUE_TYPE(*string_val) == TYPE_UNICODE_STRING;
    size_t byte_len = unicode ? strlen(str) : vmStringLenForIndex(vm, str, raw_index);
    size_t len = unicode ? utf8CodepointCount(str, byte_len) : byte_len;
    size_t char_offset = 0;
    bool wants_length = false;
    bool strict = vmTakeStrictStringIndex(vm);
    /* A ShortString position past the length, inside the capacity: a
     * STRING_LENGTH_SENTINEL pointer with the position in string_index
     * (0 is s[0] itself), which SET_INDIRECT/GET_INDIRECT read and write in
     * the string's buffer (vmStoreShortStringPastLength). */
    if (!strict && !unicode && raw_index > 0 && (size_t)raw_index > len &&
        raw_index <= vmPascalShortCapacity(string_val)) {
        Value p = makePointer(string_val, STRING_LENGTH_SENTINEL);
        PSCAL_VALUE_PTR(p, PointerObj)->string_index = (size_t)raw_index;
        push(vm, p);
        return true;
    }
    if (!vmResolveStringIndex(vm, raw_index, len, &char_offset, allow_length_query && !strict, &wants_length)) {
        return false;
    }
    if (!frontendIsZeroBasedStrings() && wants_length) {
        push(vm, makePointer(string_val, STRING_LENGTH_SENTINEL));
        return true;
    }
    size_t byte_offset = (unicode && len != byte_len)
                             ? utf8ByteOffsetForCodepointIndex(str, byte_len, char_offset)
                             : char_offset;
    push(vm, makeStringCharPointer(string_val, char_offset, unicode, &AS_STRING(*string_val)[byte_offset]));
    return true;
}

// lookupType for the VM: cached per thread unless -O0 asked for none
// (gPscalOptDisabled mirrors the running VM's opt_disabled).
static inline AST* vmLookupType(const char* name) {
    return gPscalOptDisabled ? lookupType(name) : lookupTypeCached(name);
}

/* An array-making instruction's element type name: "bitpacked " before it
 * marks a Pascal bitpacked array (compiler.c addArrayElemTypeNameConstant). */
static AST* vmArrayElemType(const Value* nameVal, bool* bitpacked) {
    *bitpacked = false;
    if (VALUE_TYPE(*nameVal) != TYPE_STRING || !AS_STRING(*nameVal)) return NULL;
    const char* name = AS_STRING(*nameVal);
    if (strncmp(name, "bitpacked ", 10) == 0) {
        *bitpacked = true;
        name += 10;
    }
    return name[0] ? vmLookupType(name) : NULL;
}

static AST* vmResolveTypeAlias(AST* type_node) {
    AST* last = NULL;
    while (type_node && type_node != last) {
        last = type_node;
        if ((type_node->type == AST_TYPE_REFERENCE || type_node->type == AST_VARIABLE) &&
            type_node->token && type_node->token->value) {
            AST* looked = vmLookupType(type_node->token->value);
            if (!looked || looked == type_node) {
                break;
            }
            type_node = looked;
            continue;
        }
        if (type_node->type == AST_TYPE_DECL && type_node->left) {
            type_node = type_node->left;
            continue;
        }
        break;
    }
    return type_node;
}

// The VarType a declared type node stands for, given the node after
// vmResolveTypeAlias (the caller resolves once and uses both).
static VarType vmDeclaredVarTypeOfResolved(AST* type_node) {
    if (!type_node) {
        return TYPE_VOID;
    }
    if (type_node->var_type != TYPE_VOID && type_node->var_type != TYPE_UNKNOWN) {
        return type_node->var_type;
    }

    switch (type_node->type) {
        case AST_RECORD_TYPE:
            return TYPE_RECORD;
        case AST_ARRAY_TYPE:
            return TYPE_ARRAY;
        case AST_ENUM_TYPE:
            return TYPE_ENUM;
        case AST_POINTER_TYPE:
        case AST_PROC_PTR_TYPE:
            return TYPE_POINTER;
        case AST_INTERFACE:
            return TYPE_INTERFACE;
        case AST_VARIABLE:
        case AST_TYPE_IDENTIFIER:
            if (type_node->token && type_node->token->value) {
                const char* tn = type_node->token->value;
                if (strcasecmp(tn, "integer") == 0 || strcasecmp(tn, "int") == 0 || strcasecmp(tn, "longint") == 0) return TYPE_INT32;
                if (strcasecmp(tn, "int64") == 0) return TYPE_INT64;
                if (strcasecmp(tn, "cardinal") == 0) return TYPE_UINT32;
                if (strcasecmp(tn, "char") == 0) return TYPE_CHAR;
                if (strcasecmp(tn, "widechar") == 0) return TYPE_WIDECHAR;
                if (strcasecmp(tn, "string") == 0) return TYPE_STRING;
                if (strcasecmp(tn, "unicodestring") == 0) return TYPE_UNICODE_STRING;
                if (strcasecmp(tn, "boolean") == 0 || strcasecmp(tn, "bool") == 0) return TYPE_BOOLEAN;
                if (strcasecmp(tn, "byte") == 0) return TYPE_BYTE;
                if (strcasecmp(tn, "word") == 0) return TYPE_WORD;
                if (strcasecmp(tn, "single") == 0 || strcasecmp(tn, "float") == 0) return TYPE_FLOAT;
                if (strcasecmp(tn, "double") == 0 || strcasecmp(tn, "real") == 0) return TYPE_DOUBLE;
            }
            break;
        default:
            break;
    }

    return TYPE_VOID;
}

static FieldValue* findRecordFieldBySlot(Value* record_struct_ptr, uint16_t field_index) {
    if (!record_struct_ptr || VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
        return NULL;
    }

    bool sawExplicitSlots = false;
    FieldValue* fallback = AS_RECORD(*record_struct_ptr);
    for (uint16_t ordinal = 0; fallback; fallback = fallback->next, ordinal++) {
        if (fallback->slot_index >= 0) {
            sawExplicitSlots = true;
            if ((uint16_t)fallback->slot_index == field_index) {
                return fallback;
            }
        } else if (!sawExplicitSlots && ordinal == field_index) {
            return fallback;
        }
    }

    if (!sawExplicitSlots) {
        return NULL;
    }

    return NULL;
}

static AST* resolveRecordTypeFromBaseValue(Value* base_val_ptr) {
    AST* type_node;

    if (!base_val_ptr) {
        return NULL;
    }

    // VM 2.0 Phase 4i: PTR_BASE_TYPE_NODE now requires TYPE_POINTER.
    // base_val_ptr can legitimately be a raw TYPE_RECORD here (a value-
    // typed record on the stack, not accessed through a pointer) --
    // TYPE_RECORD never populates base_type_node in practice (confirmed
    // by a dedicated audit), so this guard preserves the pre-4i
    // always-NULL-for-records behavior exactly while avoiding an unsafe
    // read through the wrong union member.
    type_node = (VALUE_TYPE(*base_val_ptr) == TYPE_POINTER)
                    ? PTR_BASE_TYPE_NODE(*base_val_ptr)
                    : NULL;
    type_node = vmResolveTypeAlias(type_node);
    if (type_node && type_node->type == AST_POINTER_TYPE && type_node->right) {
        type_node = vmResolveTypeAlias(type_node->right);
    }
    if (type_node && type_node->type == AST_TYPE_DECL && type_node->left) {
        type_node = vmResolveTypeAlias(type_node->left);
    }
    if (type_node && type_node->type == AST_RECORD_TYPE) {
        return type_node;
    }
    return NULL;
}

// ALLOC_OBJECT makes a record whose fields have no name or declared type;
// fill in what this field's record type declares for it (an object reached
// through a typed pointer), so later stores coerce to the field's type.
static void hydrateFieldMetadataFromBaseValue(Value* base_val_ptr,
                                              FieldValue* field,
                                              uint16_t field_index) {
    if (!field) {
        return;
    }
    if (field->type_def &&
        field->declared_type != TYPE_UNKNOWN &&
        field->declared_type != TYPE_VOID &&
        field->name) {
        return;
    }

    AST* record_type = resolveRecordTypeFromBaseValue(base_val_ptr);
    if (!record_type) {
        return;
    }

    const char* name = NULL;
    AST* type_def = NULL;
    VarType declared_type = TYPE_UNKNOWN;
    if (!pscalRecordTypeFieldInfo(record_type, field_index, &name, &type_def, &declared_type)) {
        return;
    }
    if (!field->name && name) {
        field->name = name;
    }
    if (!field->type_def && type_def) {
        field->type_def = type_def;
    }
    if (field->declared_type == TYPE_UNKNOWN || field->declared_type == TYPE_VOID) {
        field->declared_type = declared_type;
    }
}

static bool pushFieldValueByOffset(VM* vm, Value* base_val_ptr, uint16_t field_index) {
    Value* record_struct_ptr = resolveRecordForField(vm, base_val_ptr);
    if (!record_struct_ptr) {
        return false;
    }

    FieldValue* current = findRecordFieldBySlot(record_struct_ptr, field_index);
    if (!current) {
        runtimeError(vm, "VM Error: Field index out of range.");
        return false;
    }
    hydrateFieldMetadataFromBaseValue(base_val_ptr, current, field_index);

    push(vm, copyValueForStack(fieldValueStorage(current)));
    return true;
}

static FieldValue* findRecordFieldByName(Value* record_struct_ptr, const char* field_name) {
    FieldValue* current = NULL;
    if (!record_struct_ptr || VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD || !field_name) {
        return NULL;
    }

    current = AS_RECORD(*record_struct_ptr);
    while (current) {
        if (current->name && strcmp(current->name, field_name) == 0) {
            return current;
        }
        current = current->next;
    }

    current = AS_RECORD(*record_struct_ptr);
    while (current) {
        if (current->name && strcasecmp(current->name, field_name) == 0) {
            return current;
        }
        current = current->next;
    }

    return NULL;
}

// findRecordFieldByName for an opcode whose field name is constant
// `name_idx`: tries the chunk's hint for that constant first (see
// BytecodeChunk.field_hints), so a field access in a loop is an index and a
// pointer compare rather than a strcmp per field. Only exact-case matches are
// hinted; the case-insensitive fallback always searches. -O0 never hints.
static FieldValue* vmFindRecordField(VM* vm, Value* record_struct_ptr, const char* field_name,
                                     uint32_t name_idx) {
    BytecodeChunk* chunk = vm ? vm->chunk : NULL;
    if (!chunk || vm->opt_disabled || !chunk->field_hints || name_idx >= (uint32_t)chunk->field_hint_count ||
        !record_struct_ptr || VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD || !field_name) {
        return findRecordFieldByName(record_struct_ptr, field_name);
    }
    RecordObj* ro = PSCAL_VALUE_PTR(*record_struct_ptr, RecordObj);
    if (!ro || ro->fields != ro->field_block) {
        return findRecordFieldByName(record_struct_ptr, field_name);
    }
    FieldIndexHint* hint = &chunk->field_hints[name_idx];
    const char* hinted_name = atomic_load_explicit(&hint->name, memory_order_relaxed);
    uint32_t hinted = atomic_load_explicit(&hint->index_plus_one, memory_order_relaxed);
    if (hinted_name && hinted && hinted - 1 < ro->field_count &&
        ro->field_block[hinted - 1].name == hinted_name) {
        return &ro->field_block[hinted - 1];
    }
    for (uint32_t i = 0; i < ro->field_count; i++) {
        FieldValue* f = &ro->field_block[i];
        if (f->name && strcmp(f->name, field_name) == 0) {
            atomic_store_explicit(&hint->name, f->name, memory_order_relaxed);
            atomic_store_explicit(&hint->index_plus_one, i + 1, memory_order_relaxed);
            return f;
        }
    }
    return findRecordFieldByName(record_struct_ptr, field_name);
}

// The field name GET_FIELD_ADDRESS[16]/_KEEP[16] read from the constant pool,
// or NULL after a runtime error when that constant is not a string (the
// verifier rejects such a chunk; this keeps a chunk that skipped it from
// reading a non-string's payload as a StringObj).
static const char* vmFieldNameOperand(VM* vm, uint16_t field_name_idx) {
    const Value* name_val = (field_name_idx < vm->chunk->constants_count)
                            ? &vm->chunk->constants[field_name_idx]
                            : NULL;
    const char* field_name = (name_val && VALUE_TYPE(*name_val) == TYPE_STRING)
                              ? AS_STRING(*name_val)
                              : NULL;
    if (!field_name) {
        runtimeError(vm, "VM Error: Field name constant is invalid or NULL.");
    }
    return field_name;
}

// Pushes a field's value as LOAD_FIELD_VALUE_BY_NAME does.
static void vmPushFieldStorageValue(VM* vm, Value* fieldStorage) {
    // VM 2.0 follow-up to dynamic_array_fresh_publish_race (pscal-core
    // f65432e): checking ARRAY_IS_DYNAMIC(*fieldStorage) here first,
    // before any lock, would itself race a concurrent SetLength publish
    // on this same field -- same "peek before lock" shape as
    // LOAD_ELEMENT_VALUE had before f65432e, just for a record field
    // instead of a plain global. copyDynamicArraySnapshotValue() takes
    // the whole-struct copy, the is_dynamic check, and the conditional
    // retain all under one critical section, so call it unconditionally
    // first and only branch on dynamic-vs-static from the now-safe
    // local copy.
    if (fieldStorage && VALUE_TYPE(*fieldStorage) == TYPE_ARRAY) {
        Value snapshot = copyDynamicArraySnapshotValue(fieldStorage);
        if (ARRAY_IS_DYNAMIC(snapshot)) {
            push(vm, snapshot);
        } else {
            push(vm, copyValueForStack(fieldStorage));
        }
    } else {
        push(vm, copyValueForStack(fieldStorage));
    }
}

static bool pushFieldValueByName(VM* vm, Value* base_val_ptr, const char* field_name, uint32_t name_idx) {
    if (!field_name) {
        runtimeError(vm, "VM Error: Field name constant is invalid or NULL.");
        return false;
    }

    Value* record_struct_ptr = resolveRecordForField(vm, base_val_ptr);
    if (!record_struct_ptr) {
        return false;
    }

    FieldValue* current = vmFindRecordField(vm, record_struct_ptr, field_name, name_idx);
    if (current) {
        vmPushFieldStorageValue(vm, fieldValueStorage(current));
        return true;
    }

    runtimeError(vm, "Runtime Error: this record has no field '%s': it is not the record type it was cast to "
                     "(a typecast between different record types is refused; PSCAL keeps values as values).", field_name);
    return false;
}

static bool coerceValueToBoolean(const Value* value, bool* out_truth) {
    if (!value || !out_truth) {
        return false;
    }
    if (IS_BOOLEAN(*value)) {
        *out_truth = AS_BOOLEAN(*value);
        return true;
    }
    if (IS_INTLIKE(*value)) {
        *out_truth = AS_INTEGER(*value) != 0;
        return true;
    }
    if (IS_REAL(*value)) {
        *out_truth = AS_REAL(*value) != 0.0;
        return true;
    }
    if (IS_CHAR(*value)) {
        *out_truth = AS_CHAR(*value) != '\0';
        return true;
    }
    if (VALUE_TYPE(*value) == TYPE_NIL) {
        *out_truth = false;
        return true;
    }
    // A pointer is truthy when it refers to something and falsy when nil. This
    // lets a safe-cast result (e.g. `iface is T`, which yields the narrowed
    // object pointer or nil) be used directly in a boolean context.
    if (VALUE_TYPE(*value) == TYPE_POINTER) {
        *out_truth = (AS_POINTER(*value) != NULL);
        return true;
    }
    return false;
}

static bool vmResolveStringIndex(VM* vm,
                                 long long raw_index,
                                 size_t len,
                                 size_t* out_offset,
                                 bool allow_length_query,
                                 bool* out_length_query) {
    bool is_zero_based = vm ? vm->zeroBasedIndexing : frontendIsZeroBasedStrings();

    if (!is_zero_based)
    {
        if (allow_length_query && raw_index == 0) {
            if (out_length_query) {
                *out_length_query = true;
            }
            if (out_offset) {
                *out_offset = 0;
            }
            return true;
        }

        if (raw_index < 1 || (size_t)raw_index > len) {
            /* Pascal: an ERangeError a try catches (vmPascalTakeUnwound). */
            if (vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", false)) {
                return false;
            }
            runtimeError(vm,
                         "Runtime Error: String index (%lld) out of bounds for string of length %zu.",
                         raw_index,
                         len);
            return false;
        }

        if (out_length_query) {
            *out_length_query = false;
        }
        if (out_offset) {
            *out_offset = (size_t)(raw_index - 1);
        }
        return true;
    }

    (void)allow_length_query;
    if (raw_index < 0 || (size_t)raw_index >= len) {
        runtimeError(vm,
                     "Runtime Error: String index (%lld) out of bounds for string of length %zu.",
                     raw_index,
                     len);
        return false;
    }

    if (out_length_query) {
        *out_length_query = false;
    }
    if (out_offset) {
        *out_offset = (size_t)raw_index;
    }
    return true;
}

// The array a snapshot (copyDynamicArraySnapshotValue) holds, for an address
// into it: its reference becomes the address's pin.
static ArrayObj* vmSnapshotOwner(const Value* snapshot) {
    ArrayObj* a = PSCAL_VALUE_PTR(*snapshot, ArrayObj);
    pscalStorageCountAsPin(&a->header);
    return a;
}

// The dynamic array a derived address must keep alive: the retained owner of
// the pointer it was derived from (a field or element inside an element of a
// dynamic array), retained once more for the new pointer. NULL otherwise.
static ArrayObj* vmRetainPointerOwner(const Value* pointer) {
    if (!pointer || VALUE_TYPE(*pointer) != TYPE_POINTER) return NULL;
    PointerObj* po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    if (!po || !po->retained_array) return NULL;
    pscalPointerRetainArray(po->retained_array);
    return po->retained_array;
}

static long long vmArrayElementTotal(const ArrayObj* a) {
    long long total = 1;
    for (int d = 0; d < a->dimensions; d++) {
        long long span = (long long)a->upper_bounds[d] - a->lower_bounds[d] + 1;
        total *= span > 0 ? span : 0;
    }
    return total;
}

/* How many slots of `a` an address may lead to: its elements, and what a
 * shorter SetLength has left behind them (ArrayObj.kept_to). */
static long long vmArraySlotTotal(const ArrayObj* a) {
    long long total = vmArrayElementTotal(a);
    return total > a->kept_to ? total : a->kept_to;
}

/* p[i] for a typed pointer p into an array (p := @a[k]): Free
 * Pascal's pointer indexing, the element i places on from where p points,
 * a[k + i]. It is done as an index into the array the pointer keeps alive,
 * with a bounds check, never as address arithmetic. `cell` is p's own cell.
 * NULL, with the error raised, when p is not such a pointer or the element
 * is outside the array; *owner_out is the array (not retained). The result is
 * a Value, or a byte of an array kept packed (owner's is_packed). */
static void* vmPointerIndexTarget(VM* vm, const Value* cell, int index, ArrayObj** owner_out) {
    PointerObj* po = (cell && VALUE_TYPE(*cell) == TYPE_POINTER) ? PSCAL_VALUE_PTR(*cell, PointerObj) : NULL;
    if (!po || !po->address) {
        runtimeError(vm, "VM Error: Array access through a nil pointer.");
        return NULL;
    }
    ArrayObj* a = po->inside_element ? NULL : po->retained_array;
    const char* at = (const char*)po->address;
    const char* first = !a ? NULL : a->is_packed ? (const char*)a->raw : (const char*)a->elements;
    size_t step = a && a->is_packed ? 1 : sizeof(Value);
    bool bounded = first && a->dimensions >= 1 && a->lower_bounds && a->upper_bounds;
    long long total = bounded ? vmArrayElementTotal(a) : 0;
    /* p may be just past the last element (p := @a[High(a)+1]; p[-1]). */
    if (!first || at < first || at > first + (size_t)(bounded ? vmArraySlotTotal(a) : 0) * step) {
        runtimeError(vm, "VM Error: Indexing a pointer, p[i], works only for a pointer to an element of an array (p := @a[k]).");
        return NULL;
    }
    long long pos = (long long)((size_t)(at - first) / step) + index;
    if (pos < 0 || pos >= total) {
        runtimeError(vm, "Runtime Error: Pointer index %d is outside the array it points into (element %lld of %lld).",
                     index, pos, total);
        return NULL;
    }
    *owner_out = a;
    return (void*)(first + (size_t)pos * step);
}

static VarType vmResolveArrayElementType(AST* arrayType) {
    if (!arrayType || arrayType->type != AST_ARRAY_TYPE) {
        return TYPE_UNKNOWN;
    }
    AST* elem = arrayType->right;
    if (!elem) {
        return TYPE_UNKNOWN;
    }
    if (elem->type == AST_TYPE_REFERENCE && elem->token && elem->token->value) {
        AST* looked = vmLookupType(elem->token->value);
        if (looked) {
            if (looked->type == AST_TYPE_DECL && looked->left) {
                elem = looked->left;
            } else {
                elem = looked;
            }
        }
    }
    if (elem->type == AST_TYPE_DECL && elem->left) {
        elem = elem->left;
    }
    return elem ? elem->var_type : TYPE_UNKNOWN;
}

// True when a pointer's target is a character, byte, length query or opaque
// address rather than a Value that can be indexed or dereferenced as one.
static bool vmPointerTargetIsNotValue(const Value* pointer) {
    AST* base = PTR_BASE_TYPE_NODE(*pointer);
    return isPointerSentinel(base) && base != OWNED_POINTER_SENTINEL;
}

static Value makeOwnedString(char* data, size_t len) {
    Value v;
    memset(&v, 0, sizeof(Value));
    SET_VALUE_TYPE(&v, TYPE_STRING);
    pscalStringEnsureObj(&v); // v.s_val has no wrapper yet after memset
    AS_STRING(v) = data;
    STRING_MAX_LENGTH(v) = -1;
    if (data) {
        data[len] = '\0';
    }
    return v;
}

static unsigned long long vmDisplayIndexFromOffset(size_t offset) {
    if (frontendIsZeroBasedStrings()) {
        return (unsigned long long)offset;
    }
    return (unsigned long long)(offset + 1);
}

static bool vmIndexValueToInt(VM* vm, const Value* index_val, int* out_index) {
    if (!index_val || !out_index) {
        runtimeError(vm, "VM Error: Invalid array index conversion request.");
        return false;
    }

    long long ordinal = 0;
    if (tryValueToOrdinal(index_val, &ordinal)) {
        if (ordinal < INT_MIN || ordinal > INT_MAX) {
            runtimeError(vm, "VM Error: Array index %lld is outside the supported range.", ordinal);
            return false;
        }
        *out_index = (int)ordinal;
        return true;
    }

    if (isRealType(VALUE_TYPE(*index_val))) {
        long double real_index = AS_REAL(*index_val);
        if (real_index < (long double)INT_MIN || real_index > (long double)INT_MAX) {
            runtimeError(vm, "VM Error: Array index %.0Lf is outside the supported range.", real_index);
            return false;
        }
        *out_index = (int)real_index;
        return true;
    }

    runtimeError(vm, "VM Error: Array index must be an ordinal value.");
    return false;
}

static bool vmResolveArraySubrangeBounds(VM* vm, AST* subrange, int* out_lower, int* out_upper) {
    if (!subrange || subrange->type != AST_SUBRANGE || !subrange->left || !subrange->right ||
        !out_lower || !out_upper) {
        runtimeError(vm, "VM Error: Invalid array subrange metadata.");
        return false;
    }

    Value low_val = evaluateCompileTimeValue(subrange->left);
    Value high_val = evaluateCompileTimeValue(subrange->right);
    long long low_ord = 0;
    long long high_ord = 0;
    bool ok = tryValueToOrdinal(&low_val, &low_ord) &&
              tryValueToOrdinal(&high_val, &high_ord) &&
              low_ord >= INT_MIN && low_ord <= INT_MAX &&
              high_ord >= INT_MIN && high_ord <= INT_MAX;
    freeValue(&low_val);
    freeValue(&high_val);

    if (!ok) {
        runtimeError(vm, "VM Error: Array bounds must be constant ordinal values.");
        return false;
    }

    *out_lower = (int)low_ord;
    *out_upper = (int)high_ord;
    return true;
}

// VM 2.0 Phase 4e/4f: several opcode handlers below build a stack-local
// "temp_wrapper" Value whose ArrayObj aliases a raw pointer (a Pascal
// pointer-to-array-type dereference) as array storage without taking
// ownership of it -- the elements/raw buffer belongs to whatever the
// pointer points at, not to temp_wrapper. These two helpers keep that
// lifecycle centralized: init gives temp_wrapper a real (but empty)
// ArrayObj so the ARRAY_*/AS_ARRAY* macros are safe to use on it from the
// start (avoiding the chicken-and-egg NULL-deref those macros would hit on
// an uninitialized wrapper), and free tears down only what temp_wrapper
// itself owns (the wrapper struct and the bounds arrays this code mallocs)
// -- never the aliased elements/raw buffer, and never via
// pscalObjRelease/arrayObjDestroy, which would wrongly try to free/
// freeValue the borrowed storage as if temp_wrapper owned it.
static void vmInitArrayIndexWrapper(Value* temp_wrapper) {
    memset(temp_wrapper, 0, sizeof(Value));
    pscalArrayEnsureObj(temp_wrapper);
}

static void vmFreeArrayIndexWrapper(Value* temp_wrapper) {
    ArrayObj *arr = PSCAL_VALUE_PTR(*temp_wrapper, ArrayObj);
    if (!arr) {
        return;
    }
    free(arr->lower_bounds);
    free(arr->upper_bounds);
    free(arr);
    pscalValueSetHeapPtrBits(temp_wrapper, NULL);
}

/* `p^[i]` where p is typed as a pointer to an array type but points at an
 * element (p := @a[k]): the view of the array type starts at that element. It
 * must lie inside the array the pointer holds on to, with the same element
 * layout; anything else would read memory that is not the array. */
static bool vmPointerArrayViewFits(VM* vm, const Value* pointer, Value* view) {
    PointerObj *po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    ArrayObj *owner = po ? po->retained_array : NULL;
    ArrayObj *v = PSCAL_VALUE_PTR(*view, ArrayObj);
    if (!owner || !v || !owner->lower_bounds || !owner->upper_bounds) {
        runtimeError(vm, "Runtime Error: a pointer to an array type does not point into an array.");
        return false;
    }
    long long owner_total = 1;
    for (int d = 0; d < owner->dimensions; d++) {
        long long span = (long long)owner->upper_bounds[d] - owner->lower_bounds[d] + 1;
        owner_total *= span > 0 ? span : 0;
    }
    long long view_total = calculateArrayTotalSize(view);
    size_t width = owner->is_packed ? 1 : sizeof(Value);
    const char *first = owner->is_packed ? (const char *)owner->raw : (const char *)owner->elements;
    const char *at = (const char *)po->address;
    if (v->is_packed != owner->is_packed || v->element_type != owner->element_type ||
        !first || at < first ||
        (size_t)(at - first) % width != 0) {
        runtimeError(vm, "Runtime Error: a pointer to an array type does not point into an array of the same element type.");
        return false;
    }
    long long start = (long long)((size_t)(at - first) / width);
    if (start + view_total > owner_total) {
        runtimeError(vm, "Runtime Error: the array type a pointer points to (%lld elements from element %lld) extends past the end of the array it points into (%lld elements).",
                     view_total, start, owner_total);
        return false;
    }
    return true;
}

/* A pointer to an array type set from an element's address (p := @a[k]): its
 * address lies inside the storage of the array it holds on to, rather than
 * being the address of an array variable. Returns that array type, or NULL. */
static AST* vmPointerArrayViewType(const Value* pointer) {
    AST* base = PTR_BASE_TYPE_NODE(*pointer);
    if (!base || isPointerSentinel(base)) return NULL;
    PointerObj* po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    // Only an address that holds on to an array can be a view: test that
    // before resolving the type by name.
    if (!po || !po->retained_array) return NULL;
    base = vmResolveTypeAlias(base);
    if (!base || isPointerSentinel(base) || base->type != AST_ARRAY_TYPE) {
        return NULL;
    }
    ArrayObj* owner = po->retained_array;
    if (!owner->lower_bounds || !owner->upper_bounds) return NULL;
    /* The array's elements must be the array type's elements: an element
     * that is itself an array (m[1] of an array of arrays) is not a view. */
    if (owner->element_type != vmResolveArrayElementType(base)) return NULL;
    /* With array elements the element types alone cannot tell a view from a
     * plain element address: n[k] of an Int[][][] holds an Int[][] whose
     * elements are arrays too, and storing a whole row there (Aether's
     * `n = n + [a]`) is no view. Only arrays of scalars or records are viewed. */
    if (owner->element_type == TYPE_ARRAY) return NULL;
    size_t width = owner->is_packed ? 1 : sizeof(Value);
    const char* first = owner->is_packed ? (const char*)owner->raw : (const char*)owner->elements;
    const char* at = (const char*)po->address;
    if (!first || at < first || at >= first + (size_t)vmArraySlotTotal(owner) * width) return NULL;
    return base;
}

/* p^ as a whole, for such a pointer: a copy of the array type's elements
 * starting at the addressed element. */
static bool vmLoadPointerArrayView(VM* vm, const Value* pointer, AST* arrayType, Value* out) {
    Value view = makeValueForType(TYPE_ARRAY, arrayType, NULL);
    if (VALUE_TYPE(view) != TYPE_ARRAY || !vmPointerArrayViewFits(vm, pointer, &view)) {
        if (VALUE_TYPE(view) != TYPE_ARRAY) {
            runtimeError(vm, "VM Error: Could not build the array a pointer points to.");
        }
        freeValue(&view);
        return false;
    }
    PointerObj* po = PSCAL_VALUE_PTR(*pointer, PointerObj);
    long long total = calculateArrayTotalSize(&view);
    if (ARRAY_IS_PACKED(view)) {
        /* po->address is a byte address here, never a Value's. */
        memcpy(AS_ARRAY_RAW(view), (const void*)(uintptr_t)po->address, (size_t)total);
    } else {
        const Value* src = (const Value*)po->address;
        for (long long i = 0; i < total; i++) {
            freeValue(&AS_ARRAY(view)[i]);
            AS_ARRAY(view)[i] = makeCopyOfValue(&src[i]);
        }
    }
    *out = view;
    return true;
}

/* p^ := arr for such a pointer: arr's elements are stored from the addressed
 * element on. */
static bool vmStorePointerArrayView(VM* vm, const Value* pointer, AST* arrayType, const Value* value) {
    Value view = makeValueForType(TYPE_ARRAY, arrayType, NULL);
    bool ok = VALUE_TYPE(view) == TYPE_ARRAY && vmPointerArrayViewFits(vm, pointer, &view);
    long long total = ok ? calculateArrayTotalSize(&view) : 0;
    if (ok && (VALUE_TYPE(*value) != TYPE_ARRAY || calculateArrayTotalSize(value) != total ||
               ARRAY_IS_PACKED(*value) != ARRAY_IS_PACKED(view))) {
        runtimeError(vm, "Runtime Error: Cannot assign a value of a different shape to the array a pointer points to.");
        ok = false;
    }
    if (ok) {
        PointerObj* po = PSCAL_VALUE_PTR(*pointer, PointerObj);
        if (ARRAY_IS_PACKED(view)) {
            memmove((void*)(uintptr_t)po->address, AS_ARRAY_RAW(*value), (size_t)total);
        } else {
            Value* dst = (Value*)po->address;
            for (long long i = 0; i < total; i++) {
                Value copy = makeCopyOfValue(&AS_ARRAY(*value)[i]);
                freeValue(&dst[i]);
                dst[i] = copy;
            }
        }
    }
    freeValue(&view);
    return ok;
}

/* Integer overflow wraps in Pascal (two's complement), as in Free Pascal
 * without {$Q+}, and in CLike; everywhere else, and under {$Q+}, it is a
 * runtime error. */
static inline bool vmIntOverflowWraps(const VM* vm) {
    return frontendHasMachineArithmetic() && !(vm && vm->pascal_overflow_checks);
}

/* Free Pascal's Currency (TYPE_CURRENCY, a count of ten-thousandths).
 * An operand of +, -, * or a comparison with a Currency becomes Currency
 * first: an integer exactly, a real rounded to four decimals (ties to even).
 * Returns false (with an error) when it is out of Currency's range. */
static bool vmCurrencyOperand(VM* vm, const Value* v, int64_t* out) {
    VarType t = VALUE_TYPE(*v);
    if (t == TYPE_CURRENCY) {
        *out = (int64_t)v->bits;
        return true;
    }
    if (isIntlikeType(t)) {
        long long n = asI64(*v);
        long long raw;
        if (__builtin_mul_overflow(n, 10000LL, &raw)) {
            runtimeError(vm, "Runtime Error: %lld is out of the Currency range.", n);
            return false;
        }
        *out = (int64_t)raw;
        return true;
    }
    double scaled = (double)AS_REAL(*v) * 10000.0;
    if (!(scaled > -9223372036854775808.0 && scaled < 9223372036854775808.0)) {
        runtimeError(vm, "Runtime Error: %g is out of the Currency range.", (double)AS_REAL(*v));
        return false;
    }
    *out = (int64_t)llrint(scaled);
    return true;
}

static bool vmCurrencyInvolved(const Value* a, const Value* b) {
    return (VALUE_TYPE(*a) == TYPE_CURRENCY && IS_NUMERIC(*b)) ||
           (VALUE_TYPE(*b) == TYPE_CURRENCY && IS_NUMERIC(*a));
}

/* +, - and * with a Currency operand give a Currency, as in Free Pascal; the
 * product of two is truncated to four decimals. / gives a Double, each side
 * converted to a real first. Returns false after reporting an error. */
static bool vmCurrencyArith(VM* vm, int op, const Value* a, const Value* b, Value* out) {
    if (op == DIVIDE) {
        double x = VALUE_TYPE(*a) == TYPE_CURRENCY ? (double)(int64_t)a->bits / 10000.0 : (double)AS_REAL(*a);
        double y = VALUE_TYPE(*b) == TYPE_CURRENCY ? (double)(int64_t)b->bits / 10000.0 : (double)AS_REAL(*b);
        if (y == 0.0) {
            if (!vmPascalRaiseRuntime(vm, "EZeroDivide", "Division by zero", false)) {
                runtimeError(vm, "Runtime Error: Division by zero.");
            }
            return false;
        }
        *out = makeDouble(x / y);
        return true;
    }
    int64_t ra, rb;
    if (!vmCurrencyOperand(vm, a, &ra) || !vmCurrencyOperand(vm, b, &rb)) {
        return false;
    }
    int64_t r = 0;
    bool overflow = false;
    switch (op) {
        case ADD:      overflow = __builtin_add_overflow(ra, rb, &r); break;
        case SUBTRACT: overflow = __builtin_sub_overflow(ra, rb, &r); break;
        case MULTIPLY: {
            __int128 p = (__int128)ra * (__int128)rb / 10000;
            overflow = p > INT64_MAX || p < INT64_MIN;
            r = (int64_t)p;
            break;
        }
        default:
            runtimeError(vm, "Runtime Error: This operator does not apply to Currency.");
            return false;
    }
    if (overflow) {
        runtimeError(vm, "Runtime Error: Currency overflow.");
        return false;
    }
    *out = makeCurrencyRaw(r);
    return true;
}

/* Stores a number into a Currency variable: an integer exactly, a real
 * rounded to four decimals. */
static bool vmStoreCurrency(VM* vm, Value* target, const Value* value) {
    if (!IS_NUMERIC(*value)) {
        runtimeError(vm, "Type mismatch: Cannot assign %s to currency.", varTypeToString(VALUE_TYPE(*value)));
        return false;
    }
    int64_t raw;
    if (!vmCurrencyOperand(vm, value, &raw)) {
        return false;
    }
    __atomic_store_n(&target->bits, (uint64_t)raw, __ATOMIC_RELAXED);
    return true;
}

static bool adjustLocalByDelta(VM* vm, Value* slot, long long delta, const char* opcode_name) {
    if (!slot) {
        runtimeError(vm, "VM Error: %s encountered a null local slot pointer.", opcode_name);
        return false;
    }

    if (VALUE_TYPE(*slot) == TYPE_ENUM) {
        // The EnumObj may be shared by reference count with copies of this
        // local: unshare it before the in-place write.
        valueEnsureUnique(slot);
        long long new_ord = (long long)AS_ENUM(*slot).ordinal + delta;
        AS_ENUM(*slot).ordinal = (int)new_ord;
        SET_INT_VALUE(slot, AS_ENUM(*slot).ordinal);
        return true;
    }

    if (isIntlikeType(VALUE_TYPE(*slot))) {
        // Same check as ADD/SUBTRACT on the GET_LOCAL/CONSTANT/SET_LOCAL
        // sequence this opcode replaces.
        long long new_val;
        if (__builtin_add_overflow(AS_INTEGER(*slot), delta, &new_val)) {
            if (!vmIntOverflowWraps(vm)) {
                runtimeError(vm, "Runtime Error: Integer overflow.");
                return false;
            }
            new_val = (long long)((unsigned long long)AS_INTEGER(*slot) + (unsigned long long)delta);
        }
        switch (VALUE_TYPE(*slot)) {
            case TYPE_BOOLEAN:
                SET_INT_VALUE(slot, (new_val != 0));
                break;
            case TYPE_CHAR:
                SET_CHAR_VALUE(slot, (int)new_val);
                SET_INT_VALUE(slot, AS_CHAR(*slot));
                break;
            case TYPE_UINT8:
            case TYPE_BYTE:
            case TYPE_UINT16:
            case TYPE_WORD:
            case TYPE_UINT32:
            case TYPE_UINT64:
                SET_INT_VALUE(slot, (unsigned long long)new_val);
                break;
            default:
                SET_INT_VALUE(slot, new_val);
                break;
        }
        return true;
    }

    if (isRealType(VALUE_TYPE(*slot))) {
        // As the ADD it stands for: in the variable's own precision.
        switch (VALUE_TYPE(*slot)) {
            case TYPE_FLOAT:  SET_REAL_VALUE(slot, asFlt(*slot) + (float)delta); break;
            case TYPE_DOUBLE: SET_REAL_VALUE(slot, asDbl(*slot) + (double)delta); break;
            default:          SET_REAL_VALUE(slot, asLd(*slot) + (long double)delta); break;
        }
        return true;
    }

    runtimeError(vm, "VM Error: %s requires an ordinal or real local, got %s.",
                 opcode_name, varTypeToString(VALUE_TYPE(*slot)));
    return false;
}

// Reals are computed and compared in double, and an integer beside one is
// made a Double first, as in C and Free Pascal; only an Extended takes long
// double. By way of long double an integer above 2^53 gave other results
// where that is wider than double (Linux) than where it isn't (Apple's
// chips), and on Linux/aarch64 it is software binary128.
static inline bool vmInvolvesExtended(VarType a, VarType b) {
    return a == TYPE_LONG_DOUBLE || b == TYPE_LONG_DOUBLE;
}

static inline Value vmMakeDoubleValue(double d) {
    Value v;
    v.type = TYPE_DOUBLE;
    v.bits = pscalBoxDouble(d);
    return v;
}

static inline Value vmMakeSingleValue(float f) {
    Value v;
    v.type = TYPE_FLOAT;
    v.bits = pscalTagFloat(f);
    return v;
}

// True for the types whose whole payload lives in Value.bits (no heap data).
static inline __attribute__((always_inline)) bool vmTypeIsInlineScalar(VarType type) {
    switch (type) {
        case TYPE_VOID:
        case TYPE_INT32:
        case TYPE_DOUBLE:
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
        case TYPE_BYTE:
        case TYPE_WORD:
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_CURRENCY:
        case TYPE_FLOAT:
        case TYPE_NIL:
            return true;
        default:
            return false;
    }
}

// freeValue for a popped temporary, without the call for a scalar (for
// which freeValue does nothing).
#define VM_FREE_TEMP(v) \
    do { if (!vmTypeIsInlineScalar(VALUE_TYPE(*(v)))) freeValue(v); } while (0)

// copyValueForStack, without the call for a scalar: the same single read of
// the cell and the same answer.
static inline __attribute__((always_inline)) Value vmCopyCellForStack(const Value* cell) {
    Value snapshot = *cell;
    if (vmTypeIsInlineScalar(VALUE_TYPE(snapshot))) return snapshot;
    return copyValueForStack(cell);
}

// Most values the interpreter frees are scalars, which own nothing. Test for
// them here: the out-of-line call was 6% to 13% of the time in compute loops.
static inline void vmFreeValueInline(Value* v) {
    if (v && !vmTypeIsInlineScalar(VALUE_TYPE(*v))) {
        (freeValue)(v);
    }
}
#define freeValue(v) vmFreeValueInline(v)

static void replaceValueCell(Value* target, Value replacement, AST* preserved_base_type) {
    if (!target) {
        return;
    }

    // Same inline scalar type in and out (an Integer variable taking an
    // Integer): only `bits` changes, and one aligned 64-bit store cannot be
    // seen torn, so skip both global locks. Every local store goes through
    // here, and with worker threads those locks serialised the program.
    if (VALUE_TYPE(*target) == VALUE_TYPE(replacement) &&
        vmTypeIsInlineScalar(VALUE_TYPE(replacement))) {
        __atomic_store_n(&target->bits, replacement.bits, __ATOMIC_RELAXED);
        return;
    }

    /* The `*target = replacement` below is a whole-struct copy (Value is
     * far bigger than a machine word), so it is not atomic with respect to
     * a concurrent reader. copyDynamicArraySnapshotValue() (core/utils.c)
     * takes an unsynchronized whole-struct snapshot of exactly this kind of
     * cell -- e.g. a background thread's `Engine^.Matrix := BuildGrid(...)`
     * racing a main-thread read of Engine^.Matrix -- guarded only by
     * dynamic_array_refcount_mutex. Without also taking that same mutex
     * here, the reader can observe a torn header (new dims/bounds paired
     * with the old data pointer, or vice versa), which showed up as
     * intermittent "Array element index out of bounds" crashes. Lock order
     * (value_cell_mutex, then dynamic_array_refcount_mutex) matches the
     * nesting already used by copyValueForStack -> makeCopyOfValue. */
    bool lock = pscalCellLocksNeeded();
    if (lock) {
        pthread_mutex_lock(&value_cell_mutex);
        pthread_mutex_lock(&dynamic_array_refcount_mutex);
    }
    Value old_value = *target;
    *target = replacement;
    if (VALUE_TYPE(*target) == TYPE_POINTER && PTR_BASE_TYPE_NODE(*target) == NULL && preserved_base_type) {
        PTR_BASE_TYPE_NODE(*target) = preserved_base_type;
    }
    if (lock) {
        pthread_mutex_unlock(&dynamic_array_refcount_mutex);
        pthread_mutex_unlock(&value_cell_mutex);
    }
    freeValue(&old_value);
}

// The Pascal exception state (__pas_exc_pending, __pas_exc_message,
// __pas_exc_class) is each VM's own, like `myself`: the slots are only
// recognised here and diverted to vm->pasExc, so a raise in one thread is
// never taken, overwritten or skipped by another thread's try.
static void vmPasExcReset(VM* vm) {
    for (int k = 0; k < 3; k++) freeValue(&vm->pasExc[k]);
    vm->pasExc[0] = makeBoolean(false);
    vm->pasExc[1] = makeString("");
    vm->pasExc[2] = makeString("");
}

static inline Value* vmPasExcCell(VM* vm, int slot) {
    BytecodeChunk* c = vm->chunk;
    if (slot == c->global_pas_exc_pending_slot) return &vm->pasExc[0];
    if (slot == c->global_pas_exc_message_slot) return &vm->pasExc[1];
    if (slot == c->global_pas_exc_class_slot) return &vm->pasExc[2];
    return NULL;
}

// Every local store asks this; it is a plain read of this VM's own flag.
static inline __attribute__((always_inline)) bool vmPasExceptionPending(VM* vm) {
    if (!vm || !vm->chunk || vm->chunk->global_pas_exc_pending_slot < 0) {
        return false;
    }
    return IS_BOOLEAN(vm->pasExc[0]) && AS_BOOLEAN(vm->pasExc[0]);
}

static Value vmLoadThreadMyselfCopy(VM* vm) {
    if (!vm) {
        return makeNil();
    }
    return copyValueForStack(&vm->threadMyself);
}

static void vmStoreThreadMyself(VM* vm, Value value) {
    if (!vm) {
        freeValue(&value);
        return;
    }
    // VM 2.0 Phase 4i: PTR_BASE_TYPE_NODE now requires TYPE_POINTER (the
    // field moved inside PointerObj) -- threadMyself starts life as
    // makeNil() (TYPE_NIL) before any receiver is ever stored, so this
    // must be guarded rather than called unconditionally.
    AST* preserved_base = (VALUE_TYPE(vm->threadMyself) == TYPE_POINTER)
                               ? PTR_BASE_TYPE_NODE(vm->threadMyself)
                               : NULL;
    Value replacement = makeCopyOfValue(&value);
    replaceValueCell(&vm->threadMyself, replacement, preserved_base);
    freeValue(&value);
}

// --- Class method registration helpers ---
void vmRegisterClassMethod(VM* vm, const char* className, uint16_t methodIndex, Symbol* methodSymbol) {
    if (!vm || !vm->procedureTable || !className || !methodSymbol) return;
    char key[256];
    snprintf(key, sizeof(key), "%s::%u", className, methodIndex);
    Symbol* alias = (Symbol*)malloc(sizeof(Symbol));
    if (!alias) return;
    *alias = *methodSymbol;
    alias->name = strdup(key);
    alias->is_alias = true;
    alias->real_symbol = methodSymbol;
    alias->next = NULL;
    hashTableInsert(vm->procedureTable, alias);
}

Symbol* vmFindClassMethod(VM* vm, const char* className, uint16_t methodIndex) {
    if (!vm || !vm->procedureTable || !className) return NULL;
    char key[256];
    snprintf(key, sizeof(key), "%s::%u", className, methodIndex);
    Symbol* sym = hashTableLookup(vm->procedureTable, key);
    if (sym && sym->is_alias && sym->real_symbol) return sym->real_symbol;
    return sym;
}

// --- Threading Helpers ---
typedef enum {
    THREAD_JOB_BYTECODE,
    THREAD_JOB_CALLBACK,
    THREAD_JOB_BUILTIN
} ThreadJobKind;

typedef struct ThreadJob {
    ThreadJobKind kind;
    uint32_t entry;
    BytecodeChunk* chunk;
    int argc;
    Value* args;
    VMThreadCallback callback;
    VMThreadCleanup cleanup;
    void* user_data;
    VmBuiltinFn builtin;
    int builtin_id;
    char* builtin_name;
    VM* parentVm;
    ClosureEnvPayload* closureEnv;
    Symbol* closureSymbol;
#if defined(PSCAL_TARGET_IOS)
    /* The spawner's parameters: they are per thread here, and a worker's code reads them. */
    int paramCount;
    char** paramValues;
    const char* programPath;
    /* Likewise the conventions of the run it belongs to, since a process can hold several. */
    FrontendKind frontendKind;
    int suppressWriteSpacing;
    int uppercaseBooleans;
    bool verboseErrors;
    EffectMask fxDeniedMask;
    PscalRun* run;
    CrtAttributes crt;
#endif
    Thread* assignedThread;
    int assignedThreadId;
    uint32_t assignedGeneration;
    bool assignmentSatisfied;
    bool assignmentConsumed;
    pthread_mutex_t assignmentMutex;
    pthread_cond_t assignmentCond;
    bool assignmentSyncInitialized;
    bool submitOnly;
    char name[THREAD_NAME_MAX];
    struct timespec queuedAt;
    struct ThreadJob* next;
} ThreadJob;

typedef struct ThreadJobQueue {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    ThreadJob* head;
    ThreadJob* tail;
    int pending;
    bool shuttingDown;
} ThreadJobQueue;

typedef struct {
    Thread* thread;
    VM* owner;
    int threadId;
    ThreadJob* initialJob;
    void* streams;  // pscalRuntimeVmShareStreams
} ThreadStartArgs;

static bool vmThreadCaptureUpvaluesForJob(VM* vm, ThreadJob* job);
static bool vmBindUpvaluesThrough(Value** out, const CallFrame* from, const Symbol* proc);
static void vmThreadJobDestroy(ThreadJob* job);
static void vmComputeDeadline(struct timespec* out, long millis);
static void vmReleaseHeldMutexes(VM* vm);
static bool vmThreadStopJob(VM* pool, int threadId, uint32_t generation, bool kill);

// The VM whose threads[] every spawn uses and every thread id names: the
// root of `vm`'s family (a worker VM's threadOwner). Worker VMs' own pools
// stay empty.
static VM* vmThreadPool(VM* vm) {
    return (vm && vm->threadOwner) ? vm->threadOwner : vm;
}

// ---- What the threads of a run share ----
//
// The run's lock is held to change what has no lock of its own: global slots, the text screen, a file's
// record. It is the root VM's, so no other program ever waits for it, and a run with one thread does
// without: only a running thread starts another, so a lone one stays alone until its call is back.

static bool vmRunHasThreads(const VM* vm) {
    return vm->owningThread || atomic_load_explicit(&vm->threadCount, memory_order_relaxed) > 1;
}

// False, without the lock, when this thread is to end. Whoever holds the lock may be writing to a full
// pipe, and end there with a stop or a kill, so this keeps looking.
static bool vmRunLock(VM* vm) {
    if (vm->run_lock_depth == 0 && vmRunHasThreads(vm)) {
        pthread_mutex_t* lock = &vmThreadPool(vm)->runLock;
        for (unsigned turn = 0; pthread_mutex_trylock(lock) != 0; turn++) {
            if (turn < 100) {
                sched_yield();
            } else if (vmCallInterrupted(vm)) {
                return false;
            } else {
                usleep(turn < 200 ? 50 : 1000);
            }
        }
        vm->run_lock_held = true;
    }
    vm->run_lock_depth++;
    return true;
}

static void vmRunUnlock(VM* vm) {
    if (vm->run_lock_depth > 0 && --vm->run_lock_depth == 0 && vm->run_lock_held) {
        vm->run_lock_held = false;
        pthread_mutex_unlock(&vmThreadPool(vm)->runLock);
    }
}

int vmRunLockRelease(VM* vm) {
    int depth = vm ? vm->run_lock_depth : 0;
    if (depth > 0) {
        vm->run_lock_depth = 1;
        vmRunUnlock(vm);
    }
    return depth;
}

void vmRunLockRetake(VM* vm, int depth) {
    if (depth > 0 && vmRunLock(vm)) {
        vm->run_lock_depth = depth;
    }
}

// The VM's loop returns before its next instruction, without a message.
static InterpretResult vmStopHere(VM* vm) {
    vm->runtime_error_raised = true;
    vm->abort_requested = true;
    return INTERPRET_RUNTIME_ERROR;
}

enum { VM_NOT_WAITING, VM_WAITING, VM_WAKING };

bool vmWaitBegin(VM* vm) {
    if (!vm || !vmRunHasThreads(vm)) {
        return true;
    }
    atomic_store(&vm->waiting, VM_WAITING);
    if (!vmIsEnding(vm)) {
        return true;
    }
    vmWaitEnd(vm);
    errno = EINTR;
    return false;
}

void vmWaitEnd(VM* vm) {
    int error = errno;
    while (vm && atomic_load(&vm->waiting) != VM_NOT_WAITING) {
        int seen = VM_WAITING;
        if (!atomic_compare_exchange_strong(&vm->waiting, &seen, VM_NOT_WAITING)) {
            sched_yield();  // vmWake is sending its signal to this thread, which must not end before that
        }
    }
    errno = error;
}

// True once the pool is shutting down (program exit or an interrupt): a
// spawn refused then is not a limit error to report.
static bool vmThreadPoolStopping(VM* vm) {
    VM* pool = vmThreadPool(vm);
    return pool && atomic_load(&pool->shuttingDownWorkers);
}

static ThreadJobQueue* vmThreadJobQueueCreate(void) {
    ThreadJobQueue* queue = (ThreadJobQueue*)calloc(1, sizeof(ThreadJobQueue));
    if (!queue) {
        return NULL;
    }
    pscalWaitLockInit(&queue->mutex);
    pthread_cond_init(&queue->cond, NULL);
    queue->head = NULL;
    queue->tail = NULL;
    queue->pending = 0;
    queue->shuttingDown = false;
    return queue;
}

static void vmThreadJobQueueDestroy(ThreadJobQueue* queue) {
    if (!queue) {
        return;
    }
    pthread_mutex_lock(&queue->mutex);
    queue->shuttingDown = true;
    pthread_cond_broadcast(&queue->cond);
    ThreadJob* job = queue->head;
    queue->head = queue->tail = NULL;
    queue->pending = 0;
    pthread_mutex_unlock(&queue->mutex);
    while (job) {
        ThreadJob* next = job->next;
        vmThreadJobDestroy(job);
        job = next;
    }
    pthread_mutex_destroy(&queue->mutex);
    pthread_cond_destroy(&queue->cond);
    free(queue);
}

static void vmThreadMetricsReset(ThreadMetrics* metrics) {
    if (!metrics) {
        return;
    }
    memset(metrics, 0, sizeof(ThreadMetrics));
    metrics->start.valid = false;
    metrics->end.valid = false;
}

static size_t vmThreadConvertRssToBytes(long rss) {
#if defined(__APPLE__) && defined(__MACH__)
    return rss < 0 ? 0 : (size_t)rss;
#else
    return rss < 0 ? 0 : (size_t)rss * 1024u;
#endif
}

static void vmThreadMetricsCapture(ThreadMetricsSample* sample) {
    if (!sample) {
        return;
    }
    struct timespec cpuTime;
    bool success = false;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpuTime) == 0) {
        sample->cpuTime = cpuTime;
        success = true;
    } else {
        memset(&sample->cpuTime, 0, sizeof(struct timespec));
    }

    struct rusage usage;
#ifdef RUSAGE_THREAD
    if (getrusage(RUSAGE_THREAD, &usage) == 0) {
#else
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
#endif
        sample->usage = usage;
        sample->rssBytes = vmThreadConvertRssToBytes(usage.ru_maxrss);
        success = true;
    } else {
        memset(&sample->usage, 0, sizeof(struct rusage));
        sample->rssBytes = 0;
    }

    sample->valid = success;
}

static void vmThreadJobDestroy(ThreadJob* job) {
    if (!job) {
        return;
    }
    if (job->assignmentSyncInitialized) {
        pthread_mutex_destroy(&job->assignmentMutex);
        pthread_cond_destroy(&job->assignmentCond);
        job->assignmentSyncInitialized = false;
    }
    if (job->closureEnv) {
        releaseClosureEnv(job->closureEnv);
        job->closureEnv = NULL;
    }
    if (job->args) {
        for (int i = 0; i < job->argc; ++i) {
            freeValue(&job->args[i]);
        }
        free(job->args);
    }
#if defined(PSCAL_TARGET_IOS)
    pscalRunDrop(job->run);
#endif
    free(job->builtin_name);
    free(job);
}

// A worker must not free a job until the creator that spawned/queued it has
// finished reading job->assignedThread/assignedThreadId back out of it: for
// the queue-reuse path (createThreadJob's "push" branch) that read happens
// asynchronously, racing against how fast the worker can pick up, run, and
// tear down a (possibly trivial/instant) job. Freeing the job as soon as it
// finishes -- without this handshake -- destroys assignmentMutex/Cond out
// from under a creator that hasn't started (or is mid-) waiting on them,
// which is a use-after-free that manifests as the creator hanging forever
// on a condvar nobody will ever signal again. Call this instead of
// vmThreadJobDestroy() at every worker-side teardown point.
static void vmThreadJobAwaitConsumedAndDestroy(ThreadJob* job) {
    if (!job) {
        return;
    }
    if (job->assignmentSyncInitialized) {
        pthread_mutex_lock(&job->assignmentMutex);
        while (!job->assignmentConsumed) {
            pscalCondWait(&job->assignmentCond, &job->assignmentMutex, NULL);
        }
        pthread_mutex_unlock(&job->assignmentMutex);
    }
    vmThreadJobDestroy(job);
}

static bool vmThreadJobQueuePush(ThreadJobQueue* queue, ThreadJob* job) {
    if (!queue || !job) {
        return false;
    }
    pthread_mutex_lock(&queue->mutex);
    if (queue->shuttingDown) {
        pthread_mutex_unlock(&queue->mutex);
        return false;
    }
    job->next = NULL;
    if (!queue->head) {
        queue->head = queue->tail = job;
    } else {
        queue->tail->next = job;
        queue->tail = job;
    }
    queue->pending++;
    pthread_cond_broadcast(&queue->cond);
    pthread_mutex_unlock(&queue->mutex);
    return true;
}

static ThreadJob* vmThreadJobQueuePop(ThreadJobQueue* queue,
                                     atomic_bool* shuttingDownFlag,
                                     Thread* thread) {
    if (!queue) {
        return NULL;
    }
    pthread_mutex_lock(&queue->mutex);
    for (;;) {
        if (queue->shuttingDown) {
            pthread_mutex_unlock(&queue->mutex);
            return NULL;
        }
        // Only a kill retires an idle worker. A cancel names a job, and an
        // idle worker has none: a cancel that arrived after the job finished
        // used to retire the worker here although vmThreadReleaseForReuse had
        // already counted it as available, so the next spawn queued a job no
        // worker would ever take.
        if (thread && atomic_load(&thread->killRequested)) {
            pthread_mutex_unlock(&queue->mutex);
            return NULL;
        }
        if (queue->head) {
            ThreadJob* job = queue->head;
            queue->head = job->next;
            if (!queue->head) {
                queue->tail = NULL;
            }
            queue->pending--;
            job->next = NULL;
            pthread_mutex_unlock(&queue->mutex);
            return job;
        }
        pscalCondWait(&queue->cond, &queue->mutex, NULL);
        if (shuttingDownFlag && atomic_load(shuttingDownFlag)) {
            queue->shuttingDown = true;
        }
    }
}

static void vmThreadJobQueueWake(ThreadJobQueue* queue) {
    if (!queue) {
        return;
    }
    pthread_mutex_lock(&queue->mutex);
    pthread_cond_broadcast(&queue->cond);
    pthread_mutex_unlock(&queue->mutex);
}

// Takes `job` back out of the queue if no worker has popped it yet. True when
// it was still queued: the caller owns the job again and must destroy it.
static bool vmThreadJobQueueRemove(ThreadJobQueue* queue, ThreadJob* job) {
    if (!queue || !job) {
        return false;
    }
    bool found = false;
    pthread_mutex_lock(&queue->mutex);
    ThreadJob* prev = NULL;
    for (ThreadJob* cur = queue->head; cur; prev = cur, cur = cur->next) {
        if (cur != job) {
            continue;
        }
        if (prev) {
            prev->next = cur->next;
        } else {
            queue->head = cur->next;
        }
        if (queue->tail == cur) {
            queue->tail = prev;
        }
        queue->pending--;
        cur->next = NULL;
        found = true;
        break;
    }
    pthread_mutex_unlock(&queue->mutex);
    return found;
}

// VM 2.0 Phase 2a's per-call-site global-access cache helpers
// (vmGetCachedGlobalSymbol/vmCacheGlobalSymbolLocked) were removed in
// Phase 2b: GET_GLOBAL/SET_GLOBAL and their 16-bit variants, the only
// opcodes that ever carried a cache_id, are retired (opcodes.def
// 0x22/0x23/0x25/0x26). chunk->cache_count/chunk->caches/CacheSlot
// themselves are NOT removed -- they remain live infrastructure reserved
// for a future Phase 8 quickening state machine (bytecode.h's CacheSlot
// doc comment) -- but nothing populates or reads them for new chunks now,
// since cache_count is always 0 for anything compiled post-2b.

static ThreadJob* vmThreadJobCreate(VM* vm,
                                    ThreadJobKind kind,
                                    BytecodeChunk* chunk,
                                    uint32_t entry,
                                    ClosureEnvPayload* closureEnv,
                                    Symbol* closureSymbol,
                                    int argc,
                                    const Value* argv,
                                    VMThreadCallback callback,
                                    VMThreadCleanup cleanup,
                                    void* user_data,
                                    VmBuiltinFn builtin,
                                    int builtin_id,
                                    const char* builtin_name,
                                    bool submitOnly,
                                    const char* explicitName) {
    (void)vm;
    ThreadJob* job = (ThreadJob*)calloc(1, sizeof(ThreadJob));
    if (!job) {
        return NULL;
    }
    job->kind = kind;
    job->chunk = chunk;
    job->entry = entry;
    job->argc = 0;
    job->args = NULL;
    job->callback = callback;
    job->cleanup = cleanup;
    job->user_data = user_data;
    job->builtin = builtin;
    job->builtin_id = builtin_id;
    job->builtin_name = builtin_name ? strdup(builtin_name) : NULL;
    job->parentVm = vm;
#if defined(PSCAL_TARGET_IOS)
    job->paramCount = gParamCount;
    job->paramValues = gParamValues;
    job->programPath = gProgramPath;
    job->frontendKind = frontendGetKind();
    job->suppressWriteSpacing = gSuppressWriteSpacing;
    job->uppercaseBooleans = gUppercaseBooleans;
    job->verboseErrors = s_vmVerboseErrors;
    job->fxDeniedMask = pscalFxGetDeniedMask();
    job->run = pscalRunHold();
    crtAttributesCapture(&job->crt);
#endif
    job->closureEnv = NULL;
    job->closureSymbol = closureSymbol;
    job->assignedThread = NULL;
    job->assignedThreadId = -1;
    job->assignmentSatisfied = false;
    job->assignmentConsumed = false;
    job->assignmentSyncInitialized = false;
    job->submitOnly = submitOnly;
    job->next = NULL;
    clock_gettime(CLOCK_REALTIME, &job->queuedAt);

    if (pscalWaitLockInit(&job->assignmentMutex) == 0 &&
        pthread_cond_init(&job->assignmentCond, NULL) == 0) {
        job->assignmentSyncInitialized = true;
    }

    if (!job->assignmentSyncInitialized) {
        vmThreadJobDestroy(job);
        return NULL;
    }

    if (closureEnv) {
        job->closureEnv = closureEnv;
        retainClosureEnv(job->closureEnv);
    }

    if (argc > 0 && argv) {
        job->args = (Value*)calloc(argc, sizeof(Value));
        if (!job->args) {
            vmThreadJobDestroy(job);
            return NULL;
        }
        for (int i = 0; i < argc; ++i) {
            job->args[i] = makeCopyOfValue(&argv[i]);
        }
        job->argc = argc;
    }

    if (explicitName && explicitName[0] != '\0') {
        strncpy(job->name, explicitName, sizeof(job->name) - 1);
        job->name[sizeof(job->name) - 1] = '\0';
    } else if (builtin_name) {
        strncpy(job->name, builtin_name, sizeof(job->name) - 1);
        job->name[sizeof(job->name) - 1] = '\0';
    } else {
        snprintf(job->name, sizeof(job->name), "thread-%d", builtin_id >= 0 ? builtin_id : 0);
    }

    if (!vmThreadCaptureUpvaluesForJob(vm, job)) {
        vmThreadJobDestroy(job);
        return NULL;
    }

    return job;
}

// Forward declarations for helpers used by threadStart.
static inline void push(VM* vm, Value value);
static Symbol* findProcedureByAddress(HashTable* table, uint32_t address);
static void vmPopulateProcedureAddressCache(VM* vm);
static Symbol* vmGetProcedureByAddress(VM* vm, uint32_t address);

// A routine's parameters, as the compiler laid them out: its declaration's
// children are parameter groups (`a, b: Real` is one AST_VAR_DECL naming two
// parameters), and Symbol.arity is the total. -1 when unknown.
static int vmProcParamCount(const Symbol* proc) {
    if (!proc) {
        return -1;
    }
    if (proc->arity > 0) {
        return proc->arity;
    }
    if (!proc->type_def) {
        return -1;
    }
    int count = 0;
    for (int i = 0; i < proc->type_def->child_count; i++) {
        AST* group = proc->type_def->children[i];
        if (group && group->type == AST_VAR_DECL) {
            count += group->child_count > 0 ? group->child_count : 1;
        }
    }
    return count;
}

// The declaration group of parameter `index` (its var_type is the
// parameter's type), or NULL.
static AST* vmProcParamDecl(const Symbol* proc, int index) {
    if (!proc || !proc->type_def || index < 0) {
        return NULL;
    }
    int seen = 0;
    for (int i = 0; i < proc->type_def->child_count; i++) {
        AST* group = proc->type_def->children[i];
        if (!group || group->type != AST_VAR_DECL) {
            continue;
        }
        int names = group->child_count > 0 ? group->child_count : 1;
        if (index < seen + names) {
            return group;
        }
        seen += names;
    }
    return NULL;
}

// --- Captured variables that outlive their frame ---
//
// A closure, or a thread running a nested routine, captures a variable by
// pointing at it: while the frame that owns the variable is live,
// env->slots[i] is that frame's stack slot and writes on either side are
// shared. Such an env is registered with the VM whose stack it points into.
// When a frame returns, every registered slot at or above the frame's base
// is closed: its value moves into a ClosureCell (one per stack slot, however
// many closures captured it) and each env points at the cell instead.
// Without this a closure passed to a routine that kept it (in a global, a
// list, a thread) went on pointing at the dead slot: it read whatever the
// next call left there and wrote into another frame's locals.
//
// Only the owning VM's stack is covered: a closure created on a worker
// thread that captures, through an upvalue, a variable on the spawning
// thread's stack still points straight at that slot.
typedef struct VmOpenCapture {
    ClosureEnvPayload* env;  // retained while registered
    Value* high;             // highest slot of this VM's stack env points at
} VmOpenCapture;

static inline bool vmStackHolds(const VM* vm, const Value* p) {
    return vm->stack && p >= vm->stack && p < vm->stack + vm->stackReservedValues;
}

// The cell `target` is the value of, if a closure frame on this VM's call
// stack holds one: a closure that captures an upvalue of a closed closure
// shares its cell (and keeps it alive) instead of pointing into it.
typedef struct VmBoxedLocal {
    Value* slot;
    ClosureCell* cell;
} VmBoxedLocal;

static ClosureCell* vmFindCaptureCell(VM* vm, const Value* target) {
    for (int b = vm->boxedLocalCount - 1; b >= 0; --b) {
        if (&vm->boxedLocals[b].cell->value == target) {
            return vm->boxedLocals[b].cell;
        }
    }
    for (int fi = vm->frameCount - 1; fi >= 0; --fi) {
        ClosureEnvPayload* env = vm->frames[fi].closureEnv;
        if (!env || !env->cells) {
            continue;
        }
        for (uint16_t i = 0; i < env->slot_count; ++i) {
            if (env->cells[i] && &env->cells[i]->value == target) {
                return env->cells[i];
            }
        }
    }
    return NULL;
}

// The VM, among those that spawned this worker's job (directly or not),
// whose stack holds `target`, when this VM reached it through a slot of a
// closure it runs that is still open (that VM has not closed it, so the
// frame is live). NULL otherwise.
static VM* vmForeignCaptureHolder(VM* vm, const Value* target, ClosureEnvPayload** src_env,
                                  uint16_t* src_index) {
    if (!vm->spawnerVm) {
        return NULL;
    }
    bool open = false;
    for (int fi = vm->frameCount - 1; fi >= 0 && !open; --fi) {
        ClosureEnvPayload* env = vm->frames[fi].closureEnv;
        if (!env) {
            continue;
        }
        for (uint16_t i = 0; i < env->slot_count && !open; ++i) {
            open = (!env->cells || !env->cells[i]) &&
                   __atomic_load_n(&env->slots[i], __ATOMIC_ACQUIRE) == target;
            if (open) {
                *src_env = env;
                *src_index = i;
            }
        }
    }
    if (!open) {
        return NULL;
    }
    int hops = 0;
    for (VM* v = vm->spawnerVm; v && v != vm && hops < 64; v = v->spawnerVm, ++hops) {
        if (vmStackHolds(v, target)) {
            return v;
        }
    }
    return NULL;
}

// The VMs whose stacks a closure env being built points into.
typedef struct {
    uint16_t slot;              // slot of the env being built
    ClosureEnvPayload* src;     // the running closure's env it was reached through
    uint16_t src_index;
    VM* holder;                 // the VM whose stack it points into
} VmForeignBinding;

typedef struct {
    VM* vms[8];
    int count;
    VmForeignBinding foreign[16];
    int foreign_count;
} VmCaptureHolders;

static void vmNoteCaptureHolder(VmCaptureHolders* holders, VM* holder) {
    if (!holder) {
        return;
    }
    for (int i = 0; i < holders->count; ++i) {
        if (holders->vms[i] == holder) {
            return;
        }
    }
    if (holders->count < (int)(sizeof(holders->vms) / sizeof(holders->vms[0]))) {
        holders->vms[holders->count++] = holder;
    }
}

// Binds slot `index` of a closure env being built to `target`: a slot of
// this VM's stack, or of the stack of a VM that spawned this one's job
// (noted in `holders`: register the env with them afterwards,
// vmRegisterCaptureHolders), the cell of an enclosing closure, or anything
// else (a var parameter's referent off the stack), which is used as is.
static void vmBindCapturedSlot(VM* vm, ClosureEnvPayload* env, uint16_t index, Value* target,
                               VmCaptureHolders* holders) {
    env->slots[index] = target;
    if (vmStackHolds(vm, target)) {
        vmNoteCaptureHolder(holders, vm);
        return;
    }
    ClosureCell* cell = vmFindCaptureCell(vm, target);
    if (cell) {
        closureEnvBindCell(env, index, cell);
        return;
    }
    ClosureEnvPayload* src = NULL;
    uint16_t src_index = 0;
    VM* holder = vmForeignCaptureHolder(vm, target, &src, &src_index);
    if (!holder) {
        /* The pointer was read from a closure this VM runs before the
         * thread owning that stack closed the slot: that closure now holds
         * the cell the slot moved into. */
        for (int fi = vm->frameCount - 1; fi >= 0 && !holder; --fi) {
            ClosureEnvPayload* fenv = vm->frames[fi].closureEnv;
            for (uint16_t i = 0; fenv && fenv->cells && i < fenv->slot_count; ++i) {
                ClosureCell* c = fenv->cells[i];
                if (c && c->origin == target) {
                    closureEnvBindCell(env, index, c);
                    return;
                }
            }
        }
    }
    vmNoteCaptureHolder(holders, holder);
    if (holder && holders->foreign_count < (int)(sizeof(holders->foreign) / sizeof(holders->foreign[0]))) {
        VmForeignBinding* b = &holders->foreign[holders->foreign_count++];
        b->slot = index;
        b->src = src;
        b->src_index = src_index;
        b->holder = holder;
    }
}

static Value* vmOpenCaptureHigh(const VM* vm, const ClosureEnvPayload* env) {
    Value* high = NULL;
    for (uint16_t i = 0; i < env->slot_count; ++i) {
        Value* slot = env->slots[i];
        if ((!env->cells || !env->cells[i]) && vmStackHolds(vm, slot) && slot > high) {
            high = slot;
        }
    }
    return high;
}

// Drops the entries nothing but the registry still references.
static void vmPruneOpenCaptures(VM* vm) {
    int kept = 0;
    Value* high = NULL;
    for (int i = 0; i < vm->openCaptureCount; ++i) {
        VmOpenCapture entry = vm->openCaptures[i];
        if (atomic_load_explicit(&entry.env->header.refcount, memory_order_acquire) <= 1) {
            releaseClosureEnv(entry.env);
            continue;
        }
        if (entry.high > high) {
            high = entry.high;
        }
        vm->openCaptures[kept++] = entry;
    }
    vm->openCaptureCount = kept;
    vm->openCaptureHigh = high;
}

static void vmRegisterOpenCapture(VM* vm, ClosureEnvPayload* env) {
    Value* high = vmOpenCaptureHigh(vm, env);
    if (!high) {
        return;
    }
    if (vm->openCaptureCount == vm->openCaptureCapacity) {
        vmPruneOpenCaptures(vm);
    }
    if (vm->openCaptureCount == vm->openCaptureCapacity) {
        int cap = vm->openCaptureCapacity ? vm->openCaptureCapacity * 2 : 16;
        VmOpenCapture* grown = (VmOpenCapture*)realloc(vm->openCaptures, (size_t)cap * sizeof(VmOpenCapture));
        if (!grown) {
            fprintf(stderr, "Fatal VM Error: Out of memory tracking closure captures.\n");
            EXIT_FAILURE_HANDLER();
        }
        vm->openCaptures = grown;
        vm->openCaptureCapacity = cap;
    }
    retainClosureEnv(env);
    vm->openCaptures[vm->openCaptureCount].env = env;
    vm->openCaptures[vm->openCaptureCount].high = high;
    vm->openCaptureCount++;
    if (high > vm->openCaptureHigh) {
        vm->openCaptureHigh = high;
    }
}

// Hands `env` to `holder`, another thread's VM whose stack it points into,
// to be closed with that VM's own captures.
static void vmPostForeignCaptureLocked(VM* holder, ClosureEnvPayload* env) {
    if (holder->foreignCaptureCount == holder->foreignCaptureCapacity) {
        int cap = holder->foreignCaptureCapacity ? holder->foreignCaptureCapacity * 2 : 8;
        ClosureEnvPayload** grown = (ClosureEnvPayload**)realloc(holder->foreignCaptures,
                                                                 (size_t)cap * sizeof(ClosureEnvPayload*));
        if (!grown) {
            fprintf(stderr, "Fatal VM Error: Out of memory tracking closure captures.\n");
            EXIT_FAILURE_HANDLER();
        }
        holder->foreignCaptures = grown;
        holder->foreignCaptureCapacity = cap;
    }
    retainClosureEnv(env);
    holder->foreignCaptures[holder->foreignCaptureCount++] = env;
    atomic_store_explicit(&holder->foreignCapturePending, true, memory_order_relaxed);
}

// The caller holds vm->foreignCaptureLock.
static void vmAdoptForeignCapturesLocked(VM* vm) {
    ClosureEnvPayload** posted = vm->foreignCaptures;
    int count = vm->foreignCaptureCount;
    vm->foreignCaptures = NULL;
    vm->foreignCaptureCount = 0;
    vm->foreignCaptureCapacity = 0;
    atomic_store_explicit(&vm->foreignCapturePending, false, memory_order_relaxed);
    for (int i = 0; i < count; ++i) {
        vmRegisterOpenCapture(vm, posted[i]);
        releaseClosureEnv(posted[i]);
    }
    free(posted);
}

// A slot of another thread's stack, reached through a closure this VM runs,
// is handed to that thread's VM to close. Its VM closes under its
// foreignCaptureLock (vmCloseCaptures), so under the same lock this either
// finds the slot already closed (the closure it came through has the cell
// now: share it) or posts the env before the close, which then takes it.
// Checked and posted apart, a close in between left the env pointing into
// a released frame (a grandchild closure's write went astray).
static void vmRegisterCaptureHolders(VM* vm, ClosureEnvPayload* env, const VmCaptureHolders* holders) {
    for (int i = 0; i < holders->count; ++i) {
        VM* holder = holders->vms[i];
        if (holder == vm) {
            vmRegisterOpenCapture(vm, env);
            continue;
        }
        pthread_mutex_lock(&holder->foreignCaptureLock);
        for (int b = 0; b < holders->foreign_count; ++b) {
            const VmForeignBinding* fb = &holders->foreign[b];
            if (fb->holder != holder || !fb->src) continue;
            ClosureCell* cell = fb->src->cells ? fb->src->cells[fb->src_index] : NULL;
            if (cell && (!env->cells || !env->cells[fb->slot])) {
                closureEnvBindCell(env, fb->slot, cell);
            }
        }
        if (vmOpenCaptureHigh(holder, env)) {
            vmPostForeignCaptureLocked(holder, env);
        }
        pthread_mutex_unlock(&holder->foreignCaptureLock);
    }
}

// The flag only says to look: the posted envs are read under the lock.
static inline bool vmCapturesToClose(VM* vm) {
    return vm->openCaptureCount > 0 || vm->boxedLocalCount > 0 ||
           atomic_load_explicit(&vm->foreignCapturePending, memory_order_relaxed);
}

// A value that leaves the stack for another place takes no shared storage
// along: a variable's is shared with values on the stack only (vmOwnSharedCell).
static void vmOwnLeavingValue(Value* value) {
    if (VALUE_TYPE(*value) == TYPE_RECORD || VALUE_TYPE(*value) == TYPE_ARRAY) valueEnsureUnique(value);
}

typedef struct {
    Value* slot;
    ClosureCell* cell;
} VmClosedSlot;

// Closes every registered capture of a stack slot at or above `base`, which
// is about to be released.
static void vmCloseCapturesLocked(VM* vm, Value* base);

static void vmCloseCaptures(VM* vm, Value* base) {
    // Workers post envs that point into this stack under this lock
    // (vmRegisterCaptureHolders): hold it while closing, so a post is
    // either taken by this close or sees its result.
    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&vm->foreignCaptureLock);
    if (atomic_load_explicit(&vm->foreignCapturePending, memory_order_relaxed)) {
        vmAdoptForeignCapturesLocked(vm);
    }
    vmCloseCapturesLocked(vm, base);
    if (lock) pthread_mutex_unlock(&vm->foreignCaptureLock);
    // The returning frames' boxed locals: the closures that captured them
    // keep their own references.
    int kept = 0;
    for (int b = 0; b < vm->boxedLocalCount; b++) {
        VmBoxedLocal entry = vm->boxedLocals[b];
        if (entry.slot >= base) {
            *entry.slot = makeNil();
            closureCellRelease(entry.cell);
        } else {
            vm->boxedLocals[kept++] = entry;
        }
    }
    vm->boxedLocalCount = kept;
}


static void vmCloseCapturesLocked(VM* vm, Value* base) {
    if (vm->openCaptureCount == 0 || vm->openCaptureHigh < base) {
        return;
    }
    VmClosedSlot* closed = NULL;
    int closed_count = 0;
    int closed_cap = 0;
    int kept = 0;
    Value* high = NULL;
    for (int i = 0; i < vm->openCaptureCount; ++i) {
        VmOpenCapture entry = vm->openCaptures[i];
        if (entry.high < base) {
            if (entry.high > high) {
                high = entry.high;
            }
            vm->openCaptures[kept++] = entry;
            continue;
        }
        ClosureEnvPayload* env = entry.env;
        if (atomic_load_explicit(&env->header.refcount, memory_order_acquire) <= 1) {
            // Nothing else can reach this closure any more.
            releaseClosureEnv(env);
            continue;
        }
        for (uint16_t s = 0; s < env->slot_count; ++s) {
            Value* slot = env->slots[s];
            if ((env->cells && env->cells[s]) || slot < base || !vmStackHolds(vm, slot)) {
                continue;
            }
            ClosureCell* cell = NULL;
            for (int c = 0; c < closed_count; ++c) {
                if (closed[c].slot == slot) {
                    cell = closed[c].cell;
                    break;
                }
            }
            if (!cell) {
                if (closed_count == closed_cap) {
                    closed_cap = closed_cap ? closed_cap * 2 : 8;
                    VmClosedSlot* grown = (VmClosedSlot*)realloc(closed, (size_t)closed_cap * sizeof(VmClosedSlot));
                    if (!grown) {
                        fprintf(stderr, "Fatal VM Error: Out of memory closing closure captures.\n");
                        EXIT_FAILURE_HANDLER();
                    }
                    closed = grown;
                }
                // The frame is going away: move the value rather than copy it.
                // The slot is cleared only once every env sharing it points
                // at the cell (below): a worker thread running one of these
                // closures reads through env->slots, and in between it would
                // read nil.
                vmOwnLeavingValue(slot);
                cell = closureCellCreate(*slot);
                cell->origin = slot;
                closed[closed_count].slot = slot;
                closed[closed_count].cell = cell;
                closed_count++;
            }
            closureEnvBindCell(env, s, cell);
        }
        Value* rest = vmOpenCaptureHigh(vm, env);
        if (!rest) {
            releaseClosureEnv(env);
            continue;
        }
        entry.high = rest;
        if (rest > high) {
            high = rest;
        }
        vm->openCaptures[kept++] = entry;
    }
    vm->openCaptureCount = kept;
    vm->openCaptureHigh = high;
    for (int c = 0; c < closed_count; ++c) {
        *closed[c].slot = makeNil();  // moved into the cell above
        closureCellRelease(closed[c].cell);
    }
    free(closed);
}

static bool vmThreadCaptureUpvaluesForJob(VM* vm, ThreadJob* job) {
    if (!vm || !job || job->kind != THREAD_JOB_BYTECODE) {
        return true;
    }

    if (job->closureEnv) {
        return true;
    }

    Symbol* proc_symbol = vmGetProcedureByAddress(vm, job->entry);
    if (!proc_symbol || proc_symbol->upvalue_count == 0) {
        return true;
    }

    const char* proc_name = proc_symbol->name ? proc_symbol->name : "<anonymous>";
    CallFrame* parent_frame = NULL;

    if (proc_symbol->enclosing) {
        for (int fi = vm->frameCount - 1; fi >= 0 && !parent_frame; --fi) {
            CallFrame* candidate = &vm->frames[fi];
            Symbol* frame_symbol = candidate->function_symbol;
            while (frame_symbol) {
                if (frame_symbol == proc_symbol->enclosing) {
                    parent_frame = candidate;
                    break;
                }
                frame_symbol = frame_symbol->enclosing;
            }
        }
    } else if (vm->frameCount > 0) {
        parent_frame = &vm->frames[vm->frameCount - 1];
    }

    if (!parent_frame) {
        runtimeError(vm, "VM Error: Cannot spawn nested procedure '%s' without active parent frame.", pscalPlainName(proc_name));
        return false;
    }

    // The frame found may belong to a routine nested in the enclosing one
    // (a sibling spawning it): its slots are not the enclosing routine's,
    // so the variables come through its upvalues, as for a call, or, from
    // bytecode that lacks those captures, the nearest frame of the
    // enclosing routine itself.
    Value* through[256];
    bool use_through = proc_symbol->enclosing && parent_frame->function_symbol != proc_symbol->enclosing;
    if (use_through && !vmBindUpvaluesThrough(through, parent_frame, proc_symbol)) {
        use_through = false;
        parent_frame = NULL;
        for (int fi = vm->frameCount - 1; fi >= 0 && !parent_frame; --fi) {
            if (vm->frames[fi].function_symbol == proc_symbol->enclosing) {
                parent_frame = &vm->frames[fi];
            }
        }
        if (!parent_frame) {
            runtimeError(vm, "VM Error: Cannot spawn nested procedure '%s' without active parent frame.", pscalPlainName(proc_name));
            return false;
        }
    }

    // The thread runs the routine as a closure over the parent's variables,
    // registered like any other so that they survive the parent's return.
    ClosureEnvPayload* env = createClosureEnv((uint16_t)proc_symbol->upvalue_count, TYPE_CLOSURE);
    env->symbol = proc_symbol;
    VmCaptureHolders holders = {{NULL}, 0, {{0}}, 0};

    for (int i = 0; i < proc_symbol->upvalue_count; ++i) {
        Value* slot_ptr = NULL;
        if (use_through) {
            slot_ptr = through[i];
        } else if (proc_symbol->upvalues[i].isLocal) {
            uint16_t slot_index = proc_symbol->upvalues[i].index;
            if (parent_frame->slots && slot_index < parent_frame->slotCount) {
                slot_ptr = parent_frame->slots + slot_index;
                if (proc_symbol->upvalues[i].is_ref && VALUE_TYPE(*slot_ptr) == TYPE_POINTER &&
                    AS_POINTER(*slot_ptr)) {
                    slot_ptr = (Value*)AS_POINTER(*slot_ptr);  // a boxed local's cell
                }
            }
        } else if (parent_frame->upvalues) {
            uint8_t up_index = proc_symbol->upvalues[i].index;
            if (up_index < parent_frame->upvalue_count) {
                slot_ptr = parent_frame->upvalues[up_index];
            }
        }

        if (!slot_ptr) {
            runtimeError(vm, "VM Error: Failed to capture lexical variable for thread spawn of '%s'.", pscalPlainName(proc_name));
            releaseClosureEnv(env);
            return false;
        }

        vmBindCapturedSlot(vm, env, (uint16_t)i, slot_ptr, &holders);
    }

    vmRegisterCaptureHolders(vm, env, &holders);
    job->closureEnv = env;  // the job takes createClosureEnv's reference
    return true;
}

static void vmThreadAssignInternalName(Thread* thread, int threadId, const char* requestedName) {
    if (!thread) {
        return;
    }
    if (requestedName && requestedName[0] != '\0') {
        strncpy(thread->name, requestedName, sizeof(thread->name) - 1);
        thread->name[sizeof(thread->name) - 1] = '\0';
    } else {
        snprintf(thread->name, sizeof(thread->name), "worker-%d", threadId);
    }
}

static bool vmThreadPrepareWorkerVm(Thread* thread, VM* owner, ThreadJob* job, int threadId) {
    if (!thread || !owner) {
        return false;
    }
    if (!thread->vm) {
        VM* fresh = (VM*)calloc(1, sizeof(VM));
        if (!fresh) {
            return false;
        }
        initVM(fresh);
#ifdef SUPPRESS_EXIT
        pscalRunOnVm(fresh);  // a builtin run as a task has no interpretBytecode to say so
#endif
        // Published under stateMutex: vmThreadRequestStop reads thread->vm
        // from other threads.
        pthread_mutex_lock(&thread->stateMutex);
        thread->vm = fresh;
        thread->ownsVm = true;
        pthread_mutex_unlock(&thread->stateMutex);
    }

    vmResetExecutionState(thread->vm);

    VM* sourceVm = job && job->parentVm ? job->parentVm : owner;
    if (sourceVm) {
        thread->vm->vmGlobalSymbols = sourceVm->vmGlobalSymbols;
        thread->vm->vmConstGlobalSymbols = sourceVm->vmConstGlobalSymbols;
        thread->vm->procedureTable = sourceVm->procedureTable;
        memcpy(thread->vm->host_functions, sourceVm->host_functions, sizeof(sourceVm->host_functions));
        thread->vm->chunk = (job && job->chunk) ? job->chunk : sourceVm->chunk;
        thread->vm->mutexOwner = sourceVm->mutexOwner ? sourceVm->mutexOwner : sourceVm;
        thread->vm->mutexCount = thread->vm->mutexOwner->mutexCount;
        // The pool's owner is the root VM (vmThreadPool), whichever VM
        // spawned the job.
        thread->vm->threadOwner = owner;
        thread->vm->trace_head_instructions = sourceVm->stepper ? 0 : sourceVm->trace_head_instructions;
        vmSetStepLimit(thread->vm, sourceVm->step_limit);
        thread->vm->pascal_overflow_checks = sourceVm->pascal_overflow_checks;
        thread->vm->opt_disabled = sourceVm->opt_disabled;
    } else {
        thread->vm->chunk = (job && job->chunk) ? job->chunk : owner->chunk;
        thread->vm->mutexOwner = owner;
        thread->vm->threadOwner = owner;
        thread->vm->trace_head_instructions = owner->stepper ? 0 : owner->trace_head_instructions;
        vmSetStepLimit(thread->vm, owner->step_limit);
        thread->vm->pascal_overflow_checks = owner->pascal_overflow_checks;
        thread->vm->opt_disabled = owner->opt_disabled;
    }
#if defined(PSCAL_TARGET_IOS)
    globalSymbols = thread->vm->vmGlobalSymbols;
    constGlobalSymbols = thread->vm->vmConstGlobalSymbols;
    procedure_table = thread->vm->procedureTable;
    current_procedure_table = thread->vm->procedureTable;
    if (job) {
        gParamCount = job->paramCount;
        gParamValues = job->paramValues;
        gProgramPath = job->programPath;
        frontendPushKind(job->frontendKind);
        gSuppressWriteSpacing = job->suppressWriteSpacing;
        gUppercaseBooleans = job->uppercaseBooleans;
        s_vmVerboseErrors = job->verboseErrors;
        pscalFxSetDeniedMask(job->fxDeniedMask);
        pscalRunJoin(job->run);
        crtAttributesApply(&job->crt);
    }
#endif
    thread->vm->trace_executed = 0;
    thread->vm->owningThread = thread;
    thread->vm->threadId = threadId;
    thread->vm->spawnerVm = sourceVm != thread->vm ? sourceVm : NULL;
    return true;
}

static void vmThreadJobSignalAssignment(ThreadJob* job, Thread* thread, int threadId, uint32_t generation) {
    if (!job || !job->assignmentSyncInitialized) {
        return;
    }
    pthread_mutex_lock(&job->assignmentMutex);
    job->assignedThread = thread;
    job->assignedThreadId = threadId;
    job->assignedGeneration = generation;
    job->assignmentSatisfied = true;
    pthread_cond_broadcast(&job->assignmentCond);
    pthread_mutex_unlock(&job->assignmentMutex);
}

static bool vmThreadAwaitResume(Thread* thread) {
    if (!thread) {
        return false;
    }
    if (!thread->stateSyncInitialized) {
        return true;
    }
    bool continueWork = true;
    pthread_mutex_lock(&thread->stateMutex);
    while (atomic_load(&thread->paused) && !atomic_load(&thread->killRequested)) {
        pscalCondWait(&thread->stateCond, &thread->stateMutex, NULL);
    }
    if (atomic_load(&thread->cancelRequested) || atomic_load(&thread->killRequested)) {
        continueWork = false;
    }
    pthread_mutex_unlock(&thread->stateMutex);
    return continueWork;
}

static void vmThreadWakeStateWaiters(Thread* thread) {
    if (!thread) {
        return;
    }
    if (thread->stateSyncInitialized) {
        pthread_mutex_lock(&thread->stateMutex);
        pthread_cond_broadcast(&thread->stateCond);
        pthread_mutex_unlock(&thread->stateMutex);
    }
    if (thread->syncInitialized) {
        pthread_mutex_lock(&thread->resultMutex);
        pthread_cond_broadcast(&thread->resultCond);
        pthread_mutex_unlock(&thread->resultMutex);
    }
}

static void vmThreadStoreResultDirect(Thread* thread, const Value* result, bool success) {
    if (!thread || !thread->syncInitialized) {
        return;
    }
    pthread_mutex_lock(&thread->resultMutex);
    if (thread->resultReady) {
        freeValue(&thread->resultValue);
        thread->resultReady = false;
    }
    if (result) {
        thread->resultValue = makeCopyOfValue(result);
    } else {
        thread->resultValue = makeNil();
    }
    thread->resultReady = result != NULL;
    thread->resultConsumed = false;
    thread->statusFlag = success;
    thread->statusReady = true;
    thread->statusConsumed = false;
    pthread_cond_broadcast(&thread->resultCond);
    pthread_mutex_unlock(&thread->resultMutex);
}

static void vmThreadResetResult(Thread* thread) {
    if (!thread) {
        return;
    }
    // resultValue/resultReady/resultConsumed/statusReady/statusFlag/
    // statusConsumed/awaitingReuse are read under resultMutex by
    // joinThreadInternal/vmThreadTakeResult (see those functions) -- reset
    // them under the same lock rather than whatever the caller happens to
    // hold. Pre-fix, every caller here reset these fields while holding only
    // stateMutex, a cross-mutex race TSan confirmed
    // (joinThreadInternal vs. this function, statusReady). Every real call
    // site already holds stateMutex around the call to this function (or is
    // running before the thread slot is shared with any other thread), so
    // nesting resultMutex inside stateMutex here is the one safe nesting
    // order in this file -- never the reverse (see vmThreadTakeResult /
    // vmJoinThreadById, which always fully release resultMutex before
    // acquiring stateMutex).
    pthread_mutex_lock(&thread->resultMutex);
    if (thread->resultReady) {
        freeValue(&thread->resultValue);
    }
    thread->resultValue = makeNil();
    thread->resultReady = false;
    thread->resultConsumed = false;
    thread->statusReady = false;
    thread->statusFlag = false;
    thread->statusConsumed = false;
    thread->awaitingReuse = false;
    pthread_mutex_unlock(&thread->resultMutex);

    thread->currentJob = NULL;
    thread->readyForReuse = false;
    thread->queuedAt = (struct timespec){0, 0};
    thread->startedAt = (struct timespec){0, 0};
    thread->finishedAt = (struct timespec){0, 0};
    vmThreadMetricsReset(&thread->metrics);
    // VM 2.0 Phase 5a checkpoint 5a-iii: clear native-task progress counters
    // on slot reuse so a later, unrelated job (bytecode or a different
    // native task) reusing this slot never inherits stale progress from
    // whatever ran here before.
    atomic_store(&thread->nativeProgressNow, 0);
    atomic_store(&thread->nativeProgressTotal, 0);
}

static void vmThreadInitSlot(Thread* thread) {
    if (!thread) {
        return;
    }
    if (!thread->syncInitialized) {
        pscalWaitLockInit(&thread->resultMutex);
        pthread_cond_init(&thread->resultCond, NULL);
        thread->syncInitialized = true;
    }
    if (!thread->stateSyncInitialized) {
        pscalWaitLockInit(&thread->stateMutex);
        pthread_cond_init(&thread->stateCond, NULL);
        thread->stateSyncInitialized = true;
    }
    atomic_store(&thread->active, false);
    thread->vm = NULL;
    thread->ownsVm = false;
    atomic_store(&thread->inPool, false);
    atomic_store(&thread->needsJoin, false);
    thread->idle = false;
    thread->shouldExit = false;
    thread->awaitingReuse = false;
    thread->readyForReuse = false;
    thread->poolGeneration = 0;
    thread->poolWorker = false;
    thread->currentJob = NULL;
    atomic_store(&thread->paused, false);
    atomic_store(&thread->cancelRequested, false);
    atomic_store(&thread->killRequested, false);
    thread->finishedProgressNow = 0;
    thread->finishedProgressTotal = 0;
    thread->finishedProgressGeneration = 0;
    vmThreadResetResult(thread);
}

static void vmThreadDestroySlot(Thread* thread) {
    if (!thread) {
        return;
    }
    if (thread->syncInitialized) {
        pthread_mutex_destroy(&thread->resultMutex);
        pthread_cond_destroy(&thread->resultCond);
        thread->syncInitialized = false;
    }
    if (thread->stateSyncInitialized) {
        pthread_mutex_destroy(&thread->stateMutex);
        pthread_cond_destroy(&thread->stateCond);
        thread->stateSyncInitialized = false;
    }
    if (thread->resultReady) {
        freeValue(&thread->resultValue);
        thread->resultReady = false;
    }
}

// VM 2.0 Phase 5a checkpoint 5a-ii (Docs/pscal_vm2_plan.md Sec 6.1):
// threads[]/mutexes[] growable storage, mmap-reservation + mprotect-extend
// -- the operand stack's technique (vmAllocStackStorage above), not
// frames[]'s realloc technique. Confirmed necessary, not assumed: a
// dedicated audit found lockMutex/unlockMutex hold a raw Mutex* across a
// released mutexRegistryLock into a potentially unbounded
// pthread_mutex_lock/unlock call, joinThreadInternal/vmThreadTakeResult
// hold a raw Thread* across a resultCond wait loop the same way, and
// VM_s.owningThread (vmThreadPrepareWorkerVm) plus threadStart's own
// persistent `Thread*` parameter both outlive any single call scope for a
// pooled worker's entire lifetime -- realloc relocating the array under
// any of these would dangle a live pointer.

size_t pscalVmThreadsCeiling(void) {
    static size_t cached = 0;
    if (cached == 0) {
        size_t v = (size_t)VM_MAX_THREADS;
        const char* env = getenv("PSCAL_VM_MAX_THREADS");
        if (env && *env) {
            char* end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end && *end == '\0' && parsed > 0) v = (size_t)parsed;
        }
        cached = v;
    }
    return cached;
}

size_t pscalVmMutexesCeiling(void) {
    static size_t cached = 0;
    if (cached == 0) {
        size_t v = (size_t)VM_MAX_MUTEXES;
        const char* env = getenv("PSCAL_VM_MAX_MUTEXES");
        if (env && *env) {
            char* end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end && *end == '\0' && parsed > 0) v = (size_t)parsed;
        }
        cached = v;
    }
    return cached;
}

// Reserves the full ceiling up front (PROT_NONE) and commits+vmThreadInitSlot
// (real pthread_mutex_init/pthread_cond_init calls, not just zero-fill) the
// initial VM_THREADS_INITIAL_COUNT slots -- matching this codebase's exact
// pre-5a-ii behavior for a VM that never needs to grow. Returns false on
// mmap/mprotect failure (fatal in initVM(), same contract as
// vmAllocStackStorage).
static bool vmAllocThreadStorage(VM* vm) {
    size_t ceiling = pscalVmThreadsCeiling();
    size_t initial = VM_THREADS_INITIAL_COUNT;
    if (initial > ceiling) initial = ceiling;

    size_t reserve_bytes = vmPageRoundUp(ceiling * sizeof(Thread));
    void* mapped = mmap(NULL, reserve_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) {
        return false;
    }

    size_t commit_bytes = vmPageRoundUp(initial * sizeof(Thread));
    if (commit_bytes > reserve_bytes) commit_bytes = reserve_bytes;
    if (commit_bytes > 0 && mprotect(mapped, commit_bytes, PROT_READ | PROT_WRITE) != 0) {
        munmap(mapped, reserve_bytes);
        return false;
    }

    vm->threads = (Thread*)mapped;
    vm->threadsMappedBytes = reserve_bytes;
    vm->threadsReservedCount = reserve_bytes / sizeof(Thread);
    vm->threadsCommittedCount = commit_bytes / sizeof(Thread);
    for (size_t i = 0; i < vm->threadsCommittedCount; i++) {
        vmThreadInitSlot(&vm->threads[i]);
    }
    return true;
}

static void vmFreeThreadStorage(VM* vm) {
    if (vm->threads) {
        for (size_t i = 0; i < vm->threadsCommittedCount; i++) {
            vmThreadDestroySlot(&vm->threads[i]);
        }
        munmap(vm->threads, vm->threadsMappedBytes);
    }
    vm->threads = NULL;
    vm->threadsMappedBytes = 0;
    vm->threadsReservedCount = 0;
    vm->threadsCommittedCount = 0;
}

// Extends the committed prefix (mprotect only, base never moves) so at
// least `neededCount` slots are usable, then vmThreadInitSlot's the newly
// committed range (real pthread objects, not just zero-fill -- committed-
// but-never-yet-`vmThreadInitSlot`'d memory would have `syncInitialized==
// false` from the zero page, which every caller already treats as "not
// constructed yet," but createThreadJob's slot-scan and the growth path
// below both expect every committed slot to already be construction-ready
// the moment it becomes visible, matching how the ORIGINAL VM_THREADS_
// INITIAL_COUNT slots are already all vmThreadInitSlot'd up front).
// Caller must hold threadRegistryLock (matches vm->workerCount/
// vm->threadCount's own locking discipline in createThreadJob). Returns
// false only when neededCount exceeds the hard ceiling or mprotect fails.
static bool vmGrowThreadStorage(VM* vm, size_t neededCount) {
    if (neededCount <= vm->threadsCommittedCount) return true;
    if (neededCount > vm->threadsReservedCount) return false;

    size_t newCommitted = vm->threadsCommittedCount * 2;
    if (newCommitted < neededCount) newCommitted = neededCount;
    if (newCommitted > vm->threadsReservedCount) newCommitted = vm->threadsReservedCount;

    size_t oldCommitBytes = vmPageRoundUp(vm->threadsCommittedCount * sizeof(Thread));
    size_t newCommitBytes = vmPageRoundUp(newCommitted * sizeof(Thread));
    if (newCommitBytes > oldCommitBytes) {
        if (mprotect((char*)vm->threads + oldCommitBytes, newCommitBytes - oldCommitBytes,
                     PROT_READ | PROT_WRITE) != 0) {
            return false;
        }
    }
    size_t oldCommittedCount = vm->threadsCommittedCount;
    vm->threadsCommittedCount = newCommitted;
    for (size_t i = oldCommittedCount; i < newCommitted; i++) {
        vmThreadInitSlot(&vm->threads[i]);
    }
    return true;
}

// Mutex slots need no per-slot construction on commit (unlike threads):
// createMutex() itself calls pthread_mutex_init lazily, only for a slot it
// is about to hand out, and the zero-filled `active` flag on every other
// committed-but-unused slot already means "not a real mutex" -- matching
// this codebase's exact pre-5a-ii behavior (initVM only ever set
// `active = false` for the original VM_MUTEXES_INITIAL_COUNT slots, never
// pthread_mutex_init'd them eagerly).
static bool vmAllocMutexStorage(VM* vm) {
    size_t ceiling = pscalVmMutexesCeiling();
    size_t initial = VM_MUTEXES_INITIAL_COUNT;
    if (initial > ceiling) initial = ceiling;

    size_t reserve_bytes = vmPageRoundUp(ceiling * sizeof(Mutex));
    void* mapped = mmap(NULL, reserve_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) {
        return false;
    }

    size_t commit_bytes = vmPageRoundUp(initial * sizeof(Mutex));
    if (commit_bytes > reserve_bytes) commit_bytes = reserve_bytes;
    if (commit_bytes > 0 && mprotect(mapped, commit_bytes, PROT_READ | PROT_WRITE) != 0) {
        munmap(mapped, reserve_bytes);
        return false;
    }

    vm->mutexes = (Mutex*)mapped;
    vm->mutexesMappedBytes = reserve_bytes;
    vm->mutexesReservedCount = reserve_bytes / sizeof(Mutex);
    vm->mutexesCommittedCount = commit_bytes / sizeof(Mutex);
    return true;
}

static void vmFreeMutexStorage(VM* vm) {
    if (vm->mutexes) {
        munmap(vm->mutexes, vm->mutexesMappedBytes);
    }
    vm->mutexes = NULL;
    vm->mutexesMappedBytes = 0;
    vm->mutexesReservedCount = 0;
    vm->mutexesCommittedCount = 0;
}

// Caller must hold mutexRegistryLock. Newly committed slots are already
// correctly zero-filled (active=false) by mprotect'ing fresh anonymous
// pages -- no per-slot init loop needed, unlike threads above.
static bool vmGrowMutexStorage(VM* vm, size_t neededCount) {
    if (neededCount <= vm->mutexesCommittedCount) return true;
    if (neededCount > vm->mutexesReservedCount) return false;

    size_t newCommitted = vm->mutexesCommittedCount * 2;
    if (newCommitted < neededCount) newCommitted = neededCount;
    if (newCommitted > vm->mutexesReservedCount) newCommitted = vm->mutexesReservedCount;

    size_t oldCommitBytes = vmPageRoundUp(vm->mutexesCommittedCount * sizeof(Mutex));
    size_t newCommitBytes = vmPageRoundUp(newCommitted * sizeof(Mutex));
    if (newCommitBytes > oldCommitBytes) {
        if (mprotect((char*)vm->mutexes + oldCommitBytes, newCommitBytes - oldCommitBytes,
                     PROT_READ | PROT_WRITE) != 0) {
            return false;
        }
    }
    vm->mutexesCommittedCount = newCommitted;
    return true;
}

// A slot's job is finished -- and its result safe to hand out -- once the
// worker has published awaitingReuse, not merely once a status is stored: a
// job stores its status mid-run (threadStart's job switch, or HTTP async from
// inside its callback) and the worker then still tears the job down before it
// parks. joinThreadInternal/vmThreadTakeResult/vmTaskIsDone wait for this, so
// a completed join always leaves the slot in a state ThreadGetResult accepts
// (vmThreadIsRunning false), and a release always finds the worker parked for
// this job. A slot whose worker has gone (!active) counts as finished too.
// Caller holds thread->resultMutex.
static bool vmThreadJobFinishedLocked(Thread* thread) {
    return thread->statusReady && (thread->awaitingReuse || !atomic_load(&thread->active));
}

// Post-job handoff on the worker: publish the finished job, wait until a
// consumer releases the slot (vmThreadReleaseForReuse), a cancel/kill sets
// readyForReuse, or the pool shuts down, then leave the finished state.
// Returns false when the worker should exit instead of taking another job.
static bool vmThreadAwaitRelease(Thread* thread, VM* owner) {
    // awaitingReuse is read under resultMutex by joinThreadInternal/
    // vmThreadTakeResult -- toggle it under that same lock, never nested
    // inside stateMutex from this side. See vmThreadResetResult's comment
    // for the full rationale (TSan-confirmed cross-mutex race). The
    // broadcast wakes joiners waiting on vmThreadJobFinishedLocked.
    pthread_mutex_lock(&thread->resultMutex);
    thread->awaitingReuse = true;
    pthread_cond_broadcast(&thread->resultCond);
    pthread_mutex_unlock(&thread->resultMutex);

    pthread_mutex_lock(&thread->stateMutex);
    pthread_cond_broadcast(&thread->stateCond);
    while (!thread->readyForReuse && !atomic_load(&thread->killRequested) && !atomic_load(&owner->shuttingDownWorkers)) {
        pscalCondWait(&thread->stateCond, &thread->stateMutex, NULL);
    }
    bool exitLoop = atomic_load(&thread->killRequested) || atomic_load(&owner->shuttingDownWorkers);
    thread->readyForReuse = false;
    // Leave the finished state in the same stateMutex section that consumed
    // readyForReuse, clearing active before awaitingReuse. A reader holding
    // resultMutex then never sees this job's slot as running (active &&
    // !awaitingReuse) once it has finished, and vmThreadReleaseForReuse,
    // which holds stateMutex, never mistakes a consumed release for a
    // pending one. Previously awaitingReuse dropped in its own section and
    // active only after a separate reset, so a late ThreadGetResult could
    // read "still running" and a second release could leave a stale
    // readyForReuse behind for the slot's next job.
    atomic_store(&thread->active, false);
    // A cancel names the job that just finished; it must not outlive it
    // (vmThreadJobQueuePop no longer retires a worker on cancel, but a stale
    // flag would still cancel the slot's next job before it started).
    atomic_store(&thread->cancelRequested, false);
    // Keep the finished job's progress readable once the slot is reset (see
    // finishedProgressNow in vm.h).
    thread->finishedProgressNow = atomic_load(&thread->nativeProgressNow);
    thread->finishedProgressTotal = atomic_load(&thread->nativeProgressTotal);
    thread->finishedProgressGeneration = thread->jobGeneration;
    if (exitLoop) {
        pthread_mutex_lock(&thread->resultMutex);
        thread->awaitingReuse = false;
        pthread_mutex_unlock(&thread->resultMutex);
    } else {
        vmThreadResetResult(thread);
    }
    pthread_mutex_unlock(&thread->stateMutex);
    return !exitLoop;
}

static bool vmThreadStopPending(const Thread* thread);
static void vmWakeSetUp(void);
static void vmThreadWake(Thread* thread, bool force);

/* A run-time error has ended a thread that ran the program's own code. Its message is out and the
 * main program goes on, but the run must not end as if all had gone well: vmRunExitStatus gives the
 * first such error's status, the one it would have had in the main program. A thread that was asked
 * to stop has not failed, and a builtin run as a task reports through its own status. */
static void vmNoteThreadFailure(VM* owner, Thread* thread, VM* workerVm) {
    if (vmThreadStopPending(thread) || atomic_load(&owner->shuttingDownWorkers) ||
        atomic_load(&owner->ended_by_call) != 0) {
        return;
    }
    int number = vmPascalExitStatus(workerVm) & 0xFF;
    int none = 0;
    atomic_compare_exchange_strong(&owner->thread_failure_status, &none, number ? number : EXIT_FAILURE);
}

static void vmRunWorker(ThreadStartArgs* args) {
    pscalRuntimeVmTakeStreams(args->streams);
    Thread* thread = args->thread;
    VM* owner = args->owner;
    int threadId = args->threadId;
    ThreadJob* job = args->initialJob;
    free(args);

    while (!atomic_load(&owner->shuttingDownWorkers) && !atomic_load(&thread->killRequested)) {
        (void)vmHandleGlobalInterrupt(owner);
        if (atomic_load(&owner->shuttingDownWorkers) || atomic_load(&thread->killRequested)) {
            break;
        }
        if (!job) {
            pthread_mutex_lock(&owner->threadRegistryLock);
            // vmThreadReleaseForReuse may already have counted this worker
            // as available when it released the slot.
            if (!thread->idle) {
                owner->availableWorkers++;
                thread->idle = true;
            }
            pthread_mutex_unlock(&owner->threadRegistryLock);

            job = vmThreadJobQueuePop(owner->jobQueue, &owner->shuttingDownWorkers, thread);

            pthread_mutex_lock(&owner->threadRegistryLock);
            if (owner->availableWorkers > 0) {
                owner->availableWorkers--;
            }
            thread->idle = false;
            pthread_mutex_unlock(&owner->threadRegistryLock);

            if (!job) {
                break;
            }
        }

        pthread_mutex_lock(&thread->stateMutex);
        vmThreadResetResult(thread);
        vmThreadAssignInternalName(thread, threadId, job->name);
        thread->queuedAt = job->queuedAt;
        thread->currentJob = job;
        thread->poolWorker = job->submitOnly;
        uint32_t jobGeneration = thread->jobGeneration + 1;
        if (jobGeneration == 0) {
            jobGeneration = 1;
        }
        // Read without stateMutex by joiners holding resultMutex.
        __atomic_store_n(&thread->jobGeneration, jobGeneration, __ATOMIC_RELEASE);
        atomic_store(&thread->active, true);
        atomic_store(&thread->cancelRequested, false);
        atomic_store(&thread->paused, false);
        pthread_mutex_unlock(&thread->stateMutex);

        // Prepare before announcing the assignment: the spawner returns once
        // it is signalled, and the VM that spawned the job (job->parentVm,
        // read here) may then move on to another job or exit.
        bool prepared = vmThreadPrepareWorkerVm(thread, owner, job, threadId);

        if (!prepared) {
            vmThreadJobSignalAssignment(job, thread, threadId, jobGeneration);
            vmThreadStoreResultDirect(thread, NULL, false);
            vmThreadJobAwaitConsumedAndDestroy(job);
            job = NULL;
            // Hand the failure over like any finished job, or a joiner would
            // wait forever for the awaitingReuse it never published.
            if (!vmThreadAwaitRelease(thread, owner)) {
                break;
            }
            continue;
        }

        VM* workerVm = thread->vm;
        bool canceled = false;
        bool killed = false;
        // Counted before the spawner goes on: whatever it passes by value from
        // here on is a copy, for this job may write to the variable.
        atomic_fetch_add(&gVmThreadJobsRunning, 1);
        pthread_cleanup_push(vmThreadJobRunEnded, NULL);
        vmThreadJobSignalAssignment(job, thread, threadId, jobGeneration);

        if (!vmThreadAwaitResume(thread)) {
            atomic_store(&thread->cancelRequested, true);
        }

        if (vmHandleGlobalInterrupt(owner)) {
            canceled = true;
            killed = true;
        }

        // Read the stop flags and clear the worker VM's own in the same
        // stateMutex section vmThreadRequestStop rings them in, so a stop
        // request either is seen here or reaches the running job.
        pthread_mutex_lock(&thread->stateMutex);
        if (atomic_load(&thread->cancelRequested)) {
            canceled = true;
        }
        if (atomic_load(&thread->killRequested) || atomic_load(&owner->shuttingDownWorkers)) {
            killed = true;
        }
        if (!canceled && !killed && workerVm) {
            workerVm->current_builtin_name = NULL;
            workerVm->abort_requested = false;
            workerVm->runtime_error_raised = false;
            workerVm->exit_requested = false;
            workerVm->suspend_unwind_requested = false;
        }
        pthread_mutex_unlock(&thread->stateMutex);

        if (!canceled && !killed) {
            clock_gettime(CLOCK_REALTIME, &thread->startedAt);
            pthread_mutex_lock(&thread->stateMutex);
            vmThreadMetricsCapture(&thread->metrics.start);
            pthread_mutex_unlock(&thread->stateMutex);
        }

        if (!workerVm) {
            canceled = true;
        }

        switch (job->kind) {
            case THREAD_JOB_CALLBACK:
                if (!canceled && !killed && job->callback && workerVm) {
                    job->callback(workerVm, job->user_data);
                }
                if (job->cleanup) {
                    job->cleanup(job->user_data);
                }
                if (canceled || killed) {
                    vmThreadStoreResultDirect(thread, NULL, false);
                }
                break;
            case THREAD_JOB_BUILTIN: {
                bool success = false;
                if (!canceled && !killed && job->builtin && workerVm) {
                    const char* previous_builtin = workerVm->current_builtin_name;
                    if (job->builtin_name) {
                        workerVm->current_builtin_name = job->builtin_name;
                    }
                    Value resultValue = job->builtin(workerVm, job->argc, job->args);
                    success = !workerVm->abort_requested;
                    vmThreadStoreResult(workerVm, &resultValue, success);
                    freeValue(&resultValue);
                    workerVm->current_builtin_name = previous_builtin;
                } else {
                    vmThreadStoreResultDirect(thread, NULL, false);
                }
                break;
            }
            case THREAD_JOB_BYTECODE: {
                if (!canceled && !killed && workerVm) {
                    Symbol* proc_symbol = job->closureSymbol ? job->closureSymbol
                                                            : vmGetProcedureByAddress(workerVm, job->entry);
                    CallFrame* frame = &workerVm->frames[workerVm->frameCount++];
                    frame->return_address = NULL;
                    frame->slots = workerVm->stack;
                    frame->function_symbol = proc_symbol;
                    frame->slotCount = 0;
                    frame->locals_count = proc_symbol ? proc_symbol->locals_count : 0;
                    frame->upvalue_count = proc_symbol ? proc_symbol->upvalue_count : 0;
                    frame->upvalues = NULL;
                    frame->owns_upvalues = false;
                    frame->closureEnv = NULL;
                    frame->discard_result_on_return = false;
                    frame->vtable = NULL;

                    bool ready_for_execution = true;

                    if (job->closureEnv) {
                        if (!proc_symbol) {
                            runtimeError(workerVm,
                                         "VM Error: Missing symbol for closure thread entry at %u.",
                                         job->entry);
                            ready_for_execution = false;
                        } else if (job->closureEnv->slot_count != proc_symbol->upvalue_count) {
                            runtimeError(workerVm,
                                         "VM Error: Closure environment mismatch for thread entry '%s'.",
                                         proc_symbol->name ? proc_symbol->name : "<anonymous>");
                            ready_for_execution = false;
                        } else {
                            frame->closureEnv = job->closureEnv;
                            retainClosureEnv(frame->closureEnv);
                            frame->upvalues = frame->closureEnv->slots;
                            frame->owns_upvalues = false;
                        }
                    } else if (proc_symbol && proc_symbol->upvalue_count > 0) {
                        // vmThreadCaptureUpvaluesForJob gives every such job
                        // an environment.
                        runtimeError(workerVm,
                                     "VM Error: Missing lexical context for thread entry '%s'.",
                                     proc_symbol->name ? proc_symbol->name : "<anonymous>");
                        ready_for_execution = false;
                    }

                    // Every argument the job carries, up to the declared
                    // parameter count. Pushing stopped at 8 before, so a
                    // routine with more parameters ran with its frame short
                    // and failed with "Local slot index out of range".
                    int expected = proc_symbol ? vmProcParamCount(proc_symbol) : -1;
                    if (expected < 0) expected = job->argc;
                    int pushed_args = 0;
                    for (int i = 0; i < expected && i < job->argc; i++) {
                        // VM 2.0 Phase 4g: must be an independent copy, not a
                        // bare struct alias -- job->args[i] is later freed by
                        // vmThreadJobDestroy, and a bare `Value v = job->args[i]`
                        // would alias job->args[i]'s own boxed wrapper (e.g. a
                        // TYPE_POINTER's PointerObj), double-releasing it once
                        // both this pushed copy and the job's own copy get
                        // freed independently.
                        Value v = job->args ? makeCopyOfValue(&job->args[i]) : makeNil();
                        if (proc_symbol && proc_symbol->type_def) {
                            AST* param_ast = vmProcParamDecl(proc_symbol, i);
                            if (param_ast) {
                                vmConvertToDeclared(workerVm, &v, param_ast->var_type);
                            }
                        }
                        push(workerVm, v);
                        pushed_args++;
                    }

                    for (int i = 0; proc_symbol && i < proc_symbol->locals_count; i++) {
                        push(workerVm, makeNil());
                    }

                    if (proc_symbol) {
                        frame->slotCount = (uint16_t)(pushed_args + proc_symbol->locals_count);
                    } else {
                        frame->slotCount = (uint16_t)pushed_args;
                    }

                    if (!ready_for_execution) {
                        if (frame->closureEnv) {
                            releaseClosureEnv(frame->closureEnv);
                            frame->closureEnv = NULL;
                        } else if (frame->owns_upvalues && frame->upvalues) {
                            free(frame->upvalues);
                            frame->upvalues = NULL;
                        }
                        frame->owns_upvalues = false;
                        workerVm->frameCount--;
                        vmNoteThreadFailure(owner, thread, workerVm);
                        vmThreadStoreResultDirect(thread, NULL, false);
                    } else {
                        InterpretResult jobResult = interpretBytecode(workerVm, workerVm->chunk, workerVm->vmGlobalSymbols,
                                          workerVm->vmConstGlobalSymbols, workerVm->procedureTable, job->entry);
                        // VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md
                        // Sec 6.1): THREAD_JOB_BYTECODE previously never stored a
                        // result at all -- THREAD_JOIN's own doc comment already
                        // says it "consumes and discards" the result, which was
                        // literally true because nothing upstream of it ever
                        // captured one. TaskAwait needs an actual value for
                        // function tasks, so capture it here: returnFromCall's
                        // halt path (frameCount reaching 0) leaves a function's
                        // result pushed on workerVm's own stack, exactly mirroring
                        // what a synchronous CALL's caller would otherwise pop --
                        // this manually-installed top-level frame has no such
                        // caller, so the value just sits there until taken. Only
                        // pop it for an actual function (has_result, same
                        // condition returnFromCall itself uses); a bare procedure
                        // has nothing on the stack to pop.
                        bool has_result = proc_symbol && proc_symbol->type != TYPE_VOID;
                        if (jobResult == INTERPRET_OK && has_result &&
                            workerVm->stackTop > workerVm->stack) {
                            // pop() is defined later in this file (static,
                            // no forward declaration) -- inlined here rather
                            // than reordering; matches pop()'s own body.
                            workerVm->stackTop--;
                            Value taskResult = *workerVm->stackTop;
                            SET_VALUE_TYPE(workerVm->stackTop, TYPE_VOID);
                            pscalValueSetHeapPtrBits(workerVm->stackTop, NULL);
                            vmThreadStoreResultDirect(thread, &taskResult, true);
                            freeValue(&taskResult);
                        } else if (jobResult != INTERPRET_OK) {
                            // The job aborted (runtimeError already printed its
                            // diagnostic and set workerVm->abort_requested) --
                            // report failure explicitly, mirroring
                            // THREAD_JOB_BUILTIN's `success = !workerVm->
                            // abort_requested` above. Without this, falling
                            // through left statusReady unset here, so the
                            // generic post-switch fallback below stored
                            // success=true (it only checks the pre-run
                            // canceled/killed flags, not whether the job
                            // itself crashed) -- silently turning a crashed
                            // task into what looked like a normal nil-
                            // returning success to TaskAwait.
                            vmNoteThreadFailure(owner, thread, workerVm);
                            vmThreadStoreResultDirect(thread, NULL, false);
                        }
                        // else: jobResult == INTERPRET_OK but nothing to pop
                        // (void procedure, or a function whose result was
                        // already consumed) -- fall through to the generic
                        // success=true store below, unchanged.
                    }
                } else {
                    vmThreadStoreResultDirect(thread, NULL, false);
                }
                break;
            }
            default:
                break;
        }
        pthread_cleanup_pop(1);

        // The worker may wait a long time for its next job, or never get one.
        pscalRuntimeVmFlushOutput();

        // A job that ends holding VM mutexes (a runtime error or a cancel
        // between lock and unlock, or a missing unlock) would otherwise keep
        // them locked forever: the next lock() anywhere, and program exit,
        // waited on them.
        if (workerVm) {
            vmReleaseHeldMutexes(workerVm);
        }

        // VM 2.0 Phase 5a checkpoint 5a-i: this read of statusReady was
        // already unlocked before this checkpoint (TSan just never had a
        // reason to catch it -- nothing awaited a THREAD_JOB_BYTECODE job's
        // result fast enough to overlap it until TaskAwait's own stress
        // fixtures did). Only T37 (this worker) ever WRITES statusReady at
        // this point in its lifecycle, so the decision below is always
        // internally consistent from T37's own perspective regardless of
        // locking -- but an awaiter thread can concurrently read the same
        // field under resultMutex (vmThreadTakeResult), and an unsynchronized
        // access racing a locked one is still undefined behavior. Read
        // under the same lock so there's no race, even though the
        // lock-then-unlock-then-maybe-store below is not a single atomic
        // step -- that's fine, since only this thread writes here.
        pthread_mutex_lock(&thread->resultMutex);
        bool alreadyStored = thread->statusReady;
        pthread_mutex_unlock(&thread->resultMutex);
        if (!alreadyStored) {
            vmThreadStoreResultDirect(thread, NULL, !(canceled || killed));
        }

        if (!canceled && !killed) {
            pthread_mutex_lock(&thread->stateMutex);
            vmThreadMetricsCapture(&thread->metrics.end);
            pthread_mutex_unlock(&thread->stateMutex);
            clock_gettime(CLOCK_REALTIME, &thread->finishedAt);
        } else {
            vmThreadStoreResultDirect(thread, NULL, false);
        }

        vmThreadJobAwaitConsumedAndDestroy(job);
        job = NULL;

        if (!vmThreadAwaitRelease(thread, owner)) {
            break;
        }
    }

    // The loop can end before a job handed to this worker was ever taken up
    // (the pool shut down as the worker started): tell its spawner, which is
    // waiting for the assignment, that it failed, then free it.
    if (job) {
        vmThreadJobSignalAssignment(job, NULL, -1, 0);
        vmThreadJobAwaitConsumedAndDestroy(job);
        job = NULL;
    }

    pthread_mutex_lock(&owner->threadRegistryLock);
    if (owner->availableWorkers > 0 && thread->idle) {
        owner->availableWorkers--;
    }
    pthread_mutex_lock(&thread->stateMutex);
    thread->idle = false;
    pthread_mutex_unlock(&thread->stateMutex);
    atomic_store(&thread->active, false);
    owner->workerCount--;
    pthread_mutex_unlock(&owner->threadRegistryLock);

    // Detach the VM under stateMutex before freeing it: vmThreadRequestStop
    // (cancel, kill, interrupt) writes to thread->vm from other threads, and
    // used to write into this VM after it was freed.
    VM* exitedVm = NULL;
    pthread_mutex_lock(&thread->stateMutex);
    if (thread->ownsVm) {
        exitedVm = thread->vm;
    }
    thread->vm = NULL;
    thread->ownsVm = false;
    pthread_mutex_unlock(&thread->stateMutex);
    vmDelete(exitedVm);
#ifdef SUPPRESS_EXIT
    pscalRunOnVm(NULL);
#endif
    pthread_mutex_lock(&thread->stateMutex);
    vmThreadResetResult(thread);
    pthread_mutex_unlock(&thread->stateMutex);
    // VM 2.0 Phase 5a checkpoint 5a-i: currentJob=NULL MUST happen before
    // inPool's seq_cst store flips to false, not after -- a spawner
    // reusing this slot only synchronizes on inPool (createThreadJob's
    // slot-scan reads it, also seq_cst), so inPool going false is the
    // "safe to reuse" publish signal every other plain field write here
    // must precede in program order for the spawner to be guaranteed to
    // see it (the standard atomic-flag-as-publish-gate idiom -- getting
    // the order backwards, as an earlier draft of this function did, is
    // a real, TSan-confirmed, reachable race: createThreadJob vm.c:2430
    // could write currentJob=job for the new job concurrently with this
    // thread still writing currentJob=NULL for the one it just finished).
    thread->currentJob = NULL;
#if defined(PSCAL_TARGET_IOS)
    pscalRunJoin(NULL);
#endif
    atomic_store(&thread->inPool, false);
}

static void vmWorkerGone(void* gone) {
    pscalRuntimeVmFlushOutput();  // what it printed before it was killed
    atomic_store((atomic_bool*)gone, true);
}

static void* threadStart(void* args) {
    pthread_cleanup_push(vmWorkerGone, &((ThreadStartArgs*)args)->thread->gone);
    vmRunWorker((ThreadStartArgs*)args);
    pthread_cleanup_pop(1);
    return NULL;
}

// Clears a slot that createThreadJob claimed for a new worker but could not
// start one on. Caller holds no locks.
static void vmThreadAbandonClaimedSlot(VM* pool, Thread* assignedThread, int originalGeneration) {
    pthread_mutex_lock(&pool->threadRegistryLock);
    pool->workerCount--;
    atomic_store(&assignedThread->inPool, false);
    assignedThread->poolGeneration = originalGeneration;
    atomic_store(&assignedThread->active, false);
    assignedThread->idle = false;
    assignedThread->poolWorker = false;
    assignedThread->awaitingReuse = false;
    assignedThread->readyForReuse = false;
    assignedThread->currentJob = NULL;
    assignedThread->queuedAt = (struct timespec){0, 0};
    memset(&assignedThread->handle, 0, sizeof(pthread_t));
    pthread_mutex_unlock(&pool->threadRegistryLock);
    vmThreadResetResult(assignedThread);
    atomic_store(&assignedThread->cancelRequested, false);
    atomic_store(&assignedThread->killRequested, false);
    atomic_store(&assignedThread->paused, false);
}

static bool vmConsumeInterruptRequest(VM* vm);
static bool vmConsumeInterruptFlags(VM* vm);
static void vmUnshareStack(VM* vm);

static int createThreadJob(VM* vm,
                           ThreadJobKind kind,
                           BytecodeChunk* chunk,
                           uint32_t entry,
                           ClosureEnvPayload* closureEnv,
                           Symbol* closureSymbol,
                           int argc,
                           const Value* argv,
                           VMThreadCallback callback,
                           VMThreadCleanup cleanup,
                           void* user_data,
                           VmBuiltinFn builtin,
                           int builtin_id,
                           const char* builtin_name,
                           bool submitOnly,
                           const char* threadName,
                           uint32_t* outGeneration) {
    if (outGeneration) {
        *outGeneration = 0;
    }
    if (!vm) {
        return -1;
    }
    // The job runs in the root VM's pool whichever VM spawns it (`vm` stays
    // the job's parent, for its globals and captured variables). A spawn
    // from inside a worker used to go to that worker VM's own pool, which is
    // torn down when the worker takes its next job and freed when it exits:
    // a task handle that outlived the worker's job pointed into freed memory,
    // and WaitForThread, which joins the root pool, joined an unrelated slot
    // with the same number -- or its own.
    VM* pool = vmThreadPool(vm);

    // (A worker's stack shares nothing, and the one that starts a thread for
    // the VM it belongs to must not touch that VM's.)
    if (vm->threadOwner == vm && pthread_equal(vm->runner, pthread_self())) vmUnshareStack(vm);

    ThreadJob* job = vmThreadJobCreate(vm, kind, chunk, entry, closureEnv, closureSymbol, argc, argv, callback, cleanup, user_data,
                                       builtin, builtin_id, builtin_name, submitOnly, threadName);
    if (!job) {
        return -1;
    }

claim_worker:;
    Thread* assignedThread = NULL;
    int assignedId = -1;
    bool spawnNewWorker = false;

    pthread_mutex_lock(&pool->threadRegistryLock);
    // A spawn racing a teardown must not claim a slot freeVM has already
    // joined: the new thread would never be joined, and would run on
    // unmapped memory.
    if (!pool->jobQueue || atomic_load(&pool->shuttingDownWorkers)) {
        pthread_mutex_unlock(&pool->threadRegistryLock);
        vmThreadJobDestroy(job);
        return -1;
    }

    // Prefer an already-idle pooled worker over spawning a brand-new OS
    // thread: a worker that finished a job loops back to the top of
    // threadStart and parks in vmThreadJobQueuePop (announcing itself via
    // availableWorkers++, still inPool==true -- see threadStart's job==NULL
    // branch) rather than clearing inPool, since inPool marks "this slot is
    // a live pooled worker", not "this worker is currently busy". The
    // free-slot scan below only ever finds inPool==false on a slot whose
    // worker has fully exited (kill/shutdown), which natural job completion
    // never triggers -- so without this check every spawn here would burn a
    // fresh pthread even in a sequential spawn/wait/consume/repeat loop that
    // only ever needs one worker at a time (confirmed via
    // thread_worker_reuse.exsh: 18 sequential cycles produced 18 unique
    // thread IDs). When an idle worker exists, fall through to the
    // job-queue push below instead.
    //
    // VM 2.0 Phase 5a checkpoint 5a-ii: reuse a free slot within the
    // currently committed range first (identical scan to pre-5a-ii); only
    // grow (vmGrowThreadStorage) when every committed slot is occupied but
    // the ceiling still allows more -- keeps the common case (a hole
    // exists) exactly as cheap as before, growth only on genuine pressure.
    size_t threadsCeiling = pscalVmThreadsCeiling();
    if (pool->availableWorkers == 0 && (size_t)pool->workerCount < threadsCeiling - 1) {
        for (size_t i = 1; i < pool->threadsCommittedCount; ++i) {
            Thread* candidate = &pool->threads[i];
            if (!atomic_load(&candidate->inPool)) {
                // This slot's previous occupant (if any) has already run to
                // completion -- inPool only goes false as the very last step
                // before threadStart returns (see needsJoin's vm.h comment)
                // -- but nothing has reaped its OS thread yet if it exited
                // on its own (e.g. an explicit per-task kill) rather than
                // through a full VM teardown. Reap it here, before
                // pthread_create below overwrites candidate->handle with a
                // new thread's id: otherwise the old, already-finished
                // pthread's handle is lost forever. This join returns
                // immediately since the thread has already exited.
                if (atomic_load(&candidate->needsJoin)) {
#if defined(PSCAL_TARGET_IOS)
                    int kills;  // not here, with the registry's lock
                    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &kills);
#endif
                    pthread_join(candidate->handle, NULL);
#if defined(PSCAL_TARGET_IOS)
                    pthread_setcancelstate(kills, NULL);
#endif
                    atomic_store(&candidate->needsJoin, false);
                }
                assignedThread = candidate;
                assignedId = (int)i;
                spawnNewWorker = true;
                break;
            }
        }
        if (!spawnNewWorker && pool->threadsCommittedCount < threadsCeiling) {
            size_t newSlotIndex = pool->threadsCommittedCount;
            if (vmGrowThreadStorage(pool, newSlotIndex + 1)) {
                assignedThread = &pool->threads[newSlotIndex];
                assignedId = (int)newSlotIndex;
                spawnNewWorker = true;
            }
        }
    }

    if (spawnNewWorker && assignedThread) {
        int originalGeneration = assignedThread->poolGeneration;
        atomic_store(&assignedThread->inPool, true);
        atomic_store(&assignedThread->active, true);
        assignedThread->idle = false;
        assignedThread->poolGeneration++;
        pool->workerCount++;
        if (assignedId >= pool->threadCount) {
            pool->threadCount = assignedId + 1;
        }
        pthread_mutex_unlock(&pool->threadRegistryLock);

        vmThreadAssignInternalName(assignedThread, assignedId, job->name);
        assignedThread->queuedAt = job->queuedAt;
        assignedThread->readyForReuse = false;
        assignedThread->awaitingReuse = false;
        atomic_store(&assignedThread->cancelRequested, false);
        atomic_store(&assignedThread->killRequested, false);

        ThreadStartArgs* args = (ThreadStartArgs*)calloc(1, sizeof(ThreadStartArgs));
        if (!args) {
            vmThreadAbandonClaimedSlot(pool, assignedThread, originalGeneration);
            vmThreadJobDestroy(job);
            return -1;
        }

        args->thread = assignedThread;
        args->owner = pool;
        args->threadId = assignedId;
        args->initialJob = job;
        args->streams = pscalRuntimeVmShareStreams();

        vmWakeSetUp();
        atomic_store(&assignedThread->gone, false);
        if (pthread_create(&assignedThread->handle, NULL, threadStart, args) != 0) {
            pscalRuntimeVmDropStreams(args->streams);
            free(args);
            vmThreadAbandonClaimedSlot(pool, assignedThread, originalGeneration);
            vmThreadJobDestroy(job);
            return -1;
        }

        // pthread_create succeeded: this slot now owns a live, joinable OS
        // thread that only ever gets reaped by a teardown path's
        // pthread_join call (see needsJoin's declaration comment in vm.h) --
        // set this before any other thread can observe the handle as valid.
        atomic_store(&assignedThread->needsJoin, true);
        // The new worker takes the job up like a queued one and signals
        // the assignment (with the job's generation) once its VM is
        // prepared; it always signals, with a NULL thread if it exits
        // first, so this wait is bounded.
        goto await_assignment;
    }

    if (pool->availableWorkers == 0 && !submitOnly) {
        // Every worker is busy or parked on a result nobody has taken yet,
        // and the pool is at its ceiling. Queueing used to wait for a
        // worker to come free with no timeout -- forever when the spawner
        // itself held the unawaited tasks (spawn N, then await them all,
        // at the ceiling). Fail the spawn; the caller reports it. Pool
        // submissions (submitOnly) still queue, and their wait below can
        // be interrupted.
        pthread_mutex_unlock(&pool->threadRegistryLock);
        vmThreadJobDestroy(job);
        return -1;
    }
    pthread_mutex_unlock(&pool->threadRegistryLock);

    if (!vmThreadJobQueuePush(pool->jobQueue, job)) {
        vmThreadJobDestroy(job);
        return -1;
    }

    // Wait for a worker to take the job, polling for interrupts, the
    // caller's own cancellation, pool shutdown, and a pool that has lost
    // its workers. A job still in the queue can be taken back; once a
    // worker has popped it, it always signals.
    bool retry = false;
    bool failed = false;
    pthread_mutex_lock(&job->assignmentMutex);
    while (!job->assignmentSatisfied) {
        struct timespec deadline;
        vmComputeDeadline(&deadline, 100);
        int rc = pscalCondWait(&job->assignmentCond, &job->assignmentMutex, &deadline);
        if (job->assignmentSatisfied || (rc != ETIMEDOUT && rc != EINTR && rc != 0)) {
            break;
        }
        if (rc == 0) {
            continue;
        }
        pthread_mutex_unlock(&job->assignmentMutex);
        bool interrupted = vmConsumeInterruptRequest(vm) || vm->abort_requested;
        pthread_mutex_lock(&pool->threadRegistryLock);
        bool noWorkers = pool->workerCount == 0;
        pthread_mutex_unlock(&pool->threadRegistryLock);
        bool shuttingDown = atomic_load(&pool->shuttingDownWorkers);
        if ((interrupted || noWorkers || shuttingDown) &&
            vmThreadJobQueueRemove(pool->jobQueue, job)) {
            if (noWorkers && !interrupted && !shuttingDown) {
                retry = true;
            } else {
                failed = true;
            }
            pthread_mutex_lock(&job->assignmentMutex);
            break;
        }
        pthread_mutex_lock(&job->assignmentMutex);
    }
    pthread_mutex_unlock(&job->assignmentMutex);
    if (failed) {
        vmThreadJobDestroy(job);
        return -1;
    }
    if (retry) {
        goto claim_worker;
    }

await_assignment:
    // Copy the assignment out, then tell the worker it may free the job --
    // see vmThreadJobAwaitConsumedAndDestroy().
    pthread_mutex_lock(&job->assignmentMutex);
    while (!job->assignmentSatisfied) {
        pscalCondWait(&job->assignmentCond, &job->assignmentMutex, NULL);
    }
    assignedThread = job->assignedThread;
    assignedId = job->assignedThreadId;
    uint32_t assignedGeneration = job->assignedGeneration;
    job->assignmentConsumed = true;
    pthread_cond_broadcast(&job->assignmentCond);
    pthread_mutex_unlock(&job->assignmentMutex);

    if (!assignedThread) {
        return -1;
    }
    if (outGeneration) {
        *outGeneration = assignedGeneration;
    }
    return assignedId;
}

static int createThreadWithArgs(VM* vm,
                                uint32_t entry,
                                ClosureEnvPayload* closureEnv,
                                Symbol* closureSymbol,
                                int argc,
                                const Value* argv,
                                uint32_t* outGeneration) {
    return createThreadJob(vm, THREAD_JOB_BYTECODE, vm ? vm->chunk : NULL, entry, closureEnv, closureSymbol, argc, argv, NULL,
                           NULL, NULL, NULL, -1, NULL, false, NULL, outGeneration);
}

// Backward-compatible helper: no argument provided, pass NIL
static int createThread(VM* vm, uint32_t entry) {
    return createThreadWithArgs(vm, entry, NULL, NULL, 0, NULL, NULL);
}

// The slot `threadId` names in vm's pool, or NULL. With a nonzero
// generation, also NULL unless that job is still the slot's (or the slot
// has had no job since). Callers hold no locks; the generation is
// re-checked under the slot's locks wherever it matters.
static Thread* vmThreadSlot(VM* pool, int threadId) {
    if (!pool || threadId <= 0 || (size_t)threadId >= pool->threadsCommittedCount) {
        return NULL;
    }
    return &pool->threads[threadId];
}

// Whether `generation` (0 = any) still names the job in `thread`. Caller
// holds thread->stateMutex.
static bool vmThreadGenerationMatchesLocked(const Thread* thread, uint32_t generation) {
    return generation == 0 || thread->jobGeneration == generation;
}

// VM 2.0 Phase 5a checkpoint 5a-i: non-blocking "has this task's job
// completed" poll for TaskDone -- reads the slot's finished state under
// resultMutex so builtin.c never has to reach into Thread's fields directly.
// Does not consume or block. A task whose job is no longer in its slot
// (awaited, or released by a cancel, and possibly replaced by a later job)
// reports done: there is nothing left to wait for. Before, a cancelled task
// that had been released reported "not done" forever.
//
// A job that has been asked to stop (cancel or kill) is done too, from the
// moment of the request: its result is never delivered (the slot is
// released as soon as the job returns), so there is nothing to wait for
// either. Before, the answer depended on whether the worker had noticed
// the request yet. The wildcard generation 0 (an Aether Int task id) gets
// the same answers as a real generation: an empty slot is done. It used to
// skip the slot check, so a cancelled request polled by Int id stayed "not
// done" forever once its slot was released.
bool vmTaskIsDone(VM* vm, int threadId, uint32_t generation) {
    Thread* thread = vmThreadSlot(vmThreadPool(vm), threadId);
    if (!thread || !thread->syncInitialized || !thread->stateSyncInitialized) {
        return false;
    }
    pthread_mutex_lock(&thread->stateMutex);
    bool current = thread->currentJob != NULL && vmThreadGenerationMatchesLocked(thread, generation);
    bool stopping = current && (atomic_load(&thread->cancelRequested) || atomic_load(&thread->killRequested));
    pthread_mutex_unlock(&thread->stateMutex);
    if (stopping) {
        vmThreadWake(thread, false);
    }
    if (!current || stopping) {
        return true;
    }
    if (!atomic_load(&thread->inPool)) {
        return false;
    }
    pthread_mutex_lock(&thread->resultMutex);
    bool done = vmThreadJobFinishedLocked(thread);
    pthread_mutex_unlock(&thread->resultMutex);
    return done;
}

bool vmThreadIsRunning(VM* vm, int threadId) {
    Thread* thread = vmThreadSlot(vmThreadPool(vm), threadId);
    if (!thread) {
        return false;
    }
    if (!thread->syncInitialized) {
        return atomic_load(&thread->active);
    }
    pthread_mutex_lock(&thread->resultMutex);
    bool running = atomic_load(&thread->active) && !thread->awaitingReuse;
    pthread_mutex_unlock(&thread->resultMutex);
    if (running && vmThreadStopPending(thread)) {
        vmThreadWake(thread, false);
    }
    return running;
}

int vmSpawnCallbackThread(VM* vm, VMThreadCallback callback, void* user_data, VMThreadCleanup cleanup) {
    if (!vm || !callback) {
        if (cleanup && user_data) {
            cleanup(user_data);
        }
        return -1;
    }
    return createThreadJob(vm, THREAD_JOB_CALLBACK, vm->chunk, 0, NULL, NULL, 0, NULL, callback, cleanup, user_data, NULL, -1,
                           NULL, false, NULL, NULL);
}

// VM 2.0 Phase 5a checkpoint 5a-iii (Docs/pscal_vm2_plan.md Sec 6.1): see
// the vm.h declaration for the full rationale. Unlike vmSpawnCallbackThread,
// guarantees cleanup runs exactly once regardless of why spawning failed
// (not just the narrow !vm||!callback case) -- createThreadJob's own
// internal failure paths (pool exhausted, mmap-growth failed, pthread_create
// failed) call vmThreadJobDestroy, which frees the job's own bookkeeping but
// deliberately never touches job->user_data/cleanup (a job can be destroyed
// before a worker ever picks it up, so "call cleanup" and "destroy the job
// struct" are different concerns) -- so this wrapper closes that gap for
// callers who want a simple, uniform contract.
int vmTaskCreateNative(VM* vm, VMThreadCallback work_fn, void* user_data, VMThreadCleanup cleanup,
                       uint32_t* outGeneration) {
    if (outGeneration) {
        *outGeneration = 0;
    }
    if (!vm || !work_fn) {
        if (cleanup && user_data) {
            cleanup(user_data);
        }
        return -1;
    }
    int id = createThreadJob(vm, THREAD_JOB_CALLBACK, vm->chunk, 0, NULL, NULL, 0, NULL, work_fn, cleanup, user_data, NULL,
                             -1, NULL, false, NULL, outGeneration);
    if (id < 0) {
        // createThreadJob's failure paths destroy the job without running
        // its cleanup; run it here so callers may assume it always runs
        // exactly once. Callers must not free user_data themselves.
        if (cleanup && user_data) {
            cleanup(user_data);
        }
        return -1;
    }
    // The progress counters need no reset here: the worker's job pickup
    // (vmThreadResetResult) zeroes them before the job starts. Writing them
    // from here raced with the job's own progress reports, and indexed the
    // wrong pool when the spawn came from inside a worker.
    return id;
}

void vmTaskReportProgress(VM* threadVm, long long now, long long total) {
    if (!threadVm || !threadVm->owningThread) {
        return;
    }
    atomic_store(&threadVm->owningThread->nativeProgressNow, now);
    atomic_store(&threadVm->owningThread->nativeProgressTotal, total);
}

// Reads the job's progress counters: the live ones while the job holds its
// slot, the ones it finished with once it has been released (awaited or
// cancelled). Both are read under stateMutex, which the slot's release and
// next pickup hold while they reset and replace them, so a poll never sees
// a half-reset pair. Before, a poll after http_await raced the worker's
// slot reset: progress 7 with total 0, or 0/0.
bool vmTaskGetProgress(VM* vm, int threadId, uint32_t generation, long long* outNow, long long* outTotal) {
    Thread* thread = vmThreadSlot(vmThreadPool(vm), threadId);
    if (!thread || !thread->stateSyncInitialized) {
        return false;
    }
    bool found = false;
    long long now = 0, total = 0;
    pthread_mutex_lock(&thread->stateMutex);
    if (thread->currentJob && vmThreadGenerationMatchesLocked(thread, generation)) {
        now = atomic_load(&thread->nativeProgressNow);
        total = atomic_load(&thread->nativeProgressTotal);
        found = true;
    } else if (thread->finishedProgressGeneration != 0 &&
               (generation == 0 || generation == thread->finishedProgressGeneration)) {
        now = thread->finishedProgressNow;
        total = thread->finishedProgressTotal;
        found = true;
    }
    pthread_mutex_unlock(&thread->stateMutex);
    if (found) {
        if (outNow) *outNow = now;
        if (outTotal) *outTotal = total;
    }
    return found;
}

bool vmThreadStopRequested(const VM* threadVm) {
    if (!threadVm || !threadVm->owningThread) {
        return false;
    }
    return atomic_load(&threadVm->owningThread->cancelRequested) ||
           atomic_load(&threadVm->owningThread->killRequested);
}

int vmSpawnBuiltinThread(VM* vm, int builtinId, const char* builtinName, int argCount,
                         const Value* args, bool submitOnly, const char* threadName) {
    if (!vm || builtinId < 0) {
        return -1;
    }
    VmBuiltinFn handler = getVmBuiltinHandlerById(builtinId);
    if (!handler) {
        return -1;
    }
    return createThreadJob(vm, THREAD_JOB_BUILTIN, vm->chunk, 0, NULL, NULL, argCount, args, NULL, NULL, NULL,
                           handler, builtinId, builtinName, submitOnly, threadName, NULL);
}

// --- Stopping a running task (cancel, kill, pool shutdown) ---
//
// Contract between the requester, the worker, and the interpreter loop:
//  * The requester (vmThreadRequestStop) sets the slot's cancelRequested or
//    killRequested and then, under the slot's stateMutex, sets
//    abort_requested on the worker VM running the job. abort_requested is
//    one of the flags the loop's per-instruction check already tests (the
//    inline fast path calls vmConsumeInterruptRequest only when a signal
//    flag or the VM's or its owner's abort/exit flag is set), so no extra
//    test is needed on the hot path; the checks after CALL_BUILTIN and
//    CALL_HOST end the job directly when the request lands during a call.
//  * The worker turns the request into a task-local stop in
//    vmConsumeInterruptRequest (vmTaskStopIfRequested): abort_requested plus
//    runtime_error_raised, so the loop returns INTERPRET_RUNTIME_ERROR
//    without printing anything and the job stores a failed status. Nothing
//    is written to the root VM, so vmHandleGlobalInterrupt never escalates a
//    cancel into a program-wide shutdown.
//  * Code that clears abort_requested while a job runs re-arms it from the
//    slot's flags: the job start in threadStart and interpretBytecode's
//    entry under stateMutex, and the loop's frame-unwind step checks for a
//    pending stop before treating abort_requested as "leave one frame".
//  * Blocking waits (task joins, channel send/receive, mutex lock, the
//    spawn assignment wait) poll vmConsumeInterruptRequest and so see the
//    request within their 100ms poll interval. Native jobs poll
//    vmThreadStopRequested themselves.
//  * A thread that waits in the system can look at nothing. In a call that
//    vmWaitBegin marks (a file's open, a read) it is woken: on a host by a
//    signal that does nothing but end the call, in the app by vproc's waits,
//    which ask vmWaitState now and then. A signal that arrives just before
//    the call begins is lost, so whoever waits for the thread wakes it again
//    (vmStopWorkers, vmEndRun, the joins). A write is let finish: its text
//    would be lost. Ctrl-C breaks it off all the same.
// Previously cancel/kill/shutdown only set the slot flags, which nothing
// running bytecode ever read: TaskCancel on a busy task did nothing (and a
// following TaskAwait hung), and program exit hung in freeVM's join on any
// task still running or blocked in ChannelReceive.

static bool vmThreadStopPending(const Thread* thread) {
    return thread && (atomic_load(&thread->cancelRequested) || atomic_load(&thread->killRequested));
}

#if defined(PSCAL_TARGET_IOS)
static void vmWakeSetUp(void) {
}
#else
static void vmWakeHandler(int signo) {
    (void)signo;
}

static void vmWakeInstall(void) {
    struct sigaction now;
    if (sigaction(SIGURG, NULL, &now) != 0 || (now.sa_flags & SA_SIGINFO) ||
        (now.sa_handler != SIG_DFL && now.sa_handler != SIG_IGN)) {
        return;
    }
    memset(&now, 0, sizeof(now));  // and so without SA_RESTART
    now.sa_handler = vmWakeHandler;
    sigemptyset(&now.sa_mask);
    sigaction(SIGURG, &now, NULL);
}

static void vmWakeSetUp(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, vmWakeInstall);
}

// Ends the marked wait the VM's thread is in, or with FORCE whatever call it is in. The thread must not
// have ended. A script's own trap for the signal is not to run for this.
static void vmWake(VM* vm, bool force) {
    struct sigaction now;
    if (sigaction(SIGURG, NULL, &now) != 0 || (now.sa_flags & SA_SIGINFO) || now.sa_handler != vmWakeHandler) {
        return;
    }
    int seen = VM_WAITING;
    if (atomic_compare_exchange_strong(&vm->waiting, &seen, VM_WAKING)) {
        pthread_kill(vm->runner, SIGURG);
        atomic_store(&vm->waiting, VM_WAITING);
    } else if (force) {
        pthread_kill(vm->runner, SIGURG);
    }
}
#endif

// The same for a worker, if it has been asked to stop. Call without its locks.
static void vmThreadWake(Thread* thread, bool force) {
    pthread_mutex_lock(&thread->stateMutex);
    // The VM leaves the slot, under this lock, before the thread ends.
    const bool here = thread->vm && thread->currentJob && vmThreadStopPending(thread) &&
                      (force || atomic_load(&thread->vm->waiting) != VM_NOT_WAITING);
#if !defined(PSCAL_TARGET_IOS)
    if (here) {
        vmWake(thread->vm, force);
    }
#endif
    pthread_mutex_unlock(&thread->stateMutex);
#if defined(PSCAL_TARGET_IOS)
    if (here) {
        vprocWakeWaits();
    }
#endif
}

// Caller holds thread->stateMutex.
static void vmThreadRequestStopLocked(Thread* thread, bool kill) {
    if (kill) {
        atomic_store(&thread->killRequested, true);
    } else {
        atomic_store(&thread->cancelRequested, true);
    }
    if (thread->vm && thread->currentJob) {
        atomic_store_explicit(&thread->vm->abort_requested, true, memory_order_release);
    }
    pthread_cond_broadcast(&thread->stateCond);
}

static void vmThreadRequestStop(Thread* thread, bool kill) {
    if (!thread || !thread->stateSyncInitialized) {
        return;
    }
    pthread_mutex_lock(&thread->stateMutex);
    vmThreadRequestStopLocked(thread, kill);
    pthread_mutex_unlock(&thread->stateMutex);
    vmThreadWake(thread, false);
    if (thread->syncInitialized) {
        pthread_mutex_lock(&thread->resultMutex);
        pthread_cond_broadcast(&thread->resultCond);
        pthread_mutex_unlock(&thread->resultMutex);
    }
}

// Worker side: if this VM's job has been asked to stop, make the
// interpreter return INTERPRET_RUNTIME_ERROR (silently) and say so.
static bool vmTaskStopIfRequested(VM* vm) {
    if (!vm || !vm->owningThread || !vmThreadStopPending(vm->owningThread)) {
        return false;
    }
    vm->abort_requested = true;
    vm->runtime_error_raised = true;
    return true;
}

// Re-arms a stop request after code reset abort_requested (interpretBytecode's
// entry). Under stateMutex, so it cannot miss a request rung concurrently.
static void vmTaskRearmStopRequest(VM* vm) {
    if (!vm || !vm->owningThread || !vm->owningThread->stateSyncInitialized) {
        return;
    }
    Thread* thread = vm->owningThread;
    pthread_mutex_lock(&thread->stateMutex);
    if (vmThreadStopPending(thread)) {
        vm->abort_requested = true;
        vm->runtime_error_raised = true;
    }
    pthread_mutex_unlock(&thread->stateMutex);
}

// ThreadPause on a running job: the worker blocks here until resumed or
// stopped. Reached from vmConsumeInterruptRequest, i.e. at every slow-path
// poll of the interpreter loop and in every blocking wait. Called with no
// locks held.
static void vmTaskWaitWhilePaused(VM* vm) {
    Thread* thread = vm ? vm->owningThread : NULL;
    if (!thread || !thread->stateSyncInitialized || !atomic_load(&thread->paused)) {
        return;
    }
    pthread_mutex_lock(&thread->stateMutex);
    while (atomic_load(&thread->paused) && !vmThreadStopPending(thread)) {
        struct timespec deadline;
        vmComputeDeadline(&deadline, 100);
        pscalCondWait(&thread->stateCond, &thread->stateMutex, &deadline);
    }
    pthread_mutex_unlock(&thread->stateMutex);
}

static void vmMarkAbortRequested(VM* vm) {
    VM* each[2] = {vm, vm ? vm->threadOwner : NULL};
    for (int i = 0; i < 2; i++) {
        if (each[i]) {
            atomic_store(&each[i]->ended_by_interrupt, true);
            each[i]->abort_requested = true;
            each[i]->exit_requested = true;
            each[i]->suspend_unwind_requested = false;
        }
    }
}

// A shell's line is not over with Ctrl-C the way a program is: a trap may run, and what the line
// leaves behind is the shell's to undo.
static bool vmEndedByInterrupt(VM* vm) {
    return atomic_load(&vm->ended_by_interrupt) && !frontendIsShell();
}

void vmInterruptRun(VM* vm) {
    if (vm) {
        vmMarkAbortRequested(vm);
        (void)vmHandleGlobalInterrupt(vm);
    }
}

void vmInterruptFromHandler(VM* vm) {
    if (!vm) {
        return;
    }
    atomic_store(&vm->ended_by_interrupt, true);  // before the others: see vm.h
    vm->abort_requested = true;
    vm->exit_requested = true;
#if !defined(PSCAL_TARGET_IOS)
    vmLetGoOfPipes(true);
#endif
}

static bool vmIsRootExecutor(const VM* vm) {
    if (!vm) {
        return true;
    }
    const VM* root = vm->threadOwner ? vm->threadOwner : vm;
    return vm == root;
}

// A SIGINT that waits on the program's own task: Ctrl-C reached its group, or a `kill -INT`. A host
// has the signal's handler instead. A shell has both, sees to its signals itself after the command,
// and only has to stop waiting for it.
static bool vmTakeTaskInterrupt(VM* vm) {
    if (!vmIsRootExecutor(vm)) {
        return false;
    }
    if (frontendIsShell()) {
        return shellRuntimeInterruptPending();
    }
    if (!vprocTakeInterrupt()) {
        return false;
    }
    vmInterruptRun(vm);
    return true;
}

// The same where nothing but Ctrl-C is asked for, with what a host's handler has noted. The main program
// takes it for all of its threads.
static bool vmTakePendingInterrupt(VM* vm) {
    if (!vmIsRootExecutor(vm) || frontendIsShell()) {
        return false;
    }
#if !defined(PSCAL_TARGET_IOS)
    if (pscalRuntimeSigintPending() && pscalRuntimeConsumeSigint()) {
        vmInterruptRun(vm);
        return true;
    }
#endif
    return vmTakeTaskInterrupt(vm);
}

bool vmIsEnding(VM* vm) {
    VM* root = vmThreadPool(vm);
    return root && (atomic_load(&root->ended_by_call) != 0 || vmEndedByInterrupt(root) ||
                    vmThreadStopPending(vm->owningThread));
}

bool vmFailedAtItsEnd(VM* vm) {
    if (!vm || frontendIsShell()) {
        return false;
    }
    (void)vmTakePendingInterrupt(vm);
    if (!vmIsEnding(vm)) {
        return false;
    }
    (void)vmStopHere(vm);
    return true;
}

#if defined(PSCAL_TARGET_IOS)
// Ctrl-C has ended this thread's last run (vmForgetInterrupt).
static PSCAL_THREAD_LOCAL bool gVmRunWasInterrupted = false;

int vmWaitState(void) {
    VM* vm = pscalRunVm();
    VM* root = vmThreadPool(vm);
    if (frontendIsShell() && !(vm && vm->owningThread)) {
        return VPROC_WAIT_IS_NOT_A_PROGRAMS;
    }
    if (!vm) {  // a front end that reads the source, or closes what the program has left open
        return gVmRunWasInterrupted ? VPROC_WAIT_IS_OVER : VPROC_WAIT_ENDS_WITH_INTERRUPT;
    }
    if (vm->owningThread && !vmThreadStopPending(vm->owningThread)) {
        return VPROC_WAIT_IS_NOT_A_PROGRAMS;  // the main program sees to Ctrl-C
    }
    if (vmEndedByInterrupt(root) || (atomic_load(&vm->waiting) != VM_NOT_WAITING && vmIsEnding(vm))) {
        return VPROC_WAIT_IS_OVER;
    }
    return VPROC_WAIT_ENDS_WITH_INTERRUPT;
}
#else
// Every print holds the stream's lock.
static bool vmNobodyPrints(void) {
    if (ftrylockfile(stdout) != 0) {
        return false;
    }
    funlockfile(stdout);
    return true;
}
#endif

#define VM_HALT_WAIT_MS 1000

// Asks the run's workers to stop and waits until they have ended. One that writes ends its write first,
// however long the reader takes, as a C program's exit() has it. With LIMIT_MS (after a halt; else -1) that
// is broken off after so long, and with Ctrl-C at once. False when a worker doesn't end even so.
static bool vmStopWorkers(VM* vm, int limit_ms) {
#if defined(PSCAL_TARGET_IOS)
    (void)limit_ms;  // the workers' waits look for Ctrl-C themselves, and a kill ends the join
#else
    const bool program = vmIsRootExecutor(vm) && !frontendIsShell();
    long waited_us = 0, pressed_us = 0;
#endif
    atomic_store(&vm->shuttingDownWorkers, true);
    if (vm->jobQueue) {
        pthread_mutex_lock(&vm->jobQueue->mutex);
        vm->jobQueue->shuttingDown = true;
        pthread_cond_broadcast(&vm->jobQueue->cond);
        pthread_mutex_unlock(&vm->jobQueue->mutex);
    }
#if !defined(PSCAL_TARGET_IOS)
    bool let_go = false;
#endif
    // A worker that was starting another one when the pool closed makes a second round necessary.
    for (bool again = true; again;) {
        again = false;
        pthread_mutex_lock(&vm->threadRegistryLock);
        const size_t slots = vm->threadsCommittedCount;
        pthread_mutex_unlock(&vm->threadRegistryLock);
        // All of them before the first wait: each may take a while to notice.
        for (size_t i = 1; i < slots; ++i) {
            if (atomic_load(&vm->threads[i].inPool)) {
                // Reaches a job that is still running, too: setting killRequested alone left a busy or
                // channel-blocked task running and this wait lasting forever.
                vmThreadRequestStop(&vm->threads[i], true);
            }
        }
        for (size_t i = 1; i < slots; ++i) {
            Thread* thread = &vm->threads[i];
            // Gate on needsJoin, not inPool/active: an idle worker may have woken and left (clearing
            // inPool/active) before this loop reaches its slot, so reading those here would skip the join
            // and leak the finished OS thread (see needsJoin's vm.h comment).
            if (!atomic_load(&thread->needsJoin)) {
                again = again || atomic_load(&thread->inPool);
                continue;
            }
#if !defined(PSCAL_TARGET_IOS)
            useconds_t pause_us = 50;
            while (atomic_load(&thread->inPool)) {
                usleep(pause_us);
                waited_us += pause_us;
                bool force = false;
                if (program && (vmEndedByInterrupt(vm) || vmTakePendingInterrupt(vm))) {
                    force = true;
                    pressed_us += pause_us;
                } else if (limit_ms >= 0 && waited_us >= limit_ms * 1000L && vmNobodyPrints()) {
                    force = true;
                }
                if (force && (pressed_us > VM_HALT_WAIT_MS * 1000L ||
                              (limit_ms >= 0 && waited_us >= 2 * limit_ms * 1000L))) {
                    return false;
                }
                if (force && !let_go) {
                    vmLetGoOfPipes(false);
                    let_go = true;
                }
                vmThreadWake(thread, force);
                if (pause_us < 20000) {
                    pause_us *= 2;
                }
            }
#endif
            pthread_join(thread->handle, NULL);
            atomic_store(&thread->active, false);
            atomic_store(&thread->needsJoin, false);
            atomic_store(&thread->inPool, false);
            again = true;
        }
        if (again) {
            sched_yield();
        }
    }
    return true;
}

// HOW is what ended_by_call gets, unless another call or Ctrl-C has ended the run before.
static bool vmEndRun(VM* vm, int how) {
    VM* root = vmThreadPool(vm);
    (void)vmRunLockRelease(vm);  // the main program may be waiting for it
    int running = 0;
    if (!vmEndedByInterrupt(root)) {
        atomic_compare_exchange_strong(&root->ended_by_call, &running, how);
    }
    // After that: the main program looks why when it sees its flags.
    (void)vmStopHere(root);
    if (vm == root) {
        return true;
    }
    (void)vmStopHere(vm);
#if defined(PSCAL_TARGET_IOS)
    if (atomic_load(&root->waiting) != VM_NOT_WAITING) {
        vprocWakeWaits();
    }
#else
    // Its answer is to ask this thread to stop (vmStopWorkers).
    useconds_t pause_us = 50;
    for (long waited_us = 0; !vmThreadStopPending(vm->owningThread); waited_us += pause_us) {
        const bool force = waited_us >= VM_HALT_WAIT_MS * 1000L && vmNobodyPrints();
        if (force && waited_us >= 2 * VM_HALT_WAIT_MS * 1000L) {
            return false;
        }
        if (force) {
            vmLetGoOfPipes(false);
        }
        vmWake(root, force);
        if (pause_us < 20000) {
            pause_us *= 2;
        }
        usleep(pause_us);
    }
#endif
    return true;
}

bool vmRaiseEndsRun(VM* vm) {
    return vmEndRun(vm, -1);
}

bool vmHaltRun(VM* vm, int status) {
    if (!vm || frontendIsShell()) {
        return false;
    }
    VM* root = vmThreadPool(vm);
    if (atomic_load(&root->ended_by_call) != 0 || (vm != root && vmIsEnding(vm))) {
        (void)vmStopHere(vm);
        return true;
    }
#if !defined(PSCAL_TARGET_IOS)
    if (vm == root && !vm->has_exit_code) {
        // glibc's exit() waits for a stream that another thread is reading.
        (void)vmRunLockRelease(vm);
        (void)vmStopWorkers(vm, VM_HALT_WAIT_MS);
        return false;
    }
#endif
    return vmEndRun(vm, 1 + (status & 0xFF));
}

static bool vmConsumeInterruptRequest(VM* vm) {
    return vmConsumeInterruptFlags(vm) || vmTakeTaskInterrupt(vm);
}

static bool vmConsumeInterruptFlags(VM* vm) {
    // A worker's own job: stop and pause requests (see the stop contract
    // above vmThreadRequestStop).
    if (vm && vm->owningThread) {
        if (vmTaskStopIfRequested(vm)) {
            return true;
        }
        if (atomic_load(&vm->owningThread->paused)) {
            vmTaskWaitWhilePaused(vm);
            if (vmTaskStopIfRequested(vm)) {
                return true;
            }
        }
    }
    VM* root = vm ? (vm->threadOwner ? vm->threadOwner : vm) : NULL;
    bool poll_runtime_signal = (vm == NULL) || vmIsRootExecutor(vm);
#if defined(PSCAL_TARGET_IOS)
    bool allow_runtime_signal = false;
    if (poll_runtime_signal) {
        allow_runtime_signal = vmRuntimeSignalAppliesCached(root ? root : vm, "consume-int");
    }
#else
    bool allow_runtime_signal = true;
    (void)poll_runtime_signal;
#endif
 #if defined(PSCAL_TARGET_IOS)
    if (poll_runtime_signal && vmIosDebugEnabled()) {
        static _Thread_local uint64_t tlsLastHeartbeatNs = 0;
        uint64_t now_ns = vmNowMonoNs();
        if (now_ns > 0 && (tlsLastHeartbeatNs == 0 || now_ns - tlsLastHeartbeatNs >= 1000000000ull)) {
            vmIosDebugLogf("[vm-int] heartbeat vm=%p root=%p allow=%d abort=%d exit=%d sigflag=%d sigseen=%d",
                           (void*)vm,
                           (void*)root,
                           allow_runtime_signal ? 1 : 0,
                           root ? (root->abort_requested ? 1 : 0) : 0,
                           root ? (root->exit_requested ? 1 : 0) : 0,
                           pscalRuntimeInterruptFlag() ? 1 : 0,
                           pscalRuntimeSigintPending() ? 1 : 0);
            tlsLastHeartbeatNs = now_ns;
        }
    }
 #endif
    if (poll_runtime_signal && vmHandleGlobalInterrupt(root)) {
        return true;
    }
    if (poll_runtime_signal &&
        allow_runtime_signal &&
        pscalRuntimeSigintPending() &&
        pscalRuntimeConsumeSigint()) {
        vmInterruptRun(root);
        return true;
    }
    if (root && root == vm && (root->abort_requested || root->exit_requested)) {
        return true;
    }
    // A worker's waits end on a program abort. The root's exit_requested
    // alone is an Exit leaving one of main's frames, which used to interrupt
    // any worker that happened to poll in that instant -- and the waits
    // cancel the task they wait for when interrupted. Stopping the workers
    // at shutdown or on an interrupt goes through vmThreadRequestStop.
    if (root && root != vm && root->abort_requested) {
        (void)vmStopHere(vm);  // it must not go on without what it waited for until the request comes
        return true;
    }
    if (vm && vm != root && (vm->abort_requested || vm->exit_requested)) {
        return true;
    }
    return false;
}

static bool vmConsumeSuspendRequest(VM* vm) {
    VM* root = vm ? (vm->threadOwner ? vm->threadOwner : vm) : NULL;
    bool poll_runtime_signal = (vm == NULL) || vmIsRootExecutor(vm);
#if defined(PSCAL_TARGET_IOS)
    bool allow_runtime_signal = poll_runtime_signal &&
                                vmRuntimeSignalAppliesCached(root ? root : vm, "consume-suspend");
#else
    bool allow_runtime_signal = true;
    (void)poll_runtime_signal;
#endif
    if (!allow_runtime_signal || !pscalRuntimeConsumeSigtstp()) {
        return false;
    }
#if defined(PSCAL_TARGET_IOS)
    if (!vmShouldUseCooperativeSuspendForCurrentVproc() &&
        vmRequestHardSuspendCurrentVproc()) {
        (void)vprocWaitIfStopped(vprocCurrent());
        return false;
    }
#endif
    VM* target = root ? root : vm;
    if (target) {
        target->abort_requested = false;
        target->exit_requested = true;
        target->suspend_unwind_requested = true;
        target->current_builtin_name = "signal";
    }
    shellRuntimeSetLastStatus(128 + SIGTSTP);
    return true;
}

static bool vmHandleGlobalInterrupt(VM* vm) {
#if defined(PSCAL_TARGET_IOS)
    bool allow_runtime_signal = vmRuntimeSignalAppliesCached(vm, "handle-global");
#else
    bool allow_runtime_signal = true;
#endif
    bool pending = allow_runtime_signal && (pscalRuntimeInterruptFlag() || pscalRuntimeSigintPending());
    const bool from_signal = pending;
    if (!pending && vm) {
        // A worker VM whose own job failed keeps abort_requested (with
        // runtime_error_raised) until its next job resets it. That failure is
        // reported through the job's thread status; it is not a request to
        // stop the program. The workers it spawned poll it as their owner,
        // and escalating it here shut every worker down and set the root's
        // exit_requested, so the program ended early with exit 0, or a joiner
        // deadlocked. A shutdown or an exit still sets exit_requested.
        bool workerJobFailed = vm->threadOwner && vm->threadOwner != vm &&
                               vm->runtime_error_raised && !vm->exit_requested;
        pending = !workerJobFailed && (vm->abort_requested || vm->exit_requested);
    }
    if (!pending) {
        return false;
    }

    VM* root = vm ? (vm->threadOwner ? vm->threadOwner : vm) : NULL;
    if (root) {
        if (from_signal) {
            atomic_store(&root->ended_by_interrupt, true);
        }
        root->abort_requested = true;
        root->exit_requested = true;
        root->suspend_unwind_requested = false;
        atomic_store(&root->shuttingDownWorkers, true);
        if (root->jobQueue) {
            pthread_mutex_lock(&root->jobQueue->mutex);
            root->jobQueue->shuttingDown = true;
            pthread_cond_broadcast(&root->jobQueue->cond);
            pthread_mutex_unlock(&root->jobQueue->mutex);
        }
        for (size_t i = 1; i < root->threadsCommittedCount; ++i) {
            Thread* thread = &root->threads[i];
            if (!atomic_load(&thread->inPool)) {
                continue;
            }
            // Native jobs poll cancelRequested; bytecode jobs stop through
            // vmThreadRequestStop, which also reaches the worker VM under the
            // slot's stateMutex (it used to be written here unlocked while
            // an exiting worker could be freeing it).
            atomic_store(&thread->cancelRequested, true);
            vmThreadRequestStop(thread, true);
        }
        vmThreadJobQueueWake(root->jobQueue);
    }
    if (allow_runtime_signal) {
        pscalRuntimeClearInterruptFlag();
    }
    return true;
}

static void vmComputeDeadline(struct timespec* out, long millis) {
    if (!out) {
        return;
    }
    clock_gettime(CLOCK_REALTIME, out);
    out->tv_nsec += millis * 1000000L;
    out->tv_sec += out->tv_nsec / 1000000000L;
    out->tv_nsec = out->tv_nsec % 1000000000L;
}

void vmThreadStoreResult(VM* vm, const Value* result, bool success) {
    if (!vm || !vm->owningThread) {
        return;
    }
    Thread* thread = vm->owningThread;
    pthread_mutex_lock(&thread->resultMutex);
    if (thread->resultReady) {
        freeValue(&thread->resultValue);
        thread->resultReady = false;
    }
    if (result) {
        thread->resultValue = makeCopyOfValue(result);
    } else {
        thread->resultValue = makeNil();
    }
    thread->resultReady = true;
    thread->resultConsumed = false;
    thread->statusFlag = success;
    thread->statusReady = true;
    thread->statusConsumed = false;
    pthread_cond_broadcast(&thread->resultCond);
    pthread_mutex_unlock(&thread->resultMutex);
}

// Hand a finished slot back to its worker. Lock order is threadRegistryLock
// -> stateMutex -> resultMutex, as in threadStart's exit path and
// vmThreadResetResult. Acts only while the worker is parked for this job
// (awaitingReuse set, readyForReuse not yet) and, with a nonzero generation,
// only for that job, which vmThreadAwaitRelease makes exact, so a repeated or
// late release is a no-op. It also counts the worker as available here,
// before waking it: a spawn issued straight after the release (a
// spawn/wait/consume loop) used to find availableWorkers == 0 until the woken
// worker got back to vmThreadJobQueuePop, and started a second worker
// instead (thread_worker_reuse.exsh's "unique:2").
static void vmThreadReleaseForReuse(VM* owner, Thread* thread, uint32_t generation) {
    pthread_mutex_lock(&owner->threadRegistryLock);
    pthread_mutex_lock(&thread->stateMutex);
    pthread_mutex_lock(&thread->resultMutex);
    bool parked = thread->awaitingReuse;
    pthread_mutex_unlock(&thread->resultMutex);
    if (parked && !thread->readyForReuse && vmThreadGenerationMatchesLocked(thread, generation)) {
        if (!thread->idle) {
            thread->idle = true;
            owner->availableWorkers++;
        }
        thread->readyForReuse = true;
        pthread_cond_broadcast(&thread->stateCond);
    }
    pthread_mutex_unlock(&thread->stateMutex);
    pthread_mutex_unlock(&owner->threadRegistryLock);
}

// A joiner waits holding the joined thread's resultMutex, but an interrupt
// poll can run vmHandleGlobalInterrupt, which locks every thread's
// resultMutex to wake its waiters: polling with the lock held deadlocked the
// joiner on itself (a nested par branch that failed hung the program). Poll
// with it released; the caller rechecks the job state after re-locking.
static bool vmJoinPollInterruptUnlocked(VM* vm, Thread* thread) {
    pthread_mutex_unlock(&thread->resultMutex);
    bool interrupted = vmConsumeInterruptRequest(vm);
    if (vmThreadStopPending(thread)) {
        vmThreadWake(thread, false);
    }
    pthread_mutex_lock(&thread->resultMutex);
    return interrupted;
}

typedef enum {
    VM_JOIN_FINISHED,  // the job has finished (resultMutex still held)
    VM_JOIN_NOTHING,   // no job to wait for: consumed, released, or a stale generation
    VM_JOIN_INVALID,   // the id names no pool slot
    VM_JOIN_FAILED     // a wait on the caller's own slot, or an interrupted wait
} VmJoinOutcome;

static bool vmThreadSlotHoldsGeneration(Thread* thread, uint32_t generation) {
    return generation == 0 || __atomic_load_n(&thread->jobGeneration, __ATOMIC_ACQUIRE) == generation;
}

// Waits until the job in `thread` (of `generation`, 0 = whatever job it
// holds) has finished. Called and returns with thread->resultMutex held.
// `caller` is the VM doing the waiting: it is polled for interrupts and for
// its own cancellation, and a wait on its own slot fails with a runtime
// error instead of deadlocking.
static VmJoinOutcome vmThreadWaitFinishedLocked(VM* pool, VM* caller, int threadId, Thread* thread,
                                                uint32_t generation) {
    for (;;) {
        if (!vmThreadSlotHoldsGeneration(thread, generation)) {
            return VM_JOIN_NOTHING;
        }
        if (vmThreadJobFinishedLocked(thread)) {
            return VM_JOIN_FINISHED;
        }
        if (!atomic_load(&thread->active) && !thread->awaitingReuse) {
            return VM_JOIN_NOTHING;
        }
        if (caller && caller->owningThread == thread) {
            pthread_mutex_unlock(&thread->resultMutex);
            runtimeError(caller, "VM Error: thread %d cannot wait for itself.", threadId);
            pthread_mutex_lock(&thread->resultMutex);
            return VM_JOIN_FAILED;
        }
        if (vmJoinPollInterruptUnlocked(caller ? caller : pool, thread)) {
            pthread_mutex_unlock(&thread->resultMutex);
            if (vmThreadSlotHoldsGeneration(thread, generation)) {
                vmThreadStopJob(pool, threadId, generation, false);
            }
            pthread_mutex_lock(&thread->resultMutex);
            return VM_JOIN_FAILED;
        }
        if (vmThreadJobFinishedLocked(thread) || !vmThreadSlotHoldsGeneration(thread, generation)) {
            continue;
        }
        struct timespec deadline;
        vmComputeDeadline(&deadline, 100);
        int wait_status = pscalCondWait(&thread->resultCond, &thread->resultMutex, &deadline);
        if (wait_status != 0 && wait_status != ETIMEDOUT && wait_status != EINTR) {
            return VM_JOIN_FAILED;
        }
    }
}

static bool vmThreadTakeResultInPool(VM* pool, VM* caller, int threadId, uint32_t generation, Value* outResult,
                                     bool takeValue, bool* outStatus, bool takeStatus) {
    Thread* thread = vmThreadSlot(pool, threadId);
    if (!thread || !thread->syncInitialized) {
        return false;
    }

    pthread_mutex_lock(&thread->resultMutex);
    if (vmThreadWaitFinishedLocked(pool, caller, threadId, thread, generation) != VM_JOIN_FINISHED) {
        pthread_mutex_unlock(&thread->resultMutex);
        return false;
    }

    if (outStatus) {
        *outStatus = thread->statusFlag;
    }
    if (takeStatus) {
        thread->statusConsumed = true;
    }

    if (takeValue) {
        if (thread->resultReady) {
            if (outResult) {
                *outResult = thread->resultValue;
            } else {
                freeValue(&thread->resultValue);
            }
            thread->resultValue = makeNil();
            thread->resultReady = false;
        } else if (outResult) {
            *outResult = makeNil();
        }
        thread->resultConsumed = true;
    } else if (outResult) {
        if (thread->resultReady) {
            *outResult = makeCopyOfValue(&thread->resultValue);
        } else {
            *outResult = makeNil();
        }
    }

    bool releaseWorker = false;
    if (thread->statusConsumed && (!thread->resultReady || thread->resultConsumed)) {
        if (thread->resultReady) {
            freeValue(&thread->resultValue);
            thread->resultValue = makeNil();
            thread->resultReady = false;
        }
        thread->statusReady = false;
        thread->statusConsumed = false;
        thread->resultConsumed = false;
        releaseWorker = true;
    }
    pthread_mutex_unlock(&thread->resultMutex);

    if (releaseWorker) {
        vmThreadReleaseForReuse(pool, thread, generation);
    }
    return true;
}

bool vmThreadTakeResult(VM* vm, int threadId, Value* outResult, bool takeValue, bool* outStatus, bool takeStatus) {
    return vmThreadTakeResultInPool(vmThreadPool(vm), vm, threadId, 0, outResult, takeValue, outStatus, takeStatus);
}

bool vmTaskTakeResult(VM* vm, int threadId, uint32_t generation, Value* outResult, bool* outStatus) {
    return vmThreadTakeResultInPool(vmThreadPool(vm), vm, threadId, generation, outResult, true, outStatus, true);
}

static VmJoinOutcome joinThreadInternal(VM* pool, VM* caller, int id) {
    Thread* thread = vmThreadSlot(pool, id);
    if (!thread || !atomic_load(&thread->inPool) || !thread->syncInitialized) {
        return VM_JOIN_INVALID;
    }
    pthread_mutex_lock(&thread->resultMutex);
    VmJoinOutcome outcome = vmThreadWaitFinishedLocked(pool, caller, id, thread, 0);
    pthread_mutex_unlock(&thread->resultMutex);
    return outcome;
}

// VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2): Channel
// blocking Send/Receive follow the identical wait-loop shape
// vmThreadTakeResult/joinThreadInternal above already established --
// pthread_cond_timedwait on a 100ms deadline, rechecking cancellation and
// the general interrupt-request hook on every wake rather than a single
// unbounded wait. Two differences from those functions' cancellation
// check: (1) there is no single "the thread this operation is about" to
// call vmThreadCancel on the way those functions' vmConsumeInterruptRequest
// callers do -- a channel op blocks the CALLING thread itself, not some
// other thread's job, so on interrupt this just unblocks and returns
// rather than canceling anything; (2) it additionally polls the calling
// thread's OWN Thread.cancelRequested (via vm->owningThread, NULL when
// running on the main/root VM) so a task blocked on
// ChannelSend/ChannelReceive actually wakes when TaskCancel'd -- the same
// poll-don't-callback pattern 5a-iii's HTTP async cancellation uses (see
// httpJobCancelRequested's comment in builtin_network_api.c for why a
// callback-based hook was tried and reverted there).
//
// vmConsumeInterruptRequest covers the calling task's own cancel, kill and
// pool shutdown (see vmThreadRequestStop); this used to test cancel alone, so
// a task blocked here at program exit (kill) never woke and freeVM's join
// hung. Called with ch->lock released: the poll can block (a paused task)
// and takes other locks.
static bool vmChannelOperationInterrupted(VM* vm, ChannelObj* ch) {
    if (!vm) {
        return false;
    }
    pthread_mutex_unlock(&ch->lock);
    bool interrupted = vmConsumeInterruptRequest(vm);
    pthread_mutex_lock(&ch->lock);
    return interrupted;
}

VmChannelStatus vmChannelSend(VM* vm, ChannelObj* ch, Value value) {
    if (!ch) {
        freeValue(&value);
        return VM_CHANNEL_CLOSED;
    }
    pthread_mutex_lock(&ch->lock);
    while (ch->count >= ch->capacity && !ch->closed) {
        if (vmChannelOperationInterrupted(vm, ch)) {
            pthread_mutex_unlock(&ch->lock);
            freeValue(&value);
            return VM_CHANNEL_INTERRUPTED;
        }
        if (ch->count < ch->capacity || ch->closed) {
            continue; // changed while the lock was released for the poll
        }
        struct timespec deadline;
        vmComputeDeadline(&deadline, 100);
        int wait_status = pscalCondWait(&ch->notFull, &ch->lock, &deadline);
        if (wait_status == ETIMEDOUT || wait_status == EINTR) {
            continue;
        }
        if (wait_status != 0) {
            pthread_mutex_unlock(&ch->lock);
            freeValue(&value);
            return VM_CHANNEL_INTERRUPTED;
        }
    }
    if (ch->closed) {
        pthread_mutex_unlock(&ch->lock);
        freeValue(&value);
        return VM_CHANNEL_CLOSED;
    }
    size_t tail = (ch->head + ch->count) % ch->capacity;
    ch->buf[tail] = value; // ownership transferred into the ring buffer
    ch->count++;
    pthread_cond_signal(&ch->notEmpty); // one item added -- wake at most one receiver, not all
    pthread_mutex_unlock(&ch->lock);
    return VM_CHANNEL_OK;
}

VmChannelStatus vmChannelReceive(VM* vm, ChannelObj* ch, Value* outValue) {
    if (!ch) {
        if (outValue) *outValue = makeNil();
        return VM_CHANNEL_CLOSED;
    }
    pthread_mutex_lock(&ch->lock);
    while (ch->count == 0 && !ch->closed) {
        if (vmChannelOperationInterrupted(vm, ch)) {
            pthread_mutex_unlock(&ch->lock);
            if (outValue) *outValue = makeNil();
            return VM_CHANNEL_INTERRUPTED;
        }
        if (ch->count > 0 || ch->closed) {
            continue; // changed while the lock was released for the poll
        }
        struct timespec deadline;
        vmComputeDeadline(&deadline, 100);
        int wait_status = pscalCondWait(&ch->notEmpty, &ch->lock, &deadline);
        if (wait_status == ETIMEDOUT || wait_status == EINTR) {
            continue;
        }
        if (wait_status != 0) {
            pthread_mutex_unlock(&ch->lock);
            if (outValue) *outValue = makeNil();
            return VM_CHANNEL_INTERRUPTED;
        }
    }
    if (ch->count == 0) {
        // Closed and drained -- not an error, see VmChannelStatus's comment.
        pthread_mutex_unlock(&ch->lock);
        if (outValue) *outValue = makeNil();
        return VM_CHANNEL_CLOSED;
    }
    Value v = ch->buf[ch->head];
    ch->buf[ch->head] = makeNil(); // vacated slot cleared, no dangling ownership
    ch->head = (ch->head + 1) % ch->capacity;
    ch->count--;
    pthread_cond_signal(&ch->notFull); // one slot freed -- wake at most one sender, not all
    pthread_mutex_unlock(&ch->lock);
    if (outValue) {
        *outValue = v; // ownership transferred out to the caller
    } else {
        freeValue(&v);
    }
    return VM_CHANNEL_OK;
}

VmChannelStatus vmChannelTrySend(ChannelObj* ch, Value value) {
    if (!ch) {
        freeValue(&value);
        return VM_CHANNEL_CLOSED;
    }
    pthread_mutex_lock(&ch->lock);
    if (ch->closed) {
        pthread_mutex_unlock(&ch->lock);
        freeValue(&value);
        return VM_CHANNEL_CLOSED;
    }
    if (ch->count >= ch->capacity) {
        pthread_mutex_unlock(&ch->lock);
        freeValue(&value);
        return VM_CHANNEL_WOULD_BLOCK;
    }
    size_t tail = (ch->head + ch->count) % ch->capacity;
    ch->buf[tail] = value;
    ch->count++;
    pthread_cond_signal(&ch->notEmpty);
    pthread_mutex_unlock(&ch->lock);
    return VM_CHANNEL_OK;
}

VmChannelStatus vmChannelTryReceive(ChannelObj* ch, Value* outValue) {
    if (!ch) {
        if (outValue) *outValue = makeNil();
        return VM_CHANNEL_CLOSED;
    }
    pthread_mutex_lock(&ch->lock);
    if (ch->count == 0) {
        VmChannelStatus status = ch->closed ? VM_CHANNEL_CLOSED : VM_CHANNEL_WOULD_BLOCK;
        pthread_mutex_unlock(&ch->lock);
        if (outValue) *outValue = makeNil();
        return status;
    }
    Value v = ch->buf[ch->head];
    ch->buf[ch->head] = makeNil();
    ch->head = (ch->head + 1) % ch->capacity;
    ch->count--;
    pthread_cond_signal(&ch->notFull);
    pthread_mutex_unlock(&ch->lock);
    if (outValue) {
        *outValue = v;
    } else {
        freeValue(&v);
    }
    return VM_CHANNEL_OK;
}

void vmChannelClose(ChannelObj* ch) {
    if (!ch) {
        return;
    }
    pthread_mutex_lock(&ch->lock);
    ch->closed = true; // monotonic -- never reset to false
    pthread_cond_broadcast(&ch->notEmpty); // wake EVERY blocked receiver, not just one
    pthread_cond_broadcast(&ch->notFull);  // wake EVERY blocked sender, not just one
    pthread_mutex_unlock(&ch->lock);
}

bool vmChannelIsClosed(ChannelObj* ch) {
    if (!ch) {
        return true; // a nil/never-created channel is inert, same as a closed one
    }
    pthread_mutex_lock(&ch->lock);
    bool closed = ch->closed;
    pthread_mutex_unlock(&ch->lock);
    return closed;
}

// Joins a thread by integer id (WaitForThread): waits for its job, consumes
// the status, and hands the slot back unless a result value is still waiting
// for ThreadGetResult. False when the id names no pool slot (this used to
// report success for any id), when it names the caller's own slot, or when
// the wait was interrupted. A slot whose job was already consumed counts as
// joined, as before.
bool vmJoinThreadById(VM* vm, int id) {
    return vmJoinThreadByIdWithStatus(vm, id, NULL, NULL);
}

/* The join takes the stored status to free the worker. It used to throw it
 * away, so WaitForThread then found nothing to read and fell back to 0
 * ("success") for a task whose builtin had failed: task_wait returned 0 for
 * `task_spawn("sleep", "s", "abc")` (a model tester, 2026-11-30). The status
 * it takes is handed back here. */
bool vmJoinThreadByIdWithStatus(VM* vm, int id, bool* outStatus, bool* outHaveStatus) {
    VM* pool = vmThreadPool(vm);
    VmJoinOutcome outcome = joinThreadInternal(pool, vm, id);
    if (outHaveStatus) *outHaveStatus = false;
    if (outcome == VM_JOIN_INVALID || outcome == VM_JOIN_FAILED) {
        return false;
    }

    /* Ensure any pending status/result is consumed so the worker can be reused. */
    bool status = true;
    bool took = vmThreadTakeResultInPool(pool, vm, id, 0, NULL, false, &status, true);
    if (outHaveStatus) *outHaveStatus = took;
    if (outStatus) *outStatus = status;
    Thread *thread = vmThreadSlot(pool, id);
    if (thread && atomic_load(&thread->inPool) && thread->syncInitialized) {
        // vmThreadTakeResult already released the slot if nothing is left
        // to consume; a status still standing means a result value is
        // pending for ThreadGetResult, which releases it then. With no
        // status left, release again: it is a no-op unless the worker
        // is still parked for this job.
        pthread_mutex_lock(&thread->resultMutex);
        bool nothing_pending = !thread->statusReady;
        pthread_mutex_unlock(&thread->resultMutex);
        if (nothing_pending) {
            vmThreadReleaseForReuse(pool, thread, 0);
        }
    }
    return true;
}

bool vmThreadAssignName(VM* vm, int threadId, const char* name) {
    VM* pool = vmThreadPool(vm);
    Thread* thread = vmThreadSlot(pool, threadId);
    if (!thread) {
        return false;
    }
    pthread_mutex_lock(&pool->threadRegistryLock);
    if (!atomic_load(&thread->inPool)) {
        pthread_mutex_unlock(&pool->threadRegistryLock);
        return false;
    }
    vmThreadAssignInternalName(thread, threadId, name);
    pthread_mutex_unlock(&pool->threadRegistryLock);
    return true;
}

int vmThreadFindIdByName(VM* vm, const char* name) {
    VM* pool = vmThreadPool(vm);
    if (!pool || !name) {
        return -1;
    }
    for (size_t i = 1; i < pool->threadsCommittedCount; ++i) {
        Thread* thread = &pool->threads[i];
        if (!atomic_load(&thread->inPool)) {
            continue;
        }
        if (strncmp(thread->name, name, THREAD_NAME_MAX) == 0) {
            return (int)i;
        }
    }
    return -1;
}

// Pause is cooperative: the worker blocks at its next interrupt poll
// (vmConsumeInterruptRequest -> vmTaskWaitWhilePaused) until resumed,
// cancelled or killed. A job that has not started yet waits in
// vmThreadAwaitResume instead.
bool vmThreadPause(VM* vm, int threadId) {
    Thread* thread = vmThreadSlot(vmThreadPool(vm), threadId);
    if (!thread || !atomic_load(&thread->inPool)) {
        return false;
    }
    atomic_store(&thread->paused, true);
    vmThreadWakeStateWaiters(thread);
    return true;
}

bool vmThreadResume(VM* vm, int threadId) {
    Thread* thread = vmThreadSlot(vmThreadPool(vm), threadId);
    if (!thread || !atomic_load(&thread->inPool)) {
        return false;
    }
    atomic_store(&thread->paused, false);
    vmThreadWakeStateWaiters(thread);
    return true;
}

// Cancel (or kill) the job in a slot. A running job is asked to stop (the
// stop contract above vmThreadRequestStop) and its slot is released once it
// has finished, as cancel always did. A finished job nobody awaited is
// released now (its result is dropped). A slot without a job -- idle, or
// holding a later job than `generation` names -- is left alone: a stale
// cancel used to kill whatever job had reused the slot, or retire an idle
// worker that the pool still counted as available.
//
// VM 2.0 Phase 5a checkpoint 5a-iii: native (non-bytecode) work has no
// interpreter safe points; native work_fn implementations poll
// vmThreadStopRequested at their own safe points (e.g. HTTP async's curl
// progress callback). An earlier per-slot native-cancel hook raced the
// worker's own job pickup and was removed.
static bool vmThreadStopJob(VM* pool, int threadId, uint32_t generation, bool kill) {
    Thread* thread = vmThreadSlot(pool, threadId);
    if (!thread || !atomic_load(&thread->inPool) || !thread->stateSyncInitialized) {
        return false;
    }
    pthread_mutex_lock(&thread->stateMutex);
    if (!thread->currentJob || !vmThreadGenerationMatchesLocked(thread, generation)) {
        pthread_mutex_unlock(&thread->stateMutex);
        return false;
    }
    uint32_t target = thread->jobGeneration;
    pthread_mutex_lock(&thread->resultMutex);
    bool parked = thread->awaitingReuse;
    pthread_mutex_unlock(&thread->resultMutex);
    if (!parked) {
        vmThreadRequestStopLocked(thread, kill);
        thread->readyForReuse = true;
        pthread_cond_broadcast(&thread->stateCond);
        pthread_mutex_unlock(&thread->stateMutex);
        vmThreadWakeStateWaiters(thread);
        vmThreadWake(thread, false);
        return true;
    }
    if (kill) {
        atomic_store(&thread->killRequested, true);
    }
    pthread_mutex_unlock(&thread->stateMutex);
    vmThreadReleaseForReuse(pool, thread, target);
    return true;
}

bool vmThreadCancel(VM* vm, int threadId) {
    return vmThreadStopJob(vmThreadPool(vm), threadId, 0, false);
}

bool vmTaskCancel(VM* vm, int threadId, uint32_t generation) {
    return vmThreadStopJob(vmThreadPool(vm), threadId, generation, false);
}

bool vmThreadKill(VM* vm, int threadId) {
    return vmThreadStopJob(vmThreadPool(vm), threadId, 0, true);
}

size_t vmSnapshotWorkerUsage(VM* vm, ThreadMetrics* outMetrics, size_t capacity) {
    if (!vm || !outMetrics || capacity == 0) {
        return 0;
    }
    size_t count = 0;
    for (size_t i = 1; i < vm->threadsCommittedCount && count < capacity; ++i) {
        Thread* thread = &vm->threads[i];
        if (!atomic_load(&thread->inPool)) {
            continue;
        }
        if (pthread_mutex_trylock(&thread->stateMutex) != 0) {
            continue;
        }
        ThreadMetrics snapshot = thread->metrics;
        if (atomic_load(&thread->active)) {
            ThreadMetricsSample currentSample = snapshot.start;
            vmThreadMetricsCapture(&currentSample);
            snapshot.end = currentSample;
        }
        outMetrics[count++] = snapshot;
        pthread_mutex_unlock(&thread->stateMutex);
    }
    return count;
}

size_t vmSnapshotProcState(VMProcSnapshot* out, size_t capacity) {
    if (!out || capacity == 0) {
        return 0;
    }
    pthread_mutex_lock(&gVmProcRegistryLock);
    size_t count = 0;
    size_t limit = gVmProcRegistryCount;
    if (limit > capacity) {
        limit = capacity;
    }
    for (size_t i = 0; i < limit; ++i) {
        VM* vm = gVmProcRegistry[i];
        if (!vm) {
            continue;
        }
        vmProcFillSnapshot(vm, &out[count++]);
    }
    pthread_mutex_unlock(&gVmProcRegistryLock);
    return count;
}

size_t vmSnapshotProcWorkers(uintptr_t vm_address,
                             VMProcWorkerSnapshot* out,
                             size_t capacity) {
    if (!out || capacity == 0 || vm_address == 0) {
        return 0;
    }

    pthread_mutex_lock(&gVmProcRegistryLock);
    VM* vm = NULL;
    for (size_t i = 0; i < gVmProcRegistryCount; ++i) {
        if ((uintptr_t)gVmProcRegistry[i] == vm_address) {
            vm = gVmProcRegistry[i];
            break;
        }
    }
    if (!vm) {
        pthread_mutex_unlock(&gVmProcRegistryLock);
        return 0;
    }

    VM* root = vm->threadOwner ? vm->threadOwner : vm;
    size_t count = 0;
    for (size_t i = 1; i < root->threadsCommittedCount && count < capacity; ++i) {
        Thread* thread = &root->threads[i];
        bool include = atomic_load(&thread->inPool) || atomic_load(&thread->active) || thread->vm != NULL;
        if (!include) {
            continue;
        }

        VMProcWorkerSnapshot snapshot;
        memset(&snapshot, 0, sizeof(snapshot));
        snapshot.slot_id = (int)i;
        snapshot.vm_address = (uintptr_t)thread->vm;

        bool locked = (pthread_mutex_trylock(&thread->stateMutex) == 0);
        snapshot.in_pool = atomic_load(&thread->inPool);
        snapshot.active = atomic_load(&thread->active);
        snapshot.idle = thread->idle;
        snapshot.owns_vm = thread->ownsVm;
        snapshot.pool_worker = thread->poolWorker;
        snapshot.awaiting_reuse = thread->awaitingReuse;
        snapshot.ready_for_reuse = thread->readyForReuse;
        snapshot.status_ready = thread->statusReady;
        snapshot.result_ready = thread->resultReady;
        snapshot.paused = atomic_load(&thread->paused);
        snapshot.cancel_requested = atomic_load(&thread->cancelRequested);
        snapshot.kill_requested = atomic_load(&thread->killRequested);
        snapshot.pool_generation = thread->poolGeneration;
        snapshot.queued_at = thread->queuedAt;
        snapshot.started_at = thread->startedAt;
        snapshot.finished_at = thread->finishedAt;
        snapshot.metrics = thread->metrics;
        if (atomic_load(&thread->active) && snapshot.metrics.start.valid) {
            ThreadMetricsSample currentSample = snapshot.metrics.start;
            vmThreadMetricsCapture(&currentSample);
            snapshot.metrics.end = currentSample;
        }
        if (thread->name[0]) {
            strncpy(snapshot.name, thread->name, sizeof(snapshot.name) - 1);
            snapshot.name[sizeof(snapshot.name) - 1] = '\0';
        } else {
            snprintf(snapshot.name, sizeof(snapshot.name), "worker-%d", (int)i);
        }
        if (locked) {
            pthread_mutex_unlock(&thread->stateMutex);
        }
        out[count++] = snapshot;
    }

    pthread_mutex_unlock(&gVmProcRegistryLock);
    return count;
}

// --- Mutex Helpers ---
// See Mutex's comment in vm.h. A mutex is held by a VM (the root VM, or the
// worker VM running a job), not by an OS thread.

typedef enum {
    VM_MUTEX_OK,
    VM_MUTEX_INVALID,     // no such mutex
    VM_MUTEX_DEADLOCK,    // lock() by the holder of a non-recursive mutex
    VM_MUTEX_NOT_OWNER,   // unlock() by a VM that does not hold the mutex
    VM_MUTEX_BUSY,        // destroy() while held or waited on
    VM_MUTEX_INTERRUPTED  // lock() wait ended by an interrupt or a stop request
} VmMutexStatus;

static VM* vmMutexRegistryOwner(VM* vm) {
    return vm->mutexOwner ? vm->mutexOwner : vm;
}

// Looks a mutex up and marks a lock/unlock in flight on it, so destroy
// refuses it until vmMutexEndUse. NULL when the id names no live mutex.
static Mutex* vmMutexBeginUse(VM* vm, int id) {
    VM* owner = vmMutexRegistryOwner(vm);
    pthread_mutex_lock(&owner->mutexRegistryLock);
    if (id < 0 || id >= owner->mutexCount || !owner->mutexes[id].active) {
        pthread_mutex_unlock(&owner->mutexRegistryLock);
        return NULL;
    }
    Mutex* m = &owner->mutexes[id];
    atomic_fetch_add(&m->users, 1);
    pthread_mutex_unlock(&owner->mutexRegistryLock);
    return m;
}

static void vmMutexEndUse(Mutex* m) {
    atomic_fetch_sub(&m->users, 1);
}

static int createMutex(VM* vm, bool recursive) {
    VM* owner = vmMutexRegistryOwner(vm);
    pthread_mutex_lock(&owner->mutexRegistryLock);
    int id = -1;
    // Look for an inactive slot to reuse.
    for (int i = 0; i < owner->mutexCount; i++) {
        if (!owner->mutexes[i].active) {
            id = i;
            break;
        }
    }
    // If none found, append a new mutex if capacity allows (VM 2.0 Phase 5a
    // checkpoint 5a-ii: grow the committed range on demand, up to the
    // ceiling, mirroring createThreadJob's slot-scan-then-grow shape).
    if (id == -1) {
        if ((size_t)owner->mutexCount >= pscalVmMutexesCeiling()) {
            pthread_mutex_unlock(&owner->mutexRegistryLock);
            return -1;
        }
        if (!vmGrowMutexStorage(owner, (size_t)owner->mutexCount + 1)) {
            pthread_mutex_unlock(&owner->mutexRegistryLock);
            return -1;
        }
        id = owner->mutexCount;
    }
    Mutex* m = &owner->mutexes[id];
    if (!m->initialized) {
        if (pscalWaitLockInit(&m->guard) != 0) {
            pthread_mutex_unlock(&owner->mutexRegistryLock);
            return -1;
        }
        if (pthread_cond_init(&m->released, NULL) != 0) {
            pthread_mutex_destroy(&m->guard);
            pthread_mutex_unlock(&owner->mutexRegistryLock);
            return -1;
        }
        m->initialized = true;
    }
    m->recursive = recursive;
    m->holder = NULL;
    m->depth = 0;
    m->waiters = 0;
    m->active = true;
    if (id == owner->mutexCount) {
        owner->mutexCount++;
    }
    pthread_mutex_unlock(&owner->mutexRegistryLock);
    return id;
}

// A blocked lock() gives up when the waiting VM is told to stop: a worker
// whose job was cancelled or killed (pool shutdown included), or the root VM
// on an interrupt. Called with no locks held.
static bool vmMutexWaitInterrupted(VM* vm) {
    (void)vmConsumeInterruptFlags(vm);
    return vmTakeTaskInterrupt(vm) || vm->abort_requested;
}

bool vmStepInterrupted(VM* vm) {
    return vmMutexWaitInterrupted(vm) || vm->exit_requested;
}

static VmMutexStatus lockMutex(VM* vm, int id) {
    Mutex* m = vmMutexBeginUse(vm, id);
    if (!m) {
        return VM_MUTEX_INVALID;
    }
    VmMutexStatus status = VM_MUTEX_OK;
    pthread_mutex_lock(&m->guard);
    if (m->holder == vm) {
        if (m->recursive) {
            m->depth++;
        } else {
            status = VM_MUTEX_DEADLOCK;
        }
        pthread_mutex_unlock(&m->guard);
        vmMutexEndUse(m);
        return status;
    }
#if defined(PSCAL_TARGET_IOS)
    bool debug = m->holder != NULL && vmIosMutexDebugEnabled();
    uint64_t start_ns = debug ? vmNowMonoNs() : 0;
    if (debug) {
        vmIosDebugLogf("[vm-mutex] wait begin vm=%p mid=%d tid=%p", (void*)vm, id, (void*)pthread_self());
    }
#endif
    while (m->holder != NULL) {
        m->waiters++;
        struct timespec deadline;
        vmComputeDeadline(&deadline, 100);
        int rc = pscalCondWait(&m->released, &m->guard, &deadline);
        m->waiters--;
        if (m->holder == NULL) {
            break;
        }
        if (rc == 0) {
            continue;
        }
        pthread_mutex_unlock(&m->guard);
        bool interrupted = vmMutexWaitInterrupted(vm);
        pthread_mutex_lock(&m->guard);
        if (interrupted) {
            status = VM_MUTEX_INTERRUPTED;
            break;
        }
    }
    if (status == VM_MUTEX_OK) {
        m->holder = vm;
        m->depth = 1;
        vm->heldMutexCount++;
    }
#if defined(PSCAL_TARGET_IOS)
    if (debug) {
        vmIosDebugLogf("[vm-mutex] wait end vm=%p mid=%d waited_ms=%" PRIu64 " status=%d",
                       (void*)vm, id, (vmNowMonoNs() - start_ns) / 1000000ull, (int)status);
    }
#endif
    pthread_mutex_unlock(&m->guard);
    vmMutexEndUse(m);
    return status;
}

static VmMutexStatus unlockMutex(VM* vm, int id) {
    Mutex* m = vmMutexBeginUse(vm, id);
    if (!m) {
        return VM_MUTEX_INVALID;
    }
    VmMutexStatus status = VM_MUTEX_OK;
    pthread_mutex_lock(&m->guard);
    if (m->holder != vm) {
        status = VM_MUTEX_NOT_OWNER;
    } else if (--m->depth <= 0) {
        m->holder = NULL;
        m->depth = 0;
        vm->heldMutexCount--;
        if (m->waiters > 0) {
            pthread_cond_signal(&m->released);
        }
    }
    pthread_mutex_unlock(&m->guard);
    vmMutexEndUse(m);
    return status;
}

// Permanently frees a mutex created by mutex()/rcmutex(), making its ID
// unusable. Refused while the mutex is held or a lock/unlock is in flight
// on it: the slot could otherwise be handed out again by createMutex while
// another thread still waits on it.
static VmMutexStatus destroyMutex(VM* vm, int id) {
    VM* owner = vmMutexRegistryOwner(vm);
    pthread_mutex_lock(&owner->mutexRegistryLock);
    if (id < 0 || id >= owner->mutexCount || !owner->mutexes[id].active) {
        pthread_mutex_unlock(&owner->mutexRegistryLock);
        return VM_MUTEX_INVALID;
    }
    Mutex* m = &owner->mutexes[id];
    pthread_mutex_lock(&m->guard);
    bool busy = m->holder != NULL || m->waiters > 0 || atomic_load(&m->users) > 0;
    pthread_mutex_unlock(&m->guard);
    if (busy) {
        pthread_mutex_unlock(&owner->mutexRegistryLock);
        return VM_MUTEX_BUSY;
    }
    m->active = false;

    // If this was the highest-index mutex, shrink the count so new mutexes can reuse slots.
    while (owner->mutexCount > 0 && !owner->mutexes[owner->mutexCount - 1].active) {
        owner->mutexCount--;
    }
    pthread_mutex_unlock(&owner->mutexRegistryLock);
    return VM_MUTEX_OK;
}

// Releases every mutex `holder` still holds; called on the worker's own
// thread when a job ends. Waiters are woken as if unlock() had been called.
static void vmReleaseHeldMutexes(VM* holder) {
    if (!holder || holder->heldMutexCount <= 0) {
        return;
    }
    holder->heldMutexCount = 0;
    VM* owner = vmMutexRegistryOwner(holder);
    if (!owner || !owner->mutexes) {
        return;
    }
    pthread_mutex_lock(&owner->mutexRegistryLock);
    for (int i = 0; i < owner->mutexCount; i++) {
        Mutex* m = &owner->mutexes[i];
        if (!m->active || !m->initialized) {
            continue;
        }
        pthread_mutex_lock(&m->guard);
        if (m->holder == holder) {
            m->holder = NULL;
            m->depth = 0;
            if (m->waiters > 0) {
                pthread_cond_signal(&m->released);
            }
        }
        pthread_mutex_unlock(&m->guard);
    }
    pthread_mutex_unlock(&owner->mutexRegistryLock);
}

// Destroys every constructed mutex slot (VM teardown and reset). Caller
// holds mutexRegistryLock or owns the VM exclusively.
static void vmDestroyMutexSlots(VM* vm) {
    if (!vm->mutexes) {
        return;
    }
    for (size_t i = 0; i < vm->mutexesCommittedCount; i++) {
        Mutex* m = &vm->mutexes[i];
        if (m->initialized) {
            pthread_mutex_destroy(&m->guard);
            pthread_cond_destroy(&m->released);
            m->initialized = false;
        }
        m->active = false;
        m->holder = NULL;
        m->depth = 0;
        m->waiters = 0;
        atomic_store(&m->users, 0);
    }
}

// Internal function shared by stack dump helpers
// Most operand-stack values a dump prints. Runaway recursion leaves hundreds
// of thousands on the stack (11 MB of stderr, printed twice); the top of the
// stack is where the error happened.
#define VM_STACK_DUMP_MAX_SLOTS 32

static void vmDumpStackInternal(VM* vm, bool detailed) {
    if (!vm) return;

    Value* first = vm->stack;
    ptrdiff_t depth = vm->stackTop - vm->stack;
    if (depth > VM_STACK_DUMP_MAX_SLOTS) {
        first = vm->stackTop - VM_STACK_DUMP_MAX_SLOTS;
        if (detailed) {
            fprintf(stderr, "  ... %td older value(s) not shown\n", depth - VM_STACK_DUMP_MAX_SLOTS);
        } else {
            fprintf(stderr, "[... %td more] ", depth - VM_STACK_DUMP_MAX_SLOTS);
        }
    }

    if (detailed) {
        for (Value* slot = first; slot < vm->stackTop; slot++) {
            fprintf(stderr, "  [ ");
            printValueToStream(*slot, stderr);
            fprintf(stderr, " ]\n");
        }
    } else {
        for (Value* slot = first; slot < vm->stackTop; slot++) {
            fprintf(stderr, "[");
            printValueToStream(*slot, stderr);
            fprintf(stderr, "] ");
        }
        fprintf(stderr, "\n");
    }
}

static void assignRealToIntChecked(VM* vm, Value* dest, long double real_val) {
    bool range_error = false;
    // NaN fails no range test below, and converting it to an integer is
    // undefined: store 0 and report it like any other out-of-range value.
    bool was_nan = isnan(real_val) && VALUE_TYPE(*dest) != TYPE_BOOLEAN;
    if (was_nan) {
        range_error = true;
        real_val = 0.0L;
    }
    switch (VALUE_TYPE(*dest)) {
        case TYPE_BOOLEAN: {
            long long tmp = (real_val != 0.0L) ? 1 : 0;
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_CHAR: {
            int tmp;
            if (real_val < 0.0L) {
                range_error = true;
                tmp = 0;
            } else if (real_val > (long double)UCHAR_MAX) {
                range_error = true;
                tmp = UCHAR_MAX;
            } else {
                tmp = (int)real_val;
            }
            SET_CHAR_VALUE(dest, tmp);
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_UINT8:
        case TYPE_BYTE: {
            unsigned long long tmp;
            if (real_val < 0.0L) {
                range_error = true;
                tmp = 0ULL;
            } else if (real_val > (long double)UINT8_MAX) {
                range_error = true;
                tmp = UINT8_MAX;
            } else {
                tmp = (unsigned long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_INT8: {
            long long tmp;
            if (real_val < (long double)INT8_MIN) {
                range_error = true;
                tmp = INT8_MIN;
            } else if (real_val > (long double)INT8_MAX) {
                range_error = true;
                tmp = INT8_MAX;
            } else {
                tmp = (long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_UINT16:
        case TYPE_WORD: {
            unsigned long long tmp;
            if (real_val < 0.0L) {
                range_error = true;
                tmp = 0ULL;
            } else if (real_val > (long double)UINT16_MAX) {
                range_error = true;
                tmp = UINT16_MAX;
            } else {
                tmp = (unsigned long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_INT16: {
            long long tmp;
            if (real_val < (long double)INT16_MIN) {
                range_error = true;
                tmp = INT16_MIN;
            } else if (real_val > (long double)INT16_MAX) {
                range_error = true;
                tmp = INT16_MAX;
            } else {
                tmp = (long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_UINT32: {
            unsigned long long tmp;
            if (real_val < 0.0L) {
                range_error = true;
                tmp = 0ULL;
            } else if (real_val > (long double)UINT32_MAX) {
                range_error = true;
                tmp = UINT32_MAX;
            } else {
                tmp = (unsigned long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_INT32: {
            long long tmp;
            if (real_val < (long double)INT32_MIN) {
                range_error = true;
                tmp = INT32_MIN;
            } else if (real_val > (long double)INT32_MAX) {
                range_error = true;
                tmp = INT32_MAX;
            } else {
                tmp = (long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_UINT64: {
            unsigned long long tmp;
            if (real_val < 0.0L) {
                range_error = true;
                tmp = 0ULL;
            } else if (real_val >= 18446744073709551616.0L) {
                // 2^64: (long double)UINT64_MAX rounds up to it where long
                // double is double, so `>` let 2^64 itself through.
                range_error = true;
                tmp = UINT64_MAX;
            } else {
                tmp = (unsigned long long)real_val;
            }
            // VM 2.0 Phase 4i checkpoint 3d: this branch used to write
            // VAL_UINT/VAL_INT directly with deliberately asymmetric
            // semantics (VAL_UINT exact, VAL_INT clamped to LLONG_MAX) --
            // representable back when they were two independent fields.
            // Now that both decode from the SAME single boxed value,
            // that asymmetry no longer exists to preserve: SET_INT_VALUE
            // bit-reinterprets `tmp`, matching every other case here.
            SET_INT_VALUE(dest, tmp);
            break;
        }
        case TYPE_INT64: {
            long long tmp;
            if (real_val < (long double)LLONG_MIN) {
                range_error = true;
                tmp = LLONG_MIN;
            } else if (real_val >= 9223372036854775808.0L) {
                // 2^63, for the same reason as UINT64 above.
                range_error = true;
                tmp = LLONG_MAX;
            } else {
                tmp = (long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
        default: {
            long long tmp;
            if (real_val < (long double)LLONG_MIN) {
                range_error = true;
                tmp = LLONG_MIN;
            } else if (real_val >= 9223372036854775808.0L) {
                range_error = true;
                tmp = LLONG_MAX;
            } else {
                tmp = (long long)real_val;
            }
            SET_INT_VALUE(dest, tmp);
            break;
        }
    }
    if (frontendIsAether() && (was_nan || range_error)) {
        /* Under Aether a Real with no Int value stops the program, as int(x)
         * of it does. It used to store the nearest bound (or 0 for NaN) and
         * print a warning with no code, and the program went on with
         * 9223372036854775807. */
        if (was_nan) {
            runtimeError(vm, "[AETH-RUNTIME-INT-RANGE] a Real that is not a number (NaN) has no "
                             "Int value.\n"
                             "hint: test the value before storing it in an Int, or keep it Real.");
        } else {
            runtimeError(vm, "[AETH-RUNTIME-INT-RANGE] the Real %.16Lg has no Int value: Int is "
                             "64-bit.\n"
                             "hint: test the value before storing it in an Int, or keep it Real.",
                         real_val);
        }
        return;
    }
    if (was_nan) {
        runtimeWarning(vm, "Warning: Range check error assigning REAL NaN to %s.",
                       varTypeToString(VALUE_TYPE(*dest)));
    } else if (range_error) {
        runtimeWarning(vm, "Warning: Range check error assigning REAL %Lf to %s.",
                       real_val, varTypeToString(VALUE_TYPE(*dest)));
    }
}

// An argument or a result takes the type its declaration has where one of the
// two is a real. That goes for Single and Double too, or a Single would carry
// Single arithmetic into the routine, or out of it. So does a text in Pascal,
// where a string counts bytes and a UnicodeString characters.
static void vmConvertToDeclared(VM* vm, Value* v, VarType want) {
    VarType have = VALUE_TYPE(*v);
    char letter[5];
    if (isPascalStringType(want)) {
        const char* text = frontendIsPascal() ? valueText(v, letter) : NULL;
        if (!text) return;
        Value declared = want == TYPE_STRING ? makeString(text) : makeUnicodeString(text);
        freeValue(v);
        *v = declared;
    } else if (isRealType(want) && isIntlikeType(have)) {
        Value whole = *v;
        setTypeValue(v, want);
        setRealFrom(v, whole);
    } else if (isRealType(have) && have != want &&
               (isIntlikeType(want) || (isRealType(want) && (have == TYPE_FLOAT || want == TYPE_FLOAT ||
                /* only where the two aren't the same */
                (LDBL_MANT_DIG > DBL_MANT_DIG && (have == TYPE_LONG_DOUBLE || want == TYPE_LONG_DOUBLE)))))) {
        long double x = asLd(*v);
        freeValue(v);
        setTypeValue(v, want);
        if (isRealType(want)) SET_REAL_VALUE(v, x);
        else assignRealToIntChecked(vm, v, x);
    }
}

static bool g_suppress_vm_state_dump = false;

void vmDumpStackInfoDetailed(VM* vm, const char* context_message) {
#if defined(PSCAL_TARGET_IOS)
    (void)vm;
    (void)context_message;
    return;
#endif
    if (!vm || (g_suppress_vm_state_dump && !isDumpForced())) return;

    fprintf(stderr, "\n--- VM State Dump (%s) ---\n", context_message ? context_message : "Runtime Context");
    ptrdiff_t stack_size = vm->stackTop - vm->stack;
    fprintf(stderr, "Stack Size: %td, Frame Count: %d\n", stack_size, vm->frameCount);
    fprintf(stderr, "Stack Contents (bottom to top):\n");
    vmDumpStackInternal(vm, true);
    fprintf(stderr, "--------------------------\n");
}

// --- Helper function to dump stack and frame info ---
void vmDumpStackInfo(VM* vm) {
    long current_offset = vm->ip - vm->chunk->code;
    int line = (current_offset > 0 && current_offset <= vm->chunk->count) ? vm->chunk->lines[current_offset - 1] : 0;

    ptrdiff_t stack_size = vm->stackTop - vm->stack;
    fprintf(stderr, "[VM_DEBUG] Offset: %04ld, Line: %4d, Stack Size: %td, Frame Count: %d\n",
            current_offset, line, stack_size, vm->frameCount);

    // Disassemble and print the current instruction
    if (current_offset < vm->chunk->count) {
        int disasm_offset;
        if (current_offset < 0) {
            disasm_offset = 0;
        } else if (current_offset > INT_MAX) {
            disasm_offset = INT_MAX;
        } else {
            disasm_offset = (int)current_offset;
        }
        disassembleInstruction(vm->chunk, disasm_offset, vm->procedureTable);
    } else {
        fprintf(stderr, "         (End of bytecode or invalid offset)\n");
    }

    // Print stack contents for more detailed debugging:
    fprintf(stderr, "[VM_DEBUG] Stack Contents: ");
    vmDumpStackInternal(vm, false);
}

void vmSetSuppressStateDump(bool suppress) {
    g_suppress_vm_state_dump = suppress;
}

static bool vmSetContains(const Value* setVal, const Value* itemVal) {
    if (!setVal || VALUE_TYPE(*setVal) != TYPE_SET || !itemVal) {
        return false;
    }

    // The same ordinal mapping MAKE_SET_* used to build the set, so every
    // ordinal type (int64, shortint, cardinal, widechar, ...) tests
    // membership the way it was added.
    long long item_ord;
    if (!tryValueToOrdinal(itemVal, &item_ord)) return false; // Item is not of a type that can be in a set

    // The set's bits for a set of more than a few members, its list otherwise.
    return pscalSetHasOrdinal(PSCAL_VALUE_PTR(*setVal, SetObj), item_ord);
}

static bool vmBuildSetFromOrdinal(Value* outSet, long long ordinal) {
    if (!outSet) {
        return false;
    }
    // One member, in the set's own block.
    Value v;
    memset(&v, 0, sizeof(v));
    v.type = TYPE_SET;
    SetObj* so = pscalSetObjCreateSized(1);
    pscalValueSetHeapPtrBits(&v, so);
    so->set_values[0] = ordinal;
    so->set_size = 1;
    *outSet = v;
    return true;
}

// Largest set a range constructor may build. A set is a flat array of
// ordinals, so `[0..maxint]` would otherwise try to allocate 16 GiB (and
// overflow SetObj's int size/capacity on the way).
#define VM_SET_RANGE_MAX_ELEMENTS (1u << 20)

typedef enum {
    VM_SET_RANGE_OK,
    VM_SET_RANGE_TOO_LARGE,
    VM_SET_RANGE_NO_MEMORY
} VmSetRangeStatus;

// `[start..end]`: every ordinal from start to end, and the empty set when
// start > end (ISO Pascal 6.7.1). A fresh range holds distinct ordinals, so
// it is sized once and filled directly, with no scan for duplicates. On
// failure *outSet is nil and owns nothing.
static VmSetRangeStatus vmBuildSetFromRange(Value* outSet, long long start_ord, long long end_ord) {
    *outSet = makeValueForType(TYPE_SET, NULL, NULL);
    if (start_ord > end_ord) {
        return VM_SET_RANGE_OK;
    }
    // end >= start, so the unsigned difference is exact even across the
    // whole long long range.
    unsigned long long span = (unsigned long long)end_ord - (unsigned long long)start_ord;
    if (span >= VM_SET_RANGE_MAX_ELEMENTS) {
        freeValue(outSet);
        *outSet = makeNil();
        return VM_SET_RANGE_TOO_LARGE;
    }
    size_t count = (size_t)span + 1;
    long long* values = (long long*)malloc(sizeof(long long) * count);
    if (!values) {
        freeValue(outSet);
        *outSet = makeNil();
        return VM_SET_RANGE_NO_MEMORY;
    }
    for (size_t i = 0; i < count; i++) {
        values[i] = start_ord + (long long)i;
    }
    if (!PSCAL_VALUE_PTR(*outSet, SetObj)->values_inline) free(AS_SET(*outSet).set_values);
    PSCAL_VALUE_PTR(*outSet, SetObj)->values_inline = 0;
    atomic_store_explicit(&PSCAL_VALUE_PTR(*outSet, SetObj)->bits_state, 0, memory_order_relaxed);
    AS_SET(*outSet).set_values = values;
    AS_SET(*outSet).set_size = (int)count;
    SET_CAPACITY(*outSet) = (int)count;
    return VM_SET_RANGE_OK;
}

static int vmCompareOrdinals(const void* x, const void* y) {
    long long a = *(const long long*)x;
    long long b = *(const long long*)y;
    return (a > b) - (a < b);
}

// Is every member of `sub` also a member of `super`? Membership only, so
// the order the ordinals were added in does not matter. Small sets are
// compared pairwise; larger ones against a sorted copy of `super`.
// Returns -1 if that copy cannot be allocated.
static int vmSetIsSubset(const Value* sub, const Value* super) {
    const SetObj* s = pscalSetList(PSCAL_VALUE_PTR(*sub, SetObj));
    const SetObj* t = pscalSetList(PSCAL_VALUE_PTR(*super, SetObj));
    int s_size = (s && s->set_values) ? s->set_size : 0;
    int t_size = (t && t->set_values) ? t->set_size : 0;
    if (s_size == 0) {
        return 1;
    }
    if (t_size == 0) {
        return 0;
    }
    if (s_size + t_size > 8 && pscalSetBitsState((SetObj*)s) == 1 && pscalSetBitsState((SetObj*)t) == 1) {
        for (int i = 0; i < 4; i++) {
            if (atomic_load_explicit(&((SetObj*)s)->bits[i], memory_order_relaxed) &
                ~atomic_load_explicit(&((SetObj*)t)->bits[i], memory_order_relaxed)) return 0;
        }
        return 1;
    }
    if ((long long)s_size * (long long)t_size <= 4096) {
        for (int i = 0; i < s_size; i++) {
            bool found = false;
            for (int j = 0; j < t_size; j++) {
                if (t->set_values[j] == s->set_values[i]) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return 0;
            }
        }
        return 1;
    }
    long long* sorted = (long long*)malloc(sizeof(long long) * (size_t)t_size);
    if (!sorted) {
        return -1;
    }
    memcpy(sorted, t->set_values, sizeof(long long) * (size_t)t_size);
    qsort(sorted, (size_t)t_size, sizeof(long long), vmCompareOrdinals);
    int result = 1;
    for (int i = 0; i < s_size; i++) {
        if (!bsearch(&s->set_values[i], sorted, (size_t)t_size, sizeof(long long), vmCompareOrdinals)) {
            result = 0;
            break;
        }
    }
    free(sorted);
    return result;
}

// Three-way compare of two integer-like Values, exact over both the INT64
// and the UINT64 range.
static inline int vmCompareIntlike(Value a, Value b) {
    if (VALUE_TYPE(a) != TYPE_UINT64 && VALUE_TYPE(b) != TYPE_UINT64) {
        long long ia = asI64(a);
        long long ib = asI64(b);
        return (ia > ib) - (ia < ib);
    }
    return wideIntCompare(wideIntOf(a), wideIntOf(b));
}

// a + b, a - b or a * b when either side is UINT64. False on overflow.
static bool vmUInt64Arith(int op, Value a, Value b, unsigned long long* out) {
    WideInt x = wideIntOf(a), y = wideIntOf(b), r;
    bool fits = op == ADD ? wideIntAdd(x, y, &r) : op == SUBTRACT ? wideIntSubtract(x, y, &r) : wideIntMultiply(x, y, &r);
    return fits && wideIntToBits(r, out);
}

// a div b, or a mod b when want_mod, when either side is UINT64 (b != 0).
// False on overflow (high(qword) div -1).
static bool vmUInt64DivMod(Value a, Value b, bool want_mod, unsigned long long* out) {
    WideInt x = wideIntOf(a), y = wideIntOf(b);
    return wideIntToBits(want_mod ? wideIntModulo(x, y) : wideIntDivide(x, y), out);
}

// Scans all global symbols and the entire VM value stack to find and nullify
// any pointers that are aliases of a memory address that is being disposed.
//
// The caller must hold the run's lock before invoking this function to ensure
// thread-safe access to global interpreter state.
void vmNullifyAliases(VM* vm, uintptr_t disposedAddrValue) {
    // 1. Scan global symbols using the existing hash table helper
    if (vm->vmGlobalSymbols) {
        nullifyPointerAliasesByAddrValue(vm->vmGlobalSymbols, disposedAddrValue);
    }

    // 2. Scan the entire VM value stack for local variables and parameters
    //    across all active call frames.
    for (Value* slot = vm->stack; slot < vm->stackTop; slot++) {
        if (VALUE_TYPE(*slot) == TYPE_POINTER && (uintptr_t)AS_POINTER(*slot) == disposedAddrValue) {
            AS_POINTER(*slot) = NULL; // This is an alias, set it to nil.
        }
    }
}

bool vmProgramHasThreads(const VM* vm) {
    return vmRunHasThreads(vm);
}

static uint32_t vmNoteAddressInto(const Value* v, const ArrayObj* a, PointerObj** found, uint32_t count) {
    PointerObj* po = v && VALUE_TYPE(*v) == TYPE_POINTER ? PSCAL_VALUE_PTR(*v, PointerObj) : NULL;
    if (!po || po->retained_array != a) return count;
    for (uint32_t i = 0; i < count; i++) {
        if (found[i] == po) return count;   // a global with two names
    }
    found[count] = po;
    return count + 1;
}

uint32_t vmFindAddressesInto(VM* vm, const ArrayObj* a, PointerObj** found, uint32_t room) {
    uint32_t count = 0;
    for (const Value* v = vm->stack; v < vm->stackTop && count < room; v++) {
        count = vmNoteAddressInto(v, a, found, count);
    }
    // The pointer that a `with` of the main program works with has no name in the program.
    bool threads = vmRunHasThreads(vm);
    if (!vm->vmGlobalSymbols || (threads && vm->owningThread)) return count;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        for (const Symbol* s = vm->vmGlobalSymbols->buckets[i]; s && count < room; s = s->next) {
            if (threads && !(s->name && strncmp(s->name, "__with_held_", 12) == 0)) continue;
            count = vmNoteAddressInto(s->value, a, found, count);
        }
    }
    return count;
}

static void vmReportNoProcedure(VM* vm, unsigned address) {
    if (address == 0 && frontendIsClike()) runtimeError(vm, "Runtime Error: a call through a pointer to a function that is NULL.");
    else runtimeError(vm, "VM Error: No procedure found at address %04u for indirect call.", address);
}

static void computeRuntimeLocation(VM* vm, size_t* offset_out, int* line_out) {
    size_t instruction_offset = 0;
    int source_line = 0;

    if (vm && vm->chunk && vm->lastInstruction && vm->chunk->code && vm->chunk->lines) {
        if (vm->lastInstruction >= vm->chunk->code) {
            instruction_offset = (size_t)(vm->lastInstruction - vm->chunk->code);
            if (instruction_offset < (size_t)vm->chunk->count) {
                source_line = vm->chunk->lines[instruction_offset];
            }
            /* CLike's own library functions have no lines: the error is where the program called them. */
            for (int i = vm->frameCount - 1; source_line <= 0 && frontendIsClike() && i >= 0; i--) {
                const uint8_t* back = vm->frames[i].return_address;
                if (!back || back <= vm->chunk->code || back > vm->chunk->code + vm->chunk->count) break;
                instruction_offset = (size_t)(back - vm->chunk->code) - 1;
                source_line = vm->chunk->lines[instruction_offset];
            }
        }
    } else if (vm && vm->chunk && vm->chunk->count > 0 && vm->chunk->lines) {
        instruction_offset = 0;
        source_line = vm->chunk->lines[0];
    }

    if (offset_out) {
        *offset_out = instruction_offset;
    }
    if (line_out) {
        *line_out = source_line;
    }
}

/* The file that a run-time error in Pascal or CLike is in, by its name: NULL in the program's own. */
static const char* vmFileInError(VM* vm) {
    size_t offset = 0;
    int line = 0;
    computeRuntimeLocation(vm, &offset, &line);
    const char* path = bytecodeFileAt(vm->chunk, offset);
    const char* slash = path ? strrchr(path, '/') : NULL;
    return slash ? slash + 1 : path;
}

static void emitRuntimeLocation(VM* vm, const char* label) {
    size_t instruction_offset = 0;
    int source_line = 0;
    computeRuntimeLocation(vm, &instruction_offset, &source_line);

    if (!label) {
        label = "[Runtime Location]";
    }

    fprintf(stderr, "%s Offset: %zu, Line: %d\n", label, instruction_offset, source_line);
}

void runtimeWarning(VM* vm, const char* format, ...) {
    if (pscalRuntimeStdoutIsInteractive()) {
        fflush(stdout);
        resetTextAttributes(stdout);
        fflush(stdout);
    }
    if (pscalRuntimeStderrIsInteractive()) {
        resetTextAttributes(stderr);
    }

    char message[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    const char* file = frontendIsPascal() && vm ? vmFileInError(vm) : NULL;
    if (file) fprintf(stderr, "%s: ", file);
    write(STDERR_FILENO, message, strlen(message));
    write(STDERR_FILENO, "\n", 1);

    if (s_vmVerboseErrors || frontendIsPascal()) {
        emitRuntimeLocation(vm, "[Warning Location]");
    }
}

/* An element address that vmCheckArrayIndexBounds could not judge: an array
 * with no bounds yet (`let xs: Int[] = [];` then `xs[0]`), or a row of a
 * table that holds nothing. Under Aether this is the ARR-003 the guides
 * describe, and it used to print with no code. */
static void vmReportArrayElementOutOfBounds(VM* vm) {
    if (frontendIsAether()) {
        runtimeError(vm,
                     "[ARR-003] array index is out of bounds: the array (or the row) is empty "
                     "there.\n"
                     "hint: nothing has been appended yet -- append with `xs = xs + [v];` before "
                     "reading or writing `xs[i]`, and check the loop bound.\n"
                     "help: see ARR-003 in the Aether guide");
        return;
    }
    if (vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", false)) {
        return;
    }
    runtimeError(vm, "VM Error: Array element index out of bounds.");
}

/* Per-dimension bounds check for an indexed array access.
 *
 * computeFlatOffset() (core/utils.c) already bounds-checks every dimension, but
 * it takes only (Value*, int*) and has no VM pointer, so all it can do on a
 * violation is fprintf a bare line and EXIT_FAILURE_HANDLER():
 *
 *     Runtime error: Index 1 out of bounds [0..0] in dimension 1.
 *
 * No source path, no line, no diagnostic code -- and it exits before the VM's
 * own flat-offset check downstream can produce a located error. That cost a real
 * benchmark case: a generated edit-distance program wrote `dp[i][j-1]` where it
 * meant `row[j-1]` (row i is not appended to dp until after the inner loop), and
 * the message named none of the four dp[...] accesses in the function. Three
 * repair rounds failed to find a one-token bug because nothing said *where*.
 *
 * Checking here, where `vm` is in scope, lets the failure go through
 * runtimeError(), which prefixes `source:line:` when the chunk knows them.
 *
 * Mirrors computeFlatOffset()'s own loop exactly -- same descending dimension
 * order, same lower_bounds/upper_bounds arrays -- so it cannot disagree about
 * what is in bounds. Those per-dimension arrays are authoritative: ArrayObj also
 * carries singular lower_bound/upper_bound convenience fields, which are NOT
 * folded into element [0] (see core/types.h) and must not be used here.
 * computeFlatOffset()'s check stays as a backstop for its non-VM callers.
 */
static bool vmCheckArrayIndexBounds(VM* vm, Value* array_val_ptr, int* indices) {
    if (!array_val_ptr || !indices) return true;
    ArrayObj* a = PSCAL_VALUE_PTR(*array_val_ptr, ArrayObj);
    if (!a || !a->lower_bounds || !a->upper_bounds) return true;

    for (int i = a->dimensions - 1; i >= 0; i--) {
        int idx = indices[i];
        int lo = a->lower_bounds[i];
        int hi = a->upper_bounds[i];
        if (idx >= lo && idx <= hi) continue;

        /* Dimension numbering is 1-based here to match the long-standing
         * wording in computeFlatOffset(); the indices themselves keep whatever
         * base the array declares (Aether arrays are 0-based, but Pascal
         * frontends may declare any lower bound, which is why the valid range
         * is printed rather than assumed). */
        if (frontendIsAether() && idx < lo) {
            /* A negative index got the past-the-end hint (a model tester,
             * 2026-12-01): there is no indexing from the end. */
            runtimeError(vm,
                         "[ARR-003] array index %d is out of bounds in dimension %d of %d: "
                         "valid indices are %d..%d.\n"
                         "hint: indices count from %d, and a negative index does not count from "
                         "the end: the last element is xs[length(xs) - 1].\n"
                         "help: see ARR-003 in the Aether guide",
                         idx, i + 1, a->dimensions, lo, hi, lo);
        } else if (frontendIsAether() && a->dimensions == 1 && lo == 0 && hi >= 0 && idx == hi + 1) {
            /* One past the last: `parts[3]` of three parts, an index counted
             * from 1 as Julia's and Lua's are (a model tester's Julia series,
             * round 1181), or a loop bound one too far; "appended so far" fit
             * neither. */
            runtimeError(vm,
                         "[ARR-003] array index %d is out of bounds in dimension %d of %d: "
                         "valid indices are %d..%d.\n"
                         "hint: %d is one past the last element: indices count from 0, so the "
                         "last of %d elements is at index %d, and an index counted from 1 is one "
                         "too high. A loop over the positions is `loop i in 0..length(xs)`; a table "
                         "built row by row has no row %d until that row is appended.\n"
                         "help: see ARR-003 in the Aether guide",
                         idx, i + 1, a->dimensions, lo, hi, idx, hi + 1, hi, idx);
        } else if (frontendIsAether()) {
            runtimeError(vm,
                         "[ARR-003] array index %d is out of bounds in dimension %d of %d: "
                         "valid indices are %d..%d.\n"
                         "hint: the index is past the end of what has been appended so far -- "
                         "check the loop bound, and whether you meant the row currently being "
                         "built rather than one already stored.\n"
                         "help: see ARR-003 in the Aether guide",
                         idx, i + 1, a->dimensions, lo, hi);
        } else if (!vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", false)) {
            runtimeError(vm, "Index %d out of bounds [%d..%d] in dimension %d.",
                         idx, lo, hi, i + 1);
        }
        return false;
    }
    return true;
}

// SHL/SHR on 64-bit integers, defined for every count >= 0. A count of 64 or
// more shifts every bit out: SHL gives 0 and SHR the sign fill (0, or -1 for a
// negative signed value). The C operators are undefined there (`1 << 64` came
// back as 1 on arm64) and for a left shift of a negative value, so this shifts
// the unsigned bits. An unsigned left operand shifts right logically.
static inline long long vmShiftInt64(long long a, long long count, bool left, bool isUnsigned) {
    unsigned long long bits = (unsigned long long)a;
    if (left) return count >= 64 ? 0 : (long long)(bits << count);
    if (isUnsigned) return count >= 64 ? 0 : (long long)(bits >> count);
    if (count >= 64) return a < 0 ? -1 : 0;
    return a >> count;
}

// runtimeError - Assuming your existing one is fine.
// Instructions shown before the error point in a verbose runtime error.
#define VM_ERROR_RECENT_INSTRUCTIONS 5

// Offset of the instruction VM_ERROR_RECENT_INSTRUCTIONS before the one at
// `error_offset`, found by decoding forward from an instruction boundary
// (the current routine's entry, else the start of the chunk). Backing up a
// fixed number of bytes usually landed inside an operand and disassembled
// garbage. Returns error_offset when no boundary walk reaches it.
static int vmRecentInstructionStart(VM* vm, int error_offset) {
    if (!vm->chunk || error_offset <= 0 || error_offset > vm->chunk->count) {
        return error_offset;
    }
    int entries[2] = { 0, 0 };
    int entry_count = 0;
    CallFrame* frame = (vm->frameCount > 0) ? &vm->frames[vm->frameCount - 1] : NULL;
    if (frame && frame->function_symbol && frame->function_symbol->bytecode_address > 0 &&
        frame->function_symbol->bytecode_address < error_offset) {
        entries[entry_count++] = frame->function_symbol->bytecode_address;
    }
    entries[entry_count++] = 0;
    for (int e = 0; e < entry_count; e++) {
        int recent[VM_ERROR_RECENT_INSTRUCTIONS];
        int seen = 0;
        int offset = entries[e];
        while (offset < error_offset) {
            recent[seen % VM_ERROR_RECENT_INSTRUCTIONS] = offset;
            seen++;
            int length = getInstructionLength(vm->chunk, offset);
            if (length <= 0) {
                break;
            }
            offset += length;
        }
        if (offset == error_offset && seen > 0) {
            return (seen < VM_ERROR_RECENT_INSTRUCTIONS) ? recent[0]
                                                         : recent[seen % VM_ERROR_RECENT_INSTRUCTIONS];
        }
    }
    return error_offset;
}

/* Aether codes the VM's math errors. Sixteen call sites (the arithmetic
 * opcodes, abs/sqr/sum and the math extension builtins) raise these five fixed
 * messages, which printed with no code and no hint ("Runtime Error: Integer
 * overflow."), while every other Aether failure names one. Matching the exact
 * text here codes them all, and any later site that reuses a message, without
 * touching the other front ends' wording. The two SHL/SHR sites' negative
 * count joined them later. */
static const struct {
    const char *plain;
    const char *coded;
} kAetherMathErrors[] = {
    {"Runtime Error: Integer division by zero.",
     "[AETH-RUNTIME-DIV-ZERO] Integer division by zero (`div`).\n"
     "hint: check the divisor first, e.g. `if b != 0 { q = a div b; }`."},
    {"Runtime Error: Division by zero (integer).",
     "[AETH-RUNTIME-DIV-ZERO] Division by zero (`/`).\n"
     "hint: check the divisor first, e.g. `if b != 0 { x = a / b; }`."},
    {"Runtime Error: Division by zero.",
     "[AETH-RUNTIME-DIV-ZERO] Division by zero (`/`).\n"
     "hint: check the divisor first, e.g. `if b != 0 { x = a / b; }`."},
    {"Runtime Error: Modulo by zero.",
     "[AETH-RUNTIME-DIV-ZERO] Modulo by zero (`%`).\n"
     "hint: check the divisor first, e.g. `if b != 0 { r = a % b; }`."},
    {"Runtime Error: Integer overflow.",
     "[AETH-RUNTIME-INT-OVERFLOW] Integer overflow: the result is outside Int's 64-bit range.\n"
     "hint: check the operands before the operation, or compute in Real when values get that large."},
    {"Runtime Error: Shift amount cannot be negative.",
     "[AETH-RUNTIME-SHIFT-NEGATIVE] Shift amount cannot be negative (`<<`, `>>`).\n"
     "hint: check the count first, e.g. `if k >= 0 { x = a << k; }`; shift the other way with the opposite operator."},
    /* Builtins that stopped with a bare engine line and no code (an arithmetic
     * battery, 2026-12-02). */
    {"ln expects a positive argument.",
     "[AETH-RUNTIME-LN-DOMAIN] ln of zero or a negative number has no Real value.\n"
     "hint: test the argument first, `if x > 0.0 { ... }`."},
    {"Factorial argument must be non-negative.",
     "[AETH-RUNTIME-ARG-NEGATIVE] factorial(n) needs n >= 0.\n"
     "hint: test n >= 0 first."},
    {"Fibonacci argument must be non-negative.",
     "[AETH-RUNTIME-ARG-NEGATIVE] fibonacci(n) needs n >= 0.\n"
     "hint: test n >= 0 first."},
    {"Random argument must be > 0.",
     "[AETH-RUNTIME-RANDOM-BOUND] random(n) needs n > 0: it returns an Int in 0..n - 1.\n"
     "hint: test n > 0 first; random() with no argument is a Real in [0, 1)."},
};

static void aetherCodeMathError(char *message, size_t size) {
    for (size_t i = 0; i < sizeof(kAetherMathErrors) / sizeof(kAetherMathErrors[0]); i++) {
        if (strcmp(message, kAetherMathErrors[i].plain) == 0) {
            snprintf(message, size, "%s", kAetherMathErrors[i].coded);
            return;
        }
    }
}

/* The task builtins' refusals spoke of the engine's threads and of "join",
 * where Aether has tasks and task_wait, and carried no code. Aether rewrites
 * them by shape, keeping the task number. Other front ends keep the wording. */
/* An engine builtin's name at the head of its own error ("ThreadStatsJson
 * expects no arguments.", "SqliteOpen failed (14): ...") is replaced by the
 * Aether name a program writes (task_stats_json, sqlite_open). Coded messages
 * and words with no Aether spelling are left as they are. */
static void aetherRenameEngineBuiltin(char *message, size_t size) {
    if (!message || message[0] == '[') {
        return;
    }
    size_t n = 0;
    while (message[n] && (isalnum((unsigned char)message[n]) || message[n] == '_')) {
        n++;
    }
    if (n == 0 || n >= 64 || message[n] != ' ') {
        return;
    }
    char word[64];
    memcpy(word, message, n);
    word[n] = '\0';
    /* `length` is listed first under its alias string_len; programs write len. */
    const char *aether = strcasecmp(word, "length") == 0 ? "len" : pscalAetherNameForBuiltin(word);
    if (!aether || strcmp(aether, word) == 0) {
        return;
    }
    char renamed[1024];
    snprintf(renamed, sizeof(renamed), "%s%s", aether, message + n);
    snprintf(message, size, "%s", renamed);
}

static void aetherCodeTaskError(char *message, size_t size) {
    int id = 0;
    char expect[128];
    if (sscanf(message, "Thread %d ", &id) != 1) {
        return;
    }
    snprintf(expect, sizeof(expect), "Thread %d is still running; join it before querying status.", id);
    if (strcmp(message, expect) == 0) {
        snprintf(message, size,
                 "[AETH-RUNTIME-TASK-RUNNING] task_status: task %d is still running.\n"
                 "hint: wait for it with `task_wait(t)` first; task_status reads a finished task.", id);
        return;
    }
    snprintf(expect, sizeof(expect), "Thread %d is still running; join it before retrieving the result.", id);
    if (strcmp(message, expect) == 0) {
        snprintf(message, size,
                 "[AETH-RUNTIME-TASK-RUNNING] task_result: task %d is still running.\n"
                 "hint: wait for it with `task_wait(t)` first, then read its result.", id);
        return;
    }
    snprintf(expect, sizeof(expect), "Thread %d has no stored status.", id);
    if (strcmp(message, expect) == 0) {
        snprintf(message, size,
                 "[AETH-RUNTIME-TASK-NO-STATUS] task_status: task %d has no status to read: reading "
                 "it takes the status, and an earlier task_status, task_wait or task_result(t, true) "
                 "took it, or the handle is not a task.\n"
                 "hint: read task_status(t) once, before task_wait(t), and keep it in a variable; or "
                 "use task_wait's return value (0 = success).", id);
        return;
    }
    snprintf(expect, sizeof(expect), "Thread %d has no stored result.", id);
    if (strcmp(message, expect) == 0) {
        /* It blamed `consume = true` though no call had passed it: every read
         * takes the result, and consume only clears the status as well. */
        snprintf(message, size,
                 "[AETH-RUNTIME-TASK-NO-RESULT] task_result: task %d has no result to read: a "
                 "task's result can be read once, and an earlier task_result took it, or the "
                 "handle is not a task.\n"
                 "hint: read task_result(t) once and keep the value in a variable.", id);
    }
}

/* Run-time stops that reached an Aether program with no code and no hint: a
 * model tester met them one by one on 1.02-dev (2026-11-30 and 2026-12-01),
 * and under --diagnostics-json each was a record with "code": null. Each is
 * matched by shape, after aetherRenameEngineBuiltin has put the Aether name
 * first, and gets a code and the fix. Already coded messages are left alone. */
static bool aetherMessageStartsWith(const char *message, const char *prefix) {
    return strncmp(message, prefix, strlen(prefix)) == 0;
}

/* An engine type name as Aether says it. */
static const char *aetherTypeWord(const char *name) {
    if (strcmp(name, "ARRAY") == 0) return "a list";
    if (strcmp(name, "MAP") == 0) return "a map";
    if (strcmp(name, "RECORD") == 0 || strcmp(name, "POINTER") == 0) return "a record";
    if (strcmp(name, "NIL") == 0) return "nil";
    if (strcmp(name, "BOOLEAN") == 0) return "a Bool";
    if (strstr(name, "STRING") || strstr(name, "CHAR")) return "a Text";
    if (strcmp(name, "REAL") == 0 || strcmp(name, "LONG_DOUBLE") == 0) return "a Real";
    if (strstr(name, "INT") || strcmp(name, "BYTE") == 0 || strcmp(name, "WORD") == 0) return "an Int";
    return "this value";
}

/* Replace the first `from` in text by `to`. */
static void aetherReplaceWords(char *text, size_t size, const char *from, const char *to) {
    char *at = strstr(text, from);
    if (!at) {
        return;
    }
    char joined[1024];
    snprintf(joined, sizeof(joined), "%.*s%s%s", (int)(at - text), text, to, at + strlen(from));
    snprintf(text, size, "%s", joined);
}

/* What to write instead, by the builtin that refused its value. */
static const char *aetherArgumentHint(const char *name, const char *message) {
    static const char *const textHint =
        "turn a number into a Text first, int_to_text(n) or real_to_text(x); a list's elements "
        "are handled one by one in a loop.";
    static const char *const numberHint =
        "turn a Text into a number first, parse_int(t) or parse_float(t); a list's elements are "
        "handled one by one in a loop.";
    static const struct {
        const char *name;
        const char *hint;
    } rows[] = {
        { "join", "convert numbers first with int_to_text or format_float. `loop x in xs { parts = "
                  "parts + [int_to_text(x)]; }`." },
        { "sum", "turn the Texts into numbers first: `loop t in ts { nums = nums + [parse_int(t)]; }`." },
        { "int_to_text", "a Real is converted with real_to_text(x) or format_float(x, 2), and a list's "
                         "elements one by one in a loop." },
        { "parse_int", "parse_int reads a Text; int(x) converts a Real or a Bool." },
        { "parse_float", "parse_float reads a Text; real(n) converts an Int or a Bool." },
        { "parse_bool", "parse_bool reads a Text." },
        { "toon_parse", "toon_parse reads a Text of JSON or TOON; toon_parse_file(path) reads a file." },
        { "toon_parse_file", "the path is a Text, `toon_parse_file(\"data.json\")`." },
        { "toon_root", "toon_root takes the ToonDoc that toon_parse or toon_parse_file returned." },
        { "toon_type", "pass one ToonNode: toon_root(doc), toon_key(node, key) or toon_at(node, i)." },
        { "toon_len", "pass one ToonNode: toon_root(doc), toon_key(node, key) or toon_at(node, i)." },
        { "toon_null_value", "pass one ToonNode: toon_root(doc), toon_key(node, key) or toon_at(node, i)." },
        { "toon_has_key", "the ToonNode comes first, and the key is a Text: toon_has_key(node, \"name\")." },
        { "toon_get_text_or", "toon_root(doc) gives the first ToonNode of a ToonDoc." },
        { "toon_get_int_or", "toon_root(doc) gives the first ToonNode of a ToonDoc." },
        { "toon_get_real_or", "toon_root(doc) gives the first ToonNode of a ToonDoc." },
        { "toon_get_bool_or", "toon_root(doc) gives the first ToonNode of a ToonDoc." },
    };
    size_t i;
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        if (strcmp(rows[i].name, name) == 0) {
            return rows[i].hint;
        }
    }
    if (strstr(message, "MStream")) {
        return "mstream_new(), mstream_from_text(t) and mstream_load(path) give an MStream.";
    }
    if (strstr(message, " path")) {
        return "the path is a Text.";
    }
    if (strstr(message, "compares Int, Real, Text or Bool values only")) {
        return "compare lists and records in a loop.";
    }
    if (strstr(message, "a number") || strstr(message, "(number") || strstr(message, "an Int") ||
        strstr(message, "one Int") || strstr(message, "one Real") || strstr(message, "(Real")) {
        return numberHint;
    }
    if (strstr(message, "Text")) {
        return textHint;
    }
    return NULL;
}

/* "upper expects a Text argument.", "Trim expects 1 string argument.",
 * "parse_int argument must be a string.": a builtin's plain refusal of a value.
 * A scan that called each builtin with wrong values met 92 of them (2026-12-03).
 * All get one code, and the engine's words ("string", "integer-compatible",
 * "value handle") become Aether's. A wrong number of values has its own code. */
static void aetherCodeArgumentError(const char *message, char *coded, size_t codedSize) {
    static const struct {
        const char *from;
        const char *to;
    } words[] = {
        { "a single string argument", "one Text" },
        { "one string argument", "one Text" },
        { "1 string argument", "one Text" },
        { "string arguments", "Text arguments" },
        { "must be a string", "must be a Text" },
        { "requires a string argument", "requires a Text" },
        { "an integer-compatible argument", "an Int" },
        { "1 integer-compatible argument", "one Int" },
        { "1 integer argument", "one Int" },
        { "an integer argument", "an Int" },
        { "must be an integer handle", "must be an Int handle" },
        { "must be an integer", "must be an Int" },
        { "must be boolean-like", "must be a Bool" },
        { "boolean argument", "Bool argument" },
        { "1 real argument", "one Real" },
        { "a numeric argument", "a number" },
        { "(numeric [, integer precision])", "(number, places)" },
        { "(int, string)", "(Int, Text)" },
        { "(value_handle:int, key:string)", "(node: ToonNode, key: Text)" },
        { "(db_handle:int, sql:string)", "(db: Int, sql: Text)" },
        { "a single value handle", "one ToonNode" },
        { "a single document handle", "one ToonDoc" },
        { "argument must be an Integer, Ordinal, or Real type", "takes an Int, a Bool or a Real" },
    };
    char text[1024];
    char name[64];
    size_t n = 0;
    size_t after;
    size_t i;
    const char *rest;
    const char *hint;
    const char *number;
    char *got;
    bool count = false;

    while (message[n] && (isalnum((unsigned char)message[n]) || message[n] == '_')) {
        n++;
    }
    if (n == 0 || n >= sizeof(name)) {
        return;
    }
    memcpy(name, message, n);
    name[n] = '\0';
    after = n;
    /* `bool(x) expects ...`, `Real() expects ...` */
    if (message[after] == '(') {
        const char *close = strchr(message + after, ')');
        if (!close || close - (message + after) > 4) {
            return;
        }
        after = (size_t)(close - message) + 1;
    }
    if (message[after] != ' ') {
        return;
    }
    rest = message + after + 1;
    /* "requires an API key" and "argument must be positive" are not about a type. */
    if (!(aetherMessageStartsWith(rest, "expects ") ||
          (aetherMessageStartsWith(rest, "requires ") &&
           (isdigit((unsigned char)rest[strlen("requires ")]) ||
            aetherMessageStartsWith(rest, "requires exactly ") ||
            aetherMessageStartsWith(rest, "requires a string") ||
            aetherMessageStartsWith(rest, "requires an integer"))) ||
          aetherMessageStartsWith(rest, "argument must be a string") ||
          aetherMessageStartsWith(rest, "argument must be an integer") ||
          aetherMessageStartsWith(rest, "argument must be an Integer") ||
          aetherMessageStartsWith(rest, "argument must be boolean") ||
          aetherMessageStartsWith(rest, "argument must be numeric") ||
          aetherMessageStartsWith(rest, "argument types are ") ||
          aetherMessageStartsWith(rest, "optional argument must be ") ||
          aetherMessageStartsWith(rest, "precision must be ") ||
          aetherMessageStartsWith(rest, "compares Int, Real, Text or Bool values only"))) {
        return;
    }
    if (strcmp(name, "VM") == 0 || strcmp(name, "Runtime") == 0) {
        return;
    }
    for (i = 0; i < n; i++) {
        name[i] = (char)tolower((unsigned char)name[i]);
    }
    snprintf(text, sizeof(text), "%s %s", name, rest);
    /* "expects 1 argument.", "expects exactly 2 arguments.", "expects no arguments." */
    number = NULL;
    if (aetherMessageStartsWith(rest, "expects ") || aetherMessageStartsWith(rest, "requires ")) {
        number = strchr(rest, ' ') + 1;
        if (aetherMessageStartsWith(number, "exactly ")) number += strlen("exactly ");
        if (isdigit((unsigned char)*number)) {
            while (isdigit((unsigned char)*number)) number++;
            if (aetherMessageStartsWith(number, " or ") && isdigit((unsigned char)number[4])) {
                number += 4;
                while (isdigit((unsigned char)*number)) number++;
            }
            count = aetherMessageStartsWith(number, " argument");
        } else {
            count = aetherMessageStartsWith(number, "no arguments");
        }
    }
    if (count) {
        /* Ruby's and Python's `line.split(":", 2)`: a limit, which the method
         * form takes past BUILT-002 to run time (a model tester's Ruby
         * series, walked ahead of round 1219) */
        const char *chint = NULL;
        if (strcmp(name, "split") == 0 && strstr(text, "exactly 2"))
            chint = "a split takes no limit: to cut a text at its first separator, find it and slice, "
                    "`let i: Int = index_of(t, sep); let head: Text = t[..i]; let rest: Text = t[i + length(sep)..];`, "
                    "after testing `i < 0`, no separator in the text.";
        snprintf(coded, codedSize, "[AETH-RUNTIME-ARG-COUNT] %s%s%s", text, chint ? "\nhint: " : "",
                 chint ? chint : "");
        return;
    }
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        aetherReplaceWords(text, sizeof(text), words[i].from, words[i].to);
    }
    got = strstr(text, ". Got ");
    if (got) {
        got[1] = '\0';
    }
    hint = aetherArgumentHint(name, text);
    /* The fix that the engine's own line of join holds goes into its hint. */
    if (strcmp(name, "join") == 0 && strchr(text, ';')) {
        *strchr(text, ';') = '\0';
        snprintf(text + strlen(text), sizeof(text) - strlen(text), ", and this list holds other values.");
    }
    snprintf(coded, codedSize, "[AETH-RUNTIME-ARG-TYPE] %s%s%s", text, hint ? "\nhint: " : "", hint ? hint : "");
}

static void aetherCodeRuntimeError(char *message, size_t size) {
    if (message && aetherMessageStartsWith(message, "[v; n]: ")) {
        /* Its own bracket is not a code. */
        char fill[1024];
        snprintf(fill, sizeof(fill),
                 "[AETH-RUNTIME-TOO-LARGE] %s\nhint: check the count before building the array.",
                 message);
        snprintf(message, size, "%s", fill);
        return;
    }
    if (!message || message[0] == '[') {
        return;
    }
    char coded[1024];
    long long n = 0;
    int len = 0;
    char word[64], word2[64], op[8];
    coded[0] = '\0';
    if (sscanf(message, "task_wait received invalid thread id %lld.", &n) == 1) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TASK-HANDLE] task_wait: %lld is not a task handle.\n"
                 "hint: pass the Int that task_spawn or task_queue returned; task_lookup(name) "
                 "finds a named task.", n);
    } else if (sscanf(message, "%63[a-z_] argument must be a valid thread id.", word) == 1 &&
               strstr(message, "argument must be a valid thread id.")) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TASK-HANDLE] %s: the argument is not a task handle.\n"
                 "hint: pass the Int that task_spawn or task_queue returned; task_lookup(name) "
                 "finds a named task.", word);
    } else if (aetherMessageStartsWith(message, "socket_create family must be 4 (IPv4) or 6 (IPv6).")) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SOCKET-FAMILY] socket_create: the family must be 4 (IPv4) or 6 "
                 "(IPv6).\nhint: the type comes first, `socket_create(type, family)`: type 0 is TCP, "
                 "1 is UDP.");
    } else if (strstr(message, "received invalid statement handle ") &&
               sscanf(strstr(message, "received invalid statement handle "),
                      "received invalid statement handle %lld.", &n) == 1) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SQLITE-HANDLE] SQLite statement %lld is not open: it was finalized, "
                 "or never prepared.\nhint: keep the handle sqlite_prepare returned and finalize it "
                 "last; a finalized handle's number can come back from the next sqlite_prepare. "
                 "try_sqlite_prepare returns ok = false instead of stopping.", n);
    } else if (strstr(message, "received invalid database handle ") &&
               sscanf(strstr(message, "received invalid database handle "),
                      "received invalid database handle %lld.", &n) == 1) {
        /* sqlite_errmsg, sqlite_exec, sqlite_close twice and the rest (a model
         * tester's table, 2026-12-01): handle 0 is a real one, the first open. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SQLITE-HANDLE] SQLite database %lld is not open: it was closed, or "
                 "never opened.\nhint: keep the handle sqlite_open returned (the first one is 0) "
                 "and close it once, last; try_sqlite_exec returns ok = false instead of "
                 "stopping.", n);
    } else if (sscanf(message, "SQLite column index %d out of range.", &len) == 1) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SQLITE-COLUMN] SQLite column %d is out of range for this "
                 "statement.\nhint: columns count from 0; sqlite_column_count(stmt) gives how many "
                 "there are.", len);
    } else if (strstr(message, " parameter index must be >= 1.") &&
               sscanf(message, "sqlite_bind_%63[a-z] parameter index must be >= 1.", word) == 1) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SQLITE-BIND] sqlite_bind_%s: parameter indexes count from 1, in "
                 "the order their `?` appear.", word);
    } else if (sscanf(message, "sqlite_bind_%63[a-z] failed (%d).", word, &len) == 2) {
        const char *why = len == 25 ? " (SQLITE_RANGE: the statement has no parameter at that index)"
                        : len == 21 ? " (SQLITE_MISUSE: reset the statement before binding again)"
                        : len == 20 ? " (SQLITE_MISMATCH: the value does not suit the column)" : "";
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SQLITE-BIND] sqlite_bind_%s failed with SQLite code %d%s.\n"
                 "hint: parameters count from 1 in the order their `?` appear; call "
                 "sqlite_reset(stmt) before binding a statement again.", word, len, why);
    } else if ((aetherMessageStartsWith(message, "read_file: cannot open '") ||
                aetherMessageStartsWith(message, "read_lines: cannot open '")) &&
               strstr(message, "no such file or directory")) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-FILE] %s\nhint: file_exists(path) tests first, and "
                 "try_read_file(path) and try_read_lines(path) return ok = false instead of "
                 "stopping.", message);
    } else if (aetherMessageStartsWith(message, "read_file: cannot") ||
               aetherMessageStartsWith(message, "read_lines: cannot")) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-FILE] %s\nhint: try_read_file(path) and try_read_lines(path) "
                 "return ok = false instead of stopping.", message);
    } else if (aetherMessageStartsWith(message, "write_file: cannot open '") ||
               aetherMessageStartsWith(message, "append_file: cannot open '")) {
        /* The mkdir hint was given for every cause, a path that is a
         * directory included (an Aether test campaign, 2026-12-16). */
        const char *why = strstr(message, "is a directory")
                              ? "the path names a directory: write to a file inside it, `dir + \"/name.txt\"`."
                          : strstr(message, "no such file or directory")
                              ? "the directory must exist: create it with mkdir(dir) first."
                          : strstr(message, "permission denied")
                              ? "the program may not write there: choose a path it owns."
                              : "try_write_file(path, text) returns false instead of stopping.";
        snprintf(coded, sizeof(coded), "[AETH-RUNTIME-FILE] %s\nhint: %s", message, why);
    } else if (strcmp(message, "VM Error: Call stack overflow.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-STACK-OVERFLOW] the call stack overflowed: a recursion went too "
                 "deep or never stops (the limit is %d active calls).\n"
                 "hint: check the recursion's base case, or rewrite it as a loop.",
                 VM_CALL_STACK_MAX);
    } else if (strcmp(message, "VM Error: Stack overflow.") == 0) {
        /* The other ceiling: calls with many variables fill it before the call limit. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-STACK-OVERFLOW] the stack overflowed: a recursion went too deep "
                 "or never stops (the variables of its calls fill the limit of %d values).\n"
                 "hint: check the recursion's base case, or rewrite it as a loop.",
                 VM_STACK_MAX);
    } else if (sscanf(message, "Runtime Error: String index %lld out of bounds for UnicodeString "
                               "length %d.", &n, &len) == 2 ||
               sscanf(message, "Runtime Error: String index (%lld) out of bounds for string of "
                               "length %d.", &n, &len) == 2) {
        if (len <= 0)
            snprintf(coded, sizeof(coded),
                     "[ARR-003] text index %lld is out of bounds: the Text is empty.\n"
                     "hint: test length(s) > 0 before reading s[i].", n);
        else
            snprintf(coded, sizeof(coded),
                     "[ARR-003] text index %lld is out of bounds: valid indices are 0..%d.\n"
                     "hint: test the index against length(s) first; the last character is "
                     "s[length(s) - 1].", n, len - 1);
    } else if (strcmp(message, "VM Error: Cannot assign multi-character or empty string to a "
                               "single character location.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TEXT-CHAR] s[i] = v replaces one character, and v must be a "
                 "one-character Text.\nhint: to change several characters, build a new Text from "
                 "slices: `s = s[..i] + v + s[i + 1..];`.");
    } else if (strcmp(message, "VM Error: Failed to decode UnicodeString character.") == 0) {
        /* `t[i]` where a file's bytes are not UTF-8 (a model tester, 2026-12-02). */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-NOT-UTF8] there is no character to read at this index: the Text "
                 "holds bytes that are not UTF-8.\n"
                 "hint: save the file it was read from as UTF-8 and read it again.");
    } else if (strcmp(message, "sqrt expects a non-negative argument.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SQRT-NEGATIVE] sqrt of a negative number has no Real value.\n"
                 "hint: test the argument first, `if x >= 0.0 { ... }`.");
    } else if (strcmp(message, "min_of of an empty array.") == 0 ||
               strcmp(message, "max_of of an empty array.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-EMPTY] %.6s has no value for an empty array.\n"
                 "hint: test length(xs) > 0 first.", message);
    } else if (strcmp(message, "len expects a string or array argument.") == 0) {
        /* `length(rootOf(doc))`: a TOON handle returned by a call reaches the
         * engine's Length, which printed "len", a name Aether does not have,
         * and no code (a model tester, 2026-12-01). */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-LEN] length takes a Text, an array or a map, and this value is "
                 "none of them.\n"
                 "hint: a TOON array's length is toon_len(node) (LEN-001).");
    } else if (strcmp(message, "ord expects an ordinal type argument.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-ORD] ord takes a one-character Text.\n"
                 "hint: ord(s[i]) reads the code of the character at i.");
    } else if (strcmp(message, "VM Error: Cannot access field on a nil pointer.") == 0) {
        /* `o.inner.v` after `new Outer()`: a record-typed field starts nil, and
         * the engine's wording spoke of pointers Aether does not have (an
         * Aether records battery, 2026-12-02). */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-NIL-RECORD] this record was never set: a field whose type is a "
                 "record starts empty, not as a new record.\n"
                 "hint: set it before using it, `o.inner = new Inner();`, or in the literal, "
                 "`new Outer { inner: new Inner() }`.");
    } else if (strcmp(message, "VM Error: Pointer does not point to an array for element access.") == 0) {
        /* `a[0]` on an Int, `p[0]` on a record. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-INDEX-NOT-ARRAY] this value is not a list, a Text or a map, so it "
                 "has no `[...]`.\n"
                 "hint: use the value itself; a record's field is read as `p.name`, and a tuple's part "
                 "as `t.0`.");
    } else if (strcmp(message, "VM Error: Array index must be an ordinal value.") == 0 ||
               strcmp(message, "VM Error: String/Char index must be an integer.") == 0) {
        /* `xs["a"]`, `s["a"]`, `p["n"]`. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-INDEX-KEY] the value in `[...]` must be an Int here.\n"
                 "hint: a list and a Text are read by place, `xs[0]`; a record's field is read as "
                 "`p.name`; only a map has Text keys.");
    } else if (sscanf(message, "Runtime Error: Operands must be numbers for arithmetic operation '%7[^']' "
                               "(or strings/chars for '+'). Got %63[A-Z0-9_] and %63[A-Z0-9_]",
                      op, word, word2) == 3) {
        /* `xs + 4`, `xs - [1]`, `t - "b"`. */
        const char *left = aetherTypeWord(word), *right = aetherTypeWord(word2);
        bool list = strcmp(left, "a list") == 0 || strcmp(right, "a list") == 0;
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-OPERANDS] `%s` does not work between %s and %s.\n"
                 "hint: %s", op, left, right,
                 strcmp(left, "a map") == 0 || strcmp(right, "a map") == 0
                     ? "to add to a map, write `m[key] = value;`."
                 : list && strcmp(op, "+") == 0 ? "to add one value to a list, write `xs = xs + [v];`."
                 : list ? "only `+` works on lists, and it joins two of them."
                 : strcmp(left, "a record") == 0 || strcmp(right, "a record") == 0
                     ? "work with the record's fields: `p.n + q.n`."
                     : "only `+` works on Text, and it joins the two sides.");
    } else if ((len = 0, sscanf(message, "%63[a-z_] expects an array.%n", word, &len) == 1 && message[len] == '\0' && len > 0) ||
               (len = 0, sscanf(message, "%63[a-z_] expects (Text, Text) or (array, value).%n", word, &len) == 1 && len > 0) ||
               (len = 0, sscanf(message, "%63[a-z_] expects an array or Text.%n", word, &len) == 1 && len > 0)) {
        /* `contains(m, "a")`, `sorted(m)`, `sum(m)` on a map. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-ARG-TYPE] %s works on a list%s, and this value is something else.\n"
                 "hint: %s%s%sfor a map, use `has(m, key)`, `keys(m)` or `values(m)`.",
                 word, strstr(message, "Text") ? " or a Text" : "",
                 strstr(message, "(array, value)") ? "the list or Text to search comes first, `" : "",
                 strstr(message, "(array, value)") ? word : "",
                 strstr(message, "(array, value)") ? "(xs, v)`; " : "");
    } else if (strcmp(message, "join expects a Text separator.") == 0) {
        /* `join(",", xs)`. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-ARG-TYPE] join needs a Text separator as its second value.\n"
                 "hint: the list comes first: `join(xs, \", \")`.");
    } else if (strcmp(message, "VM Error: CreateThread requires a procedure pointer or closure.") == 0) {
        /* `par { sleep(1); f(); }`. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-NOT-FUNCTION] a branch of `par` calls a function of the program, and "
                 "this one is a builtin.\nhint: put the builtin's call in a `fn` and call that.");
    } else if (strcmp(message, "VM Error: IF condition must be a Boolean or numeric value.") == 0) {
        /* `"a" & "b"`. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-OPERANDS] `&`, `|` and a condition need a Bool or an Int.\n"
                 "hint: join two Texts with `+`.");
    } else if (aetherMessageStartsWith(message, "Runtime Error: Invalid operator for array comparison.")) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-OPERANDS] two lists are compared with `==` and `!=` only.\n"
                 "hint: to order them, compare their values one by one in a loop.");
    } else if (strcmp(message, "VM Error: Indirect call requires procedure pointer.") == 0 ||
               aetherMessageStartsWith(message, "VM Error: No procedure found at address ")) {
        /* `xs(0)` and `n(0)`. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-NOT-FUNCTION] this value is not a function, so it cannot be called.\n"
                 "hint: read a list's element with brackets, `xs[0]`, and a map's value with `m[key]`.");
    } else if (sscanf(message, "VM Error: '%63[^'.].%63[^']' takes %lld argument(s) but the call passes %d.",
                      word, word2, &n, &len) == 4 && n > 0 && len > 0) {
        /* A method called with too few or too many values; its receiver is one
         * of those counted. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-ARG-COUNT] method '%s' takes %lld value%s, and this call gives %d.\n"
                 "hint: the record before the dot is not one of them: `x.%s(...)`.",
                 word2, n - 1, n == 2 ? "" : "s", len - 1, word2);
    } else if (sscanf(message, "Runtime Error: Undefined global variable '%63[^'.].%63[^']'.", word,
                      word2) == 2) {
        /* `node.nxet()`, a method that another file's type does not have. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-NO-VALUE] '%s' is not a method of '%s'.\n"
                 "hint: check the method's name against the `type` declaration "
                 "(this message writes names in lower case).", word2, word);
    } else if (sscanf(message, "Runtime Error: Undefined global variable '%63[^']'.", word) == 1) {
        /* `println(shapes)`, a module's name; `g.find(x).nxet()`. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-NO-VALUE] '%s' is a name with no value of its own.\n"
                 "hint: a module's exports are used as `Name.export(...)`, and a method is one that "
                 "the record's type declares.", word);
    } else if (sscanf(message, "VM Error: Procedure '%63[^.'].%63[^']' not found for CALL_USER_PROC.",
                      word, word2) == 2 && strcmp(word, word2) == 0) {
        /* `new P(3, "x")`. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-NEW-ARGS] `new` takes its values in braces, not in parentheses.\n"
                 "hint: write `new T { field: value }`.");
    } else if (sscanf(message, "VM Error: Array index %lld is outside the supported range.", &n) == 1) {
        /* An index past 32 bits, read or written: still just out of bounds. */
        snprintf(coded, sizeof(coded),
                 "[ARR-003] array index %lld is out of bounds.\n"
                 "hint: test the index against length(xs) first; the last element is "
                 "xs[length(xs) - 1].", n);
    } else if (aetherMessageStartsWith(message, "repeat: result is too large") ||
               strcmp(message, "replace: result is too large.") == 0 ||
               strcmp(message, "join: result is too large.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TOO-LARGE] %s\nhint: check the count before building the Text.",
                 message);
    } else if (aetherMessageStartsWith(message, "Runtime Error: ") &&
               strstr(message, "has no 64-bit integer value")) {
        /* int, and round, trunc, floor and ceil, which printed it uncoded. */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-INT-RANGE] %s\nhint: test the Real against Int's range first, or "
                 "keep it a Real.", message + strlen("Runtime Error: "));
    } else if (aetherMessageStartsWith(message, "Runtime Error: key ") &&
               strstr(message, " is not in the map")) {
        /* A Text key is quoted, an Int key (Map[Int, T]) is not. */
        snprintf(coded, sizeof(coded), "[AETH-RUNTIME-MAP-KEY] %s",
                 message + strlen("Runtime Error: "));
    } else if (strcmp(message, "SQLite statement handle must be an integer.") == 0 ||
               strcmp(message, "SQLite database handle must be an integer.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-SQLITE-HANDLE] a SQLite %s handle is an Int, and this value is not.\n"
                 "hint: pass the handle that %s returned.",
                 strstr(message, "statement") ? "statement" : "database",
                 strstr(message, "statement") ? "sqlite_prepare" : "sqlite_open");
    } else if (sscanf(message, "toon_root received an invalid document handle (%lld).", &n) == 1) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TOON-HANDLE] toon_root: %lld is not an open ToonDoc.\n"
                 "hint: pass what toon_parse(text) or toon_parse_file(path) returned, before "
                 "toon_close(doc).", n);
    } else if (sscanf(message, "toon_close received an invalid document handle (%lld).", &n) == 1) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TOON-HANDLE] toon_close: %lld is not an open ToonDoc.\n"
                 "hint: close what toon_parse(text) or toon_parse_file(path) returned, and once; a "
                 "ToonNode is freed with toon_free(node).", n);
    } else if (aetherMessageStartsWith(message, "toon_parse_file failed at position ") &&
               strstr(message, "file opening failed")) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-FILE] toon_parse_file: the file cannot be opened.\n"
                 "hint: file_exists(path) tests first, and try_toon_parse_file(path) returns "
                 "ok = false instead of stopping.");
    } else if (aetherMessageStartsWith(message, "read_lines: '") && strstr(message, "' has too many lines.")) {
        /* It had no code (an Aether test campaign, 2026-12-17). */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TOO-LARGE] %.*s has more than 2,000,000 lines.\n"
                 "hint: read_file(path) and split(text, \"\\n\") have no such limit.",
                 (int)(strstr(message, " has too many lines.") - message), message);
    } else if (aetherMessageStartsWith(message, "toon_parse_file failed at position ")) {
        /* The file's text is not JSON: it stopped with no code where
         * toon_parse of the same text is coded (an Aether test campaign,
         * 2026-12-16). */
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-TOON-PARSE] %s.\n"
                 "hint: the file must hold valid JSON; try_toon_parse_file(path) returns ok = false "
                 "instead of stopping.", message);
    } else if (aetherMessageStartsWith(message, "mstream_load: cannot open ")) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-FILE] %s\nhint: file_exists(path) tests first.", message);
    } else if (strcmp(message, "MStreamBuffer: Argument is not a valid MStream.") == 0) {
        snprintf(coded, sizeof(coded),
                 "[AETH-RUNTIME-ARG-TYPE] mstream_text takes an MStream, and this value is something "
                 "else.\nhint: mstream_new(), mstream_from_text(t) and mstream_load(path) give one.");
    }
    if (coded[0]) {
        snprintf(message, size, "%s", coded);
    }
}

/* A --deny refusal reads as one line in every frontend: Pascal's crash context and stack dump
 * describe a fault in the program, and this is the run's policy. */
bool vmRunWasDenied(const VM* vm) {
    return vm && vm->ended_by_fx_denial;
}

/* Whether Ctrl-C or a kill ended the run, rather than its end or an error. A wait that Ctrl-C ended
 * may have counted as failed: that is not why the program is over. */
bool vmRunWasInterrupted(const VM* vm) {
    return vm && atomic_load(&vm->ended_by_call) == 0 &&
           (atomic_load(&vm->ended_by_interrupt) || (vm->abort_requested && !vm->runtime_error_raised));
}

/* What a front end gives back when the run is over. One place decides, so that the same program
 * ends alike in every language: 130 after Ctrl-C, 1 for a run-time error (in Pascal its number, as
 * in Free Pascal), and 0 for a run that got to its end, unless a run-time error ended one of its
 * threads on the way. A halt(n) or exit(n) has the last word; on a host the main program's ends the
 * process itself and never gets here. */
int vmRunExitStatus(VM* vm, InterpretResult result) {
    const int ended_by_call = vm ? atomic_load(&vm->ended_by_call) : 0;
    if (ended_by_call > 0) return ended_by_call - 1;
    if (vmRunWasInterrupted(vm)) return 128 + SIGINT;
    if (result == INTERPRET_OK) return vm ? atomic_load(&vm->thread_failure_status) : EXIT_SUCCESS;
    int number = vmPascalExitStatus(vm) & 0xFF;
    return number ? number : EXIT_FAILURE;
}

void runtimeError(VM* vm, const char* format, ...) {
    if (vm) {
        vm->abort_requested = true;
        // A handler that reports an error without returning (push()/pop()/
        // peek() cannot return one) must still stop the program: the
        // dispatch loop checks this before the next instruction. The abort
        // flag alone can't tell it so, because interrupts and exits set it
        // too, and those unwind a single frame and carry on.
        vm->runtime_error_raised = true;
    }
#if defined(SDL) && defined(PSCAL_TARGET_IOS)
    va_list kept;
    va_start(kept, format);
    const bool later = pscalSdlKeep(true, format, kept);
    va_end(kept);
    if (later) {
        return;
    }
#endif
#ifdef SUPPRESS_EXIT
    if (pscalRunStopped(vm)) {
        return;
    }
#endif
    if (vmFailedAtItsEnd(vm)) {
        return;
    }

#ifdef SDL
    /* A worker thread's error must not touch the window. On macOS AppKit
     * throws when a window is ordered out off the main thread, and the throw
     * aborts the process (InteractiveMandelbrot_native with an index past its
     * thread arrays, 2026-12-14); the main thread may also be drawing to it.
     * The window goes when the program ends, on the main thread. iOS hops
     * to the main queue inside cleanupSdlWindowResources, and another
     * program's window doesn't count as active there. */
    bool sdlCleanupHere = true;
#if defined(__APPLE__) && !defined(PSCAL_TARGET_IOS)
    sdlCleanupHere = (pthread_main_np() != 0);
#endif
    if (sdlCleanupHere && sdlIsGraphicsActive()) {
        cleanupSdlWindowResources();
    }
#endif

    if (pscalRuntimeStdoutIsInteractive()) {
        fflush(stdout);
        resetTextAttributes(stdout);
        fflush(stdout);
    }
    if (pscalRuntimeStderrIsInteractive()) {
        resetTextAttributes(stderr);
    }

    char message[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    if (frontendIsAether()) {
        aetherCodeMathError(message, sizeof(message));
        aetherCodeTaskError(message, sizeof(message));
        aetherRenameEngineBuiltin(message, sizeof(message));
        aetherCodeRuntimeError(message, sizeof(message));
        /* A task's builtin that fails on its worker printed a bare engine line
         * ("sleep requires an integer argument.") and an "[Error Location]
         * Offset: 0, Line: 0" (a model tester, 2026-11-30). Say it was a task. */
        if (vm && vm->owningThread && message[0] != '[') {
            char coded[1024];
            snprintf(coded, sizeof(coded),
                     "[AETH-RUNTIME-TASK-FAILED] a task stopped: %s\n"
                     "hint: task_wait(t) returns 1 for it, and task_status(t) reads false.",
                     message);
            snprintf(message, sizeof(message), "%s", coded);
        } else if (message[0] != '[') {
            char coded[1024];
            coded[0] = '\0';
            aetherCodeArgumentError(message, coded, sizeof(coded));
            if (coded[0]) {
                snprintf(message, sizeof(message), "%s", coded);
            }
        }
    }

    size_t instruction_offset = 0;
    int error_line = 0;
    bool have_runtime_location = false;
    if (vm) {
        computeRuntimeLocation(vm, &instruction_offset, &error_line);
        // The path exactly as the frontend was given it, as its compile-time
        // diagnostics print it. bytecodeDisplayNameForPath shortens test paths
        // for disassembly goldens; here it turned "/tmp/p.aether" into
        // "tmp/p.aether" and ".../Tests/sub/p.aether" into "sub/p.aether".
        const char* error_path = frontendIsPascal() || frontendIsClike() ? vmFileInError(vm)
                                                                         : bytecodeFileAt(vm->chunk, instruction_offset);
        if (error_path && error_line > 0) {
            fprintf(stderr, "%s:%d: %s\n",
                    error_path,
                    error_line,
                    message);
        } else {
            write(STDERR_FILENO, message, strlen(message));
            write(STDERR_FILENO, "\n", 1);
        }
#if !defined(PSCAL_TARGET_IOS)
        /* A task's worker runs a builtin with no program location to give. */
        if (!(frontendIsAether() && vm->owningThread && error_line <= 0))
            fprintf(stderr, "[Error Location] Offset: %zu, Line: %d\n", instruction_offset, error_line);
#endif
        have_runtime_location = true;
    } else {
        write(STDERR_FILENO, message, strlen(message));
        write(STDERR_FILENO, "\n", 1);
    }

    if (vm && !vm->ended_by_fx_denial && vmDumpsStateOnError()) {
        fprintf(stderr, "\n--- VM Crash Context ---\n");
        fprintf(stderr, "Instruction Pointer (IP): %p\n", (void*)vm->ip);
        fprintf(stderr, "Code Base: %p\n", vm->chunk ? (void*)vm->chunk->code : (void*)NULL);

        fprintf(stderr, "Current Instruction (at IP, might be the instruction that IP tried to fetch/decode):\n");
        if (vm->chunk && vm->ip >= vm->chunk->code && (vm->ip - vm->chunk->code) < vm->chunk->count) {
            disassembleInstruction(vm->chunk, (int)(vm->ip - vm->chunk->code), vm->procedureTable);
        } else {
            fprintf(stderr, "  (IP is out of bytecode bounds: %p)\n", (void*)vm->ip);
        }

        int start_dump_offset = have_runtime_location
                                    ? vmRecentInstructionStart(vm, (int)instruction_offset)
                                    : (int)instruction_offset;

        fprintf(stderr, "\nLast Instructions executed (leading to crash, up to %d before error point):\n",
                VM_ERROR_RECENT_INSTRUCTIONS);
        if (vm->chunk) {
            for (int offset = start_dump_offset; offset < (int)instruction_offset; ) {
                offset = disassembleInstruction(vm->chunk, offset, vm->procedureTable);
            }
        }
        if (start_dump_offset == (int)instruction_offset) {
            fprintf(stderr, "  (No preceding instructions in buffer to display)\n");
        }

        vmDumpStackInfoDetailed(vm, "Full Stack at Crash");
    }

    // resetStack(vm); // Keep this commented out for post-mortem analysis purposes if you want to inspect stack in debugger
    // ... (rest of runtimeError function, calls EXIT_FAILURE_HANDLER()) ...
}

// The body of copyValueForStack without the lock, for sources no other
// thread can replace while we read them: the chunk's constant pool (never
// written after load) and this VM's own operand stack (DUP).
static Value copyValueForStackUnlocked(const Value* src) {
    if (!src) {
        return makeNil();
    }

    switch (VALUE_TYPE(*src)) {
        case TYPE_VOID:
        case TYPE_INT32:
        case TYPE_DOUBLE:
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
        case TYPE_BYTE:
        case TYPE_WORD:
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_CURRENCY:
        case TYPE_FLOAT:
        case TYPE_NIL:
            return *src;
        // TYPE_LONG_DOUBLE owns a LongDoubleBox: a bitwise `Value copy =
        // *src;` would alias the SAME box as `*src` with no retain, and both
        // eventually being freed independently double-frees it (confirmed by
        // a real heap-use-after-free under ASan when TYPE_INT64 was boxed the
        // same way). Falls through to makeCopyOfValue's TYPE_LONG_DOUBLE
        // case, which allocates a fresh box per copy.
        default:
            break;
    }

    if (VALUE_TYPE(*src) == TYPE_MEMORYSTREAM) {
        Value alias = *src;
        if (AS_MSTREAM(alias)) {
            retainMStream(AS_MSTREAM(alias));
        }
        return alias;
    }

    // VM 2.0 Phase 5a checkpoint 5a-i: same shape as TYPE_MEMORYSTREAM above
    // -- a Task's identity IS the shared pool slot, so DUP/CONSTANT/push's
    // fast path always retains-and-shares, never clones (there is no
    // valueEnsureUnique()/clone-on-write path for TYPE_TASK at all, unlike
    // STRING/SET/RECORD/ENUM/ARRAY below -- a task has no in-place-mutable
    // contents to protect).
    if (VALUE_TYPE(*src) == TYPE_TASK) {
        Value alias = *src;
        if (AS_TASK(alias)) {
            pscalObjRetain(&AS_TASK(alias)->header);
        }
        return alias;
    }

    // VM 2.0 Phase 4j (Stage B): STRING/SET/RECORD/ENUM/ARRAY used to fall
    // through to makeCopyOfValue's deep clone unconditionally (a fresh
    // wrapper + a fresh copy of its contents on EVERY read of a variable
    // holding one of these -- correct value semantics, but far more
    // allocation than necessary for the common case of "read it, maybe
    // pass it somewhere, never mutate it"). Now a cheap alias + retain,
    // matching TYPE_MEMORYSTREAM's shape above; any actual in-place
    // mutation (GET_ELEMENT_ADDRESS/GET_FIELD_ADDRESS* and the
    // string-char-address opcodes -- the only places that take an address
    // into one of these payloads, since reads use LOAD_ELEMENT_VALUE/
    // LOAD_FIELD_VALUE* and never touch a raw address at all) calls
    // valueEnsureUnique() first to clone-on-write if the object turns out
    // to still be shared at that point. TYPE_ARRAY needs no is_dynamic
    // branch here -- retain-sharing on COPY is correct and desired for
    // both static and dynamic arrays; the static-vs-dynamic distinction
    // only matters at valueEnsureUnique()'s WRITE-time choke point.
    switch (VALUE_TYPE(*src)) {
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            Value alias = *src;
            StringObj *s = PSCAL_VALUE_PTR(alias, StringObj);
            if (s) pscalObjRetain(&s->header);
            return alias;
        }
        case TYPE_SET: {
            Value alias = *src;
            SetObj *s = PSCAL_VALUE_PTR(alias, SetObj);
            if (s) pscalObjRetain(&s->header);
            return alias;
        }
        case TYPE_RECORD: {
            Value alias = *src;
            RecordObj *r = PSCAL_VALUE_PTR(alias, RecordObj);
            if (r) pscalObjRetain(&r->header);
            return alias;
        }
        case TYPE_ENUM: {
            Value alias = *src;
            EnumObj *e = PSCAL_VALUE_PTR(alias, EnumObj);
            if (e) pscalObjRetain(&e->header);
            return alias;
        }
        case TYPE_ARRAY: {
            Value alias = *src;
            ArrayObj *a = PSCAL_VALUE_PTR(alias, ArrayObj);
            if (a) pscalObjRetain(&a->header);
            return alias;
        }
        case TYPE_MAP: {
            // Aether maps (D68) are copy-on-write values: share here, clone
            // in valueEnsureUnique before any write.
            Value alias = *src;
            MapObj *m = PSCAL_VALUE_PTR(alias, MapObj);
            if (m) pscalObjRetain(&m->header);
            return alias;
        }
        default:
            break;
    }

    // VM 2.0 Phase 4i checkpoint 3a: TYPE_CLOSURE used to have its own
    // fast-path here identical in shape to TYPE_MEMORYSTREAM's above
    // (`Value alias = *src;` then retain the shared resource) -- correct
    // when `.closure` was inline data (env was the only owned resource),
    // WRONG now that ClosureObj is itself a plain, singly-owned heap
    // allocation with no refcount of its own: `alias.closure` ended up
    // aliasing the SAME ClosureObj* as `*src`, and both eventually being
    // freed independently double-freed it (confirmed by a real crash --
    // a closure captured, stored, and invoked twice). makeCopyOfValue's
    // TYPE_CLOSURE case (below, via the generic fallthrough) already
    // does this correctly: allocates a fresh wrapper, copies the plain
    // fields, and retains only the actually-shared `env`.

    Value copy = makeCopyOfValue(src);
    return copy;
}

// Copies a cell's value for pushing onto the operand stack: scalars by
// value, shared payloads by retain (copy-on-write), the rest via
// makeCopyOfValue. Use this for cells another thread can replace
// (locals reachable through VAR params and captures, globals, heap cells):
// it holds value_cell_mutex so the copy never races replaceValueCell.
static Value copyValueForStack(const Value* src) {
    if (!src) {
        return makeNil();
    }

    // Scalars own no heap data, so they need no lock: read the cell once
    // and decide on that snapshot. Re-reading *src after the type test could
    // pair a scalar type with a racing writer's heap pointer, which would
    // then escape unretained. A torn snapshot whose type is a scalar is at
    // worst a wrong number in a program that races on the variable.
    Value snapshot = *src;
    if (vmTypeIsInlineScalar(VALUE_TYPE(snapshot))) {
        return snapshot;
    }

    if (!pscalCellLocksNeeded()) {
        // One thread in the process: no VM threads either (see below).
        return copyValueForStackUnlocked(src);
    }
    pthread_mutex_lock(&value_cell_mutex);
    if (atomic_load(&gVmThreadJobsRunning) == 0 || !vmTypeClonesOnWrite(VALUE_TYPE(*src))) {
        Value shared = copyValueForStackUnlocked(src);
        pthread_mutex_unlock(&value_cell_mutex);
        return shared;
    }

    /* VM threads are running: take a real copy. A retain-share here would
     * make the next writer clone the payload and swap it into the cell while
     * another thread still holds an element address into the old one, whose
     * write is then lost or lands in freed memory
     * (Tests/vm_stack_growth_stress/mt_static_array_cow_race.pas). */
    if (VALUE_TYPE(*src) == TYPE_ARRAY) {
        ArrayObj *arr = PSCAL_VALUE_PTR(*src, ArrayObj);
        if (arr && !arr->is_dynamic && !arr->view_of &&
            (arr->is_packed || vmTypeIsInlineScalar(arr->element_type))) {
            /* Scalar elements: copy outside the lock, or a large array holds
             * every writer for the length of the copy. The pin keeps the
             * payload alive without counting as a share. A racing writer
             * changes single scalars, so the copy is some mix of old and new
             * elements, as any by-value read beside writers is. */
            Value pinned = *src;
            pscalStoragePin(&arr->header);
            pthread_mutex_unlock(&value_cell_mutex);
            Value snapshot_copy = makeCopyOfValue(&pinned);
            pthread_mutex_lock(&value_cell_mutex);
            pscalStorageUnpin(&arr->header);
            pthread_mutex_unlock(&value_cell_mutex);
            return snapshot_copy;
        }
    }
    Value copy = makeCopyOfValue(src);
    pthread_mutex_unlock(&value_cell_mutex);
    return copy;
}

// How many values beside *v hold the storage of the record, static array or
// string in it (*held is that storage): its references less v's own and those
// of addresses into it (pins). A string's only while a character's address is
// about: no other address leads into one.
static uint32_t vmStorageSharers(const Value* v, ObjHeader** held) {
    *held = NULL;
    switch (VALUE_TYPE(*v)) {
        case TYPE_ARRAY: {
            ArrayObj* arr = PSCAL_VALUE_PTR(*v, ArrayObj);
            if (!arr || arr->is_dynamic) return 0;
            *held = &arr->header;
            break;
        }
        case TYPE_RECORD: {
            RecordObj* rec = PSCAL_VALUE_PTR(*v, RecordObj);
            if (!rec) return 0;
            *held = &rec->header;
            break;
        }
        case TYPE_STRING:
        case TYPE_UNICODE_STRING: {
            StringObj* text = PSCAL_VALUE_PTR(*v, StringObj);
            if (!text) return 0;
            *held = &text->header;
            if (atomic_load_explicit(&text->pins, memory_order_acquire) == 0) return 0;
            break;
        }
        default:
            return 0;
    }
    return pscalStorageShares(*held);
}

static inline bool vmHoldsStorage(const Value* v, VarType type, const ObjHeader* held) {
    return VALUE_TYPE(*v) == type && PSCAL_VALUE_PTR(*v, ObjHeader) == held;
}

/* A write into `cell`, a record or a static array, is about to be made: gives
 * it storage that nobody shares.
 *
 * What a variable shares, it shares with values on the VM's stack
 * (copyValueForStack): parameters without VAR, const ones, operands. An
 * assignment copies into the variable's own storage. So when the others that
 * hold the storage are all found on this VM's stack, above the cell if that is
 * there as well, the cell is the variable: it keeps its storage, and they get
 * a copy. valueEnsureUnique gives the copy to the cell, and every address that
 * leads into the variable (a VAR parameter for g[1], `with`, @g[1]) stays
 * behind in the old storage, which goes with the last parameter that holds it:
 *
 *     procedure Show(const a: TItems); begin inc(Items[2].Seen); ... end;
 *     procedure Visit(var one: TItem); begin Show(Items); one.Id := 7 end;
 *     ... Visit(Items[1]) ...                      { one was freed memory }
 *
 * A cell whose storage somebody else holds as well is a parameter changed by
 * its own routine, for the variable is below it or not on the stack: no address
 * leads into it yet, and it gets the copy.
 *
 * A string is the same while a character of it has an address (a VAR parameter
 * for s[1]). What other threads' stacks share is not seen here: a thread's
 * start leaves nothing shared (vmUnshareStack). */
static __attribute__((noinline)) void vmOwnSharedCell(VM* vm, Value* cell) {
    bool lock = pscalCellLocksNeeded();
    if (lock) pthread_mutex_lock(&value_cell_mutex);
    VarType type = VALUE_TYPE(*cell);
    ObjHeader* held;
    uint32_t sharers = vmStorageSharers(cell, &held), found = 0;
    Value* low = (cell >= vm->stack && cell < vm->stackTop) ? cell + 1 : vm->stack;
    Value* v = vm->stackTop;
    while (v > low && found < sharers) {
        v--;
        if (vmHoldsStorage(v, type, held)) found++;
    }
    if (sharers && found == sharers) {
        Value copy = makeCopyOfValue(cell);
        ObjHeader* copied = PSCAL_VALUE_PTR(copy, ObjHeader);
        for (Value* w = v; w < vm->stackTop; w++) {
            if (!vmHoldsStorage(w, type, held)) continue;
            pscalValueSetHeapPtrBits(w, copied);
            if (--found) pscalObjRetain(copied);
            pscalObjRelease(held); // never the last: the cell holds it
        }
        sharers = 0;
    }
    if (lock) pthread_mutex_unlock(&value_cell_mutex);
    if (sharers || isPascalStringType(type)) valueEnsureUnique(cell);
}

static inline __attribute__((always_inline)) void vmOwnCell(VM* vm, Value* cell) {
    VarType type = VALUE_TYPE(*cell);
    if (type != TYPE_ARRAY && type != TYPE_RECORD && !isPascalStringType(type)) {
        valueEnsureUnique(cell);
        return;
    }
    // (With other threads about, the count is read under the lock only: see
    // valueEnsureUnique.)
    ObjHeader* held = PSCAL_VALUE_PTR(*cell, ObjHeader);
    if (pscalCellLocksNeeded() ||
        (held && atomic_load_explicit(&held->refcount, memory_order_acquire) > 1u)) {
        vmOwnSharedCell(vm, cell);
    }
}

/* A thread is about to start: what this VM's stack shares gets storage of its
 * own, each value for itself. While threads run nothing is shared anew
 * (copyValueForStack), but what was before would give the variable new storage
 * at another thread's first write into it, away from the addresses into it
 * that this thread holds, and that thread cannot look at this stack. */
static void vmUnshareStack(VM* vm) {
    pthread_mutex_lock(&value_cell_mutex);
    for (Value* v = vm->stack; v < vm->stackTop; v++) {
        ObjHeader* held;
        uint32_t sharers = vmStorageSharers(v, &held), above = 0;
        if (!sharers) continue;
        VarType type = VALUE_TYPE(*v);
        Value* w = v + 1;
        for (; w < vm->stackTop && above < sharers; w++) if (vmHoldsStorage(w, type, held)) above++;
        // All of them on the stack: the lowest is the variable, and keeps it.
        for (Value* s = above == sharers ? v + 1 : v; s < w; s++) {
            if (!vmHoldsStorage(s, type, held)) continue;
            Value copy = makeCopyOfValue(s);
            pscalValueSetHeapPtrBits(s, PSCAL_VALUE_PTR(copy, ObjHeader));
            pscalObjRelease(held);
        }
    }
    pthread_mutex_unlock(&value_cell_mutex);
}

void vmOwnCellForWrite(VM* vm, Value* cell) {
    if (!cell) return;
    if (vm) vmOwnCell(vm, cell);
    else valueEnsureUnique(cell);
}

/* The same before `target := src` for a whole record or static array, whose
 * assignment goes into the target's storage only if nobody shares that. */
static inline void vmOwnTarget(VM* vm, Value* target, const Value* src) {
    VarType type = VALUE_TYPE(*target);
    if ((type == TYPE_ARRAY || type == TYPE_RECORD) && VALUE_TYPE(*src) == type &&
        PSCAL_VALUE_PTR(*target, ObjHeader) != PSCAL_VALUE_PTR(*src, ObjHeader)) {
        vmOwnCell(vm, target);
    }
}

void vmAssignCell(VM* vm, Value* target, const Value* src) {
    if (!target || !src || target == src) return;
    if (vm) vmOwnTarget(vm, target, src);
    if (valueAssignAggregateInPlaceFor(vm, target, src)) return;
    Value copy = makeCopyOfValue(src);
    freeValue(target);
    *target = copy;
}

// A push that needs more stack: grow it, or report the overflow. Out of line,
// so the common push is a compare, a store and an increment wherever it is
// used (out of line it was 7% of a record-heavy program's time).
static __attribute__((noinline, cold)) void vmPushSlow(VM* vm, Value value) {
    size_t used = (size_t)(vm->stackTop - vm->stack);
    if (used >= vm->stackCommittedValues && !vmGrowStackStorage(vm, used + 1)) {
        /* A push cannot stop its instruction, and the ones after it reported the same
         * again: seven times for one runaway recursion under Aether. */
        if (!(frontendIsAether() && vm->runtime_error_raised))
            runtimeError(vm, "VM Error: Stack overflow.");
        return;
    }
    *vm->stackTop = value;
    vm->stackTop++;
}

static inline __attribute__((always_inline)) void push(VM* vm, Value value) {
    if (__builtin_expect((size_t)(vm->stackTop - vm->stack) >= vm->stackCommittedValues, 0)) {
        vmPushSlow(vm, value);
        return;
    }
    *vm->stackTop = value;
    vm->stackTop++;
}

static Value copyInterfaceReceiverAlias(Value* receiverCell) {
    Value alias = copyValueForStack(receiverCell);
    if (VALUE_TYPE(alias) == TYPE_POINTER && PTR_BASE_TYPE_NODE(alias) == OWNED_POINTER_SENTINEL) {
        PTR_BASE_TYPE_NODE(alias) = NULL;
    }
    return alias;
}

static Symbol* findProcedureByAddress(HashTable* table, uint32_t address) {
    if (!table) return NULL;
    for (int i = 0; i < HASHTABLE_SIZE; i++) {
        for (Symbol* s = table->buckets[i]; s; s = s->next) {
            if (s->is_defined && s->bytecode_address == address) {
                return s;
            }
            if (s->type_def && s->type_def->symbol_table) {
                Symbol* nested = findProcedureByAddress((HashTable*)s->type_def->symbol_table, address);
                if (nested) return nested;
            }
        }
    }
    return NULL;
}

static Symbol* resolveProcedureAlias(Symbol* symbol) {
    if (symbol && symbol->is_alias && symbol->real_symbol) {
        return symbol->real_symbol;
    }
    return symbol;
}

static void populateProcedureCacheFromTable(VM* vm, HashTable* table) {
    if (!vm || !table || !vm->procedureByAddress) {
        return;
    }

    for (int i = 0; i < HASHTABLE_SIZE; ++i) {
        for (Symbol* entry = table->buckets[i]; entry; entry = entry->next) {
            Symbol* resolved = resolveProcedureAlias(entry);
            if (resolved && resolved->is_defined && resolved->bytecode_address >= 0) {
                size_t address = (size_t)resolved->bytecode_address;
                if (address < vm->procedureByAddressSize) {
                    vm->procedureByAddress[address] = resolved;
                }
            }
            if (entry->type_def && entry->type_def->symbol_table) {
                populateProcedureCacheFromTable(vm, (HashTable*)entry->type_def->symbol_table);
            }
        }
    }
}

static void vmPopulateProcedureAddressCache(VM* vm) {
    if (!vm) return;

    if (!vm->chunk || !vm->procedureTable) {
        if (vm->procedureByAddress && vm->procedureByAddressSize > 0) {
            memset(vm->procedureByAddress, 0, vm->procedureByAddressSize * sizeof(Symbol*));
        }
        return;
    }

    size_t requiredSize = (size_t)vm->chunk->count;
    if (requiredSize == 0) {
        if (vm->procedureByAddress && vm->procedureByAddressSize > 0) {
            memset(vm->procedureByAddress, 0, vm->procedureByAddressSize * sizeof(Symbol*));
        }
        return;
    }

    if (vm->procedureByAddressSize < requiredSize) {
        Symbol** newCache = calloc(requiredSize, sizeof(Symbol*));
        if (!newCache) {
            return;
        }
        if (vm->procedureByAddress) {
            free(vm->procedureByAddress);
        }
        vm->procedureByAddress = newCache;
        vm->procedureByAddressSize = requiredSize;
    } else {
        memset(vm->procedureByAddress, 0, vm->procedureByAddressSize * sizeof(Symbol*));
    }

    populateProcedureCacheFromTable(vm, vm->procedureTable);
}

static Symbol* vmGetProcedureByAddress(VM* vm, uint32_t address) {
    if (!vm) return NULL;

    Symbol* symbol = NULL;
    if (vm->procedureByAddress && (size_t)address < vm->procedureByAddressSize) {
        symbol = vm->procedureByAddress[address];
    }

    if (!symbol) {
        symbol = findProcedureByAddress(vm->procedureTable, address);
    }

    Symbol* resolved = resolveProcedureAlias(symbol);
    if (resolved && vm->procedureByAddress && (size_t)address < vm->procedureByAddressSize) {
        vm->procedureByAddress[address] = resolved;
    }
    return resolved;
}

static bool procedureVisibleFromFrames(VM* vm, Symbol* symbol) {
    if (!symbol) return false;
    if (!symbol->enclosing) return true;
    if (!vm) return false;

    for (int fi = vm->frameCount - 1; fi >= 0; fi--) {
        Symbol* frame_symbol = vm->frames[fi].function_symbol;
        while (frame_symbol) {
            if (frame_symbol == symbol->enclosing) {
                return true;
            }
            frame_symbol = frame_symbol->enclosing;
        }
    }
    return false;
}

static Symbol* findProcedureByName(HashTable* table, const char* lookup_name, VM* vm) {
    if (!table || !lookup_name) return NULL;

    Symbol* sym = resolveProcedureAlias(hashTableLookup(table, lookup_name));
    if (sym && procedureVisibleFromFrames(vm, sym)) {
        return sym;
    }

    for (int i = 0; i < HASHTABLE_SIZE; ++i) {
        for (Symbol* entry = table->buckets[i]; entry; entry = entry->next) {
            if (entry->type_def && entry->type_def->symbol_table) {
                Symbol* nested = findProcedureByName((HashTable*)entry->type_def->symbol_table, lookup_name, vm);
                if (nested) {
                    return nested;
                }
            }
        }
    }

    return NULL;
}

// Resolves a CALL_USER_PROC callee the way the source scopes it: routines
// nested in the calling routine first, then those nested in each enclosing
// routine outward, then the global table. findProcedureByName (global table
// first, then any nested routine whose parent is anywhere on the call
// stack) stays as the last resort; on its own it ran the global routine
// instead of a nested one that shadows it, and a sibling routine's nested
// helper instead of the caller's own.
static Symbol* vmResolveUserProc(VM* vm, const char* lookup_name) {
    if (vm->frameCount > 0) {
        for (Symbol* scope = vm->frames[vm->frameCount - 1].function_symbol;
             scope; scope = scope->enclosing) {
            HashTable* nested = (scope->type_def && scope->type_def->symbol_table)
                                    ? (HashTable*)scope->type_def->symbol_table
                                    : NULL;
            Symbol* hit = nested ? resolveProcedureAlias(hashTableLookup(nested, lookup_name)) : NULL;
            if (hit) {
                return hit;
            }
        }
    }
    Symbol* global = resolveProcedureAlias(hashTableLookup(vm->procedureTable, lookup_name));
    if (global) {
        return global;
    }
    return findProcedureByName(vm->procedureTable, lookup_name, vm);
}

static void vmFreeUserProcSiteCache(VM* vm) {
    free(vm->userProcBySite);
    vm->userProcBySite = NULL;
    vm->userProcBySiteSize = 0;
    vm->userProcBySiteChunk = NULL;
}

// Lexical resolution depends only on where the call is, so each call site's
// callee is looked up once per chunk instead of on every call (a name copy,
// lowercase and hash lookup each time, and for a nested callee a scan of
// every procedure table).
static Symbol* vmUserProcSiteLookup(VM* vm, size_t site) {
    if (vm->userProcBySiteChunk != vm->chunk || site >= vm->userProcBySiteSize) {
        return NULL;
    }
    return vm->userProcBySite[site];
}

static void vmUserProcSiteStore(VM* vm, size_t site, Symbol* symbol) {
    if (!vm->chunk || vm->chunk->count <= 0) {
        return;
    }
    if (vm->userProcBySiteChunk != vm->chunk ||
        vm->userProcBySiteSize != (size_t)vm->chunk->count) {
        vmFreeUserProcSiteCache(vm);
        vm->userProcBySite = (Symbol**)calloc((size_t)vm->chunk->count, sizeof(Symbol*));
        if (!vm->userProcBySite) {
            return;
        }
        vm->userProcBySiteSize = (size_t)vm->chunk->count;
        vm->userProcBySiteChunk = vm->chunk;
    }
    if (site < vm->userProcBySiteSize) {
        vm->userProcBySite[site] = symbol;
    }
}

// push()/pop()/peek() can't return an error, so on a fault they report and
// hand back nil (pop/peek) or drop the value (push). The handler finishes on
// that and the dispatch loop stops before the next instruction (see
// runtime_error_raised).
// Always inlined: interpretBytecode calls it on most opcodes, and past a
// certain size of that function the compiler stopped inlining it there.
static inline __attribute__((always_inline)) Value pop(VM* vm) {
    if (vm->stackTop == vm->stack) {
        runtimeError(vm, "VM Error: Stack underflow (pop from empty stack).");
        return makeNil();
    }
    vm->stackTop--;
    Value result = *vm->stackTop; // Make a copy of the value to return.

    // Mark the slot as vacant without incurring the cost of makeNil(). This
    // needs a raw bits write, not AS_POINTER(*vm->stackTop) = NULL: that
    // macro now dereferences the payload as a PointerObj* (VM 2.0 Phase
    // 4g), but the vacated slot's payload could have held ANY type before
    // this (an EnumObj*, ArrayObj*, etc, now stale garbage) --
    // dereferencing it as a pointer wrapper would crash. The actual intent
    // here has always been "zero the raw payload bits," which pre-4g/4i
    // happened to be spelled the same as "clear the pointer payload"
    // (ptr_val was a plain field then); post-collapse those are different
    // operations, and this one wants the former.
    SET_VALUE_TYPE(vm->stackTop, TYPE_VOID);
    pscalValueSetHeapPtrBits(vm->stackTop, NULL);

    return result; // Return the copy, which the caller is now responsible for.
}
static Value peek(VM* vm, int distance) { // Using your original name 'peek'
    if (vm->stackTop - vm->stack < distance + 1) {
        runtimeError(vm, "VM Error: Stack underflow (peek too deep).");
        return makeNil();
    }
    return vm->stackTop[-(distance + 1)];
}

// --- Host Function C Implementations ---
static Value vmHostQuitRequested(VM* vm) {
    // break_requested is an atomic flag from globals.h/globals.c
    // makeBoolean is from core/utils.h
    return makeBoolean(atomic_load(&break_requested));
}

// Resolves what CreateThread/spawn/TaskSpawn was given to an entry point:
// a closure, a procedure name, or an integer procedure address. On success a
// closure's environment is retained into *outEnv (release it after the
// spawn). An integer must be the entry address of a procedure: it used to go
// straight to `ip = code + entry`, so a stray number ran bytes past the end
// of the code or crashed the VM.
static bool vmResolveThreadTarget(VM* vm, Value target, const char* what, uint32_t* outEntry,
                                  ClosureEnvPayload** outEnv, Symbol** outSymbol) {
    *outEntry = 0;
    *outEnv = NULL;
    *outSymbol = NULL;
    if (VALUE_TYPE(target) == TYPE_CLOSURE) {
        *outEntry = (uint32_t)AS_CLOSURE(target).entry_offset;
        *outEnv = AS_CLOSURE(target).env;
        *outSymbol = AS_CLOSURE(target).symbol;
        if (*outEnv) {
            retainClosureEnv(*outEnv);
        }
        return true;
    }
    if (isPascalStringType(VALUE_TYPE(target)) && AS_STRING(target)) {
        char lookup_name[MAX_SYMBOL_LENGTH + 1];
        strncpy(lookup_name, AS_STRING(target), MAX_SYMBOL_LENGTH);
        lookup_name[MAX_SYMBOL_LENGTH] = '\0';
        toLowerString(lookup_name);
        Symbol* proc_symbol = findProcedureByName(vm->procedureTable, lookup_name, vm);
        if (proc_symbol && proc_symbol->is_defined && proc_symbol->bytecode_address >= 0) {
            *outEntry = (uint32_t)proc_symbol->bytecode_address;
            *outSymbol = proc_symbol;
            return true;
        }
        return false;
    }
    if (IS_INTLIKE(target)) {
        long long raw = asI64(target);
        Symbol* proc_symbol = NULL;
        if (raw >= 0 && vm->chunk && raw < (long long)vm->chunk->count) {
            proc_symbol = vmGetProcedureByAddress(vm, (uint32_t)raw);
        }
        if (!proc_symbol) {
            runtimeError(vm, "VM Error: %s target %lld is not the address of a procedure.", what, raw);
            return false;
        }
        *outEntry = (uint32_t)raw;
        *outSymbol = proc_symbol;
        return true;
    }
    return false;
}

// A spawn passes at least the routine's parameters: there is no other check
// between the spawn site and the new frame, and a short argument list left
// the frame's slots misaligned ("Local slot index out of range"). With
// allow_extra, arguments past the parameters are dropped (the worker pushes
// only as many as the routine takes): CreateThread(@P, arg) passes its one
// argument whether or not P takes it.
static bool vmCheckThreadArity(VM* vm, const Symbol* proc, int argc, const char* what, bool allow_extra) {
    int expected = vmProcParamCount(proc);
    if (expected < 0 || expected == argc || (allow_extra && argc > expected)) {
        return true;
    }
    runtimeError(vm, "VM Error: %s of '%s' passes %d argument(s); it takes %d.", what,
                 proc && proc->name ? proc->name : "<anonymous>", argc, expected);
    return false;
}

static Value vmHostCreateThreadAddr(VM* vm) {
    // [addr, arg0, arg1, ..., argc] -- argc on top. CreateThread compiles to
    // [addr, arg, 1]. It used to compile to [addr, arg], read as argc when
    // arg was an integer: CreateThread(@P, 3) popped three "arguments" and
    // underflowed, and CreateThread(@P, 0) needed a guess.
    Value argcVal = pop(vm);
    if (!IS_INTLIKE(argcVal)) {
        freeValue(&argcVal);
        runtimeError(vm, "VM Error: CreateThread expects an argument count on top of the stack.");
        return makeInt(-1);
    }
    int argc = (int)AS_INTEGER(argcVal);
    freeValue(&argcVal);
    if (argc < 0 || vm->stackTop - vm->stack < argc + 1) {
        runtimeError(vm, "VM Error: Stack underflow in CreateThread.");
        return makeInt(-1);
    }
    // All of them: this used to keep only the first 8 (a fixed array)
    // and drop the rest.
    Value* args = argc > 0 ? (Value*)calloc((size_t)argc, sizeof(Value)) : NULL;
    if (argc > 0 && !args) {
        runtimeError(vm, "VM Error: Out of memory starting a thread.");
        return makeInt(-1);
    }
    for (int i = argc - 1; i >= 0; i--) {
        args[i] = pop(vm);
        vmOwnLeavingValue(&args[i]);
    }
    Value addrVal = pop(vm);
    uint32_t entry = 0;
    ClosureEnvPayload* closureEnv = NULL;
    Symbol* closureSymbol = NULL;
    bool validEntry = vmResolveThreadTarget(vm, addrVal, "CreateThread", &entry, &closureEnv, &closureSymbol);
    freeValue(&addrVal);

    int id = -1;
    if (!validEntry) {
        if (!vm->abort_requested) {
            runtimeError(vm, "VM Error: CreateThread requires a procedure pointer or closure.");
        }
    } else if (vmCheckThreadArity(vm, closureSymbol, argc, "spawn", true)) {
        id = createThreadWithArgs(vm, entry, closureEnv, closureSymbol, argc, args, NULL);
    }
    if (closureEnv) {
        releaseClosureEnv(closureEnv);
    }
    // The job holds its own copies (vmThreadJobCreate); these were leaked.
    for (int i = 0; i < argc; ++i) {
        freeValue(&args[i]);
    }
    free(args);
    return makeInt(id < 0 ? -1 : id);
}

// VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1):
// TaskSpawn's entry-resolution logic -- the same closure/procedure-name/
// procedure-address dispatch vmHostCreateThreadAddr above uses, over
// createThreadWithArgs (the SAME createThreadJob/ThreadJobQueue path, not a
// second pool). Takes `fnVal` and an already-materialized `argv` array
// directly, matching a VmBuiltinFn's calling convention. Does not free/
// consume fnVal or argv -- the caller (a builtin) owns that via its normal
// argument-cleanup path. Returns the new thread id (and the job's generation
// for its TaskObj), or -1 with runtimeError already raised.
int vmHostCreateTaskEntry(VM* vm, Value fnVal, int argc, const Value* argv, uint32_t* outGeneration) {
    if (outGeneration) {
        *outGeneration = 0;
    }
    if (!vm) {
        return -1;
    }
    uint32_t entry = 0;
    ClosureEnvPayload* closureEnv = NULL;
    Symbol* closureSymbol = NULL;
    if (!vmResolveThreadTarget(vm, fnVal, "TaskSpawn", &entry, &closureEnv, &closureSymbol)) {
        if (!vm->abort_requested) {
            runtimeError(vm, "TaskSpawn requires a procedure pointer or closure.");
        }
        return -1;
    }
    if (!vmCheckThreadArity(vm, closureSymbol, argc, "TaskSpawn", false)) {
        if (closureEnv) {
            releaseClosureEnv(closureEnv);
        }
        return -1;
    }

    int id = createThreadWithArgs(vm, entry, closureEnv, closureSymbol, argc, argv, outGeneration);
    if (closureEnv) {
        releaseClosureEnv(closureEnv);
    }
    if (id < 0 && !vm->abort_requested) {
        if (vmThreadPoolStopping(vm)) {
            // The program is ending; the spawn was refused, not over a limit.
            vm->abort_requested = true;
            vm->runtime_error_raised = true;
        } else {
            runtimeError(vm, "Task limit exceeded.");
        }
    }
    return id;
}

// HOST_FN_BOX_LOCAL: moves the local whose slot address is on the stack into
// a cell and leaves the cell's address in the slot.
static Value vmHostBoxLocal(VM* vm) {
    Value addr = pop(vm);
    Value* slot = (VALUE_TYPE(addr) == TYPE_POINTER) ? (Value*)AS_POINTER(addr) : NULL;
    freeValue(&addr);
    if (!slot || !vmStackHolds(vm, slot)) {
        runtimeError(vm, "VM Error: BOX_LOCAL expects the address of a local.");
        return makeNil();
    }
    if (vm->boxedLocalCount == vm->boxedLocalCapacity) {
        int cap = vm->boxedLocalCapacity ? vm->boxedLocalCapacity * 2 : 16;
        VmBoxedLocal* grown = (VmBoxedLocal*)realloc(vm->boxedLocals, (size_t)cap * sizeof(VmBoxedLocal));
        if (!grown) {
            fprintf(stderr, "Fatal VM Error: Out of memory boxing a local.\n");
            EXIT_FAILURE_HANDLER();
        }
        vm->boxedLocals = grown;
        vm->boxedLocalCapacity = cap;
    }
    vmOwnLeavingValue(slot);
    ClosureCell* cell = closureCellCreate(*slot);  // moves the value
    *slot = makePointer(&cell->value, NULL);
    vm->boxedLocals[vm->boxedLocalCount].slot = slot;
    vm->boxedLocals[vm->boxedLocalCount].cell = cell;
    vm->boxedLocalCount++;
    return makeNil();
}

static Value vmHostCreateClosure(VM* vm) {
    Value entryVal = pop(vm);
    if (!IS_INTLIKE(entryVal)) {
        freeValue(&entryVal);
        runtimeError(vm, "VM Error: Closure creation requires integer entry address.");
        return makeNil();
    }
    uint32_t entry = (uint32_t)AS_INTEGER(entryVal);
    freeValue(&entryVal);

    Value countVal = pop(vm);
    int capture_count = 0;
    if (IS_INTLIKE(countVal)) {
        capture_count = (int)AS_INTEGER(countVal);
    }
    freeValue(&countVal);
    if (capture_count < 0) {
        runtimeError(vm, "VM Error: Closure capture count cannot be negative.");
        return makeNil();
    }

    Symbol* proc_symbol = vmGetProcedureByAddress(vm, entry);
    if (!proc_symbol) {
        for (int i = 0; i < capture_count; ++i) {
            Value discard = pop(vm);
            freeValue(&discard);
        }
        runtimeError(vm, "VM Error: Unknown procedure for closure entry %u.", entry);
        return makeNil();
    }

    if (capture_count != proc_symbol->upvalue_count) {
        for (int i = 0; i < capture_count; ++i) {
            Value discard = pop(vm);
            freeValue(&discard);
        }
        runtimeError(vm,
                     "VM Error: Closure capture count mismatch for '%s' (expected %d, got %d).",
                     pscalPlainName(proc_symbol->name ? proc_symbol->name : "<anonymous>"),
                     proc_symbol->upvalue_count, capture_count);
        return makeNil();
    }

    ClosureEnvPayload* env = createClosureEnv((uint16_t)capture_count, TYPE_CLOSURE);
    env->symbol = proc_symbol;
    VmCaptureHolders holders = {{NULL}, 0, {{0}}, 0};

    for (int i = capture_count - 1; i >= 0; --i) {
        Value captured = pop(vm);
        if (VALUE_TYPE(captured) != TYPE_POINTER || AS_POINTER(captured) == NULL) {
            freeValue(&captured);
            releaseClosureEnv(env);
            runtimeError(vm, "VM Error: Expected pointer for captured closure variable.");
            return makeNil();
        }
        // Captures are by reference, also for a closure stored past its
        // routine: while the frame lives the closure and the routine (and
        // any other closure over the same variable) share it, and when the
        // frame returns vmCloseCaptures moves it into a cell they all keep.
        // (A copy taken here made `fns[1] := @Next` count separately from
        // the routine and from `fns[2] := @Next`.)
        Value* target = (Value*)AS_POINTER(captured);
        vmBindCapturedSlot(vm, env, (uint16_t)i, target, &holders);
        freeValue(&captured);
    }

    vmRegisterCaptureHolders(vm, env, &holders);
    Value closure = makeClosure(entry, proc_symbol, env);
    releaseClosureEnv(env);
    return closure;
}

typedef struct RuntimeVTableEntry {
    char* className;
    const void* run;  // the run's procedure table: its addresses are what the table holds
    Value* table;
    struct RuntimeVTableEntry* next;
} RuntimeVTableEntry;

// Interface method tables, one per "<class>|<interface>" pair of a run, shared
// by its VMs (worker threads box interfaces too), so the list is only touched
// under runtimeVTablesMutex. An entry's table is never changed once built;
// interface values point straight at it. A process can run several programs
// (iOS), at once or in turn, and their tables hold different addresses under
// the same names, so an entry goes when its run's root VM does.
static RuntimeVTableEntry* runtimeVTables = NULL;
static pthread_mutex_t runtimeVTablesMutex = PTHREAD_MUTEX_INITIALIZER;

static RuntimeVTableEntry* findRuntimeVTableEntry(const void* run, const char* classNameLower) {
    for (RuntimeVTableEntry* entry = runtimeVTables; entry; entry = entry->next) {
        if (entry->run == run && entry->className && strcasecmp(entry->className, classNameLower) == 0) {
            return entry;
        }
    }
    return NULL;
}

static RuntimeVTableEntry* createRuntimeVTableEntry(const void* run, const char* classNameLower) {
    RuntimeVTableEntry* entry = (RuntimeVTableEntry*)calloc(1, sizeof(RuntimeVTableEntry));
    if (!entry) {
        return NULL;
    }
    entry->className = strdup(classNameLower);
    if (!entry->className) {
        free(entry);
        return NULL;
    }
    entry->run = run;
    entry->table = NULL;
    entry->next = runtimeVTables;
    runtimeVTables = entry;
    return entry;
}

static void vmFreeRuntimeVTableEntries(RuntimeVTableEntry* entry) {
    while (entry) {
        RuntimeVTableEntry* next = entry->next;
        free(entry->className);
        if (entry->table) {
            freeValue(entry->table);
            free(entry->table);
        }
        free(entry);
        entry = next;
    }
}

static void vmFreeRuntimeVTables(void) {
    pthread_mutex_lock(&runtimeVTablesMutex);
    RuntimeVTableEntry* entry = runtimeVTables;
    runtimeVTables = NULL;
    pthread_mutex_unlock(&runtimeVTablesMutex);
    vmFreeRuntimeVTableEntries(entry);
}

static void vmFreeRuntimeVTablesOfRun(const void* run) {
    if (!run) {
        return;
    }
    RuntimeVTableEntry* doomed = NULL;
    pthread_mutex_lock(&runtimeVTablesMutex);
    RuntimeVTableEntry** link = &runtimeVTables;
    while (*link) {
        RuntimeVTableEntry* entry = *link;
        if (entry->run == run) {
            *link = entry->next;
            entry->next = doomed;
            doomed = entry;
        } else {
            link = &entry->next;
        }
    }
    pthread_mutex_unlock(&runtimeVTablesMutex);
    vmFreeRuntimeVTableEntries(doomed);
}

static void vmCleanupGlobalCachesIfIdle(void) {
    // Pre-existing peek-before-lock race (TSan-confirmed, Docs/pscal_vm2_plan.md
    // Phase 5a prerequisite fix): vmProcRegistryIsEmpty() used to check
    // gVmProcRegistryCount==0 and release gVmProcRegistryLock before the
    // caller acted on the answer, so two threads tearing down their VMs at
    // nearly the same moment (e.g. two pool workers freeVM-ing concurrently
    // at shutdown) could both observe "empty" and both free the same
    // process-global runtimeVTables list / shell-builtin-profile arrays --
    // same bug shape as the dynamic-array peek-before-lock races fixed just
    // before this phase. Fix: hold the registry lock across the check *and*
    // the frees, exactly like every other mutation of this registry does.
    pthread_mutex_lock(&gVmProcRegistryLock);
    if (gVmLiveCount == 0) {
        vmFreeRuntimeVTables();
        vmFreeShellBuiltinProfiles();
    }
    pthread_mutex_unlock(&gVmProcRegistryLock);
}

static AST* vmResolveInterfaceAST(AST* interfaceType) {
    AST* current = interfaceType;
    int depth = 0;
    while (current && depth < 16) {
        if (current->type == AST_TYPE_DECL && current->left) {
            current = current->left;
            depth++;
            continue;
        }
        if (current->type == AST_TYPE_REFERENCE && current->token && current->token->value) {
            AST* looked = vmLookupType(current->token->value);
            if (!looked || looked == current) {
                break;
            }
            current = looked;
            depth++;
            continue;
        }
        break;
    }
    return current;
}

static bool runtimeAddInterfaceMethod(AST*** methods, int* count, int* capacity, AST* method) {
    if (!methods || !count || !capacity || !method || !method->token || !method->token->value) {
        return false;
    }

    for (int i = 0; i < *count; i++) {
        AST* existing = (*methods)[i];
        if (existing && existing->token && existing->token->value &&
            strcasecmp(existing->token->value, method->token->value) == 0) {
            return true;
        }
    }

    if (*count == *capacity) {
        int newCapacity = (*capacity == 0) ? 4 : (*capacity * 2);
        AST** resized = (AST**)realloc(*methods, sizeof(AST*) * (size_t)newCapacity);
        if (!resized) {
            return false;
        }
        *methods = resized;
        *capacity = newCapacity;
    }

    (*methods)[(*count)++] = method;
    return true;
}

static bool collectRuntimeInterfaceMethods(AST* interfaceType,
                                           AST*** methods,
                                           int* count,
                                           int* capacity,
                                           int depth) {
    if (depth > 32) {
        return false;
    }

    interfaceType = vmResolveInterfaceAST(interfaceType);
    if (!interfaceType || interfaceType->type != AST_INTERFACE) {
        return false;
    }

    AST* baseList = interfaceType->extra;
    if (baseList) {
        if (baseList->type == AST_LIST) {
            for (int i = 0; i < baseList->child_count; i++) {
                if (!collectRuntimeInterfaceMethods(baseList->children[i], methods, count, capacity, depth + 1)) {
                    return false;
                }
            }
        } else {
            if (!collectRuntimeInterfaceMethods(baseList, methods, count, capacity, depth + 1)) {
                return false;
            }
        }
    }

    for (int i = 0; i < interfaceType->child_count; i++) {
        AST* method = interfaceType->children[i];
        if (!method) {
            continue;
        }
        if (method->type != AST_PROCEDURE_DECL && method->type != AST_FUNCTION_DECL) {
            continue;
        }
        if (!runtimeAddInterfaceMethod(methods, count, capacity, method)) {
            return false;
        }
    }

    return true;
}

// Builds the method-address table of `className`'s implementation of
// `interfaceType`, indexed by interface method slot.
static bool buildRuntimeInterfaceVTable(const char* className,
                                        const char* class_lower,
                                        AST* interfaceType,
                                        Value* out) {
    int method_capacity = 0;
    int method_count = 0;
    int* addrs = NULL;

    AST** methods = NULL;
    int collected_count = 0;
    int collected_capacity = 0;
    if (!collectRuntimeInterfaceMethods(interfaceType,
                                        &methods,
                                        &collected_count,
                                        &collected_capacity,
                                        0)) {
        free(methods);
        return false;
    }

    for (int i = 0; i < collected_count; i++) {
        AST* method = methods[i];
        const char* method_name = (method && method->token) ? method->token->value : NULL;
        if (!method_name) {
            free(methods);
            free(addrs);
            return false;
        }

        int slot = method->i_val >= 0 ? method->i_val : i;
        if (slot >= method_capacity) {
            int new_capacity = method_capacity < 4 ? 4 : method_capacity * 2;
            while (new_capacity <= slot) {
                new_capacity *= 2;
            }
            int* resized = (int*)realloc(addrs, (size_t)new_capacity * sizeof(int));
            if (!resized) {
                free(methods);
                free(addrs);
                return false;
            }
            for (int j = method_capacity; j < new_capacity; j++) {
                resized[j] = -1;
            }
            addrs = resized;
            method_capacity = new_capacity;
        }

        char method_lower[MAX_SYMBOL_LENGTH];
        strncpy(method_lower, method_name, sizeof(method_lower) - 1);
        method_lower[sizeof(method_lower) - 1] = '\0';
        toLowerString(method_lower);

        char qualified[MAX_SYMBOL_LENGTH * 2 + 2];
        snprintf(qualified, sizeof(qualified), "%s.%s", class_lower, method_lower);
        Symbol* sym = lookupProcedure(qualified);
        if (!sym) {
            snprintf(qualified, sizeof(qualified), "%s.%s", className, method_name);
            sym = lookupProcedure(qualified);
        }
        // A method the record takes from the record it `inherit`s (and that
        // one's base, and so on).
        AST* rec = sym ? NULL : vmLookupType(className);
        for (int depth = 0; !sym && rec && depth < 16; depth++) {
            if (rec->type == AST_TYPE_REFERENCE && rec->right) {
                rec = rec->right;
            }
            AST* parent = (rec && rec->type == AST_RECORD_TYPE) ? rec->extra : NULL;
            if (!parent || parent->type != AST_TYPE_REFERENCE || !parent->token || !parent->token->value) {
                break;
            }
            char parent_lower[MAX_SYMBOL_LENGTH];
            strncpy(parent_lower, parent->token->value, sizeof(parent_lower) - 1);
            parent_lower[sizeof(parent_lower) - 1] = '\0';
            toLowerString(parent_lower);
            snprintf(qualified, sizeof(qualified), "%s.%s", parent_lower, method_lower);
            sym = lookupProcedure(qualified);
            rec = vmLookupType(parent->token->value);
        }
        if (!sym) {
            free(methods);
            free(addrs);
            return false;
        }

        Symbol* base = sym->is_alias ? sym->real_symbol : sym;
        if (!base) {
            free(methods);
            free(addrs);
            return false;
        }

        addrs[slot] = base->bytecode_address;
        if (slot + 1 > method_count) {
            method_count = slot + 1;
        }
    }

    free(methods);

    if (method_count == 0) {
        free(addrs);
        return false;
    }

    int lower = 0;
    int upper = method_count - 1;
    Value arr = makeArrayND(1, &lower, &upper, TYPE_INT32, NULL);
    if (!AS_ARRAY(arr)) {
        free(addrs);
        return false;
    }

    for (int i = 0; i < method_count; i++) {
        int addr = (i < method_capacity && addrs) ? addrs[i] : -1;
        AS_ARRAY(arr)[i] = makeInt(addr >= 0 ? addr : 0);
    }
    free(addrs);
    *out = arr;
    return true;
}

// The interface method table for `className` implementing the interface
// named `interfaceName`, built on first use and cached per (class,
// interface) pair. The key must name the interface: the interface AST's own
// token is the `interface` keyword for every Pascal interface, so a key
// built from it gave all of a class's interfaces the table of whichever
// was boxed first, and a call through the second dispatched to the wrong
// method. The table lives in the cache only -- it is never written into
// the receiver, whose single hidden __vtable field cannot hold one table
// per interface. NULL if the table cannot be built.
static Value* ensureRuntimeInterfaceVTable(VM* vm,
                                           const char* className,
                                           const char* interfaceName,
                                           AST* interfaceType) {
    if (!vm || !className || !interfaceName || !interfaceType || !vm->procedureTable) {
        return NULL;
    }

    char class_lower[MAX_SYMBOL_LENGTH];
    strncpy(class_lower, className, sizeof(class_lower) - 1);
    class_lower[sizeof(class_lower) - 1] = '\0';
    toLowerString(class_lower);

    char interface_lower[MAX_SYMBOL_LENGTH];
    strncpy(interface_lower, interfaceName, sizeof(interface_lower) - 1);
    interface_lower[sizeof(interface_lower) - 1] = '\0';
    toLowerString(interface_lower);

    char cache_key[(MAX_SYMBOL_LENGTH * 2) + 4];
    snprintf(cache_key, sizeof(cache_key), "%s|%s", class_lower, interface_lower);

    pthread_mutex_lock(&runtimeVTablesMutex);
    RuntimeVTableEntry* entry = findRuntimeVTableEntry(vm->procedureTable, cache_key);
    if (!entry || !entry->table || VALUE_TYPE(*entry->table) != TYPE_ARRAY || !AS_ARRAY(*entry->table)) {
        Value arr;
        if (!buildRuntimeInterfaceVTable(className, class_lower, interfaceType, &arr)) {
            pthread_mutex_unlock(&runtimeVTablesMutex);
            return NULL;
        }
        if (!entry) {
            entry = createRuntimeVTableEntry(vm->procedureTable, cache_key);
            if (!entry) {
                freeValue(&arr);
                pthread_mutex_unlock(&runtimeVTablesMutex);
                return NULL;
            }
        }
        if (!entry->table) {
            entry->table = (Value*)malloc(sizeof(Value));
            if (!entry->table) {
                freeValue(&arr);
                pthread_mutex_unlock(&runtimeVTablesMutex);
                return NULL;
            }
        } else {
            freeValue(entry->table);
        }
        *(entry->table) = arr;
    }
    Value* table = entry->table;
    pthread_mutex_unlock(&runtimeVTablesMutex);
    return table;
}

static Value vmHostBoxInterface(VM* vm) {
    if (!vm) {
        return makeNil();
    }

    Value typeNameVal = pop(vm);
    Value classNameVal = pop(vm);
    Value receiverVal = pop(vm);
    Value tablePtrVal = pop(vm);

    if (VALUE_TYPE(typeNameVal) != TYPE_STRING || !AS_STRING(typeNameVal)) {
        freeValue(&classNameVal);
        freeValue(&typeNameVal);
        freeValue(&receiverVal);
        freeValue(&tablePtrVal);
        runtimeError(vm, "VM Error: Interface cast requires interface type name string.");
        return makeNil();
    }

    if (VALUE_TYPE(classNameVal) != TYPE_STRING || !AS_STRING(classNameVal)) {
        freeValue(&classNameVal);
        freeValue(&typeNameVal);
        freeValue(&receiverVal);
        freeValue(&tablePtrVal);
        runtimeError(vm, "VM Error: Interface cast requires class type name string.");
        return makeNil();
    }

    AST* interfaceType = vmLookupType(AS_STRING(typeNameVal));
    if (!interfaceType) {
        // Report before the frees: freeValue clears the name being printed.
        runtimeError(vm, "VM Error: Unknown interface type '%s'.", AS_STRING(typeNameVal));
        freeValue(&classNameVal);
        freeValue(&typeNameVal);
        freeValue(&receiverVal);
        freeValue(&tablePtrVal);
        return makeNil();
    }

    if (VALUE_TYPE(receiverVal) != TYPE_POINTER) {
        Value* clone = (Value*)malloc(sizeof(Value));
        if (!clone) {
            freeValue(&classNameVal);
            freeValue(&typeNameVal);
            freeValue(&receiverVal);
            freeValue(&tablePtrVal);
            runtimeError(vm, "VM Error: Out of memory boxing interface receiver.");
            return makeNil();
        }
        *clone = makeCopyOfValue(&receiverVal);
        freeValue(&receiverVal);
        receiverVal = makePointer(clone, NULL);
        PTR_BASE_TYPE_NODE(receiverVal) = OWNED_POINTER_SENTINEL;

        bool invalid_type = false;
        Value* clonedRecord = resolveRecord(&receiverVal, &invalid_type);
        if (!clonedRecord || invalid_type || VALUE_TYPE(*clonedRecord) != TYPE_RECORD) {
            freeValue(&classNameVal);
            freeValue(&typeNameVal);
            freeValue(&receiverVal);
            freeValue(&tablePtrVal);
            runtimeError(vm, "VM Error: Unable to resolve cloned receiver for interface boxing.");
            return makeNil();
        }
    }

    const char* class_name_str = AS_STRING(classNameVal);
    Value* tableValuePtr = ensureRuntimeInterfaceVTable(vm, class_name_str, AS_STRING(typeNameVal), interfaceType);
    if (!tableValuePtr) {
        runtimeError(vm, "VM Error: Unable to initialise interface table for class '%s'.",
                     class_name_str ? class_name_str : "<unknown>");
        freeValue(&classNameVal);
        freeValue(&typeNameVal);
        freeValue(&receiverVal);
        freeValue(&tablePtrVal);
        return makeNil();
    }

    ClosureEnvPayload* payload = createClosureEnv(3, TYPE_INTERFACE);
    if (!payload) {
        freeValue(&classNameVal);
        freeValue(&typeNameVal);
        freeValue(&receiverVal);
        freeValue(&tablePtrVal);
        runtimeError(vm, "VM Error: Out of memory creating interface payload.");
        return makeNil();
    }

    Value* receiverCell = (Value*)malloc(sizeof(Value));
    Value* tableCell = (Value*)malloc(sizeof(Value));
    Value* classCell = (Value*)malloc(sizeof(Value));
    if (!receiverCell || !tableCell || !classCell) {
        if (receiverCell) free(receiverCell);
        if (tableCell) free(tableCell);
        if (classCell) free(classCell);
        releaseClosureEnv(payload);
        freeValue(&classNameVal);
        freeValue(&typeNameVal);
        freeValue(&receiverVal);
        freeValue(&tablePtrVal);
        runtimeError(vm, "VM Error: Out of memory capturing interface payload.");
        return makeNil();
    }

    *receiverCell = makeCopyOfValue(&receiverVal);
    if (VALUE_TYPE(*receiverCell) == TYPE_POINTER && PTR_BASE_TYPE_NODE(*receiverCell) == NULL &&
        PTR_BASE_TYPE_NODE(receiverVal) == OWNED_POINTER_SENTINEL) {
        PTR_BASE_TYPE_NODE(*receiverCell) = OWNED_POINTER_SENTINEL;
    }
    *tableCell = makePointer(tableValuePtr, NULL);
    const char* class_identity_source = class_name_str ? class_name_str : "";
    size_t class_identity_len = strlen(class_identity_source);
    char* lowered_identity = (char*)malloc(class_identity_len + 1);
    if (!lowered_identity) {
        free(receiverCell);
        free(tableCell);
        free(classCell);
        releaseClosureEnv(payload);
        freeValue(&classNameVal);
        freeValue(&typeNameVal);
        freeValue(&receiverVal);
        freeValue(&tablePtrVal);
        runtimeError(vm, "VM Error: Out of memory normalising class identity for interface payload.");
        return makeNil();
    }
    for (size_t i = 0; i < class_identity_len; ++i) {
        lowered_identity[i] = (char)tolower((unsigned char)class_identity_source[i]);
    }
    lowered_identity[class_identity_len] = '\0';
    *classCell = makeString(lowered_identity);
    free(lowered_identity);
    payload->slots[0] = receiverCell;
    payload->slots[1] = tableCell;
    payload->slots[2] = classCell;
    payload->symbol = NULL;

    Value iface = makeInterface(interfaceType, payload);

    releaseClosureEnv(payload);
    freeValue(&classNameVal);
    freeValue(&typeNameVal);
    if (VALUE_TYPE(receiverVal) == TYPE_POINTER && PTR_BASE_TYPE_NODE(receiverVal) == OWNED_POINTER_SENTINEL) {
        PTR_BASE_TYPE_NODE(receiverVal) = NULL;
    }
    freeValue(&receiverVal);
    freeValue(&tablePtrVal);
    return iface;
}

static Value vmHostInterfaceLookup(VM* vm) {
    if (!vm) {
        return makeNil();
    }

    Value methodIndexVal = pop(vm);
    Value ifaceVal = pop(vm);

    if (VALUE_TYPE(ifaceVal) != TYPE_INTERFACE) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface dispatch requires interface value.");
        return makeNil();
    }

    if (!IS_INTLIKE(methodIndexVal)) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface dispatch slot must be an integer.");
        return makeNil();
    }

    ClosureEnvPayload* payload = AS_INTERFACE(ifaceVal).payload;
    if (!payload || payload->slot_count < 2) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing receiver data.");
        return makeNil();
    }

    Value* receiverCell = payload->slots[0];
    Value* tableCell = payload->slots[1];
    if (!receiverCell || !tableCell) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing receiver or table.");
        return makeNil();
    }

    Value* tableValue = tableCell;
    while (tableValue && VALUE_TYPE(*tableValue) == TYPE_POINTER) {
        if (!AS_POINTER(*tableValue)) {
            freeValue(&methodIndexVal);
            freeValue(&ifaceVal);
            runtimeError(vm, "VM Error: Interface method table pointer is nil.");
            return makeNil();
        }
        tableValue = (Value*)AS_POINTER(*tableValue);
    }

    if (!tableValue || VALUE_TYPE(*tableValue) != TYPE_ARRAY || !AS_ARRAY(*tableValue)) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method table is not an array.");
        return makeNil();
    }

    if (ARRAY_DIMENSIONS(*tableValue) <= 0) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method table is empty.");
        return makeNil();
    }

    if (ARRAY_DIMENSIONS(*tableValue) != 1) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method table must be one-dimensional.");
        return makeNil();
    }

    if (!ARRAY_LOWER_BOUNDS(*tableValue) || !ARRAY_UPPER_BOUNDS(*tableValue)) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method table missing bounds metadata.");
        return makeNil();
    }

    int lower = ARRAY_LOWER_BOUNDS(*tableValue)[0];
    int upper = ARRAY_UPPER_BOUNDS(*tableValue)[0];
    int total = calculateArrayTotalSize(tableValue);
    if (total <= 0 || upper < lower) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method table has invalid bounds.");
        return makeNil();
    }

    int methodIndex = (int)AS_INTEGER(methodIndexVal);
    if (methodIndex < lower || methodIndex > upper) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method slot %d out of range.", methodIndex);
        return makeNil();
    }

    int offset = methodIndex - lower;
    if (offset < 0 || offset >= total) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method slot %d out of range.", methodIndex);
        return makeNil();
    }

    Value entry = AS_ARRAY(*tableValue)[offset];
    if (!IS_INTLIKE(entry)) {
        freeValue(&methodIndexVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface method entry must be an address.");
        return makeNil();
    }

    vmStoreThreadMyself(vm, copyInterfaceReceiverAlias(receiverCell));

    uint32_t target_address = (uint32_t)AS_INTEGER(entry);

    freeValue(&methodIndexVal);
    freeValue(&ifaceVal);
    return makeInt(target_address);
}

static Value vmHostInterfaceAssert(VM* vm) {
    if (!vm) {
        return makeNil();
    }

    Value targetTypeVal = pop(vm);
    Value ifaceVal = pop(vm);

    if (VALUE_TYPE(ifaceVal) != TYPE_INTERFACE) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface assertion requires interface value.");
        return makeNil();
    }

    if (VALUE_TYPE(targetTypeVal) != TYPE_STRING || !AS_STRING(targetTypeVal)) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface assertion requires target type name string.");
        return makeNil();
    }

    ClosureEnvPayload* payload = AS_INTERFACE(ifaceVal).payload;
    if (!payload || payload->slot_count < 2) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing receiver metadata.");
        return makeNil();
    }

    Value* receiverCell = payload->slots[0];
    Value* classCell = (payload->slot_count >= 3) ? payload->slots[2] : NULL;
    if (!receiverCell) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing receiver value.");
        return makeNil();
    }

    if (!classCell || VALUE_TYPE(*classCell) != TYPE_STRING || !AS_STRING(*classCell)) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing class identity.");
        return makeNil();
    }

    size_t type_len = strlen(AS_STRING(targetTypeVal));
    char* lowered_target = (char*)malloc(type_len + 1);
    if (!lowered_target) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Out of memory during interface assertion.");
        return makeNil();
    }
    for (size_t i = 0; i < type_len; ++i) {
        lowered_target[i] = (char)tolower((unsigned char)AS_STRING(targetTypeVal)[i]);
    }
    lowered_target[type_len] = '\0';

    bool matches = (strcmp(lowered_target, AS_STRING(*classCell)) == 0);
    free(lowered_target);

    if (!matches) {
        const char* actual = AS_STRING(*classCell) ? AS_STRING(*classCell) : "<unknown>";
        runtimeError(vm, "VM Error: Interface assertion expected '%s' but receiver is '%s'.",
                     AS_STRING(targetTypeVal), actual);
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        return makeNil();
    }

    Value result = copyInterfaceReceiverAlias(receiverCell);

    freeValue(&targetTypeVal);
    freeValue(&ifaceVal);
    return result;
}

static Value vmHostInterfaceIs(VM* vm) {
    if (!vm) {
        return makeBoolean(false);
    }

    Value targetTypeVal = pop(vm);
    Value ifaceVal = pop(vm);

    if (VALUE_TYPE(ifaceVal) != TYPE_INTERFACE) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface type test requires interface value.");
        return makeBoolean(false);
    }

    if (VALUE_TYPE(targetTypeVal) != TYPE_STRING || !AS_STRING(targetTypeVal)) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface type test requires target type name string.");
        return makeBoolean(false);
    }

    ClosureEnvPayload* payload = AS_INTERFACE(ifaceVal).payload;
    if (!payload || payload->slot_count < 3) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing receiver metadata.");
        return makeNil();
    }

    Value* receiverCell = payload->slots[0];
    Value* classCell = payload->slots[2];
    if (!receiverCell) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing receiver value.");
        return makeNil();
    }
    if (!classCell || VALUE_TYPE(*classCell) != TYPE_STRING || !AS_STRING(*classCell)) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Interface payload missing class identity.");
        return makeNil();
    }

    size_t type_len = strlen(AS_STRING(targetTypeVal));
    char* lowered_target = (char*)malloc(type_len + 1);
    if (!lowered_target) {
        freeValue(&targetTypeVal);
        freeValue(&ifaceVal);
        runtimeError(vm, "VM Error: Out of memory during interface type test.");
        return makeBoolean(false);
    }

    for (size_t i = 0; i < type_len; ++i) {
        lowered_target[i] = (char)tolower((unsigned char)AS_STRING(targetTypeVal)[i]);
    }
    lowered_target[type_len] = '\0';

    bool matches = (strcmp(lowered_target, AS_STRING(*classCell)) == 0);
    free(lowered_target);

    // In this dialect `is` is a safe cast: yield the narrowed receiver pointer
    // when the dynamic type matches, or nil otherwise. This mirrors `as`
    // (vmHostInterfaceAssert), which returns the same receiver alias but raises
    // instead of returning nil on a mismatch. Returning the pointer (rather than
    // a boolean) lets callers compare the result against the original instance
    // and use it as a non-nil / nil truthy value.
    //
    // Materialise the alias BEFORE releasing ifaceVal: receiverCell points into
    // ifaceVal's payload, so freeing the interface first would leave
    // copyInterfaceReceiverAlias reading freed memory (mirrors the ordering in
    // vmHostInterfaceAssert).
    Value result = matches ? copyInterfaceReceiverAlias(receiverCell) : makeNil();
    freeValue(&targetTypeVal);
    freeValue(&ifaceVal);
    return result;
}

static Value vmHostWaitThread(VM* vm) {
    // Expects top of stack: integer thread id
    Value tidVal = pop(vm);
    int result = 0;
    if (VALUE_TYPE(tidVal) == TYPE_THREAD || IS_INTLIKE(tidVal)) {
        int id = (int)AS_INTEGER(tidVal);
        // vmJoinThreadById waits for the job, consumes its status and hands
        // the worker back to the pool (joinThread alone left it parked
        // forever). It joins the root VM's pool, where every thread lives.
        // An id that names no thread is an error, as in the WaitForThread
        // builtin; this returned 0 ("success") for any id. The status the
        // join takes decides the result: it returned 0 for a task whose
        // builtin had failed too (a model tester, 2026-11-30).
        bool joinStatus = true;
        bool joinHaveStatus = false;
        if (vmJoinThreadByIdWithStatus(vm, id, &joinStatus, &joinHaveStatus)) {
            if (joinHaveStatus && !joinStatus) {
                result = 1;
            }
        } else {
            result = -1;
            VM* root = vmThreadPool(vm);
            bool aborted = vm->abort_requested || vm->exit_requested ||
                           (root && (root->abort_requested || root->exit_requested));
            if (!aborted) {
                runtimeError(vm, "WaitForThread received invalid thread id %d.", id);
            }
        }
    }
    freeValue(&tidVal);
    return makeInt(result);
}

// Base-type nodes for INIT_LOCAL_POINTER's builtin pointee types
// (`^integer`), which have no registered type to point at. A pointer keeps
// its base-type node and may outlive the frame, so the node cannot be freed
// with it; instead one node per type name is built on first use and kept,
// rather than a new node on every execution (a routine with a `^integer`
// local leaked one per call).
typedef struct VmBuiltinPointerBase {
    char* name;
    AST* node;
    struct VmBuiltinPointerBase* next;
} VmBuiltinPointerBase;

static VmBuiltinPointerBase* gVmBuiltinPointerBases = NULL;
static pthread_mutex_t gVmBuiltinPointerBasesMutex = PTHREAD_MUTEX_INITIALIZER;

AST* vmBuiltinPointerBaseNode(const char* tn) {
    pthread_mutex_lock(&gVmBuiltinPointerBasesMutex);
    for (VmBuiltinPointerBase* entry = gVmBuiltinPointerBases; entry; entry = entry->next) {
        if (strcmp(entry->name, tn) == 0) {
            pthread_mutex_unlock(&gVmBuiltinPointerBasesMutex);
            return entry->node;
        }
    }
    VmBuiltinPointerBase* entry = (VmBuiltinPointerBase*)calloc(1, sizeof(VmBuiltinPointerBase));
    char* name = strdup(tn);
    if (!entry || !name) {
        free(entry);
        free(name);
        pthread_mutex_unlock(&gVmBuiltinPointerBasesMutex);
        return NULL;
    }
    Token* baseTok = newToken(TOKEN_IDENTIFIER, tn, 0, 0);
    AST* node = newASTNode(AST_VARIABLE, baseTok);
    if      (strcasecmp(tn, "integer") == 0 || strcasecmp(tn, "int") == 0) setTypeAST(node, TYPE_INT32);
    else if (strcasecmp(tn, "real")    == 0 || strcasecmp(tn, "double") == 0) setTypeAST(node, TYPE_DOUBLE);
    else if (strcasecmp(tn, "single")  == 0 || strcasecmp(tn, "float")  == 0) setTypeAST(node, TYPE_FLOAT);
    else if (strcasecmp(tn, "char")    == 0) setTypeAST(node, TYPE_CHAR);
    else if (strcasecmp(tn, "widechar")== 0) setTypeAST(node, TYPE_WIDECHAR);
    else if (strcasecmp(tn, "unicodestring")== 0) setTypeAST(node, TYPE_UNICODE_STRING);
    else if (strcasecmp(tn, "boolean") == 0 || strcasecmp(tn, "bool") == 0) setTypeAST(node, TYPE_BOOLEAN);
    else if (strcasecmp(tn, "byte")    == 0) setTypeAST(node, TYPE_BYTE);
    else if (strcasecmp(tn, "word")    == 0) setTypeAST(node, TYPE_WORD);
    else if (strcasecmp(tn, "longint") == 0) setTypeAST(node, TYPE_INT32);
    else if (strcasecmp(tn, "int64")   == 0) setTypeAST(node, TYPE_INT64);
    else if (strcasecmp(tn, "cardinal")== 0) setTypeAST(node, TYPE_UINT32);
    else setTypeAST(node, TYPE_VOID);
    freeToken(baseTok);
    entry->name = name;
    entry->node = node;
    entry->next = gVmBuiltinPointerBases;
    gVmBuiltinPointerBases = entry;
    pthread_mutex_unlock(&gVmBuiltinPointerBasesMutex);
    return node;
}

// A call must pass exactly as many arguments as the callee has parameters:
// otherwise they land in the wrong slots (the frame window keeps that
// memory-safe, not correct). Reports a runtime error and returns false.
static bool vmCheckCallArity(VM* vm, const Symbol* callee, int passed) {
    if (callee->arity != passed) {
        runtimeError(vm, "VM Error: '%s' takes %d argument(s) but the call passes %d.",
                     callee->name ? callee->name : "<anonymous>", (int)callee->arity, passed);
        return false;
    }
    return true;
}

// Checks one dimension of a local or field array before makeArrayND sees
// it: both bounds must fit an int (a plain cast turned array[1..4294967297]
// into array[1..1]) and the dimension must hold between 1 and INT_MAX
// elements (makeArrayND exits the whole process on an empty one). Reports a
// runtime error and returns false otherwise.
static bool vmCheckArrayDimension(VM* vm, long long lower, long long upper, int* out_lower, int* out_upper) {
    if (lower < INT_MIN || lower > INT_MAX || upper < INT_MIN || upper > INT_MAX) {
        runtimeError(vm, "Runtime Error: Array bounds %lld..%lld are out of range.", lower, upper);
        return false;
    }
    if (upper < lower) {
        runtimeError(vm, "Runtime Error: Array dimension %lld..%lld has no elements.", lower, upper);
        return false;
    }
    if (upper - lower >= INT_MAX) {
        runtimeError(vm, "Runtime Error: Array dimension %lld..%lld is too large.", lower, upper);
        return false;
    }
    *out_lower = (int)lower;
    *out_upper = (int)upper;
    return true;
}

// vsnprintf into a fresh heap buffer sized for the whole result (NULL if
// out of memory). The caller frees it.
static char* vmFormatAlloc(const char* format, ...) __attribute__((format(printf, 1, 2)));
static char* vmFormatAlloc(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    int needed = vsnprintf(NULL, 0, format, ap);
    va_end(ap);
    if (needed < 0) {
        return NULL;
    }
    char* out = (char*)malloc((size_t)needed + 1);
    if (!out) {
        return NULL;
    }
    va_start(ap, format);
    vsnprintf(out, (size_t)needed + 1, format, ap);
    va_end(ap);
    return out;
}

/* One field of Write: `raw_val:width` or `raw_val:width:precision`
 * (precision -1 when absent), as a malloc'd string, NULL when out of memory.
 * FORMAT_VALUE and __pas_format_field (a width or precision that is not a
 * constant) both format through here. */
char* vmFormatWriteField(Value raw_val, int width, int precision) {
    // Sized for the whole field: `1e300:1:2` is over 300
    // characters, and a string may be any length.
    char* buf = NULL;
    /* width -1: no width given at all (WriteStr's plain arguments). A real
     * and a Currency then print as Write prints them alone, which is not
     * their `:0` text; every other value as with width 0. */
    bool no_width = width < 0;
    if (no_width) width = 0;

    if (VALUE_TYPE(raw_val) == TYPE_CURRENCY && frontendIsPascal()) {
        return pscalFormatFpcCurrency((int64_t)raw_val.bits, no_width ? -1 : width, precision);
    }
    if (VALUE_TYPE(raw_val) == TYPE_POINTER && frontendIsPascal() && AS_POINTER(raw_val) &&
        pascalValueIsPChar(&raw_val)) {
        /* p:width of a PChar: its characters, right-aligned. */
        char* text = pascalPCharToCString(NULL, &raw_val);
        if (!text) return NULL;
        size_t len = strlen(text);
        size_t pad = width > 0 && (size_t)width > len ? (size_t)width - len : 0;
        char* out = (char*)malloc(pad + len + 1);
        if (out) {
            memset(out, ' ', pad);
            memcpy(out + pad, text, len + 1);
        }
        free(text);
        return out;
    }
    if (VALUE_TYPE(raw_val) == TYPE_ARRAY && frontendIsPascal()) {
        char* text = pascalCharArrayText(&raw_val);
        if (text) {
            Value chars = makeString(text);
            free(text);
            char* out = vmFormatWriteField(chars, no_width ? -1 : width, precision);
            freeValue(&chars);
            return out;
        }
    }
    if (isRealType(VALUE_TYPE(raw_val))) {
        long double rv = AS_REAL(raw_val);
        int width_int = width;
        if (precision >= 0 && frontendIsPascal()) {
            buf = pscalFormatFpcRealFixedTyped(rv, VALUE_TYPE(raw_val) == TYPE_FLOAT,
                                               width_int, precision);
        } else if (precision >= 0) {
            buf = vmFormatAlloc("%*.*Lf", width_int, precision, rv);
        } else if (frontendIsPascal()) {
            buf = pscalFormatFpcRealScientific(rv, VALUE_TYPE(raw_val) == TYPE_FLOAT,
                                               no_width ? -1 : width_int);
        } else if (frontendIsAether()) {
            /* D33: a width is a minimum and changes no value's
             * form, so a Real with a width alone prints as println
             * prints it, padded: `1.5:8` was `1.500000E+00` (a model
             * tester, 2026-12-02). */
            char repr[64];
            pscalFormatRealRepr((double)rv, repr, sizeof(repr));
            buf = vmFormatAlloc("%*s", width_int, repr);
        } else {
            buf = vmFormatAlloc("%*.*LE", width_int,
                     (int)PASCAL_DEFAULT_FLOAT_PRECISION, rv);
        }
    } else if (frontendIsAether() &&
               (isPascalStringType(VALUE_TYPE(raw_val)) ||
                VALUE_TYPE(raw_val) == TYPE_CHAR ||
                VALUE_TYPE(raw_val) == TYPE_WIDECHAR)) {
        /* D33: an Aether width is a minimum, counted in code points:
         * a Text pads on the left to `width` characters and a longer
         * one prints whole. The byte-wise path printed `"é":3` as
         * `233` (a one-character Text is a wide char, which took the
         * Int branch), `"naïve":7` as six spaces and `?` (a non-ASCII
         * Text is TYPE_UNICODE_STRING, which reached the fallback),
         * and cut a longer Text, inside a character if need be (W5-13;
         * an Aether printing battery, 2026-12-02). */
        char one[5];
        const char *s;
        size_t blen;
        if (VALUE_TYPE(raw_val) == TYPE_CHAR) {
            blen = encodePascalCharUtf8(AS_CHAR(raw_val), one);
            s = one;
        } else if (VALUE_TYPE(raw_val) == TYPE_WIDECHAR) {
            blen = encodeUtf8Codepoint((uint32_t)AS_CHAR(raw_val), one);
            s = one;
        } else {
            s = AS_STRING(raw_val) ? AS_STRING(raw_val) : "";
            blen = strlen(s);
        }
        size_t total = 0;
        for (size_t i = 0; i < blen; i++) {
            if (((unsigned char)s[i] & 0xC0) != 0x80) total++;
        }
        int pad = (width > 0 && (size_t)width > total) ? (int)((size_t)width - total) : 0;
        buf = vmFormatAlloc("%*s%.*s", pad, "", (int)blen, s);
    } else if (VALUE_TYPE(raw_val) == TYPE_CHAR) {
        buf = vmFormatAlloc("%*c", width, AS_CHAR(raw_val));
    } else if (VALUE_TYPE(raw_val) == TYPE_BOOLEAN) {
        /* D33: a Bool with a width is spelled as without one, by
         * gUppercaseBooleans (Pascal sets it): Aether's `b:6`
         * printed "  TRUE" beside `println(b)`'s "true". */
        const char* bool_str = gUppercaseBooleans
            ? (VAL_INT(raw_val) ? "TRUE" : "FALSE")
            : (VAL_INT(raw_val) ? "true" : "false");
        buf = vmFormatAlloc("%*s", width, bool_str);
    } else if (VALUE_TYPE(raw_val) == TYPE_ENUM && pscalEnumValueName(&raw_val)) {
        /* An enumeration value's name, right-justified like any other
         * field (fpc left-justifies this one type; strings and booleans it
         * right-justifies). It printed `?`. */
        buf = vmFormatAlloc("%*s", width, pscalEnumValueName(&raw_val));
    } else if (isPascalStringType(VALUE_TYPE(raw_val)) || VALUE_TYPE(raw_val) == TYPE_WIDECHAR) {
        /* D33, ungated: a TYPE_UNICODE_STRING printed `?`. Its width, and a
         * wide letter's, counts characters, that of a string its bytes. */
        char letter[5];
        const char* text = valueText(&raw_val, letter);
        size_t bytes = strlen(text);
        size_t counted = VALUE_TYPE(raw_val) == TYPE_STRING ? bytes : utf8CodepointCount(text, bytes);
        /* Free Pascal's width is a minimum: a longer string is written
         * whole (ISO Pascal cuts it to the width). */
        if (!frontendIsPascal() && width > 0 && (size_t)width < bytes) bytes = (size_t)width;
        size_t pad = width > 0 && (size_t)width > counted ? (size_t)width - counted : 0;
        buf = vmFormatAlloc("%*s%.*s", (int)pad, "", (int)bytes, text);
    } else if (isIntlikeType(VALUE_TYPE(raw_val))) {
        if (VALUE_TYPE(raw_val) == TYPE_UINT64 || VALUE_TYPE(raw_val) == TYPE_UINT32 ||
            VALUE_TYPE(raw_val) == TYPE_UINT16 || VALUE_TYPE(raw_val) == TYPE_UINT8 ||
            VALUE_TYPE(raw_val) == TYPE_WORD   || VALUE_TYPE(raw_val) == TYPE_BYTE) {
            unsigned long long u = VAL_UINT(raw_val);
            if (VALUE_TYPE(raw_val) == TYPE_BYTE || VALUE_TYPE(raw_val) == TYPE_UINT8)   u &= 0xFFULL;
            if (VALUE_TYPE(raw_val) == TYPE_WORD || VALUE_TYPE(raw_val) == TYPE_UINT16) u &= 0xFFFFULL;
            if (VALUE_TYPE(raw_val) == TYPE_UINT32) u &= 0xFFFFFFFFULL;
            buf = vmFormatAlloc("%*llu", width, u);
        } else {
            long long s = VAL_INT(raw_val);
            if (VALUE_TYPE(raw_val) == TYPE_INT8)  s = (int8_t)s;
            if (VALUE_TYPE(raw_val) == TYPE_INT16) s = (int16_t)s;
            buf = vmFormatAlloc("%*lld", width, s);
        }
    } else {
        buf = vmFormatAlloc("%*s", width, "?");
    }

    return buf;
}


// Largest field width or precision vmHostPrintf accepts. Anything larger is
// reported as an error instead of being silently dropped with its argument.
#define VM_PRINTF_MAX_FIELD 65535

// Reads a run of decimal digits at fmt[*j]; false if the number is above
// VM_PRINTF_MAX_FIELD (the digits are consumed either way).
static bool vmPrintfReadField(const char* fmt, size_t flen, size_t* j, int* out) {
    int value = 0;
    bool fits = true;
    while (*j < flen && isdigit((unsigned char)fmt[*j])) {
        if (fits) {
            value = value * 10 + (fmt[*j] - '0');
            if (value > VM_PRINTF_MAX_FIELD) {
                fits = false;
            }
        }
        (*j)++;
    }
    *out = value;
    return fits;
}

// The argument a '*' in a field takes, as the number it stands for.
static long long vmPrintfStarField(const Value* args, int arg_count, int* arg_index) {
    if (*arg_index >= arg_count) return 0;
    const Value* v = &args[(*arg_index)++];
    return isIntlikeType(VALUE_TYPE(*v)) ? AS_INTEGER(*v) : 0;
}

// The formatter behind printf and fprintf, for every front end: `args` are the
// values after the format, which stay the caller's. Each conversion is re-issued to
// the C library from its parsed parts with an argument of exactly the type
// that conversion expects: an integer is always passed as a 64-bit
// (unsigned) long long under `ll`, after narrowing it to the width the
// user's length modifier asks for (hh: 8 bits, h: 16, l/ll/j/z/t/L: 64, none:
// the operand's own width, 32 or 64); a real is passed as a double, or as a
// long double under `L`. Output goes straight to `out`, so no conversion
// is cut short by a fixed buffer. With `escapes`, a backslash in the format
// is read as in a C literal, for languages whose literals keep it as it is.
// The stream is locked for the whole call, so what several threads print comes
// out call by call. Returns how many characters were written, as C's printf does.
static void vmPrintfUnlock(void* out) {
    funlockfile((FILE*)out);
}

long long vmPrintfTo(VM* vm, FILE* out, const char* fmt, const Value* args, int arg_count, bool escapes) {
    int arg_index = 0;
    long long written = 0;
    size_t flen = fmt ? strlen(fmt) : 0;
    flockfile(out);
    pthread_cleanup_push(vmPrintfUnlock, out);
    for (size_t i = 0; i < flen; ++i) {
        if (escapes && fmt[i] == '\\' && i + 1 < flen) {
            char esc = fmt[++i];
            fputc(esc == 'n' ? '\n' : esc == 'r' ? '\r' : esc == 't' ? '\t' : esc, out);
            written++;
            continue;
        }
        if (fmt[i] != '%' || i + 1 >= flen || (fmt[i + 1] != '%' && arg_index >= arg_count)) {
            fputc(fmt[i], out);
            written++;
            continue;
        }
        if (fmt[i + 1] == '%') {
            fputc('%', out);
            written++;
            i++;
            continue;
        }
        size_t j = i + 1;
        // Flags; a repeated flag means the same as one, so each is
        // kept once.
        char flags[8];
        size_t flag_len = 0;
        const char* flag_chars = "-+ #0'";
        while (j < flen && strchr(flag_chars, fmt[j]) != NULL) {
            if (!memchr(flags, fmt[j], flag_len)) {
                flags[flag_len++] = fmt[j];
            }
            j++;
        }
        bool fields_fit = true;
        int width = -1;
        if (j < flen && fmt[j] == '*') {
            j++;
            long long given = vmPrintfStarField(args, arg_count, &arg_index);
            if (given < 0) {   // C: a negative width is the '-' flag and its size
                if (!memchr(flags, '-', flag_len)) flags[flag_len++] = '-';
                given = given < -VM_PRINTF_MAX_FIELD ? VM_PRINTF_MAX_FIELD + 1LL : -given;
            }
            fields_fit = given <= VM_PRINTF_MAX_FIELD;
            width = fields_fit ? (int)given : 0;
        } else if (j < flen && isdigit((unsigned char)fmt[j])) {
            fields_fit = vmPrintfReadField(fmt, flen, &j, &width);
        }
        int precision = -1;
        if (j < flen && fmt[j] == '.') {
            j++;
            if (j < flen && fmt[j] == '*') {
                j++;
                long long given = vmPrintfStarField(args, arg_count, &arg_index);
                if (given > VM_PRINTF_MAX_FIELD) fields_fit = false;
                else precision = given < 0 ? -1 : (int)given;   // C: a negative one is as if left out
            } else if (!vmPrintfReadField(fmt, flen, &j, &precision)) {
                fields_fit = false;
            }
        }
        const char* length_mods = "hlLjzt";
        size_t mod_start = j;
        bool mods_all_h = true;
        bool mod_long_double = false;
        while (j < flen && strchr(length_mods, fmt[j]) != NULL) {
            if (fmt[j] != 'h') mods_all_h = false;
            if (fmt[j] == 'L') mod_long_double = true;
            j++;
        }
        size_t mod_len = j - mod_start;
        char spec = (j < flen) ? fmt[j] : '\0';

        if (!fields_fit) {
            size_t spec_len = (j < flen ? j + 1 : flen) - i;
            runtimeError(vm, "Runtime Error: printf field width or precision above %d in '%.*s%s'.",
                         VM_PRINTF_MAX_FIELD, (int)(spec_len > 40 ? 40 : spec_len), fmt + i,
                         spec_len > 40 ? "..." : "");
            break;
        }
        // The value to print; a '*' may have taken the last one.
        const Value none = makeInt(0);
        const Value* v = arg_index < arg_count ? &args[arg_index++] : &none;
        VarType type = VALUE_TYPE(*v);

        // '%' + flags + width + '.' + precision + "ll" + spec + NUL
        char conv[40];
        size_t pos = 0;
        conv[pos++] = '%';
        memcpy(conv + pos, flags, flag_len);
        pos += flag_len;
        if (width >= 0) {
            pos += (size_t)snprintf(conv + pos, sizeof(conv) - pos, "%d", width);
        }
        if (precision >= 0 && spec != 'c' && spec != 'p') {
            pos += (size_t)snprintf(conv + pos, sizeof(conv) - pos, ".%d", precision);
        }

        int put = 0;
        switch (spec) {
            case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
                long long n = isIntlikeType(type) ? AS_INTEGER(*v) : 0;
                int bits;
                if (mod_len == 0) {
                    bits = (type == TYPE_INT64 || type == TYPE_UINT64) ? 64 : 32;
                } else if (mods_all_h) {
                    bits = (mod_len >= 2) ? 8 : 16;
                } else {
                    bits = 64;
                }
                conv[pos++] = 'l';
                conv[pos++] = 'l';
                conv[pos++] = spec;
                conv[pos] = '\0';
                if (spec == 'd' || spec == 'i') {
                    if (bits == 8) n = (signed char)n;
                    else if (bits == 16) n = (short)n;
                    else if (bits == 32) n = (int32_t)n;
                    put = fprintf(out, conv, n);
                } else {
                    unsigned long long u = (unsigned long long)n;
                    if (bits == 8) u &= 0xFFULL;
                    else if (bits == 16) u &= 0xFFFFULL;
                    else if (bits == 32) u &= 0xFFFFFFFFULL;
                    put = fprintf(out, conv, u);
                }
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                long double rv = isRealType(type) ? AS_REAL(*v) : isIntlikeType(type) ? asLd(*v) : 0.0L;
                if (mod_long_double) {
                    conv[pos++] = 'L';
                    conv[pos++] = spec;
                    conv[pos] = '\0';
                    put = fprintf(out, conv, rv);
                } else {
                    conv[pos++] = spec;
                    conv[pos] = '\0';
                    put = fprintf(out, conv, (double)rv);
                }
                break;
            }
            case 'c': {
                if (type == TYPE_WIDECHAR || isPascalStringType(type)) {   // "x", or a letter of several bytes
                    char letter[5];
                    conv[pos++] = 's';
                    conv[pos] = '\0';
                    put = fprintf(out, conv, valueText(v, letter));
                    break;
                }
                char ch = (type == TYPE_CHAR) ? (char)AS_CHAR(*v) : isIntlikeType(type) ? (char)AS_INTEGER(*v) : 0;
                conv[pos++] = 'c';
                conv[pos] = '\0';
                put = fprintf(out, conv, (int)(unsigned char)ch);
                break;
            }
            case 's': {
                char char_text[5] = {0};
                char* from_pointer = NULL;
                const char* sv = "";
                if (isPascalStringType(type) && AS_STRING(*v)) {
                    sv = AS_STRING(*v);
                } else if (type == TYPE_CHAR) {
                    char_text[0] = (char)AS_CHAR(*v);
                    sv = char_text;
                } else if (type == TYPE_WIDECHAR) {
                    encodeUtf8Codepoint((uint32_t)AS_CHAR(*v), char_text);
                    sv = char_text;
                } else if ((type == TYPE_POINTER || type == TYPE_ARRAY) && pascalValueIsPChar(v)) {
                    // A char* or an array of char: the text up to its zero.
                    from_pointer = pascalPCharToCString(vm, v);
                    if (from_pointer) sv = from_pointer;
                }
                conv[pos++] = 's';
                conv[pos] = '\0';
                put = fprintf(out, conv, sv);
                free(from_pointer);
                break;
            }
            case 'p': {
                const void* address = type == TYPE_POINTER ? (const void*)AS_POINTER(*v)
                                    : isIntlikeType(type) ? (const void*)(uintptr_t)AS_INTEGER(*v) : NULL;
                conv[pos++] = 'p';
                conv[pos] = '\0';
                put = fprintf(out, conv, address);
                break;
            }
            default:
                printValueToStream(*v, out);
                break;
        }
        if (put > 0) written += put;
        i = j;
    }
    pthread_cleanup_pop(1);
    return written;
}

// printf for the CLike, Pascal and Rea front ends.
static Value vmHostPrintf(VM* vm) {
    Value countVal = pop(vm);
    int arg_count = 0;
    if (IS_INTLIKE(countVal)) arg_count = (int)AS_INTEGER(countVal);
    freeValue(&countVal);
    if (arg_count <= 0) return makeInt(0);

    Value* args = (Value*)malloc(sizeof(Value) * arg_count);
    if (!args) return makeInt(0);
    for (int i = 0; i < arg_count; ++i) {
        args[arg_count - 1 - i] = pop(vm);
    }

    FILE* out = pscalRuntimeVmOutput();

    // A format that is a char* or an array of char is read up to its zero.
    char* from_pointer = NULL;
    const char* fmt = "";
    if (isPascalStringType(VALUE_TYPE(args[0])) && AS_STRING(args[0])) {
        fmt = AS_STRING(args[0]);
    } else if ((VALUE_TYPE(args[0]) == TYPE_POINTER || VALUE_TYPE(args[0]) == TYPE_ARRAY) &&
               pascalValueIsPChar(&args[0]) && (from_pointer = pascalPCharToCString(vm, &args[0])) != NULL) {
        fmt = from_pointer;
    }
    long long written = vmPrintfTo(vm, out, fmt, args + 1, arg_count - 1, false);
    free(from_pointer);
    for (int k = 0; k < arg_count; ++k) {
        freeValue(&args[k]);
    }
    free(args);
    /* CLike's printf. Each call was flushed, to a pipe or a file too: a write per call where
     * C's stdout keeps a buffer. A terminal still sees each one at once. */
    if (vmStdoutFlushEachWrite()) {
        fflush(out);
    }
    return makeInt(written);
}

static Value vmHostShellLastStatusHost(VM* vm) {
    return vmHostShellLastStatus(vm);
}

static Value vmHostShellLoopCheckConditionHost(VM* vm) {
    return vmHostShellLoopCheckCondition(vm);
}

static Value vmHostShellLoopCheckBodyHost(VM* vm) {
    return vmHostShellLoopCheckBody(vm);
}

static Value vmHostShellLoopExecuteBodyHost(VM* vm) {
    return vmHostShellLoopExecuteBody(vm);
}

static Value vmHostShellLoopAdvanceHost(VM* vm) {
    return vmHostShellLoopAdvance(vm);
}

static Value vmHostShellPollJobsHost(VM* vm) {
    return vmHostShellPollJobs(vm);
}

static Value vmHostShellLoopIsReadyHost(VM* vm) {
    return vmHostShellLoopIsReady(vm);
}

static Value vmHostShellScopeIsReadyHost(VM* vm) {
    return vmHostShellScopeIsReady(vm);
}

static void vmReleaseExecutionResources(VM* vm) {
    if (!vm) return;

    if (vm->stack) {
        vmCloseCaptures(vm, vm->stack);
    }
    for (Value* slot = vm->stack; slot < vm->stackTop; ++slot) {
        freeValue(slot);
    }
    resetStack(vm);

    for (int i = 0; i < vm->frameCount; ++i) {
        CallFrame* frame = &vm->frames[i];
        if (frame->closureEnv) {
            releaseClosureEnv(frame->closureEnv);
            frame->closureEnv = NULL;
        } else if (frame->owns_upvalues && frame->upvalues) {
            free(frame->upvalues);
        }
        frame->upvalues = NULL;
        frame->owns_upvalues = false;
        frame->return_address = NULL;
        frame->slots = NULL;
        frame->function_symbol = NULL;
        frame->slotCount = 0;
        frame->locals_count = 0;
        frame->upvalue_count = 0;
        frame->discard_result_on_return = false;
        frame->vtable = NULL;
    }
    vm->frameCount = 0;
}

// --- Host Function Registration ---
bool registerHostFunction(VM* vm, HostFunctionID id, HostFn fn) {
    if (!vm) return false;
    if (id >= HOST_FN_COUNT || id < 0) {
        fprintf(stderr, "VM Error: HostFunctionID %d out of bounds during registration.\n", id);
        return false;
    }
    vm->host_functions[id] = fn;
    return true;
}

// Frees a joined slot's worker VM, detaching it under stateMutex first:
// vmThreadRequestStop on another thread may be about to write into it.
static void vmThreadFreeOwnedVm(Thread* thread) {
    VM* owned = NULL;
    if (thread->stateSyncInitialized) {
        pthread_mutex_lock(&thread->stateMutex);
    }
    if (thread->ownsVm) {
        owned = thread->vm;
    }
    thread->vm = NULL;
    thread->ownsVm = false;
    if (thread->stateSyncInitialized) {
        pthread_mutex_unlock(&thread->stateMutex);
    }
    vmDelete(owned);
}

// --- VM Initialization and Cleanup ---

// A shell function and an eval reset a VM on every call. If it has had no worker
// and no job, there is nothing to stop and its slots and queue are as new.
static bool vmThreadPoolIsUntouched(VM* vm) {
    if (vm->threadCount > 1 || vm->workerCount > 0 || !vm->jobQueue) {
        return false;
    }
    pthread_mutex_lock(&vm->jobQueue->mutex);
    bool untouched = vm->jobQueue->pending == 0 && !vm->jobQueue->shuttingDown;
    pthread_mutex_unlock(&vm->jobQueue->mutex);
    return untouched;
}

void vmResetExecutionState(VM* vm) {
    if (!vm) return;

    // Its threads end before anything they may still look at goes.
    const bool untouched = vmThreadPoolIsUntouched(vm);
    if (!untouched) {
        (void)vmStopWorkers(vm, -1);
    }
    vmReleaseExecutionResources(vm);

    vm->chunk = NULL;
    vm->ip = NULL;
    vm->lastInstruction = NULL;
    vm->vmGlobalSymbols = NULL;
    vm->vmConstGlobalSymbols = NULL;
    vm->procedureTable = NULL;
    if (vm->procedureByAddress) {
        free(vm->procedureByAddress);
        vm->procedureByAddress = NULL;
    }
    vm->procedureByAddressSize = 0;
    vmFreeUserProcSiteCache(vm);

    vm->exit_requested = false;
    vm->abort_requested = false;
    vm->runtime_error_raised = false;
    vm->suspend_unwind_requested = false;
    vm->pascal_addr_one_past = false;
    vm->pas_unwind_after_builtin = false;
    vm->pas_unwound = false;
    vm->pas_output_closed = false;
    vm->pas_input_closed = false;
    vm->pas_strict_string_index = false;
    vm->current_builtin_name = NULL;
    vm->trace_executed = 0;
    freeValue(&vm->threadMyself);
    vm->threadMyself = makeNil();
    vmPasExcReset(vm);
    vm->pas_try_depth = 0;
    vm->exit_code_count = 0;
    vm->has_exit_code = false;
    atomic_store(&vm->ended_by_call, 0);
    atomic_store(&vm->uses_screen, 0);
    vm->run_lock_depth = 0;

    if (!untouched) {
        for (size_t i = 1; i < vm->threadsCommittedCount; ++i) {
            Thread* thread = &vm->threads[i];
            vmThreadFreeOwnedVm(thread);
            vmThreadDestroySlot(thread);
            memset(thread, 0, sizeof(*thread));
            vmThreadInitSlot(thread);
        }
        if (vm->jobQueue) {
            vmThreadJobQueueDestroy(vm->jobQueue);
        }
        vm->jobQueue = vmThreadJobQueueCreate();
        vm->workerCount = 0;
        vm->availableWorkers = 0;
        atomic_store(&vm->shuttingDownWorkers, false);
    }
    vm->threadCount = 1;
    vm->threadOwner = vm;
    atomic_store(&vm->threads[0].active, false);
    vm->threads[0].vm = NULL;
    vm->threads[0].vm = vm;

    // Reset mutex registry state so a reused VM behaves like a fresh instance.
    if (vm->mutexOwner == vm) {
        pthread_mutex_lock(&vm->mutexRegistryLock);
        vmDestroyMutexSlots(vm);
        vm->mutexCount = 0;
        pthread_mutex_unlock(&vm->mutexRegistryLock);
        vm->heldMutexCount = 0;
    } else {
        vm->mutexCount = 0;
    }
    vm->mutexOwner = vm;
}

void initVM(VM* vm) { // As in all.txt, with frameCount
    if (!vm) return;
    // Every field starts zero, wherever the caller has the VM: fields this
    // function never names (pascal_overflow_checks, pascal_addr_one_past)
    // kept what was there before, and thread VMs copied it.
    memset(vm, 0, sizeof(*vm));
    vmResetStdoutFlushMode();
    // VM 2.0 Phase 4a (Docs/pscal_vm2_plan.md §5.10.1): one-time check that
    // this process's heap pointers fit the 46-bit payload budget the
    // upcoming NaN-boxed Value representation reserves. Idempotent and
    // cheap (one malloc+free); run first so a violated assumption aborts
    // before any other VM state is built, not partway through.
    pscalObjRunPointerWidthCanary();

    atomic_store(&vm->ended_by_interrupt, false);
    vm->stack = NULL;
    vm->stackTop = NULL;
    vm->stackMappedBytes = 0;
    vm->stackReservedValues = 0;
    vm->stackCommittedValues = 0;
    if (!vmAllocStackStorage(vm)) {
        fprintf(stderr, "Fatal VM Error: Could not reserve the operand stack "
                         "(%zu Values).\n", pscalVmStackCeilingValues());
        EXIT_FAILURE_HANDLER();
    }

    vm->openCaptures = NULL;
    vm->openCaptureCount = 0;
    vm->openCaptureCapacity = 0;
    vm->openCaptureHigh = NULL;
    vm->boxedLocals = NULL;
    vm->boxedLocalCount = 0;
    vm->boxedLocalCapacity = 0;
    pthread_mutex_init(&vm->foreignCaptureLock, NULL);
    vm->foreignCaptures = NULL;
    vm->foreignCaptureCount = 0;
    vm->foreignCaptureCapacity = 0;
    atomic_init(&vm->foreignCapturePending, false);
    vm->spawnerVm = NULL;

    vm->frames = NULL;
    vm->frameCapacity = 0;
    vm->frameCount = 0; // <--- INITIALIZE frameCount (before vmGrowFrames() reads it below)
    if (!vmGrowFrames(vm)) {
        fprintf(stderr, "Fatal VM Error: Could not allocate the call-frame array.\n");
        EXIT_FAILURE_HANDLER();
    }

    vm->chunk = NULL;
    vm->ip = NULL;
    vm->lastInstruction = NULL;
    vm->vmGlobalSymbols = NULL;              // Will be set by interpretBytecode
    vm->vmConstGlobalSymbols = NULL;
    vm->procedureTable = NULL;
    vm->procedureByAddress = NULL;
    vm->procedureByAddressSize = 0;
    vm->userProcBySite = NULL;
    vm->userProcBySiteSize = 0;
    vm->userProcBySiteChunk = NULL;

    vm->exit_requested = false;
    vm->abort_requested = false;
    vm->runtime_error_raised = false;
    vm->suspend_unwind_requested = false;
    vm->current_builtin_name = NULL;
    vm->threadMyself = makeNil();
    for (int k = 0; k < 3; k++) vm->pasExc[k] = makeNil();
    vmPasExcReset(vm);
    vm->pas_try_depth = 0;
    vm->pas_try_stack = NULL;
    vm->pas_try_capacity = 0;

    vm->runner = pthread_self();
    vm->threadCount = 1; // main thread occupies index 0
    vm->threadOwner = vm;
    vm->threads = NULL;
    vm->threadsMappedBytes = 0;
    vm->threadsReservedCount = 0;
    vm->threadsCommittedCount = 0;
    if (!vmAllocThreadStorage(vm)) {
        fprintf(stderr, "Fatal VM Error: Could not reserve the thread pool "
                         "(%zu slots).\n", pscalVmThreadsCeiling());
        EXIT_FAILURE_HANDLER();
    }
    vm->threads[0].vm = vm;
    pthread_mutex_init(&vm->runLock, NULL);
    pthread_mutex_init(&vm->threadRegistryLock, NULL);
    vm->jobQueue = vmThreadJobQueueCreate();
    vm->workerCount = 0;
    vm->availableWorkers = 0;
    atomic_store(&vm->shuttingDownWorkers, false);

    vm->mutexCount = 0;
    pthread_mutex_init(&vm->mutexRegistryLock, NULL);
    vm->mutexOwner = vm;
    vm->mutexes = NULL;
    vm->mutexesMappedBytes = 0;
    vm->mutexesReservedCount = 0;
    vm->mutexesCommittedCount = 0;
    if (!vmAllocMutexStorage(vm)) {
        fprintf(stderr, "Fatal VM Error: Could not reserve the mutex pool "
                         "(%zu slots).\n", pscalVmMutexesCeiling());
        EXIT_FAILURE_HANDLER();
    }

    vm->owningThread = NULL;
    vm->threadId = 0;
    vm->frontendContext = NULL;
    vm->zeroBasedIndexing = frontendIsZeroBasedStrings();
    vm->heldMutexCount = 0;
    vm->liveCounted = false; // vmProcRegister below counts it

    for (int i = 0; i < MAX_HOST_FUNCTIONS; i++) {
        vm->host_functions[i] = NULL;
    }
    if (!registerHostFunction(vm, HOST_FN_QUIT_REQUESTED, vmHostQuitRequested)) { // from all.txt
        fprintf(stderr, "Fatal VM Error: Could not register HOST_FN_QUIT_REQUESTED.\n");
        EXIT_FAILURE_HANDLER();
    }
    registerHostFunction(vm, HOST_FN_CREATE_THREAD_ADDR, vmHostCreateThreadAddr);
    registerHostFunction(vm, HOST_FN_WAIT_THREAD, vmHostWaitThread);
    registerHostFunction(vm, HOST_FN_PRINTF, vmHostPrintf);
    registerHostFunction(vm, HOST_FN_SHELL_LAST_STATUS, vmHostShellLastStatusHost);
    registerHostFunction(vm, HOST_FN_SHELL_LOOP_CHECK_CONDITION, vmHostShellLoopCheckConditionHost);
    registerHostFunction(vm, HOST_FN_SHELL_LOOP_CHECK_BODY, vmHostShellLoopCheckBodyHost);
    registerHostFunction(vm, HOST_FN_SHELL_LOOP_EXEC_BODY, vmHostShellLoopExecuteBodyHost);
    registerHostFunction(vm, HOST_FN_SHELL_LOOP_ADVANCE, vmHostShellLoopAdvanceHost);
    registerHostFunction(vm, HOST_FN_SHELL_POLL_JOBS, vmHostShellPollJobsHost);
    registerHostFunction(vm, HOST_FN_SHELL_LOOP_IS_READY, vmHostShellLoopIsReadyHost);
    registerHostFunction(vm, HOST_FN_SHELL_SCOPE_IS_READY, vmHostShellScopeIsReadyHost);
    registerHostFunction(vm, HOST_FN_CREATE_CLOSURE, vmHostCreateClosure);
    registerHostFunction(vm, HOST_FN_BOX_LOCAL, vmHostBoxLocal);
    registerHostFunction(vm, HOST_FN_BOX_INTERFACE, vmHostBoxInterface);
    registerHostFunction(vm, HOST_FN_INTERFACE_LOOKUP, vmHostInterfaceLookup);
    registerHostFunction(vm, HOST_FN_INTERFACE_IS, vmHostInterfaceIs);
    registerHostFunction(vm, HOST_FN_INTERFACE_ASSERT, vmHostInterfaceAssert);

    // Default: tracing disabled
    vm->trace_head_instructions = 0;
    vm->trace_executed = 0;
    vm->stepper = NULL;
    vm->step_limit = 0;
    vm->steps_run = 0;
    vm->opt_disabled = gPscalOptDisabled;
    memset(vm->incdec_cache_id, 0, sizeof(vm->incdec_cache_id));
    memset(&vm->borrowed_cell_address, 0, sizeof(vm->borrowed_cell_address));

    vmProcRegister(vm);
}

VM* vmNew(void) {
    VM* vm = (VM*)calloc(1, sizeof(VM));
    if (!vm) {
        fprintf(stderr, "Out of memory while creating VM.\n");
        return NULL;
    }
    initVM(vm);
    return vm;
}

void vmDelete(VM* vm) {
    if (vm) {
        freeVM(vm);
        free(vm);
    }
}

static const char vmNoRun = 0;
static _Atomic(uintptr_t) vmRunEndFns[8];

const void* vmRunKey(const VM* vm) {
    if (!vm || frontendIsShell()) {
        return &vmNoRun;
    }
    return vm->threadOwner ? vm->threadOwner : vm;
}

void vmAtRunEnd(void (*fn)(const void* run)) {
    for (size_t i = 0; i < sizeof(vmRunEndFns) / sizeof(vmRunEndFns[0]); i++) {
        uintptr_t held = 0;
        if (atomic_compare_exchange_strong(&vmRunEndFns[i], &held, (uintptr_t)fn) || held == (uintptr_t)fn) {
            return;
        }
    }
}

static void vmRunEnded(const VM* root) {
    for (size_t i = 0; i < sizeof(vmRunEndFns) / sizeof(vmRunEndFns[0]); i++) {
        uintptr_t fn = atomic_load(&vmRunEndFns[i]);
        if (fn) {
            ((void (*)(const void*))fn)(root);
        }
    }
}

#ifdef SUPPRESS_EXIT
// Asks the run's workers to stop and waits until they are gone, however they end. False when one is still
// there after two seconds, in a call that takes long.
static bool vmWorkersGone(VM* root) {
    atomic_store(&root->shuttingDownWorkers, true);
    useconds_t pause_us = 50;
    for (long waited_us = 0;; waited_us += pause_us) {
        bool left = false;
        for (size_t i = 1; i < __atomic_load_n(&root->threadsCommittedCount, __ATOMIC_ACQUIRE); i++) {
            Thread* thread = &root->threads[i];
            if (!atomic_load(&thread->needsJoin)) {
                left = left || atomic_load(&thread->inPool);  // another one is about to start it
            } else if (!atomic_load(&thread->gone)) {
                left = true;
                if (!atomic_load(&thread->killRequested)) {
                    vmThreadRequestStop(thread, true);
                }
            } else {
                pthread_join(thread->handle, NULL);
                atomic_store(&thread->needsJoin, false);
                atomic_store(&thread->inPool, false);
            }
        }
        if (!left || waited_us > 2000000) {
            return !left;
        }
        usleep(pause_us);
        if (pause_us < 10000) {
            pause_us *= 2;
        }
    }
}

bool vmRunAbandoned(VM* before) {
    VM* vm = pscalRunOnVm(before);
    if (!vm || vm == before) {
        return true;
    }
    VM* root = vmThreadPool(vm);
    pscalRuntimeVmFlushOutput();
    // A task of the program that is in a request or a query sees this and ends it.
    atomic_store(&root->abort_requested, true);
    const bool gone = vmWorkersGone(root);
    if (gone) {
        pscalRuntimeVmFlushOutput();  // what its threads printed since
    }
    vmRunEnded(root);
    return gone;
}
#endif

bool vmCallInterrupted(VM* vm) {
    if (vprocCurrentDyingSignal() != 0) {
        return true;
    }
    if (vmIsRootExecutor(vm)) {
        return vmConsumeInterruptRequest(vm);
    }
    if (!VM_FLAG(vm, abort_requested) && !VM_FLAG(vm->threadOwner, abort_requested) && !vmThreadStopRequested(vm)) {
        return false;
    }
    (void)vmStopHere(vm);
    return true;
}

void freeVM(VM* vm) {
    if (!vm) return;
    const void* run = vm->owningThread ? NULL : vm->procedureTable;  // a worker's table is its root's
    pscalStepDetach(vm);
    pscalRuntimeVmFlushOutput();
    if (!vmThreadPoolIsUntouched(vm)) {
        (void)vmStopWorkers(vm, -1);  // before anything they may still look at goes
    }
    vmProcUnregister(vm);
    vmReleaseExecutionResources(vm);
    freeValue(&vm->threadMyself);
    vm->threadMyself = makeNil();
    for (int k = 0; k < 3; k++) { freeValue(&vm->pasExc[k]); vm->pasExc[k] = makeNil(); }
    vm->pas_try_depth = 0;
    free(vm->pas_try_stack);
    vm->pas_try_stack = NULL;
    free(vm->exit_code);
    vm->exit_code = NULL;
    vm->exit_code_count = vm->exit_code_capacity = 0;
    vm->pas_try_capacity = 0;
    // The VM holds references to global symbol tables that are owned and
    // managed by the caller (e.g. vm_main.c). Freeing them here would lead to
    // double-free errors when the caller performs its own cleanup. Simply
    // clear the pointer to signal that the VM no longer uses it.
    if (vm->vmGlobalSymbols) {
        vm->vmGlobalSymbols = NULL;
    }
    if (vm->vmConstGlobalSymbols) {
        vm->vmConstGlobalSymbols = NULL;
    }

    if (vm->procedureByAddress) {
        free(vm->procedureByAddress);
        vm->procedureByAddress = NULL;
    }
    vm->procedureByAddressSize = 0;
    vmFreeUserProcSiteCache(vm);

    for (size_t i = 1; i < vm->threadsCommittedCount; i++) {
        vmThreadFreeOwnedVm(&vm->threads[i]);
    }
    if (vm->jobQueue) {
        vmThreadJobQueueDestroy(vm->jobQueue);
        vm->jobQueue = NULL;
    }
    if (!vm->owningThread) {
        vmRunEnded(vm);
    }
    pthread_mutex_destroy(&vm->threadRegistryLock);
    pthread_mutex_destroy(&vm->runLock);

    vm->frontendContext = NULL;

    if (vm->mutexOwner == vm) {
        vmDestroyMutexSlots(vm);
    }
    // vmFreeThreadStorage below already vmThreadDestroySlot's every
    // committed slot before unmapping -- no separate loop needed here
    // (VM 2.0 Phase 5a checkpoint 5a-ii).
    pthread_mutex_destroy(&vm->mutexRegistryLock);
    vmFreeRuntimeVTablesOfRun(run);
    vmCleanupGlobalCachesIfIdle();
    // No explicit freeing of vm->host_functions array itself as it's part of
    // the VM struct. If HostFn entries allocated memory, that would require
    // additional handling.

    // vmReleaseExecutionResources() (called above) already freed every Value
    // still on the stack and every frame's upvalues/closureEnv; only the
    // underlying storage itself (the mmap reservation and the frames[]
    // heap array) remains to be released now that the VM is being torn down.
    vmFreeStackStorage(vm);
    free(vm->openCaptures);
    vm->openCaptures = NULL;
    vm->openCaptureCapacity = 0;
    free(vm->boxedLocals);
    vm->boxedLocals = NULL;
    vm->boxedLocalCapacity = 0;
    // Workers are joined by now; whatever they posted after this VM's last
    // close points at storage that is gone.
    for (int i = 0; i < vm->foreignCaptureCount; ++i) {
        releaseClosureEnv(vm->foreignCaptures[i]);
    }
    free(vm->foreignCaptures);
    vm->foreignCaptures = NULL;
    vm->foreignCaptureCount = 0;
    vm->foreignCaptureCapacity = 0;
    pthread_mutex_destroy(&vm->foreignCaptureLock);
    if (vm->frames) {
        free(vm->frames);
        vm->frames = NULL;
    }
    vm->frameCapacity = 0;
    // VM 2.0 Phase 5a checkpoint 5a-ii: threads[]/mutexes[] are now mmap
    // reservations too, same lifecycle as the stack above.
    vmFreeThreadStorage(vm);
    vmFreeMutexStorage(vm);
}

// Binds a called routine's upvalues into frame->upvalues (already allocated
// by the caller, which also found parent_frame, the enclosing routine's
// frame): each is a slot of parent_frame (isLocal) or one of parent_frame's
// own upvalues. The descriptors come from the PROC section of a .bc file or
// cache entry. The verifier bounds them by the enclosing routine's arity,
// locals and upvalue count, but a routine with no enclosing routine binds to
// its caller, whatever that is, so the index is checked against the frame
// actually found: its declared slots, and never past the new frame's
// arguments. (The program's own frame has no routine and no declared size;
// everything below the new frame belongs to it or to frames above it.) On
// failure this reports a runtime error and frees frame->upvalues; the caller
// pops the frame.
static bool vmBindCallUpvalues(VM* vm, CallFrame* frame, const CallFrame* parent_frame,
                               const Symbol* proc_symbol) {
    const char* name = proc_symbol->name ? proc_symbol->name : "<anonymous>";
    if (!frame->upvalues) {
        frame->owns_upvalues = false;
        runtimeError(vm, "VM Error: Out of memory binding the upvalues of '%s'.", name);
        return false;
    }
    ptrdiff_t below_frame = frame->slots - parent_frame->slots;
    size_t parent_slots = below_frame > 0 ? (size_t)below_frame : 0;
    if (parent_frame->function_symbol && parent_frame->slotCount < parent_slots) {
        parent_slots = parent_frame->slotCount;
    }
    for (int i = 0; i < proc_symbol->upvalue_count; i++) {
        uint16_t index = proc_symbol->upvalues[i].index;
        if (proc_symbol->upvalues[i].isLocal) {
            if (index < parent_slots) {
                Value* slot = parent_frame->slots + index;
                // A boxed local (is_ref): bind the cell its slot points at.
                if (proc_symbol->upvalues[i].is_ref && VALUE_TYPE(*slot) == TYPE_POINTER && AS_POINTER(*slot)) {
                    slot = (Value*)AS_POINTER(*slot);
                }
                frame->upvalues[i] = slot;
                continue;
            }
        } else if (parent_frame->upvalues && index < parent_frame->upvalue_count) {
            frame->upvalues[i] = parent_frame->upvalues[index];
            continue;
        }
        runtimeError(vm, "VM Error: Upvalue %d of '%s' refers to %s %u, outside its enclosing frame.",
                     i, pscalPlainName(name), proc_symbol->upvalues[i].isLocal ? "slot" : "upvalue", index);
        if (frame->owns_upvalues) {
            free(frame->upvalues);
        }
        frame->upvalues = NULL;
        frame->owns_upvalues = false;
        return false;
    }
    return true;
}

#define VM_LEXICAL_PATH_MAX 64

// Binds into out[] the upvalues of `proc` through `from`, a frame of a
// routine nested (at any depth) in proc's enclosing routine E: the routine
// itself, a sibling, a routine nested in one, or a closure of any of these,
// whose own enclosing routine may have returned. A descriptor of `proc`
// names a slot or upvalue of E; the routines from `from`'s up to E's child
// capture it one level at a time (the compiler makes every caller of a
// nested routine capture what that routine does), so it is matched down
// that chain to one of from's upvalues. False when the chain lacks one,
// which bytecode from an older compiler can.
static bool vmBindUpvaluesThrough(Value** out, const CallFrame* from, const Symbol* proc) {
    const Symbol* path[VM_LEXICAL_PATH_MAX];
    int depth = 0;
    const Symbol* s = from->function_symbol;
    for (; s && s != proc->enclosing; s = s->enclosing) {
        if (depth == VM_LEXICAL_PATH_MAX) {
            return false;
        }
        path[depth++] = s;
    }
    if (!s || depth == 0 || !from->upvalues) {
        return false;
    }
    for (int i = 0; i < proc->upvalue_count; i++) {
        bool isLocal = proc->upvalues[i].isLocal;
        int index = proc->upvalues[i].index;
        for (int level = depth - 1; level >= 0; --level) {
            const Symbol* p = path[level];
            // A routine calling itself, or a sibling capturing the same
            // variables first, lines up position for position.
            int at = -1;
            if (i < p->upvalue_count && p->upvalues[i].isLocal == isLocal &&
                p->upvalues[i].index == index) {
                at = i;
            }
            for (int j = 0; at < 0 && j < p->upvalue_count; j++) {
                if (p->upvalues[j].isLocal == isLocal && p->upvalues[j].index == index) {
                    at = j;
                }
            }
            if (at < 0) {
                return false;
            }
            isLocal = false;
            index = at;
        }
        if (index >= from->upvalue_count) {
            return false;
        }
        out[i] = from->upvalues[index];
    }
    return true;
}

// Binds the upvalues of `proc`, called without a closure env, into the new
// top frame. From its enclosing routine (or, for a routine without one, any
// caller), they are that frame's slots and upvalues; from deeper inside the
// enclosing routine, they come through the caller's upvalues
// (vmBindUpvaluesThrough), which reach the instance of the enclosing routine
// the caller belongs to even when that frame is gone or another instance of
// it runs above. Only when that fails does the nearest frame of the
// enclosing routine on the stack stand in. On failure this reports a
// runtime error and frees frame->upvalues; the caller pops the frame.
static bool vmBindNestedCallUpvalues(VM* vm, CallFrame* frame, const Symbol* proc_symbol) {
    frame->upvalues = malloc(sizeof(Value*) * proc_symbol->upvalue_count);
    frame->owns_upvalues = true;
    CallFrame* caller = vm->frameCount >= 2 ? &vm->frames[vm->frameCount - 2] : NULL;
    CallFrame* parent_frame = NULL;
    if (!proc_symbol->enclosing || (caller && caller->function_symbol == proc_symbol->enclosing)) {
        parent_frame = caller;
    } else {
        if (caller && frame->upvalues && vmBindUpvaluesThrough(frame->upvalues, caller, proc_symbol)) {
            return true;
        }
        for (int fi = vm->frameCount - 2; fi >= 0; fi--) {
            if (vm->frames[fi].function_symbol == proc_symbol->enclosing) {
                parent_frame = &vm->frames[fi];
                break;
            }
        }
    }
    if (!parent_frame) {
        free(frame->upvalues);
        frame->upvalues = NULL;
        frame->owns_upvalues = false;
        runtimeError(vm, "VM Error: Enclosing frame not found for '%s'.",
                     pscalPlainName(proc_symbol->name ? proc_symbol->name : "<anonymous>"));
        return false;
    }
    return vmBindCallUpvalues(vm, frame, parent_frame, proc_symbol);
}

// Unwind the current call frame. If there are no more frames, the VM should halt.
// The 'halted' flag is set to true when the VM has returned from the top-level frame.
static InterpretResult returnFromCall(VM* vm, bool* halted) {
    if (vm->frameCount == 0) {
        if (vm->stackTop > vm->stack) {
            Value final_return_val = pop(vm);
            freeValue(&final_return_val);
        }
        if (halted) *halted = true;
        return INTERPRET_OK;
    }

    CallFrame* currentFrame = &vm->frames[vm->frameCount - 1];

    // Returning resets stackTop to the frame's base. Below the base are the
    // caller's slots; if the callee has popped into them (possible only past
    // a CALL_INDIRECT/CALL_METHOD/CALL_HOST, whose stack effect the verifier
    // cannot follow), the values it moved out are gone, and raising stackTop
    // back over their stale copies would hand them to the caller to use and
    // free a second time.
    if (vm->stackTop < currentFrame->slots) {
        runtimeError(vm, "VM Error: Stack underflow into the caller's frame on return.");
        if (halted) *halted = true;
        return INTERPRET_RUNTIME_ERROR;
    }

    bool has_result = (currentFrame->function_symbol != NULL) &&
                      (currentFrame->function_symbol->type != TYPE_VOID);

    Value safeReturnValue = makeVoid();
    if (has_result) {
        if (vm->stackTop <= currentFrame->slots) {
            runtimeError(vm, "Stack underflow on function return.");
            if (halted) *halted = true;
            return INTERPRET_RUNTIME_ERROR;
        }
        // pop() hands over the stack's reference, so the result moves to
        // the caller as is: copying it and freeing the original cost a
        // locked copy per return and changed nothing.
        safeReturnValue = pop(vm);

        // The declared return type is a coercion sink just like parameter
        // slots (CALL_USER_PROC argument setup) and SET_LOCAL/SET_GLOBAL
        // targets: a function declared to return an int-like type can end
        // its body with a Real-producing expression (Int/Int division boxes
        // a Real), and vice versa. Align the value with the declaration
        // here so `ret expr` behaves like assigning expr to a typed result
        // variable; otherwise the raw Real escapes to the caller (e.g. an
        // Int-declared mean prints "24.000000").
        VarType declared_ret = currentFrame->function_symbol->type;
        if (declared_ret != VALUE_TYPE(safeReturnValue)) vmConvertToDeclared(vm, &safeReturnValue, declared_ret);
    }

    if (vmCapturesToClose(vm)) {
        vmCloseCaptures(vm, currentFrame->slots);
    }
    for (Value* slot = currentFrame->slots; slot < vm->stackTop; slot++) {
        VM_FREE_TEMP(slot);
    }

    vm->ip = currentFrame->return_address;
    vm->stackTop = currentFrame->slots;
    currentFrame->slotCount = 0;

    if (currentFrame->closureEnv) {
        releaseClosureEnv(currentFrame->closureEnv);
        currentFrame->closureEnv = NULL;
        currentFrame->upvalues = NULL;
    } else if (currentFrame->owns_upvalues && currentFrame->upvalues) {
        free(currentFrame->upvalues);
        currentFrame->upvalues = NULL;
    }
    currentFrame->owns_upvalues = false;
    vm->frameCount--;

    if (has_result && !currentFrame->discard_result_on_return) {
        push(vm, safeReturnValue);
    } else {
        freeValue(&safeReturnValue);
    }

    // Signal halt when we've popped the last call frame so the caller can
    // terminate execution gracefully.
    if (halted) {
        *halted = (vm->frameCount == 0);
    }
    return INTERPRET_OK;
}

// --- Pascal exceptions ---------------------------------------------------
// A try body is compiled as `if __pas_try_enter() then <body>`: the call
// records the frame, the stack height and the address it returns to, and
// answers true. A raise (or an exception still pending after a finally part)
// calls __pas_raise_unwind, which leaves every frame above the innermost
// open try, drops the stack to the recorded height and returns from that
// __pas_try_enter a second time, with false: the body is skipped and the
// handler runs. Before this a raise only set a flag and returned, so the
// rest of each calling statement still ran (with its stores skipped) until
// a statement boundary inside a try tested the flag.
struct PasTryRecord {
    int frameCount;
    ptrdiff_t frameBase;   // the frame's slots, as a stack offset; -1 at top level
    ptrdiff_t stackHeight;
    uint8_t* ip;
};

static ptrdiff_t vmPascalFrameBase(VM* vm) {
    return vm->frameCount > 0 ? vm->frames[vm->frameCount - 1].slots - vm->stack : -1;
}

// Drops records of try blocks whose routine is no longer running: one that
// was left some way the front end did not see. What is left on top belongs
// to a live frame. Returns the number of open try blocks.
int vmPascalOpenTryCount(VM* vm) {
    if (!vm) return 0;
    while (vm->pas_try_depth > 0) {
        struct PasTryRecord* rec = &vm->pas_try_stack[vm->pas_try_depth - 1];
        if (rec->frameCount < vm->frameCount) break;
        if (rec->frameCount == vm->frameCount && rec->frameBase == vmPascalFrameBase(vm)) break;
        vm->pas_try_depth--;
    }
    return vm->pas_try_depth;
}

bool vmPascalTryEnter(VM* vm) {
    if (!vm) return false;
    if (vm->pas_try_depth >= vm->pas_try_capacity) {
        int cap = vm->pas_try_capacity ? vm->pas_try_capacity * 2 : 16;
        struct PasTryRecord* grown = realloc(vm->pas_try_stack, (size_t)cap * sizeof(*grown));
        if (!grown) return false;
        vm->pas_try_stack = grown;
        vm->pas_try_capacity = cap;
    }
    struct PasTryRecord* rec = &vm->pas_try_stack[vm->pas_try_depth++];
    rec->frameCount = vm->frameCount;
    rec->frameBase = vmPascalFrameBase(vm);
    rec->stackHeight = vm->stackTop - vm->stack; // the call has no arguments
    rec->ip = vm->ip;                            // the instruction after the call
    return true;
}

bool vmPascalAtExit(VM* vm) {
    VM* root = vmThreadPool(vm);
    if (vm != root) return false;
    if (vm->exit_code_count >= vm->exit_code_capacity) {
        int cap = vm->exit_code_capacity ? vm->exit_code_capacity * 2 : 4;
        uint32_t* grown = realloc(vm->exit_code, (size_t)cap * sizeof(*grown));
        if (!grown) {
            runtimeError(vm, "VM Error: out of memory for the finalization of a unit.");
            return false;
        }
        vm->exit_code = grown;
        vm->exit_code_capacity = cap;
    }
    vm->has_exit_code = true;
    vm->exit_code[vm->exit_code_count++] = (uint32_t)(vm->ip - vm->chunk->code);
    return false;
}

void vmPascalExitCodeDone(VM* vm) {
    vm->exit_code_done = true;
    (void)vmEndRun(vm, 1);
}

void vmPascalTryLeave(VM* vm) {
    if (vm && vm->pas_try_depth > 0) vm->pas_try_depth--;
}

// returnFromCall without a result: the frame's slots are freed and the frame
// is gone; vm->ip is left to the caller.
static void vmDiscardTopFrame(VM* vm) {
    CallFrame* frame = &vm->frames[vm->frameCount - 1];
    if (vm->stackTop < frame->slots) {
        vm->stackTop = frame->slots;
    }
    if (vmCapturesToClose(vm)) {
        vmCloseCaptures(vm, frame->slots);
    }
    for (Value* slot = frame->slots; slot < vm->stackTop; slot++) {
        freeValue(slot);
    }
    vm->stackTop = frame->slots;
    frame->slotCount = 0;
    if (frame->closureEnv) {
        releaseClosureEnv(frame->closureEnv);
        frame->closureEnv = NULL;
        frame->upvalues = NULL;
    } else if (frame->owns_upvalues && frame->upvalues) {
        free(frame->upvalues);
        frame->upvalues = NULL;
    }
    frame->owns_upvalues = false;
    vm->frameCount--;
}

bool vmPascalUnwindToTry(VM* vm) {
    if (vmPascalOpenTryCount(vm) <= 0) {
        return false;
    }
    struct PasTryRecord rec = vm->pas_try_stack[vm->pas_try_depth - 1];
    if (rec.frameCount > 0) {
        // The frame the try is in must still be the one at that depth.
        if (vm->frames[rec.frameCount - 1].slots - vm->stack != rec.frameBase) {
            vm->pas_try_depth--;
            return vmPascalUnwindToTry(vm);
        }
    }
    while (vm->frameCount > rec.frameCount) {
        vmDiscardTopFrame(vm);
    }
    Value* target = vm->stack + rec.stackHeight;
    if (target > vm->stackTop) {
        return false;
    }
    while (vm->stackTop > target) {
        vm->stackTop--;
        freeValue(vm->stackTop);
    }
    push(vm, makeBoolean(false));
    vm->ip = rec.ip;
    return true;
}

/* Rea's exceptions use the same try records. What is thrown is kept in vm->pasExc: the place of the throw in the
 * first cell, the value in the second and what it is in the third, for `catch` to compare with. */
void vmReaThrow(VM* vm, Value value, const char* kind) {
    size_t offset = 0;
    int line = 0;
    computeRuntimeLocation(vm, &offset, &line);
    const char* path = bytecodeFileAt(vm->chunk, offset);
    char place[600];
    snprintf(place, sizeof(place), "%s:%d", path ? path : "", line);
    Value thrown = makeCopyOfValue(&value);
    for (int k = 0; k < 3; k++) freeValue(&vm->pasExc[k]);
    vm->pasExc[0] = makeString(place);
    vm->pasExc[1] = thrown;
    vm->pasExc[2] = makeString(kind);
}

/* Goes to the innermost open try, once the built-in routine at hand is done; false if none is open. */
bool vmReaUnwind(VM* vm) {
    if (vmPascalOpenTryCount(vm) <= 0) return false;
    vm->pas_unwind_after_builtin = true;
    return true;
}

static Value* vmPascalExceptionGlobal(VM* vm, const char* name) {
    BytecodeChunk* c = vm ? vm->chunk : NULL;
    if (!c) return NULL;
    int slot = strcmp(name, "__pas_exc_pending") == 0 ? c->global_pas_exc_pending_slot
             : strcmp(name, "__pas_exc_message") == 0 ? c->global_pas_exc_message_slot
             : strcmp(name, "__pas_exc_class") == 0 ? c->global_pas_exc_class_slot : -1;
    return slot >= 0 ? vmPasExcCell(vm, slot) : NULL;
}

bool vmPascalTakeUnwound(VM* vm) {
    bool unwound = vm->pas_unwound;
    vm->pas_unwound = false;
    return unwound;
}

/* Free Pascal's runtime error number for an exception class the VM raises
 * itself (its RTL's mapping; with no try to take it the run ends with it). */
static int vmPascalRunErrorNumber(const char* className) {
    if (!className) return 0;
    if (strcmp(className, "ERangeError") == 0) return 201;
    if (strcmp(className, "EDivByZero") == 0) return 200;
    if (strcmp(className, "EZeroDivide") == 0) return 200;
    if (strcmp(className, "EIntOverflow") == 0) return 215;
    return 0;
}

int vmPascalExitStatus(VM* vm) {
    VM* root = vm && vm->threadOwner ? vm->threadOwner : vm;
    if (!vm || !frontendIsPascal()) return 0;
    return vm->pas_exit_status ? vm->pas_exit_status : (root ? root->pas_exit_status : 0);
}

/* The program uses SysUtils (__pas_sysutils_on): its runtime errors are
 * exceptions, as in Free Pascal. A worker VM asks its root. */
bool vmPascalUsesSysUtils(VM* vm) {
    if (!vm || !frontendIsPascal()) return false;
    VM* root = vm->threadOwner ? vm->threadOwner : vm;
    return vm->pas_sysutils || root->pas_sysutils;
}

/* The class name of the exception being raised (__pas_exc_class), or NULL. */
const char* vmPascalExceptionClassName(VM* vm) {
    Value* klass = vmPascalExceptionGlobal(vm, "__pas_exc_class");
    if (!klass || VALUE_TYPE(*klass) != TYPE_STRING || !AS_STRING(*klass) || !*AS_STRING(*klass)) return NULL;
    return AS_STRING(*klass);
}

bool vmPascalRaiseRuntime(VM* vm, const char* className, const char* message, bool fromBuiltin) {
    if (!vm || !frontendIsPascal() || vmPascalOpenTryCount(vm) <= 0) {
        /* No try takes it. With SysUtils it is an unhandled exception, as
         * in Free Pascal: reported as one, status 217 (a worker's goes the
         * old way, so the program, not the thread, decides). Otherwise the
         * caller reports it and the run ends with Free Pascal's runtime
         * error number as its status. */
        if (vm && vmPascalUsesSysUtils(vm) && (!vm->threadOwner || vm->threadOwner == vm)) {
            vmPascalUnhandledException(vm, className, message);
        }
        if (vm && frontendIsPascal() && !vm->pas_exit_status) {
            vm->pas_exit_status = vmPascalUsesSysUtils(vm) ? 217 : vmPascalRunErrorNumber(className);
        }
        return false;
    }
    Value* pending = vmPascalExceptionGlobal(vm, "__pas_exc_pending");
    Value* text = vmPascalExceptionGlobal(vm, "__pas_exc_message");
    Value* klass = vmPascalExceptionGlobal(vm, "__pas_exc_class");
    if (!pending || !text) {
        return false;
    }
    freeValue(text);
    *text = makeString(message ? message : "");
    if (klass) {
        freeValue(klass);
        *klass = makeString(className ? className : "Exception");
    }
    freeValue(pending);
    *pending = makeBoolean(true);
    if (fromBuiltin) {
        vm->pas_unwind_after_builtin = true;
        return true;
    }
    if (!vmPascalUnwindToTry(vm)) {
        return false;
    }
    vm->pas_unwound = true;
    return true;
}

// --- Bytecode Reading Macros ---
// Your existing READ_BYTE and READ_CONSTANT macros are fine as they implicitly use 'vm' from runVM scope
#define READ_BYTE() (*vm->ip++)
#define READ_CONSTANT() (vm->chunk->constants[READ_BYTE()])
#define READ_CONSTANT16() (vm->chunk->constants[READ_SHORT(vm)])

// Helper function to read a 16-bit short. It will use the READ_BYTE() macro.
static inline uint16_t READ_SHORT(VM* vm_param) { // Pass vm explicitly here
    uint8_t msb = (*vm_param->ip++); // Explicitly use vm_param
    uint8_t lsb = (*vm_param->ip++); // Explicitly use vm_param
    return (uint16_t)(msb << 8) | lsb;
}

static inline uint32_t READ_UINT32(VM* vm_param) {
    uint32_t b1 = (uint32_t)(*vm_param->ip++);
    uint32_t b2 = (uint32_t)(*vm_param->ip++);
    uint32_t b3 = (uint32_t)(*vm_param->ip++);
    uint32_t b4 = (uint32_t)(*vm_param->ip++);
    return (b1 << 24) | (b2 << 16) | (b3 << 8) | b4;
}

#define READ_HOST_ID() ((HostFunctionID)READ_BYTE())

// --- Fast Stack Helpers -------------------------------------------------
// These still do the minimum bounds check (a comparison + branch, not a
// function call into push()/pop()'s fuller error-path setup) so that the
// load-time verifier's "unknown" abstract-depth regions (see
// bytecode_verify.c: CALL_INDIRECT/CALL_METHOD/CALL_HOST taint depth
// tracking to unknown and stop asserting concrete bounds there) have a real
// runtime backstop, exactly like push()/pop()/peek() already provide. A
// crafted/adversarial .bc file can make these run with a shallower stack
// than the fast-path opcodes (ADD/SUBTRACT/MULTIPLY/DIVIDE/NEGATE/NOT/
// TO_BOOL) expect; without this check that walks vm->stackTop out of the
// VM_s.stack array bounds -- real memory corruption, not just a wrong
// result.
static inline __attribute__((always_inline)) void vmFastPushUnchecked(VM* vm, Value value) {
    push(vm, value);
}

static inline Value vmFastPopUnchecked(VM* vm) {
    if (vm->stackTop == vm->stack) {
        runtimeError(vm, "VM Error: Stack underflow.");
        return makeNil();
    }
    vm->stackTop--;
    return *vm->stackTop;
}

static inline __attribute__((unused)) Value vmFastPeekChecked(VM* vm, int distance) {
    if (vm->stackTop - vm->stack < distance + 1) {
        runtimeError(vm, "VM Error: Stack underflow (peek too deep).");
        return makeNil();
    }
    return vm->stackTop[-(distance + 1)];
}

#define FAST_PUSH(v) vmFastPushUnchecked(vm, (v))
#define FAST_POP() vmFastPopUnchecked(vm)
#define FAST_PEEK(dist) vmFastPeekChecked(vm, (dist))

// For handlers that use their operands in place through vm->stackTop
// instead of popping them. After a CALL_INDIRECT/CALL_METHOD/CALL_HOST the
// verifier no longer knows the depth, so the stack can be shorter than the
// opcode needs, and vm->stackTop - 1 on an empty stack reads whatever is
// mapped below vm->stack.
static bool vmStackHasOperands(VM* vm, uint8_t opcode, int depth) {
    long have = (long)(vm->stackTop - vm->stack);
    if (have >= depth) {
        return true;
    }
    runtimeError(vm, "VM Error: Stack underflow (%s requires stack depth >= %d but have %ld).",
                 kOpcodeNames[opcode], depth, have);
    return false;
}

// Whether the current frame has local `slot`, for the local-slot opcodes
// (GET_LOCAL, SET_LOCAL, INIT_LOCAL_*, ...), whose operand the verifier does
// not check; reports a runtime error when it has not. A routine's frame has
// exactly slotCount slots, its arguments and locals, even when that is zero.
// The program's own frame (no routine) has no declared size: the inliner
// (compiler.c) pushes an inlined routine's locals onto it as it goes, so its
// slots are whatever is on the stack. Neither reaches past stackTop, where a
// slot already popped can still hold a stale copy of a value since freed.
static inline __attribute__((always_inline)) bool vmLocalSlotInFrame(VM* vm, unsigned slot) {
    CallFrame* frame = &vm->frames[vm->frameCount - 1];
    size_t declared_window = frame->slotCount;
    ptrdiff_t live = vm->stackTop - frame->slots;
    size_t live_window = live > 0 ? (size_t)live : 0;
    size_t frame_window = live_window;
    if (frame->function_symbol && declared_window < frame_window) {
        frame_window = declared_window;
    }
    if (slot >= frame_window) {
        runtimeError(vm, "VM Error: Local slot index %u out of range (declared window=%zu, live window=%zu).",
                     slot, declared_window, live_window);
        return false;
    }
    return true;
}

// vmLocalSlotInFrame's test without the report, with `pushed` more values on
// the stack than now (a shortcut asking about an opcode it runs ahead of).
static inline bool vmLocalSlotInFrameQuiet(VM* vm, uint8_t slot, ptrdiff_t pushed) {
    CallFrame* frame = &vm->frames[vm->frameCount - 1];
    size_t declared_window = frame->slotCount;
    ptrdiff_t live = vm->stackTop - frame->slots + pushed;
    size_t frame_window = live > 0 ? (size_t)live : 0;
    if (frame->function_symbol && declared_window < frame_window) {
        frame_window = declared_window;
    }
    return slot < frame_window;
}

static bool vmSizeForVarType(VarType type, long long* out_bytes) {
    if (!out_bytes) {
        return false;
    }
    switch (type) {
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_BYTE:
        case TYPE_BOOLEAN:
        case TYPE_CHAR:
            *out_bytes = 1;
            return true;
        case TYPE_INT16:
        case TYPE_UINT16:
        case TYPE_WIDECHAR:
        case TYPE_WORD:
            *out_bytes = 2;
            return true;
        case TYPE_INT32:
        case TYPE_UINT32:
            *out_bytes = 4;
            return true;
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_CURRENCY:
            *out_bytes = 8;
            return true;
        case TYPE_FLOAT:
            *out_bytes = (long long)sizeof(float);
            return true;
        case TYPE_DOUBLE:
            *out_bytes = (long long)sizeof(double);
            return true;
        case TYPE_LONG_DOUBLE:
            *out_bytes = (long long)sizeof(long double);
            return true;
        case TYPE_POINTER:
        case TYPE_FILE:
        case TYPE_MEMORYSTREAM:
        case TYPE_INTERFACE:
        case TYPE_CLOSURE:
        case TYPE_THREAD:
        case TYPE_TASK:
        case TYPE_CHANNEL:
        case TYPE_MAP:
            *out_bytes = (long long)sizeof(void*);
            return true;
        case TYPE_ENUM:
            *out_bytes = (long long)sizeof(int);
            return true;
        default:
            return false;
    }
}

// --- Symbol Management (VM specific) ---
static Symbol* createSymbolForVM(const char* name, VarType type, AST* type_def_for_value_init) {
    if (!name || name[0] == '\0') { /* ... */ return NULL; }
    Symbol *sym = (Symbol*)malloc(sizeof(Symbol));
    if (!sym) { /* ... */ return NULL; }
    sym->name = strdup(name);
    if (!sym->name) { /* ... */ free(sym); return NULL; }
    toLowerString(sym->name);

    sym->type = type;
    sym->type_def = type_def_for_value_init; // Store the provided type definition AST
    sym->value = (Value*)malloc(sizeof(Value));
    if (!sym->value) { /* ... */ free(sym->name); free(sym); return NULL; }

    // Call makeValueForType with the (now potentially non-NULL) type_def_for_value_init
    *(sym->value) = makeValueForType(type, type_def_for_value_init, sym);
    // (debug logging removed)

    sym->is_alias = false;
    sym->is_const = false; // Constants handled at compile time won't use DEFINE_GLOBAL
                           // If VM needs to know about them, another mechanism or flag is needed.
    sym->is_local_var = false;
    sym->is_inline = false;
    sym->closure_captures = false;
    sym->closure_escapes = false;
    sym->next = NULL;
    sym->enclosing = NULL;
    sym->upvalue_count = 0;
    return sym;
}

// Guards every chunk's type_defaults table: THREAD_CREATE and TaskSpawn run
// the same chunk on several VMs at once.
static pthread_mutex_t type_defaults_mutex = PTHREAD_MUTEX_INITIALIZER;

// The chunk's prototype of `type` for type-name constant `name_idx`, or NULL
// if none has been built. Caller holds type_defaults_mutex.
static TypeDefaultProto* vmFindTypeDefault(const BytecodeChunk* chunk, VarType type, uint16_t name_idx) {
    if (name_idx >= chunk->type_defaults_count) {
        return NULL;
    }
    TypeDefaultProto* proto = chunk->type_defaults[name_idx];
    while (proto && proto->type != (uint8_t)type) {
        proto = proto->next;
    }
    return proto;
}

// PUSH_TYPE_DEFAULT's value: the default of `type` for the type registered
// under constant `name_idx`, built from the type table as DEFINE_GLOBAL_SLOT
// builds a global. It is built once per chunk and then shared, so a record
// default costs what the pooled constant it replaces did: createEmptyRecord
// scans the whole procedure table, far too slow to repeat on every call of a
// routine with a record local. Returns NULL after reporting a runtime error.
static const Value* vmTypeDefaultPrototype(VM* vm, VarType type, uint16_t name_idx) {
    BytecodeChunk* chunk = vm->chunk;
    pthread_mutex_lock(&type_defaults_mutex);
    TypeDefaultProto* proto = vmFindTypeDefault(chunk, type, name_idx);
    pthread_mutex_unlock(&type_defaults_mutex);
    if (proto) {
        return &proto->value;
    }

    const char* type_name = NULL;
    if (name_idx < chunk->constants_count && VALUE_TYPE(chunk->constants[name_idx]) == TYPE_STRING) {
        type_name = AS_STRING(chunk->constants[name_idx]);
    }
    AST* type_def = (type_name && type_name[0]) ? vmLookupType(type_name) : NULL;
    if (!type_def) {
        runtimeError(vm, "VM Error: Type '%s' not found for PUSH_TYPE_DEFAULT.", pscalPlainName(type_name ? type_name : "?"));
        return NULL;
    }
    TypeDefaultProto* built = (TypeDefaultProto*)malloc(sizeof(TypeDefaultProto));
    if (!built) {
        runtimeError(vm, "VM Error: Malloc failed for PUSH_TYPE_DEFAULT.");
        return NULL;
    }
    built->type = (uint8_t)type;
    built->value = makeValueForType(type, type_def, NULL);

    pthread_mutex_lock(&type_defaults_mutex);
    // Another VM may have built the same default meanwhile; keep the first.
    proto = vmFindTypeDefault(chunk, type, name_idx);
    if (!proto && name_idx >= chunk->type_defaults_count) {
        int count = chunk->constants_count > name_idx ? chunk->constants_count : name_idx + 1;
        TypeDefaultProto** grown = (TypeDefaultProto**)realloc(chunk->type_defaults, sizeof(TypeDefaultProto*) * (size_t)count);
        if (grown) {
            memset(grown + chunk->type_defaults_count, 0,
                   sizeof(TypeDefaultProto*) * (size_t)(count - chunk->type_defaults_count));
            chunk->type_defaults = grown;
            chunk->type_defaults_count = count;
        }
    }
    if (!proto && name_idx < chunk->type_defaults_count) {
        built->next = chunk->type_defaults[name_idx];
        chunk->type_defaults[name_idx] = built;
        proto = built;
        built = NULL;
    }
    pthread_mutex_unlock(&type_defaults_mutex);
    if (built) {
        freeValue(&built->value);
        free(built);
    }
    if (!proto) {
        runtimeError(vm, "VM Error: Malloc failed for PUSH_TYPE_DEFAULT.");
        return NULL;
    }
    return &proto->value;
}

// Shared logic for DEFINE_GLOBAL and DEFINE_GLOBAL16.
// Assumes the name has already been read (as Value) and the IP is positioned
// at the declared type byte.
// VM 2.0 Phase 2b (plan §5.7): shared logic for DEFINE_GLOBAL_SLOT, the
// slot-addressed successor to DEFINE_GLOBAL/DEFINE_GLOBAL16 (retired,
// opcodes.def 0x20/0x21). `slot` was resolved from a compile-time name
// index to a link-time slot index by the load-time link step
// (compiler/bytecode_link.c) before this chunk was ever handed to
// interpretBytecode(); the verifier validates slot < global_slot_count for
// every 's'-spec operand, so by the time this runs on a *verified* chunk
// (the cache/file-load path) the index is already known good. Fresh
// compiler output (the other path into this function) is trusted by the
// same pre-existing model that lets it skip verification entirely, and the
// calling frontend's main.c links it (once, after saving to cache) before
// ever reaching interpretBytecode() -- but this still
// defensively re-checks, matching the security posture the Phase 1e
// follow-up established for this exact function (a previous version of
// this code read constant-pool indices with no runtime bounds check).
//
// Symbol allocation/ownership is UNCHANGED from the pre-2b design: the
// Symbol this creates or finds is still owned by vm->vmGlobalSymbols (the
// same hash table other consumers -- stdin/stdout/input/output setup,
// nullifyPointerAliasesByAddrValue, debug dumps -- still look up by name).
// The only new step is the last line: mirroring that same Symbol* into
// chunk->global_slots[slot] as a non-owning fast-path index, so
// GET_GSLOT/SET_GSLOT never need to consult the hash table at all.
//
// `define_pc` is the code offset of the DEFINE_GLOBAL_SLOT instruction being
// executed. Finding the slot already populated is only worth a "redefined"
// warning when some *other* instruction populated it -- a second declaration
// of the same global name. A declaration in the body of a top-level loop
// compiles to a DEFINE inside the loop (there is no function frame to hold a
// local), so the very same instruction legitimately runs once per iteration;
// re-initializing the value is the intended behaviour there and the warning
// is noise, so it is suppressed when define_pc matches what the slot already
// recorded.
static InterpretResult handleDefineGlobalSlot(VM* vm, uint16_t slot, int define_pc) {
    if (slot >= (uint16_t)vm->chunk->global_slot_count || !vm->chunk->global_slot_names) {
        runtimeError(vm, "VM Error: DEFINE_GLOBAL_SLOT slot %u out of range.", (unsigned)slot);
        return INTERPRET_RUNTIME_ERROR;
    }
    const char* varName = vm->chunk->global_slot_names[slot];
    Symbol* sym = NULL;
    // True only when a *different* instruction already defined this slot; a
    // re-run of this same DEFINE (a top-level loop body) is not a redeclaration,
    // and neither is a name entered beforehand with no DEFINE yet (define_pc -1:
    // a Pascal unit's variable, which the unit linker enters as a global).
    const int prior_define_pc = vm->chunk->global_slots[slot].define_pc;
    const bool warn_on_redefine = (prior_define_pc != -1 && prior_define_pc != define_pc);
    // A declaration in a block of the main program lives in a slot named
    // "<name>@<n>" (see TopLevelBlockVar in compiler.c); name the variable in
    // the warning as the source spells it.
    const int sourceNameLen = (int)strcspn(varName, "@");
    VarType declaredType = (VarType)READ_BYTE();

    if (declaredType == TYPE_ARRAY) {
        uint8_t dimension_count = READ_BYTE();
        int* lower_bounds = NULL;
        int* upper_bounds = NULL;

        if (dimension_count > 0) {
            lower_bounds = malloc(sizeof(int) * dimension_count);
            upper_bounds = malloc(sizeof(int) * dimension_count);
            if (!lower_bounds || !upper_bounds) {
                runtimeError(vm, "VM Error: Malloc failed for array bounds construction.");
                if (lower_bounds) free(lower_bounds);
                if (upper_bounds) free(upper_bounds);
                return INTERPRET_RUNTIME_ERROR;
            }

            for (int i = 0; i < dimension_count; i++) {
                uint16_t lower_idx = READ_SHORT(vm);
                uint16_t upper_idx = READ_SHORT(vm);
                if (lower_idx >= vm->chunk->constants_count || upper_idx >= vm->chunk->constants_count) {
                    runtimeError(vm, "VM Error: Array bound constant index out of range for '%s'.", pscalPlainName(varName));
                    free(lower_bounds); free(upper_bounds);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value lower_val = vm->chunk->constants[lower_idx];
                Value upper_val = vm->chunk->constants[upper_idx];
                if (!isIntlikeType(VALUE_TYPE(lower_val)) || !isIntlikeType(VALUE_TYPE(upper_val))) {
                    runtimeError(vm, "VM Error: Invalid constant types for array bounds of '%s'.", pscalPlainName(varName));
                    free(lower_bounds); free(upper_bounds);
                    return INTERPRET_RUNTIME_ERROR;
                }
                lower_bounds[i] = (int)VAL_INT(lower_val);
                upper_bounds[i] = (int)VAL_INT(upper_val);
            }
        }

        VarType elem_var_type = (VarType)READ_BYTE();
        uint16_t elem_name_idx = READ_SHORT(vm);
        if (elem_name_idx >= vm->chunk->constants_count) {
            runtimeError(vm, "VM Error: Array element type constant index out of range for '%s'.", pscalPlainName(varName));
            if (lower_bounds) free(lower_bounds);
            if (upper_bounds) free(upper_bounds);
            return INTERPRET_RUNTIME_ERROR;
        }
        Value elem_name_val = vm->chunk->constants[elem_name_idx];
        bool elem_bitpacked = false;
        AST* elem_type_def = vmArrayElemType(&elem_name_val, &elem_bitpacked);

        Value array_value;
        if (dimension_count > 0) {
            array_value = makeArrayND(dimension_count, lower_bounds, upper_bounds,
                                    elem_var_type, elem_type_def);
            if (elem_bitpacked) PSCAL_VALUE_PTR(array_value, ArrayObj)->is_bitpacked = true;
        } else {
            array_value = makeEmptyArray(elem_var_type, elem_type_def);
        }
        if (lower_bounds) free(lower_bounds);
        if (upper_bounds) free(upper_bounds);
        if (dimension_count > 0 && ARRAY_DIMENSIONS(array_value) == 0) {
            runtimeError(vm, "VM Error: Failed to allocate array for global '%s'.", pscalPlainName(varName));
            freeValue(&array_value);
            return INTERPRET_RUNTIME_ERROR;
        }

        sym = hashTableLookup(vm->vmGlobalSymbols, varName);
        if (sym == NULL) {
            sym = (Symbol*)malloc(sizeof(Symbol));
            if (!sym) {
                runtimeError(vm, "VM Error: Malloc failed for Symbol struct for global array '%s'.", varName);
                freeValue(&array_value);
                return INTERPRET_RUNTIME_ERROR;
            }
            sym->name = strdup(varName);
            if (!sym->name) {
                runtimeError(vm, "VM Error: Malloc failed for symbol name for global array '%s'.", varName);
                free(sym); freeValue(&array_value);
                return INTERPRET_RUNTIME_ERROR;
            }
            toLowerString(sym->name);
            sym->type = declaredType;
            sym->type_def = NULL;
            sym->value = (Value*)malloc(sizeof(Value));
            if (!sym->value) {
                runtimeError(vm, "VM Error: Malloc failed for Value struct for global array '%s'.", varName);
                free(sym->name); free(sym); freeValue(&array_value);
                return INTERPRET_RUNTIME_ERROR;
            }
            *(sym->value) = array_value;
            sym->is_alias = false;
            sym->is_const = false;
            sym->is_local_var = false;
            sym->is_inline = false;
            sym->next = NULL;
            sym->enclosing = NULL;
            sym->upvalue_count = 0;
            hashTableInsert(vm->vmGlobalSymbols, sym);
        } else {
            if (warn_on_redefine) {
                runtimeWarning(vm, "VM Warning: Global variable '%.*s' redefined.", sourceNameLen, varName);
            }
            freeValue(sym->value);
            *(sym->value) = array_value;
        }
    } else {
        uint16_t type_name_idx = READ_SHORT(vm);
        VarType file_element_type = TYPE_VOID;
        uint16_t file_element_name_idx = 0xFFFF;
        if (declaredType == TYPE_FILE) {
            file_element_type = (VarType)READ_BYTE();
            file_element_name_idx = READ_SHORT(vm);
        }
        int str_len = 0;
        uint16_t len_idx = 0;
        if (declaredType == TYPE_STRING) {
            len_idx = READ_SHORT(vm);
            if (len_idx >= vm->chunk->constants_count) {
                runtimeError(vm, "VM Error: String length constant index out of range for '%s'.", pscalPlainName(varName));
                return INTERPRET_RUNTIME_ERROR;
            }
            Value len_val = vm->chunk->constants[len_idx];
            if (VALUE_TYPE(len_val) == TYPE_INTEGER) {
                str_len = (int)VAL_INT(len_val);
            }
        }
        if (type_name_idx >= vm->chunk->constants_count) {
            runtimeError(vm, "VM Error: Type name constant index out of range for '%s'.", pscalPlainName(varName));
            return INTERPRET_RUNTIME_ERROR;
        }
        Value typeNameVal = vm->chunk->constants[type_name_idx];
        // (debug logging removed)
        AST* type_def_node = NULL;
        // True when type_def_node was built here rather than looked up: the
        // symbol takes it over when created, otherwise it is freed below.
        bool type_def_built = false;
        if (declaredType == TYPE_STRING && str_len > 0) {
            Token* strTok = newToken(TOKEN_IDENTIFIER, "string", 0, 0);
            type_def_node = newASTNode(AST_VARIABLE, strTok);
            type_def_built = true;
            setTypeAST(type_def_node, TYPE_STRING);
            freeToken(strTok);
            char buf[32];
            snprintf(buf, sizeof(buf), "%d", str_len);
            Token* lenTok = newToken(TOKEN_INTEGER_CONST, buf, 0, 0);
            AST* lenNode = newASTNode(AST_NUMBER, lenTok);
            setTypeAST(lenNode, TYPE_INTEGER);
            freeToken(lenTok);
            setRight(type_def_node, lenNode);
        } else if (VALUE_TYPE(typeNameVal) == TYPE_STRING && AS_STRING(typeNameVal)) {
            // Prefer user-defined type resolution if available
            AST* looked = vmLookupType(AS_STRING(typeNameVal));
            if (declaredType == TYPE_POINTER && looked) {
                type_def_node = looked; // Will be a POINTER_TYPE or TYPE_REFERENCE
            } else if (declaredType == TYPE_POINTER) {
                // Fall back to simple base types mapping
                Token* baseTok = newToken(TOKEN_IDENTIFIER, AS_STRING(typeNameVal), 0, 0);
                type_def_node = newASTNode(AST_VARIABLE, baseTok);
                type_def_built = true;
                const char* tn = AS_STRING(typeNameVal);
                if      (strcasecmp(tn, "integer") == 0 || strcasecmp(tn, "int") == 0) setTypeAST(type_def_node, TYPE_INT32);
                else if (strcasecmp(tn, "real")    == 0 || strcasecmp(tn, "double") == 0) setTypeAST(type_def_node, TYPE_DOUBLE);
                else if (strcasecmp(tn, "single")  == 0 || strcasecmp(tn, "float")  == 0) setTypeAST(type_def_node, TYPE_FLOAT);
                else if (strcasecmp(tn, "char")    == 0) setTypeAST(type_def_node, TYPE_CHAR);
                else if (strcasecmp(tn, "widechar")== 0) setTypeAST(type_def_node, TYPE_WIDECHAR);
                else if (strcasecmp(tn, "unicodestring")== 0) setTypeAST(type_def_node, TYPE_UNICODE_STRING);
                else if (strcasecmp(tn, "boolean") == 0 || strcasecmp(tn, "bool") == 0) setTypeAST(type_def_node, TYPE_BOOLEAN);
                else if (strcasecmp(tn, "byte")    == 0) setTypeAST(type_def_node, TYPE_BYTE);
                else if (strcasecmp(tn, "word")    == 0) setTypeAST(type_def_node, TYPE_WORD);
                else if (strcasecmp(tn, "longint") == 0) setTypeAST(type_def_node, TYPE_INT32);
                else if (strcasecmp(tn, "int64")   == 0) setTypeAST(type_def_node, TYPE_INT64);
                else if (strcasecmp(tn, "cardinal")== 0) setTypeAST(type_def_node, TYPE_UINT32);
                else setTypeAST(type_def_node, TYPE_VOID);
                freeToken(baseTok);
            } else {
                type_def_node = looked;
                if (declaredType == TYPE_ENUM && type_def_node == NULL) {
                    runtimeError(vm, "VM Error: Enum type '%s' not found for global '%s'.", AS_STRING(typeNameVal), pscalPlainName(varName));
                    return INTERPRET_RUNTIME_ERROR;
                }
            }
        }

        if (declaredType == TYPE_POINTER && type_def_node == NULL) {
            // Final safety: default pointer base to integer if not provided
            Token* baseTok = newToken(TOKEN_IDENTIFIER, "integer", 0, 0);
            type_def_node = newASTNode(AST_VARIABLE, baseTok);
            type_def_built = true;
            setTypeAST(type_def_node, TYPE_INT32);
            freeToken(baseTok);
        }

        sym = hashTableLookup(vm->vmGlobalSymbols, varName);
        if (sym == NULL) {
            sym = createSymbolForVM(varName, declaredType, type_def_node);
            if (!sym) {
                runtimeError(vm, "VM Error: Failed to create symbol for global '%s'.", pscalPlainName(varName));
                return INTERPRET_RUNTIME_ERROR;
            }
            hashTableInsert(vm->vmGlobalSymbols, sym);
        } else {
            if (warn_on_redefine) {
                runtimeWarning(vm, "VM Warning: Global variable '%.*s' redefined.", sourceNameLen, varName);
            } else if (sym->value) {
                // This same DEFINE running again (a declaration in a
                // top-level loop body): start the variable over from its
                // type's default each iteration, as the array branch above
                // does and as a function local would, instead of carrying
                // the previous iteration's value forward.
                // A name entered before its first DEFINE (a Pascal unit's
                // variable, entered by the unit linker) takes the declared
                // type here, which may resolve further than what it was
                // entered with (an enum type defined in the unit).
                if (prior_define_pc == -1 && !type_def_built && type_def_node) {
                    if (sym->type != declaredType) pscalNoteTypeTablesChanged(); // dispose's list of pointer globals
                    sym->type = declaredType;
                    sym->type_def = type_def_node;
                }
                replaceValueCell(sym->value, makeValueForType(declaredType, sym->type_def, sym), NULL);
            }
            if (type_def_built) {
                freeAST(type_def_node);
                type_def_node = NULL;
            }
        }

        if (declaredType == TYPE_FILE && sym && sym->value) {
            if (file_element_type == TYPE_UNKNOWN) {
                FILE_ELEMENT_TYPE(*sym->value) = TYPE_UNKNOWN;   /* an untyped file */
            } else if (file_element_type != TYPE_VOID) {
                FILE_ELEMENT_TYPE(*sym->value) = file_element_type;
                long long bytes = 0;
                if (vmSizeForVarType(file_element_type, &bytes) && bytes > 0 && bytes <= INT_MAX) {
                    FILE_RECORD_SIZE(*sym->value) = (int)bytes;
                    FILE_RECORD_SIZE_EXPLICIT(*sym->value) = true;
                }
            }
            if (file_element_name_idx != 0xFFFF && file_element_name_idx < vm->chunk->constants_count) {
                Value elem_name_val = vm->chunk->constants[file_element_name_idx];
                if (VALUE_TYPE(elem_name_val) == TYPE_STRING && AS_STRING(elem_name_val) && AS_STRING(elem_name_val)[0] != '\0') {
                    AST* elem_def = vmLookupType(AS_STRING(elem_name_val));
                    if (elem_def) {
                        FILE_ELEMENT_TYPE_DEF(*sym->value) = elem_def;
                    }
                }
            }
        }
    }

    // Mirror into the per-chunk slot table (non-owning: vm->vmGlobalSymbols
    // remains the sole owner of `sym`). Caller holds the run's lock.
    vm->chunk->global_slots[slot].symbol = sym;
    // crt's TextAttr holds the colours in force (takeTextAttr in builtin.c). A program's own variable of that name
    // is called otherwise in Pascal, and crt's is in Rea.
    if (strcmp(varName, frontendIsPascal() ? "textattr" : "crt.textattr") == 0) {
        SET_INT_VALUE(sym->value, computeCurrentTextAttr());
        vm->chunk->global_text_attr_slot = slot;
    }
    vm->chunk->global_slots[slot].define_pc = define_pc;
    return INTERPRET_OK;
}

// Whether a builtin changes what the threads of a run share without a lock of
// its own. It then runs under the run's lock.
static bool builtinUsesGlobalStructures(const char* name) {
    if (!name) return false;

    /*
     * Builtins listed here read or modify interpreter globals declared in
     * Pascal/globals.c (symbol tables, IO state, CRT state, etc.), which the
     * run's other threads may be touching.
     */
    static const char* const needs_lock[] = {
        "append",         "assign",        "biblinktext",   "biboldtext",
        "biclrscr",       "bilowvideo",    "binormvideo",   "biunderlinetext",
        "biwherex",       "biwherey",      "blinktext",     "boldtext",
        "close",          "clreol",        "clrscr",        "cursoroff",
        "cursoron",       "deline",        "delline",       "dispose",       "eof",
        "erase",          "freemem",       "gotoxy",        "hidecursor",
        "highvideo",      "ioresult",      "insline",       "invertcolors",
        "lowvideo",       "normvideo",     "normalcolors",  "paramcount",
        "paramstr",       "rename",        "reset",         "rewrite",
        "screenrows",     "screencols",    "showcursor",    "textbackground",
        "textbackgrounde","textcolor",     "textcolore",    "underlinetext",
        "window",         "wherex",        "wherey",        "__remove",
        "__rename",
    };

    for (size_t i = 0; i < sizeof(needs_lock)/sizeof(needs_lock[0]); i++) {
        if (strcasecmp(name, needs_lock[i]) == 0) return true;
    }
    return false;
}

typedef enum {
    VM_BUILTIN_CACHE_UNKNOWN = 0,
    VM_BUILTIN_CACHE_FALSE = 1,
    VM_BUILTIN_CACHE_TRUE = 2
} VmBuiltinBoolCacheState;

typedef enum {
    VM_BUILTIN_TYPE_CACHE_UNKNOWN = 0,
    VM_BUILTIN_TYPE_CACHE_NONE = 1,
    VM_BUILTIN_TYPE_CACHE_PROCEDURE = 2,
    VM_BUILTIN_TYPE_CACHE_FUNCTION = 3
} VmBuiltinTypeCacheState;

static pthread_mutex_t gVmBuiltinMetadataCacheMutex = PTHREAD_MUTEX_INITIALIZER;
// _Atomic: read unlocked on the fast path (below) from any TaskSpawn'd
// worker VM sharing this process's builtin metadata; gVmBuiltinMetadataCacheMutex
// still serializes the compute-and-populate slow path (harmless if raced --
// every writer computes the same value for a given builtin_id -- but the
// mutex avoids redundant concurrent recomputation on a cache miss).
static _Atomic uint8_t gVmBuiltinNeedsLockCache[UINT16_MAX + 1];
static _Atomic uint8_t gVmBuiltinTypeCache[UINT16_MAX + 1];

static bool vmBuiltinNeedsRunLock(int builtin_id, const char* fallback_name) {
    if (builtin_id >= 0 && builtin_id <= UINT16_MAX) {
        uint8_t cached = atomic_load(&gVmBuiltinNeedsLockCache[builtin_id]);
        if (cached == VM_BUILTIN_CACHE_TRUE) {
            return true;
        }
        if (cached == VM_BUILTIN_CACHE_FALSE) {
            return false;
        }

        const char* name = getVmBuiltinNameById(builtin_id);
        if (!name || !*name) {
            name = fallback_name;
        }
        bool needs_lock = builtinUsesGlobalStructures(name);

        pthread_mutex_lock(&gVmBuiltinMetadataCacheMutex);
        if (atomic_load(&gVmBuiltinNeedsLockCache[builtin_id]) == VM_BUILTIN_CACHE_UNKNOWN) {
            atomic_store(&gVmBuiltinNeedsLockCache[builtin_id], needs_lock ? VM_BUILTIN_CACHE_TRUE : VM_BUILTIN_CACHE_FALSE);
        }
        pthread_mutex_unlock(&gVmBuiltinMetadataCacheMutex);
        return needs_lock;
    }

    return builtinUsesGlobalStructures(fallback_name);
}

static BuiltinRoutineType vmBuiltinTypeCached(int builtin_id, const char* fallback_name) {
    if (builtin_id >= 0 && builtin_id <= UINT16_MAX) {
        uint8_t cached = atomic_load(&gVmBuiltinTypeCache[builtin_id]);
        switch (cached) {
            case VM_BUILTIN_TYPE_CACHE_NONE:
                return BUILTIN_TYPE_NONE;
            case VM_BUILTIN_TYPE_CACHE_PROCEDURE:
                return BUILTIN_TYPE_PROCEDURE;
            case VM_BUILTIN_TYPE_CACHE_FUNCTION:
                return BUILTIN_TYPE_FUNCTION;
            default:
                break;
        }

        const char* name = getVmBuiltinNameById(builtin_id);
        if (!name || !*name) {
            name = fallback_name;
        }
        BuiltinRoutineType builtin_type = name ? getBuiltinType(name) : BUILTIN_TYPE_NONE;
        uint8_t encoded = VM_BUILTIN_TYPE_CACHE_NONE;
        if (builtin_type == BUILTIN_TYPE_PROCEDURE) {
            encoded = VM_BUILTIN_TYPE_CACHE_PROCEDURE;
        } else if (builtin_type == BUILTIN_TYPE_FUNCTION) {
            encoded = VM_BUILTIN_TYPE_CACHE_FUNCTION;
        }

        pthread_mutex_lock(&gVmBuiltinMetadataCacheMutex);
        if (atomic_load(&gVmBuiltinTypeCache[builtin_id]) == VM_BUILTIN_TYPE_CACHE_UNKNOWN) {
            atomic_store(&gVmBuiltinTypeCache[builtin_id], encoded);
        }
        pthread_mutex_unlock(&gVmBuiltinMetadataCacheMutex);
        return builtin_type;
    }

    return fallback_name ? getBuiltinType(fallback_name) : BUILTIN_TYPE_NONE;
}

void vmSetStepLimit(VM* vm, unsigned long long limit) {
    vm->step_limit = limit;
    vm->steps_run = 0;
    if (limit > 0 && vm->trace_head_instructions <= 0) vm->trace_head_instructions = VM_WATCH_ONLY;
}

bool vmParseStepLimit(const char* text, unsigned long long* out) {
    if (!text || !isdigit((unsigned char)text[0])) return false;
    char* end = NULL;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (errno != 0 || *end != '\0' || value == 0) return false;
    *out = value;
    return true;
}

/* The line a program stops at is where it was when the count ran out, which in a
 * loop that calls something is often inside the callee: the lines of the calls
 * that led there show the loop. Nearest first; a recursion's are one line. */
void vmReportStepLimit(VM* vm) {
    char calls[96] = "";
    size_t used = 0;
    int last = 0, named = 0;
    for (int i = vm->frameCount - 1; i > 0 && named < 3; i--) {
        const uint8_t* back = vm->frames[i].return_address;
        if (!back || !vm->chunk->lines || back <= vm->chunk->code || back > vm->chunk->code + vm->chunk->count) continue;
        int line = vm->chunk->lines[back - vm->chunk->code - 1];
        if (line <= 0 || line == last) continue;
        used += (size_t)snprintf(calls + used, sizeof(calls) - used, "%s%d", named ? ", from line " : ", called from line ", line);
        last = line;
        named++;
    }
    const char* coded = frontendIsAether() ? "[AETH-RUNTIME-STEP-LIMIT] the program" : "VM Error: The program";
    runtimeError(vm, "%s had not finished after %llu steps, the limit --max-steps set; it was at this line%s.\n"
                     "hint: a loop or a recursion that never ends is the usual cause: check that each turn "
                     "changes what its condition tests. If the program is only slow, set a higher limit.",
                 coded, vm->step_limit, calls);
}

/* The --deny refusal, from the dispatch gate below and from the thread-job
 * check in builtin.c. Aether names the builtin as the program spells it and the
 * denied class in words: the shared line named the engine's alias
 * (`thread_spawn_named` for `task_spawn`) and hex effect masks, and an agent
 * reading it took a sandbox refusal for a compiler bug. "denied by --deny"
 * stays in both forms: the benchmark's sandbox probe looks for it. */
void vmReportFxDenied(VM* vm, const char* builtin_name, EffectMask fx_mask, EffectMask denied) {
    if (vm) vm->ended_by_fx_denial = true;
    if (!frontendIsAether()) {
        runtimeError(vm, "VM Error: builtin '%s' denied by --deny/PSCAL_VM_DENY policy (effect mask 0x%x intersects denied 0x%x).",
                     builtin_name ? builtin_name : "?", (unsigned)fx_mask, (unsigned)denied);
        return;
    }
    static const struct { EffectMask bit; const char *flag; const char *what; const char *hint; } kClasses[] = {
        {FX_NET, "net", "network access", NULL},
        {FX_PROC, "proc", "using tasks and threads",
         "\nhint: to run your own functions in parallel, use `par { f(a); g(b); }`."},
        {FX_IO, "io", "input and output", NULL},
        {FX_CLOCK, "clock", "reading the clock and sleeping", NULL},
        {FX_RANDOM, "random", "random numbers", NULL},
        {FX_EXT, "ext", "native plugins", NULL},
        {FX_SYS, "sys", "reading the machine's hardware",
         "\nhint: `has_builtin(\"system\", \"system_info\")` is false in such a run; check it first and plan without the hardware."},
    };
    const char *flag = "?", *what = "it", *hint = NULL;
    for (size_t i = 0; i < sizeof(kClasses) / sizeof(kClasses[0]); i++) {
        if (fx_mask & denied & kClasses[i].bit) {
            flag = kClasses[i].flag;
            what = kClasses[i].what;
            hint = kClasses[i].hint;
            break;
        }
    }
    const char *shown = pscalAetherNameForBuiltin(builtin_name);
    runtimeError(vm, "[AETH-RUNTIME-DENIED] %s is denied by --deny %s in this run: %s is not allowed.%s",
                 shown ? shown : (builtin_name ? builtin_name : "?"), flag, what, hint ? hint : "");
}

/* A one-character Text that is not ASCII (a literal, or an element of a list of
 * them) is a wide char; a builtin that takes a Text wants a string, so
 * toon_has_key(n, "é") or file_exists("é") stopped, though the same Text in a
 * variable worked. Called before the fx gate, so a policy sees what the handler
 * sees (an Aether JSON battery, 2026-12-02). */
static void vmAetherWideCharArgToText(Value* arg) {
    if (!frontendIsAether()) return;
    char text[5];
    size_t len = encodeUtf8Codepoint((uint32_t)AS_CHAR(*arg), text);
    *arg = makeUnicodeStringLen(text, len);
}

/* VM 2.0 Phase 6 (Docs/pscal_vm2_plan.md §6.3): shared enforce/replay gate for
 * both builtin-call opcodes (CALL_BUILTIN_PROC and CALL_BUILTIN), called
 * right before the handler would otherwise run. pscalFxPolicyActive() is a
 * cheap check (no mutex, no per-id lookup) that short-circuits to INTERPRET_OK
 * with *out_mask left at FX_PURE when neither a deny-list nor record/replay
 * is active -- this is the "zero cost when no policy is set" path.
 *
 * On a denied builtin or a replay journal mismatch, calls runtimeError()
 * itself and returns INTERPRET_RUNTIME_ERROR; the caller still owns stack/arg
 * cleanup (identical to the existing "unknown builtin" error paths) since the
 * cleanup shape differs slightly between the two opcodes. On a successful
 * replay substitution, fills *out_result and sets *out_replayed so the caller
 * skips invoking the real handler. *out_mask is filled either way so the
 * caller can decide whether to journal the result after a live call. */
static InterpretResult vmApplyFxPolicy(VM* vm, int effective_id, const char* effective_name,
                                        int arg_count, Value* args,
                                        Value* out_result, bool* out_replayed, EffectMask* out_mask) {
    *out_replayed = false;
    *out_mask = FX_PURE;
    if (!pscalFxPolicyActive()) return INTERPRET_OK;

    EffectMask fx_mask = getVmBuiltinEffectMaskById(effective_id);
    *out_mask = fx_mask;
    if (fx_mask == FX_PURE) return INTERPRET_OK;

    EffectMask denied = pscalFxEffectiveDeniedMask();
    if ((denied & fx_mask) && !pscalFxBuiltinIsDenyExempt(getVmBuiltinNameById(effective_id))) {
        vmReportFxDenied(vm, effective_name, fx_mask, denied);
        return INTERPRET_RUNTIME_ERROR;
    }

    /* Denied above if the sandbox says so; otherwise a journal-exempt
     * builtin runs live and is not recorded (FX_PURE stops the caller's
     * pscalFxRecordCall). */
    if (pscalFxBuiltinIsJournalExempt(getVmBuiltinNameById(effective_id))) {
        *out_mask = FX_PURE;
        return INTERPRET_OK;
    }

    if (pscalFxReplayActive()) {
        char mismatch[256];
        PscalFxReplayOutcome outcome = pscalFxReplayCall(vm, effective_name ? effective_name : "?", arg_count, args,
                                                         out_result, mismatch, sizeof(mismatch));
        if (outcome == PSCAL_FX_REPLAY_MISMATCH) {
            runtimeError(vm, "VM Error: fx replay journal mismatch calling '%s': %s",
                         effective_name ? effective_name : "?", mismatch);
            return INTERPRET_RUNTIME_ERROR;
        }
        /* PSCAL_FX_REPLAY_RUN_LIVE: this call wasn't substitutable when
         * recorded (e.g. a file/handle writeback) -- leave *out_replayed
         * false so the caller invokes the real handler, exactly as happened
         * during recording. */
        *out_replayed = (outcome == PSCAL_FX_REPLAY_SUBSTITUTED);
    }
    return INTERPRET_OK;
}

// SET_INDIRECT through a byte address (BYTE_ARRAY_PTR_SENTINEL): an element
// of a packed array of bytes. Also GET_ELEMENT_ADDRESS's fused store.
static bool vmStoreByteThroughAddress(VM* vm, uint8_t* byte_target_addr, const Value* value_to_set) {
    if (byte_target_addr == NULL) {
        runtimeError(vm, "VM Error: Attempting to assign to a NULL byte address.");
        return false;
    }
    unsigned long long stored = 0;
    bool range_error = false;
    if (isRealType(VALUE_TYPE(*value_to_set))) {
        long double real_val = AS_REAL(*value_to_set);
        if (real_val < 0.0L) {
            range_error = true;
            stored = 0;
        } else if (real_val > (long double)UINT8_MAX) {
            range_error = true;
            stored = UINT8_MAX;
        } else {
            stored = (unsigned long long)real_val;
        }
    } else if (isIntlikeType(VALUE_TYPE(*value_to_set))) {
        long long val = AS_INTEGER(*value_to_set);
        if (val < 0 || val > 255) {
            range_error = true;
        }
        stored = (unsigned long long)(val & 0xFF);
    } else {
        runtimeError(vm, "VM Error: Type mismatch for byte assignment. Expected numeric type, got %s.",
                     varTypeToString(VALUE_TYPE(*value_to_set)));
        return false;
    }
    /* Pascal cuts the value to fit, silently as Free Pascal does; its
     * {$R+} checks are compiled in. */
    if (range_error && !frontendHasMachineArithmetic()) {
        runtimeWarning(vm, "Warning: Range check error assigning to BYTE.");
    }
    *byte_target_addr = (uint8_t)stored;
    return true;
}

// A pointer to a Pascal variant field (PointerObj.overlay_record), or to a
// byte or element of one, brings that field up to date with the other arms
// before it is read or written through.
static inline void vmPointerClaimOverlay(const Value* ptr) {
    if (VALUE_TYPE(*ptr) != TYPE_POINTER) return;
    PointerObj* po = PSCAL_VALUE_PTR(*ptr, PointerObj);
    if (po && po->overlay_record) pscalPointerOverlayClaim(po);
}

// The element address just pushed from `base` takes base's variant field.
static void vmPointerInheritOverlay(VM* vm, const Value* base) {
    PointerObj* bpo = PSCAL_VALUE_PTR(*base, PointerObj);
    if (!bpo || !bpo->overlay_record || vm->stackTop <= vm->stack) return;
    Value* top = vm->stackTop - 1;
    if (VALUE_TYPE(*top) != TYPE_POINTER) return;
    pscalPointerCopyOverlay(PSCAL_VALUE_PTR(*top, PointerObj), bpo);
}

static bool vmStoreThroughAddressImpl(VM* vm, Value* target_lvalue_ptr, AST* declaredTypeNode,
                                      bool have_resolved, AST* resolved, Value* value_to_set);

// SET_INDIRECT's store into an ordinary Value cell: the address's target
// `target_lvalue_ptr`, whose pointer carried `declaredTypeNode` (the target's
// declared type, a sentinel, or NULL). It may take over *value_to_set's
// payload (leaving it detached); the caller frees *value_to_set either way.
// Returns false after a runtime error that ends the instruction.
static bool vmStoreThroughAddress(VM* vm, Value* target_lvalue_ptr, AST* declaredTypeNode,
                                  Value* value_to_set) {
    return vmStoreThroughAddressImpl(vm, target_lvalue_ptr, declaredTypeNode, false, NULL, value_to_set);
}

bool vmStoreElement(VM* vm, ArrayObj* array, size_t index, const Value* value) {
    if (array->is_packed) return vmStoreByteThroughAddress(vm, &array->raw[index], value);
    Value given = makeCopyOfValue(value);   /* the store may keep a string it is given */
    const bool stored = vmStoreThroughAddress(vm, &array->elements[index], array->element_type_def, &given);
    freeValue(&given);
    return stored;
}

// Puts a letter into a char: a char itself, a text of one letter, a number. An
// empty text gives #0.
static bool vmStoreLetter(VM* vm, Value* target, const Value* value) {
    const char* to = varTypeToString(VALUE_TYPE(*target));
    const bool text = isPascalStringType(VALUE_TYPE(*value));
    int letter = 0;
    if (!valueLetter(value, &letter)) {
        if (VALUE_TYPE(*value) == TYPE_INTEGER) {
            letter = (int)VAL_INT(*value);
        } else if (text && AS_STRING(*value) && AS_STRING(*value)[0]) {
            runtimeError(vm, "Type mismatch: Cannot assign multi-character string to %s.", to);
            return false;
        } else if (!text) {
            runtimeError(vm, "Type mismatch: Cannot assign %s to %s.", varTypeToString(VALUE_TYPE(*value)), to);
            return false;
        }
    }
    SET_CHAR_VALUE(target, letter);
    return true;
}

// Puts a text, or one letter, into a string of fixed length: what has room.
// The buffer is written in place (addresses of its characters stay valid), so
// this variable has to be its only holder first: GET_* shares a StringObj by
// reference count, and a by-value parameter or a copy would change too.
static bool vmStoreFixedString(VM* vm, Value* target, const Value* value) {
    char letter[5];
    const char* text = valueText(value, letter);
    if (!text) {
        runtimeError(vm, "Type mismatch: Cannot assign %s to string.", varTypeToString(VALUE_TYPE(*value)));
        return false;
    }
    if (text == AS_STRING(*target)) return true; // s := s, or s := a parameter that shares it
    vmOwnCell(vm, target);
    size_t room = (size_t)STRING_MAX_LENGTH(*target);
    strncpy(AS_STRING(*target), text, room);
    AS_STRING(*target)[room] = '\0';
    return true;
}

// Pascal's `chars := s` and `chars := 'c'` (pascalStoreTextInCharArray).
static bool vmStoreTextInCharArray(VM* vm, Value* target, const Value* text, bool view) {
    if (isPascalStringType(VALUE_TYPE(*text))) {
        const char* s = AS_STRING(*text) ? AS_STRING(*text) : "";
        return pascalStoreTextInCharArray(vm, target, s, strlen(s), view);
    }
    if (VALUE_TYPE(*text) == TYPE_CHAR) {
        char c = (char)AS_CHAR(*text);
        return pascalStoreTextInCharArray(vm, target, &c, 1, view);
    }
    return false;
}

static bool vmIsNilDynamicArray(const Value* v) {
    return VALUE_TYPE(*v) == TYPE_ARRAY && frontendIsPascal() && ARRAY_IS_DYNAMIC(*v) && calculateArrayTotalSize(v) <= 0;
}

// Pascal: a static array of Char beside text in `+` or a comparison stands for
// the text it holds, and so do two of them. Puts strings in their places; false
// when the two are anything else.
static bool vmPascalCharArraysAsText(Value* a, Value* b) {
    if ((VALUE_TYPE(*a) != TYPE_ARRAY && VALUE_TYPE(*b) != TYPE_ARRAY) || !frontendIsPascal()) return false;
    Value* side[2] = { a, b };
    char* text[2] = { NULL, NULL };
    bool all = true;
    for (int k = 0; k < 2; k++) {
        VarType t = VALUE_TYPE(*side[k]);
        if (t == TYPE_ARRAY) text[k] = pascalCharArrayText(side[k]);
        if (!text[k] && !isPascalStringType(t) && !isPascalCharType(t)) all = false;
    }
    for (int k = 0; k < 2; k++) {
        if (all && text[k]) {
            freeValue(side[k]);
            *side[k] = makeString(text[k]);
        }
        free(text[k]);
    }
    return all;
}

// vmStoreThroughAddress, with the declared type already resolved when
// have_resolved (GET_ELEMENT_ADDRESS's fused store resolves it to decide).
static bool vmStoreThroughAddressImpl(VM* vm, Value* target_lvalue_ptr, AST* declaredTypeNode,
                                      bool have_resolved, AST* resolved, Value* value_to_set) {
    if (!target_lvalue_ptr) {
        runtimeError(vm, "VM Error: SET_INDIRECT called with a nil LValue pointer.");
        return false;
    }
    if (vmValueIsDisposed(target_lvalue_ptr)) {
        runtimeError(vm, "VM Error: Assignment through a dangling pointer (%s).", vmBadAddressReason(target_lvalue_ptr));
        return false;
    }

    /* Pascal: a static array of Char assigned to a string stands for the
     * text it holds (s := chars), and text assigned to one fills it. */
    if ((VALUE_TYPE(*value_to_set) == TYPE_ARRAY) != (VALUE_TYPE(*target_lvalue_ptr) == TYPE_ARRAY) &&
        frontendIsPascal()) {
        if (isPascalStringType(VALUE_TYPE(*target_lvalue_ptr))) {
            char *text = pascalCharArrayText(value_to_set);
            if (text) {
                freeValue(value_to_set);
                *value_to_set = makeString(text);
                free(text);
            }
        } else if (vmStoreTextInCharArray(vm, target_lvalue_ptr, value_to_set,
                                          declaredTypeNode == OWNED_POINTER_SENTINEL)) {
            return true;
        }
    }

    if (declaredTypeNode == OWNED_POINTER_SENTINEL) {
        // GET_ELEMENT_ADDRESS's row of a multi-dimensional
        // array (`m[1] := row`): a view whose storage is m's
        // (or, for an array of arrays, the row array itself).
        // It carries no declared type, and replacing the view
        // Value would drop the write, so copy the elements
        // through it.
        if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_ARRAY) {
            bool stored = VALUE_TYPE(*value_to_set) == TYPE_ARRAY &&
                          valueAssignArrayElementsInPlaceFor(vm, target_lvalue_ptr, value_to_set);
            if (!stored) {
                runtimeError(vm, "Runtime Error: Cannot assign %s to an array row of a different shape.",
                             VALUE_TYPE(*value_to_set) == TYPE_ARRAY ? "an array" : varTypeToString(VALUE_TYPE(*value_to_set)));
            }
            return stored;
        }
        declaredTypeNode = NULL;
    }
    AST* resolvedDeclaredType = have_resolved ? resolved : vmResolveTypeAlias(declaredTypeNode);
    VarType declaredType = vmDeclaredVarTypeOfResolved(resolvedDeclaredType);
    if (declaredType != TYPE_VOID) {
        bool needs_reset = false;
        if (declaredType == TYPE_POINTER) {
            if (VALUE_TYPE(*target_lvalue_ptr) != TYPE_POINTER) {
                needs_reset = true;
            }
        } else if (declaredType == TYPE_RECORD || declaredType == TYPE_ARRAY ||
                   declaredType == TYPE_STRING || declaredType == TYPE_ENUM ||
                   declaredType == TYPE_INTERFACE) {
            if (VALUE_TYPE(*target_lvalue_ptr) != declaredType) {
                needs_reset = true;
            }
        } else if (VALUE_TYPE(*target_lvalue_ptr) != declaredType) {
            needs_reset = true;
        }

        if (needs_reset) {
            freeValue(target_lvalue_ptr);
            *target_lvalue_ptr = makeValueForType(declaredType, resolvedDeclaredType, NULL);
        } else if (declaredType == TYPE_POINTER && resolvedDeclaredType &&
                   resolvedDeclaredType->type == AST_POINTER_TYPE &&
                   resolvedDeclaredType->right) {
            PTR_BASE_TYPE_NODE(*target_lvalue_ptr) = resolvedDeclaredType->right;
        }
    }

    // Same inline scalar type in and out: nothing below would convert it, and
    // replaceValueCell's own test for this case comes after every branch.
    if (VALUE_TYPE(*target_lvalue_ptr) == VALUE_TYPE(*value_to_set) &&
        vmTypeIsInlineScalar(VALUE_TYPE(*value_to_set))) {
        __atomic_store_n(&target_lvalue_ptr->bits, value_to_set->bits, __ATOMIC_RELAXED);
        return true;
    }

    // (Your existing logic for handling fixed-length strings, pointers, reals, etc. goes here)
    // Dynamic-string targets get a whole new Value installed
    // through replaceValueCell, never a free-then-rebuild of
    // the cell in place: another thread copying this cell
    // (copyValueForStack, under value_cell_mutex) could
    // otherwise retain the StringObj just freed here.
    if (isPascalStringType(VALUE_TYPE(*target_lvalue_ptr)) && STRING_MAX_LENGTH(*target_lvalue_ptr) <= 0) {
        if (VALUE_TYPE(*value_to_set) == TYPE_CHAR || VALUE_TYPE(*value_to_set) == TYPE_WIDECHAR) {
            /* An Aether Text counts characters, whatever the cell held before:
             * a list literal of plain letters has TYPE_STRING cells, and a
             * value with an accent or an emoji stored into one was then
             * indexed, measured and sliced by bytes (2026-12-02). */
            VarType destType = (frontendIsAether() ||
                                VALUE_TYPE(*target_lvalue_ptr) == TYPE_UNICODE_STRING)
                                   ? TYPE_UNICODE_STRING
                                   : TYPE_STRING;
            char encoded[5] = {0};
            size_t encoded_len = 0;
            if (VALUE_TYPE(*value_to_set) == TYPE_CHAR) {
                encoded[0] = (char)AS_CHAR(*value_to_set);
                encoded_len = 1;
            } else {
                encoded_len = encodeUtf8Codepoint((uint32_t)AS_CHAR(*value_to_set), encoded);
            }
            Value replacement = (destType == TYPE_UNICODE_STRING)
                                    ? makeUnicodeStringLen(encoded, encoded_len)
                                    : makeStringLen(encoded, encoded_len);
            replaceValueCell(target_lvalue_ptr, replacement, NULL);
        } else if (isPascalStringType(VALUE_TYPE(*value_to_set)) && AS_STRING(*value_to_set)) {
            VarType destType = frontendIsAether() ? TYPE_UNICODE_STRING
                                                  : VALUE_TYPE(*target_lvalue_ptr);
            StringObj *src_s = PSCAL_VALUE_PTR((*value_to_set), StringObj);
            Value replacement;
            if (src_s->max_length > 0) {
                /* A string[N] source's StringObj is still that
                 * variable's own fixed buffer (GET_* shares it
                 * by reference count). Taking it over would
                 * share the buffer with the target and strip
                 * its length cap, so copy the text into a
                 * fresh dynamic string instead. */
                replacement = (destType == TYPE_UNICODE_STRING)
                                  ? makeUnicodeString(AS_STRING(*value_to_set))
                                  : makeString(AS_STRING(*value_to_set));
            } else {
                /* Optimization: take over the temporary's
                 * whole (dynamic) StringObj reference rather
                 * than copying its buffer. */
                pscalValueSetHeapPtrBits(value_to_set, NULL); /* Prevent double-free */
                replacement = makeVoid();
                SET_VALUE_TYPE(&replacement, destType);
                pscalValueSetHeapPtrBits(&replacement, src_s);
            }
            replaceValueCell(target_lvalue_ptr, replacement, NULL);
        } else {
            runtimeError(vm, "Type mismatch: Cannot assign this type to a dynamic string.");
        }
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_STRING && STRING_MAX_LENGTH(*target_lvalue_ptr) > 0) {
        vmStoreFixedString(vm, target_lvalue_ptr, value_to_set);
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_POINTER && (VALUE_TYPE(*value_to_set) == TYPE_POINTER || VALUE_TYPE(*value_to_set) == TYPE_NIL)) {
        if (VALUE_TYPE(*value_to_set) == TYPE_NIL) {
            // Preserve base type when assigning nil
            AS_POINTER(*target_lvalue_ptr) = NULL;
            PointerObj* nil_po = PSCAL_VALUE_PTR(*target_lvalue_ptr, PointerObj);
            if (nil_po && nil_po->retained_array) {
                ArrayObj* old = nil_po->retained_array;
                nil_po->retained_array = NULL;
                pscalPointerReleaseArray(old);
            }
            pscalPointerReleaseOverlay(nil_po);
            if (nil_po && nil_po->retained_string) {
                StringObj* old_str = nil_po->retained_string;
                nil_po->retained_string = NULL;
                nil_po->string_index = 0;
                pscalStorageUnpin(&old_str->header);
            }
        } else {
            /* The variable's own pointer type, before the address replaces it:
             * a byte address stored in a ^Word (Free Pascal's untyped @, or a
             * PWord(...) cast) reads and writes Words over those bytes. */
            AST* declared_before = PTR_BASE_TYPE_NODE(*target_lvalue_ptr);
            uint8_t view_before = 0;
            {
                PointerObj* dpo = PSCAL_VALUE_PTR(*target_lvalue_ptr, PointerObj);
                view_before = dpo ? dpo->view_type : 0;
            }
            AS_POINTER(*target_lvalue_ptr) = AS_POINTER(*value_to_set);
            {
                PointerObj* dpo = PSCAL_VALUE_PTR(*target_lvalue_ptr, PointerObj);
                PointerObj* spo = PSCAL_VALUE_PTR(*value_to_set, PointerObj);
                if (dpo && spo && dpo != spo) {
                    uint8_t view = spo->view_type;
                    if (!view && (vmIsStringBytePointer(value_to_set) || vmPointerToRawByte(value_to_set))) {
                        if (declared_before && !isPointerSentinel(declared_before)) {
                            VarType vt = vmDeclaredViewType(declared_before);
                            if (vt != TYPE_UNKNOWN) view = (uint8_t)vt;
                        } else if (isPointerSentinel(declared_before)) {
                            view = view_before;
                        }
                    }
                    dpo->view_type = view;
                }
            }
            /* p := @Bytes[k] where p is a pointer to an array type of bytes
             * (^packed array of Byte): p keeps its array type, so p^[i] views
             * the bytes from element k on (vmPointerArrayViewFits checks the
             * view stays inside Bytes). */
            AST* keep_base = NULL;
            if (PTR_BASE_TYPE_NODE(*value_to_set) == BYTE_ARRAY_PTR_SENTINEL) {
                AST* declared_base = PTR_BASE_TYPE_NODE(*target_lvalue_ptr);
                if (declared_base && !isPointerSentinel(declared_base)) {
                    declared_base = vmResolveTypeAlias(declared_base);
                }
                if (declared_base && !isPointerSentinel(declared_base) &&
                    declared_base->type == AST_ARRAY_TYPE &&
                    isPackedByteElementType(vmResolveArrayElementType(declared_base))) {
                    keep_base = declared_base;
                }
            }
            if (keep_base) {
                PTR_BASE_TYPE_NODE(*target_lvalue_ptr) = keep_base;
            } else if (PTR_BASE_TYPE_NODE(*value_to_set)) {
                PTR_BASE_TYPE_NODE(*target_lvalue_ptr) = PTR_BASE_TYPE_NODE(*value_to_set);
            } else if (isPointerSentinel(PTR_BASE_TYPE_NODE(*target_lvalue_ptr))) {
                /* The variable last held a character or byte address (a
                 * PChar into a string); this one is to a Value. */
                PTR_BASE_TYPE_NODE(*target_lvalue_ptr) = NULL;
            }
            /* p := @a[k] into a pointer variable: the dynamic array the
             * address is in goes with it, so p keeps it alive (and p[i] can
             * index it); the array p kept before is let go. */
            PointerObj* dst_po = PSCAL_VALUE_PTR(*target_lvalue_ptr, PointerObj);
            PointerObj* src_po = PSCAL_VALUE_PTR(*value_to_set, PointerObj);
            if (dst_po && src_po) {
                dst_po->inside_element = src_po->inside_element;
                dst_po->extent = src_po->extent;
                dst_po->extent_known = src_po->extent_known;
            }
            if (dst_po && src_po && dst_po != src_po && dst_po->retained_array != src_po->retained_array) {
                ArrayObj* old = dst_po->retained_array;
                pscalPointerRetainArray(src_po->retained_array);
                dst_po->retained_array = src_po->retained_array;
                pscalPointerReleaseArray(old);
            }
            /* A variant field's address brings the record it pins. */
            if (dst_po && src_po && dst_po != src_po) {
                pscalPointerCopyOverlay(dst_po, src_po);
            }
            /* A character pointer (a PChar into a string) brings the string
             * it pins and its place in it. */
            if (dst_po && src_po && dst_po != src_po) {
                StringObj* old_str = dst_po->retained_string;
                if (src_po->retained_string) pscalStoragePin(&src_po->retained_string->header);
                dst_po->retained_string = src_po->retained_string;
                dst_po->string_index = src_po->string_index;
                dst_po->string_index_is_codepoint = src_po->string_index_is_codepoint;
                if (old_str) pscalStorageUnpin(&old_str->header);
            }
        }
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_CURRENCY && IS_NUMERIC(*value_to_set)) {
        if (!vmStoreCurrency(vm, target_lvalue_ptr, value_to_set)) return false;
    }
    else if (isRealType(VALUE_TYPE(*target_lvalue_ptr)) &&
             (isRealType(VALUE_TYPE(*value_to_set)) || isIntlikeType(VALUE_TYPE(*value_to_set)))) {
        setRealFrom(target_lvalue_ptr, *value_to_set);
    }
    else if (isIntlikeType(VALUE_TYPE(*target_lvalue_ptr)) && isRealType(VALUE_TYPE(*value_to_set))) {
        assignRealToIntChecked(vm, target_lvalue_ptr, AS_REAL(*value_to_set));
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_BYTE && VALUE_TYPE(*value_to_set) == TYPE_INTEGER) {
        if ((VAL_INT(*value_to_set) < 0 || VAL_INT(*value_to_set) > 255) && !frontendHasMachineArithmetic()) {
            runtimeWarning(vm, "Warning: Range check error assigning INTEGER %lld to BYTE.", VAL_INT(*value_to_set));
        }
        SET_INT_VALUE(target_lvalue_ptr, VAL_INT(*value_to_set) & 0xFF);
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_WORD && VALUE_TYPE(*value_to_set) == TYPE_INTEGER) {
        if ((VAL_INT(*value_to_set) < 0 || VAL_INT(*value_to_set) > 65535) && !frontendHasMachineArithmetic()) {
            runtimeWarning(vm, "Warning: Range check error assigning INTEGER %lld to WORD.", VAL_INT(*value_to_set));
        }
        SET_INT_VALUE(target_lvalue_ptr, VAL_INT(*value_to_set) & 0xFFFF);
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_INTEGER &&
             (VALUE_TYPE(*value_to_set) == TYPE_BYTE || VALUE_TYPE(*value_to_set) == TYPE_WORD || VALUE_TYPE(*value_to_set) == TYPE_BOOLEAN)) {
        SET_INT_VALUE(target_lvalue_ptr, VAL_INT(*value_to_set));
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_INTEGER && VALUE_TYPE(*value_to_set) == TYPE_CHAR) {
        SET_INT_VALUE(target_lvalue_ptr, (long long)AS_CHAR(*value_to_set));
    }
    else if (isIntlikeType(VALUE_TYPE(*target_lvalue_ptr)) && isIntlikeType(VALUE_TYPE(*value_to_set)) &&
             VALUE_TYPE(*target_lvalue_ptr) != VALUE_TYPE(*value_to_set)) {
        /* Catch-all for int-like-to-int-like assignments not
         * handled by a more specific branch above (notably
         * TYPE_INT64/TYPE_UINT64 targets, which have no
         * dedicated branch here). Without this, execution
         * falls through to the generic "replace the whole
         * cell" branch at the bottom of this if-chain, which
         * blindly copies value_to_set's OWN type onto the
         * target -- clobbering a declared int64/uint64
         * variable down to whatever narrower type the RHS
         * literal/expression happened to be (e.g. `sum := 0`
         * on an int64 `sum` silently downgraded it to
         * TYPE_INT32). SET_INT_VALUE preserves the target's
         * existing declared width instead. */
        SET_INT_VALUE(target_lvalue_ptr, AS_INTEGER(*value_to_set));
    }
    else if (isPascalCharType(VALUE_TYPE(*target_lvalue_ptr))) {
        vmStoreLetter(vm, target_lvalue_ptr, value_to_set);
    }
    else if (VALUE_TYPE(*target_lvalue_ptr) == TYPE_ENUM &&
             isIntegerFamilyType(VALUE_TYPE(*value_to_set))) {
        /* An integer stored into an enum variable: what a
         * Pascal cast `e := T(k)` compiles to, since the cast
         * itself emits no conversion. Replacing the whole
         * cell made `e` an INTEGER that no longer compared
         * with T's members ("Operands not comparable");
         * keep the enum type and store the ordinal. */
        long long ordinal = asI64(*value_to_set);
        Type* meta = ENUM_META(*target_lvalue_ptr);
        const char* enum_name = AS_ENUM(*target_lvalue_ptr).enum_name;
        if (meta ? (ordinal < 0 || ordinal >= meta->member_count)
                 : (ordinal < INT32_MIN || ordinal > INT32_MAX)) {
            runtimeError(vm, "Runtime Error: Enum '%s' out of range (ordinal %lld).",
                         enum_name ? enum_name : "<anon>", ordinal);
            return false;
        }
        Value replacement = makeEnum(enum_name, (int)ordinal);
        ENUM_META(replacement) = meta;
        ENUM_TYPE_DEF(replacement) = ENUM_TYPE_DEF(*target_lvalue_ptr);
        replaceValueCell(target_lvalue_ptr, replacement, NULL);
    }
    else {
        // VM 2.0 Phase 4i: target_lvalue_ptr's type is never
        // TYPE_POINTER at this point (that case is handled
        // by the branch above) -- guard anyway rather than
        // rely on that invariant holding forever, since
        // PTR_BASE_TYPE_NODE now requires it.
        AST* preserved_base = (VALUE_TYPE(*target_lvalue_ptr) == TYPE_POINTER)
                                   ? PTR_BASE_TYPE_NODE(*target_lvalue_ptr)
                                   : NULL;
        if (VALUE_TYPE(*value_to_set) == TYPE_MEMORYSTREAM) {
            /* Transfer ownership of the MStream pointer without freeing it
             * when the temporary value is cleaned up below. */
            Value replacement = (*value_to_set);
            replaceValueCell(target_lvalue_ptr, replacement, preserved_base);
            pscalValueSetHeapPtrBits(value_to_set, NULL);
            // Detached the alias above without updating .bits
            // (VM 2.0 Phase 4i checkpoint 3b) -- value_to_set
            // is freeValue'd a few lines down and would
            // otherwise abort on a stale non-NULL pointer tag.
            pscalValueSetHeapPtrBits(value_to_set, NULL);
        } else if (VALUE_TYPE(*value_to_set) == TYPE_SET && PSCAL_VALUE_PTR(*value_to_set, SetObj)) {
            // A set is never changed in place (every operation makes a new
            // one), so the variable shares the one stored, as the stack
            // shares a variable's when it is read.
            Value replacement = *value_to_set;
            pscalObjRetain(&PSCAL_VALUE_PTR(replacement, SetObj)->header);
            replaceValueCell(target_lvalue_ptr, replacement, preserved_base);
        } else if (vmOwnTarget(vm, target_lvalue_ptr, value_to_set),
                   !valueAssignAggregateInPlaceFor(vm, target_lvalue_ptr, value_to_set)) {
            // (A record or static array assigned over one of
            // the same shape was instead copied into the
            // target's own storage just now: Pascal keeps a
            // variable's storage across `r := r2`, and VAR
            // parameters may point into it.)
            Value replacement = makeCopyOfValue(value_to_set);
            replaceValueCell(target_lvalue_ptr, replacement, preserved_base);
        }
    }
    return true;
}

// --- Main Interpretation Loop ---
/* Aether: character `index` of a Text that an element read found where the compiler
 * knew no type (`split(t, ",")[0][0]`, `[["ab"]][0][0][1]`). Pushes it and returns true,
 * or reports the bounds error GET_CHAR_FROM_STRING reports and returns false. */
static bool vmPushTextCharacter(VM* vm, const Value* text, long long index) {
    if (isPascalCharType(VALUE_TYPE(*text))) {
        if (index != 0) {
            runtimeError(vm, "Runtime Error: String index %lld out of bounds for UnicodeString length %zu.",
                         index, (size_t)1);
            return false;
        }
        push(vm, makeWideChar(VALUE_TYPE(*text) == TYPE_CHAR ? (int)(unsigned char)AS_CHAR(*text) : (int)AS_CHAR(*text)));
        return true;
    }
    const char* str = AS_STRING(*text) ? AS_STRING(*text) : "";
    size_t len = strlen(str);
    bool ascii = utf8IsAscii(str, len);
    size_t count = ascii ? len : utf8CodepointCount(str, len);
    if (index < 0 || (size_t)index >= count) {
        runtimeError(vm, "Runtime Error: String index %lld out of bounds for UnicodeString length %zu.", index, count);
        return false;
    }
    if (ascii) {
        push(vm, makeWideChar((int)(unsigned char)str[index]));
        return true;
    }
    size_t offset = utf8ByteOffsetForCodepointIndex(str, len, (size_t)index);
    uint32_t codepoint = 0;
    size_t advance = 0;
    if (!decodeUtf8Codepoint(str + offset, len - offset, &codepoint, &advance)) {
        runtimeError(vm, "VM Error: Failed to decode UnicodeString character.");
        return false;
    }
    push(vm, makeWideChar((int)codepoint));
    return true;
}

// The address of a local or global cell, for an opcode that indexes through
// it at once and lets it go (true when the next opcode is one): the VM's own
// borrowed_cell_address, so no PointerObj is made and freed per access.
// Never for anything that could keep the address, or copy it to the stack
// to outlive the next instruction: the next use refills the same object.
static inline bool vmNextOpIndexesCell(VM* vm, bool opcode_profile_enabled) {
    if (vm->opt_disabled || opcode_profile_enabled || vm->trace_head_instructions > 0) return false;
    if (vm->ip >= vm->chunk->code + vm->chunk->count) return false;
    uint8_t next = vm->ip[0];
    return next == LOAD_ELEMENT_VALUE || next == GET_ELEMENT_ADDRESS || next == GET_INDIRECT ||
           next == LOAD_ELEMENT_VALUE_CONST || next == GET_ELEMENT_ADDRESS_CONST;
}

static inline Value vmBorrowedCellAddress(VM* vm, Value* cell) {
    PointerObj* po = &vm->borrowed_cell_address;
    memset(po, 0, sizeof(*po));
    pscalObjHeaderInit(&po->header, TYPE_POINTER);
    atomic_store_explicit(&po->header.refcount, 1u << 30, memory_order_relaxed);
    po->address = cell;
    Value v;
    memset(&v, 0, sizeof(v));
    v.type = TYPE_POINTER;
    pscalValueSetHeapPtrBits(&v, po);
    return v;
}

// `name` is `lower` (all lowercase ASCII) in any case. strcasecmp follows the
// locale, which costs more than the call it guards.
static inline bool vmAsciiNameIs(const char* name, const char* lower) {
    for (; *lower; name++, lower++) {
        char c = *name;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != *lower) return false;
    }
    return *name == '\0';
}

// CALL_BUILTIN_PROC of Inc (1) or Dec (-1) that the shortcuts may run in
// place: the id and the compiled name agree, it takes no lock and no effect
// policy applies to it. 0 otherwise.
static int vmIncDecBuiltinKind(VM* vm, uint16_t builtin_id, uint16_t name_const_idx) {
    if (name_const_idx >= vm->chunk->constants_count) return 0;
    const Value* name_val = &vm->chunk->constants[name_const_idx];
    if (VALUE_TYPE(*name_val) != TYPE_STRING || !AS_STRING(*name_val)) return 0;
    const char* name = AS_STRING(*name_val);
    int want = vmAsciiNameIs(name, "inc") ? 1 : vmAsciiNameIs(name, "dec") ? -1 : 0;
    if (!want) return 0;
    int e = want > 0 ? 0 : 1;
    if (vm->incdec_cache_id[e] != (int)builtin_id + 1) {
        // The handler, lock and effect mask of an id never change once it
        // is registered: look them up once.
        VmBuiltinFn fn = getVmBuiltinHandlerById((int)builtin_id);
        if (fn != (want > 0 ? vmBuiltinInc : vmBuiltinDec) ||
            vmBuiltinNeedsRunLock((int)builtin_id, name)) {
            return 0;
        }
        vm->incdec_cache_pure[e] = getVmBuiltinEffectMaskById((int)builtin_id) == FX_PURE;
        vm->incdec_cache_kind[e] = (signed char)want;
        vm->incdec_cache_id[e] = (int)builtin_id + 1;
    }
    if (!vm->incdec_cache_pure[e] && pscalFxPolicyActive()) return 0;
    return vm->incdec_cache_kind[e];
}

// vmIncDecValueFast for a plain integer amount (NULL for 1), inline; any
// other amount goes to it.
static inline bool vmIncDecValueInline(Value* target, const Value* amount, bool is_dec) {
    switch (VALUE_TYPE(*target)) {
        case TYPE_INTEGER:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
            break;
        default:
            return false;
    }
    long long delta = 1;
    if (amount) {
        if (!isIntegerFamilyType(VALUE_TYPE(*amount))) return vmIncDecValueFast(target, amount, is_dec);
        delta = AS_INTEGER(*amount);
    }
    SET_INT_VALUE(target, is_dec ? VAL_INT(*target) - delta : VAL_INT(*target) + delta);
    return true;
}

// GET_LOCAL_ADDRESS s followed by CALL_BUILTIN_PROC inc/dec (1 argument), or
// by GET_LOCAL t, PUSH_IMMEDIATE_INT8 n or CONST_1 and then the call (2): runs
// the call on the slot and returns true, or returns false, having changed
// nothing, so the plain path runs it.
static bool vmFuseLocalIncDec(VM* vm, CallFrame* frame, Value* target) {
    const uint8_t* at = vm->ip;
    const uint8_t* end = vm->chunk->code + vm->chunk->count;
    if (at >= end) return false;
    Value imm;
    const Value* amount = NULL;
    size_t pre = 0;
    uint8_t argc = 1;
    if (at[0] == GET_LOCAL) {
        if (at + 2 > end || !vmLocalSlotInFrameQuiet(vm, at[1], 1)) return false;
        amount = &frame->slots[at[1]];
        pre = 2;
        argc = 2;
    } else if (at[0] == PUSH_IMMEDIATE_INT8) {
        if (at + 2 > end) return false;
        uint8_t raw = at[1];
        imm = makeInt((raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL));
        amount = &imm;
        pre = 2;
        argc = 2;
    } else if (at[0] == CONST_1) {
        imm = makeInt(1);
        amount = &imm;
        pre = 1;
        argc = 2;
    }
    const uint8_t* call = at + pre;
    if (call + 6 > end || call[0] != CALL_BUILTIN_PROC || call[5] != argc) return false;
    uint16_t builtin_id = (uint16_t)((call[1] << 8) | call[2]);
    uint16_t name_idx = (uint16_t)((call[3] << 8) | call[4]);
    int kind = vmIncDecBuiltinKind(vm, builtin_id, name_idx);
    if (!kind || !vmIncDecValueInline(target, amount, kind < 0)) return false;
    vm->lastInstruction = (uint8_t*)call;
    vm->ip = (uint8_t*)call + 6;
    return true;
}

// GET_ELEMENT_ADDRESS's fused store: an element whose SET_INDIRECT would go
// straight to vmStoreThroughAddress (an inline scalar, not an array view or a
// sentinel-typed address).
// *resolved_out gets the resolved type, for vmFusedElementStore.
// vmResolveTypeAlias for the fused stores, remembered per type node while
// the type tables stay the same (lookupTypeCached's rule): a field store
// otherwise looks its declared type up by name every time.
typedef struct {
    AST* node;
    AST* resolved;
    uint64_t generation;
    TypeEntry* head;
} VmAliasMemo;
static _Thread_local VmAliasMemo vm_alias_memo[16];

static AST* vmResolveTypeAliasMemo(AST* node) {
    if (gPscalOptDisabled) return vmResolveTypeAlias(node);
    uintptr_t h = (uintptr_t)node >> 4;
    h ^= h >> 5;
    VmAliasMemo* m = &vm_alias_memo[h & 15];
    uint64_t generation = pscalTypeTablesGeneration();
    if (m->node == node && m->generation == generation && m->head == type_table) return m->resolved;
    AST* resolved = vmResolveTypeAlias(node);
    m->node = node;
    m->resolved = resolved;
    m->generation = generation;
    m->head = type_table;
    return resolved;
}

static bool vmFusedStoreScalarElement(const Value* element, AST* element_base_type, AST** resolved_out) {
    VarType t = VALUE_TYPE(*element);
    *resolved_out = NULL;
    if (!(isIntlikeType(t) || isRealType(t) || t == TYPE_BOOLEAN || t == TYPE_CHAR)) return false;
    if (!element_base_type) return true;
    if (isPointerSentinel(element_base_type)) return false;
    // An array type would make the address a view (vmPointerArrayViewType).
    AST* resolved = vmResolveTypeAliasMemo(element_base_type);
    *resolved_out = resolved;
    return !resolved || resolved->type != AST_ARRAY_TYPE;
}

// Runs the SWAP; SET_INDIRECT that follow GET_ELEMENT_ADDRESS (vm->ip points
// at the SWAP) against the element's storage: `element` with its declared
// type, or a packed byte. Same checks, messages and location as SET_INDIRECT.
static bool vmFusedElementStore(VM* vm, Value* element, uint8_t* byte_addr, AST* element_base_type,
                                AST* resolved_type) {
    vm->lastInstruction = vm->ip + 1;
    vm->ip += 2;
    Value value_to_set = pop(vm);
    bool ok = true;
    if (!vmPasExceptionPending(vm)) {
        ok = element ? vmStoreThroughAddressImpl(vm, element, element_base_type, true, resolved_type, &value_to_set)
                     : vmStoreByteThroughAddress(vm, byte_addr, &value_to_set);
    }
    VM_FREE_TEMP(&value_to_set);
    return ok;
}

// GET_LOCAL's shortcut (see there): runs the field opcode at vm->ip with
// `local`, a pointer slot, as its base, and returns true; or returns false,
// having changed nothing, when the next opcode is not a field access or the
// access would fail, so the plain path runs it and reports the error.
static bool vmFuseLocalPointerField(VM* vm, Value* local) {
    const uint8_t* op_at = vm->ip;
    const uint8_t* code_end = vm->chunk->code + vm->chunk->count;
    if (op_at >= code_end) {
        return false;
    }
    uint8_t op = op_at[0];
    bool wide = (op == GET_FIELD_ADDRESS16 || op == LOAD_FIELD_VALUE_BY_NAME16);
    bool load = (op == LOAD_FIELD_VALUE_BY_NAME || op == LOAD_FIELD_VALUE_BY_NAME16);
    if (!wide && !load && op != GET_FIELD_ADDRESS) {
        return false;
    }
    size_t len = wide ? 3 : 2;
    if (op_at + len > code_end) {
        return false;
    }
    uint16_t name_idx = wide ? (uint16_t)((op_at[1] << 8) | op_at[2]) : op_at[1];
    if (name_idx >= (uint16_t)vm->chunk->constants_count ||
        VALUE_TYPE(vm->chunk->constants[name_idx]) != TYPE_STRING) {
        return false;
    }
    const char* field_name = AS_STRING(vm->chunk->constants[name_idx]);
    if (!field_name) {
        return false;
    }
    bool invalid_type = false;
    Value* record_struct_ptr = resolveRecord(local, &invalid_type);
    if (invalid_type || !record_struct_ptr || VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
        return false;
    }
    if (!load) {
        // As GET_FIELD_ADDRESS: unshare the record before handing out an
        // address into it.
        vmOwnCell(vm, record_struct_ptr);
    }
    FieldValue* current = vmFindRecordField(vm, record_struct_ptr, field_name, name_idx);
    if (!current) {
        return false;
    }
    vm->lastInstruction = (uint8_t*)op_at;
    vm->ip = (uint8_t*)op_at + len;
    if (load) {
        vmPushFieldStorageValue(vm, fieldValueStorage(current));
    } else {
        ArrayObj* owner = vmRetainPointerOwner(local);
        push(vm, makeFieldAddressPointer(current, current->type_def, owner));
    }
    return true;
}

// ---- Load-time fused instructions (opcodes.def, "Load-time fused") ----
//
// vmFuseChunk rewrites the first opcode byte of each matching run once per
// chunk; the handlers in interpretBytecode take the common integer case in
// one dispatch with no operand stack traffic, and otherwise resume the run
// as its first instruction (fused_fallback), so its result is the unfused
// one in every case.

enum { VM_FX_LOCAL, VM_FX_CONST, VM_FX_CONST16, VM_FX_ONE, VM_FX_IMM8 };

// Bytes taken by the run's second instruction, or 0 when it is not one a
// fused form takes.
static int vmFusedXLength(uint8_t op) {
    switch (op) {
        case GET_LOCAL:           return 2;
        case CONSTANT:            return 2;
        case CONSTANT16:          return 3;
        case CONST_1:             return 1;
        case PUSH_IMMEDIATE_INT8: return 2;
        default:                  return 0;
    }
}

static uint8_t vmFusedBase(uint8_t op, uint8_t local, uint8_t konst, uint8_t konst16,
                           uint8_t one, uint8_t imm8) {
    switch (op) {
        case GET_LOCAL:  return local;
        case CONSTANT:   return konst;
        case CONSTANT16: return konst16;
        case CONST_1:    return one;
        default:         return imm8;
    }
}

static inline bool vmFusedIsCompare(uint8_t op) {
    return op == EQUAL || op == NOT_EQUAL || op == GREATER || op == GREATER_EQUAL ||
           op == LESS || op == LESS_EQUAL;
}

static inline bool vmFusedIsArith(uint8_t op) {
    return op == ADD || op == SUBTRACT || op == MULTIPLY || op == DIVIDE || op == INT_DIV || op == MOD;
}

// The element forms' array base and what they do (vmFuseChunk, vmFusedElementImpl).
enum { VM_FE_LOCAL, VM_FE_GLOBAL, VM_FE_PTR };       // the array's base
enum { VM_FE_LOAD, VM_FE_STORE, VM_FE_FIELD_LOAD, VM_FE_FIELD_STORE, VM_FE_FIELD_ADDR };

// Called once per chunk, before its code is protected and before any of it
// runs. Runs never overlap: after one is fused the walk continues past its
// end, so every byte after a run's first is still the original code.
// The length of a FIELD_ELEM_* run starting at pc (GET_LOCAL[_ADDRESS] s;
// GET_FIELD_ADDRESS[16] f; then LOAD_ELEMENT_VALUE 1, or GET_ELEMENT_ADDRESS 1;
// SWAP; SET_INDIRECT), or 0.
static int vmFieldElemRun(const uint8_t* code, int pc, int n) {
    int e = pc + 2 + (code[pc + 2] == GET_FIELD_ADDRESS ? 2 : 3);
    if (e + 2 <= n && code[e] == LOAD_ELEMENT_VALUE && code[e + 1] == 1) return e + 2 - pc;
    if (e + 4 <= n && code[e] == GET_ELEMENT_ADDRESS && code[e + 1] == 1 && code[e + 2] == SWAP &&
        code[e + 3] == SET_INDIRECT) {
        return e + 4 - pc;
    }
    return 0;
}

// `run_out` (may be NULL; chunk->count entries) gets each fused run's
// length at its first byte: translated programs need where a run ends.
static void vmFuseChunkRuns(BytecodeChunk* chunk, int* run_out) {
    if (!chunk || !chunk->code || chunk->count <= 0 || chunk->code_is_mapped) return;
    uint8_t* code = chunk->code;
    const int n = chunk->count;
    int pc = 0;
    while (pc < n) {
        int len = getInstructionLength(chunk, pc);
        if (len <= 0) return;
        uint8_t op = code[pc];
        int run = 0;
        uint8_t fused = 0;
        if (op == GET_LOCAL && pc + 2 < n) {
            // a[i] / a[i, j] read or store, or a field of that element: the
            // array in a local or global (by address) or a pointer local.
            for (int shape = 0; shape < 4 && run == 0; shape++) {
                int nidx = (shape & 1) ? 2 : 1;
                int base = (shape & 2) ? VM_FE_PTR : -1;
                int k = pc + 2 * nidx;              // the base instruction
                if (k + 2 > n) break;
                bool idx_ok = nidx == 1 || code[pc + 2] == GET_LOCAL;
                if (!idx_ok) continue;
                if (base == VM_FE_PTR) {
                    if (code[k] != GET_LOCAL) continue;
                } else if (code[k] == GET_LOCAL_ADDRESS) {
                    base = VM_FE_LOCAL;
                } else if (code[k] == GET_GSLOT_ADDRESS) {
                    base = VM_FE_GLOBAL;
                } else {
                    continue;
                }
                int e = k + (base == VM_FE_GLOBAL ? 3 : 2);
                if (e + 2 > n || code[e + 1] != nidx) continue;
                static const uint8_t forms[3][5] = {
                    {ELEMENT_LOAD_LOCAL, ELEMENT_STORE_LOCAL, ELEMFIELD_LOAD_LOCAL, ELEMFIELD_STORE_LOCAL,
                     ELEMFIELD_ADDR_LOCAL},
                    {ELEMENT_LOAD_GLOBAL, ELEMENT_STORE_GLOBAL, ELEMFIELD_LOAD_GLOBAL, ELEMFIELD_STORE_GLOBAL,
                     ELEMFIELD_ADDR_GLOBAL},
                    {ELEMENT_LOAD_PTR, ELEMENT_STORE_PTR, ELEMFIELD_LOAD_PTR, ELEMFIELD_STORE_PTR,
                     ELEMFIELD_ADDR_PTR}};
                int f = e + 2;                      // after the element opcode
                if (code[e] == LOAD_ELEMENT_VALUE) {
                    fused = forms[base][VM_FE_LOAD];
                    run = f - pc;
                } else if (code[e] == GET_ELEMENT_ADDRESS && f + 2 <= n) {
                    uint8_t fo = code[f];
                    int flen = (fo == LOAD_FIELD_VALUE_BY_NAME16 || fo == GET_FIELD_ADDRESS16) ? 3 : 2;
                    if (code[f] == SWAP && code[f + 1] == SET_INDIRECT) {
                        fused = forms[base][VM_FE_STORE];
                        run = f + 2 - pc;
                    } else if ((fo == LOAD_FIELD_VALUE_BY_NAME || fo == LOAD_FIELD_VALUE_BY_NAME16) &&
                               f + flen <= n) {
                        fused = forms[base][VM_FE_FIELD_LOAD];
                        run = f + flen - pc;
                    } else if ((fo == GET_FIELD_ADDRESS || fo == GET_FIELD_ADDRESS16) && f + flen + 2 <= n &&
                               code[f + flen] == SWAP && code[f + flen + 1] == SET_INDIRECT) {
                        fused = forms[base][VM_FE_FIELD_STORE];
                        run = f + flen + 2 - pc;
                    } else if ((fo == GET_FIELD_ADDRESS || fo == GET_FIELD_ADDRESS16) && f + flen <= n) {
                        fused = forms[base][VM_FE_FIELD_ADDR];
                        run = f + flen - pc;
                    }
                }
            }
        }
        if (run == 0 && op == GET_LOCAL && pc + 2 < n) {
            int x = pc + 2;
            int xlen = vmFusedXLength(code[x]);
            int o = x + xlen;
            if (xlen > 0 && o < n) {
                uint8_t bop = code[o];
                if (vmFusedIsCompare(bop) && o + 6 <= n && code[o + 1] == JUMP_IF_FALSE) {
                    fused = vmFusedBase(code[x], LOCAL_LOCAL_CMP_JUMP, LOCAL_CONST_CMP_JUMP,
                                        LOCAL_CONST16_CMP_JUMP, LOCAL_ONE_CMP_JUMP, LOCAL_IMM8_CMP_JUMP);
                    run = o + 6 - pc;
                } else if ((vmFusedIsArith(bop) || vmFusedIsCompare(bop)) && o + 5 <= n &&
                           code[o + 1] == GET_LOCAL_ADDRESS && code[o + 3] == SWAP &&
                           code[o + 4] == SET_INDIRECT) {
                    fused = vmFusedBase(code[x], LOCAL_LOCAL_OP_STORE, LOCAL_CONST_OP_STORE,
                                        LOCAL_CONST16_OP_STORE, LOCAL_ONE_OP_STORE, LOCAL_IMM8_OP_STORE);
                    run = o + 5 - pc;
                } else if ((vmFusedIsArith(bop) || vmFusedIsCompare(bop)) && o + 3 <= n &&
                           code[o + 1] == SET_LOCAL) {
                    fused = vmFusedBase(code[x], LOCAL_LOCAL_OP_STORE, LOCAL_CONST_OP_STORE,
                                        LOCAL_CONST16_OP_STORE, LOCAL_ONE_OP_STORE, LOCAL_IMM8_OP_STORE);
                    run = o + 3 - pc;
                } else if (vmFusedIsArith(bop) || vmFusedIsCompare(bop)) {
                    fused = vmFusedBase(code[x], LOCAL_LOCAL_OP, LOCAL_CONST_OP,
                                        LOCAL_CONST16_OP, LOCAL_ONE_OP, LOCAL_IMM8_OP);
                    run = o + 1 - pc;
                }
            }
        }
        if (run == 0 && (op == GET_LOCAL || op == CONSTANT) && pc + 3 <= n &&
            (vmFusedIsArith(code[pc + 2]) || vmFusedIsCompare(code[pc + 2]))) {
            // x OP with the left operand already on the stack.
            fused = op == GET_LOCAL ? TOP_LOCAL_OP : TOP_CONST_OP;
            run = (pc + 5 <= n && code[pc + 3] == SET_LOCAL) ? 5 : 3;
        } else if (run == 0 && op == GET_LOCAL_ADDRESS && pc + 4 <= n && code[pc + 2] == SWAP &&
                   code[pc + 3] == SET_INDIRECT) {
            fused = STORE_LOCAL;
            run = 4;
        } else if (run == 0 && op == GET_LOCAL_ADDRESS && pc + 3 <= n && code[pc + 2] == GET_INDIRECT) {
            fused = LOCAL_ADDR_LOAD;
            run = 3;
        } else if (run == 0 && op == CONSTANT && pc + 4 <= n && code[pc + 2] == LOAD_ELEMENT_VALUE &&
                   code[pc + 3] == 1) {
            fused = CONST_ELEM_LOAD;
            run = 4;
        } else if (run == 0 && (op == GET_LOCAL_ADDRESS || op == GET_LOCAL) && pc + 6 <= n &&
                   (code[pc + 2] == GET_FIELD_ADDRESS || code[pc + 2] == GET_FIELD_ADDRESS16) &&
                   vmFieldElemRun(code, pc, n) > 0) {
            bool store_form = code[pc + (code[pc + 2] == GET_FIELD_ADDRESS ? 4 : 5)] == GET_ELEMENT_ADDRESS;
            fused = op == GET_LOCAL ? (store_form ? FIELD_ELEM_STORE_PTR : FIELD_ELEM_LOAD_PTR)
                                    : (store_form ? FIELD_ELEM_STORE_LOCAL : FIELD_ELEM_LOAD_LOCAL);
            run = vmFieldElemRun(code, pc, n);
        } else if (run == 0 && op == GET_LOCAL_ADDRESS && pc + 4 <= n &&
                   (code[pc + 2] == LOAD_FIELD_VALUE_BY_NAME || code[pc + 2] == LOAD_FIELD_VALUE_BY_NAME16)) {
            fused = LOCAL_FIELD_LOAD;
            run = code[pc + 2] == LOAD_FIELD_VALUE_BY_NAME ? 4 : 5;
            if (pc + run > n) { fused = 0; run = 0; }
        } else if (run == 0 && op == GET_LOCAL_ADDRESS && pc + 4 <= n &&
                   (code[pc + 2] == GET_FIELD_ADDRESS || code[pc + 2] == GET_FIELD_ADDRESS16)) {
            int fl = code[pc + 2] == GET_FIELD_ADDRESS ? 2 : 3;
            if (pc + 2 + fl + 2 <= n && code[pc + 2 + fl] == SWAP && code[pc + 3 + fl] == SET_INDIRECT) {
                fused = LOCAL_FIELD_STORE;
                run = 2 + fl + 2;
            }
        } else if (run == 0 && op == RESET_LOCAL && pc + 3 <= n) {
            uint8_t c = code[pc + 2];
            int clen = (c == CONST_0 || c == CONST_1) ? 1 : c == CONSTANT ? 2 : c == CONSTANT16 ? 3 : 0;
            int st = pc + 2 + clen;
            if (clen > 0 && st + 2 <= n && code[st] == SET_LOCAL && code[st + 1] == code[pc + 1]) {
                fused = RESET_LOCAL_CONST;
                run = st + 2 - pc;
            }
        } else if (op == DUP && pc + 6 <= n && code[pc + 1] == GET_LOCAL_ADDRESS &&
                   code[pc + 3] == SWAP && code[pc + 4] == SET_INDIRECT && code[pc + 5] == POP) {
            fused = DUP_STORE_LOCAL_POP;
            run = 6;
        }
        if (run > 0) {
            code[pc] = fused;
            if (run_out) run_out[pc] = run;
            pc += run;
        } else {
            pc += len;
        }
    }
}

static void vmFuseChunk(BytecodeChunk* chunk) {
    vmFuseChunkRuns(chunk, NULL);
}

void vmFusedCopy(const BytecodeChunk* chunk, uint8_t* code, int* runs) {
    BytecodeChunk copy = *chunk;
    copy.code = code;
    copy.code_is_mapped = false;
    vmFuseChunkRuns(&copy, runs);
}

// The run's two operands, read as GET_LOCAL a and X would push them: false
// (nothing changed) when a slot or constant index is out of range, which the
// fallback then reports.
static inline __attribute__((always_inline)) bool vmFusedOperands(VM* vm, const uint8_t* at, int kind, Value* a, Value* b) {
    if (!vmLocalSlotInFrameQuiet(vm, at[1], 0)) return false;
    CallFrame* frame = &vm->frames[vm->frameCount - 1];
    *a = frame->slots[at[1]];
    switch (kind) {
        case VM_FX_LOCAL:
            if (!vmLocalSlotInFrameQuiet(vm, at[3], 1)) return false;
            *b = frame->slots[at[3]];
            return true;
        case VM_FX_CONST:
            if (at[3] >= vm->chunk->constants_count) return false;
            *b = vm->chunk->constants[at[3]];
            return true;
        case VM_FX_CONST16: {
            unsigned idx = ((unsigned)at[3] << 8) | at[4];
            if (idx >= (unsigned)vm->chunk->constants_count) return false;
            *b = vm->chunk->constants[idx];
            return true;
        }
        case VM_FX_ONE:
            *b = makeInt(1);
            return true;
        default: {
            uint8_t raw = at[3];
            *b = makeInt((raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL));
            return true;
        }
    }
}

// `op` on two Doubles, as BINARY_OP and the comparisons compute it. makeReal(x)
// is vmMakeDoubleValue((double)x) (SET_REAL_VALUE of a Double), written out so
// no call is made.
static inline __attribute__((always_inline)) bool vmFusedDoubleOp(uint8_t op, double x, double y, Value* out) {
    switch (op) {
        case ADD:           *out = vmMakeDoubleValue(x + y); return true;
        case SUBTRACT:      *out = vmMakeDoubleValue(x - y); return true;
        case MULTIPLY:      *out = vmMakeDoubleValue(x * y); return true;
        case DIVIDE:
            if (y == 0.0) return false;
            *out = vmMakeDoubleValue(x / y);
            return true;
        case EQUAL:         *out = makeBoolean(x == y); return true;
        case NOT_EQUAL:     *out = makeBoolean(x != y); return true;
        case GREATER:       *out = makeBoolean(x >  y); return true;
        case GREATER_EQUAL: *out = makeBoolean(x >= y); return true;
        case LESS:          *out = makeBoolean(x <  y); return true;
        case LESS_EQUAL:    *out = makeBoolean(x <= y); return true;
        default:            return false;
    }
}

// A Single with a Single, a Double or an integer; a TYPE_VOID result leaves
// it to the unfused code. Out of line, as its callers' other cases run slower
// with this among them, and by value, so that they can keep their operands
// in registers.
static __attribute__((noinline)) Value vmFusedSingleOp(uint8_t op, Value a, Value b) {
    VarType ta = VALUE_TYPE(a), tb = VALUE_TYPE(b);
    Value r = {0};
    r.type = TYPE_VOID;
    if ((ta != TYPE_FLOAT && ta != TYPE_DOUBLE && !isIntegerFamilyType(ta)) ||
        (tb != TYPE_FLOAT && tb != TYPE_DOUBLE && !isIntegerFamilyType(tb))) {
        return r;
    }
    if (ta != TYPE_DOUBLE && tb != TYPE_DOUBLE && !vmFusedIsCompare(op) && frontendHasMachineArithmetic()) {
        // Pascal and C: without a Double among them it is Single arithmetic,
        // the integer converted first.
        float x = asFlt(a), y = asFlt(b);
        switch (op) {
            case ADD:       return vmMakeSingleValue(x + y);
            case SUBTRACT:  return vmMakeSingleValue(x - y);
            case MULTIPLY:  return vmMakeSingleValue(x * y);
            case DIVIDE:    return y == 0.0f ? r : vmMakeSingleValue(x / y);
            default:        return r;
        }
    }
    vmFusedDoubleOp(op, asDbl(a), asDbl(b), &r);
    return r;
}

// vmFusedIntOp's real cases and `/`.
static inline __attribute__((always_inline)) bool vmFusedRealOp(uint8_t op, const Value* a, const Value* b, Value* out) {
    VarType ta = VALUE_TYPE(*a), tb = VALUE_TYPE(*b);
    if (op == DIVIDE && isIntegerFamilyType(ta) && isIntegerFamilyType(tb)) {
        // `/` on two integers is a real (BINARY_OP's integer case).
        if (asI64(*b) == 0) return false;
        *out = vmMakeDoubleValue(asDbl(*a) / asDbl(*b));
        return true;
    }
    // Reals: a Double or a Single with another or with an integer, as
    // BINARY_OP and the comparisons have it. Extended and Currency are left
    // to the unfused code, which has rules for each.
    if ((ta == TYPE_DOUBLE && (tb == TYPE_DOUBLE || isIntegerFamilyType(tb))) ||
        (tb == TYPE_DOUBLE && isIntegerFamilyType(ta))) {
        return vmFusedDoubleOp(op, ta == TYPE_DOUBLE ? VAL_REAL64(*a) : asDbl(*a),
                               tb == TYPE_DOUBLE ? VAL_REAL64(*b) : asDbl(*b), out);
    }
    if (ta == TYPE_FLOAT || tb == TYPE_FLOAT) {
        Value r = vmFusedSingleOp(op, *a, *b);
        if (VALUE_TYPE(r) == TYPE_VOID) return false;
        *out = r;
        return true;
    }
    return false;
}

// The same for BINARY_OP: the two values on top of the stack own nothing,
// so the result replaces them.
static __attribute__((noinline)) bool vmSingleOpOnStack(VM* vm, uint8_t op) {
    Value r = vmFusedSingleOp(op, vm->stackTop[-2], vm->stackTop[-1]);
    if (VALUE_TYPE(r) == TYPE_VOID) return false;
    vm->stackTop[-2] = r;
    vm->stackTop--;
    return true;
}

static inline __attribute__((always_inline)) bool vmFusedIntlikeCompare(uint8_t op, const Value* a, const Value* b, Value* out) {
    VarType ta = VALUE_TYPE(*a), tb = VALUE_TYPE(*b);
    // Chars and Booleans (with each other or an integer) compare in the
    // comparisons' numeric case: integer-like, so vmCompareIntlike.
    if (vmFusedIsCompare(op) && isIntlikeType(ta) && isIntlikeType(tb) &&
        ta != TYPE_THREAD && tb != TYPE_THREAD) {
        int cmp = vmCompareIntlike(*a, *b);
        switch (op) {
            case EQUAL:         *out = makeBoolean(cmp == 0); return true;
            case NOT_EQUAL:     *out = makeBoolean(cmp != 0); return true;
            case GREATER:       *out = makeBoolean(cmp >  0); return true;
            case GREATER_EQUAL: *out = makeBoolean(cmp >= 0); return true;
            case LESS:          *out = makeBoolean(cmp <  0); return true;
            default:            *out = makeBoolean(cmp <= 0); return true;
        }
    }
    return false;
}

// `op` on two integers, as BINARY_OP, INT_DIV, MOD and the comparisons
// compute it, for the cases with no error, wrap or unsigned 64-bit rule to
// apply; false for every other case (the unfused instructions handle it).
static inline __attribute__((always_inline)) bool vmFusedIntOp(uint8_t op, const Value* a, const Value* b, Value* out) {
    VarType ta = VALUE_TYPE(*a), tb = VALUE_TYPE(*b);
    if (ta == TYPE_INT32 && tb == TYPE_INT32) {
        long long x = VAL_INT(*a), y = VAL_INT(*b);
        switch (op) {
            case ADD:           *out = pscalIntResultNarrow(x + y); return true;
            case SUBTRACT:      *out = pscalIntResultLike2(*a, *b, x - y); return true;
            case MULTIPLY:      *out = pscalIntResultLike2(*a, *b, x * y); return true;
            case INT_DIV:
                if (y == 0 || (x == INT32_MIN && y == -1)) return false;
                *out = makeInt(x / y);
                return true;
            case MOD:
                if (y == 0) return false;
                *out = makeInt((x == INT32_MIN && y == -1) ? 0 : x % y);
                return true;
            case EQUAL:         *out = makeBoolean(x == y); return true;
            case NOT_EQUAL:     *out = makeBoolean(x != y); return true;
            case GREATER:       *out = makeBoolean(x >  y); return true;
            case GREATER_EQUAL: *out = makeBoolean(x >= y); return true;
            case LESS:          *out = makeBoolean(x <  y); return true;
            case LESS_EQUAL:    *out = makeBoolean(x <= y); return true;
            case DIVIDE:        return vmFusedRealOp(op, a, b, out);
            default:            return false;
        }
    }
    if (ta == TYPE_DOUBLE || tb == TYPE_DOUBLE) return vmFusedRealOp(op, a, b, out);
    if (!isIntegerFamilyType(ta) || !isIntegerFamilyType(tb)) {
        if (ta == TYPE_FLOAT || tb == TYPE_FLOAT) return vmFusedRealOp(op, a, b, out);
        // `p = nil` / `p <> nil`: the comparisons' pointer case (nothing
        // before it takes a pointer and nil). No copy of the pointer is made.
        if ((op == EQUAL || op == NOT_EQUAL) &&
            ((ta == TYPE_POINTER && tb == TYPE_NIL) || (ta == TYPE_NIL && tb == TYPE_POINTER))) {
            Value pv = (ta == TYPE_POINTER) ? *a : *b;
            bool is_nil = AS_POINTER(pv) == NULL;
            *out = makeBoolean(op == EQUAL ? is_nil : !is_nil);
            return true;
        }
        if (vmFusedIsCompare(op)) return vmFusedIntlikeCompare(op, a, b, out);
        return false;
    }
    if (vmFusedIsCompare(op)) {
        int cmp = vmCompareIntlike(*a, *b);
        switch (op) {
            case EQUAL:         *out = makeBoolean(cmp == 0); return true;
            case NOT_EQUAL:     *out = makeBoolean(cmp != 0); return true;
            case GREATER:       *out = makeBoolean(cmp >  0); return true;
            case GREATER_EQUAL: *out = makeBoolean(cmp >= 0); return true;
            case LESS:          *out = makeBoolean(cmp <  0); return true;
            default:            *out = makeBoolean(cmp <= 0); return true;
        }
    }
    if (op == DIVIDE) return vmFusedRealOp(op, a, b, out);
    if (ta == TYPE_UINT64 || tb == TYPE_UINT64) {
        // QWord/NativeUInt: the unsigned helpers BINARY_OP, INT_DIV and MOD
        // use; their failure (an overflow) and a zero divisor go unfused.
        unsigned long long u = 0;
        switch (op) {
            case ADD:
            case SUBTRACT:
            case MULTIPLY:
                if (!vmUInt64Arith(op, *a, *b, &u)) return false;
                break;
            case INT_DIV:
                if (asI64(*b) == 0 || !vmUInt64DivMod(*a, *b, false, &u)) return false;
                break;
            case MOD:
                if (asI64(*b) == 0) return false;
                vmUInt64DivMod(*a, *b, true, &u);
                break;
            default:
                return false;
        }
        *out = makeUInt64(u);
        return true;
    }
    long long x = asI64(*a), y = asI64(*b), r;
    switch (op) {
        case ADD:      if (__builtin_add_overflow(x, y, &r)) return false; break;
        case SUBTRACT: if (__builtin_sub_overflow(x, y, &r)) return false; break;
        case MULTIPLY: if (__builtin_mul_overflow(x, y, &r)) return false; break;
        case INT_DIV:
            if (y == 0 || (x == LLONG_MIN && y == -1)) return false;
            r = x / y;
            break;
        case MOD:
            if (y == 0) return false;
            r = (y == -1) ? 0 : x % y;
            break;
        default:
            return false;
    }
    *out = pscalIntResultLike2(*a, *b, r);
    return true;
}

static inline int32_t vmFusedReadI32(const uint8_t* p) {
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}

// What a fused handler tells the dispatch loop.
enum {
    VM_FUSED_UNFUSED = 0,   // take fused_fallback: run the instructions unfused
    VM_FUSED_NEXT = 1,      // done: straight to the next fetch
    VM_FUSED_LOOP_TOP = 2,  // done: through the loop-top checks (a backward jump, a skipped store)
    VM_FUSED_ERROR = 3      // a runtime error was reported
};

// The handlers run out of line: their code inside interpretBytecode's
// switch slowed unrelated opcodes (register allocation of the whole loop).
static inline __attribute__((always_inline)) int vmFusedPushImpl(VM* vm, int kind, int xlen) {
    const uint8_t* at = vm->ip - 1;
    Value fa, fb, fr;
    if (!vmFusedOperands(vm, at, kind, &fa, &fb) || !vmFusedIntOp(at[2 + xlen], &fa, &fb, &fr)) {
        return VM_FUSED_UNFUSED;
    }
    vm->ip = (uint8_t*)at + 3 + xlen;
    push(vm, fr);
    return VM_FUSED_NEXT;
}

static inline __attribute__((always_inline)) int vmFusedCmpJumpImpl(VM* vm, int kind, int xlen) {
    const uint8_t* at = vm->ip - 1;
    Value fa, fb, fr;
    if (!vmFusedOperands(vm, at, kind, &fa, &fb) || !vmFusedIntOp(at[2 + xlen], &fa, &fb, &fr)) {
        return VM_FUSED_UNFUSED;
    }
    vm->ip = (uint8_t*)at + 8 + xlen;
    if (!AS_BOOLEAN(fr)) {
        int32_t off = vmFusedReadI32(at + 4 + xlen);
        vm->ip += off;
        if (off < 0) return VM_FUSED_LOOP_TOP;
    }
    return VM_FUSED_NEXT;
}

// SET_LOCAL c of a result (vm->ip at the SET_LOCAL): its store for a slot of
// the result's own type, an integer, Boolean, Double or Single, which
// SET_LOCAL's SET_INT_VALUE/SET_REAL_VALUE store unchanged. A Double for a
// Single or the other way round is converted here; anything else unfused.
static inline __attribute__((always_inline)) bool vmFusedSetLocalOk(VM* vm, uint8_t slot, Value* fr, Value** out) {
    if (!vmLocalSlotInFrameQuiet(vm, slot, 1) || vmPasExceptionPending(vm)) return false;
    Value* target = &vm->frames[vm->frameCount - 1].slots[slot];
    VarType want = VALUE_TYPE(*target), have = VALUE_TYPE(*fr);
    if (want != have) {
        if (want == TYPE_DOUBLE && have == TYPE_FLOAT) *fr = vmMakeDoubleValue(VAL_REAL64(*fr));
        else if (want == TYPE_FLOAT && have == TYPE_DOUBLE) *fr = vmMakeSingleValue(VAL_REAL32(*fr));
        else return false;
    }
    *out = target;
    return true;
}

static inline __attribute__((always_inline)) int vmFusedOpStoreImpl(VM* vm, int kind, int xlen) {
    const uint8_t* at = vm->ip - 1;
    Value fa, fb, fr;
    uint8_t slot = at[4 + xlen];
    if (!vmFusedOperands(vm, at, kind, &fa, &fb) || !vmFusedIntOp(at[2 + xlen], &fa, &fb, &fr)) {
        return VM_FUSED_UNFUSED;
    }
    if (at[3 + xlen] == SET_LOCAL) {
        Value* t;
        if (!vmFusedSetLocalOk(vm, slot, &fr, &t)) return VM_FUSED_UNFUSED;
        __atomic_store_n(&t->bits, fr.bits, __ATOMIC_RELAXED);
        vm->ip = (uint8_t*)at + 5 + xlen;
        return VM_FUSED_NEXT;
    }
    if (!vmLocalSlotInFrameQuiet(vm, slot, 1) || vmPasExceptionPending(vm)) {
        return VM_FUSED_UNFUSED;
    }
    Value* target = &vm->frames[vm->frameCount - 1].slots[slot];
    vm->ip = (uint8_t*)at + 7 + xlen;
    // Same type in and out, an integer or Boolean: vmStoreThroughAddress's
    // own first case (such a cell is never a disposed one, which is VOID).
    if (VALUE_TYPE(*target) == VALUE_TYPE(fr)) {
        __atomic_store_n(&target->bits, fr.bits, __ATOMIC_RELAXED);
        return VM_FUSED_NEXT;
    }
    vm->lastInstruction = (uint8_t*)at + 6 + xlen; // SET_INDIRECT, as unfused
    return vmStoreThroughAddress(vm, target, NULL, &fr) ? VM_FUSED_NEXT : VM_FUSED_ERROR;
}

// TOP_LOCAL_OP / TOP_CONST_OP: the left operand is the value on the stack.
// Only a scalar there is replaced, so nothing it owned needs freeing.
static inline __attribute__((always_inline)) int vmFusedTopImpl(VM* vm, bool constant) {
    const uint8_t* at = vm->ip - 1;
    Value fb, fr;
    if (vm->stackTop <= vm->stack) return VM_FUSED_UNFUSED;
    Value* top = vm->stackTop - 1;
    if (!vmTypeIsInlineScalar(VALUE_TYPE(*top))) return VM_FUSED_UNFUSED;
    if (constant) {
        if (at[1] >= (unsigned)vm->chunk->constants_count) return VM_FUSED_UNFUSED;
        fb = vm->chunk->constants[at[1]];
    } else {
        if (!vmLocalSlotInFrameQuiet(vm, at[1], 0)) return VM_FUSED_UNFUSED;
        fb = vm->frames[vm->frameCount - 1].slots[at[1]];
    }
    if (!vmFusedIntOp(at[2], top, &fb, &fr)) return VM_FUSED_UNFUSED;
    if (at[3] == SET_LOCAL) {
        Value* t;
        if (!vmFusedSetLocalOk(vm, at[4], &fr, &t)) return VM_FUSED_UNFUSED;
        __atomic_store_n(&t->bits, fr.bits, __ATOMIC_RELAXED);
        vm->stackTop--;
        vm->ip = (uint8_t*)at + 5;
        return VM_FUSED_NEXT;
    }
    *top = fr;
    vm->ip = (uint8_t*)at + 3;
    return VM_FUSED_NEXT;
}
static __attribute__((noinline)) int vmFusedTopLocal(VM* vm) { return vmFusedTopImpl(vm, false); }
static __attribute__((noinline)) int vmFusedTopConst(VM* vm) { return vmFusedTopImpl(vm, true); }

#define VM_FUSED_RUNNERS(SUFFIX, KIND, XLEN) \
    static __attribute__((noinline)) int vmFusedPush##SUFFIX(VM* vm) { return vmFusedPushImpl(vm, KIND, XLEN); } \
    static __attribute__((noinline)) int vmFusedCmpJump##SUFFIX(VM* vm) { return vmFusedCmpJumpImpl(vm, KIND, XLEN); } \
    static __attribute__((noinline)) int vmFusedOpStore##SUFFIX(VM* vm) { return vmFusedOpStoreImpl(vm, KIND, XLEN); }
VM_FUSED_RUNNERS(Local, VM_FX_LOCAL, 2)
VM_FUSED_RUNNERS(Const, VM_FX_CONST, 2)
VM_FUSED_RUNNERS(Const16, VM_FX_CONST16, 3)
VM_FUSED_RUNNERS(One, VM_FX_ONE, 1)
VM_FUSED_RUNNERS(Imm8, VM_FX_IMM8, 2)
#undef VM_FUSED_RUNNERS

// ELEMENT_LOAD_* / ELEMENT_STORE_*: LOAD_ELEMENT_VALUE's and
// GET_ELEMENT_ADDRESS's paths (with the latter's fused store) for the common
// case: one thread, an array of 1 or 2 dimensions in the cell, indices in
// range. The cell needs no snapshot with one thread (that copy only guards
// against a concurrent SetLength). Everything else runs unfused.

// a[i].f / a[i, j].f: the element a record (not packed), then
// LOAD_FIELD_VALUE_BY_NAME's or GET_FIELD_ADDRESS + SET_INDIRECT's work on
// its field, found as they find it (vmFindRecordField, its per-site hint).
// `fop` is the field opcode. A store makes the record its cell's own, as
// GET_FIELD_ADDRESS does (the array was made so before the element's address
// was taken: vmFusedElementImpl), and takes a scalar field only (an array
// field's address may be a view).
static inline __attribute__((always_inline)) int vmFusedFieldImpl(VM* vm, Value* element, const uint8_t* fop,
                                                                   int mode, const Value* base_ptr) {
    if (VALUE_TYPE(*element) != TYPE_RECORD) return VM_FUSED_UNFUSED;
    bool wide = (*fop == LOAD_FIELD_VALUE_BY_NAME16 || *fop == GET_FIELD_ADDRESS16);
    uint16_t name_idx = wide ? (uint16_t)((fop[1] << 8) | fop[2]) : fop[1];
    if (name_idx >= (uint16_t)vm->chunk->constants_count ||
        VALUE_TYPE(vm->chunk->constants[name_idx]) != TYPE_STRING) {
        return VM_FUSED_UNFUSED;
    }
    const char* field_name = AS_STRING(vm->chunk->constants[name_idx]);
    if (!field_name) return VM_FUSED_UNFUSED;
    const uint8_t* after = fop + (wide ? 3 : 2);
    if (mode == VM_FE_FIELD_LOAD) {
        FieldValue* f = vmFindRecordField(vm, element, field_name, name_idx);
        if (!f) return VM_FUSED_UNFUSED;
        vm->ip = (uint8_t*)after;
        vmPushFieldStorageValue(vm, fieldValueStorage(f));
        return VM_FUSED_NEXT;
    }
    vmOwnCell(vm, element);
    FieldValue* f = vmFindRecordField(vm, element, field_name, name_idx);
    if (!f) return VM_FUSED_UNFUSED;
    Value* storage = fieldValueStorage(f);
    if (mode == VM_FE_FIELD_ADDR) {
        // GET_FIELD_ADDRESS's address, owned as the element pointer would
        // have owned it: the pointer base's retained array (none for an
        // array reached by its address).
        vm->ip = (uint8_t*)after;
        push(vm, makeFieldAddressPointer(f, f->type_def, vmRetainPointerOwner(base_ptr)));
        return VM_FUSED_NEXT;
    }
    AST* fused_type = NULL;
    if (!storage || !vmFusedStoreScalarElement(storage, f->type_def, &fused_type)) return VM_FUSED_UNFUSED;
    vm->ip = (uint8_t*)after; // at the SWAP, as vmFusedElementStore expects
    return vmFusedElementStore(vm, storage, NULL, f->type_def, fused_type) ? VM_FUSED_NEXT : VM_FUSED_ERROR;
}

static inline __attribute__((always_inline)) int vmFusedElementImpl(VM* vm, int base, int mode) {
    const uint8_t* at = vm->ip - 1;
    bool global = base == VM_FE_GLOBAL;
    bool store = mode == VM_FE_STORE || mode == VM_FE_FIELD_STORE;
    bool field = mode == VM_FE_FIELD_LOAD || mode == VM_FE_FIELD_STORE || mode == VM_FE_FIELD_ADDR;
    // The base comes after the index GET_LOCALs; with a GET_LOCAL base the
    // element opcode's position tells one index from two.
    int nidx = base == VM_FE_PTR ? (at[4] == GET_LOCAL ? 2 : 1) : (at[2] == GET_LOCAL ? 2 : 1);
    const uint8_t* b = at + 2 * nidx;
    const uint8_t* e = b + (global ? 3 : 2);
    if (pscalCellLocksNeeded()) return VM_FUSED_UNFUSED;
    // Every form but the plain load contains GET_ELEMENT_ADDRESS, which
    // takes the one-past permission `@a[i]` left (__pas_addr_one_past).
    if (mode != VM_FE_LOAD && vm->pascal_addr_one_past) return VM_FUSED_UNFUSED;
    if (store && vm->stackTop <= vm->stack) return VM_FUSED_UNFUSED;
    CallFrame* frame = &vm->frames[vm->frameCount - 1];
    int idx[2];
    for (int k = 0; k < nidx; k++) {
        uint8_t slot = at[1 + 2 * k];
        long long ord;
        if (!vmLocalSlotInFrameQuiet(vm, slot, k) || !tryValueToOrdinal(&frame->slots[slot], &ord) ||
            ord < INT_MIN || ord > INT_MAX) {
            return VM_FUSED_UNFUSED;
        }
        idx[k] = (int)ord;
    }
    Value* cell;
    const Value* base_ptr = NULL;
    if (global) {
        uint16_t gslot = (uint16_t)((b[1] << 8) | b[2]);
        if (gslot >= (uint16_t)vm->chunk->global_slot_count ||
            (vm->chunk->global_myself_slot >= 0 && (int)gslot == vm->chunk->global_myself_slot) ||
            vmPasExcCell(vm, (int)gslot)) {
            return VM_FUSED_UNFUSED;
        }
        Symbol* sym = vm->chunk->global_slots[gslot].symbol;
        if (!sym || !sym->value) return VM_FUSED_UNFUSED;
        cell = sym->value;
    } else if (base == VM_FE_PTR) {
        // GET_LOCAL p pushes the pointer; GET_ELEMENT_ADDRESS indexes the
        // array it points to (a Value: not a byte, char or opaque address).
        if (!vmLocalSlotInFrameQuiet(vm, b[1], nidx)) return VM_FUSED_UNFUSED;
        Value* pv = &frame->slots[b[1]];
        base_ptr = pv;
        if (VALUE_TYPE(*pv) != TYPE_POINTER || vmPointerTargetIsNotValue(pv) || vmPointerToRawByte(pv)) {
            return VM_FUSED_UNFUSED;
        }
        cell = (Value*)AS_POINTER(*pv);
        if (!cell || vmValueIsDisposed(cell) || VALUE_TYPE(*cell) != TYPE_ARRAY) return VM_FUSED_UNFUSED;
    } else {
        if (!vmLocalSlotInFrameQuiet(vm, b[1], nidx)) return VM_FUSED_UNFUSED;
        cell = &frame->slots[b[1]];
    }
    if (VALUE_TYPE(*cell) == TYPE_POINTER) {
        if (field) return VM_FUSED_UNFUSED;
        // p[i] through a typed pointer (vmPointerIndexTarget's case), checked
        // without raising: a nil or stray pointer or an index outside the
        // array runs unfused and reports there.
        if (nidx != 1 || frontendIsAether() || vmIsStringBytePointer(cell)) return VM_FUSED_UNFUSED;
        PointerObj* po = PSCAL_VALUE_PTR(*cell, PointerObj);
        if (!po || !po->address || !po->retained_array || po->inside_element) return VM_FUSED_UNFUSED;
        // A typed view over bytes (PWord(@b[k])[i]) reads and writes whole
        // views: vmViewPointerIndex's case, unfused, on the condition
        // GET_ELEMENT_ADDRESS tests. A natural view (a PByte over bytes)
        // indexes one byte as here; sending it unfused too made orm8 1.28x
        // slower.
        if (po->view_type && vmPointerToRawByte(cell) && !vmViewIsNatural(cell, (VarType)po->view_type)) {
            return VM_FUSED_UNFUSED;
        }
        ArrayObj* owner = po->retained_array;
        const char* first = owner->is_packed ? (const char*)owner->raw : (const char*)owner->elements;
        if (!first || owner->dimensions < 1 || !owner->lower_bounds || !owner->upper_bounds) return VM_FUSED_UNFUSED;
        size_t step = owner->is_packed ? 1 : sizeof(Value);
        long long total = vmArrayElementTotal(owner);
        const char* pat = (const char*)po->address;
        if (pat < first || pat > first + (size_t)total * step) return VM_FUSED_UNFUSED;
        long long pos = (long long)((size_t)(pat - first) / step) + idx[0];
        if (pos < 0 || pos >= total) return VM_FUSED_UNFUSED;
        void* target = (void*)(first + (size_t)pos * step);
        if (!store) {
            vm->ip = (uint8_t*)e + 2;
            push(vm, owner->is_packed ? makeByte(*(const uint8_t*)target) : makeCopyOfValue((const Value*)target));
            return VM_FUSED_NEXT;
        }
        AST* elem_type = po->base_type_node;
        bool byte_elem = elem_type == BYTE_ARRAY_PTR_SENTINEL;
        AST* fused_type = NULL;
        if (!byte_elem && (owner->is_packed || !vmFusedStoreScalarElement((Value*)target, elem_type, &fused_type))) {
            return VM_FUSED_UNFUSED;
        }
        vm->ip = (uint8_t*)e + 2;
        bool stored = byte_elem ? vmFusedElementStore(vm, NULL, (uint8_t*)target, NULL, NULL)
                                : vmFusedElementStore(vm, (Value*)target, NULL, elem_type, fused_type);
        return stored ? VM_FUSED_NEXT : VM_FUSED_ERROR;
    }
    if (VALUE_TYPE(*cell) != TYPE_ARRAY) return VM_FUSED_UNFUSED;
    ArrayObj* arr = PSCAL_VALUE_PTR(*cell, ArrayObj);
    if (!arr || arr->dimensions != nidx || !arr->lower_bounds || !arr->upper_bounds) return VM_FUSED_UNFUSED;
    int off;
    if (idx[0] < arr->lower_bounds[0] || idx[0] > arr->upper_bounds[0]) return VM_FUSED_UNFUSED;
    if (nidx == 1) {
        off = idx[0] - arr->lower_bounds[0];
    } else {
        if (idx[1] < arr->lower_bounds[1] || idx[1] > arr->upper_bounds[1]) return VM_FUSED_UNFUSED;
        off = (idx[0] - arr->lower_bounds[0]) * (arr->upper_bounds[1] - arr->lower_bounds[1] + 1) +
              (idx[1] - arr->lower_bounds[1]);
    }
    if (field) {
        if (ARRAY_IS_PACKED(*cell) || !AS_ARRAY(*cell)) return VM_FUSED_UNFUSED;
        // A dynamic array's element address also keeps the array (a
        // snapshot's reference); left to the unfused path.
        if (mode == VM_FE_FIELD_ADDR && arr->is_dynamic) return VM_FUSED_UNFUSED;
        // GET_ELEMENT_ADDRESS's copy on write comes first: it can give the
        // cell other storage, and an element's address taken before that
        // lies in the array this one was copied from. A by-value parameter's
        // x[i].f := v wrote into the caller's array so.
        if (mode != VM_FE_FIELD_LOAD) {
            vmOwnCell(vm, cell);
            if (!AS_ARRAY(*cell)) return VM_FUSED_UNFUSED;
        }
        return vmFusedFieldImpl(vm, &AS_ARRAY(*cell)[off], e + 2, mode, base_ptr);
    }
    if (!store) {
        if (ARRAY_IS_PACKED(*cell)) {
            if (!AS_ARRAY_RAW(*cell)) return VM_FUSED_UNFUSED;
            vm->ip = (uint8_t*)e + 2;
            push(vm, makeByte(AS_ARRAY_RAW(*cell)[off]));
        } else {
            if (!AS_ARRAY(*cell)) return VM_FUSED_UNFUSED;
            vm->ip = (uint8_t*)e + 2;
            push(vm, vmCopyCellForStack(&AS_ARRAY(*cell)[off]));
        }
        return VM_FUSED_NEXT;
    }
    // GET_ELEMENT_ADDRESS makes the array this cell's own before handing out
    // an address into it (copy on write); the copy keeps the bounds.
    vmOwnCell(vm, cell);
    AST* element_base_type = ARRAY_ELEMENT_TYPE_DEF(*cell);
    bool stored;
    if (ARRAY_IS_PACKED(*cell)) {
        if (!AS_ARRAY_RAW(*cell)) return VM_FUSED_UNFUSED;
        vm->ip = (uint8_t*)e + 2; // at the SWAP, as vmFusedElementStore expects
        stored = vmFusedElementStore(vm, NULL, &AS_ARRAY_RAW(*cell)[off], NULL, NULL);
    } else {
        if (!AS_ARRAY(*cell)) return VM_FUSED_UNFUSED;
        Value* element = &AS_ARRAY(*cell)[off];
        AST* fused_type = NULL;
        if (!vmFusedStoreScalarElement(element, element_base_type, &fused_type)) return VM_FUSED_UNFUSED;
        vm->ip = (uint8_t*)e + 2;
        stored = vmFusedElementStore(vm, element, NULL, element_base_type, fused_type);
    }
    return stored ? VM_FUSED_NEXT : VM_FUSED_ERROR;
}

#define VM_FE_RUNNER(NAME, BASE, MODE) \
    static __attribute__((noinline)) int NAME(VM* vm) { return vmFusedElementImpl(vm, BASE, MODE); }
VM_FE_RUNNER(vmFusedElementLoadLocal, VM_FE_LOCAL, VM_FE_LOAD)
VM_FE_RUNNER(vmFusedElementLoadGlobal, VM_FE_GLOBAL, VM_FE_LOAD)
VM_FE_RUNNER(vmFusedElementLoadPtr, VM_FE_PTR, VM_FE_LOAD)
VM_FE_RUNNER(vmFusedElementStoreLocal, VM_FE_LOCAL, VM_FE_STORE)
VM_FE_RUNNER(vmFusedElementStoreGlobal, VM_FE_GLOBAL, VM_FE_STORE)
VM_FE_RUNNER(vmFusedElementStorePtr, VM_FE_PTR, VM_FE_STORE)
VM_FE_RUNNER(vmFusedElemFieldLoadLocal, VM_FE_LOCAL, VM_FE_FIELD_LOAD)
VM_FE_RUNNER(vmFusedElemFieldLoadGlobal, VM_FE_GLOBAL, VM_FE_FIELD_LOAD)
VM_FE_RUNNER(vmFusedElemFieldLoadPtr, VM_FE_PTR, VM_FE_FIELD_LOAD)
VM_FE_RUNNER(vmFusedElemFieldStoreLocal, VM_FE_LOCAL, VM_FE_FIELD_STORE)
VM_FE_RUNNER(vmFusedElemFieldStoreGlobal, VM_FE_GLOBAL, VM_FE_FIELD_STORE)
VM_FE_RUNNER(vmFusedElemFieldStorePtr, VM_FE_PTR, VM_FE_FIELD_STORE)
VM_FE_RUNNER(vmFusedElemFieldAddrLocal, VM_FE_LOCAL, VM_FE_FIELD_ADDR)
VM_FE_RUNNER(vmFusedElemFieldAddrGlobal, VM_FE_GLOBAL, VM_FE_FIELD_ADDR)
VM_FE_RUNNER(vmFusedElemFieldAddrPtr, VM_FE_PTR, VM_FE_FIELD_ADDR)
#undef VM_FE_RUNNER

// RESET_LOCAL_CONST: a routine's start giving a local its first value.
// RESET_LOCAL leaves the slot nil, and SET_LOCAL then copies the value in;
// for an inline scalar that is the value's bits. A pending exception (which
// SET_LOCAL would honour by storing nothing) runs unfused.
static __attribute__((noinline)) int vmFusedResetLocalConst(VM* vm) {
    const uint8_t* at = vm->ip - 1;
    uint8_t slot = at[1];
    const uint8_t* c = at + 2;
    Value k;
    int clen;
    if (*c == CONST_0) {
        k = makeInt(0);
        clen = 1;
    } else if (*c == CONST_1) {
        k = makeInt(1);
        clen = 1;
    } else {
        uint16_t idx = *c == CONSTANT16 ? (uint16_t)((c[1] << 8) | c[2]) : c[1];
        clen = *c == CONSTANT16 ? 3 : 2;
        if (idx >= (uint16_t)vm->chunk->constants_count) return VM_FUSED_UNFUSED;
        k = vm->chunk->constants[idx];
    }
    VarType t = VALUE_TYPE(k);
    if (t == TYPE_VOID || !vmTypeIsInlineScalar(t)) return VM_FUSED_UNFUSED;
    if (!vmLocalSlotInFrameQuiet(vm, slot, 0) || vmPasExceptionPending(vm)) return VM_FUSED_UNFUSED;
    Value* target = &vm->frames[vm->frameCount - 1].slots[slot];
    freeValue(target);
    *target = k;
    vm->ip = (uint8_t*)c + clen + 2;
    return VM_FUSED_NEXT;
}

// LOCAL_ADDR_LOAD: GET_LOCAL_ADDRESS s; GET_INDIRECT reads the slot through
// its address; for an inline scalar that is the slot's value.
static __attribute__((noinline)) int vmFusedLocalAddrLoad(VM* vm) {
    const uint8_t* at = vm->ip - 1;
    if (!vmLocalSlotInFrameQuiet(vm, at[1], 0)) return VM_FUSED_UNFUSED;
    Value* slot = &vm->frames[vm->frameCount - 1].slots[at[1]];
    VarType t = VALUE_TYPE(*slot);
    if (t == TYPE_VOID || !vmTypeIsInlineScalar(t)) return VM_FUSED_UNFUSED;
    vm->ip = (uint8_t*)at + 3;
    push(vm, *slot);
    return VM_FUSED_NEXT;
}

// FIELD_ELEM_*: f[i] for an array field f of the record a pointer local
// points to (a VAR record parameter: Sim.F[k]) or of the record in a local
// slot, the index already on the stack. GET_FIELD_ADDRESS's record and
// GET_ELEMENT_ADDRESS's array are unshared before a store, as there. One
// thread, a one-dimensional array, an index in range; anything else (and a
// one-past permission left by `@a[i]`) runs unfused and reports there.
static inline __attribute__((always_inline)) int vmFusedFieldElemImpl(VM* vm, bool via_ptr, bool store) {
    const uint8_t* at = vm->ip - 1;
    if (pscalCellLocksNeeded() || vm->pascal_addr_one_past) return VM_FUSED_UNFUSED;
    if (vm->stackTop - vm->stack < (store ? 2 : 1)) return VM_FUSED_UNFUSED;
    if (!vmLocalSlotInFrameQuiet(vm, at[1], 0)) return VM_FUSED_UNFUSED;
    Value* slot = &vm->frames[vm->frameCount - 1].slots[at[1]];
    Value* rec = slot;
    if (via_ptr) {
        if (VALUE_TYPE(*slot) != TYPE_POINTER) return VM_FUSED_UNFUSED;
        bool invalid_type = false;
        rec = resolveRecord(slot, &invalid_type);
        if (invalid_type || !rec) return VM_FUSED_UNFUSED;
    }
    if (VALUE_TYPE(*rec) != TYPE_RECORD) return VM_FUSED_UNFUSED;
    const uint8_t* fop = at + 2;
    bool wide = *fop == GET_FIELD_ADDRESS16;
    uint16_t name_idx = wide ? (uint16_t)((fop[1] << 8) | fop[2]) : fop[1];
    if (name_idx >= (uint16_t)vm->chunk->constants_count ||
        VALUE_TYPE(vm->chunk->constants[name_idx]) != TYPE_STRING) {
        return VM_FUSED_UNFUSED;
    }
    const char* field_name = AS_STRING(vm->chunk->constants[name_idx]);
    if (!field_name) return VM_FUSED_UNFUSED;
    const uint8_t* eop = fop + (wide ? 3 : 2);
    long long ord;
    if (!tryValueToOrdinal(&vm->stackTop[-1], &ord)) return VM_FUSED_UNFUSED;
    if (store) vmOwnCell(vm, rec);
    FieldValue* f = vmFindRecordField(vm, rec, field_name, name_idx);
    if (!f) return VM_FUSED_UNFUSED;
    Value* cell = fieldValueStorage(f);
    if (!cell || VALUE_TYPE(*cell) != TYPE_ARRAY) return VM_FUSED_UNFUSED;
    ArrayObj* arr = PSCAL_VALUE_PTR(*cell, ArrayObj);
    if (!arr || arr->dimensions != 1 || !arr->lower_bounds || !arr->upper_bounds ||
        ord < arr->lower_bounds[0] || ord > arr->upper_bounds[0]) {
        return VM_FUSED_UNFUSED;
    }
    int off = (int)(ord - arr->lower_bounds[0]);
    if (!store) {
        Value v;
        if (ARRAY_IS_PACKED(*cell)) {
            if (!AS_ARRAY_RAW(*cell)) return VM_FUSED_UNFUSED;
            v = makeByte(AS_ARRAY_RAW(*cell)[off]);
        } else {
            if (!AS_ARRAY(*cell)) return VM_FUSED_UNFUSED;
            v = vmCopyCellForStack(&AS_ARRAY(*cell)[off]);
        }
        VM_FREE_TEMP(&vm->stackTop[-1]);
        vm->stackTop[-1] = v; // the index's place
        vm->ip = (uint8_t*)eop + 2;
        return VM_FUSED_NEXT;
    }
    vmOwnCell(vm, cell);
    AST* element_base_type = ARRAY_ELEMENT_TYPE_DEF(*cell);
    bool stored;
    if (ARRAY_IS_PACKED(*cell)) {
        if (!AS_ARRAY_RAW(*cell)) return VM_FUSED_UNFUSED;
        Value idx = pop(vm);
        VM_FREE_TEMP(&idx);
        vm->ip = (uint8_t*)eop + 2; // at the SWAP, as vmFusedElementStore expects
        stored = vmFusedElementStore(vm, NULL, &AS_ARRAY_RAW(*cell)[off], NULL, NULL);
    } else {
        if (!AS_ARRAY(*cell)) return VM_FUSED_UNFUSED;
        Value* element = &AS_ARRAY(*cell)[off];
        AST* fused_type = NULL;
        if (!vmFusedStoreScalarElement(element, element_base_type, &fused_type)) return VM_FUSED_UNFUSED;
        Value idx = pop(vm);
        VM_FREE_TEMP(&idx);
        vm->ip = (uint8_t*)eop + 2;
        stored = vmFusedElementStore(vm, element, NULL, element_base_type, fused_type);
    }
    return stored ? VM_FUSED_NEXT : VM_FUSED_ERROR;
}
static __attribute__((noinline)) int vmFusedFieldElemLoadPtr(VM* vm) { return vmFusedFieldElemImpl(vm, true, false); }
static __attribute__((noinline)) int vmFusedFieldElemStorePtr(VM* vm) { return vmFusedFieldElemImpl(vm, true, true); }
static __attribute__((noinline)) int vmFusedFieldElemLoadLocal(VM* vm) { return vmFusedFieldElemImpl(vm, false, false); }
static __attribute__((noinline)) int vmFusedFieldElemStoreLocal(VM* vm) { return vmFusedFieldElemImpl(vm, false, true); }

// CONST_ELEM_LOAD: k[i] for a typed constant array k, read in the constant
// pool instead of pushing a copy of the whole array to index once. A
// one-dimensional array and an index in range; anything else runs unfused.
static __attribute__((noinline)) int vmFusedConstElemLoad(VM* vm) {
    const uint8_t* at = vm->ip - 1;
    if (vm->stackTop <= vm->stack || at[1] >= (unsigned)vm->chunk->constants_count) return VM_FUSED_UNFUSED;
    Value* cell = &vm->chunk->constants[at[1]];
    if (VALUE_TYPE(*cell) != TYPE_ARRAY) return VM_FUSED_UNFUSED;
    ArrayObj* arr = PSCAL_VALUE_PTR(*cell, ArrayObj);
    long long ord;
    if (!arr || arr->dimensions != 1 || !arr->lower_bounds || !arr->upper_bounds ||
        !tryValueToOrdinal(&vm->stackTop[-1], &ord) || ord < arr->lower_bounds[0] ||
        ord > arr->upper_bounds[0]) {
        return VM_FUSED_UNFUSED;
    }
    int off = (int)(ord - arr->lower_bounds[0]);
    Value v;
    if (ARRAY_IS_PACKED(*cell)) {
        if (!AS_ARRAY_RAW(*cell)) return VM_FUSED_UNFUSED;
        v = makeByte(AS_ARRAY_RAW(*cell)[off]);
    } else {
        if (!AS_ARRAY(*cell)) return VM_FUSED_UNFUSED;
        v = vmCopyCellForStack(&AS_ARRAY(*cell)[off]);
    }
    VM_FREE_TEMP(&vm->stackTop[-1]);
    vm->stackTop[-1] = v;
    vm->ip = (uint8_t*)at + 4;
    return VM_FUSED_NEXT;
}

// LOCAL_FIELD_LOAD / LOCAL_FIELD_STORE: s.f for a record in local slot s (a
// value parameter or a local; a VAR parameter's slot holds an address and
// runs unfused), read or stored as the element-field forms do it, without
// the pointer GET_LOCAL_ADDRESS would make. One thread only, as there.
static __attribute__((noinline)) int vmFusedLocalField(VM* vm, bool store) {
    const uint8_t* at = vm->ip - 1;
    if (pscalCellLocksNeeded()) return VM_FUSED_UNFUSED;
    if (store && (vm->pascal_addr_one_past || vm->stackTop <= vm->stack)) return VM_FUSED_UNFUSED;
    if (!vmLocalSlotInFrameQuiet(vm, at[1], store ? 1 : 0)) return VM_FUSED_UNFUSED;
    Value* cell = &vm->frames[vm->frameCount - 1].slots[at[1]];
    return vmFusedFieldImpl(vm, cell, at + 2, store ? VM_FE_FIELD_STORE : VM_FE_FIELD_LOAD, NULL);
}

// STORE_LOCAL and DUP_STORE_LOCAL_POP: GET_LOCAL_ADDRESS's one-store path
// (see there); in the DUP ... POP form the copy DUP made is the one POP frees.
static __attribute__((noinline)) int vmFusedStoreLocal(VM* vm, bool dup_form) {
    const uint8_t* at = vm->ip - 1;
    uint8_t slot = at[dup_form ? 2 : 1];
    if (vm->stackTop <= vm->stack || !vmLocalSlotInFrameQuiet(vm, slot, dup_form ? 1 : 0)) {
        return VM_FUSED_UNFUSED;
    }
    vm->lastInstruction = (uint8_t*)at + (dup_form ? 4 : 3); // SET_INDIRECT, as unfused
    vm->ip = (uint8_t*)at + (dup_form ? 6 : 4);
    Value value_to_set = pop(vm);
    if (vmPasExceptionPending(vm)) {
        freeValue(&value_to_set);
        return VM_FUSED_LOOP_TOP;
    }
    Value* target = &vm->frames[vm->frameCount - 1].slots[slot];
    // vmStoreThroughAddress's first case for an address with no declared
    // type: the same inline scalar type in and out (VOID excluded, so the
    // cell cannot be a disposed one).
    VarType vt = VALUE_TYPE(value_to_set);
    if (VALUE_TYPE(*target) == vt && vt != TYPE_VOID && vmTypeIsInlineScalar(vt)) {
        __atomic_store_n(&target->bits, value_to_set.bits, __ATOMIC_RELAXED);
        return VM_FUSED_NEXT;
    }
    bool stored = vmStoreThroughAddress(vm, target, NULL, &value_to_set);
    VM_FREE_TEMP(&value_to_set);
    return stored ? VM_FUSED_NEXT : VM_FUSED_ERROR;
}

// GET_FIELD_ADDRESS with its operand read: the whole case, shared with
// translated code.
static InterpretResult vmGetFieldAddressOp(VM* vm, uint8_t field_name_idx) {
    if (!vmStackHasOperands(vm, GET_FIELD_ADDRESS, 1)) {
        return INTERPRET_RUNTIME_ERROR;
    }
    const char* field_name = vmFieldNameOperand(vm, field_name_idx);
    if (!field_name) {
        return INTERPRET_RUNTIME_ERROR;
    }
    Value* base_val_ptr = vm->stackTop - 1;
    if (VALUE_TYPE(*base_val_ptr) == TYPE_RECORD) {
        // A record value, not its address: this opcode pops the
        // base, which frees the storage the field address would
        // point into. No compiler emits this.
        runtimeError(vm, "VM Error: GET_FIELD_ADDRESS needs a pointer to the record, not a record value.");
        return INTERPRET_RUNTIME_ERROR;
    }
    bool invalid_type = false;
    Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
    if (invalid_type) {
        runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
        return INTERPRET_RUNTIME_ERROR;
    }
    if (record_struct_ptr == NULL) {
        runtimeError(vm, "VM Error: Cannot access field on a nil pointer.");
        return INTERPRET_RUNTIME_ERROR;
    }
    if (VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
        vmReportFieldBaseNotRecord(vm, record_struct_ptr);
        return INTERPRET_RUNTIME_ERROR;
    }

    // VM 2.0 Phase 4j (Stage B): this address is about to be
    // handed out for a potential in-place mutation (SET_INDIRECT,
    // further field/element chaining, or VAR-param aliasing) --
    // clone the RecordObj here if it's still shared, before
    // resolving the field's storage address.
    vmOwnCell(vm, record_struct_ptr);

    FieldValue* current = vmFindRecordField(vm, record_struct_ptr, field_name, field_name_idx);
    if (current) {
        // A field of a dynamic array's element: the new address keeps
        // that array alive as the element pointer did (retained_array).
        ArrayObj* owner = vmRetainPointerOwner(base_val_ptr);
        Value popped_base_val = pop(vm);
        freeValue(&popped_base_val);
        push(vm, makeFieldAddressPointer(current, current->type_def, owner));
        return INTERPRET_OK;
    }

    runtimeError(vm, "Runtime Error: this record has no field '%s': it is not the record type it was cast to "
                     "(a typecast between different record types is refused; PSCAL keeps values as values).", field_name);
    return INTERPRET_RUNTIME_ERROR;
}

InterpretResult pscalNativeGetFieldAddress(VM* vm, uint8_t field_name_idx) {
    return vmGetFieldAddressOp(vm, field_name_idx);
}

// LOAD_ELEMENT_VALUE with its dimension count read: the whole case, so
// translated code runs it without a return to the VM.
static InterpretResult vmLoadElementValueOp(VM* vm, uint8_t dimension_count) {
    do {

        Value operand = pop(vm);

        // See GET_ELEMENT_ADDRESS: such an address is not a Value.
        if (VALUE_TYPE(operand) == TYPE_POINTER && vmPointerTargetIsNotValue(&operand)) {
            runtimeError(vm, "VM Error: Cannot index through a character, byte or opaque address.");
            freeValue(&operand);
            return INTERPRET_RUNTIME_ERROR;
        }

        if (dimension_count == 1 && VALUE_TYPE(operand) == TYPE_POINTER) {
            Value* base_val = vmPointerToRawByte(&operand) ? NULL : (Value*)AS_POINTER(operand);
            if (base_val && isPascalStringType(VALUE_TYPE(*base_val))) {
                Value index_val = pop(vm);
                if (!isIntlikeType(VALUE_TYPE(index_val))) {
                    runtimeError(vm, "VM Error: String index must be an integer.");
                    freeValue(&index_val);
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }
                long long pscal_index = VAL_INT(index_val);
                freeValue(&index_val);

                size_t len = AS_STRING(*base_val) ? vmStringLenForIndex(vm, AS_STRING(*base_val), pscal_index) : 0;
                size_t char_offset = 0;
                bool wants_length = false;
                char past_ch = 0;
                bool strict = vmTakeStrictStringIndex(vm);
                if ((size_t)pscal_index > len && vmShortStringByteAt(base_val, pscal_index, &past_ch, strict)) {
                    push(vm, makeChar(past_ch));
                    freeValue(&operand);
                    break;
                }
                if (!vmResolveStringIndex(vm,
                                          pscal_index,
                                          len,
                                          &char_offset,
                                          !strict,
                                          &wants_length)) {
                    freeValue(&operand);
                    if (vmPascalTakeUnwound(vm)) break;
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (!frontendIsZeroBasedStrings() && wants_length) {
                    /* Pascal's s[0] is the length byte, a Char. */
                    push(vm, frontendIsPascal() ? makeChar((int)(len & 0xFF)) : makeInt((long long)len));
                    freeValue(&operand);
                    break;
                }

                char ch = AS_STRING(*base_val) ? AS_STRING(*base_val)[char_offset] : '\0';
                push(vm, makeChar(ch));
                freeValue(&operand);
                break;
            }
        }

        // Up to 8 dimensions index from the stack: this ran a malloc/free
        // pair on every element access.
        int indices_inline[8];
        int* indices = dimension_count <= 8 ? indices_inline
                                            : malloc(sizeof(int) * dimension_count);
        if (!indices) {
            runtimeError(vm, "VM Error: Malloc failed for array indices.");
            freeValue(&operand);
            return INTERPRET_RUNTIME_ERROR;
        }

        for (int i = 0; i < dimension_count; i++) {
            Value index_val = pop(vm);
            if (!vmIndexValueToInt(vm, &index_val, &indices[dimension_count - 1 - i])) {
                if (indices != indices_inline) free(indices);
                freeValue(&index_val);
                freeValue(&operand);
                return INTERPRET_RUNTIME_ERROR;
            }
            VM_FREE_TEMP(&index_val);
        }

        Value* array_val_ptr = NULL;
        Value shared_snapshot = makeNil();
        // Initialised lazily, only on the pointer-to-array-type path
        // that actually uses it: an eager init callocs an ArrayObj on
        // every element access and only that path ever frees it.
        Value temp_wrapper;
        memset(&temp_wrapper, 0, sizeof(temp_wrapper));
        bool using_wrapper = false;
        bool using_snapshot = false;

        if (VALUE_TYPE(operand) == TYPE_POINTER) {
            Value* candidate = (Value*)AS_POINTER(operand);
            /* A byte view (p := @Bytes[k] for a pointer to an array
             * of bytes) points at a raw byte, not at a Value. */
            bool raw_target = vmPointerToRawByte(&operand);
            if (!candidate || (!raw_target && vmValueIsDisposed(candidate))) {
                runtimeError(vm, candidate ? "VM Error: Array access through a dangling pointer (its target was disposed)."
                                           : "VM Error: Array access through a nil pointer.");
                if (indices != indices_inline) free(indices);
                freeValue(&operand);
                return INTERPRET_RUNTIME_ERROR;
            }
            if (!raw_target && VALUE_TYPE(*candidate) == TYPE_ARRAY) {
                // Checking ARRAY_IS_DYNAMIC(*candidate) here first,
                // before any lock, would itself race a concurrent
                // SetLength publish (dynamic_array_fresh_publish_race
                // follow-up, pscal-core builtin.c's
                // resizeDynamicArrayValue) -- it dereferences
                // candidate's live bits pointer the same way the
                // element read below does. copyDynamicArraySnapshotValue()
                // takes the whole-struct copy, the is_dynamic check,
                // and the conditional retain all under one critical
                // section, so call it unconditionally and only
                // branch on dynamic-vs-static from the now-safe
                // local copy.
                shared_snapshot = copyDynamicArraySnapshotValue(candidate);
                if (ARRAY_IS_DYNAMIC(shared_snapshot)) {
                    array_val_ptr = &shared_snapshot;
                    using_snapshot = true;
                } else {
                    array_val_ptr = candidate;
                }
            } else if (PTR_BASE_TYPE_NODE(operand) && PTR_BASE_TYPE_NODE(operand)->type == AST_ARRAY_TYPE) {
                vmInitArrayIndexWrapper(&temp_wrapper);
                AST* arrayType = PTR_BASE_TYPE_NODE(operand);
                int dims = arrayType->child_count;
                {
                    // SET_VALUE_TYPE resets .bits to a nil-pointer
                    // placeholder (VM 2.0 Phase 4i checkpoint 3b), but
                    // temp_wrapper already has a real ArrayObj* from
                    // vmInitArrayIndexWrapper's pscalArrayEnsureObj
                    // call just above -- capture it first and re-tag with
                    // the wrapper that's actually there, same
                    // "re-tag after retype" fix checkpoint 2 needed
                    // for TYPE_THREAD.
                    ArrayObj *reset_a = PSCAL_VALUE_PTR(temp_wrapper, ArrayObj);
                    SET_VALUE_TYPE(&temp_wrapper, TYPE_ARRAY);
                    pscalValueSetHeapPtrBits(&temp_wrapper, reset_a);
                }
                ARRAY_DIMENSIONS(temp_wrapper) = dims;
                ARRAY_ELEMENT_TYPE(temp_wrapper) = vmResolveArrayElementType(arrayType);
                ARRAY_IS_PACKED(temp_wrapper) = isPackedByteElementType(ARRAY_ELEMENT_TYPE(temp_wrapper));
                if (ARRAY_IS_PACKED(temp_wrapper)) {
                    AS_ARRAY_RAW(temp_wrapper) = (uint8_t*)AS_POINTER(operand);
                } else {
                    AS_ARRAY(temp_wrapper) = (Value*)AS_POINTER(operand);
                }
                ARRAY_LOWER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                ARRAY_UPPER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                if (!ARRAY_LOWER_BOUNDS(temp_wrapper) || !ARRAY_UPPER_BOUNDS(temp_wrapper)) {
                    runtimeError(vm, "VM Error: Malloc failed for temporary array wrapper bounds.");
                    vmFreeArrayIndexWrapper(&temp_wrapper);
                    if (indices != indices_inline) free(indices);
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }
                for (int i = 0; i < dims; i++) {
                    int lb = 0, ub = -1;
                    AST* sub = arrayType->children[i];
                    if (sub && !vmResolveArraySubrangeBounds(vm, sub, &lb, &ub)) {
                        vmFreeArrayIndexWrapper(&temp_wrapper);
                        if (indices != indices_inline) free(indices);
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    ARRAY_LOWER_BOUNDS(temp_wrapper)[i] = lb;
                    ARRAY_UPPER_BOUNDS(temp_wrapper)[i] = ub;
                }
                if (!vmPointerArrayViewFits(vm, &operand, &temp_wrapper)) {
                    vmFreeArrayIndexWrapper(&temp_wrapper);
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }
                array_val_ptr = &temp_wrapper;
                using_wrapper = true;
            } else if (!raw_target && dimension_count == 1 && !frontendIsAether() &&
                       (vmIsStringBytePointer(candidate) || vmPointerToRawByte(candidate)) &&
                       vmPointerViewType(candidate) != TYPE_UNKNOWN &&
                       !vmViewIsNatural(candidate, vmPointerViewType(candidate))) {
                /* p[i] for a pointer cast to a wider type over bytes:
                 * the i-th such value from p. */
                Value stepped;
                bool ok = vmViewPointerIndex(vm, candidate, indices[0], &stepped);
                if (indices != indices_inline) free(indices);
                freeValue(&operand);
                if (!ok) return INTERPRET_RUNTIME_ERROR;
                Value viewed;
                ok = vmLoadPointerView(vm, &stepped, vmPointerViewType(&stepped), &viewed);
                freeValue(&stepped);
                if (!ok) return INTERPRET_RUNTIME_ERROR;
                push(vm, viewed);
                break;
            } else if (!raw_target && dimension_count == 1 && !frontendIsAether() && vmIsStringBytePointer(candidate)) {
                /* p[i] for a PChar into a string: its character, or
                 * the #0 after the last one. */
                PointerObj* cpo = PSCAL_VALUE_PTR(*candidate, PointerObj);
                const char* buf = cpo->retained_string->buffer;
                long long len = buf ? (long long)strlen(buf) : 0;
                long long pos = vmPCharPosition(cpo) + indices[0];
                if (indices != indices_inline) free(indices);
                freeValue(&operand);
                if (pos < 0 || pos > len) {
                    runtimeError(vm, "Runtime Error: PChar index reaches position %lld, outside its string (%lld characters and the #0 after them).",
                                 pos, len);
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, makeChar(pos < len ? (unsigned char)buf[pos] : 0));
                break;
            } else if (!raw_target && VALUE_TYPE(*candidate) == TYPE_POINTER && dimension_count == 1 && !frontendIsAether()) {
                ArrayObj* owner = NULL;
                void* target = vmPointerIndexTarget(vm, candidate, indices[0], &owner);
                if (indices != indices_inline) free(indices);
                if (!target) {
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, owner->is_packed ? makeByte(*(const uint8_t*)target)
                                          : makeCopyOfValue((const Value*)target));
                freeValue(&operand);
                break;
            } else {
                runtimeError(vm, "VM Error: Pointer does not point to an array for element access.");
                if (indices != indices_inline) free(indices);
                freeValue(&operand);
                return INTERPRET_RUNTIME_ERROR;
            }
        } else if (VALUE_TYPE(operand) == TYPE_ARRAY) {
            array_val_ptr = &operand;
        } else if (frontendIsAether() && dimension_count == 1 &&
                   (isPascalStringType(VALUE_TYPE(operand)) || isPascalCharType(VALUE_TYPE(operand)))) {
            long long text_index = indices[0];
            if (indices != indices_inline) free(indices);
            bool pushed = vmPushTextCharacter(vm, &operand, text_index);
            freeValue(&operand);
            if (!pushed) return INTERPRET_RUNTIME_ERROR;
            break;
        } else {
            if (frontendIsAether()) runtimeError(vm, "[AETH-RUNTIME-INDEX-NOT-ARRAY] cannot index this value: it is not an array. hint: indexing a 1-D array two-dimensionally (dp[i][j]) does this -- a `let dp: Int[]` is flat, so use a single index dp[i * width + j], or build an array of arrays.");
            else runtimeError(vm, "Cannot index this value: it is not an array.");
            if (indices != indices_inline) free(indices);
            freeValue(&operand);
            return INTERPRET_RUNTIME_ERROR;
        }

        // A dynamic array's true dimensionality (e.g. 2 for
        // SetLength(g, 6, 6)) can exceed dimension_count here: the
        // parser always splits `g[i][j]`/`g[i,j]` into one index per
        // opcode, since it cannot know at compile time whether the
        // runtime value will be jagged (each level dimensions==1) or
        // a single flat multi-dim value. When fewer indices were
        // supplied than the array actually has, treat them as
        // selecting a sub-array rather than a final scalar --
        // computeFlatOffset()/calculateArrayTotalSize() below assume
        // dimension_count == array->dimensions and would otherwise
        // read indices[] past its allocated length.
        if (dimension_count < (uint8_t)ARRAY_DIMENSIONS(*array_val_ptr)) {
            Value sliceVal;
            bool slice_oob = false;
            bool slice_ok = makeDynamicArraySliceValue(array_val_ptr, dimension_count, indices, &sliceVal, &slice_oob);
            if (indices != indices_inline) free(indices);
            if (!slice_ok) {
                vmReportArrayElementOutOfBounds(vm);
                if (VALUE_TYPE(operand) == TYPE_POINTER) freeValue(&operand);
                if (using_wrapper) {
                    vmFreeArrayIndexWrapper(&temp_wrapper);
                }
                if (using_snapshot) {
                    freeValue(&shared_snapshot);
                }
                if (vmPascalTakeUnwound(vm)) break;
                return INTERPRET_RUNTIME_ERROR;
            }
            push(vm, sliceVal);
            freeValue(&operand);
            if (using_wrapper) {
                vmFreeArrayIndexWrapper(&temp_wrapper);
            }
            if (using_snapshot) {
                freeValue(&shared_snapshot);
            }
            break;
        }

        /* Bounds-check before computeFlatOffset(), which would otherwise
         * print a location-less line and exit. Note this site's operand
         * cleanup is conditional, unlike the other call site's. */
        if (!vmCheckArrayIndexBounds(vm, array_val_ptr, indices)) {
            if (indices != indices_inline) free(indices);
            if (VALUE_TYPE(operand) == TYPE_POINTER) freeValue(&operand);
            if (using_wrapper) {
                vmFreeArrayIndexWrapper(&temp_wrapper);
            }
            if (using_snapshot) {
                freeValue(&shared_snapshot);
            }
            if (vmPascalTakeUnwound(vm)) break;
            return INTERPRET_RUNTIME_ERROR;
        }

        int offset = computeFlatOffset(array_val_ptr, indices);
        if (indices != indices_inline) free(indices);

        int total_size = calculateArrayTotalSize(array_val_ptr);
        if (offset < 0 || offset >= total_size) {
            vmReportArrayElementOutOfBounds(vm);
            if (VALUE_TYPE(operand) == TYPE_POINTER) freeValue(&operand);
            if (using_wrapper) {
                vmFreeArrayIndexWrapper(&temp_wrapper);
            }
            if (using_snapshot) {
                freeValue(&shared_snapshot);
            }
            if (vmPascalTakeUnwound(vm)) break;
            return INTERPRET_RUNTIME_ERROR;
        }

        if (ARRAY_IS_PACKED(*array_val_ptr)) {
            if (!AS_ARRAY_RAW(*array_val_ptr)) {
                runtimeError(vm, "VM Error: Packed array storage missing.");
                freeValue(&operand);
                if (using_wrapper) {
                    vmFreeArrayIndexWrapper(&temp_wrapper);
                }
                if (using_snapshot) {
                    freeValue(&shared_snapshot);
                }
                return INTERPRET_RUNTIME_ERROR;
            }
            push(vm, makeByte(AS_ARRAY_RAW(*array_val_ptr)[offset]));
        } else {
            push(vm, copyValueForStack(&AS_ARRAY(*array_val_ptr)[offset]));
        }

        freeValue(&operand);
        if (using_wrapper) {
            vmFreeArrayIndexWrapper(&temp_wrapper);
        }
        if (using_snapshot) {
            freeValue(&shared_snapshot);
        }

    } while (0);
    return INTERPRET_OK;
}

InterpretResult pscalNativeLoadElementValue(VM* vm, uint8_t dimension_count) {
    return vmLoadElementValueOp(vm, dimension_count);
}

// CALL_BUILTIN_PROC after its operands are read, the Inc/Dec shortcut aside:
// shared by the dispatch loop and translated programs (vm_native.inc).
// INTERPRET_OK with *halted_out set when the builtin ended the program.
static InterpretResult vmCallBuiltinProcOp(VM* vm, uint16_t builtin_id, uint16_t name_const_idx,
                                           uint8_t arg_count, bool* halted_out) {
    *halted_out = false;

    if (vm->stackTop - vm->stack < arg_count) {
        runtimeError(vm, "VM Error: Stack underflow for built-in arguments.");
        return INTERPRET_RUNTIME_ERROR;
    }

    const char* encoded_name = NULL;
    if (name_const_idx < vm->chunk->constants_count) {
        Value* name_val = &vm->chunk->constants[name_const_idx];
        if (VALUE_TYPE(*name_val) == TYPE_STRING && AS_STRING(*name_val)) {
            encoded_name = AS_STRING(*name_val);
        }
    }

    Value* args = vm->stackTop - arg_count;
    for (int i = 0; i < arg_count; i++) {
        if (__builtin_expect(VALUE_TYPE(args[i]) == TYPE_WIDECHAR, 0)) vmAetherWideCharArgToText(&args[i]);
    }
    const char* builtin_name = getVmBuiltinNameById((int)builtin_id);
    VmBuiltinFn handler = getVmBuiltinHandlerById((int)builtin_id);
    const char* canonical_name = builtin_name;
    int resolved_id = -1;
    int effective_id = (int)builtin_id;
    VmBuiltinMapping mapping;
    bool have_mapping = false;

    /* The registry id baked into the bytecode is only trusted when
     * it agrees with the builtin name compiled alongside it; a
     * mismatch means the bytecode was produced against a different
     * registry layout (stale cache, older binary), and dispatching
     * by that id would run the WRONG builtin. The name is the
     * stable contract — re-resolve by it. */
    /* A call site whose name already resolved to this id (the slot
     * CALL_BUILTIN keeps per name constant, set here too once the names
     * agree) skips the compare: two string compares per call otherwise. */
    _Atomic int* resolved_slot = (vm->chunk->builtin_resolved_ids && name_const_idx < vm->chunk->constants_count)
        ? &vm->chunk->builtin_resolved_ids[name_const_idx] : NULL;
    bool id_known = resolved_slot && handler &&
                    atomic_load_explicit(resolved_slot, memory_order_relaxed) == (int)builtin_id;
    bool id_name_mismatch = !id_known && handler && builtin_name &&
                            encoded_name && *encoded_name &&
                            strcmp(builtin_name, encoded_name) != 0 &&
                            strcasecmp(builtin_name, encoded_name) != 0;
    if (!id_known && !id_name_mismatch && resolved_slot && handler && builtin_name && encoded_name && *encoded_name) {
        atomic_store_explicit(resolved_slot, (int)builtin_id, memory_order_relaxed);
    }
    if ((!handler || !canonical_name || id_name_mismatch) &&
        encoded_name && *encoded_name) {
        have_mapping = getVmBuiltinMapping(encoded_name, &mapping, &resolved_id);
        if (id_name_mismatch && !have_mapping) {
            /* Name unknown to this binary: the id cannot be right
             * either (it names something else), so fail loudly
             * rather than silently running a different builtin. */
            handler = NULL;
            canonical_name = encoded_name;
        }
    } else if (!handler && canonical_name) {
        have_mapping = getVmBuiltinMapping(canonical_name, &mapping, &resolved_id);
    }

    if (have_mapping) {
        handler = mapping.handler;
        canonical_name = mapping.name;
        if (resolved_id >= 0) {
            effective_id = resolved_id;
        }
    }

    const char* effective_name = canonical_name;
    if (!effective_name && encoded_name && *encoded_name) {
        effective_name = encoded_name;
    }

    if (!handler) {
        if (effective_name && *effective_name) {
            runtimeError(vm, "VM Error: Unimplemented or unknown built-in '%s' (id %u) called.",
                         effective_name, builtin_id);
        } else {
            runtimeError(vm, "VM Error: Unknown built-in id %u called.", builtin_id);
        }
        vm->stackTop -= arg_count;
        for (int i = 0; i < arg_count; i++) {
            freeValue(&args[i]);
        }
        return INTERPRET_RUNTIME_ERROR;
    }

    if (gVmBuiltinProfileEnabled && effective_id >= 0 && effective_id <= UINT16_MAX) {
        gVmBuiltinCallCounts[effective_id]++;
    }

    bool needs_lock = vmBuiltinNeedsRunLock(effective_id, effective_name);
    if (needs_lock && !vmRunLock(vm)) {
        vm->stackTop -= arg_count;
        for (int i = 0; i < arg_count; i++) {
            freeValue(&args[i]);
        }
        return vmStopHere(vm);
    }

    const char* context_name = encoded_name && *encoded_name ? encoded_name : effective_name;
    if (!context_name) {
        context_name = builtin_name;
    }
    const char* previous_builtin_name = vm->current_builtin_name;
    vm->current_builtin_name = context_name;

    Value result;
    bool fx_replayed = false;
    EffectMask fx_mask = FX_PURE;
    InterpretResult fx_status = vmApplyFxPolicy(vm, effective_id, effective_name, arg_count, args,
                                                &result, &fx_replayed, &fx_mask);
    if (fx_status != INTERPRET_OK) {
        if (needs_lock) vmRunUnlock(vm);
        vm->current_builtin_name = previous_builtin_name;
        vm->stackTop -= arg_count;
        for (int i = 0; i < arg_count; i++) {
            freeValue(&args[i]);
        }
        return fx_status;
    }
    if (!fx_replayed) {
        result = handler(vm, arg_count, args);
        if (fx_mask != FX_PURE && pscalFxRecordActive()) {
            pscalFxRecordCall(effective_name, arg_count, args, &result);
        }
    }

    if (needs_lock) vmRunUnlock(vm);
    vm->current_builtin_name = previous_builtin_name;

    vm->stackTop -= arg_count;
    for (int i = 0; i < arg_count; i++) {
        freeValue(&args[i]);
    }

    if (VM_FLAG(vm, abort_requested)) {
        freeValue(&result);
        return INTERPRET_RUNTIME_ERROR;
    }
    freeValue(&result);
    if (__builtin_expect(vm->pas_unwind_after_builtin, 0)) {
        vm->pas_unwind_after_builtin = false;
        if (!vmPascalUnwindToTry(vm)) {
            runtimeError(vm, "Unhandled exception.");
            return INTERPRET_RUNTIME_ERROR;
        }
        return INTERPRET_OK;
    }

    if (VM_FLAG(vm, exit_requested)) {
        bool suspend_unwind = vm->suspend_unwind_requested && !vm->abort_requested;
        bool halted = false;
        InterpretResult res = returnFromCall(vm, &halted);
        if (res != INTERPRET_OK) return res;
        if (halted) {
            vm->exit_requested = false;
            vm->suspend_unwind_requested = false;
            { *halted_out = true; return INTERPRET_OK; }
        }
        vm->exit_requested = suspend_unwind;
    }
    return INTERPRET_OK;
}

// CALL_BUILTIN after its operands are read: shared by the dispatch loop and
// translated programs (vm_native.inc). INTERPRET_OK with *halted_out set
// when the builtin ended the program.
static inline __attribute__((always_inline)) InterpretResult vmCallBuiltinOp(VM* vm, uint16_t name_const_idx,
                                                                             uint8_t arg_count, bool* halted_out) {
    *halted_out = false;

    if (vm->stackTop - vm->stack < arg_count) {
        runtimeError(vm, "VM Stack underflow for built-in arguments.");
        return INTERPRET_RUNTIME_ERROR;
    }

    Value* args = vm->stackTop - arg_count;
    for (int i = 0; i < arg_count; i++) {
        if (__builtin_expect(VALUE_TYPE(args[i]) == TYPE_WIDECHAR, 0)) vmAetherWideCharArgToText(&args[i]);
    }
    if (!vm->chunk || name_const_idx >= vm->chunk->constants_count) {
        runtimeError(vm, "VM Error: Invalid built-in name index %u.", name_const_idx);
        return INTERPRET_RUNTIME_ERROR;
    }

    Value* name_val = &vm->chunk->constants[name_const_idx];
    const char* builtin_name_original_case = NULL;
    if (VALUE_TYPE(*name_val) == TYPE_STRING) {
        builtin_name_original_case = AS_STRING(*name_val);
    }

    const char* builtin_name_lower = NULL;
    int lower_idx = getBuiltinLowercaseIndex(vm->chunk, (int)name_const_idx);
    if (lower_idx >= 0 && lower_idx < vm->chunk->constants_count) {
        Value* lower_val = &vm->chunk->constants[lower_idx];
        if (VALUE_TYPE(*lower_val) == TYPE_STRING) {
            builtin_name_lower = AS_STRING(*lower_val);
        }
    }

    int mapped_builtin_id = -1;
    VmBuiltinFn handler = NULL;
    const char* canonical_name = NULL;
    bool have_mapping = false;

    if (vm->chunk && vm->chunk->builtin_resolved_ids &&
        name_const_idx < vm->chunk->constants_count) {
        mapped_builtin_id = atomic_load(&vm->chunk->builtin_resolved_ids[name_const_idx]);
        if (mapped_builtin_id >= 0) {
            handler = getVmBuiltinHandlerById(mapped_builtin_id);
            canonical_name = getVmBuiltinNameById(mapped_builtin_id);
            have_mapping = handler != NULL;
        } else if (mapped_builtin_id == -1) {
            have_mapping = false;
        } else {
            VmBuiltinMapping mapping;
            if (builtin_name_lower && builtin_name_lower[0]) {
                have_mapping = getVmBuiltinMappingCanonical(builtin_name_lower, &mapping, &mapped_builtin_id);
            }
            if (!have_mapping) {
                have_mapping = getVmBuiltinMapping(builtin_name_original_case, &mapping, &mapped_builtin_id);
            }
            if (have_mapping) {
                handler = mapping.handler;
                canonical_name = mapping.name;
            } else {
                mapped_builtin_id = -1;
            }
            atomic_store(&vm->chunk->builtin_resolved_ids[name_const_idx], mapped_builtin_id);
        }
    } else {
        VmBuiltinMapping mapping;
        if (builtin_name_lower && builtin_name_lower[0]) {
            have_mapping = getVmBuiltinMappingCanonical(builtin_name_lower, &mapping, &mapped_builtin_id);
        }
        if (!have_mapping) {
            have_mapping = getVmBuiltinMapping(builtin_name_original_case, &mapping, &mapped_builtin_id);
        }
        if (have_mapping) {
            handler = mapping.handler;
            canonical_name = mapping.name;
        }
    }

    if (handler) {
        bool needs_lock = vmBuiltinNeedsRunLock(mapped_builtin_id,
            canonical_name ? canonical_name : builtin_name_original_case);
        if (needs_lock && !vmRunLock(vm)) {
            vm->stackTop -= arg_count;
            for (int i = 0; i < arg_count; i++) {
                freeValue(&args[i]);
            }
            return vmStopHere(vm);
        }

        const char* context_name = builtin_name_original_case && *builtin_name_original_case
            ? builtin_name_original_case
            : canonical_name;
        const char* previous_builtin_name = vm->current_builtin_name;
        vm->current_builtin_name = context_name;

        Value result;
        bool fx_replayed = false;
        EffectMask fx_mask = FX_PURE;
        InterpretResult fx_status = vmApplyFxPolicy(vm, mapped_builtin_id, context_name, arg_count, args,
                                                    &result, &fx_replayed, &fx_mask);
        if (fx_status != INTERPRET_OK) {
            if (needs_lock) vmRunUnlock(vm);
            vm->current_builtin_name = previous_builtin_name;
            vm->stackTop -= arg_count;
            for (int i = 0; i < arg_count; i++) {
                freeValue(&args[i]);
            }
            return fx_status;
        }
        if (!fx_replayed) {
            result = handler(vm, arg_count, args);
            if (fx_mask != FX_PURE && pscalFxRecordActive()) {
                pscalFxRecordCall(context_name, arg_count, args, &result);
            }
        }

        if (needs_lock) vmRunUnlock(vm);
        vm->current_builtin_name = previous_builtin_name;

        vm->stackTop -= arg_count;
        for (int i = 0; i < arg_count; i++) {
            freeValue(&args[i]);
        }

        if (VM_FLAG(vm, abort_requested)) {
            freeValue(&result);
            return INTERPRET_RUNTIME_ERROR;
        }

        /* An Aether Text counts characters. Many builtins return a
         * TYPE_STRING, so `length(trim(s))`, a TOON getter or
         * sqlite_column_text used directly was measured by bytes
         * (2026-12-02); a variable in between hid it. */
        if (frontendIsAether() && VALUE_TYPE(result) == TYPE_STRING) {
            /* Setting the type clears the payload: put the same string back. */
            StringObj *text = PSCAL_VALUE_PTR(result, StringObj);
            SET_VALUE_TYPE(&result, TYPE_UNICODE_STRING);
            pscalValueSetHeapPtrBits(&result, text);
        }
        const char* type_name = canonical_name ? canonical_name : context_name;
        if (vmBuiltinTypeCached(mapped_builtin_id, type_name) == BUILTIN_TYPE_FUNCTION) {
            push(vm, result);
        } else {
            freeValue(&result);
        }
        if (__builtin_expect(vm->pas_unwind_after_builtin, 0)) {
            vm->pas_unwind_after_builtin = false;
            if (!vmPascalUnwindToTry(vm)) {
                runtimeError(vm, "Unhandled exception.");
                return INTERPRET_RUNTIME_ERROR;
            }
            return INTERPRET_OK;
        }
    } else {
        runtimeError(vm, "VM Error: Unimplemented or unknown built-in '%s' called.", builtin_name_original_case);
        vm->stackTop -= arg_count;
        for (int i = 0; i < arg_count; i++) {
            freeValue(&args[i]);
        }
        return INTERPRET_RUNTIME_ERROR;
    }
    if (VM_FLAG(vm, exit_requested)) {
        if (vmEndedByInterrupt(vm)) {
            return INTERPRET_RUNTIME_ERROR;
        }
        bool suspend_unwind = vm->suspend_unwind_requested && !vm->abort_requested;
        bool halted = false;
        InterpretResult res = returnFromCall(vm, &halted);
        if (res != INTERPRET_OK) return res;
        if (halted) {
            vm->exit_requested = false;
            vm->suspend_unwind_requested = false;
            *halted_out = true;
            return INTERPRET_OK;
        }
        vm->exit_requested = suspend_unwind;
    }
    return INTERPRET_OK;
}

// CALL_USER_PROC's call, shared with the prototype C translation
// (vm_native_spike.inc): the frame for the routine the call site names, its
// arguments converted to the parameter types, its locals nil. False after a
// runtime error.
static inline __attribute__((always_inline)) bool vmCallUserProcAt(VM* vm, size_t call_site, uint16_t name_index,
                                                                   uint8_t declared_arity, uint8_t* return_ip,
                                                                   size_t* target_out) {

    if (vm->stackTop - vm->stack < declared_arity) {
        runtimeError(vm, "VM Error: Stack underflow for call arguments. Expected %u, have %ld.",
                     declared_arity, (long)(vm->stackTop - vm->stack));
        return false;
    }

    Symbol* proc_symbol = vmUserProcSiteLookup(vm, call_site);
    const char* proc_name = proc_symbol ? proc_symbol->name : NULL;
    if (!proc_symbol) {
        if (!vm->chunk || name_index >= vm->chunk->constants_count) {
            runtimeError(vm, "VM Error: Invalid procedure name index %u for CALL_USER_PROC.", name_index);
            return false;
        }

        Value* name_val = &vm->chunk->constants[name_index];
        if (VALUE_TYPE(*name_val) != TYPE_STRING || !AS_STRING(*name_val)) {
            runtimeError(vm, "VM Error: CALL_USER_PROC requires string constant for callee name (index %u).", name_index);
            return false;
        }

        proc_name = AS_STRING(*name_val);
        char lookup_name[MAX_SYMBOL_LENGTH + 1];
        strncpy(lookup_name, proc_name, MAX_SYMBOL_LENGTH);
        lookup_name[MAX_SYMBOL_LENGTH] = '\0';
        toLowerString(lookup_name);

        if (!vm->procedureTable) {
            runtimeError(vm, "VM Error: Procedure table not initialized when calling '%s'.", pscalPlainName(proc_name));
            return false;
        }

        proc_symbol = vmResolveUserProc(vm, lookup_name);
        if (!proc_symbol) {
            runtimeError(vm, "VM Error: Procedure '%s' not found for CALL_USER_PROC.", pscalPlainName(proc_name));
            return false;
        }
        if (!proc_symbol->is_defined || proc_symbol->bytecode_address < 0) {
            runtimeError(vm, "VM Error: Procedure '%s' has no compiled body.",
                         proc_symbol->name ? proc_symbol->name : proc_name);
            return false;
        }
        vmUserProcSiteStore(vm, call_site, proc_symbol);
    }
    if (!vmCheckCallArity(vm, proc_symbol, declared_arity)) {
        return false;
    }

    size_t target_address = (size_t)proc_symbol->bytecode_address;
    if (!vm->chunk || target_address >= (size_t)vm->chunk->count) {
        runtimeError(vm, "VM Error: Procedure '%s' bytecode address %d out of range.",
                     proc_symbol->name ? proc_symbol->name : proc_name,
                     proc_symbol->bytecode_address);
        return false;
    }

    CallFrame* frame = &vm->frames[vm->frameCount++];
    frame->return_address = return_ip;
    frame->slots = vm->stackTop - declared_arity;
    frame->slotCount = 0;

    if (proc_symbol->type_def && proc_symbol->type_def->child_count >= declared_arity) {
        for (int i = 0; i < declared_arity; i++) {
            AST* param_ast = proc_symbol->type_def->children[i];
            Value* arg_val = frame->slots + i;
            if (param_ast->var_type != VALUE_TYPE(*arg_val)) vmConvertToDeclared(vm, arg_val, param_ast->var_type);
        }
    }

    frame->function_symbol = proc_symbol;
    frame->locals_count = proc_symbol->locals_count;
    frame->upvalue_count = proc_symbol->upvalue_count;
    frame->upvalues = NULL;
    frame->owns_upvalues = false;
    frame->closureEnv = NULL;
    frame->discard_result_on_return = false;
    frame->vtable = NULL;

    if (proc_symbol->upvalue_count > 0) {
        if (!vmBindNestedCallUpvalues(vm, frame, proc_symbol)) {
            vm->frameCount--;
            return false;
        }
    }

    for (int i = 0; i < proc_symbol->locals_count; i++) {
        push(vm, makeNil());
    }

    frame->slotCount = (uint16_t)(declared_arity + proc_symbol->locals_count);

    *target_out = target_address;
    return true;
}

// INIT_LOCAL_POINTER: the local becomes a nil pointer typed from the named
// type (shared with translated programs).
static void vmInitLocalPointer(VM* vm, unsigned slot, uint16_t type_name_idx) {
    AST* type_def = NULL;
    Value type_name_val = vm->chunk->constants[type_name_idx];
    if (VALUE_TYPE(type_name_val) == TYPE_STRING && AS_STRING(type_name_val) && AS_STRING(type_name_val)[0] != '\0') {
        // Prefer a named type if available (e.g., pointer to record type)
        AST* looked = vmLookupType(AS_STRING(type_name_val));
        if (looked) {
            type_def = looked;
        } else {
            // A builtin base type (`^integer`): one shared node per name.
            type_def = vmBuiltinPointerBaseNode(AS_STRING(type_name_val));
        }
    }
    CallFrame* frame = &vm->frames[vm->frameCount - 1];
    Value* target_slot = &frame->slots[slot];
    freeValue(target_slot);
    // Initialize pointer with a sensible base_type_node. If type_def is a pointer type
    // use its right child; for basic types, use the type_def directly.
    Value ptr = makeValueForType(TYPE_POINTER, NULL, NULL);
    if (type_def) {
        AST* resolved = type_def;
        if (resolved->type == AST_TYPE_REFERENCE && resolved->right) {
            resolved = resolved->right;
        }
        if (resolved->type == AST_POINTER_TYPE && resolved->right) {
            PTR_BASE_TYPE_NODE(ptr) = resolved->right;
        } else if (resolved->type == AST_VARIABLE || resolved->type == AST_TYPE_IDENTIFIER) {
            PTR_BASE_TYPE_NODE(ptr) = resolved;
        } else {
            PTR_BASE_TYPE_NODE(ptr) = resolved;
        }
    }
    *target_slot = ptr;
}

static void vmNativeLoad(BytecodeChunk* chunk);
static void vmNativeEmit(BytecodeChunk* chunk, HashTable* procedures, const char* path);
typedef InterpretResult (*PscalNativeMainFn)(VM* vm);
static PSCAL_THREAD_LOCAL PscalNativeMainFn gPscalNativeMain;
static PSCAL_THREAD_LOCAL BytecodeChunk* gPscalNativeChunk;
// Bit per code offset: instructions the running translated program has
// (pscalNativeRunVm runs the VM until it reaches one).
static PSCAL_THREAD_LOCAL const unsigned char* gNativeLiveMap;
// pscalNativeRunRange: the stretch of code the VM runs before returning.
static PSCAL_THREAD_LOCAL uint32_t gNativeRunLo, gNativeRunHi;
static InterpretResult vmInterpretStep(VM* vm, BytecodeChunk* chunk, HashTable* globals, HashTable* const_globals,
                                       HashTable* procedures, uint32_t entry);

// Taken for a chunk's first preparation and for the stream globals: short work that never waits.
static pthread_mutex_t vmPrepareLock = PTHREAD_MUTEX_INITIALIZER;

#define VM_STEP_MODE 0
static InterpretResult vmInterpretProgram(VM* vm, BytecodeChunk* chunk, HashTable* globals, HashTable* const_globals,
                                          HashTable* procedures, uint32_t entry);

// The run is over with its last thread, and Ctrl-C works until then.
static InterpretResult vmEndProgram(VM* vm, InterpretResult result) {
    bool ended = true;
    if (!vmThreadPoolIsUntouched(vm)) {
        ended = vmStopWorkers(vm, atomic_load(&vm->ended_by_call) != 0 ? VM_HALT_WAIT_MS : -1);
        (void)vmTakeTaskInterrupt(vm);  // it may have ended a worker's write, and waits on the task still
    }
#if defined(PSCAL_TARGET_IOS)
    gVmRunWasInterrupted = vmEndedByInterrupt(vm);
    pscalRuntimeVmGiveBackInput();
#else
    if (vmEndedByInterrupt(vm)) {
        vmLetGoOfPipes(true);
        vmLeaveOutputPipes();
    }
#endif
    if (!ended) {
        vmHaltProcess(vmRunExitStatus(vm, result));
    }
    return atomic_load(&vm->ended_by_call) > 0 ? INTERPRET_OK : result;
}

void vmForgetInterrupt(void) {
#if defined(PSCAL_TARGET_IOS)
    gVmRunWasInterrupted = false;
#endif
}

/* The finalization sections of a Pascal program's units, the last one first, whatever ended the program but Ctrl-C and
 * a --deny refusal. The exit status is the program's unless a section ends otherwise than by getting to its end. */
static InterpretResult vmRunExitCode(VM* vm, BytecodeChunk* chunk, HashTable* globals, HashTable* const_globals,
                                     HashTable* procedures, InterpretResult result) {
    int status = vmRunExitStatus(vm, result);
    while (vm->exit_code_count > 0 && !vmRunWasInterrupted(vm) && !vmRunWasDenied(vm)) {
        const uint32_t entry = vm->exit_code[--vm->exit_code_count];
        vmReleaseExecutionResources(vm);
        vmPasExcReset(vm);
        vm->pas_try_depth = 0;
        vm->pas_exit_status = 0;
        vm->pas_unwind_after_builtin = false;
        vm->pas_unwound = false;
        vm->exit_requested = false;
        vm->exit_code_done = false;
        atomic_store(&vm->ended_by_call, 0);
        last_io_error = 0;
        push(vm, makeBoolean(true));
        result = vmEndProgram(vm, vmInterpretProgram(vm, chunk, globals, const_globals, procedures, entry));
        if (!vm->exit_code_done) status = vmRunExitStatus(vm, result);
    }
    if (vmRunWasInterrupted(vm) || vmRunWasDenied(vm)) return result;
    atomic_store(&vm->ended_by_call, 1 + (status & 0xFF));
    return INTERPRET_OK;
}

InterpretResult interpretBytecode(VM* vm, BytecodeChunk* chunk, HashTable* globals, HashTable* const_globals,
                                  HashTable* procedures, uint32_t entry) {
#ifdef SUPPRESS_EXIT
    VM* previous = pscalRunOnVm(vm);
#endif
    InterpretResult result = vmInterpretProgram(vm, chunk, globals, const_globals, procedures, entry);
    if (vm && vmIsRootExecutor(vm) && !frontendIsShell()) {
        result = vmEndProgram(vm, result);
        if (vm->exit_code_count > 0) {
            result = vmRunExitCode(vm, chunk, globals, const_globals, procedures, result);
        }
    }
#ifdef SUPPRESS_EXIT
    pscalRunOnVm(previous);
#endif
    return result;
}

#ifdef SUPPRESS_EXIT
void vmStopAfterError(VM* vm) {
    (void)vmStopHere(vm);
}
#endif
#define VM_INTERPRET_NAME vmInterpretProgram
#define VM_INTERPRET_STORAGE static
#endif /* !VM_INTERPRET_SECOND_PASS */

VM_INTERPRET_STORAGE InterpretResult VM_INTERPRET_NAME(VM* vm, BytecodeChunk* chunk, HashTable* globals, HashTable* const_globals, HashTable* procedures, uint32_t entry) {
    if (!vm || !chunk) return INTERPRET_RUNTIME_ERROR;
#if VM_STEP_MODE
    goto native_step_resume;
#endif
    {
        const char* emit_c = getenv("PSCAL_EMIT_C");
        if (emit_c && *emit_c) {
            vmNativeEmit(chunk, procedures, emit_c);
            exit(0);
        }
        vmNativeLoad(chunk);
    }

    /* Defensive: ensure symbol tables exist so DEFINE_GLOBAL and similar ops
     * never dereference an uninitialized pointer (can happen after frontend
     * state swaps on iOS). */
    if (!globals) {
        globals = createHashTable();
    }
    if (!const_globals) {
        const_globals = createHashTable();
    }

    vm->chunk = chunk;
    atomic_store(&vm->uses_screen, 0);

    // VM 2.0 Phase 2a (plan §5.6): one-time-per-chunk prep before any
    // instruction runs. `chunk` can be shared across multiple interpretBytecode()
    // calls (THREAD_CREATE spawns a new VM against the *same* chunk pointer;
    // an embedded shell closure's own chunk can likewise be invoked more than
    // once, potentially from different threads), so this is guarded by
    // vmPrepareLock. By this point the VM 2.0 Phase 2b link step (compiler/
    // bytecode_link.c) has already run -- either in cache.c's
    // loadBytecodeFromCache()/loadBytecodeFromFile() (loaded chunk, before
    // verification) or, for a fresh compile, in the calling frontend's
    // main.c (called once, immediately after saveBytecodeToCache() and
    // before interpretBytecode() -- deliberately NOT inside
    // compileASTToBytecode() itself, since a chunk it returns may still be
    // written to the .bc cache in its pre-link form; see that function's
    // comment) -- both of which happen strictly before any chunk reaches
    // interpretBytecode(), so chunk->global_slots is already populated and
    // chunk->code already has its GET_GSLOT/SET_GSLOT/DEFINE_GLOBAL_SLOT
    // operands rewritten from
    // name indices to slot indices. That ordering matters here specifically
    // because pscalProtectChunkCode() below makes `code` read-only -- the
    // link step's in-place rewrite would not be safe to run after this.
    // Double-checked: the unlocked read must acquire, pairing with the
    // release store below, so a thread that sees `true` also sees the
    // caches table and the protected code it guards.
    if (!atomic_load_explicit(&chunk->prepared_for_execution, memory_order_acquire)) {
        pthread_mutex_lock(&vmPrepareLock);
        if (!atomic_load_explicit(&chunk->prepared_for_execution, memory_order_relaxed)) {
            if (chunk->cache_count > 0 && !chunk->caches) {
                chunk->caches = (CacheSlot*)calloc((size_t)chunk->cache_count, sizeof(CacheSlot));
            }
            if (!chunk->field_hints && chunk->constants_count > 0) {
                // Optional: without it field lookups search, as under -O0.
                chunk->field_hints = (FieldIndexHint*)calloc((size_t)chunk->constants_count,
                                                             sizeof(FieldIndexHint));
                chunk->field_hint_count = chunk->field_hints ? chunk->constants_count : 0;
            }
            if (!chunk->builtin_resolved_ids && chunk->constants_capacity > 0) {
                // A loaded chunk (cache, bytecode file, bundle) comes without
                // the per-site builtin ids a compile allocates. All start
                // unresolved (-2), as a compile's do: each call site resolves
                // its name on its first call, never here. Optional: without
                // it every builtin call looks its name up, about a third of
                // spectral-norm's time.
                _Atomic int* ids = (_Atomic int*)malloc(sizeof(*ids) * (size_t)chunk->constants_capacity);
                if (ids) {
                    for (int i = 0; i < chunk->constants_capacity; ++i) atomic_init(&ids[i], -2);
                    chunk->builtin_resolved_ids = ids;
                }
            }
            bool caches_ok = (chunk->cache_count == 0) || (chunk->caches != NULL);
            // Superinstructions: not under -O0, nor while opcodes are counted
            // or traced one by one. A translated program keeps them: its C
            // was made from the code before fusion, which changes only each
            // run's first byte, and what it hands back to the VM runs fused.
            if (caches_ok && !vm->opt_disabled && !vmOpcodeProfileIsEnabled() &&
                vm->trace_head_instructions <= 0) {
                vmFuseChunk(chunk);
            }
            bool protect_ok = caches_ok && pscalProtectChunkCode(chunk);
            if (caches_ok && protect_ok) {
                atomic_store_explicit(&chunk->prepared_for_execution, true, memory_order_release);
            }
            pthread_mutex_unlock(&vmPrepareLock);
            if (!caches_ok) {
                runtimeError(vm, "VM Error: out of memory allocating global-access cache table.");
                return INTERPRET_RUNTIME_ERROR;
            }
            if (!protect_ok) {
                runtimeError(vm, "VM Error: failed to prepare bytecode for execution.");
                return INTERPRET_RUNTIME_ERROR;
            }
        } else {
            pthread_mutex_unlock(&vmPrepareLock);
        }
    }

    vm->ip = vm->chunk->code + entry;
    vm->lastInstruction = vm->ip;
    vm->abort_requested = false;
    vm->runtime_error_raised = false;
    vm->suspend_unwind_requested = false;
    // A worker whose job was asked to stop keeps stopping in a nested call
    // too: the reset above must not swallow the request.
    vmTaskRearmStopRequest(vm);
    vm->zeroBasedIndexing = frontendIsZeroBasedStrings();
    // Helpers with no VM at hand read the switch from here; a worker thread
    // on iOS starts with its own copy, so set it from the VM it runs.
    if (gPscalOptDisabled != vm->opt_disabled) {
        gPscalOptDisabled = vm->opt_disabled;
    }

    vm->vmGlobalSymbols = globals;    // Store globals table (ensure this is the intended one)
    vm->vmConstGlobalSymbols = const_globals; // Table of constant globals (no locking)
    vm->procedureTable = procedures; // <--- STORED procedureTable
    vmPopulateProcedureAddressCache(vm);

native_step_resume:;
#if defined(PSCAL_TARGET_IOS)
    // A program looks at its task when any task was sent a signal, and now and then in any case. A shell's
    // commands have tasks of their own, so it always looks.
    const bool always_look = frontendIsShell();
    unsigned signal_news = 0;
    int passes_to_look = 0;
#endif
#if VM_USE_COMPUTED_GOTO
    // VM 2.0 Phase 1a: full 256-entry dispatch table (reserved-range dispatch,
    // plan Docs/pscal_vm2_plan.md §5.1). Unused opcode values (holes in the
    // 0x00-0x63 published page, and the whole 0x64-0xFF reserved space) point
    // at LABEL_INVALID so `goto *dispatch_table[instruction_val]` is always
    // safe for any uint8_t opcode byte with no bounds check on the hot path.
    // Filled by the first thread to come here: with a constant table GCC made
    // integer loops 6 % slower on ARM.
    static void *dispatch_table[256];
    static atomic_int dispatch_table_state; // 0 empty, 1 being filled, 2 ready
    if (atomic_load_explicit(&dispatch_table_state, memory_order_acquire) != 2) {
        int empty = 0;
        if (atomic_compare_exchange_strong(&dispatch_table_state, &empty, 1)) {
            for (int dt_i = 0; dt_i < 256; ++dt_i) {
                dispatch_table[dt_i] = &&LABEL_INVALID;
            }
#define OP(name, value, operands, stack_in, stack_out) dispatch_table[value] = &&LABEL_##name;
#include "compiler/opcodes.def"
#undef OP
            atomic_store_explicit(&dispatch_table_state, 2, memory_order_release);
        } else {
            while (atomic_load_explicit(&dispatch_table_state, memory_order_acquire) != 2) {
                sched_yield();
            }
        }
    }
#endif

#if VM_STEP_MODE
    // Entered once per stretch a translated program hands back: look these
    // up once per thread, not each time.
    static _Thread_local signed char step_profile_cached = -1;
    static _Thread_local bool step_exit_flag_ready = false;
    static _Thread_local const volatile bool *step_exit_flag_cached = NULL;
    if (step_profile_cached < 0) step_profile_cached = vmOpcodeProfileIsEnabled() ? 1 : 0;
    if (!step_exit_flag_ready) {
        step_exit_flag_cached = shellRuntimePendingExitFlag();
        step_exit_flag_ready = true;
    }
    bool opcode_profile_enabled = step_profile_cached != 0;
    const volatile bool *pending_exit_flag = step_exit_flag_cached;
#else
    bool opcode_profile_enabled = vmOpcodeProfileIsEnabled();
    const volatile bool *pending_exit_flag = shellRuntimePendingExitFlag();
#endif
#if VM_STEP_MODE
    // native_step 2 (pscalNativeAttend): only the loop-top checks.
    if (vm->native_step == 2) goto native_attend_top;
    goto fetch_instruction;
#endif

    // Initialize stream globals lazily. These are the run's, and its threads
    // find them set: one starting after Close(Output) opened it again.
    if (vm->vmGlobalSymbols && !vm->owningThread) {
        FILE* runtime_stdin = pscalRuntimeVmStdin();
        FILE* runtime_stdout = pscalRuntimeVmStdout();
        FILE* runtime_stderr = pscalRuntimeVmStderr();
        pthread_mutex_lock(&vmPrepareLock);
        Symbol* stdinSym = hashTableLookup(vm->vmGlobalSymbols, "stdin");
        if (stdinSym && stdinSym->value &&
            VALUE_TYPE(*stdinSym->value) == TYPE_FILE &&
            AS_FILE(*stdinSym->value) == NULL) {
            AS_FILE(*stdinSym->value) = runtime_stdin;
        }

        Symbol* stdoutSym = hashTableLookup(vm->vmGlobalSymbols, "stdout");
        if (stdoutSym && stdoutSym->value &&
            VALUE_TYPE(*stdoutSym->value) == TYPE_FILE &&
            AS_FILE(*stdoutSym->value) == NULL) {
            AS_FILE(*stdoutSym->value) = runtime_stdout;
        }

        Symbol* stderrSym = hashTableLookup(vm->vmGlobalSymbols, "stderr");
        if (stderrSym && stderrSym->value &&
            VALUE_TYPE(*stderrSym->value) == TYPE_FILE &&
            AS_FILE(*stderrSym->value) == NULL) {
            AS_FILE(*stderrSym->value) = runtime_stderr;
        }

        Symbol* inputSym = hashTableLookup(vm->vmGlobalSymbols, "input");
        if (inputSym && inputSym->value &&
            VALUE_TYPE(*inputSym->value) == TYPE_FILE &&
            AS_FILE(*inputSym->value) == NULL) {
            AS_FILE(*inputSym->value) = runtime_stdin;
        }

        Symbol* outputSym = hashTableLookup(vm->vmGlobalSymbols, "output");
        if (outputSym && outputSym->value &&
            VALUE_TYPE(*outputSym->value) == TYPE_FILE &&
            AS_FILE(*outputSym->value) == NULL) {
            AS_FILE(*outputSym->value) = runtime_stdout;
        }
        pthread_mutex_unlock(&vmPrepareLock);
    }

    // Establish a base call frame for the main program if none has been
    // installed yet. Threads that set up their own initial frame prior to
    // invoking the interpreter can skip this.
    if (vm->frameCount == 0) {
        CallFrame* baseFrame = &vm->frames[vm->frameCount++];
        baseFrame->return_address = NULL;
        baseFrame->slots = vm->stack;
        baseFrame->function_symbol = NULL;
        baseFrame->slotCount = 0;
        baseFrame->locals_count = 0;
        baseFrame->upvalue_count = 0;
        baseFrame->upvalues = NULL;
        baseFrame->vtable = NULL;
    }

    #ifdef DEBUG
    if (dumpExec) { // from all.txt
        printf("\n--- VM Initial State ---\n");
        printf("IP: %p (offset 0)\n", (void*)vm->ip);
        printf("Stack top: %p (empty)\n", (void*)vm->stackTop);
        printf("Chunk code: %p, Chunk constants: %p\n", (void*)vm->chunk->code, (void*)vm->chunk->constants);
        printf("Global symbol table (for VM): %p\n", (void*)vm->vmGlobalSymbols);
        printf("Const global symbol table: %p\n", (void*)vm->vmConstGlobalSymbols);
        printf("Procedure table (for disassembly): %p\n", (void*)vm->procedureTable); // Debug print
        printf("------------------------\n");
    }
    #endif

#define BINARY_OP(op_char_for_error_msg, current_instruction_code) \
    do { \
        /* Two Doubles: the Double case below, ahead of the ~300 lines of \
         * tests for every other operand kind (a zero divisor goes there to \
         * report). The operands own nothing, so the result replaces them. */ \
        if ((current_instruction_code == ADD || current_instruction_code == SUBTRACT || \
             current_instruction_code == MULTIPLY || current_instruction_code == DIVIDE) && \
            vm->stackTop - vm->stack >= 2 && VALUE_TYPE(vm->stackTop[-1]) == TYPE_DOUBLE && \
            VALUE_TYPE(vm->stackTop[-2]) == TYPE_DOUBLE) { \
            double fdb = VAL_REAL64(vm->stackTop[-1]); \
            double fda = VAL_REAL64(vm->stackTop[-2]); \
            if (current_instruction_code != DIVIDE || fdb != 0.0) { \
                double fdr = current_instruction_code == ADD ? fda + fdb : \
                             current_instruction_code == SUBTRACT ? fda - fdb : \
                             current_instruction_code == MULTIPLY ? fda * fdb : fda / fdb; \
                vm->stackTop[-2] = vmMakeDoubleValue(fdr); \
                vm->stackTop--; \
                break; \
            } \
        } \
        /* Likewise a Single with another real or an integer. */ \
        if (current_instruction_code != MOD && vm->stackTop - vm->stack >= 2 && \
            (VALUE_TYPE(vm->stackTop[-1]) == TYPE_FLOAT || VALUE_TYPE(vm->stackTop[-2]) == TYPE_FLOAT) && \
            vmSingleOpOnStack(vm, current_instruction_code)) break; \
        Value b_val_popped = FAST_POP(); \
        Value a_val_popped = FAST_POP(); \
        Value result_val; \
        bool op_is_handled = false; \
        \
        /* Two integers (any width or sign; two Integers added keep their \
         * own shortcut below): the integer arithmetic at the end, without \
         * the type tests in between, none of which takes an integer pair. \
         * Same overflow, wrap and result type rules. */ \
        if ((current_instruction_code == ADD || current_instruction_code == SUBTRACT || \
             current_instruction_code == MULTIPLY) && \
            isIntegerFamilyType(VALUE_TYPE(a_val_popped)) && isIntegerFamilyType(VALUE_TYPE(b_val_popped)) && \
            !(current_instruction_code == ADD && VALUE_TYPE(a_val_popped) == TYPE_INT32 && \
              VALUE_TYPE(b_val_popped) == TYPE_INT32)) { \
            long long ia = asI64(a_val_popped); \
            long long ib = asI64(b_val_popped); \
            bool uint64_op = VALUE_TYPE(a_val_popped) == TYPE_UINT64 || VALUE_TYPE(b_val_popped) == TYPE_UINT64; \
            long long iresult = 0; \
            unsigned long long uresult = 0; \
            bool overflow; \
            if (uint64_op) { \
                overflow = !vmUInt64Arith(current_instruction_code, a_val_popped, b_val_popped, &uresult); \
            } else if (current_instruction_code == ADD) { \
                overflow = __builtin_add_overflow(ia, ib, &iresult); \
            } else if (current_instruction_code == SUBTRACT) { \
                overflow = __builtin_sub_overflow(ia, ib, &iresult); \
            } else { \
                overflow = __builtin_mul_overflow(ia, ib, &iresult); \
            } \
            if (overflow && vmIntOverflowWraps(vm)) { \
                unsigned long long ua = (unsigned long long)ia, ub = (unsigned long long)ib; \
                unsigned long long wrapped = current_instruction_code == ADD ? ua + ub : \
                                             current_instruction_code == SUBTRACT ? ua - ub : ua * ub; \
                overflow = false; \
                if (uint64_op) uresult = wrapped; else iresult = (long long)wrapped; \
            } \
            if (overflow) { \
                runtimeError(vm, "Runtime Error: Integer overflow."); \
                freeValue(&a_val_popped); \
                freeValue(&b_val_popped); \
                return INTERPRET_RUNTIME_ERROR; \
            } \
            result_val = uint64_op ? makeUInt64(uresult) \
                                   : pscalIntResultLike2(a_val_popped, b_val_popped, iresult); \
            op_is_handled = true; \
        } else \
        /* String/char concatenation for ADD */ \
        if (current_instruction_code == ADD) { \
            /* Optimization: Fast path for common integer arithmetic */ \
            if (VALUE_TYPE(a_val_popped) == TYPE_INT32 && VALUE_TYPE(b_val_popped) == TYPE_INT32) { \
                 long long iresult; \
                 if (__builtin_add_overflow(VAL_INT(a_val_popped), VAL_INT(b_val_popped), &iresult)) { \
                     runtimeError(vm, "Runtime Error: Integer overflow."); \
                     freeValue(&a_val_popped); freeValue(&b_val_popped); \
                     return INTERPRET_RUNTIME_ERROR; \
                 } \
                 result_val = pscalIntResultNarrow(iresult); \
                 op_is_handled = true; \
            } else if (!(frontendHasPointerArithmetic() && \
                         ((VALUE_TYPE(a_val_popped) == TYPE_POINTER && IS_INTLIKE(b_val_popped)) || \
                          (VALUE_TYPE(b_val_popped) == TYPE_POINTER && IS_INTLIKE(a_val_popped))))) { \
                /* (Pascal's and CLike's pointer + integer is pointer arithmetic, below.) */ \
                (void)vmPascalCharArraysAsText(&a_val_popped, &b_val_popped); \
                /* Optimization: Resolve pointers without deep copying for string/char operands */ \
                Value* final_a = &a_val_popped; \
                while (VALUE_TYPE(*final_a) == TYPE_POINTER && AS_POINTER(*final_a)) { \
                    final_a = (Value*)AS_POINTER(*final_a); \
                } \
                Value* final_b = &b_val_popped; \
                while (VALUE_TYPE(*final_b) == TYPE_POINTER && AS_POINTER(*final_b)) { \
                    final_b = (Value*)AS_POINTER(*final_b); \
                } \
                /* A string + anything concatenates (the other side is \
                 * stringified). A char + a non-text value does so only \
                 * under Aether, whose `s[i]` is a one-character Text and \
                 * whose Text + number stringifies (D7); everywhere else a \
                 * char is an ordinal and char +/- int is arithmetic. */ \
                bool concat_text_any = frontendIsAether(); \
                if (IS_STRING(*final_a) || \
                    (IS_CHAR(*final_a) && \
                     (IS_STRING(*final_b) || IS_CHAR(*final_b) || concat_text_any))) { \
                    /* A PSCAL string cannot hold #0 (its text ends \
                     * there): 'a' + #0 + 'b' was silently 'ab'. */ \
                    if (frontendIsPascal() && \
                        ((IS_CHAR(*final_a) && AS_CHAR(*final_a) == 0) || \
                         (IS_CHAR(*final_b) && AS_CHAR(*final_b) == 0))) { \
                        runtimeError(vm, "Runtime Error: a string cannot hold #0 in PSCAL (the text would end there); use an array of Char or a byte array for data with zero bytes."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    char a_buffer[5] = {0}; \
                    char b_buffer[5] = {0}; \
                    char* coerced_b = NULL; \
                    const char* s_a = NULL; \
                    const char* s_b = NULL; \
                    VarType result_type = \
                        (VALUE_TYPE(*final_a) == TYPE_UNICODE_STRING || VALUE_TYPE(*final_b) == TYPE_UNICODE_STRING || \
                         VALUE_TYPE(*final_a) == TYPE_WIDECHAR || VALUE_TYPE(*final_b) == TYPE_WIDECHAR) \
                        ? TYPE_UNICODE_STRING \
                        : TYPE_STRING; \
                    if (IS_STRING(*final_a)) { \
                        s_a = AS_STRING(*final_a) ? AS_STRING(*final_a) : ""; \
                    } else { \
                        if (VALUE_TYPE(*final_a) == TYPE_WIDECHAR) { \
                            encodeUtf8Codepoint((uint32_t)AS_CHAR(*final_a), a_buffer); \
                        } else { \
                            a_buffer[0] = (char)AS_CHAR(*final_a); \
                        } \
                        s_a = a_buffer; \
                    } \
                    if (IS_STRING(*final_b)) { \
                        s_b = AS_STRING(*final_b) ? AS_STRING(*final_b) : ""; \
                    } else if (IS_CHAR(*final_b)) { \
                        if (VALUE_TYPE(*final_b) == TYPE_WIDECHAR) { \
                            encodeUtf8Codepoint((uint32_t)AS_CHAR(*final_b), b_buffer); \
                        } else { \
                            b_buffer[0] = (char)AS_CHAR(*final_b); \
                        } \
                        s_b = b_buffer; \
                    } else { \
                        coerced_b = vmStringifyValueForConcat(final_b); \
                        if (!coerced_b) { \
                            runtimeError(vm, "Runtime Error: Failed to stringify right operand for concatenation."); \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            return INTERPRET_RUNTIME_ERROR; \
                        } \
                        s_b = coerced_b; \
                    } \
                    size_t len_a = strlen(s_a); \
                    size_t len_b = strlen(s_b); \
                    if (len_b > SIZE_MAX - len_a - 1) { \
                        free(coerced_b); \
                        runtimeError(vm, "Runtime Error: String concatenation overflow."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    size_t total_len = len_a + len_b; \
                    char* temp_concat_buffer = NULL; \
                    StringObj *a_concat_obj = (final_a == &a_val_popped && VALUE_TYPE(a_val_popped) == TYPE_STRING) \
                        ? PSCAL_VALUE_PTR(a_val_popped, StringObj) : NULL; \
                    /* VM 2.0 Phase 4j (Stage B): this realloc-in-place fast \
                     * path mutates a_val_popped's buffer directly -- only \
                     * safe when nothing else shares this StringObj (e.g. a \
                     * retain-shared string constant/variable copyValueForStack \
                     * now hands out): reallocating/nulling a shared buffer \
                     * here corrupted every other alias, including the \
                     * bytecode constant pool's own permanent copy of a \
                     * string literal used in more than one concatenation. \
                     * Falls through to the always-safe fresh-malloc path \
                     * whenever the object is still shared. */ \
                    if (a_concat_obj && a_concat_obj->buffer && \
                        atomic_load_explicit(&a_concat_obj->header.refcount, memory_order_acquire) == 1) { \
                        temp_concat_buffer = (char*)realloc(a_concat_obj->buffer, total_len + 1); \
                        if (!temp_concat_buffer) { \
                            free(coerced_b); \
                            runtimeError(vm, "Runtime Error: Realloc failed for string concatenation buffer."); \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            return INTERPRET_RUNTIME_ERROR; \
                        } \
                        memcpy(temp_concat_buffer + len_a, s_b, len_b); \
                        temp_concat_buffer[total_len] = '\0'; \
                        a_concat_obj->buffer = NULL; \
                    } else { \
                        temp_concat_buffer = (char*)malloc(total_len + 1); \
                        if (!temp_concat_buffer) { \
                            free(coerced_b); \
                            runtimeError(vm, "Runtime Error: Malloc failed for string concatenation buffer."); \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            return INTERPRET_RUNTIME_ERROR; \
                        } \
                        memcpy(temp_concat_buffer, s_a, len_a); \
                        memcpy(temp_concat_buffer + len_a, s_b, len_b); \
                        temp_concat_buffer[total_len] = '\0'; \
                    } \
                    result_val = makeOwnedString(temp_concat_buffer, total_len); \
                    { \
                        /* Re-tag after the retype below stomps .bits back to \
                         * a nil-pointer placeholder -- reset_rs is the real \
                         * StringObj makeOwnedString already allocated. */ \
                        StringObj *reset_rs = PSCAL_VALUE_PTR(result_val, StringObj); \
                        SET_VALUE_TYPE(&result_val, result_type); \
                        pscalValueSetHeapPtrBits(&result_val, reset_rs); \
                    } \
                    free(coerced_b); \
                    freeValue(&a_val_popped); freeValue(&b_val_popped); \
                    op_is_handled = true; \
                } else if (IS_STRING(*final_b) || (IS_CHAR(*final_b) && concat_text_any)) { \
                    char* coerced_a = vmStringifyValueForConcat(final_a); \
                    char b_buffer[5] = {0}; \
                    const char* s_a = NULL; \
                    const char* s_b = NULL; \
                    VarType result_type = \
                        (VALUE_TYPE(*final_b) == TYPE_UNICODE_STRING || VALUE_TYPE(*final_b) == TYPE_WIDECHAR) \
                        ? TYPE_UNICODE_STRING \
                        : TYPE_STRING; \
                    if (!coerced_a) { \
                        runtimeError(vm, "Runtime Error: Failed to stringify left operand for concatenation."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    s_a = coerced_a; \
                    if (IS_STRING(*final_b)) { \
                        s_b = AS_STRING(*final_b) ? AS_STRING(*final_b) : ""; \
                    } else { \
                        if (VALUE_TYPE(*final_b) == TYPE_WIDECHAR) { \
                            encodeUtf8Codepoint((uint32_t)AS_CHAR(*final_b), b_buffer); \
                        } else { \
                            b_buffer[0] = (char)AS_CHAR(*final_b); \
                        } \
                        s_b = b_buffer; \
                    } \
                    size_t len_a = strlen(s_a); \
                    size_t len_b = strlen(s_b); \
                    if (len_b > SIZE_MAX - len_a - 1) { \
                        free(coerced_a); \
                        runtimeError(vm, "Runtime Error: String concatenation overflow."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    size_t total_len = len_a + len_b; \
                    char* temp_concat_buffer = (char*)malloc(total_len + 1); \
                    if (!temp_concat_buffer) { \
                        free(coerced_a); \
                        runtimeError(vm, "Runtime Error: Malloc failed for string concatenation buffer."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    memcpy(temp_concat_buffer, s_a, len_a); \
                    memcpy(temp_concat_buffer + len_a, s_b, len_b); \
                    temp_concat_buffer[total_len] = '\0'; \
                    result_val = makeOwnedString(temp_concat_buffer, total_len); \
                    { \
                        /* Re-tag after the retype below stomps .bits back to \
                         * a nil-pointer placeholder -- reset_rs is the real \
                         * StringObj makeOwnedString already allocated. */ \
                        StringObj *reset_rs = PSCAL_VALUE_PTR(result_val, StringObj); \
                        SET_VALUE_TYPE(&result_val, result_type); \
                        pscalValueSetHeapPtrBits(&result_val, reset_rs); \
                    } \
                    free(coerced_a); \
                    freeValue(&a_val_popped); freeValue(&b_val_popped); \
                    op_is_handled = true; \
                } else { \
                    /* Fallback for non-string types: preserve original pointer resolution behavior */ \
                    while (VALUE_TYPE(a_val_popped) == TYPE_POINTER && AS_POINTER(a_val_popped)) { \
                        Value tmp = copyValueForStack(AS_POINTER(a_val_popped)); \
                        freeValue(&a_val_popped); \
                        a_val_popped = tmp; \
                    } \
                    while (VALUE_TYPE(b_val_popped) == TYPE_POINTER && AS_POINTER(b_val_popped)) { \
                        Value tmp = copyValueForStack(AS_POINTER(b_val_popped)); \
                        freeValue(&b_val_popped); \
                        b_val_popped = tmp; \
                    } \
                } \
            } \
        } \
        \
        /* Char +/- intlike handled as numeric ordinal operations */ \
\
        /* Enum +/- intlike */ \
        if (!op_is_handled) { \
            if (current_instruction_code == ADD || current_instruction_code == SUBTRACT) { \
                bool a_enum_b_int = (VALUE_TYPE(a_val_popped) == TYPE_ENUM && IS_INTLIKE(b_val_popped)); \
                bool a_int_b_enum = (IS_INTLIKE(a_val_popped) && VALUE_TYPE(b_val_popped) == TYPE_ENUM); \
                if (a_enum_b_int || a_int_b_enum) { \
                    Value enum_value = a_enum_b_int ? a_val_popped : b_val_popped; \
                    Value int_val  = a_enum_b_int ? b_val_popped : a_val_popped; \
                    long long delta = asI64(int_val); \
                    int new_ord = AS_ENUM(enum_value).ordinal + \
                        ((current_instruction_code == ADD) ? (int)delta : -(int)delta); \
                    if (ENUM_META(enum_value) && \
                        (new_ord < 0 || new_ord >= ENUM_META(enum_value)->member_count)) { \
                        runtimeError(vm, "Runtime Error: Enum '%s' out of range.", \
                                     AS_ENUM(enum_value).enum_name ? AS_ENUM(enum_value).enum_name : "<anon>"); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    result_val = makeEnum(AS_ENUM(enum_value).enum_name, new_ord); \
                    ENUM_META(result_val) = ENUM_META(enum_value); \
                    ENUM_TYPE_DEF(result_val) = ENUM_TYPE_DEF(enum_value); \
                    op_is_handled = true; \
                } \
            } \
        } \
        \
        /* Set union/difference/intersection */ \
        if (!op_is_handled) { \
            if (VALUE_TYPE(a_val_popped) == TYPE_SET && VALUE_TYPE(b_val_popped) == TYPE_SET) { \
                switch (current_instruction_code) { \
                    case ADD: \
                        result_val = setUnion(a_val_popped, b_val_popped); \
                        break; \
                    case SUBTRACT: \
                        result_val = setDifference(a_val_popped, b_val_popped); \
                        break; \
                    case MULTIPLY: \
                        result_val = setIntersection(a_val_popped, b_val_popped); \
                        break; \
                    default: \
                        runtimeError(vm, "Runtime Error: Unsupported set operation '%s'.", op_char_for_error_msg); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                } \
                op_is_handled = true; \
            } \
        } \
        \
        /* Pascal and CLike pointer arithmetic: p + n, p - n, q - p. */ \
        if (!op_is_handled && frontendHasPointerArithmetic() && \
            (current_instruction_code == ADD || current_instruction_code == SUBTRACT) && \
            (VALUE_TYPE(a_val_popped) == TYPE_POINTER || VALUE_TYPE(b_val_popped) == TYPE_POINTER)) { \
            int parith = vmPascalPointerArith(vm, current_instruction_code, &a_val_popped, &b_val_popped, &result_val); \
            if (parith < 0) { \
                freeValue(&a_val_popped); freeValue(&b_val_popped); \
                return INTERPRET_RUNTIME_ERROR; \
            } \
            if (parith > 0) op_is_handled = true; \
        } \
        /* Currency (Free Pascal): exact fixed point, see vmCurrencyArith. */ \
        if (!op_is_handled && vmCurrencyInvolved(&a_val_popped, &b_val_popped) && \
            (current_instruction_code == ADD || current_instruction_code == SUBTRACT || \
             current_instruction_code == MULTIPLY || current_instruction_code == DIVIDE)) { \
            if (!vmCurrencyArith(vm, current_instruction_code, &a_val_popped, &b_val_popped, &result_val)) { \
                freeValue(&a_val_popped); freeValue(&b_val_popped); \
                if (vmPascalTakeUnwound(vm)) break; \
                return INTERPRET_RUNTIME_ERROR; \
            } \
            op_is_handled = true; \
        } \
        /* Numeric arithmetic (INTEGER/BYTE/WORD/REAL) */ \
        if (!op_is_handled) { \
            if (IS_NUMERIC(a_val_popped) && IS_NUMERIC(b_val_popped)) { \
                bool a_real = IS_REAL(a_val_popped); \
                bool b_real = IS_REAL(b_val_popped); \
                if ((VALUE_TYPE(a_val_popped) == TYPE_FLOAT || VALUE_TYPE(b_val_popped) == TYPE_FLOAT) && \
                    (VALUE_TYPE(a_val_popped) == TYPE_FLOAT || !a_real) && \
                    (VALUE_TYPE(b_val_popped) == TYPE_FLOAT || !b_real) && \
                    current_instruction_code != MOD && frontendHasMachineArithmetic()) { \
                    /* Free Pascal and C: Single with Single or an integer is Single \
                     * (the integer converted first); with a Double it is a Double. */ \
                    float fa = asFlt(a_val_popped); \
                    float fb = asFlt(b_val_popped); \
                    if (current_instruction_code == DIVIDE && fb == 0.0f) { \
                        /* Pascal: EZeroDivide, which a try can catch. */ \
                        if (vmPascalRaiseRuntime(vm, "EZeroDivide", "Division by zero", false)) { \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            vmPascalTakeUnwound(vm); \
                            break; \
                        } \
                        runtimeError(vm, "Runtime Error: Division by zero."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    switch (current_instruction_code) { \
                        case ADD:      result_val = makeFloat(fa + fb); break; \
                        case SUBTRACT: result_val = makeFloat(fa - fb); break; \
                        case MULTIPLY: result_val = makeFloat(fa * fb); break; \
                        case DIVIDE:   result_val = makeFloat(fa / fb); break; \
                        default: \
                            runtimeError(vm, "Runtime Error: Invalid arithmetic opcode %d for real numbers.", current_instruction_code); \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            return INTERPRET_RUNTIME_ERROR; \
                    } \
                } else if ((a_real || b_real) && \
                    !vmInvolvesExtended(VALUE_TYPE(a_val_popped), VALUE_TYPE(b_val_popped))) { \
                    double da = asDbl(a_val_popped); \
                    double db = asDbl(b_val_popped); \
                    if (current_instruction_code == DIVIDE && db == 0.0) { \
                        /* Pascal: EZeroDivide, which a try can catch. */ \
                        if (vmPascalRaiseRuntime(vm, "EZeroDivide", "Division by zero", false)) { \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            vmPascalTakeUnwound(vm); \
                            break; \
                        } \
                        runtimeError(vm, "Runtime Error: Division by zero."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    switch (current_instruction_code) { \
                        case ADD:      result_val = vmMakeDoubleValue(da + db); break; \
                        case SUBTRACT: result_val = vmMakeDoubleValue(da - db); break; \
                        case MULTIPLY: result_val = vmMakeDoubleValue(da * db); break; \
                        case DIVIDE:   result_val = vmMakeDoubleValue(da / db); break; \
                        default: \
                            runtimeError(vm, "Runtime Error: Invalid arithmetic opcode %d for real numbers.", current_instruction_code); \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            return INTERPRET_RUNTIME_ERROR; \
                    } \
                } else if (a_real || b_real) { \
                    /* asLd reads its operands; it never retypes them. */ \
                    long double fa = asLd(a_val_popped); \
                    long double fb = asLd(b_val_popped); \
                    if (current_instruction_code == DIVIDE && fb == 0.0L) { \
                        /* Pascal: EZeroDivide, which a try can catch. */ \
                        if (vmPascalRaiseRuntime(vm, "EZeroDivide", "Division by zero", false)) { \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            vmPascalTakeUnwound(vm); \
                            break; \
                        } \
                        runtimeError(vm, "Runtime Error: Division by zero."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    switch (current_instruction_code) { \
                        case ADD:      result_val = makeLongDouble(fa + fb); break; \
                        case SUBTRACT: result_val = makeLongDouble(fa - fb); break; \
                        case MULTIPLY: result_val = makeLongDouble(fa * fb); break; \
                        case DIVIDE:   result_val = makeLongDouble(fa / fb); break; \
                        default: \
                            runtimeError(vm, "Runtime Error: Invalid arithmetic opcode %d for real numbers.", current_instruction_code); \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            return INTERPRET_RUNTIME_ERROR; \
                    } \
                } else { \
                    long long ia = asI64(a_val_popped); \
                    long long ib = asI64(b_val_popped); \
                    if (current_instruction_code == DIVIDE && ib == 0) { \
                        runtimeError(vm, "Runtime Error: Division by zero (integer)."); \
                        freeValue(&a_val_popped); freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } \
                    long long iresult = 0; \
                    bool overflow = false; \
                    /* A UINT64 operand: exact unsigned arithmetic, not the \
                     * signed reading of its bits (2^63 - 1 was an overflow). */ \
                    bool uint64_op = (VALUE_TYPE(a_val_popped) == TYPE_UINT64 || \
                                      VALUE_TYPE(b_val_popped) == TYPE_UINT64); \
                    unsigned long long uresult = 0; \
                    switch (current_instruction_code) { \
                        case ADD: \
                        case SUBTRACT: \
                        case MULTIPLY: \
                            if (uint64_op) { \
                                overflow = !vmUInt64Arith(current_instruction_code, a_val_popped, b_val_popped, &uresult); \
                            } else if (current_instruction_code == ADD) { \
                                overflow = __builtin_add_overflow(ia, ib, &iresult); \
                            } else if (current_instruction_code == SUBTRACT) { \
                                overflow = __builtin_sub_overflow(ia, ib, &iresult); \
                            } else { \
                                overflow = __builtin_mul_overflow(ia, ib, &iresult); \
                            } \
                            break; \
                        case DIVIDE: \
                            result_val = makeReal(asDbl(a_val_popped) / asDbl(b_val_popped)); \
                            break; \
                        case MOD: \
                            iresult = (ib == 0 || ib == -1) ? 0 : ia % ib; \
                            break; \
        default: \
                            runtimeError(vm, "Runtime Error: Invalid arithmetic opcode %d for integers.", current_instruction_code); \
                            freeValue(&a_val_popped); freeValue(&b_val_popped); \
                            return INTERPRET_RUNTIME_ERROR; \
                    } \
                    if (overflow && current_instruction_code != DIVIDE && current_instruction_code != MOD && \
                        vmIntOverflowWraps(vm)) { \
                        /* Free Pascal without {$Q+}: the result wraps. */ \
                        unsigned long long ua = (unsigned long long)ia, ub = (unsigned long long)ib; \
                        unsigned long long wrapped = current_instruction_code == ADD ? ua + ub : \
                                                     current_instruction_code == SUBTRACT ? ua - ub : ua * ub; \
                        overflow = false; \
                        if (uint64_op) uresult = wrapped; else iresult = (long long)wrapped; \
                    } \
                    if (current_instruction_code == DIVIDE) { \
                        /* result_val already set for division */ \
                    } else if (uint64_op && !overflow && current_instruction_code != MOD) { \
                        result_val = makeUInt64(uresult); \
                    } else if (overflow) { \
                        runtimeError(vm, "Runtime Error: Integer overflow."); \
                        freeValue(&a_val_popped); \
                        freeValue(&b_val_popped); \
                        return INTERPRET_RUNTIME_ERROR; \
                    } else { \
                        result_val = pscalIntResultLike2(a_val_popped, b_val_popped, iresult); \
                    } \
                } \
                op_is_handled = true; \
            } \
        } \
        \
        if (!op_is_handled) { \
            runtimeError(vm, "Runtime Error: Operands must be numbers for arithmetic operation '%s' (or strings/chars for '+'). Got %s and %s", \
                         op_char_for_error_msg, varTypeToString(VALUE_TYPE(a_val_popped)), varTypeToString(VALUE_TYPE(b_val_popped))); \
            freeValue(&a_val_popped); \
            freeValue(&b_val_popped); \
            return INTERPRET_RUNTIME_ERROR; \
        } \
        FAST_PUSH(result_val); \
        VM_FREE_TEMP(&a_val_popped); \
        VM_FREE_TEMP(&b_val_popped); \
    } while (false)

    // Ends an opcode that can only stop the program through runtimeError, and
    // goes straight to the next fetch. The checks at the top of the loop still
    // run after every call, builtin and backward jump, so a loop always reaches
    // them, and any instruction that can set an exit or abort flag ends in a
    // plain `break`. Those checks took 10% to 13% of the time in compute loops.
#define VM_NEXT_SIMPLE() \
    if (!__builtin_expect(VM_FLAG(vm, runtime_error_raised), 0)) goto fetch_instruction
// VM_NEXT_SIMPLE for an opcode that took the loop-top checks before the hot
// path work (element and indirect access, integer division, INC_LOCAL):
// like VM_NEXT_SIMPLE it is only for an opcode that can stop the program
// through runtimeError alone. -O0 keeps the checks after it.
#define VM_NEXT_OPT() \
    if (!vm->opt_disabled && !__builtin_expect(VM_FLAG(vm, runtime_error_raised), 0)) goto fetch_instruction

#if !VM_STEP_MODE
    if (gPscalNativeMain && chunk == gPscalNativeChunk && entry == 0) {
        return gPscalNativeMain(vm);
    }
#endif
    uint8_t instruction_val;
    unsigned wide_slot = 0; // WIDE_LOCAL's byte, for the instruction it holds
    for (;;) {
#if VM_STEP_MODE
native_attend_top:;
#endif
#if defined(PSCAL_TARGET_IOS)
        /* `kill` cancels a job's thread, and a loop that makes no calls has no other place to
         * stop. Between instructions it holds no lock. */
        pthread_testcancel();
        if (vmIsRootExecutor(vm) && (always_look || passes_to_look-- == 0 ||
                                     signal_news != __atomic_load_n(&gVprocSignalNews, __ATOMIC_RELAXED))) {
            signal_news = __atomic_load_n(&gVprocSignalNews, __ATOMIC_RELAXED);
            passes_to_look = 0;  // until nothing was found
            if (vprocWaitIfStopped(vprocCurrent())) {
                if (vmIosDebugEnabled()) {
                    long ip_offset = -1;
                    if (vm->chunk && vm->chunk->code && vm->ip) {
                        ip_offset = (long)(vm->ip - vm->chunk->code);
                    }
                    vmIosDebugLogf("[vm-loop] root stop-wait returned vm=%p ip=%ld abort=%d exit=%d suspend=%d",
                                   (void*)vm,
                                   ip_offset,
                                   vm->abort_requested ? 1 : 0,
                                   vm->exit_requested ? 1 : 0,
                                   vm->suspend_unwind_requested ? 1 : 0);
                }
                continue;
            }
            /* A frontend on the shell's thread can't be cancelled, so it stops here. */
            if (vprocTaskKilledHere() && !vm->exit_requested) {
                vm->exit_requested = true;
                vm->current_builtin_name = "signal";
            }
            if (vprocTaskInterruptedHere()) {
                (void)vmTakeTaskInterrupt(vm);
            } else if (!vprocTaskKilledHere()) {
                passes_to_look = 1000;
            }
        }
#endif
        // Both consumers below are no-ops unless a signal flag or one of
        // these VM flags is set, so test those inline first: this check runs
        // before every instruction. A task's cancel/kill arrives as its VM's
        // abort_requested (vmThreadRequestStop); a pause has no such flag,
        // so its slot's `paused` is tested here too.
        if (pscalRuntimeSignalAttention() || vmStopFlags(vm) ||
            (vm->threadOwner && vmStopFlags(vm->threadOwner)) ||
            (vm->owningThread &&
             atomic_load_explicit(&vm->owningThread->paused, memory_order_relaxed))) {
            // A halt, or a thread's uncaught Pascal raise, whose message is
            // printed (vmBuiltinPascalRaiseCheck): this is the root VM
            // stopping. Tested before anything can take abort_requested for
            // an interrupt.
            if (atomic_load(&vm->ended_by_call) != 0) {
                return vmStopHere(vm);
            }
            if (vmConsumeSuspendRequest(vm)) {
                /* Marked as a cooperative stop request; unwind below via exit_requested. */
            }
            if (vmConsumeInterruptFlags(vm)) {
                /* VM abort flag is set; let the normal exit/abort handling run. */
            }
        }
        if (pending_exit_flag && *pending_exit_flag) {
            shellRuntimeMaybeRequestPendingExit(vm);
        }
        // The previous instruction reported an error but did not return one
        // (a push()/pop()/peek() failure, or a handler that reports and
        // falls through). Stop here. The unwind below is for exits and
        // interrupts: it leaves one frame and carries on, and at top level
        // it halts with INTERPRET_OK, so a failed program would exit 0.
        // Code that clears abort_requested after reporting has handled the
        // error itself (the shell recovers from some builtin failures that
        // way), so that case carries on as before.
        if (VM_FLAG(vm, runtime_error_raised)) {
            if (vm->abort_requested) {
                return INTERPRET_RUNTIME_ERROR;
            }
            vm->runtime_error_raised = false;
        }
        if (vmStopFlags(vm) && (vm->exit_requested || vm->abort_requested)) {
            // The flag can also land between the test above and this one;
            // here it would be unwound as an interrupt and cleared.
            if (atomic_load(&vm->ended_by_call) != 0) {
                return vmStopHere(vm);
            }
            // A stop request for this worker's job (which may land after the
            // check above) ends the job; it is not an Exit that leaves one
            // frame. See vmThreadRequestStop.
            if (vmTaskStopIfRequested(vm)) {
                return INTERPRET_RUNTIME_ERROR;
            }
            if (shellRuntimeShouldDeferExit(vm)) {
                continue;
            }
            // Ctrl-C ends the program, and not only the routine it is in.
            if (vmEndedByInterrupt(vm)) {
                vm->abort_requested = true;
                return INTERPRET_RUNTIME_ERROR;
            }
            bool suspend_unwind = vm->suspend_unwind_requested && !vm->abort_requested;
            bool halted = false;
            InterpretResult res = returnFromCall(vm, &halted);
            if (res != INTERPRET_OK) {
                return res;
            }
            if (halted) {
                vm->exit_requested = false;
                vm->abort_requested = false;
                vm->suspend_unwind_requested = false;
                return INTERPRET_OK;
            }
            vm->exit_requested = suspend_unwind;
            vm->abort_requested = false;
            continue;
        }
fetch_instruction:
#if VM_STEP_MODE
        if (vm->native_step == 4) {
            ptrdiff_t at_ = vm->ip - vm->chunk->code;
            if (vm->chunk != gPscalNativeChunk || at_ < (ptrdiff_t)gNativeRunLo || at_ >= (ptrdiff_t)gNativeRunHi) {
                vm->native_step_done = 1;
                return INTERPRET_OK;
            }
        } else if (vm->native_step == 3) {
            // pscalNativeRunVm: run until the translated program has the
            // next instruction.
            ptrdiff_t at_ = vm->ip - vm->chunk->code;
            if (vm->chunk == gPscalNativeChunk && at_ >= 0 && at_ < vm->chunk->count &&
                (gNativeLiveMap[at_ >> 3] >> (at_ & 7) & 1)) {
                vm->native_step_done = 1;
                return INTERPRET_OK;
            }
        } else if (vm->native_step++ > 1) {
            vm->native_step_done = 1;
            return INTERPRET_OK;
        }
#endif
        vm->lastInstruction = vm->ip;
/* #ifdef DEBUG
        if (dumpExec) {
            fprintf(stderr,"VM Stack: ");
            for (Value* slot = vm->stack; slot < vm->stackTop; slot++) {
                fprintf(stderr,"[ ");
                printValueToStream(*slot, stderr);
                fprintf(stderr," ]");
            }
            fprintf(stderr,"\n");
            disassembleInstruction(vm->chunk, (int)(vm->ip - vm->chunk->code), vm->procedureTable);
        }
        #endif */
        //vmDumpStackInfo(vm); // Call new helper at the start of each instruction

        instruction_val = READ_BYTE();
        if (opcode_profile_enabled) {
            vmOpcodeProfileRecord(instruction_val);
        }
        if (vm->trace_head_instructions > 0) { // tracing, --step or --max-steps
            if (vm->stepper) {
                if (!pscalStepAt(vm)) { // interrupted: the top of the loop acts on it
                    vm->ip--;
                    continue;
                }
            } else if (vm->trace_head_instructions != VM_WATCH_ONLY &&
                       vm->trace_executed < vm->trace_head_instructions) {
                int offset = (int)(vm->ip - vm->chunk->code) - 1;
                long stacksz = (long)(vm->stackTop - vm->stack);
                fprintf(stderr, "[VM-TRACE] IP=%04d OPC=%u STACK=%ld\n", offset, (unsigned)instruction_val, stacksz);
                vm->trace_executed++;
            }
            if (vm->step_limit > 0 && vm->steps_run++ >= vm->step_limit) {
                vmReportStepLimit(vm);
                return INTERPRET_RUNTIME_ERROR;
            }
        }
#if VM_USE_COMPUTED_GOTO
        goto *dispatch_table[instruction_val];

#define OP(name, value, operands, stack_in, stack_out) \
LABEL_##name: \
        instruction_val = name; \
        goto dispatch_switch;
#include "compiler/opcodes.def"
#undef OP
LABEL_INVALID:
        instruction_val = OPCODE_COUNT;
        goto dispatch_switch;
#else
        goto dispatch_switch;
#endif

// A fused run that its fast path does not take: execute it unfused, from
// its first instruction, whose operand bytes follow the rewritten opcode.
fused_fallback:
        vm->ip = (uint8_t*)vm->lastInstruction + 1;
        instruction_val = pscalFusedFirstOpcode(*vm->lastInstruction);

dispatch_switch:
        switch (instruction_val) {
#define VM_FUSED_DISPATCH(CALL) \
                switch (CALL) { \
                    case VM_FUSED_NEXT: VM_NEXT_SIMPLE(); break; \
                    case VM_FUSED_LOOP_TOP: break; \
                    case VM_FUSED_ERROR: return INTERPRET_RUNTIME_ERROR; \
                    default: goto fused_fallback; \
                } \
                break
            case LOCAL_LOCAL_OP:         VM_FUSED_DISPATCH(vmFusedPushLocal(vm));
            case LOCAL_CONST_OP:         VM_FUSED_DISPATCH(vmFusedPushConst(vm));
            case LOCAL_CONST16_OP:       VM_FUSED_DISPATCH(vmFusedPushConst16(vm));
            case LOCAL_ONE_OP:           VM_FUSED_DISPATCH(vmFusedPushOne(vm));
            case LOCAL_IMM8_OP:          VM_FUSED_DISPATCH(vmFusedPushImm8(vm));
            case LOCAL_LOCAL_CMP_JUMP:   VM_FUSED_DISPATCH(vmFusedCmpJumpLocal(vm));
            case LOCAL_CONST_CMP_JUMP:   VM_FUSED_DISPATCH(vmFusedCmpJumpConst(vm));
            case LOCAL_CONST16_CMP_JUMP: VM_FUSED_DISPATCH(vmFusedCmpJumpConst16(vm));
            case LOCAL_ONE_CMP_JUMP:     VM_FUSED_DISPATCH(vmFusedCmpJumpOne(vm));
            case LOCAL_IMM8_CMP_JUMP:    VM_FUSED_DISPATCH(vmFusedCmpJumpImm8(vm));
            case LOCAL_LOCAL_OP_STORE:   VM_FUSED_DISPATCH(vmFusedOpStoreLocal(vm));
            case LOCAL_CONST_OP_STORE:   VM_FUSED_DISPATCH(vmFusedOpStoreConst(vm));
            case LOCAL_CONST16_OP_STORE: VM_FUSED_DISPATCH(vmFusedOpStoreConst16(vm));
            case LOCAL_ONE_OP_STORE:     VM_FUSED_DISPATCH(vmFusedOpStoreOne(vm));
            case LOCAL_IMM8_OP_STORE:    VM_FUSED_DISPATCH(vmFusedOpStoreImm8(vm));
            case STORE_LOCAL:            VM_FUSED_DISPATCH(vmFusedStoreLocal(vm, false));
            case DUP_STORE_LOCAL_POP:    VM_FUSED_DISPATCH(vmFusedStoreLocal(vm, true));
            case ELEMENT_LOAD_LOCAL:     VM_FUSED_DISPATCH(vmFusedElementLoadLocal(vm));
            case ELEMENT_LOAD_GLOBAL:    VM_FUSED_DISPATCH(vmFusedElementLoadGlobal(vm));
            case ELEMENT_STORE_LOCAL:    VM_FUSED_DISPATCH(vmFusedElementStoreLocal(vm));
            case ELEMENT_STORE_GLOBAL:   VM_FUSED_DISPATCH(vmFusedElementStoreGlobal(vm));
            case ELEMENT_LOAD_PTR:       VM_FUSED_DISPATCH(vmFusedElementLoadPtr(vm));
            case ELEMENT_STORE_PTR:      VM_FUSED_DISPATCH(vmFusedElementStorePtr(vm));
            case ELEMFIELD_LOAD_LOCAL:   VM_FUSED_DISPATCH(vmFusedElemFieldLoadLocal(vm));
            case ELEMFIELD_LOAD_GLOBAL:  VM_FUSED_DISPATCH(vmFusedElemFieldLoadGlobal(vm));
            case ELEMFIELD_LOAD_PTR:     VM_FUSED_DISPATCH(vmFusedElemFieldLoadPtr(vm));
            case ELEMFIELD_STORE_LOCAL:  VM_FUSED_DISPATCH(vmFusedElemFieldStoreLocal(vm));
            case ELEMFIELD_STORE_GLOBAL: VM_FUSED_DISPATCH(vmFusedElemFieldStoreGlobal(vm));
            case ELEMFIELD_STORE_PTR:    VM_FUSED_DISPATCH(vmFusedElemFieldStorePtr(vm));
            case ELEMFIELD_ADDR_LOCAL:   VM_FUSED_DISPATCH(vmFusedElemFieldAddrLocal(vm));
            case ELEMFIELD_ADDR_GLOBAL:  VM_FUSED_DISPATCH(vmFusedElemFieldAddrGlobal(vm));
            case ELEMFIELD_ADDR_PTR:     VM_FUSED_DISPATCH(vmFusedElemFieldAddrPtr(vm));
            case LOCAL_ADDR_LOAD:        VM_FUSED_DISPATCH(vmFusedLocalAddrLoad(vm));
            case RESET_LOCAL_CONST:      VM_FUSED_DISPATCH(vmFusedResetLocalConst(vm));
            case LOCAL_FIELD_LOAD:       VM_FUSED_DISPATCH(vmFusedLocalField(vm, false));
            case LOCAL_FIELD_STORE:      VM_FUSED_DISPATCH(vmFusedLocalField(vm, true));
            case FIELD_ELEM_LOAD_PTR:    VM_FUSED_DISPATCH(vmFusedFieldElemLoadPtr(vm));
            case FIELD_ELEM_STORE_PTR:   VM_FUSED_DISPATCH(vmFusedFieldElemStorePtr(vm));
            case FIELD_ELEM_LOAD_LOCAL:  VM_FUSED_DISPATCH(vmFusedFieldElemLoadLocal(vm));
            case FIELD_ELEM_STORE_LOCAL: VM_FUSED_DISPATCH(vmFusedFieldElemStoreLocal(vm));
            case CONST_ELEM_LOAD:        VM_FUSED_DISPATCH(vmFusedConstElemLoad(vm));
            case TOP_LOCAL_OP:           VM_FUSED_DISPATCH(vmFusedTopLocal(vm));
            case TOP_CONST_OP:           VM_FUSED_DISPATCH(vmFusedTopConst(vm));
#undef VM_FUSED_DISPATCH
            case RETURN: {
                bool halted = false;
                InterpretResult res = returnFromCall(vm, &halted);
                if (res != INTERPRET_OK) return res;
                if (halted) return INTERPRET_OK;
                break;
            }
            case EXIT: {
                bool halted = false;
                InterpretResult res = returnFromCall(vm, &halted);
                if (res != INTERPRET_OK) return res;
                if (halted) return INTERPRET_OK;
                break;
            }
            case CONSTANT: {
                // The verifier range-checks this operand; checked here too,
                // as CONSTANT16 is, for code it did not see.
                uint8_t idx = READ_BYTE();
                if (idx >= vm->chunk->constants_count) {
                    runtimeError(vm, "VM Error: Constant index %u out of bounds for CONSTANT.", idx);
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, copyValueForStackUnlocked(&vm->chunk->constants[idx]));
                VM_NEXT_SIMPLE();
                break;
            }
                
            case CONSTANT16: {
                uint16_t idx = READ_SHORT(vm);
                if (idx >= vm->chunk->constants_count) {
                    runtimeError(vm, "VM Error: Constant index %u out of bounds for CONSTANT16.", idx);
                   return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, copyValueForStackUnlocked(&vm->chunk->constants[idx]));
                VM_NEXT_SIMPLE();
                break;
            }
            case CONST_0:
                FAST_PUSH(makeInt(0));
                VM_NEXT_SIMPLE();
                break;
            case CONST_1:
                FAST_PUSH(makeInt(1));
                VM_NEXT_SIMPLE();
                break;
            case CONST_TRUE:
                FAST_PUSH(makeBoolean(true));
                VM_NEXT_SIMPLE();
                break;
            case CONST_FALSE:
                FAST_PUSH(makeBoolean(false));
                VM_NEXT_SIMPLE();
                break;
            case PUSH_IMMEDIATE_INT8: {
                uint8_t raw = READ_BYTE();
                long long imm = (raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL);
                FAST_PUSH(makeInt(imm));
                VM_NEXT_SIMPLE();
                break;
            }

            case GET_CHAR_ADDRESS: {
                if (!vmStackHasOperands(vm, GET_CHAR_ADDRESS, 2)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value index_val = pop(vm);
                Value* string_ptr_val = vm->stackTop - 1; // Peek at the string pointer

                if (VALUE_TYPE(*string_ptr_val) != TYPE_POINTER || !AS_POINTER(*string_ptr_val) ||
                    !isPascalStringType(VALUE_TYPE(*(Value*)AS_POINTER(*string_ptr_val)))) {
                    runtimeError(vm, "VM Error: Base for character index is not a pointer to a string.");
                    freeValue(&index_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (!isIntlikeType(VALUE_TYPE(index_val))) {
                    runtimeError(vm, "VM Error: String index must be an integer.");
                    freeValue(&index_val);
                    return INTERPRET_RUNTIME_ERROR;
                }

                long long pscal_index = VAL_INT(index_val);
                freeValue(&index_val);

                Value* string_val = (Value*)AS_POINTER(*string_ptr_val);

                // VM 2.0 Phase 4j (Stage B): see the matching comment in
                // GET_ELEMENT_ADDRESS.
                vmOwnCell(vm, string_val);

                // Pin the character before releasing the base pointer.
                Value popped_string_ptr = pop(vm);
                bool pushed = vmPushStringCharAddress(vm, string_val, pscal_index, frontendIsPascal());
                freeValue(&popped_string_ptr);
                if (!pushed) {
                    if (vmPascalTakeUnwound(vm)) break;
                    return INTERPRET_RUNTIME_ERROR;
                }
                break;
            }
            // GET_GLOBAL_ADDRESS/GET_GLOBAL_ADDRESS16 (0x24/0x27) are
            // retired as of VM 2.0 Phase 2b -- superseded by
            // GET_GSLOT_ADDRESS below.
            case GET_GSLOT_ADDRESS: {
                uint16_t slot = READ_SHORT(vm);
                if (slot >= (uint16_t)vm->chunk->global_slot_count) {
                    runtimeError(vm, "VM Error: Global slot %u out of bounds for GET_GSLOT_ADDRESS.", (unsigned)slot);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* global_cell;
                if (vm->chunk->global_myself_slot >= 0 && (int)slot == vm->chunk->global_myself_slot) {
                    global_cell = &vm->threadMyself;
                } else if ((global_cell = vmPasExcCell(vm, (int)slot)) != NULL) {
                    /* this VM's own exception state */
                } else {
                    Symbol* sym = vm->chunk->global_slots[slot].symbol;
                    if (!sym || !sym->value) {
                        const char* name = vm->chunk->global_slot_names ? vm->chunk->global_slot_names[slot] : "?";
                        runtimeError(vm, "Runtime Error: Global '%s' not found in symbol table.", pscalPlainName(name));
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    global_cell = sym->value;
                }

                // `global := expr`: the same one-store fast path as
                // GET_LOCAL_ADDRESS's below.
                if (vm->ip + 1 < vm->chunk->code + vm->chunk->count &&
                    vm->ip[0] == SWAP && vm->ip[1] == SET_INDIRECT &&
                    vm->stackTop > vm->stack && !opcode_profile_enabled &&
                    vm->trace_head_instructions <= 0) {
                    vm->lastInstruction = vm->ip + 1; // diagnostics name SET_INDIRECT, as before
                    vm->ip += 2;
                    Value value_to_set = pop(vm);
                    if (vmPasExceptionPending(vm)) {
                        freeValue(&value_to_set);
                        break;
                    }
                    bool stored = vmStoreThroughAddress(vm, global_cell, NULL, &value_to_set);
                    freeValue(&value_to_set);
                    if (!stored) {
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    VM_NEXT_OPT();
                    break;
                }
                push(vm, vmNextOpIndexesCell(vm, opcode_profile_enabled) ? vmBorrowedCellAddress(vm, global_cell)
                                                 : makePointer(global_cell, NULL));
                VM_NEXT_OPT();
                break;
            }
            case GET_LOCAL_ADDRESS: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_GET_LOCAL_ADDRESS:
                    slot = wide_slot | READ_BYTE();
                }
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                // `local := expr` compiles to <expr>; GET_LOCAL_ADDRESS s;
                // SWAP; SET_INDIRECT. Run that triple as one store, with the
                // same semantics, instead of allocating an address only for
                // SET_INDIRECT to free it. (Skipped while profiling or
                // tracing, which count each instruction.)
                if (vm->ip + 1 < vm->chunk->code + vm->chunk->count &&
                    vm->ip[0] == SWAP && vm->ip[1] == SET_INDIRECT &&
                    vm->stackTop > vm->stack && !opcode_profile_enabled &&
                    vm->trace_head_instructions <= 0) {
                    vm->lastInstruction = vm->ip + 1; // diagnostics name SET_INDIRECT, as before
                    vm->ip += 2;
                    Value value_to_set = pop(vm);
                    if (vmPasExceptionPending(vm)) {
                        freeValue(&value_to_set);
                        break;
                    }
                    bool stored = vmStoreThroughAddress(vm, &frame->slots[slot], NULL, &value_to_set);
                    freeValue(&value_to_set);
                    if (!stored) {
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    VM_NEXT_SIMPLE();
                    break;
                }
                // inc(v) / inc(v, k) on a local whose type the compiler left
                // to the builtin (Cardinal, UInt64, an amount): do it in
                // place, without the address the builtin call would free.
                if (!vm->opt_disabled && !opcode_profile_enabled && vm->trace_head_instructions <= 0 &&
                    !gVmBuiltinProfileEnabled && vmFuseLocalIncDec(vm, frame, &frame->slots[slot])) {
                    VM_NEXT_OPT();
                    break;
                }
                push(vm, vmNextOpIndexesCell(vm, opcode_profile_enabled) ? vmBorrowedCellAddress(vm, &frame->slots[slot])
                                                 : makePointer(&frame->slots[slot], NULL));
                VM_NEXT_OPT();
                break;
            }
            case ADD:      BINARY_OP("+", instruction_val); VM_NEXT_SIMPLE(); break;
            case SUBTRACT: BINARY_OP("-", instruction_val); VM_NEXT_SIMPLE(); break;
            case MULTIPLY: BINARY_OP("*", instruction_val); VM_NEXT_SIMPLE(); break;
            case DIVIDE:   BINARY_OP("/", instruction_val); VM_NEXT_SIMPLE(); break;

            case NEGATE: {
                Value val_popped = FAST_POP();
                Value result_val;
                if (IS_INTEGER(val_popped)) {
                    long long iv = AS_INTEGER(val_popped);
                    if (iv == LLONG_MIN && VALUE_TYPE(val_popped) != TYPE_UINT64 && !vmIntOverflowWraps(vm)) {
                        runtimeError(vm, "Runtime Error: Integer overflow.");
                        freeValue(&val_popped);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    result_val = pscalIntResultLike1(val_popped, (long long)(0ULL - (unsigned long long)iv));
                }
                else if (VALUE_TYPE(val_popped) == TYPE_CURRENCY) {
                    int64_t raw = (int64_t)val_popped.bits;
                    if (raw == INT64_MIN) {
                        runtimeError(vm, "Runtime Error: Currency overflow.");
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    result_val = makeCurrencyRaw(-raw);
                }
                else if (IS_REAL(val_popped)) {
                    if (VALUE_TYPE(val_popped) == TYPE_LONG_DOUBLE) result_val = makeLongDouble(-AS_REAL(val_popped));
                    else if (VALUE_TYPE(val_popped) == TYPE_FLOAT && frontendHasMachineArithmetic())
                        result_val = makeFloat(-(float)VAL_REAL64(val_popped));   /* a Single stays Single */
                    else result_val = makeReal(-AS_REAL(val_popped));
                }
                else {
                    runtimeError(vm, "Runtime Error: Operand for negate must be a number.");
                    freeValue(&val_popped);
                    return INTERPRET_RUNTIME_ERROR;
                }
                FAST_PUSH(result_val);
                freeValue(&val_popped);
                break;
            }
            case NOT: {
                Value val_popped = FAST_POP();
                bool condition_truth = false;
                if (!coerceValueToBoolean(&val_popped, &condition_truth)) {
                    runtimeError(vm, "Runtime Error: Operand for boolean conversion must be boolean or numeric.");
                    freeValue(&val_popped);
                    return INTERPRET_RUNTIME_ERROR;
                }
                FAST_PUSH(makeBoolean(!condition_truth));
                freeValue(&val_popped);
                break;
            }
            case TO_BOOL: {
                Value val_popped = FAST_POP();
                bool condition_truth = false;
                if (!coerceValueToBoolean(&val_popped, &condition_truth)) {
                    runtimeError(vm, "Runtime Error: Operand for boolean conversion must be boolean or numeric.");
                    freeValue(&val_popped);
                    return INTERPRET_RUNTIME_ERROR;
                }
                FAST_PUSH(makeBoolean(condition_truth));
                freeValue(&val_popped);
                break;
            }
            case SWAP: {
                if (vm->stackTop - vm->stack < 2) {
                    runtimeError(vm, "VM Error: Not enough values on stack to swap.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                // Perform an in-place swap of the top two Value structs on the stack.
                Value temp = vm->stackTop[-1];
                vm->stackTop[-1] = vm->stackTop[-2];
                vm->stackTop[-2] = temp;
                VM_NEXT_SIMPLE();
                break;
            }
            case DUP: {
                if (vm->stackTop == vm->stack) {
                    runtimeError(vm, "VM Error: Stack underflow (dup from empty stack).");
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, copyValueForStackUnlocked(&vm->stackTop[-1]));
                VM_NEXT_SIMPLE();
                break;
            }
            case AND:
            case OR:
            case XOR: {
                Value b_val = pop(vm);
                Value a_val = pop(vm);
                Value result_val;

                if (VALUE_TYPE(a_val) == TYPE_INT32 && VALUE_TYPE(b_val) == TYPE_INT32) {
                    long long ia = VAL_INT(a_val);
                    long long ib = VAL_INT(b_val);
                    if (instruction_val == AND) {
                        result_val = makeInt(ia & ib);
                    } else if (instruction_val == OR) {
                        result_val = makeInt(ia | ib);
                    } else {
                        result_val = makeInt(ia ^ ib);
                    }
                } else if (IS_BOOLEAN(a_val) && IS_BOOLEAN(b_val)) {
                    bool ba = AS_BOOLEAN(a_val);
                    bool bb = AS_BOOLEAN(b_val);
                    if (instruction_val == AND) {
                        result_val = makeBoolean(ba && bb);
                    } else if (instruction_val == OR) {
                        result_val = makeBoolean(ba || bb);
                    } else {
                        result_val = makeBoolean(ba ^ bb);
                    }
                } else if (IS_INTLIKE(a_val) && IS_INTLIKE(b_val))  {
                    long long ia = AS_INTEGER(a_val);
                    long long ib = AS_INTEGER(b_val);
                    if (instruction_val == AND) {
                        result_val = pscalIntResultLike2(a_val, b_val, ia & ib);
                    } else if (instruction_val == OR) {
                        result_val = pscalIntResultLike2(a_val, b_val, ia | ib);
                    } else {
                        result_val = pscalIntResultLike2(a_val, b_val, ia ^ ib);
                    }
                } else {
                    runtimeError(vm, "Runtime Error: Operands for AND/OR/XOR must be both Boolean or both Integer. Got %s and %s.",
                                 varTypeToString(VALUE_TYPE(a_val)), varTypeToString(VALUE_TYPE(b_val)));
                    freeValue(&a_val); freeValue(&b_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, result_val);
                freeValue(&a_val);
                freeValue(&b_val);
                break;
            }
            case INT_DIV: {
                Value b_val = pop(vm);
                Value a_val = pop(vm);
                if (VALUE_TYPE(a_val) == TYPE_INT32 && VALUE_TYPE(b_val) == TYPE_INT32) {
                    int32_t ia = (int32_t)VAL_INT(a_val);
                    int32_t ib = (int32_t)VAL_INT(b_val);
                    if (ib == 0) {
                        if (vmPascalRaiseRuntime(vm, "EDivByZero", "Division by zero", false)) {
                            freeValue(&a_val); freeValue(&b_val);
                            break;
                        }
                        runtimeError(vm, "Runtime Error: Integer division by zero.");
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (ia == INT32_MIN && ib == -1) {
                        // Prevent x86 hardware trap and preserve 64-bit promotion semantics
                        push(vm, makeInt64(2147483648LL));
                    } else {
                        push(vm, makeInt((long long)(ia / ib)));
                    }
                } else if (IS_INTLIKE(a_val) && IS_INTLIKE(b_val)) {
                    long long ia = AS_INTEGER(a_val);
                    long long ib = AS_INTEGER(b_val);
                    if (ib == 0) {
                        if (vmPascalRaiseRuntime(vm, "EDivByZero", "Division by zero", false)) {
                            freeValue(&a_val); freeValue(&b_val);
                            break;
                        }
                        runtimeError(vm, "Runtime Error: Integer division by zero.");
                        freeValue(&a_val); freeValue(&b_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (VALUE_TYPE(a_val) == TYPE_UINT64 || VALUE_TYPE(b_val) == TYPE_UINT64) {
                        unsigned long long uq = 0;
                        if (!vmUInt64DivMod(a_val, b_val, false, &uq)) {
                            runtimeError(vm, "Runtime Error: Integer overflow.");
                            freeValue(&a_val); freeValue(&b_val);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        push(vm, makeUInt64(uq));
                        freeValue(&a_val);
                        freeValue(&b_val);
                        break;
                    }
                    if (ia == LLONG_MIN && ib == -1) {
                        if (vmIntOverflowWraps(vm)) {
                            push(vm, pscalIntResultLike2(a_val, b_val, LLONG_MIN));
                            freeValue(&a_val); freeValue(&b_val);
                            break;
                        }
                        runtimeError(vm, "Runtime Error: Integer overflow.");
                        freeValue(&a_val); freeValue(&b_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    push(vm, pscalIntResultLike2(a_val, b_val, ia / ib));
                } else {
                    runtimeError(vm, "Runtime Error: Operands for 'int_div' must be integers. Got %s and %s.",
                                 varTypeToString(VALUE_TYPE(a_val)), varTypeToString(VALUE_TYPE(b_val)));
                    freeValue(&a_val); freeValue(&b_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                freeValue(&a_val);
                freeValue(&b_val);
                VM_NEXT_OPT();
                break;
            }
            case MOD: {
                Value b_val = pop(vm);
                Value a_val = pop(vm);
                if (VALUE_TYPE(a_val) == TYPE_INT32 && VALUE_TYPE(b_val) == TYPE_INT32) {
                    int32_t ia = (int32_t)VAL_INT(a_val);
                    int32_t ib = (int32_t)VAL_INT(b_val);
                    if (ib == 0) {
                        if (vmPascalRaiseRuntime(vm, "EDivByZero", "Division by zero", false)) {
                            freeValue(&a_val); freeValue(&b_val);
                            break;
                        }
                        runtimeError(vm, "Runtime Error: Modulo by zero.");
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (ia == INT32_MIN && ib == -1) {
                        // For mod, division by -1 is always exactly representable, modulo is 0
                        push(vm, makeInt(0));
                    } else {
                        push(vm, makeInt((long long)(ia % ib)));
                    }
                } else if (IS_INTLIKE(a_val) && IS_INTLIKE(b_val)) {
                    long long ia = AS_INTEGER(a_val);
                    long long ib = AS_INTEGER(b_val);
                    if (ib == 0) {
                        if (vmPascalRaiseRuntime(vm, "EDivByZero", "Division by zero", false)) {
                            freeValue(&a_val); freeValue(&b_val);
                            break;
                        }
                        runtimeError(vm, "Runtime Error: Modulo by zero.");
                        freeValue(&a_val); freeValue(&b_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (VALUE_TYPE(a_val) == TYPE_UINT64 || VALUE_TYPE(b_val) == TYPE_UINT64) {
                        unsigned long long ur = 0;
                        vmUInt64DivMod(a_val, b_val, true, &ur); // |a mod b| <= |a|: cannot overflow
                        push(vm, makeUInt64(ur));
                        freeValue(&a_val);
                        freeValue(&b_val);
                        break;
                    }
                    // LLONG_MIN % -1 overflows (it traps on x86-64); any
                    // x mod -1 is 0.
                    push(vm, pscalIntResultLike2(a_val, b_val, ib == -1 ? 0 : ia % ib));
                } else {
                    runtimeError(vm, "Runtime Error: Operands for 'mod' must be integers. Got %s and %s.",
                                 varTypeToString(VALUE_TYPE(a_val)), varTypeToString(VALUE_TYPE(b_val)));
                    freeValue(&a_val); freeValue(&b_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                freeValue(&a_val);
                freeValue(&b_val);
                VM_NEXT_OPT();
                break;
            }
            case SHL:
            case SHR: {
                Value b_val = pop(vm);
                Value a_val = pop(vm);
                if (VALUE_TYPE(a_val) == TYPE_INT32 && VALUE_TYPE(b_val) == TYPE_INT32) {
                    long long ia = VAL_INT(a_val);
                    long long ib = VAL_INT(b_val);
                    if (ib < 0) {
                        runtimeError(vm, "Runtime Error: Shift amount cannot be negative.");
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    // Widen like the slow path: makeInt() tagged INT32 and
                    // dropped the high bits (`1 << 32` was 0).
                    push(vm, pscalIntResultNarrow(vmShiftInt64(ia, ib, instruction_val == SHL, false)));
                } else if (IS_INTLIKE(a_val) && IS_INTLIKE(b_val)) {
                    long long ia = AS_INTEGER(a_val);
                    long long ib = AS_INTEGER(b_val);
                    if (ib < 0) {
                        runtimeError(vm, "Runtime Error: Shift amount cannot be negative.");
                        freeValue(&a_val); freeValue(&b_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    push(vm, pscalIntResultLike2(a_val, b_val,
                                                 vmShiftInt64(ia, ib, instruction_val == SHL,
                                                              VALUE_TYPE(a_val) == TYPE_UINT64)));
                } else {
                    runtimeError(vm, "Runtime Error: Operands for 'shl' and 'shr' must be integers. Got %s and %s.",
                                 varTypeToString(VALUE_TYPE(a_val)), varTypeToString(VALUE_TYPE(b_val)));
                    freeValue(&a_val); freeValue(&b_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                freeValue(&a_val);
                freeValue(&b_val);
                break;
            }
            case EQUAL:
            case NOT_EQUAL:
            case GREATER:
            case GREATER_EQUAL:
            case LESS:
            case LESS_EQUAL: {
                Value b_val = pop(vm);
                Value a_val = pop(vm);
                Value result_val;
                bool comparison_succeeded = false;

                // Handle explicit NIL-to-NIL comparisons first.  Pointer/NIL
                // comparisons are handled in the pointer block below.

                // Optimization: Fast path for TYPE_INT32 comparisons.
                // Bypasses the overhead of IS_NUMERIC and asI64 type resolution switches
                // which provides significant performance gains in hot loops.
                if (VALUE_TYPE(a_val) == TYPE_INT32 && VALUE_TYPE(b_val) == TYPE_INT32) {
                    long long ia = VAL_INT(a_val);
                    long long ib = VAL_INT(b_val);
                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean(ia == ib); break;
                        case NOT_EQUAL:     result_val = makeBoolean(ia != ib); break;
                        case GREATER:       result_val = makeBoolean(ia >  ib); break;
                        case GREATER_EQUAL: result_val = makeBoolean(ia >= ib); break;
                        case LESS:          result_val = makeBoolean(ia <  ib); break;
                        case LESS_EQUAL:    result_val = makeBoolean(ia <= ib); break;
                        default: goto comparison_error_label;
                    }
                    comparison_succeeded = true;
                } else
                // Any other two integers: the numeric comparison below, which
                // they reach with every test before it failing.
                if (isIntegerFamilyType(VALUE_TYPE(a_val)) && isIntegerFamilyType(VALUE_TYPE(b_val))) {
                    int cmp = vmCompareIntlike(a_val, b_val);
                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean(cmp == 0); break;
                        case NOT_EQUAL:     result_val = makeBoolean(cmp != 0); break;
                        case GREATER:       result_val = makeBoolean(cmp >  0); break;
                        case GREATER_EQUAL: result_val = makeBoolean(cmp >= 0); break;
                        case LESS:          result_val = makeBoolean(cmp <  0); break;
                        case LESS_EQUAL:    result_val = makeBoolean(cmp <= 0); break;
                        default: goto comparison_error_label;
                    }
                    comparison_succeeded = true;
                } else
                if (vmCurrencyInvolved(&a_val, &b_val)) {
                    /* A Currency compares exactly, the other side made Currency
                     * first, as in Free Pascal where Currency is an int64. */
                    int64_t ca, cb;
                    if (!vmCurrencyOperand(vm, &a_val, &ca) || !vmCurrencyOperand(vm, &b_val, &cb)) {
                        freeValue(&a_val);
                        freeValue(&b_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean(ca == cb); break;
                        case NOT_EQUAL:     result_val = makeBoolean(ca != cb); break;
                        case GREATER:       result_val = makeBoolean(ca >  cb); break;
                        case GREATER_EQUAL: result_val = makeBoolean(ca >= cb); break;
                        case LESS:          result_val = makeBoolean(ca <  cb); break;
                        case LESS_EQUAL:    result_val = makeBoolean(ca <= cb); break;
                        default: goto comparison_error_label;
                    }
                    comparison_succeeded = true;
                } else
                if (VALUE_TYPE(a_val) == TYPE_NIL && VALUE_TYPE(b_val) == TYPE_NIL) {
                    if (instruction_val == EQUAL) {
                        result_val = makeBoolean(true);
                    } else if (instruction_val == NOT_EQUAL) {
                        result_val = makeBoolean(false);
                    } else {
                        goto comparison_error_label;
                    }
                    comparison_succeeded = true;
                }
                // Numeric comparison (Integers and Reals)
                else if (IS_NUMERIC(a_val) && IS_NUMERIC(b_val)) {
                    bool a_real = isRealType(VALUE_TYPE(a_val));
                    bool b_real = isRealType(VALUE_TYPE(b_val));

                    if ((a_real || b_real) && !vmInvolvesExtended(VALUE_TYPE(a_val), VALUE_TYPE(b_val))) {
                        double da = asDbl(a_val);
                        double db = asDbl(b_val);
                        switch (instruction_val) {
                            case EQUAL:         result_val = makeBoolean(da == db); break;
                            case NOT_EQUAL:     result_val = makeBoolean(da != db); break;
                            case GREATER:       result_val = makeBoolean(da >  db); break;
                            case GREATER_EQUAL: result_val = makeBoolean(da >= db); break;
                            case LESS:          result_val = makeBoolean(da <  db); break;
                            case LESS_EQUAL:    result_val = makeBoolean(da <= db); break;
                            default: goto comparison_error_label;
                        }
                    } else if (a_real || b_real) {
                        long double fa = asLd(a_val);
                        long double fb = asLd(b_val);
                        switch (instruction_val) {
                            case EQUAL:         result_val = makeBoolean(fa == fb); break;
                            case NOT_EQUAL:     result_val = makeBoolean(fa != fb); break;
                            case GREATER:       result_val = makeBoolean(fa >  fb); break;
                            case GREATER_EQUAL: result_val = makeBoolean(fa >= fb); break;
                            case LESS:          result_val = makeBoolean(fa <  fb); break;
                            case LESS_EQUAL:    result_val = makeBoolean(fa <= fb); break;
                            default: goto comparison_error_label;
                        }
                    } else {
                        int cmp = vmCompareIntlike(a_val, b_val);
                        switch (instruction_val) {
                            case EQUAL:         result_val = makeBoolean(cmp == 0); break;
                            case NOT_EQUAL:     result_val = makeBoolean(cmp != 0); break;
                            case GREATER:       result_val = makeBoolean(cmp >  0); break;
                            case GREATER_EQUAL: result_val = makeBoolean(cmp >= 0); break;
                            case LESS:          result_val = makeBoolean(cmp <  0); break;
                            case LESS_EQUAL:    result_val = makeBoolean(cmp <= 0); break;
                            default: goto comparison_error_label;
                        }
                    }
                    comparison_succeeded = true;
                } else if (vmPascalCharArraysAsText(&a_val, &b_val), // which are text from here on
                           (IS_CHAR(a_val) && IS_STRING(b_val)) || (IS_STRING(a_val) && IS_CHAR(b_val))) {
                    char a_text[5] = {0};
                    char b_text[5] = {0};
                    const char *sa = NULL;
                    const char *sb = NULL;
                    size_t la = 0;
                    size_t lb = 0;

                    // Explicit lengths: a char is always one character, so
                    // chr(0) is not the empty string (as a C string it was).
                    if (IS_STRING(a_val)) {
                        sa = AS_STRING(a_val) ? AS_STRING(a_val) : "";
                        la = strlen(sa);
                    } else if (VALUE_TYPE(a_val) == TYPE_WIDECHAR) {
                        la = encodeUtf8Codepoint((uint32_t)AS_CHAR(a_val), a_text);
                        sa = a_text;
                    } else {
                        a_text[0] = (char)AS_CHAR(a_val);
                        la = 1;
                        sa = a_text;
                    }

                    if (IS_STRING(b_val)) {
                        sb = AS_STRING(b_val) ? AS_STRING(b_val) : "";
                        lb = strlen(sb);
                    } else if (VALUE_TYPE(b_val) == TYPE_WIDECHAR) {
                        lb = encodeUtf8Codepoint((uint32_t)AS_CHAR(b_val), b_text);
                        sb = b_text;
                    } else {
                        b_text[0] = (char)AS_CHAR(b_val);
                        lb = 1;
                        sb = b_text;
                    }

                    int cmp = memcmp(sa, sb, la < lb ? la : lb);
                    if (cmp == 0) {
                        cmp = (la > lb) - (la < lb);
                    }
                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean(cmp == 0); break;
                        case NOT_EQUAL:     result_val = makeBoolean(cmp != 0); break;
                        case GREATER:       result_val = makeBoolean(cmp > 0);  break;
                        case GREATER_EQUAL: result_val = makeBoolean(cmp >= 0); break;
                        case LESS:          result_val = makeBoolean(cmp < 0);  break;
                        case LESS_EQUAL:    result_val = makeBoolean(cmp <= 0); break;
                        default:
                            goto comparison_error_label;
                    }
                    comparison_succeeded = true;
                }
                else if (IS_STRING(a_val) && IS_STRING(b_val)) {
                    const char* sa = AS_STRING(a_val) ? AS_STRING(a_val) : "";
                    const char* sb = AS_STRING(b_val) ? AS_STRING(b_val) : "";
                    int cmp = strcmp(sa, sb);
                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean(cmp == 0); break;
                        case NOT_EQUAL:     result_val = makeBoolean(cmp != 0); break;
                        case GREATER:       result_val = makeBoolean(cmp > 0);  break;
                        case GREATER_EQUAL: result_val = makeBoolean(cmp >= 0); break;
                        case LESS:          result_val = makeBoolean(cmp < 0);  break;
                        case LESS_EQUAL:    result_val = makeBoolean(cmp <= 0); break;
                        default:
                            runtimeError(vm, "VM Error: Unexpected string comparison opcode %d.", instruction_val);
                            freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                } else if ((IS_CHAR(a_val) && IS_INTEGER(b_val)) || (IS_INTEGER(a_val) && IS_CHAR(b_val))) {
                    int char_val = IS_CHAR(a_val) ? AS_CHAR(a_val) : AS_CHAR(b_val);
                    long long int_val = IS_INTEGER(a_val) ? AS_INTEGER(a_val) : AS_INTEGER(b_val);

                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean((long long)char_val == int_val); break;
                        case NOT_EQUAL:     result_val = makeBoolean((long long)char_val != int_val); break;
                        case GREATER:       result_val = makeBoolean((long long)char_val > int_val);  break;
                        case GREATER_EQUAL: result_val = makeBoolean((long long)char_val >= int_val); break;
                        case LESS:          result_val = makeBoolean((long long)char_val < int_val);  break;
                        case LESS_EQUAL:    result_val = makeBoolean((long long)char_val <= int_val); break;
                        default:
                            runtimeError(vm, "VM Error: Unexpected char/integer comparison opcode %d.", instruction_val);
                            freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                }
                // Char comparison
                else if (IS_CHAR(a_val) && IS_CHAR(b_val)) {
                    int ca = AS_CHAR(a_val);
                    int cb = AS_CHAR(b_val);
                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean(ca == cb); break;
                        case NOT_EQUAL:     result_val = makeBoolean(ca != cb); break;
                        case GREATER:       result_val = makeBoolean(ca > cb);  break;
                        case GREATER_EQUAL: result_val = makeBoolean(ca >= cb); break;
                        case LESS:          result_val = makeBoolean(ca < cb);  break;
                        case LESS_EQUAL:    result_val = makeBoolean(ca <= cb); break;
                        default:
                            runtimeError(vm, "VM Error: Unexpected char comparison opcode %d.", instruction_val);
                            freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                }
                // Boolean comparison
                else if ((IS_BOOLEAN(a_val) && (IS_BOOLEAN(b_val) || IS_INTEGER(b_val))) ||
                         (IS_INTEGER(a_val) && IS_BOOLEAN(b_val))) {
                          bool ba = IS_BOOLEAN(a_val) ? AS_BOOLEAN(a_val) : (AS_INTEGER(a_val) != 0);
                          bool bb = IS_BOOLEAN(b_val) ? AS_BOOLEAN(b_val) : (AS_INTEGER(b_val) != 0);
                    switch (instruction_val) {
                        case EQUAL:         result_val = makeBoolean(ba == bb); break;
                        case NOT_EQUAL:     result_val = makeBoolean(ba != bb); break;
                        case GREATER:       result_val = makeBoolean(ba > bb);  break;
                        case GREATER_EQUAL: result_val = makeBoolean(ba >= bb); break;
                        case LESS:          result_val = makeBoolean(ba < bb);  break;
                        case LESS_EQUAL:    result_val = makeBoolean(ba <= bb); break;
                        default:
                            runtimeError(vm, "VM Error: Unexpected boolean comparison opcode %d.", instruction_val);
                            freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                }
                // ENUM comparison
                else if (VALUE_TYPE(a_val) == TYPE_ENUM && VALUE_TYPE(b_val) == TYPE_ENUM) {
                    const char *name_a = AS_ENUM(a_val).enum_name;
                    const char *name_b = AS_ENUM(b_val).enum_name;
                    bool types_match = (name_a && name_b && strcmp(name_a, name_b) == 0);
                    int ord_a = AS_ENUM(a_val).ordinal;
                    int ord_b = AS_ENUM(b_val).ordinal;

                    if (instruction_val == EQUAL) {
                        result_val = makeBoolean(types_match && (ord_a == ord_b));
                    } else if (instruction_val == NOT_EQUAL) {
                        result_val = makeBoolean(!types_match || (ord_a != ord_b));
                    } else {
                        if (!types_match) {
                            runtimeError(vm,
                                         "Runtime Error: Cannot compare different ENUM types ('%s' vs '%s') with relational operator.",
                                         name_a ? name_a : "<anon>",
                                         name_b ? name_b : "<anon>");
                            freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                        }
                        switch (instruction_val) {
                            case GREATER:       result_val = makeBoolean(ord_a > ord_b);  break;
                            case GREATER_EQUAL: result_val = makeBoolean(ord_a >= ord_b); break;
                            case LESS:          result_val = makeBoolean(ord_a < ord_b);  break;
                            case LESS_EQUAL:    result_val = makeBoolean(ord_a <= ord_b); break;
                            default:
                                runtimeError(vm, "VM Error: Unexpected enum comparison opcode %d.", instruction_val);
                                freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                        }
                    }
                    comparison_succeeded = true;
                }
                // Memory stream and NIL comparison
                else if ((VALUE_TYPE(a_val) == TYPE_MEMORYSTREAM || VALUE_TYPE(a_val) == TYPE_NIL) &&
                         (VALUE_TYPE(b_val) == TYPE_MEMORYSTREAM || VALUE_TYPE(b_val) == TYPE_NIL)) {
                    MStream* ms_a = (VALUE_TYPE(a_val) == TYPE_MEMORYSTREAM) ? AS_MSTREAM(a_val) : NULL;
                    MStream* ms_b = (VALUE_TYPE(b_val) == TYPE_MEMORYSTREAM) ? AS_MSTREAM(b_val) : NULL;
                    bool streams_equal = false;
                    if (VALUE_TYPE(a_val) == TYPE_NIL && VALUE_TYPE(b_val) == TYPE_NIL) {
                        streams_equal = true;
                    } else if (VALUE_TYPE(a_val) == TYPE_NIL) {
                        streams_equal = (ms_b == NULL);
                    } else if (VALUE_TYPE(b_val) == TYPE_NIL) {
                        streams_equal = (ms_a == NULL);
                    } else {
                        streams_equal = (ms_a == ms_b);
                    }

                    if (instruction_val == EQUAL) {
                        result_val = makeBoolean(streams_equal);
                    } else if (instruction_val == NOT_EQUAL) {
                        result_val = makeBoolean(!streams_equal);
                    } else {
                        runtimeError(vm,
                                     "Runtime Error: Invalid operator for memory stream comparison. Only '=' and '<>' are allowed. Got opcode %d.",
                                     instruction_val);
                        freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                }
                // Interface and NIL comparison
                else if ((VALUE_TYPE(a_val) == TYPE_INTERFACE || VALUE_TYPE(a_val) == TYPE_NIL) &&
                         (VALUE_TYPE(b_val) == TYPE_INTERFACE || VALUE_TYPE(b_val) == TYPE_NIL)) {
                    ClosureEnvPayload* payload_a = (VALUE_TYPE(a_val) == TYPE_INTERFACE) ? AS_INTERFACE(a_val).payload : NULL;
                    ClosureEnvPayload* payload_b = (VALUE_TYPE(b_val) == TYPE_INTERFACE) ? AS_INTERFACE(b_val).payload : NULL;
                    bool interfaces_equal = (payload_a == payload_b);

                    if (instruction_val == EQUAL) {
                        result_val = makeBoolean(interfaces_equal);
                    } else if (instruction_val == NOT_EQUAL) {
                        result_val = makeBoolean(!interfaces_equal);
                    } else {
                        runtimeError(vm, "Runtime Error: Invalid operator for interface comparison. Only '=' and '<>' are allowed. Got opcode %d.", instruction_val);
                        freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                }
                // Closure and NIL comparison; a closure against a plain routine
                // value (its address, as @Routine gives) is equal only when it
                // captures nothing and starts at that address.
                else if ((VALUE_TYPE(a_val) == TYPE_CLOSURE || VALUE_TYPE(a_val) == TYPE_NIL ||
                          (VALUE_TYPE(b_val) == TYPE_CLOSURE && IS_INTLIKE(a_val))) &&
                         (VALUE_TYPE(b_val) == TYPE_CLOSURE || VALUE_TYPE(b_val) == TYPE_NIL ||
                          (VALUE_TYPE(a_val) == TYPE_CLOSURE && IS_INTLIKE(b_val)))) {
                    bool closures_equal = false;
                    if (VALUE_TYPE(a_val) == TYPE_NIL && VALUE_TYPE(b_val) == TYPE_NIL) {
                        closures_equal = true;
                    } else if (VALUE_TYPE(a_val) == TYPE_CLOSURE && IS_INTLIKE(b_val)) {
                        closures_equal = !AS_CLOSURE(a_val).env &&
                                         (long long)AS_CLOSURE(a_val).entry_offset == AS_INTEGER(b_val);
                    } else if (VALUE_TYPE(b_val) == TYPE_CLOSURE && IS_INTLIKE(a_val)) {
                        closures_equal = !AS_CLOSURE(b_val).env &&
                                         (long long)AS_CLOSURE(b_val).entry_offset == AS_INTEGER(a_val);
                    } else if (VALUE_TYPE(a_val) == TYPE_CLOSURE && VALUE_TYPE(b_val) == TYPE_CLOSURE) {
                        closures_equal = (AS_CLOSURE(a_val).entry_offset == AS_CLOSURE(b_val).entry_offset) &&
                                         (AS_CLOSURE(a_val).symbol == AS_CLOSURE(b_val).symbol) &&
                                         (AS_CLOSURE(a_val).env == AS_CLOSURE(b_val).env);
                    } else {
                        closures_equal = false;
                    }

                    if (instruction_val == EQUAL) {
                        result_val = makeBoolean(closures_equal);
                    } else if (instruction_val == NOT_EQUAL) {
                        result_val = makeBoolean(!closures_equal);
                    } else {
                        runtimeError(vm, "Runtime Error: Invalid operator for closure comparison. Only '=' and '<>' are allowed. Got opcode %d.", instruction_val);
                        freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                }
                // Pointer and NIL comparison
                else if ((VALUE_TYPE(a_val) == TYPE_POINTER || VALUE_TYPE(a_val) == TYPE_NIL) &&
                         (VALUE_TYPE(b_val) == TYPE_POINTER || VALUE_TYPE(b_val) == TYPE_NIL)) {
                    bool ptrs_equal = false;
                    if (VALUE_TYPE(a_val) == TYPE_NIL && VALUE_TYPE(b_val) == TYPE_NIL) {
                        ptrs_equal = true;
                    } else if (VALUE_TYPE(a_val) == TYPE_NIL && VALUE_TYPE(b_val) == TYPE_POINTER) {
                        ptrs_equal = (AS_POINTER(b_val) == NULL);
                    } else if (VALUE_TYPE(a_val) == TYPE_POINTER && VALUE_TYPE(b_val) == TYPE_NIL) {
                        ptrs_equal = (AS_POINTER(a_val) == NULL);
                    } else if (frontendIsAether()) {
                        /* D24: records compare field by field under Aether. */
                        int eq = pscalRecordPointersDeepEqual(&a_val, &b_val);
                        if (eq < 0) goto comparison_error_label;
                        ptrs_equal = (eq == 1);
                    } else {
                        ptrs_equal = (AS_POINTER(a_val) == AS_POINTER(b_val));
                    }

                    Value apart;
                    int ordered = 0;
                    if (instruction_val == EQUAL) {
                        result_val = makeBoolean(ptrs_equal);
                    } else if (instruction_val == NOT_EQUAL) {
                        result_val = makeBoolean(!ptrs_equal);
                    } else if (frontendHasPointerArithmetic() &&
                               (ordered = vmPascalPointerArith(vm, SUBTRACT, &a_val, &b_val, &apart)) != 0) {
                        /* p < q, for two places in one array or string. */
                        if (ordered < 0) {
                            freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                        }
                        long long d = AS_INTEGER(apart);
                        result_val = makeBoolean(instruction_val == LESS ? d < 0 :
                                                 instruction_val == LESS_EQUAL ? d <= 0 :
                                                 instruction_val == GREATER ? d > 0 : d >= 0);
                    } else {
                        runtimeError(vm, "Runtime Error: Invalid operator for pointer comparison. Only '=' and '<>' are allowed. Got opcode %d.", instruction_val);
                        freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    comparison_succeeded = true;
                }
                // Arrays: deep structural equality, '=' and '<>' only (see
                // pscalArraysDeepEqual above). Ordering has no meaning for arrays
                // and stays an error.
                else if (VALUE_TYPE(a_val) == TYPE_ARRAY && VALUE_TYPE(b_val) == TYPE_ARRAY) {
                    if (instruction_val == EQUAL || instruction_val == NOT_EQUAL) {
                        int eq = pscalArraysDeepEqual(&a_val, &b_val);
                        if (eq < 0) goto comparison_error_label;
                        result_val = makeBoolean(instruction_val == EQUAL ? (eq == 1) : (eq == 0));
                        comparison_succeeded = true;
                    } else {
                        runtimeError(vm, "Runtime Error: Invalid operator for array comparison. Only '=' and '<>' are allowed. Got opcode %d.", instruction_val);
                        freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                }
                // Aether maps (D68): structural equality, the same key set and
                // equal values, order ignored. '=' and '<>' only.
                else if (VALUE_TYPE(a_val) == TYPE_MAP && VALUE_TYPE(b_val) == TYPE_MAP) {
                    if (instruction_val == EQUAL || instruction_val == NOT_EQUAL) {
                        int eq = pscalMapsDeepEqual(&a_val, &b_val);
                        if (eq < 0) goto comparison_error_label;
                        result_val = makeBoolean(instruction_val == EQUAL ? (eq == 1) : (eq == 0));
                        comparison_succeeded = true;
                    } else {
                        runtimeError(vm, "Runtime Error: maps can only be compared with == and !=.");
                        freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                }
                // Pascal sets: '=' and '<>' compare membership (the order
                // the members were added in does not matter), '<=' is
                // "is a subset of" and '>=' "is a superset of". '<' and
                // '>' are not set operators and stay an error.
                else if (VALUE_TYPE(a_val) == TYPE_SET && VALUE_TYPE(b_val) == TYPE_SET) {
                    int sub = 1;
                    int super = 1;
                    switch (instruction_val) {
                        case EQUAL:
                        case NOT_EQUAL:
                            sub = vmSetIsSubset(&a_val, &b_val);
                            if (sub == 1) {
                                super = vmSetIsSubset(&b_val, &a_val);
                            }
                            break;
                        case LESS_EQUAL:
                            sub = vmSetIsSubset(&a_val, &b_val);
                            break;
                        case GREATER_EQUAL:
                            super = vmSetIsSubset(&b_val, &a_val);
                            break;
                        default:
                            goto comparison_error_label;
                    }
                    if (sub < 0 || super < 0) {
                        runtimeError(vm, "VM Error: Out of memory comparing sets.");
                        freeValue(&a_val); freeValue(&b_val); return INTERPRET_RUNTIME_ERROR;
                    }
                    bool holds = (sub == 1 && super == 1);
                    result_val = makeBoolean(instruction_val == NOT_EQUAL ? !holds : holds);
                    comparison_succeeded = true;
                }
                // Any other concrete value compared against NIL: builtins
                // like ChannelReceive/TaskAwait return TYPE_NIL to signal a
                // degenerate/closed/canceled result even when the receiving
                // variable is declared as an ordinary type (e.g. `integer`),
                // and callers are documented to check that result against
                // nil (see vmBuiltinChannelReceive's comment) -- so a
                // concrete non-nil value of ANY type must compare as simply
                // "not nil", not as a type error. Only '=' and '<>' make
                // sense here; ordering against nil is still rejected. (Both
                // sides NIL is already handled above, so reaching here with
                // either side NIL means the other side is some standalone
                // type -- ordinal, real, etc. -- not already covered by the
                // string/char/memorystream/interface/closure/pointer blocks.)
                else if (VALUE_TYPE(a_val) == TYPE_NIL || VALUE_TYPE(b_val) == TYPE_NIL) {
                    // (Pascal: a dynamic array without elements is nil.)
                    bool is_nil = vmIsNilDynamicArray(VALUE_TYPE(a_val) == TYPE_NIL ? &b_val : &a_val);
                    if (instruction_val == EQUAL) {
                        result_val = makeBoolean(is_nil);
                    } else if (instruction_val == NOT_EQUAL) {
                        result_val = makeBoolean(!is_nil);
                    } else {
                        goto comparison_error_label;
                    }
                    comparison_succeeded = true;
                }

comparison_error_label:
                if (comparison_succeeded) {
                    push(vm, result_val);
                } else {
                    const char* op_str = "unknown_comparison_op";
                    switch (instruction_val) {
                        case EQUAL:         op_str = "="; break;
                        case NOT_EQUAL:     op_str = "<>"; break;
                        case GREATER:       op_str = ">";  break;
                        case GREATER_EQUAL: op_str = ">="; break;
                        case LESS:          op_str = "<";  break;
                        case LESS_EQUAL:    op_str = "<="; break;
                        default: op_str = "unknown_comparison_op_code"; break;
                    }

                    runtimeError(vm, "Runtime Error: Operands not comparable for operator '%s'. Left operand: %s, Right operand: %s.",
                                                 op_str,
                                                 varTypeToString(VALUE_TYPE(a_val)),
                                                 varTypeToString(VALUE_TYPE(b_val)));
                    freeValue(&a_val); freeValue(&b_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                VM_FREE_TEMP(&a_val);
                VM_FREE_TEMP(&b_val);
                VM_NEXT_SIMPLE();
                break;
            }
            case ALLOC_OBJECT: {
                uint8_t field_count = READ_BYTE();
                Value* obj = malloc(sizeof(Value));
                if (!obj) {
                    runtimeError(vm, "VM Error: Out of memory allocating object value.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                memset(obj, 0, sizeof(Value));
                obj->type = TYPE_RECORD;
                pscalValueSetHeapPtrBits(obj, pscalRecordObjCreateAnonymous(field_count));
                push(vm, makePointer(obj, NULL));
                break;
            }
            case ALLOC_OBJECT16: {
                uint16_t field_count = READ_SHORT(vm);
                Value* obj = malloc(sizeof(Value));
                if (!obj) {
                    runtimeError(vm, "VM Error: Out of memory allocating object value.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                memset(obj, 0, sizeof(Value));
                obj->type = TYPE_RECORD;
                pscalValueSetHeapPtrBits(obj, pscalRecordObjCreateAnonymous(field_count));
                push(vm, makePointer(obj, NULL));
                break;
            }
            case GET_FIELD_OFFSET: {
                uint8_t field_index = READ_BYTE();
                if (!vmStackHasOperands(vm, GET_FIELD_OFFSET, 1)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* base_val_ptr = vm->stackTop - 1;
                bool invalid_type = false;
                Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
                if (invalid_type) {
                    runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (record_struct_ptr == NULL) {
                    runtimeError(vm, "VM Error: Cannot access field on a nil pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
                    vmReportFieldBaseNotRecord(vm, record_struct_ptr);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // The field address handed out here is the l-value of a
                // store (SET_INDIRECT) or a VAR argument, exactly like
                // GET_FIELD_ADDRESS's -- clone a still-shared RecordObj
                // first, or the write lands in every copy that shares it
                // (a CLike struct passed by value was mutated in the
                // caller). Only when the record was reached through a
                // pointer: a record held directly by this stack slot is a
                // temporary popped just below, and cloning it would leave
                // the pushed address pointing into a freed clone.
                if (record_struct_ptr != base_val_ptr) {
                    vmOwnCell(vm, record_struct_ptr);
                }

                FieldValue* current = findRecordFieldBySlot(record_struct_ptr, field_index);
                if (!current) {
                    runtimeError(vm, "VM Error: Field index out of range.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                hydrateFieldMetadataFromBaseValue(base_val_ptr, current, field_index);
                // A field of a dynamic array's element: the new address keeps
                // that array alive as the element pointer did (retained_array).
                ArrayObj* owner = vmRetainPointerOwner(base_val_ptr);
                Value popped_base_val = pop(vm);
                freeValue(&popped_base_val);
                push(vm, makeFieldAddressPointer(current, current->type_def, owner));
                break;
            }
            case GET_FIELD_OFFSET16: {
                uint16_t field_index = READ_SHORT(vm);
                if (!vmStackHasOperands(vm, GET_FIELD_OFFSET16, 1)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* base_val_ptr = vm->stackTop - 1;
                bool invalid_type = false;
                Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
                if (invalid_type) {
                    runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (record_struct_ptr == NULL) {
                    runtimeError(vm, "VM Error: Cannot access field on a nil pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
                    vmReportFieldBaseNotRecord(vm, record_struct_ptr);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // Same clone-on-write as GET_FIELD_OFFSET above.
                if (record_struct_ptr != base_val_ptr) {
                    vmOwnCell(vm, record_struct_ptr);
                }

                FieldValue* current = findRecordFieldBySlot(record_struct_ptr, field_index);
                if (!current) {
                    runtimeError(vm, "VM Error: Field index out of range.");

                    return INTERPRET_RUNTIME_ERROR;
                }
                hydrateFieldMetadataFromBaseValue(base_val_ptr, current, field_index);
                // A field of a dynamic array's element: the new address keeps
                // that array alive as the element pointer did (retained_array).
                ArrayObj* owner = vmRetainPointerOwner(base_val_ptr);
                Value popped_base_val = pop(vm);
                freeValue(&popped_base_val);
                push(vm, makeFieldAddressPointer(current, current->type_def, owner));
                break;
            }
            case LOAD_FIELD_VALUE: {
                uint8_t field_index = READ_BYTE();
                Value base_val = pop(vm);
                bool ok = pushFieldValueByOffset(vm, &base_val, field_index);
                freeValue(&base_val);
                if (!ok) return INTERPRET_RUNTIME_ERROR;
                break;
            }
            case LOAD_FIELD_VALUE16: {
                uint16_t field_index = READ_SHORT(vm);
                Value base_val = pop(vm);
                bool ok = pushFieldValueByOffset(vm, &base_val, field_index);
                freeValue(&base_val);
                if (!ok) return INTERPRET_RUNTIME_ERROR;
                break;
            }
            case GET_FIELD_ADDRESS: {
                uint8_t field_name_idx = READ_BYTE();
                if (vmGetFieldAddressOp(vm, field_name_idx) != INTERPRET_OK) return INTERPRET_RUNTIME_ERROR;
                break;
            }
            case GET_FIELD_ADDRESS16: {
                uint16_t field_name_idx = READ_SHORT(vm);
                if (!vmStackHasOperands(vm, GET_FIELD_ADDRESS16, 1)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                const char* field_name = vmFieldNameOperand(vm, field_name_idx);
                if (!field_name) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* base_val_ptr = vm->stackTop - 1;
                if (VALUE_TYPE(*base_val_ptr) == TYPE_RECORD) {
                    // A record value, not its address: this opcode pops the
                    // base, which frees the storage the field address would
                    // point into. No compiler emits this.
                    runtimeError(vm, "VM Error: GET_FIELD_ADDRESS16 needs a pointer to the record, not a record value.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                bool invalid_type = false;
                Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
                if (invalid_type) {
                    runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (record_struct_ptr == NULL) {
                    runtimeError(vm, "VM Error: Cannot access field on a nil pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
                    vmReportFieldBaseNotRecord(vm, record_struct_ptr);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // VM 2.0 Phase 4j (Stage B): this address is about to be
                // handed out for a potential in-place mutation (SET_INDIRECT,
                // further field/element chaining, or VAR-param aliasing) --
                // clone the RecordObj here if it's still shared, before
                // resolving the field's storage address.
                vmOwnCell(vm, record_struct_ptr);

                FieldValue* current = vmFindRecordField(vm, record_struct_ptr, field_name, field_name_idx);
                if (current) {
                    // A field of a dynamic array's element: the new address keeps
                    // that array alive as the element pointer did (retained_array).
                    ArrayObj* owner = vmRetainPointerOwner(base_val_ptr);
                    Value popped_base_val = pop(vm);
                    freeValue(&popped_base_val);
                    push(vm, makeFieldAddressPointer(current, current->type_def, owner));
                    goto next_instruction;
                }

                runtimeError(vm, "Runtime Error: this record has no field '%s': it is not the record type it was cast to "
                     "(a typecast between different record types is refused; PSCAL keeps values as values).", field_name);
                return INTERPRET_RUNTIME_ERROR;
            }
            case GET_FIELD_ADDRESS_KEEP: {
                uint8_t field_name_idx = READ_BYTE();
                if (!vmStackHasOperands(vm, GET_FIELD_ADDRESS_KEEP, 1)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                const char* field_name = vmFieldNameOperand(vm, field_name_idx);
                if (!field_name) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* base_val_ptr = vm->stackTop - 1;
                bool invalid_type = false;
                Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
                if (invalid_type) {
                    runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (record_struct_ptr == NULL) {
                    runtimeError(vm, "VM Error: Cannot access field on a nil pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
                    vmReportFieldBaseNotRecord(vm, record_struct_ptr);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // VM 2.0 Phase 4j (Stage B): this address is about to be
                // handed out for a potential in-place mutation (SET_INDIRECT,
                // further field/element chaining, or VAR-param aliasing) --
                // clone the RecordObj here if it's still shared, before
                // resolving the field's storage address.
                vmOwnCell(vm, record_struct_ptr);

                FieldValue* current = vmFindRecordField(vm, record_struct_ptr, field_name, field_name_idx);
                if (current) {
                    push(vm, makeFieldAddressPointer(current, current->type_def,
                                                              vmRetainPointerOwner(base_val_ptr)));
                    goto next_instruction;
                }

                runtimeError(vm, "Runtime Error: this record has no field '%s': it is not the record type it was cast to "
                     "(a typecast between different record types is refused; PSCAL keeps values as values).", field_name);
                return INTERPRET_RUNTIME_ERROR;
            }
            case GET_FIELD_ADDRESS_KEEP16: {
                uint16_t field_name_idx = READ_SHORT(vm);
                if (!vmStackHasOperands(vm, GET_FIELD_ADDRESS_KEEP16, 1)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                const char* field_name = vmFieldNameOperand(vm, field_name_idx);
                if (!field_name) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* base_val_ptr = vm->stackTop - 1;
                bool invalid_type = false;
                Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
                if (invalid_type) {
                    runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (record_struct_ptr == NULL) {
                    runtimeError(vm, "VM Error: Cannot access field on a nil pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
                    vmReportFieldBaseNotRecord(vm, record_struct_ptr);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // VM 2.0 Phase 4j (Stage B): this address is about to be
                // handed out for a potential in-place mutation (SET_INDIRECT,
                // further field/element chaining, or VAR-param aliasing) --
                // clone the RecordObj here if it's still shared, before
                // resolving the field's storage address.
                vmOwnCell(vm, record_struct_ptr);

                FieldValue* current = vmFindRecordField(vm, record_struct_ptr, field_name, field_name_idx);
                if (current) {
                    push(vm, makeFieldAddressPointer(current, current->type_def,
                                                              vmRetainPointerOwner(base_val_ptr)));
                    goto next_instruction;
                }

                runtimeError(vm, "Runtime Error: this record has no field '%s': it is not the record type it was cast to "
                     "(a typecast between different record types is refused; PSCAL keeps values as values).", field_name);
                return INTERPRET_RUNTIME_ERROR;
            }
            case LOAD_FIELD_VALUE_BY_NAME: {
                uint8_t field_name_idx = READ_BYTE();
                Value base_val = pop(vm);
                const Value* name_val = (field_name_idx < vm->chunk->constants_count)
                                        ? &vm->chunk->constants[field_name_idx]
                                        : NULL;
                const char* field_name = (name_val && VALUE_TYPE(*name_val) == TYPE_STRING)
                                          ? AS_STRING(*name_val)
                                          : NULL;
                bool ok = pushFieldValueByName(vm, &base_val, field_name, field_name_idx);
                freeValue(&base_val);
                if (!ok) return INTERPRET_RUNTIME_ERROR;
                break;
            }
            case LOAD_FIELD_VALUE_BY_NAME16: {
                uint16_t field_name_idx = READ_SHORT(vm);
                Value base_val = pop(vm);
                const Value* name_val = (field_name_idx < vm->chunk->constants_count)
                                        ? &vm->chunk->constants[field_name_idx]
                                        : NULL;
                const char* field_name = (name_val && VALUE_TYPE(*name_val) == TYPE_STRING)
                                          ? AS_STRING(*name_val)
                                          : NULL;
                bool ok = pushFieldValueByName(vm, &base_val, field_name, field_name_idx);
                freeValue(&base_val);
                if (!ok) return INTERPRET_RUNTIME_ERROR;
                break;
            }
            case GET_ELEMENT_ADDRESS: {
                uint8_t dimension_count = READ_BYTE();
                // `a[i] := v` compiles to v; i; &a; GET_ELEMENT_ADDRESS; SWAP;
                // SET_INDIRECT. For a scalar or byte element, store v there
                // directly instead of making the element pointer that
                // SET_INDIRECT frees at once (see vmFusedElementStore).
                bool fuse_store = !vm->opt_disabled && !opcode_profile_enabled &&
                                  vm->trace_head_instructions <= 0 &&
                                  vm->ip + 1 < vm->chunk->code + vm->chunk->count &&
                                  vm->ip[0] == SWAP && vm->ip[1] == SET_INDIRECT &&
                                  !vm->pascal_addr_one_past;
                /* Set by __pas_addr_one_past for a written @a[i]; consumed
                 * here whatever path this address takes. */
                bool addr_one_past = vm->pascal_addr_one_past;
                vm->pascal_addr_one_past = false;

                // Pop the base operand first so type checking does not
                // depend on stack offsets.
                Value operand = pop(vm);

                // A character/byte/opaque address is not a Value: reading
                // it as one (below) would run off its buffer (`s[2][1]`).
                if (VALUE_TYPE(operand) == TYPE_POINTER && vmPointerTargetIsNotValue(&operand)) {
                    runtimeError(vm, "VM Error: Cannot index through a character, byte or opaque address.");
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // Special handling for strings when there is exactly one
                // index.  We avoid referencing stackTop-2 by working with the
                // popped operand directly and reusing it if it represents a
                // string.
                if (dimension_count == 1 && VALUE_TYPE(operand) == TYPE_POINTER) {
                    Value* base_val = vmPointerToRawByte(&operand) ? NULL : (Value*)AS_POINTER(operand);
                    if (base_val && isPascalStringType(VALUE_TYPE(*base_val))) {
                        Value index_val = pop(vm);
                        if (!isIntlikeType(VALUE_TYPE(index_val))) {
                            runtimeError(vm, "VM Error: String index must be an integer.");
                            freeValue(&index_val);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        long long pscal_index = VAL_INT(index_val);
                        freeValue(&index_val);

                        // VM 2.0 Phase 4j (Stage B): this address is about to
                        // be handed out for a potential in-place mutation
                        // (SET_INDIRECT, or aliased into a VAR parameter) --
                        // clone the StringObj here if it's still shared,
                        // BEFORE computing an address into it, so a write
                        // through this pointer can never leak into another
                        // Value that shares the same buffer via 4j's cheap
                        // copyValueForStack retain-share.
                        vmOwnCell(vm, base_val);

                        // A pinned char pointer (makeStringCharPointer),
                        // indexed by code point for a UnicodeString.
                        bool pushed = vmPushStringCharAddress(vm, base_val, pscal_index, true);
                        freeValue(&operand);
                        if (!pushed) {
                            if (vmPascalTakeUnwound(vm)) break;
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        break;
                    }
                }

                // Up to 8 dimensions index from the stack: this ran a malloc/free
                // pair on every element access.
                int indices_inline[8];
                int* indices = dimension_count <= 8 ? indices_inline
                                                    : malloc(sizeof(int) * dimension_count);
                if (!indices) { runtimeError(vm, "VM Error: Malloc failed for array indices."); freeValue(&operand); return INTERPRET_RUNTIME_ERROR; }

                for (int i = 0; i < dimension_count; i++) {
                    Value index_val = pop(vm);
                    if (!vmIndexValueToInt(vm, &index_val, &indices[dimension_count - 1 - i])) {
                        if (indices != indices_inline) free(indices);
                        freeValue(&index_val);
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    VM_FREE_TEMP(&index_val);
                }

                Value* array_val_ptr = NULL;
                Value shared_snapshot = makeNil();
                // Initialised lazily, only on the pointer-to-array-type path
                // that actually uses it: an eager init callocs an ArrayObj on
                // every element access and only that path ever frees it.
                Value temp_wrapper;
                memset(&temp_wrapper, 0, sizeof(temp_wrapper));
                bool using_wrapper = false;
                bool using_snapshot = false;

                if (VALUE_TYPE(operand) == TYPE_POINTER) {
                    Value* candidate = (Value*)AS_POINTER(operand);
                    /* A byte view (p := @Bytes[k] for a pointer to an array
                     * of bytes) points at a raw byte, not at a Value. */
                    bool raw_target = vmPointerToRawByte(&operand);
                    if (!candidate || (!raw_target && vmValueIsDisposed(candidate))) {
                        runtimeError(vm, candidate ? "VM Error: Array access through a dangling pointer (its target was disposed)."
                                                   : "VM Error: Array access through a nil pointer.");
                        if (indices != indices_inline) free(indices);
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (!raw_target && VALUE_TYPE(*candidate) == TYPE_ARRAY) {
                        // VM 2.0 follow-up to dynamic_array_fresh_publish_race
                        // (pscal-core f65432e): `candidate` here can alias a
                        // shared global's live Value cell. This opcode always
                        // hands out an address that MAY be used to mutate the
                        // array in place or alias it as a VAR parameter, so
                        // (unlike LOAD_ELEMENT_VALUE's read-only snapshot,
                        // which is freed before that opcode returns) the
                        // retained reference this snapshot takes on a
                        // dynamic array must OUTLIVE this opcode -- it gets
                        // transferred into the returned pointer's
                        // PointerObj.retained_array below (core/types.h)
                        // instead of being freed here. Checking
                        // ARRAY_IS_DYNAMIC(*candidate) before any lock would
                        // itself race a concurrent SetLength publish the
                        // same way LOAD_ELEMENT_VALUE's did, so call
                        // copyDynamicArraySnapshotValue() unconditionally
                        // first and branch on the result.
                        shared_snapshot = copyDynamicArraySnapshotValue(candidate);
                        if (ARRAY_IS_DYNAMIC(shared_snapshot)) {
                            array_val_ptr = &shared_snapshot;
                            using_snapshot = true;
                        } else {
                            array_val_ptr = candidate;
                        }
                    } else if (PTR_BASE_TYPE_NODE(operand) && PTR_BASE_TYPE_NODE(operand)->type == AST_ARRAY_TYPE) {
                        vmInitArrayIndexWrapper(&temp_wrapper);
                        AST* arrayType = PTR_BASE_TYPE_NODE(operand);
                        int dims = arrayType->child_count;
                        {
                            // SET_VALUE_TYPE resets .bits to a nil-pointer
                            // placeholder (VM 2.0 Phase 4i checkpoint 3b), but
                            // temp_wrapper already has a real ArrayObj* from
                            // vmInitArrayIndexWrapper's pscalArrayEnsureObj
                            // call just above -- capture it first and re-tag with
                            // the wrapper that's actually there, same
                            // "re-tag after retype" fix checkpoint 2 needed
                            // for TYPE_THREAD.
                            ArrayObj *reset_a = PSCAL_VALUE_PTR(temp_wrapper, ArrayObj);
                            SET_VALUE_TYPE(&temp_wrapper, TYPE_ARRAY);
                            pscalValueSetHeapPtrBits(&temp_wrapper, reset_a);
                        }
                        ARRAY_DIMENSIONS(temp_wrapper) = dims;
                        ARRAY_ELEMENT_TYPE(temp_wrapper) = vmResolveArrayElementType(arrayType);
                        ARRAY_IS_PACKED(temp_wrapper) = isPackedByteElementType(ARRAY_ELEMENT_TYPE(temp_wrapper));
                        if (ARRAY_IS_PACKED(temp_wrapper)) {
                            AS_ARRAY_RAW(temp_wrapper) = (uint8_t*)AS_POINTER(operand);
                        } else {
                            AS_ARRAY(temp_wrapper) = (Value*)AS_POINTER(operand);
                        }
                        ARRAY_LOWER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                        ARRAY_UPPER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                        if (!ARRAY_LOWER_BOUNDS(temp_wrapper) || !ARRAY_UPPER_BOUNDS(temp_wrapper)) {
                            runtimeError(vm, "VM Error: Malloc failed for temporary array wrapper bounds.");
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                            if (indices != indices_inline) free(indices);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        for (int i = 0; i < dims; i++) {
                            int lb = 0, ub = -1;
                            AST* sub = arrayType->children[i];
                            if (sub && !vmResolveArraySubrangeBounds(vm, sub, &lb, &ub)) {
                                vmFreeArrayIndexWrapper(&temp_wrapper);
                                if (indices != indices_inline) free(indices);
                                freeValue(&operand);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            ARRAY_LOWER_BOUNDS(temp_wrapper)[i] = lb;
                            ARRAY_UPPER_BOUNDS(temp_wrapper)[i] = ub;
                        }
                        if (!vmPointerArrayViewFits(vm, &operand, &temp_wrapper)) {
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        array_val_ptr = &temp_wrapper;
                        using_wrapper = true;
                    } else if (!raw_target && dimension_count == 1 && !frontendIsAether() &&
                               (vmIsStringBytePointer(candidate) || vmPointerToRawByte(candidate)) &&
                               vmPointerViewType(candidate) != TYPE_UNKNOWN &&
                               !vmViewIsNatural(candidate, vmPointerViewType(candidate))) {
                        /* @p[i] / p[i] := v for a pointer cast to a wider type
                         * over bytes: the i-th such place, still that pointer. */
                        Value element;
                        bool ok = vmViewPointerIndex(vm, candidate, indices[0], &element);
                        if (indices != indices_inline) free(indices);
                        freeValue(&operand);
                        if (!ok) return INTERPRET_RUNTIME_ERROR;
                        push(vm, element);
                        break;
                    } else if (!raw_target && dimension_count == 1 && !frontendIsAether() && vmIsStringBytePointer(candidate)) {
                        /* p[i] := c for a PChar into a string. */
                        Value element;
                        bool ok = vmStringCharPointerStep(vm, candidate, indices[0], &element);
                        if (indices != indices_inline) free(indices);
                        freeValue(&operand);
                        if (!ok) return INTERPRET_RUNTIME_ERROR;
                        push(vm, element);
                        break;
                    } else if (!raw_target && VALUE_TYPE(*candidate) == TYPE_POINTER && dimension_count == 1 && !frontendIsAether()) {
                        ArrayObj* owner = NULL;
                        void* target = vmPointerIndexTarget(vm, candidate, indices[0], &owner);
                        if (indices != indices_inline) free(indices);
                        if (!target) {
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        PointerObj* src_po = PSCAL_VALUE_PTR(*candidate, PointerObj);
                        // p[i] := v through a typed pointer: as above, store
                        // instead of making the element pointer, for a byte
                        // (the pointer's own byte view) or a scalar Value.
                        if (fuse_store) {
                            AST* elem_type = src_po->base_type_node;
                            bool byte_elem = elem_type == BYTE_ARRAY_PTR_SENTINEL;
                            AST* fused_type = NULL;
                            if (byte_elem || (!owner->is_packed &&
                                              vmFusedStoreScalarElement((Value*)target, elem_type, &fused_type))) {
                                bool stored = byte_elem ? vmFusedElementStore(vm, NULL, (uint8_t*)target, NULL, NULL)
                                                        : vmFusedElementStore(vm, (Value*)target, NULL, elem_type, fused_type);
                                freeValue(&operand);
                                if (!stored) return INTERPRET_RUNTIME_ERROR;
                                VM_NEXT_OPT();
                                break;
                            }
                        }
                        pscalPointerRetainArray(owner);
                        push(vm, makeRetainedArrayElementPointer(target, src_po->base_type_node, owner));
                        freeValue(&operand);
                        break;
                    } else {
                        runtimeError(vm, "VM Error: Pointer does not point to an array for element access.");
                        if (indices != indices_inline) free(indices);
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (VALUE_TYPE(operand) == TYPE_ARRAY) {
                    // An array value, not its address: the element address
                    // handed out would point into storage only this popped
                    // copy keeps alive, so the copy could never be freed.
                    // No compiler emits this.
                    runtimeError(vm, "VM Error: GET_ELEMENT_ADDRESS needs a pointer to the array, not an array value.");
                    if (indices != indices_inline) free(indices);
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                } else {
                    if (frontendIsAether()) runtimeError(vm, "[AETH-RUNTIME-INDEX-NOT-ARRAY] cannot index this value: it is not an array. hint: indexing a 1-D array two-dimensionally (dp[i][j]) does this -- a `let dp: Int[]` is flat, so use a single index dp[i * width + j], or build an array of arrays.");
                    else runtimeError(vm, "Cannot index this value: it is not an array.");
                    if (indices != indices_inline) free(indices);
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // More indices than the array has dimensions: the extra ones
                // used to be dropped silently. (A dimensionless array is an
                // empty dynamic one; the bounds check below reports that.)
                if (ARRAY_DIMENSIONS(*array_val_ptr) > 0 &&
                    dimension_count > ARRAY_DIMENSIONS(*array_val_ptr)) {
                    runtimeError(vm, "VM Error: %u indices for an array of %d dimension(s).",
                                 dimension_count, ARRAY_DIMENSIONS(*array_val_ptr));
                    if (indices != indices_inline) free(indices);
                    freeValue(&operand);
                    if (using_wrapper) {
                        vmFreeArrayIndexWrapper(&temp_wrapper);
                    }
                    if (using_snapshot) {
                        freeValue(&shared_snapshot);
                    }
                    return INTERPRET_RUNTIME_ERROR;
                }

                // VM 2.0 Phase 4j (Stage B): this opcode always returns an
                // address that MAY be used to mutate the array in place
                // (SET_INDIRECT, VAR-param aliasing, or Inc/Dec-style
                // read-modify-write) -- clone here if still shared, before
                // computing any offset into it. A no-op when array_val_ptr
                // is the temp_wrapper/operand-literal case (always
                // freshly-built, refcount 1) or already uniquely owned;
                // dynamic arrays are permanently exempt (valueEnsureUnique
                // itself branches on ArrayObj.is_dynamic).
                vmOwnCell(vm, array_val_ptr);

                // See the matching comment in LOAD_ELEMENT_VALUE: a dynamic
                // array's true dimensionality can exceed dimension_count
                // here (e.g. `g[i][j]` against a value from
                // SetLength(g, 6, 6), dimensions==2). When that happens,
                // produce a sub-array VIEW instead of a final address so the
                // next opcode in the chain can finish the indexing. Since
                // this opcode must return a stable pointer (the caller may
                // write through it via SET_INDIRECT, or index further into
                // it), the view is heap-allocated and tagged
                // OWNED_POINTER_SENTINEL so freeValue() on the pointer Value
                // (already called unconditionally on the TYPE_POINTER path
                // below and by any consumer that later frees its own popped
                // operand) releases both the wrapper allocation and this
                // view's share of the underlying array's refcount.
                if (dimension_count < (uint8_t)ARRAY_DIMENSIONS(*array_val_ptr)) {
                    Value* slice = malloc(sizeof(Value));
                    bool slice_oob = false;
                    bool slice_ok = slice && makeDynamicArraySliceValue(array_val_ptr, dimension_count, indices, slice, &slice_oob);
                    if (indices != indices_inline) free(indices);
                    if (!slice_ok) {
                        free(slice);
                        vmReportArrayElementOutOfBounds(vm);
                        freeValue(&operand);
                        if (using_wrapper) {
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                        }
                        if (using_snapshot) {
                            freeValue(&shared_snapshot);
                        }
                        if (vmPascalTakeUnwound(vm)) break;
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    push(vm, makePointer(slice, OWNED_POINTER_SENTINEL));
                    if (VALUE_TYPE(operand) == TYPE_POINTER) {
                        freeValue(&operand);
                    }
                    if (using_wrapper) {
                        vmFreeArrayIndexWrapper(&temp_wrapper);
                    }
                    // makeDynamicArraySliceValue() above already took its
                    // own retained reference (view_of) on the underlying
                    // array -- this snapshot's own retain is no longer
                    // needed once the slice exists independently.
                    if (using_snapshot) {
                        freeValue(&shared_snapshot);
                    }
                    break;
                }

                /* @a[High(a)+1] (see __pas_addr_one_past): the place just past
                 * a one-dimensional array's last element. */
                bool one_past_end = false;
                if (addr_one_past) {
                    ArrayObj* opa = PSCAL_VALUE_PTR(*array_val_ptr, ArrayObj);
                    one_past_end = opa && opa->dimensions == 1 && opa->upper_bounds &&
                                   indices[0] == opa->upper_bounds[0] + 1 &&
                                   opa->upper_bounds[0] < INT_MAX;
                }

                /* Bounds-check before computeFlatOffset(), which would otherwise
                 * print a location-less line and exit. See
                 * vmCheckArrayIndexBounds(). */
                if (!one_past_end && !vmCheckArrayIndexBounds(vm, array_val_ptr, indices)) {
                    if (indices != indices_inline) free(indices);
                    freeValue(&operand);
                    if (using_wrapper) {
                        vmFreeArrayIndexWrapper(&temp_wrapper);
                    }
                    if (using_snapshot) {
                        freeValue(&shared_snapshot);
                    }
                    if (vmPascalTakeUnwound(vm)) break;
                    return INTERPRET_RUNTIME_ERROR;
                }

                int total_size = calculateArrayTotalSize(array_val_ptr);
                int offset = one_past_end ? total_size : computeFlatOffset(array_val_ptr, indices);
                if (indices != indices_inline) free(indices);

                if (offset < 0 || (offset >= total_size && !(one_past_end && offset == total_size))) {
                    vmReportArrayElementOutOfBounds(vm);
                    freeValue(&operand);
                    if (using_wrapper) {
                        vmFreeArrayIndexWrapper(&temp_wrapper);
                    }
                    if (using_snapshot) {
                        freeValue(&shared_snapshot);
                    }
                    if (vmPascalTakeUnwound(vm)) break;
                    return INTERPRET_RUNTIME_ERROR;
                }

                AST* element_base_type = NULL;
                if (ARRAY_ELEMENT_TYPE_DEF(*array_val_ptr)) {
                    element_base_type = ARRAY_ELEMENT_TYPE_DEF(*array_val_ptr);
                } else if (using_wrapper && PTR_BASE_TYPE_NODE(operand) &&
                           PTR_BASE_TYPE_NODE(operand)->type == AST_ARRAY_TYPE) {
                    // Only trust PTR_BASE_TYPE_NODE(operand) as a real AST*
                    // here when using_wrapper is true -- that's the same
                    // condition under which this opcode already validated
                    // it as a genuine AST_ARRAY_TYPE node (see the
                    // temp_wrapper construction above). Without this guard,
                    // a slice/view Value's element_type_def can be NULL
                    // (inherited from an array whose own element type has
                    // no AST def, e.g. a plain scalar) while `operand` is a
                    // pointer whose base_type_node is one of the *_SENTINEL
                    // fake-AST markers (OWNED_POINTER_SENTINEL etc, see
                    // string_sentinels.h) -- dereferencing those crashes.
                    element_base_type = PTR_BASE_TYPE_NODE(operand)->right;
                }

                if (ARRAY_IS_PACKED(*array_val_ptr)) {
                    if (!AS_ARRAY_RAW(*array_val_ptr)) {
                        runtimeError(vm, "VM Error: Packed array storage missing.");
                        freeValue(&operand);
                        if (using_wrapper) {
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                        }
                        if (using_snapshot) {
                            freeValue(&shared_snapshot);
                        }
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    // VM 2.0 follow-up to dynamic_array_fresh_publish_race
                    // (pscal-core f65432e): when using_snapshot, this
                    // address points into shared_snapshot's own retained
                    // ArrayObj -- hand that retained reference off to the
                    // returned pointer (PointerObj.retained_array,
                    // core/types.h) instead of freeing shared_snapshot
                    // below, so the buffer stays alive for exactly as long
                    // as the pointer does, even across a concurrent
                    // SetLength() on the live global this snapshot was
                    // taken from.
                    if (fuse_store) {
                        bool stored = vmFusedElementStore(vm, NULL, &AS_ARRAY_RAW(*array_val_ptr)[offset], NULL, NULL);
                        if (VALUE_TYPE(operand) == TYPE_POINTER) freeValue(&operand);
                        if (using_wrapper) vmFreeArrayIndexWrapper(&temp_wrapper);
                        if (using_snapshot) freeValue(&shared_snapshot);
                        if (!stored) return INTERPRET_RUNTIME_ERROR;
                        VM_NEXT_OPT();
                        break;
                    }
                    Value byte_ptr;
                    if (using_snapshot) {
                        byte_ptr = makeRetainedArrayElementPointer(&AS_ARRAY_RAW(*array_val_ptr)[offset],
                                                                   BYTE_ARRAY_PTR_SENTINEL,
                                                                   vmSnapshotOwner(&shared_snapshot));
                    } else {
                        // A static array inside a dynamic array's element
                        // lives in that array's storage: keep it alive.
                        byte_ptr = (using_wrapper ? makeRetainedArrayElementPointer : makeInnerElementPointer)(
                            &AS_ARRAY_RAW(*array_val_ptr)[offset], BYTE_ARRAY_PTR_SENTINEL, vmRetainPointerOwner(&operand));
                    }
                    // How many bytes the pointer may reach (BlockRead and
                    // BlockWrite clamp to it; see PointerObj.extent).
                    pscalPointerSetExtent(PSCAL_VALUE_PTR(byte_ptr, PointerObj), total_size - (int)offset);
                    push(vm, byte_ptr);
                } else {
                    Value* element = &AS_ARRAY(*array_val_ptr)[offset];
                    AST* fused_type = NULL;
                    if (fuse_store && vmFusedStoreScalarElement(element, element_base_type, &fused_type)) {
                        bool stored = vmFusedElementStore(vm, element, NULL, element_base_type, fused_type);
                        if (VALUE_TYPE(operand) == TYPE_POINTER) freeValue(&operand);
                        if (using_wrapper) vmFreeArrayIndexWrapper(&temp_wrapper);
                        if (using_snapshot) freeValue(&shared_snapshot);
                        if (!stored) return INTERPRET_RUNTIME_ERROR;
                        VM_NEXT_OPT();
                        break;
                    }
                    Value elem_ptr = using_snapshot
                        ? makeRetainedArrayElementPointer(&AS_ARRAY(*array_val_ptr)[offset], element_base_type,
                                                          vmSnapshotOwner(&shared_snapshot))
                        : (using_wrapper ? makeRetainedArrayElementPointer : makeInnerElementPointer)(
                              &AS_ARRAY(*array_val_ptr)[offset], element_base_type, vmRetainPointerOwner(&operand));
                    // The elements it may reach (BlockRead and BlockWrite;
                    // see PointerObj.extent).
                    pscalPointerSetExtent(PSCAL_VALUE_PTR(elem_ptr, PointerObj), total_size - (int)offset);
                    push(vm, elem_ptr);
                }

                if (VALUE_TYPE(operand) == TYPE_POINTER) {
                    /* An element of a variant array field: its pointer
                     * brings the field up to date too. */
                    vmPointerInheritOverlay(vm, &operand);
                    freeValue(&operand);
                }
                if (using_wrapper) {
                    vmFreeArrayIndexWrapper(&temp_wrapper);
                }
                // shared_snapshot's retain was transferred into the pointer
                // above (using_snapshot case) -- do not also free it here.

                VM_NEXT_OPT();
                break;
            }
            case GET_ELEMENT_ADDRESS_CONST: {
                uint32_t flat_offset = READ_UINT32(vm);
                /* Consumed here whatever path this address takes. */
                bool addr_one_past = vm->pascal_addr_one_past;
                vm->pascal_addr_one_past = false;
                Value operand = pop(vm);

                // See GET_ELEMENT_ADDRESS: such an address is not a Value.
                if (VALUE_TYPE(operand) == TYPE_POINTER && vmPointerTargetIsNotValue(&operand)) {
                    runtimeError(vm, "VM Error: Cannot index through a character, byte or opaque address.");
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (VALUE_TYPE(operand) == TYPE_POINTER) {
                    Value* base_val = vmPointerToRawByte(&operand) ? NULL : (Value*)AS_POINTER(operand);
                    if (base_val && isPascalStringType(VALUE_TYPE(*base_val))) {
                        aetherTextCell(base_val);
                        const char* str = AS_STRING(*base_val) ? AS_STRING(*base_val) : "";
                        size_t byte_len = strlen(str);
                        bool unicode = VALUE_TYPE(*base_val) == TYPE_UNICODE_STRING;
                        size_t len = unicode ? utf8CodepointCount(str, byte_len) : byte_len;
                        bool strict = vmTakeStrictStringIndex(vm);

                        /* Past a ShortString's length, inside its capacity:
                         * see vmPushStringCharAddress. */
                        if (!strict && !unicode && (size_t)flat_offset >= len &&
                            (long long)flat_offset + 1 <= vmPascalShortCapacity(base_val)) {
                            Value p = makePointer(base_val, STRING_LENGTH_SENTINEL);
                            PSCAL_VALUE_PTR(p, PointerObj)->string_index = (size_t)flat_offset + 1;
                            push(vm, p);
                            freeValue(&operand);
                            break;
                        }
                        if ((size_t)flat_offset >= len) {
                            if (vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", false)) {
                                freeValue(&operand);
                                vmPascalTakeUnwound(vm);
                                break;
                            }
                            unsigned long long display_index = vmDisplayIndexFromOffset(flat_offset);
                            runtimeError(vm,
                                         "Runtime Error: String index (%llu) out of bounds for string of length %zu.",
                                         display_index, len);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }

                        // VM 2.0 Phase 4j (Stage B): see the matching comment
                        // in GET_ELEMENT_ADDRESS.
                        vmOwnCell(vm, base_val);

                        // A pinned char pointer, as in GET_ELEMENT_ADDRESS.
                        size_t byte_offset = (unicode && len != byte_len)
                                                 ? utf8ByteOffsetForCodepointIndex(AS_STRING(*base_val), byte_len, flat_offset)
                                                 : (size_t)flat_offset;
                        push(vm, makeStringCharPointer(base_val, flat_offset, unicode, &AS_STRING(*base_val)[byte_offset]));
                        freeValue(&operand);
                        break;
                    }
                }

                Value* array_val_ptr = NULL;
                Value shared_snapshot = makeNil();
                // Initialised lazily, only on the pointer-to-array-type path
                // that actually uses it: an eager init callocs an ArrayObj on
                // every element access and only that path ever frees it.
                Value temp_wrapper;
                memset(&temp_wrapper, 0, sizeof(temp_wrapper));
                bool using_wrapper = false;
                bool using_snapshot = false;

                if (VALUE_TYPE(operand) == TYPE_POINTER) {
                    Value* candidate = (Value*)AS_POINTER(operand);
                    /* A byte view (p := @Bytes[k] for a pointer to an array
                     * of bytes) points at a raw byte, not at a Value. */
                    bool raw_target = vmPointerToRawByte(&operand);
                    if (!candidate || (!raw_target && vmValueIsDisposed(candidate))) {
                        runtimeError(vm, candidate ? "VM Error: Array access through a dangling pointer (its target was disposed)."
                                                   : "VM Error: Array access through a nil pointer.");
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (!raw_target && VALUE_TYPE(*candidate) == TYPE_ARRAY) {
                        // VM 2.0 follow-up to dynamic_array_fresh_publish_race
                        // (pscal-core f65432e): see the matching comment in
                        // GET_ELEMENT_ADDRESS -- same hazard, same fix.
                        shared_snapshot = copyDynamicArraySnapshotValue(candidate);
                        if (ARRAY_IS_DYNAMIC(shared_snapshot)) {
                            array_val_ptr = &shared_snapshot;
                            using_snapshot = true;
                        } else {
                            array_val_ptr = candidate;
                        }
                    } else if (PTR_BASE_TYPE_NODE(operand) && PTR_BASE_TYPE_NODE(operand)->type == AST_ARRAY_TYPE) {
                        vmInitArrayIndexWrapper(&temp_wrapper);
                        AST* arrayType = PTR_BASE_TYPE_NODE(operand);
                        int dims = arrayType->child_count;
                        {
                            // SET_VALUE_TYPE resets .bits to a nil-pointer
                            // placeholder (VM 2.0 Phase 4i checkpoint 3b), but
                            // temp_wrapper already has a real ArrayObj* from
                            // vmInitArrayIndexWrapper's pscalArrayEnsureObj
                            // call just above -- capture it first and re-tag with
                            // the wrapper that's actually there, same
                            // "re-tag after retype" fix checkpoint 2 needed
                            // for TYPE_THREAD.
                            ArrayObj *reset_a = PSCAL_VALUE_PTR(temp_wrapper, ArrayObj);
                            SET_VALUE_TYPE(&temp_wrapper, TYPE_ARRAY);
                            pscalValueSetHeapPtrBits(&temp_wrapper, reset_a);
                        }
                        ARRAY_DIMENSIONS(temp_wrapper) = dims;
                        ARRAY_ELEMENT_TYPE(temp_wrapper) = vmResolveArrayElementType(arrayType);
                        ARRAY_IS_PACKED(temp_wrapper) = isPackedByteElementType(ARRAY_ELEMENT_TYPE(temp_wrapper));
                        if (ARRAY_IS_PACKED(temp_wrapper)) {
                            AS_ARRAY_RAW(temp_wrapper) = (uint8_t*)AS_POINTER(operand);
                        } else {
                            AS_ARRAY(temp_wrapper) = (Value*)AS_POINTER(operand);
                        }
                        ARRAY_LOWER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                        ARRAY_UPPER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                        if (!ARRAY_LOWER_BOUNDS(temp_wrapper) || !ARRAY_UPPER_BOUNDS(temp_wrapper)) {
                            runtimeError(vm, "VM Error: Malloc failed for temporary array wrapper bounds.");
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        for (int i = 0; i < dims; i++) {
                            int lb = 0, ub = -1;
                            AST* sub = arrayType->children[i];
                            if (sub && !vmResolveArraySubrangeBounds(vm, sub, &lb, &ub)) {
                                vmFreeArrayIndexWrapper(&temp_wrapper);
                                freeValue(&operand);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            ARRAY_LOWER_BOUNDS(temp_wrapper)[i] = lb;
                            ARRAY_UPPER_BOUNDS(temp_wrapper)[i] = ub;
                        }
                        if (!vmPointerArrayViewFits(vm, &operand, &temp_wrapper)) {
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        array_val_ptr = &temp_wrapper;
                        using_wrapper = true;
                    } else {
                        runtimeError(vm, "VM Error: Pointer does not point to an array for element access.");
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (VALUE_TYPE(operand) == TYPE_ARRAY) {
                    array_val_ptr = &operand;
                } else {
                    if (frontendIsAether()) runtimeError(vm, "[AETH-RUNTIME-INDEX-NOT-ARRAY] cannot index this value: it is not an array. hint: indexing a 1-D array two-dimensionally (dp[i][j]) does this -- a `let dp: Int[]` is flat, so use a single index dp[i * width + j], or build an array of arrays.");
                    else runtimeError(vm, "Cannot index this value: it is not an array.");
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // VM 2.0 Phase 4j (Stage B): see the matching comment in
                // GET_ELEMENT_ADDRESS. (An operand that is the array itself
                // is off the stack: what it shares there is the variable.)
                if (array_val_ptr == &operand) valueEnsureUnique(array_val_ptr);
                else vmOwnCell(vm, array_val_ptr);

                int total_size = calculateArrayTotalSize(array_val_ptr);
                bool one_past_end = false;
                if (addr_one_past) {
                    /* @a[High(a)+1]: see GET_ELEMENT_ADDRESS. */
                    ArrayObj* opa = PSCAL_VALUE_PTR(*array_val_ptr, ArrayObj);
                    one_past_end = opa && opa->dimensions == 1 && flat_offset == (uint32_t)total_size;
                }
                if (flat_offset >= (uint32_t)total_size && !one_past_end) {
                    vmReportArrayElementOutOfBounds(vm);
                    if (VALUE_TYPE(operand) == TYPE_POINTER) {
                        freeValue(&operand);
                    }
                    if (using_wrapper) {
                        vmFreeArrayIndexWrapper(&temp_wrapper);
                    }
                    if (using_snapshot) {
                        freeValue(&shared_snapshot);
                    }
                    if (vmPascalTakeUnwound(vm)) break;
                    return INTERPRET_RUNTIME_ERROR;
                }

                AST* element_base_type = NULL;
                if (ARRAY_ELEMENT_TYPE_DEF(*array_val_ptr)) {
                    element_base_type = ARRAY_ELEMENT_TYPE_DEF(*array_val_ptr);
                } else if (using_wrapper && PTR_BASE_TYPE_NODE(operand) &&
                           PTR_BASE_TYPE_NODE(operand)->type == AST_ARRAY_TYPE) {
                    // Only trust PTR_BASE_TYPE_NODE(operand) as a real AST*
                    // here when using_wrapper is true -- that's the same
                    // condition under which this opcode already validated
                    // it as a genuine AST_ARRAY_TYPE node (see the
                    // temp_wrapper construction above). Without this guard,
                    // a slice/view Value's element_type_def can be NULL
                    // (inherited from an array whose own element type has
                    // no AST def, e.g. a plain scalar) while `operand` is a
                    // pointer whose base_type_node is one of the *_SENTINEL
                    // fake-AST markers (OWNED_POINTER_SENTINEL etc, see
                    // string_sentinels.h) -- dereferencing those crashes.
                    element_base_type = PTR_BASE_TYPE_NODE(operand)->right;
                }

                if (ARRAY_IS_PACKED(*array_val_ptr)) {
                    if (!AS_ARRAY_RAW(*array_val_ptr)) {
                        runtimeError(vm, "VM Error: Packed array storage missing.");
                        freeValue(&operand);
                        if (using_wrapper) {
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                        }
                        if (using_snapshot) {
                            freeValue(&shared_snapshot);
                        }
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    Value byte_ptr;
                    if (using_snapshot) {
                        byte_ptr = makeRetainedArrayElementPointer(&AS_ARRAY_RAW(*array_val_ptr)[flat_offset],
                                                                   BYTE_ARRAY_PTR_SENTINEL,
                                                                   vmSnapshotOwner(&shared_snapshot));
                    } else {
                        // See GET_ELEMENT_ADDRESS: keep an enclosing dynamic
                        // array alive.
                        byte_ptr = (using_wrapper ? makeRetainedArrayElementPointer : makeInnerElementPointer)(
                            &AS_ARRAY_RAW(*array_val_ptr)[flat_offset], BYTE_ARRAY_PTR_SENTINEL, vmRetainPointerOwner(&operand));
                    }
                    // How many bytes the pointer may reach (BlockRead and
                    // BlockWrite clamp to it; see PointerObj.extent).
                    pscalPointerSetExtent(PSCAL_VALUE_PTR(byte_ptr, PointerObj), total_size - (int)flat_offset);
                    push(vm, byte_ptr);
                } else {
                    Value elem_ptr = using_snapshot
                        ? makeRetainedArrayElementPointer(&AS_ARRAY(*array_val_ptr)[flat_offset], element_base_type,
                                                          vmSnapshotOwner(&shared_snapshot))
                        : (using_wrapper ? makeRetainedArrayElementPointer : makeInnerElementPointer)(
                              &AS_ARRAY(*array_val_ptr)[flat_offset], element_base_type, vmRetainPointerOwner(&operand));
                    pscalPointerSetExtent(PSCAL_VALUE_PTR(elem_ptr, PointerObj), total_size - (int)flat_offset);
                    push(vm, elem_ptr);
                }

                if (VALUE_TYPE(operand) == TYPE_POINTER) {
                    /* An element of a variant array field: its pointer
                     * brings the field up to date too. */
                    vmPointerInheritOverlay(vm, &operand);
                    freeValue(&operand);
                }
                if (using_wrapper) {
                    vmFreeArrayIndexWrapper(&temp_wrapper);
                }
                // shared_snapshot's retain was transferred into the pointer
                // above (using_snapshot case) -- do not also free it here.

                break;
            }
            case LOAD_ELEMENT_VALUE: {
                uint8_t dimension_count = READ_BYTE();
                if (vmLoadElementValueOp(vm, dimension_count) != INTERPRET_OK) return INTERPRET_RUNTIME_ERROR;
                VM_NEXT_OPT();
                break;
            }
            case LOAD_ELEMENT_VALUE_CONST: {
                uint32_t flat_offset = READ_UINT32(vm);

                Value operand = pop(vm);

                // See GET_ELEMENT_ADDRESS: such an address is not a Value.
                if (VALUE_TYPE(operand) == TYPE_POINTER && vmPointerTargetIsNotValue(&operand)) {
                    runtimeError(vm, "VM Error: Cannot index through a character, byte or opaque address.");
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (VALUE_TYPE(operand) == TYPE_POINTER) {
                    Value* base_val = vmPointerToRawByte(&operand) ? NULL : (Value*)AS_POINTER(operand);
                    if (base_val && isPascalStringType(VALUE_TYPE(*base_val))) {
                        const char* str = AS_STRING(*base_val) ? AS_STRING(*base_val) : "";
                        size_t len = strlen(str);
                        char past_ch = 0;

                        if ((size_t)flat_offset >= len &&
                            vmShortStringByteAt(base_val, (long long)flat_offset + 1, &past_ch, vmTakeStrictStringIndex(vm))) {
                            push(vm, makeChar((unsigned char)past_ch));
                            freeValue(&operand);
                            break;
                        }
                        vm->pas_strict_string_index = false;
                        if ((size_t)flat_offset >= len) {
                            if (vmPascalRaiseRuntime(vm, "ERangeError", "Range check error", false)) {
                                freeValue(&operand);
                                vmPascalTakeUnwound(vm);
                                break;
                            }
                            unsigned long long display_index = vmDisplayIndexFromOffset(flat_offset);
                            runtimeError(vm,
                                         "Runtime Error: String index (%llu) out of bounds for string of length %zu.",
                                         display_index, len);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }

                        push(vm, makeChar(str[flat_offset]));
                        freeValue(&operand);
                        break;
                    }
                }

                Value* array_val_ptr = NULL;
                Value shared_snapshot = makeNil();
                // Initialised lazily, only on the pointer-to-array-type path
                // that actually uses it: an eager init callocs an ArrayObj on
                // every element access and only that path ever frees it.
                Value temp_wrapper;
                memset(&temp_wrapper, 0, sizeof(temp_wrapper));
                bool using_wrapper = false;
                bool using_snapshot = false;

                if (VALUE_TYPE(operand) == TYPE_POINTER) {
                    Value* candidate = (Value*)AS_POINTER(operand);
                    /* A byte view (p := @Bytes[k] for a pointer to an array
                     * of bytes) points at a raw byte, not at a Value. */
                    bool raw_target = vmPointerToRawByte(&operand);
                    if (!candidate || (!raw_target && vmValueIsDisposed(candidate))) {
                        runtimeError(vm, candidate ? "VM Error: Array access through a dangling pointer (its target was disposed)."
                                                   : "VM Error: Array access through a nil pointer.");
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (!raw_target && VALUE_TYPE(*candidate) == TYPE_ARRAY) {
                        // Checking ARRAY_IS_DYNAMIC(*candidate) here first,
                        // before any lock, would itself race a concurrent
                        // SetLength publish (dynamic_array_fresh_publish_race
                        // follow-up, pscal-core builtin.c's
                        // resizeDynamicArrayValue) -- it dereferences
                        // candidate's live bits pointer the same way the
                        // element read below does. copyDynamicArraySnapshotValue()
                        // takes the whole-struct copy, the is_dynamic check,
                        // and the conditional retain all under one critical
                        // section, so call it unconditionally and only
                        // branch on dynamic-vs-static from the now-safe
                        // local copy.
                        shared_snapshot = copyDynamicArraySnapshotValue(candidate);
                        if (ARRAY_IS_DYNAMIC(shared_snapshot)) {
                            array_val_ptr = &shared_snapshot;
                            using_snapshot = true;
                        } else {
                            array_val_ptr = candidate;
                        }
                    } else if (PTR_BASE_TYPE_NODE(operand) && PTR_BASE_TYPE_NODE(operand)->type == AST_ARRAY_TYPE) {
                        vmInitArrayIndexWrapper(&temp_wrapper);
                        AST* arrayType = PTR_BASE_TYPE_NODE(operand);
                        int dims = arrayType->child_count;
                        {
                            // SET_VALUE_TYPE resets .bits to a nil-pointer
                            // placeholder (VM 2.0 Phase 4i checkpoint 3b), but
                            // temp_wrapper already has a real ArrayObj* from
                            // vmInitArrayIndexWrapper's pscalArrayEnsureObj
                            // call just above -- capture it first and re-tag with
                            // the wrapper that's actually there, same
                            // "re-tag after retype" fix checkpoint 2 needed
                            // for TYPE_THREAD.
                            ArrayObj *reset_a = PSCAL_VALUE_PTR(temp_wrapper, ArrayObj);
                            SET_VALUE_TYPE(&temp_wrapper, TYPE_ARRAY);
                            pscalValueSetHeapPtrBits(&temp_wrapper, reset_a);
                        }
                        ARRAY_DIMENSIONS(temp_wrapper) = dims;
                        ARRAY_ELEMENT_TYPE(temp_wrapper) = vmResolveArrayElementType(arrayType);
                        ARRAY_IS_PACKED(temp_wrapper) = isPackedByteElementType(ARRAY_ELEMENT_TYPE(temp_wrapper));
                        if (ARRAY_IS_PACKED(temp_wrapper)) {
                            AS_ARRAY_RAW(temp_wrapper) = (uint8_t*)AS_POINTER(operand);
                        } else {
                            AS_ARRAY(temp_wrapper) = (Value*)AS_POINTER(operand);
                        }
                        ARRAY_LOWER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                        ARRAY_UPPER_BOUNDS(temp_wrapper) = malloc(sizeof(int) * dims);
                        if (!ARRAY_LOWER_BOUNDS(temp_wrapper) || !ARRAY_UPPER_BOUNDS(temp_wrapper)) {
                            runtimeError(vm, "VM Error: Malloc failed for temporary array wrapper bounds.");
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        for (int i = 0; i < dims; i++) {
                            int lb = 0, ub = -1;
                            AST* sub = arrayType->children[i];
                            if (sub && !vmResolveArraySubrangeBounds(vm, sub, &lb, &ub)) {
                                vmFreeArrayIndexWrapper(&temp_wrapper);
                                freeValue(&operand);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            ARRAY_LOWER_BOUNDS(temp_wrapper)[i] = lb;
                            ARRAY_UPPER_BOUNDS(temp_wrapper)[i] = ub;
                        }
                        if (!vmPointerArrayViewFits(vm, &operand, &temp_wrapper)) {
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                            freeValue(&operand);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        array_val_ptr = &temp_wrapper;
                        using_wrapper = true;
                    } else {
                        runtimeError(vm, "VM Error: Pointer does not point to an array for element access.");
                        freeValue(&operand);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (VALUE_TYPE(operand) == TYPE_ARRAY) {
                    array_val_ptr = &operand;
                } else if (frontendIsAether() &&
                           (isPascalStringType(VALUE_TYPE(operand)) || isPascalCharType(VALUE_TYPE(operand)))) {
                    bool pushed = vmPushTextCharacter(vm, &operand, (long long)(int32_t)flat_offset);
                    freeValue(&operand);
                    if (!pushed) return INTERPRET_RUNTIME_ERROR;
                    break;
                } else {
                    if (frontendIsAether()) runtimeError(vm, "[AETH-RUNTIME-INDEX-NOT-ARRAY] cannot index this value: it is not an array. hint: indexing a 1-D array two-dimensionally (dp[i][j]) does this -- a `let dp: Int[]` is flat, so use a single index dp[i * width + j], or build an array of arrays.");
                    else runtimeError(vm, "Cannot index this value: it is not an array.");
                    freeValue(&operand);
                    return INTERPRET_RUNTIME_ERROR;
                }

                int total_size = calculateArrayTotalSize(array_val_ptr);
                if (flat_offset >= (uint32_t)total_size) {
                    vmReportArrayElementOutOfBounds(vm);
                    freeValue(&operand);
                    if (using_wrapper) {
                        vmFreeArrayIndexWrapper(&temp_wrapper);
                    }
                    if (using_snapshot) {
                        freeValue(&shared_snapshot);
                    }
                    if (vmPascalTakeUnwound(vm)) break;
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (ARRAY_IS_PACKED(*array_val_ptr)) {
                    if (!AS_ARRAY_RAW(*array_val_ptr)) {
                        runtimeError(vm, "VM Error: Packed array storage missing.");
                        freeValue(&operand);
                        if (using_wrapper) {
                            vmFreeArrayIndexWrapper(&temp_wrapper);
                        }
                        if (using_snapshot) {
                            freeValue(&shared_snapshot);
                        }
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    push(vm, makeByte(AS_ARRAY_RAW(*array_val_ptr)[flat_offset]));
                } else {
                    push(vm, copyValueForStack(&AS_ARRAY(*array_val_ptr)[flat_offset]));
                }

                freeValue(&operand);
                if (using_wrapper) {
                    vmFreeArrayIndexWrapper(&temp_wrapper);
                }
                if (using_snapshot) {
                    freeValue(&shared_snapshot);
                }

                break;
            }
            case SET_INDIRECT: {
                Value value_to_set = pop(vm);
                Value pointer_to_lvalue = pop(vm);
                vmPointerClaimOverlay(&pointer_to_lvalue);
                if (vmPasExceptionPending(vm)) {
                    freeValue(&value_to_set);
                    freeValue(&pointer_to_lvalue);
                    break;
                }
                if (VALUE_TYPE(pointer_to_lvalue) != TYPE_POINTER) {
                    runtimeError(vm, "VM Error: SET_INDIRECT requires an address on the stack.");
                    freeValue(&value_to_set);
                    freeValue(&pointer_to_lvalue);
                    return INTERPRET_RUNTIME_ERROR;
                }
                AST* store_view_type = vmPointerArrayViewType(&pointer_to_lvalue);
                if (store_view_type) {
                    bool stored = vmStorePointerArrayView(vm, &pointer_to_lvalue, store_view_type, &value_to_set);
                    freeValue(&value_to_set);
                    freeValue(&pointer_to_lvalue);
                    if (!stored) return INTERPRET_RUNTIME_ERROR;
                    VM_NEXT_OPT();
                    break;
                }
                VarType store_bytes_type = vmPointerViewType(&pointer_to_lvalue);
                if (store_bytes_type != TYPE_UNKNOWN && !vmViewIsNatural(&pointer_to_lvalue, store_bytes_type)) {
                    bool stored = vmStorePointerView(vm, &pointer_to_lvalue, store_bytes_type, &value_to_set);
                    freeValue(&value_to_set);
                    freeValue(&pointer_to_lvalue);
                    if (!stored) return INTERPRET_RUNTIME_ERROR;
                    VM_NEXT_OPT();
                    break;
                }
                if (vmPointerOutsideArray(&pointer_to_lvalue)) {
                    vmReportPointerOutsideArray(vm, &pointer_to_lvalue, "writing");
                    freeValue(&value_to_set);
                    freeValue(&pointer_to_lvalue);
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (PTR_BASE_TYPE_NODE(pointer_to_lvalue) == STRING_CHAR_PTR_SENTINEL ||
                    PTR_BASE_TYPE_NODE(pointer_to_lvalue) == SERIALIZED_CHAR_PTR_SENTINEL) {
                    PointerObj* char_po = PSCAL_VALUE_PTR(pointer_to_lvalue, PointerObj);
                    if (char_po && char_po->retained_string && char_po->string_index_is_codepoint) {
                        // A UnicodeString character: re-encoded and spliced
                        // in, since its UTF-8 length can change.
                        bool stored = vmStoreUnicodeChar(vm, char_po, &value_to_set);
                        freeValue(&value_to_set);
                        freeValue(&pointer_to_lvalue);
                        if (!stored) {
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        break;
                    }
                    char* char_target_addr = vmStringCharTarget(vm, &pointer_to_lvalue,
                                                                "VM Error: Attempting to assign to a NULL character address.");
                    if (char_target_addr == NULL) {
                        freeValue(&value_to_set);
                        freeValue(&pointer_to_lvalue);
                        return INTERPRET_RUNTIME_ERROR;
                    }

                    if (VALUE_TYPE(value_to_set) == TYPE_CHAR) {
                        /* s[i] := #0 would end a PSCAL string there (a PChar
                         * walking a buffer may still write its #0). */
                        if (AS_CHAR(value_to_set) == 0 && frontendIsPascal() &&
                            char_po && char_po->retained_string) {
                            runtimeError(vm, "Runtime Error: a string cannot hold #0 in PSCAL (the text would end there); use an array of Char or a byte array for data with zero bytes.");
                            freeValue(&value_to_set);
                            freeValue(&pointer_to_lvalue);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        *char_target_addr = AS_CHAR(value_to_set);
                    } else if (VALUE_TYPE(value_to_set) == TYPE_WIDECHAR ||
                               isIntegerFamilyType(VALUE_TYPE(value_to_set))) {
                        /* An integer is a character code: CLike's 'x' is an
                         * int, as in C, so `s[i] = '-'` stores one.
                         * Rea's `str` type (and other Unicode-aware string
                         * contexts) is TYPE_UNICODE_STRING, so indexing any
                         * such string legitimately yields a WIDECHAR codepoint
                         * even when every character in it happens to be ASCII.
                         * Narrow it into the single raw byte here, the same
                         * way a single-char TYPE_STRING is narrowed above;
                         * only reject codepoints that can't fit in one byte. */
                        long long codepoint = VALUE_TYPE(value_to_set) == TYPE_WIDECHAR
                                                  ? AS_CHAR(value_to_set)
                                                  : AS_INTEGER(value_to_set);
                        if (codepoint < 0 || codepoint > PASCAL_CHAR_MAX) {
                            runtimeError(vm, "VM Error: Cannot assign multi-byte character (codepoint %lld) to a single-byte character location.", codepoint);
                            freeValue(&value_to_set);
                            freeValue(&pointer_to_lvalue);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        *char_target_addr = (char)codepoint;
                    } else if (VALUE_TYPE(value_to_set) == TYPE_STRING) {
                        if (AS_STRING(value_to_set) && strlen(AS_STRING(value_to_set)) == 1) {
                            *char_target_addr = AS_STRING(value_to_set)[0];
                        } else {
                            runtimeError(vm, "VM Error: Cannot assign multi-character or empty string to a single character location.");
                            freeValue(&value_to_set);
                            freeValue(&pointer_to_lvalue);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                    } else {
                        runtimeError(vm, "VM Error: Type mismatch for character assignment. Expected CHAR or single-char STRING, got %s.", varTypeToString(VALUE_TYPE(value_to_set)));
                        freeValue(&value_to_set);
                        freeValue(&pointer_to_lvalue);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (PTR_BASE_TYPE_NODE(pointer_to_lvalue) == BYTE_ARRAY_PTR_SENTINEL) {
                    if (!vmStoreByteThroughAddress(vm, (uint8_t*)AS_POINTER(pointer_to_lvalue), &value_to_set)) {
                        freeValue(&value_to_set);
                        freeValue(&pointer_to_lvalue);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (PTR_BASE_TYPE_NODE(pointer_to_lvalue) == STRING_LENGTH_SENTINEL) {
                    size_t past_index = PSCAL_VALUE_PTR(pointer_to_lvalue, PointerObj)->string_index;
                    if (!frontendIsZeroBasedStrings() &&
                        !(past_index
                              ? vmStoreShortStringPastLength(vm, (Value*)AS_POINTER(pointer_to_lvalue), past_index, &value_to_set)
                              : vmSetPascalStringLength(vm, (Value*)AS_POINTER(pointer_to_lvalue), &value_to_set))) {
                        freeValue(&value_to_set);
                        freeValue(&pointer_to_lvalue);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (PTR_BASE_TYPE_NODE(pointer_to_lvalue) == SHELL_FUNCTION_PTR_SENTINEL ||
                           PTR_BASE_TYPE_NODE(pointer_to_lvalue) == OPAQUE_POINTER_SENTINEL) {
                    runtimeError(vm, "VM Error: Cannot assign through opaque/function pointer constants.");
                    freeValue(&value_to_set);
                    freeValue(&pointer_to_lvalue);
                    return INTERPRET_RUNTIME_ERROR;
                } else {
                    if (!vmStoreThroughAddress(vm, (Value*)AS_POINTER(pointer_to_lvalue),
                                               PTR_BASE_TYPE_NODE(pointer_to_lvalue), &value_to_set)) {
                        freeValue(&value_to_set);
                        freeValue(&pointer_to_lvalue);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                }

                /*
                 * In Pascal, assignments are statements and do not yield a
                 * value.  The previous implementation pushed a copy of the
                 * assigned value onto the stack, mirroring C-like semantics.
                 * This resulted in stray values accumulating on the VM stack
                 * for every indirect assignment (e.g. array or record field
                 * writes).  Large programs such as the SDL multi bouncing balls
                 * demo perform many such assignments each frame, eventually
                 * exhausting the stack and triggering a runtime stack overflow.
                 *
                 * To restore correct Pascal semantics and prevent the leak,
                 * simply discard the temporary value after storing it.
                 */
                freeValue(&value_to_set);
                freeValue(&pointer_to_lvalue);
                VM_NEXT_OPT();
                break;
            }
            case IN: {
                Value set_value = pop(vm);
                Value item_val = pop(vm);

                if (VALUE_TYPE(set_value) != TYPE_SET) {
                    runtimeError(vm, "Right operand of IN must be a set.");
                    freeValue(&item_val);
                    freeValue(&set_value);
                    return INTERPRET_RUNTIME_ERROR;
                }

                bool result = vmSetContains(&set_value, &item_val);

                freeValue(&item_val);
                freeValue(&set_value);

                push(vm, makeBoolean(result));
                break;
            }

            case MAKE_SET_SINGLETON: {
                Value item_val = pop(vm);
                long long ordinal = 0;
                if (!tryValueToOrdinal(&item_val, &ordinal)) {
                    runtimeError(vm, "Set constructor element must be an ordinal value.");
                    freeValue(&item_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value set_value;
                if (!vmBuildSetFromOrdinal(&set_value, ordinal)) {
                    runtimeError(vm, "VM Error: Failed to allocate set singleton.");
                    freeValue(&set_value);
                    freeValue(&item_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                freeValue(&item_val);
                push(vm, set_value);
                break;
            }

            case MAKE_SET_RANGE: {
                Value end_val = pop(vm);
                Value start_val = pop(vm);
                long long start_ord = 0;
                long long end_ord = 0;
                if (!tryValueToOrdinal(&start_val, &start_ord) ||
                    !tryValueToOrdinal(&end_val, &end_ord)) {
                    runtimeError(vm, "Set constructor range bounds must be ordinal values.");
                    freeValue(&start_val);
                    freeValue(&end_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value set_value;
                VmSetRangeStatus range_status = vmBuildSetFromRange(&set_value, start_ord, end_ord);
                if (range_status != VM_SET_RANGE_OK) {
                    if (range_status == VM_SET_RANGE_TOO_LARGE) {
                        runtimeError(vm, "Runtime Error: Set range [%lld..%lld] is too large (at most %u elements).",
                                     start_ord, end_ord, (unsigned)VM_SET_RANGE_MAX_ELEMENTS);
                    } else {
                        runtimeError(vm, "VM Error: Failed to allocate set range.");
                    }
                    freeValue(&start_val);
                    freeValue(&end_val);
                    return INTERPRET_RUNTIME_ERROR;
                }
                freeValue(&start_val);
                freeValue(&end_val);
                push(vm, set_value);
                break;
            }

            case GET_INDIRECT: {
                Value pointer_val = pop(vm);
                vmPointerClaimOverlay(&pointer_val);
                if (VALUE_TYPE(pointer_val) != TYPE_POINTER) {
                    runtimeError(vm, "VM Error: GET_INDIRECT requires an address on the stack.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                AST* load_view_type = vmPointerArrayViewType(&pointer_val);
                if (load_view_type) {
                    Value view;
                    bool loaded = vmLoadPointerArrayView(vm, &pointer_val, load_view_type, &view);
                    freeValue(&pointer_val);
                    if (!loaded) return INTERPRET_RUNTIME_ERROR;
                    push(vm, view);
                    break;
                }
                VarType load_bytes_type = vmPointerViewType(&pointer_val);
                if (load_bytes_type != TYPE_UNKNOWN && !vmViewIsNatural(&pointer_val, load_bytes_type)) {
                    Value viewed;
                    bool loaded = vmLoadPointerView(vm, &pointer_val, load_bytes_type, &viewed);
                    freeValue(&pointer_val);
                    if (!loaded) return INTERPRET_RUNTIME_ERROR;
                    push(vm, viewed);
                    break;
                }

                if (PTR_BASE_TYPE_NODE(pointer_val) == STRING_CHAR_PTR_SENTINEL ||
                    PTR_BASE_TYPE_NODE(pointer_val) == SERIALIZED_CHAR_PTR_SENTINEL) {
                    // Special case: pointer into a string's character buffer.
                    PointerObj* char_po = PSCAL_VALUE_PTR(pointer_val, PointerObj);
                    if (char_po && char_po->retained_string && char_po->string_index_is_codepoint) {
                        Value ch;
                        if (!vmLoadUnicodeChar(vm, char_po, &ch)) {
                            freeValue(&pointer_val);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        push(vm, ch);
                    } else {
                        char* char_target_addr = vmStringCharTargetFor(vm, &pointer_val,
                                                                    "VM Error: Attempting to dereference a NULL character address.", true);
                        if (char_target_addr == NULL) {
                            freeValue(&pointer_val);
                            return INTERPRET_RUNTIME_ERROR;
                        }
                        push(vm, makeChar(*char_target_addr));
                    }
                } else if (vmPointerOutsideArray(&pointer_val)) {
                    vmReportPointerOutsideArray(vm, &pointer_val, "reading");
                    freeValue(&pointer_val);
                    return INTERPRET_RUNTIME_ERROR;
                } else if (PTR_BASE_TYPE_NODE(pointer_val) == BYTE_ARRAY_PTR_SENTINEL) {
                    uint8_t* byte_target_addr = (uint8_t*)AS_POINTER(pointer_val);
                    if (byte_target_addr == NULL) {
                        runtimeError(vm, "VM Error: Attempting to dereference a NULL byte address.");
                        freeValue(&pointer_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    push(vm, makeByte(*byte_target_addr));
                } else if (PTR_BASE_TYPE_NODE(pointer_val) == STRING_LENGTH_SENTINEL && !frontendIsZeroBasedStrings()) {
                    // Special case: request for string length via element 0.
                    Value* str_val = (Value*)AS_POINTER(pointer_val);
                    size_t past_index = PSCAL_VALUE_PTR(pointer_val, PointerObj)->string_index;
                    char past_ch = 0;
                    if (past_index && str_val) {
                        /* A ShortString position past the length: its buffer's
                         * byte, or the character now there if the string grew. */
                        const char* cur = AS_STRING(*str_val) ? AS_STRING(*str_val) : "";
                        if (past_index <= strlen(cur)) push(vm, makeChar((unsigned char)cur[past_index - 1]));
                        else {
                            vmShortStringByteAt(str_val, (long long)past_index, &past_ch, false);
                            push(vm, makeChar((unsigned char)past_ch));
                        }
                    } else {
                    size_t len = 0;
                    if (str_val && AS_STRING(*str_val)) {
                        size_t byte_len = strlen(AS_STRING(*str_val));
                        len = (VALUE_TYPE(*str_val) == TYPE_UNICODE_STRING)
                            ? utf8CodepointCount(AS_STRING(*str_val), byte_len)
                            : byte_len;
                    }
                    push(vm, frontendIsPascal() ? makeChar((int)(len & 0xFF)) : makeInt((long long)len));
                    }
                } else if (PTR_BASE_TYPE_NODE(pointer_val) == SHELL_FUNCTION_PTR_SENTINEL ||
                           PTR_BASE_TYPE_NODE(pointer_val) == OPAQUE_POINTER_SENTINEL) {
                    runtimeError(vm, "VM Error: Cannot dereference opaque/function pointer constants.");
                    freeValue(&pointer_val);
                    return INTERPRET_RUNTIME_ERROR;
                } else {
                    Value* target_lvalue_ptr = (Value*)AS_POINTER(pointer_val);
                    if (target_lvalue_ptr == NULL) {
                        runtimeError(vm, "VM Error: GET_INDIRECT on a nil pointer.");
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    if (vmValueIsDisposed(target_lvalue_ptr)) {
                        runtimeError(vm, "VM Error: Dereference of a dangling pointer (%s).", vmBadAddressReason(target_lvalue_ptr));
                        freeValue(&pointer_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    push(vm, copyValueForStack(target_lvalue_ptr));
                }
                freeValue(&pointer_val);
                VM_NEXT_OPT();
                break;
            }

            case GET_CHAR_FROM_STRING: {
                 Value index_val = pop(vm);
                 Value base_val = pop(vm); // Can be string or char

                 if (!isIntlikeType(VALUE_TYPE(index_val))) {
                     runtimeError(vm, "VM Error: String/Char index must be an integer.");
                     freeValue(&index_val); freeValue(&base_val);
                     return INTERPRET_RUNTIME_ERROR;
                 }

                 long long pscal_index = VAL_INT(index_val);

                 if (VALUE_TYPE(base_val) == TYPE_UNICODE_STRING) {
                     const char* str = AS_STRING(base_val) ? AS_STRING(base_val) : "";
                     size_t len = strlen(str);
                     /* All ASCII: character i is byte i, with nothing to count or decode. */
                     bool ascii = utf8IsAscii(str, len);
                     size_t cp_count = ascii ? len : utf8CodepointCount(str, len);
                     long long expected_index = frontendIsZeroBasedStrings() ? 0 : 1;
                     if (pscal_index < expected_index ||
                         (size_t)(pscal_index - expected_index) >= cp_count) {
                         runtimeError(vm, "Runtime Error: String index %lld out of bounds for UnicodeString length %zu.",
                                      pscal_index, cp_count);
                         freeValue(&index_val); freeValue(&base_val);
                         return INTERPRET_RUNTIME_ERROR;
                     }
                     size_t cp_index = (size_t)(pscal_index - expected_index);
                     if (ascii) {
                         push(vm, makeWideChar((int)(unsigned char)str[cp_index]));
                         freeValue(&index_val);
                         freeValue(&base_val);
                         break;
                     }
                     size_t byte_offset = utf8ByteOffsetForCodepointIndex(str, len, cp_index);
                     uint32_t codepoint = 0;
                     size_t advance = 0;
                     if (!decodeUtf8Codepoint(str + byte_offset, len - byte_offset, &codepoint, &advance)) {
                         runtimeError(vm, "VM Error: Failed to decode UnicodeString character.");
                         freeValue(&index_val); freeValue(&base_val);
                         return INTERPRET_RUNTIME_ERROR;
                     }
                     push(vm, makeWideChar((int)codepoint));
                 } else {
                     char result_char;
                     if (VALUE_TYPE(base_val) == TYPE_STRING) {
                     const char* str = AS_STRING(base_val) ? AS_STRING(base_val) : "";
                     size_t len = vmStringLenForIndex(vm, str, pscal_index);
                     size_t char_offset = 0;
                     bool wants_length = false;
                     char past_ch = 0;
                     bool strict = vmTakeStrictStringIndex(vm);
                     if (pscal_index > 0 && (size_t)pscal_index > len && vmShortStringByteAt(&base_val, pscal_index, &past_ch, strict)) {
                         result_char = past_ch;
                     } else {
                     if (!vmResolveStringIndex(vm, pscal_index, len, &char_offset, frontendIsPascal() && !strict, &wants_length)) {
                         freeValue(&index_val); freeValue(&base_val);
                         if (vmPascalTakeUnwound(vm)) break;
                         return INTERPRET_RUNTIME_ERROR;
                     }
                     /* Pascal's s[0] is the length byte, a Char. */
                     result_char = wants_length ? (char)(len & 0xFF) : str[char_offset];
                     }
                     } else if (VALUE_TYPE(base_val) == TYPE_CHAR) {
                    long long expected_index = frontendIsZeroBasedStrings() ? 0 : 1;
                    if (pscal_index != expected_index) {
                        runtimeError(vm,
                                     "Runtime Error: Index for a CHAR type must be %lld, got %lld.",
                                     expected_index,
                                     pscal_index);
                        freeValue(&index_val);
                        freeValue(&base_val);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    result_char = AS_CHAR(base_val);
                     } else if (VALUE_TYPE(base_val) == TYPE_WIDECHAR) {
                         long long expected_index = frontendIsZeroBasedStrings() ? 0 : 1;
                         if (pscal_index != expected_index) {
                             runtimeError(vm,
                                          "Runtime Error: Index for a WIDECHAR type must be %lld, got %lld.",
                                          expected_index,
                                          pscal_index);
                             freeValue(&index_val);
                             freeValue(&base_val);
                             return INTERPRET_RUNTIME_ERROR;
                         }
                         push(vm, makeWideChar(AS_CHAR(base_val)));
                         freeValue(&index_val);
                         freeValue(&base_val);
                         break;
                     } else {
                     runtimeError(vm, "VM Error: Base for character index is not a string or char. Got %s", varTypeToString(VALUE_TYPE(base_val)));
                     freeValue(&index_val); freeValue(&base_val);
                     return INTERPRET_RUNTIME_ERROR;
                     }

                     push(vm, makeChar(result_char));
                 }

                 freeValue(&index_val);
                 freeValue(&base_val);
                 break;
             }
            // DEFINE_GLOBAL/DEFINE_GLOBAL16 (0x20/0x21) are retired as of VM
            // 2.0 Phase 2b -- superseded by DEFINE_GLOBAL_SLOT below. No case
            // for them here means an adversarial chunk containing one falls
            // through to default: and gets a clean "unknown opcode" error,
            // same as the Phase 2a GET/SET_GLOBAL[16]_CACHED retirement.
            case DEFINE_GLOBAL_SLOT: {
                // vm->ip is one byte past the opcode here, so this is the
                // offset of the instruction itself -- its identity, used to
                // tell a loop body's re-run apart from a second declaration.
                int define_pc = (int)(vm->ip - vm->chunk->code) - 1;
                uint16_t slot = READ_SHORT(vm);
                if (!vmRunLock(vm)) return vmStopHere(vm);
                InterpretResult r = handleDefineGlobalSlot(vm, slot, define_pc);
                vmRunUnlock(vm);
                if (r != INTERPRET_OK) return r;
                break;
            }
            // GET_GLOBAL/SET_GLOBAL/GET_GLOBAL16/SET_GLOBAL16 (0x22/0x23/
            // 0x25/0x26) are retired as of VM 2.0 Phase 2b -- superseded by
            // GET_GSLOT/SET_GSLOT below. No per-call-site cache, no
            // "populated?" branch: `chunk->global_slots[slot]` is resolved
            // once, either by the link step (const globals, at load time)
            // or by DEFINE_GLOBAL_SLOT (mutable globals, the first and only
            // time it executes for that slot), and every GET_GSLOT/SET_GSLOT
            // after that is a direct array index.
            case GET_GSLOT: {
                uint16_t slot = READ_SHORT(vm);
                if (slot >= (uint16_t)vm->chunk->global_slot_count) {
                    runtimeError(vm, "VM Error: Global slot %u out of bounds for GET_GSLOT.", (unsigned)slot);
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (vm->chunk->global_myself_slot >= 0 && (int)slot == vm->chunk->global_myself_slot) {
                    push(vm, vmLoadThreadMyselfCopy(vm));
                    break;
                }
                {
                    Value* exc_cell = vmPasExcCell(vm, (int)slot);
                    if (exc_cell) {
                        push(vm, copyValueForStack(exc_cell));
                        break;
                    }
                }

                Symbol* sym = vm->chunk->global_slots[slot].symbol;
                if (!sym || !sym->value) {
                    const char* name = vm->chunk->global_slot_names ? vm->chunk->global_slot_names[slot] : "?";
                    runtimeError(vm, "Runtime Error: Undefined global variable '%s'.", pscalPlainName(name));
                    return INTERPRET_RUNTIME_ERROR;
                }

                push(vm, vm->opt_disabled ? copyValueForStack(sym->value) : vmCopyCellForStack(sym->value));
                VM_NEXT_OPT();
                break;
            }
            case SET_GSLOT: {
                uint16_t slot = READ_SHORT(vm);
                if (slot >= (uint16_t)vm->chunk->global_slot_count) {
                    runtimeError(vm, "VM Error: Global slot %u out of bounds for SET_GSLOT.", (unsigned)slot);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // VM 2.0 Phase 2b: const-ness is a bitmap check here, not a
                // separate table (vmConstGlobalSymbols is still populated
                // for slot-resolution purposes -- see bytecode_link.c -- but
                // is no longer what enforces immutability). Checked ahead of
                // the exception-unwind skip below since a write to a const
                // slot is a structural violation that should always surface
                // as an error, not be silently absorbed the way an ordinary
                // assignment is during unwind.
                if (vm->chunk->global_slot_is_const && vm->chunk->global_slot_is_const[slot]) {
                    Value skipped_value = pop(vm);
                    freeValue(&skipped_value);
                    const char* name = vm->chunk->global_slot_names ? vm->chunk->global_slot_names[slot] : "?";
                    runtimeError(vm, "Runtime Error: Cannot assign to const global '%s'.", pscalPlainName(name));
                    return INTERPRET_RUNTIME_ERROR;
                }

                bool is_myself = (vm->chunk->global_myself_slot >= 0 && (int)slot == vm->chunk->global_myself_slot);
                Value* exc_cell = vmPasExcCell(vm, (int)slot);
                bool is_pas_exc_global = exc_cell != NULL;

                if (vmPasExceptionPending(vm) && !is_pas_exc_global && !is_myself) {
                    Value skipped_value = pop(vm);
                    freeValue(&skipped_value);
                    break;
                }
                if (is_myself) {
                    Value value_from_stack = pop(vm);
                    vmStoreThreadMyself(vm, value_from_stack);
                    break;
                }
                if (exc_cell) {
                    Value value_from_stack = pop(vm);
                    Value owned = makeCopyOfValue(&value_from_stack);
                    freeValue(&value_from_stack);
                    freeValue(exc_cell);
                    *exc_cell = owned;
                    break;
                }

                if (!vmRunLock(vm)) return vmStopHere(vm);
                Symbol* sym = vm->chunk->global_slots[slot].symbol;
                if (!sym) {
                    vmRunUnlock(vm);
                    const char* name = vm->chunk->global_slot_names ? vm->chunk->global_slot_names[slot] : "?";
                    runtimeError(vm, "Runtime Error: Global variable '%s' not defined for assignment.", pscalPlainName(name));
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (!sym->value) {
                    sym->value = (Value*)malloc(sizeof(Value));
                    if (!sym->value) {
                        vmRunUnlock(vm);
                        runtimeError(vm, "VM Error: Malloc failed for symbol value in SET_GSLOT.");
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    *(sym->value) = makeValueForType(sym->type, sym->type_def, sym);
                }

                Value value_from_stack = pop(vm);
                // (A record or a static array as updateSymbolDirect does it,
                // but parameters may share the variable or a part of it.)
                vmOwnTarget(vm, sym->value, &value_from_stack);
                if ((sym->type == TYPE_RECORD || sym->type == TYPE_ARRAY) && !sym->is_const &&
                    valueAssignAggregateInPlaceFor(vm, sym->value, &value_from_stack)) {
                    freeValue(&value_from_stack);
                } else {
                    updateSymbolDirect(sym, sym->name, value_from_stack);
                }
                vmRunUnlock(vm);
                break;
            }
            case GET_LOCAL: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_GET_LOCAL:
                    slot = wide_slot | READ_BYTE();
                }
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* local = &frame->slots[slot];
                // A pointer local (a VAR record parameter, a ^record) read
                // only to reach a field: GET_LOCAL p; GET_FIELD_ADDRESS f or
                // LOAD_FIELD_VALUE_BY_NAME f. Use the slot as the base instead
                // of copying the pointer, which allocates a pointer object the
                // field opcode frees at once. Same result; anything unusual
                // (an error to report, a missing field) takes the plain path.
                if (VALUE_TYPE(*local) == TYPE_POINTER && !vm->opt_disabled &&
                    !opcode_profile_enabled && vm->trace_head_instructions <= 0 &&
                    vmFuseLocalPointerField(vm, local)) {
                    VM_NEXT_SIMPLE();
                    break;
                }
                push(vm, vm->opt_disabled ? copyValueForStack(local) : vmCopyCellForStack(local));
                VM_NEXT_SIMPLE();
                break;
            }
            case WIDE_LOCAL: {
                wide_slot = (unsigned)READ_BYTE() << 8;
                switch (READ_BYTE()) {
                    case GET_LOCAL: goto wide_GET_LOCAL;
                    case SET_LOCAL: goto wide_SET_LOCAL;
                    case GET_LOCAL_ADDRESS: goto wide_GET_LOCAL_ADDRESS;
                    case RESET_LOCAL: goto wide_RESET_LOCAL;
                    case INC_LOCAL: goto wide_INC_LOCAL;
                    case DEC_LOCAL: goto wide_DEC_LOCAL;
                    case INIT_LOCAL_ARRAY: goto wide_INIT_LOCAL_ARRAY;
                    case INIT_LOCAL_FILE: goto wide_INIT_LOCAL_FILE;
                    case INIT_LOCAL_POINTER: goto wide_INIT_LOCAL_POINTER;
                    case INIT_LOCAL_STRING: goto wide_INIT_LOCAL_STRING;
                    default:
                        runtimeError(vm, "VM Error: WIDE_LOCAL before an instruction without a local slot.");
                        return INTERPRET_RUNTIME_ERROR;
                }
            }
            case RESET_LOCAL: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_RESET_LOCAL:
                    slot = wide_slot | READ_BYTE();
                }
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* target_slot = &frame->slots[slot];
                freeValue(target_slot);
                *target_slot = makeNil();
                break;
            }
            case SET_LOCAL: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_SET_LOCAL:
                    slot = wide_slot | READ_BYTE();
                }
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* target_slot = &frame->slots[slot];
                Value value_from_stack = pop(vm);
                if (vmPasExceptionPending(vm)) {
                    freeValue(&value_from_stack);
                    break;
                }
                // The same inline scalar type in and out (a Double into a
                // Double, an Integer into an Integer): the value as it is,
                // which every branch below leaves it for these types.
                {
                    VarType st = VALUE_TYPE(value_from_stack);
                    if (VALUE_TYPE(*target_slot) == st && st != TYPE_VOID && st != TYPE_CURRENCY &&
                        vmTypeIsInlineScalar(st)) {
                        target_slot->bits = value_from_stack.bits;
                        VM_NEXT_SIMPLE();
                        break;
                    }
                    // A local not yet set (nil: a function's result, a
                    // local reset before its first store) taking an inline
                    // scalar: the value as it is, which the copy and cell
                    // replacement below come to. Not while cell locks are
                    // needed, which the replacement takes.
                    if (VALUE_TYPE(*target_slot) == TYPE_NIL && st != TYPE_VOID && st != TYPE_NIL &&
                        st != TYPE_CURRENCY && vmTypeIsInlineScalar(st) && !pscalCellLocksNeeded()) {
                        *target_slot = value_from_stack;
                        VM_NEXT_SIMPLE();
                        break;
                    }
                }

                // --- START CORRECTED LOGIC ---
                if (VALUE_TYPE(*target_slot) == TYPE_POINTER && VALUE_TYPE(value_from_stack) == TYPE_NIL) {
                    // Assigning nil to a pointer variable preserves its base type and type
                    AS_POINTER(*target_slot) = NULL;
                    // type and base_type_node remain unchanged
                } else if (isPascalStringType(VALUE_TYPE(*target_slot)) && STRING_MAX_LENGTH(*target_slot) <= 0) {
                    VarType destType = VALUE_TYPE(*target_slot);
                    char letter[5];
                    const char* source_str = valueText(&value_from_stack, letter);

                    if (!source_str) {
                        runtimeError(vm, "Type mismatch: Cannot assign %s to string.",
                                     varTypeToString(VALUE_TYPE(value_from_stack)));
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }

                    freeValue(target_slot);
                    pscalStringEnsureObj(target_slot); // freeValue left target_slot's StringObj empty
                    AS_STRING(*target_slot) = strdup(source_str);
                    if (!AS_STRING(*target_slot)) {
                        runtimeError(vm, "VM Error: strdup failed for dynamic string assignment.");
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    {
                        // Re-tag after the retype below stomps .bits back to a
                        // nil-pointer placeholder -- reset_s is the real
                        // StringObj pscalStringEnsureObj already allocated.
                        StringObj *reset_s = PSCAL_VALUE_PTR(*target_slot, StringObj);
                        SET_VALUE_TYPE(target_slot, destType);
                        pscalValueSetHeapPtrBits(target_slot, reset_s);
                    }
                    STRING_MAX_LENGTH(*target_slot) = -1;
                } else if (VALUE_TYPE(*target_slot) == TYPE_STRING && STRING_MAX_LENGTH(*target_slot) > 0) {
                    if (!vmStoreFixedString(vm, target_slot, &value_from_stack)) {
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (VALUE_TYPE(*target_slot) == TYPE_CURRENCY && IS_NUMERIC(value_from_stack)) {
                    if (!vmStoreCurrency(vm, target_slot, &value_from_stack)) {
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (isRealType(VALUE_TYPE(*target_slot))) {
                    if (isRealType(VALUE_TYPE(value_from_stack)) || isIntlikeType(VALUE_TYPE(value_from_stack))) {
                        setRealFrom(target_slot, value_from_stack);
                    } else {
                        runtimeError(vm, "Type mismatch: Cannot assign %s to real.", varTypeToString(VALUE_TYPE(value_from_stack)));
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (isPascalCharType(VALUE_TYPE(*target_slot)) && isPascalStringType(VALUE_TYPE(value_from_stack))) {
                    if (!vmStoreLetter(vm, target_slot, &value_from_stack)) {
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (isIntlikeType(VALUE_TYPE(*target_slot))) {
                    if (IS_NUMERIC(value_from_stack)) {
                        if (isRealType(VALUE_TYPE(value_from_stack))) {
                            assignRealToIntChecked(vm, target_slot, AS_REAL(value_from_stack));
                        } else {
                            long long tmp = asI64(value_from_stack);
                            if (VALUE_TYPE(*target_slot) == TYPE_BOOLEAN) tmp = (tmp != 0) ? 1 : 0;
                            SET_INT_VALUE(target_slot, tmp);
                            if (VALUE_TYPE(*target_slot) == TYPE_CHAR || VALUE_TYPE(*target_slot) == TYPE_WIDECHAR) {
                                SET_CHAR_VALUE(target_slot, (int)tmp);
                            }
                        }
                    } else {
                        runtimeError(vm, "Type mismatch: Cannot assign %s to integer.",
                                     varTypeToString(VALUE_TYPE(value_from_stack)));
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (VALUE_TYPE(*target_slot) == TYPE_ARRAY && frontendIsPascal() &&
                           vmStoreTextInCharArray(vm, target_slot, &value_from_stack, false)) {
                    // chars := 'abc' (see SET_INDIRECT)
                } else if (vmOwnTarget(vm, target_slot, &value_from_stack),
                           valueAssignAggregateInPlaceFor(vm, target_slot, &value_from_stack)) {
                    // A whole record or static array, copied into the slot's
                    // own storage so addresses taken into it stay valid (see
                    // SET_INDIRECT).
                } else {
                    // This is the logic for all other types, including dynamic strings,
                    // numbers, records, etc., which requires a deep copy.
                    // VM 2.0 Phase 4i: target_slot can genuinely be
                    // TYPE_POINTER here (unlike SET_INDIRECT's fallback
                    // branch above) -- guard since PTR_BASE_TYPE_NODE now
                    // requires it.
                    AST* preserved_base = (VALUE_TYPE(*target_slot) == TYPE_POINTER)
                                               ? PTR_BASE_TYPE_NODE(*target_slot)
                                               : NULL;
                    Value replacement = makeCopyOfValue(&value_from_stack);
                    replaceValueCell(target_slot, replacement, preserved_base);
                }
                // --- END CORRECTED LOGIC ---
                #ifdef DEBUG
                if (VALUE_TYPE(*target_slot) == TYPE_POINTER) {
                    fprintf(stderr,
                            "[DEBUG set_local] slot %u ptr=%p base=%p (%s) val=%p\n",
                            (unsigned)slot,
                            (void*)target_slot,
                            (void*)PTR_BASE_TYPE_NODE(*target_slot),
                            PTR_BASE_TYPE_NODE(*target_slot) ? astTypeToString(VALUE_TYPE(*PTR_BASE_TYPE_NODE(*target_slot))) : "NULL",
                            AS_POINTER(*target_slot));
                }
                #endif

                // Free the temporary value that was popped from the stack.
                freeValue(&value_from_stack);
                VM_NEXT_SIMPLE();
                break;
            }
            case INC_LOCAL: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_INC_LOCAL:
                    slot = wide_slot | READ_BYTE();
                }
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* target_slot = &frame->slots[slot];
                if (!adjustLocalByDelta(vm, target_slot, 1, "INC_LOCAL")) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                VM_NEXT_OPT();
                break;
            }
            case DEC_LOCAL: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_DEC_LOCAL:
                    slot = wide_slot | READ_BYTE();
                }
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* target_slot = &frame->slots[slot];
                if (!adjustLocalByDelta(vm, target_slot, -1, "DEC_LOCAL")) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                break;
            }
            case GET_UPVALUE: {
                uint8_t slot = READ_BYTE();
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                if (slot >= frame->upvalue_count) {
                    runtimeError(vm, "VM Error: Upvalue index out of range.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, copyValueForStack(frame->upvalues[slot]));
                break;
            }
            case SET_UPVALUE: {
                uint8_t slot = READ_BYTE();
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                if (slot >= frame->upvalue_count) {
                    runtimeError(vm, "VM Error: Upvalue index out of range.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* target_slot = frame->upvalues[slot];
                Value value_from_stack = pop(vm);
                if (vmPasExceptionPending(vm)) {
                    freeValue(&value_from_stack);
                    break;
                }

                if (VALUE_TYPE(*target_slot) == TYPE_POINTER && VALUE_TYPE(value_from_stack) == TYPE_NIL) {
                    // Preserve pointer metadata when assigning NIL.
                    AS_POINTER(*target_slot) = NULL;
                } else if (VALUE_TYPE(*target_slot) == TYPE_STRING && STRING_MAX_LENGTH(*target_slot) > 0) {
                    if (!vmStoreFixedString(vm, target_slot, &value_from_stack)) {
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (VALUE_TYPE(*target_slot) == TYPE_CURRENCY && IS_NUMERIC(value_from_stack)) {
                    if (!vmStoreCurrency(vm, target_slot, &value_from_stack)) {
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (isRealType(VALUE_TYPE(*target_slot))) {
                    if (IS_NUMERIC(value_from_stack)) {
                        setRealFrom(target_slot, value_from_stack);
                    } else {
                        runtimeError(vm, "Type mismatch: Cannot assign %s to real.", varTypeToString(VALUE_TYPE(value_from_stack)));
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (isPascalCharType(VALUE_TYPE(*target_slot)) && isPascalStringType(VALUE_TYPE(value_from_stack))) {
                    if (!vmStoreLetter(vm, target_slot, &value_from_stack)) {
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (isIntlikeType(VALUE_TYPE(*target_slot))) {
                    if (IS_NUMERIC(value_from_stack)) {
                        if (isRealType(VALUE_TYPE(value_from_stack))) {
                            assignRealToIntChecked(vm, target_slot, AS_REAL(value_from_stack));
                        } else {
                            long long tmp = asI64(value_from_stack);
                            if (VALUE_TYPE(*target_slot) == TYPE_BOOLEAN) tmp = (tmp != 0) ? 1 : 0;
                            SET_INT_VALUE(target_slot, tmp);
                            if (VALUE_TYPE(*target_slot) == TYPE_CHAR) SET_CHAR_VALUE(target_slot, (int)tmp);
                        }
                    } else {
                        runtimeError(vm, "Type mismatch: Cannot assign %s to integer.",
                                     varTypeToString(VALUE_TYPE(value_from_stack)));
                        freeValue(&value_from_stack);
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (VALUE_TYPE(*target_slot) == TYPE_ARRAY && frontendIsPascal() &&
                           vmStoreTextInCharArray(vm, target_slot, &value_from_stack, false)) {
                    // chars := 'abc' (see SET_INDIRECT)
                } else if (vmOwnTarget(vm, target_slot, &value_from_stack),
                           valueAssignAggregateInPlaceFor(vm, target_slot, &value_from_stack)) {
                    // See SET_LOCAL: a whole record or static array keeps its
                    // storage.
                } else {
                    // VM 2.0 Phase 4i: target_slot can genuinely be
                    // TYPE_POINTER here (unlike SET_INDIRECT's fallback
                    // branch above) -- guard since PTR_BASE_TYPE_NODE now
                    // requires it.
                    AST* preserved_base = (VALUE_TYPE(*target_slot) == TYPE_POINTER)
                                               ? PTR_BASE_TYPE_NODE(*target_slot)
                                               : NULL;
                    Value replacement = makeCopyOfValue(&value_from_stack);
                    replaceValueCell(target_slot, replacement, preserved_base);
                }
                freeValue(&value_from_stack);
                break;
            }
            case GET_UPVALUE_ADDRESS: {
                uint8_t slot = READ_BYTE();
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                if (slot >= frame->upvalue_count) {
                    runtimeError(vm, "VM Error: Upvalue index out of range.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, makePointer(frame->upvalues[slot], NULL));
                break;
            }
            case INIT_LOCAL_ARRAY: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_INIT_LOCAL_ARRAY:
                    slot = wide_slot | READ_BYTE();
                }
                uint8_t dimension_count = READ_BYTE();
                uint16_t *lower_idx = NULL;
                uint16_t *upper_idx = NULL;
                if (dimension_count > 0) {
                    lower_idx = malloc(sizeof(uint16_t) * dimension_count);
                    upper_idx = malloc(sizeof(uint16_t) * dimension_count);
                    if (!lower_idx || !upper_idx) {
                        runtimeError(vm, "VM Error: Malloc failed for array bound indices.");
                        if (lower_idx) free(lower_idx);
                        if (upper_idx) free(upper_idx);
                        return INTERPRET_RUNTIME_ERROR;
                    }

                    for (int i = 0; i < dimension_count; i++) {
                        lower_idx[i] = READ_SHORT(vm);
                        upper_idx[i] = READ_SHORT(vm);
                    }
                }

                VarType elem_var_type = (VarType)READ_BYTE();
                uint16_t elem_name_idx = READ_SHORT(vm);
                if (elem_name_idx >= vm->chunk->constants_count) {
                    runtimeError(vm, "VM Error: Array element type constant index out of range.");
                    free(lower_idx);
                    free(upper_idx);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value elem_name_val = vm->chunk->constants[elem_name_idx];
                bool elem_bitpacked = false;
                AST* elem_type_def = vmArrayElemType(&elem_name_val, &elem_bitpacked);

                Value array_value;
                if (dimension_count > 0) {
                    int* lower_bounds = malloc(sizeof(int) * dimension_count);
                    int* upper_bounds = malloc(sizeof(int) * dimension_count);
                    if (!lower_bounds || !upper_bounds) {
                        runtimeError(vm, "VM Error: Malloc failed for array bounds construction.");
                        if (lower_bounds) free(lower_bounds);
                        if (upper_bounds) free(upper_bounds);
                        free(lower_idx);
                        free(upper_idx);
                        return INTERPRET_RUNTIME_ERROR;
                    }

                    for (int i = dimension_count - 1; i >= 0; i--) {
                        if (lower_idx[i] == 0xFFFF && upper_idx[i] == 0xFFFF) {
                            Value size_val = pop(vm);
                            if (!isIntlikeType(VALUE_TYPE(size_val))) {
                                runtimeError(vm, "VM Error: Array size expression did not evaluate to an integer.");
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            long long size = asI64(size_val);
                            freeValue(&size_val);
                            if (size < 1 || !vmCheckArrayDimension(vm, 0, size - 1, &lower_bounds[i], &upper_bounds[i])) {
                                if (size < 1) {
                                    runtimeError(vm, "Runtime Error: Array size %lld must be at least 1.", size);
                                }
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                        } else {
                            if (lower_idx[i] >= vm->chunk->constants_count || upper_idx[i] >= vm->chunk->constants_count) {
                                runtimeError(vm, "VM Error: Array bound constant index out of range.");
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            Value lower_val = vm->chunk->constants[lower_idx[i]];
                            Value upper_val = vm->chunk->constants[upper_idx[i]];
                            if (!isIntlikeType(VALUE_TYPE(lower_val)) || !isIntlikeType(VALUE_TYPE(upper_val))) {
                                runtimeError(vm, "VM Error: Invalid constant types for array bounds.");
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            if (!vmCheckArrayDimension(vm, asI64(lower_val), asI64(upper_val),
                                                       &lower_bounds[i], &upper_bounds[i])) {
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                        }
                    }

                    array_value = makeArrayND(dimension_count, lower_bounds, upper_bounds, elem_var_type, elem_type_def);
                    if (elem_bitpacked) PSCAL_VALUE_PTR(array_value, ArrayObj)->is_bitpacked = true;
                    free(lower_bounds);
                    free(upper_bounds);
                } else {
                    array_value = makeEmptyArray(elem_var_type, elem_type_def);
                }

                if (dimension_count > 0 && ARRAY_DIMENSIONS(array_value) == 0) {
                    runtimeError(vm, "VM Error: Failed to allocate array for local slot %u.", slot);
                    freeValue(&array_value);
                    free(lower_idx);
                    free(upper_idx);
                    return INTERPRET_RUNTIME_ERROR;
                }

                free(lower_idx);
                free(upper_idx);

                if (!vmLocalSlotInFrame(vm, slot)) {
                    freeValue(&array_value);
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* target_slot = &frame->slots[slot];
                freeValue(target_slot);
                *target_slot = array_value;
                break;
            }
            case INIT_FIELD_ARRAY16:
            case INIT_FIELD_ARRAY: {
                uint16_t field_index = instruction_val == INIT_FIELD_ARRAY16 ? READ_SHORT(vm) : READ_BYTE();
                uint8_t dimension_count = READ_BYTE();
                uint16_t *lower_idx = NULL;
                uint16_t *upper_idx = NULL;
                if (dimension_count > 0) {
                    lower_idx = malloc(sizeof(uint16_t) * dimension_count);
                    upper_idx = malloc(sizeof(uint16_t) * dimension_count);
                    if (!lower_idx || !upper_idx) {
                        runtimeError(vm, "VM Error: Malloc failed for array bound indices.");
                        if (lower_idx) free(lower_idx);
                        if (upper_idx) free(upper_idx);
                        return INTERPRET_RUNTIME_ERROR;
                    }

                    for (int i = 0; i < dimension_count; i++) {
                        lower_idx[i] = READ_SHORT(vm);
                        upper_idx[i] = READ_SHORT(vm);
                    }
                }

                VarType elem_var_type = (VarType)READ_BYTE();
                uint16_t elem_name_idx = READ_SHORT(vm);
                if (elem_name_idx >= vm->chunk->constants_count) {
                    runtimeError(vm, "VM Error: Array element type constant index out of range for INIT_FIELD_ARRAY.");
                    free(lower_idx);
                    free(upper_idx);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value elem_name_val = vm->chunk->constants[elem_name_idx];
                bool elem_bitpacked = false;
                AST* elem_type_def = vmArrayElemType(&elem_name_val, &elem_bitpacked);

                Value array_value;
                if (dimension_count > 0) {
                    int* lower_bounds = malloc(sizeof(int) * dimension_count);
                    int* upper_bounds = malloc(sizeof(int) * dimension_count);
                    if (!lower_bounds || !upper_bounds) {
                        runtimeError(vm, "VM Error: Malloc failed for array bounds construction.");
                        if (lower_bounds) free(lower_bounds);
                        if (upper_bounds) free(upper_bounds);
                        free(lower_idx);
                        free(upper_idx);
                        return INTERPRET_RUNTIME_ERROR;
                    }

                    for (int i = dimension_count - 1; i >= 0; i--) {
                        if (lower_idx[i] == 0xFFFF && upper_idx[i] == 0xFFFF) {
                            Value size_val = pop(vm);
                            if (!isIntlikeType(VALUE_TYPE(size_val))) {
                                runtimeError(vm, "VM Error: Array size expression did not evaluate to an integer.");
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            long long size = asI64(size_val);
                            freeValue(&size_val);
                            if (size < 1 || !vmCheckArrayDimension(vm, 0, size - 1, &lower_bounds[i], &upper_bounds[i])) {
                                if (size < 1) {
                                    runtimeError(vm, "Runtime Error: Array size %lld must be at least 1.", size);
                                }
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                        } else {
                            if (lower_idx[i] >= vm->chunk->constants_count || upper_idx[i] >= vm->chunk->constants_count) {
                                runtimeError(vm, "VM Error: Array bound constant index out of range.");
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            Value lower_val = vm->chunk->constants[lower_idx[i]];
                            Value upper_val = vm->chunk->constants[upper_idx[i]];
                            if (!isIntlikeType(VALUE_TYPE(lower_val)) || !isIntlikeType(VALUE_TYPE(upper_val))) {
                                runtimeError(vm, "VM Error: Invalid constant types for array bounds.");
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                            if (!vmCheckArrayDimension(vm, asI64(lower_val), asI64(upper_val),
                                                       &lower_bounds[i], &upper_bounds[i])) {
                                free(lower_bounds); free(upper_bounds);
                                free(lower_idx); free(upper_idx);
                                return INTERPRET_RUNTIME_ERROR;
                            }
                        }
                    }

                    array_value = makeArrayND(dimension_count, lower_bounds, upper_bounds, elem_var_type, elem_type_def);
                    if (elem_bitpacked) PSCAL_VALUE_PTR(array_value, ArrayObj)->is_bitpacked = true;
                    free(lower_bounds);
                    free(upper_bounds);
                } else {
                    array_value = makeEmptyArray(elem_var_type, elem_type_def);
                }

                if (dimension_count > 0 && ARRAY_DIMENSIONS(array_value) == 0) {
                    runtimeError(vm, "VM Error: Failed to allocate array for field %u.", field_index);
                    freeValue(&array_value);
                    free(lower_idx);
                    free(upper_idx);
                    return INTERPRET_RUNTIME_ERROR;
                }

                free(lower_idx);
                free(upper_idx);

                if (vm->stackTop == vm->stack) {
                    runtimeError(vm, "VM Error: Stack underflow (INIT_FIELD_ARRAY on empty stack).");
                    freeValue(&array_value);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* base_val_ptr = vm->stackTop - 1;
                bool invalid_type = false;
                Value* record_struct_ptr = resolveRecord(base_val_ptr, &invalid_type);
                if (invalid_type) {
                    runtimeError(vm, "VM Error: Cannot access field on a non-record/non-pointer type.");
                    freeValue(&array_value);
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (record_struct_ptr == NULL || VALUE_TYPE(*record_struct_ptr) != TYPE_RECORD) {
                    runtimeError(vm, "VM Error: Cannot access field on a nil pointer or non-record value.");
                    freeValue(&array_value);
                    return INTERPRET_RUNTIME_ERROR;
                }

                FieldValue* current = findRecordFieldBySlot(record_struct_ptr, field_index);
                if (!current) {
                    runtimeError(vm, "VM Error: Field index out of range for INIT_FIELD_ARRAY.");
                    freeValue(&array_value);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* fieldCell = fieldValueStorage(current);
                freeValue(fieldCell);
                *fieldCell = array_value;
                break;
            }
            case INIT_LOCAL_FILE: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_INIT_LOCAL_FILE:
                    slot = wide_slot | READ_BYTE();
                }
                VarType element_type = (VarType)READ_BYTE();
                uint16_t type_name_index = READ_SHORT(vm);
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                AST* element_type_def = NULL;
                if (type_name_index != 0xFFFF && type_name_index < vm->chunk->constants_count) {
                    Value type_name_val = vm->chunk->constants[type_name_index];
                    if (VALUE_TYPE(type_name_val) == TYPE_STRING && AS_STRING(type_name_val) && AS_STRING(type_name_val)[0] != '\0') {
                        element_type_def = vmLookupType(AS_STRING(type_name_val));
                    }
                }

                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* target_slot = &frame->slots[slot];
                freeValue(target_slot);
                Value file_val = makeValueForType(TYPE_FILE, NULL, NULL);
                if (element_type == TYPE_UNKNOWN) {
                    FILE_ELEMENT_TYPE(file_val) = TYPE_UNKNOWN;   /* an untyped file */
                } else if (element_type != TYPE_VOID) {
                    FILE_ELEMENT_TYPE(file_val) = element_type;
                    FILE_ELEMENT_TYPE_DEF(file_val) = element_type_def;
                    long long bytes = 0;
                    if (vmSizeForVarType(element_type, &bytes) && bytes > 0 && bytes <= INT_MAX) {
                        FILE_RECORD_SIZE(file_val) = (int)bytes;
                        FILE_RECORD_SIZE_EXPLICIT(file_val) = true;
                    }
                }
                *target_slot = file_val;
                break;
            }
            case INIT_LOCAL_POINTER: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_INIT_LOCAL_POINTER:
                    slot = wide_slot | READ_BYTE();
                }
                uint16_t type_name_idx = READ_SHORT(vm);
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                vmInitLocalPointer(vm, slot, type_name_idx);
                break;
            }
            case INIT_LOCAL_STRING: {
                unsigned slot = READ_BYTE();
                if (0) {
                wide_INIT_LOCAL_STRING:
                    slot = wide_slot | READ_BYTE();
                }
                uint8_t length = READ_BYTE();
                if (!vmLocalSlotInFrame(vm, slot)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount - 1];
                Value* target_slot = &frame->slots[slot];
                freeValue(target_slot);
                SET_VALUE_TYPE(target_slot, TYPE_STRING);
                pscalStringEnsureObj(target_slot); // freeValue left target_slot->s_val NULL
                STRING_MAX_LENGTH(*target_slot) = length;
                AS_STRING(*target_slot) = (char*)calloc(length + 1, 1);
                if (!AS_STRING(*target_slot)) {
                    runtimeError(vm, "VM Error: Malloc failed for fixed-length string initialization.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                break;
            }
            case PUSH_TYPE_DEFAULT: {
                VarType type = (VarType)READ_BYTE();
                uint16_t type_name_idx = READ_SHORT(vm);
                // As the verifier requires: the one prototype is shared by
                // every push, which only these types' defaults tolerate.
                if (type != TYPE_RECORD && type != TYPE_INTERFACE && type != TYPE_POINTER && type != TYPE_ARRAY) {
                    runtimeError(vm, "VM Error: PUSH_TYPE_DEFAULT of type %s.", varTypeToString(type));
                    return INTERPRET_RUNTIME_ERROR;
                }
                const Value* prototype = vmTypeDefaultPrototype(vm, type, type_name_idx);
                if (!prototype) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, copyValueForStack(prototype));
                break;
            }
            case JUMP_IF_FALSE: {
                uint32_t offset_val = READ_UINT32(vm);
                Value condition_value = pop(vm);
                bool condition_truth = false;
                bool value_valid = true;

                if (IS_BOOLEAN(condition_value)) {
                    condition_truth = AS_BOOLEAN(condition_value);
                } else if (IS_INTLIKE(condition_value)) {
                    condition_truth = AS_INTEGER(condition_value) != 0;
                } else if (IS_REAL(condition_value)) {
                    condition_truth = AS_REAL(condition_value) != 0.0;
                } else if (IS_CHAR(condition_value)) {
                    condition_truth = AS_CHAR(condition_value) != '\0';
                } else if (VALUE_TYPE(condition_value) == TYPE_NIL) {
                    condition_truth = false;
                } else if (VALUE_TYPE(condition_value) == TYPE_POINTER) {
                    // A pointer is truthy when non-nil, falsy when nil, so a
                    // safe-cast result (e.g. `iface is T`) works as a condition.
                    condition_truth = (AS_POINTER(condition_value) != NULL);
                } else {
                    value_valid = false;
                }

                if (!value_valid) {
                    runtimeError(vm, "VM Error: IF condition must be a Boolean or numeric value.");
                    freeValue(&condition_value);
                    return INTERPRET_RUNTIME_ERROR;
                }

                VM_FREE_TEMP(&condition_value);

                if (!condition_truth) {
                    vm->ip += (int32_t)offset_val;
                    if ((int32_t)offset_val < 0) {
                        break;
                    }
                }
                VM_NEXT_SIMPLE();
                break;
            }
            case JUMP: {
                uint32_t offset = READ_UINT32(vm);
                vm->ip += (int32_t)offset;
                if ((int32_t)offset >= 0) {
                    VM_NEXT_SIMPLE();
                }
                break;
            }
            case POP: {
                Value popped_val = pop(vm);
                freeValue(&popped_val);
                VM_NEXT_SIMPLE();
                break;
            }
            case CALL_BUILTIN_PROC: {
                uint16_t builtin_id = READ_SHORT(vm);
                uint16_t name_const_idx = READ_SHORT(vm);
                uint8_t arg_count = READ_BYTE();

                if (vm->stackTop - vm->stack < arg_count) {
                    runtimeError(vm, "VM Error: Stack underflow for built-in arguments.");
                    return INTERPRET_RUNTIME_ERROR;
                }

                const char* encoded_name = NULL;
                if (name_const_idx < vm->chunk->constants_count) {
                    Value* name_val = &vm->chunk->constants[name_const_idx];
                    if (VALUE_TYPE(*name_val) == TYPE_STRING && AS_STRING(*name_val)) {
                        encoded_name = AS_STRING(*name_val);
                    }
                }

                Value* args = vm->stackTop - arg_count;
                for (int i = 0; i < arg_count; i++) {
                    if (__builtin_expect(VALUE_TYPE(args[i]) == TYPE_WIDECHAR, 0)) vmAetherWideCharArgToText(&args[i]);
                }
                // Inc/Dec of an integer variable: run it here, skipping the
                // lookups below, when the full path would do just that (the
                // id and name agree, no lock, no effect policy for it, no
                // profile to count it in).
                if (!vm->opt_disabled && !gVmBuiltinProfileEnabled && encoded_name &&
                    (arg_count == 1 || arg_count == 2)) {
                    int kind = vmIncDecBuiltinKind(vm, builtin_id, name_const_idx);
                    if (kind && vmBuiltinIncDecFast(arg_count, args, kind < 0)) {
                        vm->stackTop -= arg_count;
                        for (int i = 0; i < arg_count; i++) {
                            freeValue(&args[i]);
                        }
                        VM_NEXT_OPT();
                        break;
                    }
                }
                {
                    bool builtin_halted = false;
                    InterpretResult br = vmCallBuiltinProcOp(vm, builtin_id, name_const_idx, arg_count, &builtin_halted);
                    if (br != INTERPRET_OK) return br;
                    if (builtin_halted) return INTERPRET_OK;
                }
                break;
            }
            case CALL_BUILTIN: {
                uint16_t name_const_idx = READ_SHORT(vm);
                uint8_t arg_count = READ_BYTE();
                bool builtin_halted = false;
                InterpretResult builtin_res = vmCallBuiltinOp(vm, name_const_idx, arg_count, &builtin_halted);
                if (builtin_res != INTERPRET_OK) return builtin_res;
                if (builtin_halted) return INTERPRET_OK;
                break;
            }
            case CALL_USER_PROC: {
                if (!vmEnsureFrameCapacity(vm)) {
                    runtimeError(vm, "VM Error: Call stack overflow.");
                    return INTERPRET_RUNTIME_ERROR;
                }

                size_t call_site = (size_t)(vm->lastInstruction - vm->chunk->code);
                uint16_t name_index = READ_SHORT(vm);
                uint8_t declared_arity = READ_BYTE();
                size_t target_address = 0;
                if (!vmCallUserProcAt(vm, call_site, name_index, declared_arity, vm->ip, &target_address)) {
                    return INTERPRET_RUNTIME_ERROR;
                }
                vm->ip = vm->chunk->code + target_address;
                break;
            }
            case CALL: {
                if (!vmEnsureFrameCapacity(vm)) {
                    runtimeError(vm, "VM Error: Call stack overflow.");
                    return INTERPRET_RUNTIME_ERROR;
                }

                // Operands: name_idx (2 bytes), target_address (4 bytes), declared_arity (1 byte)
                uint16_t name_idx_ignored = READ_SHORT(vm); // Read and discard the name index
                (void)name_idx_ignored; // Suppress unused variable warning
                uint32_t target_address = READ_UINT32(vm);
                uint8_t declared_arity = READ_BYTE();

                if (vm->stackTop - vm->stack < declared_arity) {
                    runtimeError(vm, "VM Error: Stack underflow for call arguments. Expected %d, have %ld.",
                                 declared_arity, (long)(vm->stackTop - vm->stack));
                    return INTERPRET_RUNTIME_ERROR;
                }

                CallFrame* frame = &vm->frames[vm->frameCount++];
                frame->return_address = vm->ip;
                frame->slots = vm->stackTop - declared_arity;
                frame->slotCount = 0;

                Symbol* proc_symbol = vmGetProcedureByAddress(vm, target_address);
                if (!proc_symbol) {
                    runtimeError(vm, "VM Error: Could not retrieve procedure symbol for called address %04u.", target_address);
                    vm->frameCount--;
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (!vmCheckCallArity(vm, proc_symbol, declared_arity)) {
                    vm->frameCount--;
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (proc_symbol->type_def && proc_symbol->type_def->child_count >= declared_arity) {
                    for (int i = 0; i < declared_arity; i++) {
                        AST* param_ast = proc_symbol->type_def->children[i];
                        Value* arg_val = frame->slots + i;
                        if (param_ast->var_type != VALUE_TYPE(*arg_val)) vmConvertToDeclared(vm, arg_val, param_ast->var_type);
                    }
                }

                frame->function_symbol = proc_symbol;
                frame->locals_count = proc_symbol->locals_count;
                frame->upvalue_count = proc_symbol->upvalue_count;
                frame->upvalues = NULL;
                frame->owns_upvalues = false;
                frame->closureEnv = NULL;
                frame->discard_result_on_return = false;
                frame->vtable = NULL;
                frame->vtable = NULL;

                if (proc_symbol->upvalue_count > 0) {
                    if (!vmBindNestedCallUpvalues(vm, frame, proc_symbol)) {
                        vm->frameCount--;
                        return INTERPRET_RUNTIME_ERROR;
                    }
                }

                for (int i = 0; i < proc_symbol->locals_count; i++) {
                    push(vm, makeNil());
                }

                frame->slotCount = (uint16_t)(declared_arity + proc_symbol->locals_count);

                vm->ip = vm->chunk->code + target_address;
                break;
            }
            case CALL_INDIRECT: {
                uint8_t declared_arity = READ_BYTE();
                // Stack layout expected: [... args] [addr]
                Value addrVal = pop(vm);
                ClosureEnvPayload* captured_env = NULL;
                Symbol* proc_symbol = NULL;
                uint32_t target_address = 0;

                if (VALUE_TYPE(addrVal) == TYPE_CLOSURE) {
                    target_address = (uint32_t)AS_CLOSURE(addrVal).entry_offset;
                    captured_env = AS_CLOSURE(addrVal).env;
                    if (captured_env) {
                        retainClosureEnv(captured_env);
                    }
                    proc_symbol = AS_CLOSURE(addrVal).symbol;
                } else if (IS_INTLIKE(addrVal)) {
                    target_address = (uint32_t)AS_INTEGER(addrVal);
                } else {
                    freeValue(&addrVal);
                    runtimeError(vm, "VM Error: Indirect call requires procedure pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                freeValue(&addrVal);

                if (!vmEnsureFrameCapacity(vm)) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    runtimeError(vm, "VM Error: Call stack overflow.");
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (vm->stackTop - vm->stack < declared_arity) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    runtimeError(vm, "VM Error: Stack underflow for indirect call arguments. Expected %d, have %ld.",
                                 declared_arity, (long)(vm->stackTop - vm->stack));
                    return INTERPRET_RUNTIME_ERROR;
                }

                CallFrame* frame = &vm->frames[vm->frameCount++];
                frame->return_address = vm->ip;
                frame->slots = vm->stackTop - declared_arity;
                frame->slotCount = 0;

                if (!proc_symbol) {
                    proc_symbol = vmGetProcedureByAddress(vm, target_address);
                }
                if (!proc_symbol) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    vmReportNoProcedure(vm, target_address);
                    vm->frameCount--;
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (!vmCheckCallArity(vm, proc_symbol, declared_arity)) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    vm->frameCount--;
                    return INTERPRET_RUNTIME_ERROR;
                }

                // Coerce numeric argument types to match formal parameter real/integer expectations
                if (proc_symbol->type_def && proc_symbol->type_def->child_count >= declared_arity) {
                    for (int i = 0; i < declared_arity; i++) {
                        AST* param_ast = proc_symbol->type_def->children[i];
                        Value* arg_val = frame->slots + i;
                        if (param_ast->var_type != VALUE_TYPE(*arg_val)) vmConvertToDeclared(vm, arg_val, param_ast->var_type);
                    }
                }

                frame->function_symbol = proc_symbol;
                frame->locals_count = proc_symbol->locals_count;
                frame->upvalue_count = proc_symbol->upvalue_count;
                frame->upvalues = NULL;
                frame->owns_upvalues = false;
                frame->closureEnv = NULL;
                frame->discard_result_on_return = false;

                if (captured_env) {
                    if (captured_env->slot_count != proc_symbol->upvalue_count) {
                        releaseClosureEnv(captured_env);
                        runtimeError(vm, "VM Error: Closure environment mismatch for '%s'.",
                                     pscalPlainName(proc_symbol->name ? proc_symbol->name : "<anonymous>"));
                        vm->frameCount--;
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    frame->closureEnv = captured_env;
                    frame->upvalues = captured_env->slots;
                } else if (proc_symbol->upvalue_count > 0) {
                    if (!vmBindNestedCallUpvalues(vm, frame, proc_symbol)) {
                        vm->frameCount--;
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (captured_env) {
                    releaseClosureEnv(captured_env);
                }

                for (int i = 0; i < proc_symbol->locals_count; i++) {
                    push(vm, makeNil());
                }

                frame->slotCount = (uint16_t)(declared_arity + proc_symbol->locals_count);

                vm->ip = vm->chunk->code + target_address;
                break;
            }
            case CALL_METHOD: {
                uint8_t method_index = READ_BYTE();
                uint8_t declared_arity = READ_BYTE();
                if (vm->stackTop - vm->stack < declared_arity + 1) {
                    runtimeError(vm, "VM Error: Stack underflow for method call arguments. Expected %d, have %ld.",
                                 declared_arity, (long)(vm->stackTop - vm->stack));
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value receiverVal = vm->stackTop[-declared_arity - 1];
                if (VALUE_TYPE(receiverVal) != TYPE_POINTER || AS_POINTER(receiverVal) == NULL) {
                    runtimeError(vm, "VM Error: Method call receiver must be an object pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }

                Value* objVal = AS_POINTER(receiverVal);
                if (VALUE_TYPE(*objVal) != TYPE_RECORD) {
                    runtimeError(vm, "VM Error: Method call receiver must be an object record.");
                    return INTERPRET_RUNTIME_ERROR;
                }

                FieldValue* current = AS_RECORD(*objVal);
                const Value* vtable_val = NULL;
                while (current) {
                    // ALLOC_OBJECT's fields have no name.
                    if (current->name && strcmp(current->name, "__vtable") == 0) {
                        const Value *fieldValue = fieldValueStorageConst(current);
                        if (VALUE_TYPE(*fieldValue) == TYPE_ARRAY && !ARRAY_IS_PACKED(*fieldValue) &&
                            AS_ARRAY(*fieldValue)) {
                            vtable_val = fieldValue;
                        }
                        break;
                    }
                    current = current->next;
                }

                if (!vtable_val) {
                    runtimeError(vm, "VM Error: Object missing V-table.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value* vtable_arr = AS_ARRAY(*vtable_val);
                int vtable_len = calculateArrayTotalSize(vtable_val);
                if (method_index >= vtable_len) {
                    runtimeError(vm, "VM Error: Method index %d is outside the %d-entry V-table.",
                                 method_index, vtable_len);
                    return INTERPRET_RUNTIME_ERROR;
                }

                // The V-table is data the program can change, so the
                // verifier never saw this target. Like CALL and
                // CALL_INDIRECT, only go there if it is a procedure's entry.
                Value vtable_slot = vtable_arr[method_index];
                long long slot_address = IS_INTLIKE(vtable_slot) ? AS_INTEGER(vtable_slot) : -1;
                if (slot_address < 0 || slot_address >= vm->chunk->count) {
                    runtimeError(vm, "VM Error: V-table entry %d is not a code address.", method_index);
                    return INTERPRET_RUNTIME_ERROR;
                }
                uint32_t target_address = (uint32_t)slot_address;

                Symbol* method_symbol = NULL;
                const char* className = NULL;
                // VM 2.0 Phase 4i: objVal is the DEREFERENCED record (see
                // AS_POINTER(receiverVal) above, confirmed TYPE_RECORD by
                // the check preceding this block), never TYPE_POINTER --
                // PTR_BASE_TYPE_NODE now requires TYPE_POINTER, and a
                // dedicated audit confirmed records never populate
                // base_type_node in practice, so this guard preserves the
                // pre-4i always-NULL-className behavior of this path
                // exactly (method dispatch here relies on the vtable
                // lookup above, not this className fallback).
                if (VALUE_TYPE(*objVal) == TYPE_POINTER && PTR_BASE_TYPE_NODE(*objVal) && PTR_BASE_TYPE_NODE(*objVal)->token) {
                    className = PTR_BASE_TYPE_NODE(*objVal)->token->value;
                }
                if (className) {
                    method_symbol = vmFindClassMethod(vm, className, method_index);
                }
                if (!method_symbol) {
                    method_symbol = vmGetProcedureByAddress(vm, target_address);
                }
                // A method found by class name must be the one the V-table
                // points at, since control goes to target_address.
                if (!method_symbol || !method_symbol->is_defined ||
                    method_symbol->bytecode_address < 0 ||
                    (uint32_t)method_symbol->bytecode_address != target_address) {
                    runtimeError(vm, "VM Error: V-table entry %d (address %u) is not a procedure entry.",
                                 method_index, target_address);
                    return INTERPRET_RUNTIME_ERROR;
                }
                // The receiver is the method's first parameter.
                if (!vmCheckCallArity(vm, method_symbol, declared_arity + 1)) {
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (!vmEnsureFrameCapacity(vm)) {
                    runtimeError(vm, "VM Error: Call stack overflow.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                CallFrame* frame = &vm->frames[vm->frameCount++];
                frame->return_address = vm->ip;
                frame->slots = vm->stackTop - declared_arity - 1;
                frame->vtable = vtable_arr;
                frame->slotCount = 0;

                if (method_symbol->type_def && method_symbol->type_def->child_count >= declared_arity + 1) {
                    for (int i = 0; i < declared_arity; i++) {
                        AST* param_ast = method_symbol->type_def->children[i + 1];
                        Value* arg_val = frame->slots + 1 + i;
                        if (param_ast->var_type != VALUE_TYPE(*arg_val)) vmConvertToDeclared(vm, arg_val, param_ast->var_type);
                    }
                }

                frame->function_symbol = method_symbol;
                frame->locals_count = method_symbol->locals_count;
                frame->upvalue_count = method_symbol->upvalue_count;
                frame->upvalues = NULL;
                frame->owns_upvalues = false;
                frame->closureEnv = NULL;
                frame->discard_result_on_return = false;

                if (method_symbol->upvalue_count > 0) {
                    if (!vmBindNestedCallUpvalues(vm, frame, method_symbol)) {
                        vm->frameCount--;
                        return INTERPRET_RUNTIME_ERROR;
                    }
                }

                for (int i = 0; i < method_symbol->locals_count; i++) {
                    push(vm, makeNil());
                }

                frame->slotCount = (uint16_t)(declared_arity + 1 + method_symbol->locals_count);

                vm->ip = vm->chunk->code + target_address;
                break;
            }
            case PROC_CALL_INDIRECT: {
                uint8_t declared_arity = READ_BYTE();
                // Reuse CALL_INDIRECT machinery by rewinding ip to interpret the common path,
                // but we need to know when to discard a return value. Implement inline duplication instead.

                Value addrVal = pop(vm);
                ClosureEnvPayload* captured_env = NULL;
                Symbol* proc_symbol = NULL;
                uint32_t target_address = 0;

                if (VALUE_TYPE(addrVal) == TYPE_CLOSURE) {
                    target_address = (uint32_t)AS_CLOSURE(addrVal).entry_offset;
                    captured_env = AS_CLOSURE(addrVal).env;
                    if (captured_env) {
                        retainClosureEnv(captured_env);
                    }
                    proc_symbol = AS_CLOSURE(addrVal).symbol;
                } else if (IS_INTLIKE(addrVal)) {
                    target_address = (uint32_t)AS_INTEGER(addrVal);
                } else {
                    freeValue(&addrVal);
                    runtimeError(vm, "VM Error: Indirect call requires procedure pointer.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                freeValue(&addrVal);

                if (!vmEnsureFrameCapacity(vm)) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    runtimeError(vm, "VM Error: Call stack overflow.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (vm->stackTop - vm->stack < declared_arity) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    runtimeError(vm, "VM Error: Stack underflow for indirect call arguments. Expected %d, have %ld.",
                                 declared_arity, (long)(vm->stackTop - vm->stack));
                    return INTERPRET_RUNTIME_ERROR;
                }

                CallFrame* frame = &vm->frames[vm->frameCount++];
                frame->return_address = vm->ip;
                frame->slots = vm->stackTop - declared_arity;
                frame->slotCount = 0;

                if (!proc_symbol) {
                    proc_symbol = vmGetProcedureByAddress(vm, target_address);
                }
                if (!proc_symbol) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    vmReportNoProcedure(vm, target_address);
                    vm->frameCount--;
                    return INTERPRET_RUNTIME_ERROR;
                }
                if (!vmCheckCallArity(vm, proc_symbol, declared_arity)) {
                    if (captured_env) {
                        releaseClosureEnv(captured_env);
                    }
                    vm->frameCount--;
                    return INTERPRET_RUNTIME_ERROR;
                }

                if (proc_symbol->type_def && proc_symbol->type_def->child_count >= declared_arity) {
                    for (int i = 0; i < declared_arity; i++) {
                        AST* param_ast = proc_symbol->type_def->children[i];
                        Value* arg_val = frame->slots + i;
                        if (param_ast->var_type != VALUE_TYPE(*arg_val)) vmConvertToDeclared(vm, arg_val, param_ast->var_type);
                    }
                }

                frame->function_symbol = proc_symbol;
                frame->locals_count = proc_symbol->locals_count;
                frame->upvalue_count = proc_symbol->upvalue_count;
                frame->upvalues = NULL;
                frame->owns_upvalues = false;
                frame->closureEnv = NULL;
                frame->discard_result_on_return = true;
                frame->vtable = NULL;

                if (captured_env) {
                    if (captured_env->slot_count != proc_symbol->upvalue_count) {
                        releaseClosureEnv(captured_env);
                        runtimeError(vm, "VM Error: Closure environment mismatch for '%s'.",
                                     pscalPlainName(proc_symbol->name ? proc_symbol->name : "<anonymous>"));
                        vm->frameCount--;
                        return INTERPRET_RUNTIME_ERROR;
                    }
                    frame->closureEnv = captured_env;
                    frame->upvalues = captured_env->slots;
                } else if (proc_symbol->upvalue_count > 0) {
                    if (!vmBindNestedCallUpvalues(vm, frame, proc_symbol)) {
                        vm->frameCount--;
                        return INTERPRET_RUNTIME_ERROR;
                    }
                } else if (captured_env) {
                    releaseClosureEnv(captured_env);
                }

                for (int i = 0; i < proc_symbol->locals_count; i++) {
                    push(vm, makeNil());
                }

                frame->slotCount = (uint16_t)(declared_arity + proc_symbol->locals_count);

                vm->ip = vm->chunk->code + target_address;

                // After the callee returns, if it is a function, its result will be on the stack.
                // Since this opcode is for statement context, discard it to keep the stack balanced.
                // This block will run when the frame unwinds back here.
                // Note: actual popping occurs after the callee returns to this frame.
                // The main interpreter loop continues; no action needed here now.
                break;
            }

            case HALT:
                return INTERPRET_OK;
            case CALL_HOST: {
                HostFunctionID host_id = READ_HOST_ID();
                if (host_id >= HOST_FN_COUNT || vm->host_functions[host_id] == NULL) {
                    runtimeError(vm, "Invalid host function ID %d or function not registered.", host_id);
                    return INTERPRET_RUNTIME_ERROR;
                }
                HostFn func = vm->host_functions[host_id];
                // Do not hold the run's lock around host calls that may block (e.g., thread waits),
                // or that start threads which immediately need to access globals during VM init.
                // Individual host functions should lock as needed.
                Value result = func(vm);
                if (vm->abort_requested) {
                    freeValue(&result);
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, result);
                break;
            }
            case THREAD_CREATE: {
                uint32_t entry = READ_UINT32(vm);
                int id = createThread(vm, entry);
                if (id < 0) {
                    if (!vm->abort_requested && !vmThreadPoolStopping(vm)) {
                        runtimeError(vm, "Thread limit exceeded.");
                    }
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, makeInt(id));
                break;
            }
            case THREAD_JOIN: {
                Value tidVal = peek(vm, 0);
                int tid_ok = 0;
                int tid = 0;
                if (VALUE_TYPE(tidVal) == TYPE_THREAD) {
                    tid = (int)AS_INTEGER(tidVal);
                    tid_ok = 1;
                } else if (IS_INTLIKE(tidVal)) {
                    tid = (int)AS_INTEGER(tidVal);
                    tid_ok = 1;
                }
                if (!tid_ok) {
                    runtimeError(vm, "Thread id must be integer.");
                    Value popped_tid = pop(vm);
                    freeValue(&popped_tid);
                    return INTERPRET_RUNTIME_ERROR;
                }
                bool joined_ok = true;
                bool have_status = vmThreadTakeResult(vm, tid, NULL, true, &joined_ok, true);
                if (!have_status && !vm->abort_requested) {
                    (void)joinThreadInternal(vmThreadPool(vm), vm, tid);
                }
                Value popped_tid = pop(vm);
                freeValue(&popped_tid);
                // Aether lowers `par` to spawn + join and has no way to ask a
                // thread's status, so a branch that failed (its runtime error
                // already printed) must fail the program here, as the same
                // call would have run sequentially. Other front ends keep
                // join's discard-the-status contract and ask ThreadGetStatus.
                if (have_status && !joined_ok && frontendIsAether()) {
                    vm->abort_requested = true;
                    vm->runtime_error_raised = true;
                    return INTERPRET_RUNTIME_ERROR;
                }
                break;
            }
            case MUTEX_CREATE: {
                int id = createMutex(vm, false);
                if (id < 0) {
                    runtimeError(vm, "Mutex limit exceeded.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, makeInt(id));
                break;
            }
            case RCMUTEX_CREATE: {
                int id = createMutex(vm, true);
                if (id < 0) {
                    runtimeError(vm, "Mutex limit exceeded.");
                    return INTERPRET_RUNTIME_ERROR;
                }
                push(vm, makeInt(id));
                break;
            }
            case MUTEX_LOCK: {
                Value midVal = peek(vm, 0);
                if (!IS_INTLIKE(midVal)) {
                    runtimeError(vm, "Mutex id must be integer.");
                    Value popped_mid = pop(vm);
                    freeValue(&popped_mid);
                    return INTERPRET_RUNTIME_ERROR;
                }
                int mid = (int)VAL_INT(midVal);
                VmMutexStatus mutex_status = lockMutex(vm, mid);
                if (mutex_status != VM_MUTEX_OK) {
                    if (mutex_status == VM_MUTEX_DEADLOCK) {
                        runtimeError(vm, "Mutex %d is already locked by this thread (deadlock).", mid);
                    } else if (mutex_status == VM_MUTEX_INTERRUPTED) {
                        // Stop silently, as an interrupted wait does elsewhere:
                        // carrying on would run the critical section unlocked.
                        vm->abort_requested = true;
                        vm->runtime_error_raised = true;
                    } else {
                        runtimeError(vm, "Invalid mutex id %d.", mid);
                    }
                    Value popped_mid = pop(vm);
                    freeValue(&popped_mid);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value popped_mid = pop(vm);
                freeValue(&popped_mid);
                break;
            }
            case MUTEX_UNLOCK: {
                Value midVal = peek(vm, 0);
                if (!IS_INTLIKE(midVal)) {
                    runtimeError(vm, "Mutex id must be integer.");
                    Value popped_mid = pop(vm);
                    freeValue(&popped_mid);
                    return INTERPRET_RUNTIME_ERROR;
                }
                int mid = (int)VAL_INT(midVal);
                VmMutexStatus mutex_status = unlockMutex(vm, mid);
                if (mutex_status != VM_MUTEX_OK) {
                    if (mutex_status == VM_MUTEX_NOT_OWNER) {
                        runtimeError(vm, "Mutex %d is not locked by this thread.", mid);
                    } else {
                        runtimeError(vm, "Invalid mutex id %d.", mid);
                    }
                    Value popped_mid = pop(vm);
                    freeValue(&popped_mid);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value popped_mid = pop(vm);
                freeValue(&popped_mid);
                break;
            }
            case MUTEX_DESTROY: {
                Value midVal = peek(vm, 0);
                if (!IS_INTLIKE(midVal)) {
                    runtimeError(vm, "Mutex id must be integer.");
                    Value popped_mid = pop(vm);
                    freeValue(&popped_mid);
                    return INTERPRET_RUNTIME_ERROR;
                }
                int mid = (int)VAL_INT(midVal);
                VmMutexStatus mutex_status = destroyMutex(vm, mid);
                if (mutex_status != VM_MUTEX_OK) {
                    if (mutex_status == VM_MUTEX_BUSY) {
                        runtimeError(vm, "Mutex %d is locked or in use and cannot be destroyed.", mid);
                    } else {
                        runtimeError(vm, "Invalid mutex id %d.", mid);
                    }
                    Value popped_mid = pop(vm);
                    freeValue(&popped_mid);
                    return INTERPRET_RUNTIME_ERROR;
                }
                Value popped_mid = pop(vm);
                freeValue(&popped_mid);
                break;
            }
            case FORMAT_VALUE:
            case FORMAT_VALUE16: {
                int width;
                int precision;
                if (instruction_val == FORMAT_VALUE16) {
                    width = READ_SHORT(vm);
                    if (width == 0xFFFF) width = -1; /* no width: Write's own text */
                    uint16_t precision_raw = READ_SHORT(vm);
                    precision = (precision_raw == 0xFFFF) ? -1 : precision_raw;
                } else {
                    width = READ_BYTE();
                    uint8_t precision_raw = READ_BYTE();
                    precision = (precision_raw == 0xFF) ? -1 : precision_raw;
                }

                Value raw_val = pop(vm);
                char* buf = vmFormatWriteField(raw_val, width, precision);
                freeValue(&raw_val);
                if (!buf) {
                    runtimeError(vm, "VM Error: Out of memory formatting a value for output.");
                    return INTERPRET_RUNTIME_ERROR;
                }

                push(vm, makeOwnedString(buf, strlen(buf)));
                break;
            }

            case OPCODE_COUNT:
            default:
                runtimeError(vm, "VM Error: Unknown opcode %d.", instruction_val);
                return INTERPRET_RUNTIME_ERROR;
        }
        next_instruction:;
    }
    return INTERPRET_OK;
}

#ifndef VM_INTERPRET_SECOND_PASS
__attribute__((weak)) const volatile bool *shellRuntimePendingExitFlag(void) {
    return NULL;
}

__attribute__((weak)) bool shellRuntimeShouldDeferExit(VM* vm) {
    (void)vm;
    return false;
}

__attribute__((weak)) bool shellRuntimeMaybeRequestPendingExit(VM* vm) {
    (void)vm;
    return false;
}
bool vmOpcodeProfileIsEnabled(void) {
    pthread_once(&gVmOpcodeProfileOnce, vmOpcodeProfileInitOnce);
    return gVmOpcodeProfileEnabled;
}

static void vmShellBuiltinProfileIncrement(const char *name) {
    if (!name || !*name) {
        return;
    }
    for (size_t i = 0; i < gVmShellBuiltinProfileCount; ++i) {
        if (strcmp(gVmShellBuiltinProfiles[i].name, name) == 0) {
            gVmShellBuiltinProfiles[i].count++;
            return;
        }
    }
    if (gVmShellBuiltinProfileCount == gVmShellBuiltinProfileCapacity) {
        size_t new_cap = gVmShellBuiltinProfileCapacity ? gVmShellBuiltinProfileCapacity * 2 : 16;
        VmShellBuiltinProfileEntry *resized = realloc(gVmShellBuiltinProfiles, new_cap * sizeof(*resized));
        if (!resized) {
            return;
        }
        gVmShellBuiltinProfiles = resized;
        gVmShellBuiltinProfileCapacity = new_cap;
    }
    char *copy = strdup(name);
    if (!copy) {
        return;
    }
    gVmShellBuiltinProfiles[gVmShellBuiltinProfileCount].name = copy;
    gVmShellBuiltinProfiles[gVmShellBuiltinProfileCount].count = 1;
    gVmShellBuiltinProfileCount++;
}

void vmProfileShellBuiltin(const char *name) {
    pthread_once(&gVmOpcodeProfileOnce, vmOpcodeProfileInitOnce);
    if (!gVmOpcodeProfileEnabled) {
        return;
    }
    vmShellBuiltinProfileIncrement(name);
}

#include "vm_native.inc"

#undef VM_STEP_MODE
#undef VM_INTERPRET_NAME
#undef VM_INTERPRET_STORAGE
#define VM_INTERPRET_SECOND_PASS 1
#define VM_STEP_MODE 1
#define VM_INTERPRET_NAME vmInterpretStep
#define VM_INTERPRET_STORAGE static
#include "vm.c"
#endif /* !VM_INTERPRET_SECOND_PASS */
