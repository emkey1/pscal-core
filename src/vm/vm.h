//
//  vm.h
//  Pscal
//
//  Created by Michael Miller on 5/19/25.
//
#ifndef PSCAL_VM_H
#define PSCAL_VM_H

#include "compiler/bytecode.h" // For BytecodeChunk and Value (via its include of types.h)
#include "core/types.h"        // For Value explicitly, though bytecode.h should bring it in
#include "symbol/symbol.h"     // For HashTable, if VM manages globals using it directly
#include <stdbool.h>
#include <pthread.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <sys/resource.h>
#include <stdatomic.h>

// --- VM Configuration ---
// VM_STACK_MAX / VM_CALL_STACK_MAX are *default ceilings* (VM 2.0 Phase 3,
// plan Docs/pscal_vm2_plan.md §5.9), not fixed inline array sizes: the
// operand stack and call-frame array each start small and grow on demand,
// up to these ceilings. Override at runtime via PSCAL_VM_MAX_STACK_VALUES /
// PSCAL_VM_MAX_CALL_FRAMES (read once via pscalVmStackCeilingValues() /
// pscalVmCallFrameCeiling(), below) so the verifier and the runtime always
// agree on the same bound.
#define VM_STACK_MAX 1048576         // default ceiling: max Values on the operand stack
#define VM_STACK_INITIAL_VALUES 4096 // initial committed operand-stack segment
#define VM_GLOBALS_MAX 4096     // Maximum number of global variables (for simple array storage)

#define MAX_HOST_FUNCTIONS 4096

#define VM_CALL_STACK_MAX 131072            // default ceiling: max active call frames
#define VM_CALL_FRAME_INITIAL_CAPACITY 256  // initial frames[] capacity

// VM 2.0 Phase 5a checkpoint 5a-ii (Docs/pscal_vm2_plan.md Sec 6.1):
// VM_MAX_THREADS / VM_MAX_MUTEXES are *default ceilings* now, matching
// VM_STACK_MAX/VM_CALL_STACK_MAX's convention above -- threads[]/mutexes[]
// each start committed at the INITIAL count (matching this codebase's exact
// pre-5a-ii behavior, 16/64) and grow toward these ceilings on demand, via
// mmap-reservation + mprotect-extend (the operand stack's technique, NOT
// frames[]'s realloc technique -- confirmed necessary, not assumed: several
// call sites here (lockMutex, joinThreadInternal, vmThreadTakeResult) take a
// raw Thread*/Mutex* pointer, release the owning registry lock, and then
// BLOCK on it for an arbitrary duration (pthread_mutex_lock/
// pthread_cond_timedwait) -- a realloc that relocated the array mid-wait
// would leave that pointer dangling). Override at runtime via
// PSCAL_VM_MAX_THREADS / PSCAL_VM_MAX_MUTEXES (read once via
// pscalVmThreadsCeiling() / pscalVmMutexesCeiling(), below).
#define VM_MAX_THREADS 4096            // default ceiling: max concurrent thread-pool slots
#define VM_THREADS_INITIAL_COUNT 16    // initial committed thread-pool slots
#define VM_MAX_MUTEXES 65536           // default ceiling: max concurrent mutex slots
#define VM_MUTEXES_INITIAL_COUNT 64    // initial committed mutex slots

// Effective ceilings (VM_STACK_MAX / VM_CALL_STACK_MAX / VM_MAX_THREADS /
// VM_MAX_MUTEXES unless overridden by PSCAL_VM_MAX_STACK_VALUES /
// PSCAL_VM_MAX_CALL_FRAMES / PSCAL_VM_MAX_THREADS / PSCAL_VM_MAX_MUTEXES);
// read once per process.
size_t pscalVmStackCeilingValues(void);
size_t pscalVmCallFrameCeiling(void);
size_t pscalVmThreadsCeiling(void);
size_t pscalVmMutexesCeiling(void);

#ifndef THREAD_NAME_MAX
#define THREAD_NAME_MAX 64
#endif

// Flags for the VM write/writeln builtin.
#define VM_WRITE_FLAG_NEWLINE           0x1
#define VM_WRITE_FLAG_SUPPRESS_SPACING  0x2

// Forward declaration
struct VM_s;

// Host function pointer type
typedef Value (*HostFn)(struct VM_s* vm);

// Enum to identify specific host functions
typedef enum {
    HOST_FN_QUIT_REQUESTED,
    HOST_FN_CREATE_THREAD_ADDR,
    HOST_FN_WAIT_THREAD,
    HOST_FN_PRINTF,
    HOST_FN_SHELL_LAST_STATUS,
    HOST_FN_SHELL_LOOP_CHECK_CONDITION,
    HOST_FN_SHELL_LOOP_CHECK_BODY,
    HOST_FN_SHELL_LOOP_EXEC_BODY,
    HOST_FN_SHELL_LOOP_ADVANCE,
    HOST_FN_SHELL_POLL_JOBS,
    HOST_FN_SHELL_LOOP_IS_READY,
    HOST_FN_CREATE_CLOSURE,
    HOST_FN_BOX_INTERFACE,
    HOST_FN_INTERFACE_LOOKUP,
    HOST_FN_INTERFACE_IS,
    HOST_FN_INTERFACE_ASSERT,
    HOST_FN_SHELL_SCOPE_IS_READY,
    HOST_FN_BOX_LOCAL,
    // ... add other host function IDs here ...
    HOST_FN_COUNT
} HostFunctionID;

// --- Interpret Result ---
typedef enum {
    INTERPRET_OK,
    INTERPRET_COMPILE_ERROR, // Should be caught before VM runs
    INTERPRET_RUNTIME_ERROR
} InterpretResult;

typedef struct {
    uint8_t* return_address;    // IP in the caller to return to
    Value* slots;               // Pointer to this frame's window on the VM value stack
    Symbol* function_symbol;    // Pointer to the Symbol of the function being called (for arity/locals_count)
                                // Note: Storing Symbol* is one way; alternatively, CALL could carry locals_count,
                                // or RETURN could be generic if stack is always reset to frame->slots.
    uint16_t slotCount;         // Total slots (arguments + locals) reserved for this frame
    uint8_t locals_count;       // Number of local variables (excluding params)
    uint8_t upvalue_count;
    Value** upvalues;
    bool owns_upvalues;
    ClosureEnvPayload* closureEnv;
    bool discard_result_on_return; // If true, drop any function result on return
    Value* vtable;               // Reference to class V-table when executing a method
} CallFrame;

typedef struct ThreadJob ThreadJob;

typedef struct {
    bool valid;
    struct timespec cpuTime;    // CPU time reading for the worker
    struct rusage usage;        // Resource usage snapshot
    size_t rssBytes;            // Resident set size snapshot (bytes)
} ThreadMetricsSample;

typedef struct {
    ThreadMetricsSample start;
    ThreadMetricsSample end;
} ThreadMetrics;

typedef struct {
    uintptr_t vm_address;
    uintptr_t thread_owner_address;
    uintptr_t frontend_context_address;
    uintptr_t chunk_address;
    uintptr_t globals_address;
    uintptr_t const_globals_address;
    uintptr_t procedures_address;
    uintptr_t mutex_owner_address;
    int thread_id;
    int thread_count;
    int worker_count;
    int available_workers;
    int mutex_count;
    int frame_count;
    int trace_head_instructions;
    int trace_executed;
    int chunk_bytecode_count;
    size_t stack_depth;
    size_t global_symbol_count;
    size_t const_symbol_count;
    size_t procedure_symbol_count;
    bool is_root_vm;
    bool has_job_queue;
    bool shell_indexing;
    bool exit_requested;
    bool abort_requested;
    bool suspend_unwind_requested;
} VMProcSnapshot;

typedef struct {
    int slot_id;
    uintptr_t vm_address;
    bool in_pool;
    bool active;
    bool idle;
    bool owns_vm;
    bool pool_worker;
    bool awaiting_reuse;
    bool ready_for_reuse;
    bool status_ready;
    bool result_ready;
    bool paused;
    bool cancel_requested;
    bool kill_requested;
    int pool_generation;
    char name[THREAD_NAME_MAX];
    struct timespec queued_at;
    struct timespec started_at;
    struct timespec finished_at;
    ThreadMetrics metrics;
} VMProcWorkerSnapshot;

typedef struct {
    pthread_t handle;           // OS-level thread handle
    struct VM_s* vm;            // Pointer to the VM executing on this thread
    atomic_bool active;         // Whether this thread is running -- read
                                 // cross-thread without a consistent lock
                                 // domain (freeVM vs. threadStart vs.
                                 // joinThreadInternal all disagreed on which
                                 // mutex, if any, guarded it; TSan-confirmed
                                 // race, Docs/pscal_vm2_plan.md Phase 5a
                                 // prerequisite fix), so it joins paused/
                                 // cancelRequested/killRequested as an atomic
                                 // flag rather than gaining a fourth lock.

    // Result hand-off state for builtin jobs.
    bool statusReady;           // True when a worker has published a status/result
    bool statusFlag;            // Worker-reported success flag
    bool statusConsumed;        // Tracks whether readers consumed the status
    bool resultReady;           // True when resultValue holds a pending result
    bool resultConsumed;        // Tracks whether the pending result has been taken
    Value resultValue;          // Stored builtin result value

    pthread_mutex_t resultMutex; // Protects result/status hand-off
    pthread_cond_t resultCond;   // Notifies waiters when hand-off is ready
    bool syncInitialized;        // True once mutex/cond initialised

    // Cooperative scheduling controls & identity
    char name[THREAD_NAME_MAX];
    atomic_bool paused;             // Worker paused flag
    atomic_bool cancelRequested;    // Cancellation requested flag
    atomic_bool killRequested;      // Hard termination requested

    // Pool ownership bookkeeping
    atomic_bool inPool;              // True when thread participates in worker pool --
                                     // TSan-confirmed reachable race (VM 2.0 Phase 5a
                                     // checkpoint 5a-i): createThreadJob's slot-scan
                                     // reads this unlocked while a worker retiring due
                                     // to job-queue idle timeout writes it unlocked, in
                                     // ordinary (non-shutdown) operation -- not the
                                     // shutdown-only case it was first assumed to be.
                                     // Joins active/paused/cancelRequested/killRequested
                                     // as an atomic flag.
    atomic_bool needsJoin;           // True from a successful pthread_create until
                                     // whichever teardown path (freeVM/
                                     // vmResetExecutionState) actually calls
                                     // pthread_join on this slot's handle. Deliberately
                                     // NOT touched by the worker's own natural-exit path
                                     // (threadStart clears inPool/active as its very last
                                     // steps before returning) -- gating the join decision
                                     // on inPool/active instead of a dedicated flag is a
                                     // real, TSan-reproducible race: freeVM sets the
                                     // *global* shuttingDownWorkers/jobQueue-shutdown
                                     // flags and broadcasts before it ever loops over
                                     // per-thread slots, so an idle worker blocked in
                                     // vmThreadJobQueuePop can wake, notice shutdown, and
                                     // fully exit (clearing inPool) before freeVM's loop
                                     // reaches that slot's index -- freeVM then reads
                                     // inPool/active as already false and skips
                                     // pthread_join entirely, leaking the already-finished
                                     // OS thread (confirmed via ThreadSanitizer "thread
                                     // leak" reports on Tests/vm_thread_stress/*.pas).
                                     // pthread_join on an already-finished-but-not-yet-
                                     // joined thread is always valid regardless of timing,
                                     // so gating on "was a pthread ever created here and
                                     // not yet reaped" instead of "is it still running
                                     // right now" closes the race.
    atomic_bool gone;               // The slot's OS thread has come to its end, also by a kill
    bool idle;                      // True when waiting for a job
    bool shouldExit;                // Signals worker loop shutdown
    bool ownsVm;                    // Tracks whether vm pointer should be destroyed
    int poolGeneration;             // Bumps when recycled so handles stay unique
    uint32_t jobGeneration;         // Bumped under stateMutex each time the slot takes a
                                    // job (never 0 once a job ran). Task handles carry the
                                    // value they were spawned with, so a stale handle
                                    // (awaited or released, its slot since reused) is
                                    // refused instead of reaching the slot's later job.
    bool poolWorker;                // True when thread should be reported as part of the shared pool
    ThreadJob* currentJob;          // Currently executing job (if any)
    bool awaitingReuse;             // True once job finished but not yet released
    bool readyForReuse;             // Set by consumers to allow thread to return to pool

    struct timespec queuedAt;       // Timestamp when job was queued
    struct timespec startedAt;      // Timestamp when job began execution
    struct timespec finishedAt;     // Timestamp when job finished execution

    ThreadMetrics metrics;        // Metrics captured for last executed job

    pthread_mutex_t stateMutex;    // Protects paused/cancel flags and state transitions
    pthread_cond_t stateCond;      // Signals state changes (pause/resume/kill)
    bool stateSyncInitialized;     // True once state mutex/cond initialised

    // VM 2.0 Phase 5a checkpoint 5a-iii (Docs/pscal_vm2_plan.md Sec 6.1):
    // native-task progress counters, generic enough for any future
    // vmTaskCreateNative caller (HTTP async today; SQLite busy queries, DNS
    // lookups later), not HTTP-specific. Cancellation deliberately has NO
    // separate native-task hook here: an earlier draft added `nativeCancelFn`
    // (a per-slot function pointer set by vmTaskCreateNative right after
    // spawning, for vmThreadCancel to invoke), but that write raced against
    // this exact worker's OWN threadStart job-pickup code calling
    // vmThreadResetResult on its first loop iteration -- confirmed by an
    // actual failing cancel-demo run, not assumed -- since both can run
    // concurrently on different threads with no ordering between them.
    // Native work has no interpreter safe points to cooperatively check
    // cancelRequested at (unlike bytecode, which the interpreter loop
    // already polls), but it CAN poll cancelRequested directly itself, at
    // its own natural safe points (e.g. HTTP async's curl progress
    // callback does) -- which needs no new plumbing at all, just a plain
    // atomic_load of the flag every native work_fn already has access to
    // via its own Thread*.
    atomic_llong nativeProgressNow;   // vmTaskReportProgress / vmTaskGetProgress
    atomic_llong nativeProgressTotal; // (0 total means "unknown", matching
                                       // HTTP's existing dl_total convention)
    // The counters the slot's last released job ended with, and that job's
    // generation (0: none yet). vmThreadAwaitRelease records them, under
    // stateMutex, in the same section that resets the live counters, so a
    // progress poll after the job was awaited or cancelled reads its final
    // values instead of a reset slot. Guarded by stateMutex.
    long long finishedProgressNow;
    long long finishedProgressTotal;
    uint32_t finishedProgressGeneration;
} Thread;

typedef void (*VMThreadCallback)(struct VM_s* threadVm, void* user_data);
typedef void (*VMThreadCleanup)(void* user_data);

// A VM-level mutex (mutex()/rcmutex()). Built on a pthread mutex + condvar
// rather than handed straight to pthread_mutex_lock so that the VM knows who
// holds it: lock() by the holder of a non-recursive mutex and unlock() by a
// thread that does not hold it are reported as runtime errors (a plain
// pthread mutex self-deadlocks, or on glibc silently releases), a job that
// ends while holding mutexes releases them (vmReleaseHeldMutexes), and a
// blocked lock() polls for interrupts and task cancellation instead of
// waiting forever. `guard`/`released` are constructed once per slot and kept
// for the life of the VM, so destroy+create on a slot never re-initialises a
// pthread object another thread may still be touching.
typedef struct {
    pthread_mutex_t guard;    // protects holder/depth/waiters
    pthread_cond_t released;  // signalled when the mutex becomes free
    bool initialized;         // guard/released constructed
    bool active;              // slot handed out by createMutex and not destroyed
    bool recursive;
    struct VM_s* holder;      // VM whose code holds the lock, NULL when free
    int depth;                // lock depth of holder (recursive mutexes)
    int waiters;              // lock() calls blocked on `released`
    atomic_int users;         // lock/unlock calls in flight; raised under
                              // mutexRegistryLock, so destroy can refuse a
                              // mutex in use
} Mutex;

// --- Virtual Machine Structure ---
typedef struct VM_s {
    BytecodeChunk* chunk;     // The chunk of bytecode to execute
    uint8_t* ip;              // Instruction Pointer: points to the *next* byte to be read
    uint8_t* lastInstruction; // Start of the last executed instruction

    // The operand stack (VM 2.0 Phase 3, plan §5.9). `stack` is the base of a
    // single virtual-memory reservation made once in initVM() via mmap(PROT_NONE)
    // and never relocated or freed until freeVM() — GET_LOCAL_ADDRESS/
    // GET_GSLOT_ADDRESS and VAR-parameter passing push real `Value*` pointers
    // into this region that must stay valid for the VM's entire lifetime (see
    // manual ch1 §1.2). Growth extends the accessible (mprotect'd PROT_READ|
    // PROT_WRITE) prefix in place rather than reallocating, so the base address
    // never changes and every existing `vm->stackTop - vm->stack`-style
    // computation throughout vm.c keeps working unmodified.
    Value* stack;
    Value* stackTop;          // Pointer to the element just above the top of the stack
                              // (i.e., where the next pushed item will go)
    size_t stackCommittedValues; // currently accessible (mprotect'd RW) prefix, in Values
    size_t stackReservedValues;  // total virtual reservation size, in Values (the hard ceiling)
    size_t stackMappedBytes;     // exact byte length passed to mmap (for munmap in freeVM)

    // Closure environments that still point into this VM's stack, and the
    // highest stack slot any of them points at. returnFromCall moves the
    // slots of a returning frame into heap cells (vmCloseCaptures).
    struct VmOpenCapture* openCaptures;
    int openCaptureCount;
    int openCaptureCapacity;
    Value* openCaptureHigh;
    // Locals that live in a cell from their routine's start (Pascal locals
    // that escaping closures capture, HOST_FN_BOX_LOCAL): the slot holds the
    // cell's address and the frame one reference, dropped when it returns.
    struct VmBoxedLocal* boxedLocals;
    int boxedLocalCount;
    int boxedLocalCapacity;
    // Closure envs that worker threads built over this VM's stack slots
    // (reached through the closure a worker runs), handed over by
    // vmPostForeignCapture and adopted into openCaptures by this VM's own
    // thread before it next closes captures.
    pthread_mutex_t foreignCaptureLock;
    struct ClosureEnvPayload** foreignCaptures;
    int foreignCaptureCount;
    int foreignCaptureCapacity;
    atomic_bool foreignCapturePending;
    // The VM that spawned the job this worker VM runs; NULL on the main VM.
    struct VM_s* spawnerVm;

    HashTable* vmGlobalSymbols;      // VM's own symbol table for runtime global variable storage
    HashTable* vmConstGlobalSymbols; // Separate table for constant globals (read-only, no mutex)
    HashTable* procedureTable;      // store procedure table for disassembly
    Symbol** procedureByAddress;    // Cache mapping bytecode offsets to procedure symbols
    size_t procedureByAddressSize;  // Number of cached entries
    Symbol** userProcBySite;        // CALL_USER_PROC callee, indexed by the call's code offset
    size_t userProcBySiteSize;      // Entries in userProcBySite (the chunk's code size)
    const BytecodeChunk* userProcBySiteChunk; // Chunk userProcBySite was built for
    
    HostFn host_functions[MAX_HOST_FUNCTIONS];

    // Call-frame array (VM 2.0 Phase 3). Grown via ordinary realloc() — unlike
    // the operand stack, nothing takes the address of a CallFrame and holds it
    // beyond the immediate scope of the opcode handler that read it (verified
    // across every CALL/CALL_INDIRECT/CALL_METHOD/PROC_CALL_INDIRECT/RETURN/
    // THREAD_CREATE site), so relocation on growth is safe.
    CallFrame* frames;
    size_t frameCapacity;
    int frameCount;

    // Other threads set and read these too: a stop request, a thread's uncaught raise, Ctrl-C.
    // vmStopFlags() is all four in one load, for the dispatch loop's test before an instruction.
    union {
        struct {
            atomic_bool exit_requested;       // A builtin requested early exit from the current frame
            atomic_bool abort_requested;      // A builtin requested an immediate abort
            atomic_bool runtime_error_raised; // Set by runtimeError(); while abort_requested stays set, the dispatch loop stops with INTERPRET_RUNTIME_ERROR
            atomic_bool suspend_unwind_requested; // Keep unwinding frames for cooperative Ctrl-Z requests
        };
        atomic_uint stop_flags;
    };
    // Ctrl-C (SIGINT) ended the run. Whoever sets it sets it before the flags above: who sees those
    // without it leaves one frame, as for an Exit, and the program goes on.
    atomic_bool ended_by_interrupt;
    bool ended_by_fx_denial;  // A --deny policy refused a builtin: a refusal, not a crash, so no crash dump
    const char* current_builtin_name; // Tracks the name of the builtin currently executing (for diagnostics)
    Value threadMyself;       // Per-VM receiver context for Pascal record methods
    Value pasExc[3];          // Per-VM Pascal exception state: __pas_exc_pending, _message, _class
                              // (a raise in one thread must not be seen or overwritten by another)
    int pas_try_depth;        // Pascal try blocks open on this VM; see vmBuiltinPascalRaiseCheck
    struct PasTryRecord* pas_try_stack; // one resume point per open try (vmPascalTryEnter)
    int pas_try_capacity;
    uint32_t* exit_code;      // Root VM: where the finalization sections of the program's Pascal units start, in their order
    int exit_code_count;
    int exit_code_capacity;
    bool has_exit_code;       // it has any: a Halt then ends the run, not the process, which has these to run yet
    bool exit_code_done;      // the section that ran last got to its end
    atomic_int uses_screen;   // Root VM: 1 when its program asks for single keys or for a place on the screen, -1 when not, 0 before anybody asked
    atomic_int ended_by_call; // Root VM: a call ended the run: 1 + the status its halt gave, or -1 for a raise no thread caught; 0 while it runs
    atomic_int thread_failure_status;    // Root VM: the exit status of the first run-time error that ended one of its threads, or 0

    // Threading support (VM 2.0 Phase 5a checkpoint 5a-ii: mmap-reserved,
    // growable storage -- see vmAllocThreadStorage's comment. `threads` is
    // fixed for the life of the VM once allocated, exactly like `stack`
    // above: VM_s.owningThread and threadStart's own persistent `Thread*`
    // (TSan/audit-confirmed long-lived pointers, Docs/pscal_vm2_plan.md
    // Sec 6.1) depend on this.
    Thread* threads;
    size_t threadsReservedCount;
    size_t threadsCommittedCount;
    size_t threadsMappedBytes;
    atomic_int threadCount;
    struct VM_s* threadOwner;
    pthread_t runner;     // The thread this VM runs on: the one that made it
    atomic_int waiting;   // In a call that can be ended without losing anything (vmWaitBegin)
    // Root VM: held to change what the run's threads share and has no lock of its own (global slots, the
    // text screen, a file's record). No other program ever waits for it. See vmRunLock.
    pthread_mutex_t runLock;
    int run_lock_depth;   // How often this VM's thread holds its run's lock,
    bool run_lock_held;   // and whether it took it: a run with one thread does without

    pthread_mutex_t threadRegistryLock; // Protects worker pool state
    struct ThreadJobQueue* jobQueue;    // Shared job queue for worker reuse
    int workerCount;                    // Number of worker threads allocated
    int availableWorkers;               // Number of idle workers in pool
    atomic_bool shuttingDownWorkers;    // Signals pool shutdown

    // Mutex support (VM 2.0 Phase 5a checkpoint 5a-ii: mmap-reserved,
    // growable storage, same rationale as `threads` above -- lockMutex/
    // unlockMutex hold a raw Mutex* across a potentially long blocking
    // pthread_mutex_lock/unlock call, after releasing mutexRegistryLock).
    Mutex* mutexes;
    size_t mutexesReservedCount;
    size_t mutexesCommittedCount;
    size_t mutexesMappedBytes;
    int mutexCount;
    pthread_mutex_t mutexRegistryLock; // Protects mutex registry updates
    struct VM_s* mutexOwner; // VM that owns the mutex registry

    Thread* owningThread;        // Non-NULL when running inside a worker slot
    int threadId;                // Slot index for owningThread (0 for main VM)

    /* Frontend-specific context; e.g., exsh per-VM shell state. */
    void* frontendContext;
    /* String indexing mode: true for 0-based frontends (shell, Aether), false
     * for Pascal/REA/clike (1-based). Cached per-VM from
     * frontendIsZeroBasedStrings(); was named shellIndexing back when shell was
     * the only 0-based frontend, which became a trap once Aether joined. */
    bool zeroBasedIndexing;

    // True between initVM and freeVM: counted in the process-wide live-VM
    // total that decides when shared caches may be freed.
    bool liveCounted;

    // VM mutexes this VM holds (touched only by its own thread), so a job's
    // end skips the registry scan in the common case of none.
    int heldMutexCount;

    // Optional tracing: when >0, print execution of first N instructions
    int trace_head_instructions;
    int trace_executed;
    // --step (vm/step.h) and --max-steps set trace_head_instructions to
    // VM_WATCH_ONLY, so the dispatch loop has one test for all three and
    // prints nothing for these two.
    struct PscalStepper* stepper;
    // --max-steps (vmSetStepLimit): the instructions this VM may run, 0 for no
    // limit, and how many it has run. A thread's VM gets the limit and a count
    // of its own, so where it stops does not depend on how threads interleave.
    unsigned long long step_limit;
    unsigned long long steps_run;

    // Prototype C translation (vm_native_spike.inc): run one instruction.
    int native_step;
    int native_step_done;

    // Pascal integer overflow: Free Pascal wraps by default; {$Q+} /
    // {$OVERFLOWCHECKS ON} makes it a runtime error (the compiler emits
    // __pas_overflow_checks, which sets this). Worker VMs inherit it.
    bool pascal_overflow_checks;
    /* Set by __pas_addr_one_past just before a written @a[i]: the next
     * element address may be the one just past a one-dimensional array's
     * last element, as Free Pascal allows (never read through). */
    bool pascal_addr_one_past;
    /* A builtin turned a runtime error into a Pascal exception for an open
     * try (vmPascalRaiseRuntime): the builtin call unwinds once its
     * arguments are gone. */
    bool pas_unwind_after_builtin;
    bool pas_unwound; /* it has just unwound to its try: vmPascalTakeUnwound */
    /* Pascal: the exit status Free Pascal gives the runtime error that
     * ended the run (201 for a range check, 200 for a division by zero,
     * 217 for an unhandled exception), or 0. vmPascalExitStatus. */
    int pas_exit_status;
    /* Pascal: the program uses SysUtils (__pas_sysutils_on at its start),
     * so a runtime error it does not catch is an unhandled exception, as
     * in Free Pascal: reported as one, and the status is 217. */
    bool pas_sysutils;
    /* Pascal: Close(Output) / Close(Input) closed the standard text file;
     * writing (reading) without a file is I/O error 103 until Rewrite
     * (Reset) opens it again. */
    bool pas_output_closed;
    bool pas_input_closed;
    /* Pascal {$R+} under {$H+} (__pas_ansi_index): the next string index
     * must be 1..Length, as an AnsiString's is. Taken by that index. */
    bool pas_strict_string_index;

    // -O0 (gPscalOptDisabled when initVM ran): run without the hot-path
    // caches (resolved types, field indexes, pointer-copy shortcuts), as the
    // VM did before them. Worker VMs inherit it.
    bool opt_disabled;

    // GET_LOCAL_ADDRESS / GET_GSLOT_ADDRESS hand this out, refilled each
    // time, instead of a new PointerObj when the next opcode indexes through
    // the address and drops it (LOAD_ELEMENT_VALUE, GET_ELEMENT_ADDRESS,
    // GET_INDIRECT).
    // Its refcount is pinned high, so that opcode's release never frees it.
    // See vmBorrowedCellAddress.
    PointerObj borrowed_cell_address;

    // vmIncDecBuiltinKind's answers by builtin id (stored as id + 1, 0 for
    // none): Inc (1) or Dec (-1), lock-free, and whether its effect mask is
    // pure (no policy can stop it). Fixed for the process once registered.
    int incdec_cache_id[2];
    signed char incdec_cache_kind[2];
    bool incdec_cache_pure[2];

    // Translated code's calls between frameless routines until the next
    // full test for a signal, an abort or a pause (ATTN_CALL).
    int native_attn_tick;
    // The lowest address translated code's C stack may reach on the thread
    // running this VM (pscal_native_main sets it for its run).
    char* native_stack_limit;
} VM;

// One of the flags above where it is read for every instruction or call.
#define VM_FLAG(vm, name) atomic_load_explicit(&(vm)->name, memory_order_relaxed)
#define vmStopFlags(vm) VM_FLAG(vm, stop_flags)

// --- Public VM Interface ---
void initVM(VM* vm);    // Initialize a new VM instance
void freeVM(VM* vm);
bool vmRunWasDenied(const VM* vm);         // A --deny policy refused a builtin, rather than a crash
/* After interpretBytecode: true when the run was stopped (Ctrl-C, a kill) rather than ended
 * by a runtime error. A frontend then reports nothing and ends with 128 + SIGINT. */
bool vmStepInterrupted(VM* vm);              // While --step waits: whether the run is to stop
bool vmRunWasInterrupted(const VM* vm);    // Ctrl-C or a kill ended the run, rather than its end or an error
void vmResetExecutionState(VM* vm); // Reset stack/frames so a VM can be reused

/* Before a write into `cell` in place, from a builtin with an address into a
 * variable: the storage becomes the variable's own, and what shares it on the
 * VM's stack (a by-value parameter) gets a copy. The variable stays where it
 * was, unlike with valueEnsureUnique, which moves it away from other addresses
 * into it. A builtin's own arguments are on the stack as well, so a pointer
 * into one of them is to be read after this call. `vm` may be NULL. */
void vmOwnCellForWrite(VM* vm, Value* cell);
/* `*target` becomes a copy of `*src`. A record or a static array of the same
 * shape is copied into the target's own storage, as an assignment is, so that
 * addresses into it see what it holds now. */
void vmAssignCell(VM* vm, Value* target, const Value* src);
/* The node a pointer to a built-in type (`^byte`) has as its base type: one for each name, kept to the end. */
AST* vmBuiltinPointerBaseNode(const char* tn);
/* The assignment a[index] := value, with its conversions; false with an error raised. The value stays the caller's. */
bool vmStoreElement(VM* vm, ArrayObj* array, size_t index, const Value* value);

// Main function to interpret a chunk of bytecode
// Takes a BytecodeChunk that was successfully compiled.
char* vmFormatWriteField(Value raw_val, int width, int precision);
#ifdef SUPPRESS_EXIT
/* The run ends before its next instruction, as after a run-time error whose message is out. */
void vmStopAfterError(VM* vm);
/* The program this thread ran is over without its VM having been freed, by halt, exit or a kill: its
 * other threads end, and what a library keeps for it goes now. `before` is what ran here before it
 * (pscalRunVm). False when a thread is left that still uses what they shared, which has to stay then. */
bool vmRunAbandoned(VM* before);
#endif
/* What a library keeps for a program (an HTTP session, a database) belongs to its run and goes with
 * it: in the app the process stays, and an open transaction kept its lock on the file for good. The
 * key is the same for all threads of a run. The shell runs each line on a VM of its own, so
 * what a line opens belongs to no run, and stays. */
const void* vmRunKey(const VM* vm);
void vmAtRunEnd(void (*fn)(const void* run));  // fn runs at the end of every run; the same fn counts once
/* For a library's progress callback: the program, or the thread that made the call, is to end. Takes
 * a Ctrl-C, as the VM does between two instructions. */
bool vmCallInterrupted(VM* vm);
/* Ctrl-C ends the program: nothing more of it runs, whatever call it is in, and its tasks are told to
 * stop. From any of its threads. */
void vmInterruptRun(VM* vm);
/* The same from a front end's SIGINT handler: only what a handler may do. */
void vmInterruptFromHandler(VM* vm);
/* A thread ends the whole program, by a raise nobody caught (its message is out) or by a halt. The first
 * one counts. True: the program unwinds, and the caller only has to return. False: its other threads have
 * stopped, as far as they can be stopped, and the caller ends the process. */
bool vmRaiseEndsRun(VM* vm);
bool vmHaltRun(VM* vm, int status);
/* Whether the program, or this thread of it, is being ended. */
bool vmIsEnding(VM* vm);
/* Something failed: only because of that? Then there is nothing to report. Takes a Ctrl-C that waits. */
bool vmFailedAtItsEnd(VM* vm);
/* Around a call that may wait for ever and can be broken off without loss: an open, a read, never a stdio
 * write, whose text would be gone. False, with errno EINTR: the program or this thread is ending, so don't
 * make the call. A thread that waits elsewhere is let finish when its program ends. */
bool vmWaitBegin(VM* vm);
void vmWaitEnd(VM* vm);
/* Some builtins hold their run's lock. One that waits, for a file's other end for example, gives it up for
 * that time: gives how deep it was held, for the call after it. */
int vmRunLockRelease(VM* vm);
void vmRunLockRetake(VM* vm, int depth);

// After Ctrl-C what a front end still writes and closes for its program waits for nobody. This says that
// the thread goes on with something else, a prompt.
void vmForgetInterrupt(void);
/* A program's VM, and its end. Not on the stack: a kill in the app takes that away while other threads of
 * the program still look at the VM. NULL, with a message, when there is no memory. */
VM* vmNew(void);
void vmDelete(VM* vm);
InterpretResult interpretBytecode(VM* vm, BytecodeChunk* chunk, HashTable* globals, HashTable* const_globals, HashTable* procedures, uint32_t entry);
// The fused instructions a run would make of an unrun chunk, written into `code`, a copy of its
// code; `runs`, zeroed and chunk->count long, gets each one's length at its first byte.
void vmFusedCopy(const BytecodeChunk* chunk, uint8_t* code, int* runs);
void vmNullifyAliases(VM* vm, uintptr_t disposedAddrValue);
// The pointers into the dynamic array `a` that the program's variables hold,
// at most `room` of them: on the VM's stack, and in the global variables that
// no other thread can be using. Returns how many it put into `found`.
uint32_t vmFindAddressesInto(VM* vm, const ArrayObj* a, PointerObj** found, uint32_t room);
// Whether the program runs other threads than this VM's.
bool vmProgramHasThreads(const VM* vm);
// dispose()'s second half: frees what the heap cell `cell` holds and turns it
// into a tombstone (vmValueIsDisposed) instead of freeing it, so a surviving
// copy of the pointer reports a dangling-pointer error rather than touching
// freed memory. The most recent cells are quarantined; older ones are freed.
void vmDisposeValueCell(Value* cell);
bool vmValueIsDisposed(const Value* cell);
int vmSpawnCallbackThread(VM* vm, VMThreadCallback callback, void* user_data, VMThreadCleanup cleanup);
// VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1): task
// primitives backing TaskSpawn/TaskAwait/TaskDone/TaskCancel (builtin.c).
//
// Every spawn lands in the root VM's pool (vm->threadOwner), whichever VM
// issues it, and every thread id names a slot there; the task functions take
// the CALLING VM, use its root's pool, and use the caller itself only to poll
// interrupts and its own cancellation while they wait. `generation` (from
// the out-parameter at spawn, stored in TaskObj) identifies the job; 0 means
// "whatever job the slot holds", the historical integer-handle behaviour.
int vmHostCreateTaskEntry(VM* vm, Value fnVal, int argc, const Value* argv, uint32_t* outGeneration);
bool vmTaskIsDone(VM* vm, int threadId, uint32_t generation);
// TaskAwait: wait for the job, take its result and status, release the slot.
// False when the handle no longer names a job (awaited, or released by a
// cancel), when it names the caller's own slot, or when the wait was
// interrupted (the awaited task is then cancelled).
bool vmTaskTakeResult(VM* vm, int threadId, uint32_t generation, Value* outResult, bool* outStatus);
// TaskCancel: stop a running job (see the stop contract in vm.c) or release a
// finished one that was never awaited. False when the handle is stale.
bool vmTaskCancel(VM* vm, int threadId, uint32_t generation);
// True while threadId's job is still running (active and not yet parked
// awaiting release), read under the slot's resultMutex. Never true after a
// join of that job has returned. ThreadGetResult/ThreadGetStatus use it to
// refuse a slot that has not been joined yet.
bool vmThreadIsRunning(VM* vm, int threadId);
// VM 2.0 Phase 5a checkpoint 5a-iii: the "any future builtin needing
// awaitable async work" entry point the plan calls for (HTTP async is the
// first caller, retiring its own bespoke 32-slot pool; SQLite busy queries
// or DNS lookups are natural future callers). A thin wrapper over
// vmSpawnCallbackThread (same underlying growable pool, same job-queue
// machinery). The interpreter's own cooperative-cancel safe points don't
// exist inside native C code, so work_fn is responsible for polling
// vmThreadStopRequested(threadVm) itself at its own natural safe points
// (e.g. a curl progress callback) -- deliberately NOT a separate cancel_fn
// hook set post-spawn: an earlier draft tried that and found it races
// against this exact worker's own first-job-pickup vmThreadResetResult call
// on a different thread (confirmed by an actual failing cancel test, not
// assumed). Returns the new thread id (wrap in makeTask(id, root VM,
// *outGeneration) to hand a Value back to script code), or -1 with
// *cleanup* already invoked on failure -- unlike vmSpawnCallbackThread,
// whose failure contract leaves that to the caller only for the narrow
// (!vm || !callback) case; callers of THIS function may assume cleanup
// always runs exactly once, success or failure.
int vmTaskCreateNative(VM* vm, VMThreadCallback work_fn, void* user_data, VMThreadCleanup cleanup,
                       uint32_t* outGeneration);
// Called by a native work_fn (e.g. HTTP async's curl progress callback) to
// publish progress; called by anything holding a task Value (e.g.
// HttpGetAsyncProgress/Total) to read it back. total==0 conventionally
// means "unknown," matching HTTP's pre-existing dl_total contract.
void vmTaskReportProgress(VM* threadVm, long long now, long long total);
bool vmTaskGetProgress(VM* vm, int threadId, uint32_t generation, long long* outNow, long long* outTotal);
// True once the worker running threadVm's job has been asked to stop
// (cancel, kill or pool shutdown). Native work_fns poll this at their own
// safe points; false for a VM that is not running a pool job.
bool vmThreadStopRequested(const struct VM_s* threadVm);

// VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2): Channel
// blocking/non-blocking Send/Receive, plus Close/IsClosed. Unlike the Task
// API above, these take a plain ChannelObj* (no VM-level registry, no
// owner/threadId addressing -- see ChannelObj's comment in core/types.h)
// alongside the CALLING VM (needed only so the blocking variants can poll
// cancellation/interrupt state while waiting -- see vmChannelSend/Receive's
// own comments in vm.c for exactly what they poll and why).
typedef enum {
    VM_CHANNEL_OK = 0,          // operation completed: value sent, or *outValue holds a received value
    VM_CHANNEL_CLOSED = 1,      // Send: channel is closed (caller should raise a runtime error);
                                 // Receive: channel is closed AND drained (not an error -- *outValue is nil)
    VM_CHANNEL_WOULD_BLOCK = 2, // TrySend/TryReceive only: buffer full/empty right now, channel still open
    VM_CHANNEL_INTERRUPTED = 3  // Send/Receive only: canceled (Thread.cancelRequested) or interrupted
                                 // (vmConsumeInterruptRequest) while blocked -- not an error, same soft-
                                 // outcome tolerance as TaskCancel racing TaskAwait already has
} VmChannelStatus;

VmChannelStatus vmChannelSend(VM* vm, ChannelObj* ch, Value value);
VmChannelStatus vmChannelReceive(VM* vm, ChannelObj* ch, Value* outValue);
VmChannelStatus vmChannelTrySend(ChannelObj* ch, Value value);
VmChannelStatus vmChannelTryReceive(ChannelObj* ch, Value* outValue);
void vmChannelClose(ChannelObj* ch);
bool vmChannelIsClosed(ChannelObj* ch);
int vmSpawnBuiltinThread(VM* vm, int builtinId, const char* builtinName, int argCount,
                         const Value* args, bool submitOnly, const char* threadName);
void vmThreadStoreResult(VM* vm, const Value* result, bool success);
Value* vmIntegerAddress(unsigned long long number);
bool vmAddressIsInteger(const void* address, unsigned long long* out_number);
bool vmThreadTakeResult(VM* vm, int threadId, Value* outResult, bool takeValue, bool* outStatus, bool takeStatus);
bool vmJoinThreadById(struct VM_s* vm, int id);
bool vmJoinThreadByIdWithStatus(struct VM_s* vm, int id, bool* outStatus, bool* outHaveStatus);
bool vmThreadAssignName(struct VM_s* vm, int threadId, const char* name);
int vmThreadFindIdByName(struct VM_s* vm, const char* name);
bool vmThreadPause(struct VM_s* vm, int threadId);
bool vmThreadResume(struct VM_s* vm, int threadId);
bool vmThreadCancel(struct VM_s* vm, int threadId);
bool vmThreadKill(struct VM_s* vm, int threadId);
size_t vmSnapshotWorkerUsage(struct VM_s* vm, ThreadMetrics* outMetrics, size_t capacity);
size_t vmSnapshotProcState(VMProcSnapshot* out, size_t capacity);
size_t vmSnapshotProcWorkers(uintptr_t vm_address, VMProcWorkerSnapshot* out, size_t capacity);

// Register and lookup class methods in the VM's procedure table
void vmRegisterClassMethod(VM* vm, const char* className, uint16_t methodIndex, Symbol* methodSymbol);
Symbol* vmFindClassMethod(VM* vm, const char* className, uint16_t methodIndex);

// printf-style: the compiler checks every call's arguments against its format.
void runtimeError(VM* vm, const char* format, ...) __attribute__((format(printf, 2, 3)));
/* A --deny refusal of `builtin_name` (vm.c); Aether names it as the program spells it. */
void vmReportFxDenied(VM* vm, const char* builtin_name, uint32_t fx_mask, uint32_t denied);

// trace_head_instructions when the dispatch loop is to look at every
// instruction and trace none.
#define VM_WATCH_ONLY INT_MAX
// --max-steps: stop the program with a run-time error once a thread of it has
// run this many instructions; 0 is no limit. Set before the program runs. The
// count is of the bytecode the compiler wrote (nothing is fused under a limit),
// so one binary stops one program at the same place on every machine.
void vmSetStepLimit(VM* vm, unsigned long long limit);
void vmReportStepLimit(VM* vm);
// The value of --max-steps: a whole number above 0.
bool vmParseStepLimit(const char* text, unsigned long long* out);
void runtimeWarning(VM* vm, const char* format, ...) __attribute__((format(printf, 2, 3)));
void vmDumpStackInfo(VM* vm);
void vmDumpStackInfoDetailed(VM* vm, const char* context_message);
void vmSetSuppressStateDump(bool suppress);
void vmSetVerboseErrors(bool enabled);
// Whether a run-time error comes with the VM's state: exsh's -d, or PSCAL_VM_DUMP=1 for every front end.
bool vmDumpsStateOnError(void);
void vmOpcodeProfileDump(void);
bool vmOpcodeProfileIsEnabled(void);
void vmProfileShellBuiltin(const char *name);

/* Pascal exceptions: a try records where to resume, a raise unwinds to it. */
bool vmPascalTryEnter(struct VM_s* vm);
/* A unit's finalization section starts here, after the call: the first time nothing runs it (false), and it is run at
 * the program's end, by coming back to this place with true. False with an error raised when there is no memory. */
bool vmPascalAtExit(struct VM_s* vm);
/* The section is over. */
void vmPascalExitCodeDone(struct VM_s* vm);
void vmPascalTryLeave(struct VM_s* vm);
void vmReaThrow(struct VM_s* vm, Value value, const char* kind);
bool vmReaUnwind(struct VM_s* vm);
bool vmPascalUnwindToTry(struct VM_s* vm);
int vmPascalOpenTryCount(struct VM_s* vm);
/* A runtime error Free Pascal raises as an exception (ERangeError,
 * EIntOverflow, EDivByZero): with a try open, sets the pending exception's
 * class and message and returns true, after unwinding to the try, or, from a
 * builtin, leaving that to the builtin call. False with none open: the
 * caller reports the error as before. */
bool vmPascalRaiseRuntime(struct VM_s* vm, const char* className, const char* message, bool fromBuiltin);
/* The exit status for a Pascal run that ended in a runtime error, as Free
 * Pascal's runtime error number (0 when there is none to give). */
bool vmPascalUsesSysUtils(struct VM_s* vm);
const char* vmPascalExceptionClassName(struct VM_s* vm);
int vmPascalExitStatus(struct VM_s* vm);
int vmRunExitStatus(struct VM_s* vm, InterpretResult result);  // The finished run's exit status; ask before freeVM
/* Takes the flag vmPascalRaiseRuntime leaves on an opcode's unwind. */
bool vmPascalTakeUnwound(struct VM_s* vm);

#endif // PSCAL_VM_H
