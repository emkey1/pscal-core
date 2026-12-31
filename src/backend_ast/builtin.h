#ifndef BUILTIN_H
#define BUILTIN_H

#include "core/types.h"
#include "ast/ast.h"
#include "core/globals.h"
#include "core/effect_mask.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(PSCAL_TARGET_IOS) || (defined(TARGET_OS_MACCATALYST) && TARGET_OS_MACCATALYST)
#define PSCAL_TAB_TITLE_SUPPORT 1
#endif

struct VM_s;
struct BytecodeChunk_s;
struct ShellRuntimeState;
typedef struct ShellRuntimeState ShellRuntimeState;

typedef Value (*VmBuiltinFn)(struct VM_s* vm, int arg_count, Value* args);

typedef enum {
    BUILTIN_TYPE_NONE,
    BUILTIN_TYPE_PROCEDURE,
    BUILTIN_TYPE_FUNCTION
} BuiltinRoutineType;

typedef struct {
    const char* name;
    VmBuiltinFn handler;
} VmBuiltinMapping;

VmBuiltinFn getVmBuiltinHandler(const char* name);
VmBuiltinFn getVmBuiltinHandlerById(int id);
const char* getVmBuiltinNameById(int id);
size_t getVmBuiltinCount(void);
BuiltinRoutineType getVmBuiltinTypeById(int id);
bool getVmBuiltinMapping(const char* name, VmBuiltinMapping* out_mapping, int* out_id);
bool getVmBuiltinMappingCanonical(const char* canonical_name, VmBuiltinMapping* out_mapping, int* out_id);
int getVmBuiltinID(const char* name);

/* Builtin names that arrive at run time, as data: task_spawn/task_queue
 * targets and has_builtin's function name. A front end whose programs spell
 * builtins differently from the engine (Aether's snake_case surface over the
 * engine's builtins) registers how its names map, so those builtins accept
 * the names its programs are written with ("dns_lookup", not only the
 * engine's "dnslookup"). A resolver returns the engine name for `name`, or
 * NULL when it has no alias for it. Resolvers apply only while `kind` is the
 * running front end; register them at startup, before any thread runs. */
typedef const char* (*BuiltinNameAliasFn)(const char* name);
void registerBuiltinNameAlias(int frontendKind, BuiltinNameAliasFn resolver);
/* The engine name the running front end's resolvers map `name` to, or NULL
 * when none of them has an alias for it. */
const char* resolveBuiltinNameAlias(const char* name);
/* Engine builtin names a front end's programs may not call by that spelling
 * (Aether's Pascal-era and run-together engine names, D55/D72: `copy`,
 * `fileexists`, `sqliteopen`). The builtin listings (builtins_json,
 * builtin_info) leave them out, so they list only what the compiler accepts.
 * A predicate returns true for a rejected name; like the alias resolvers it
 * applies only while `kind` is the running front end. */
typedef bool (*BuiltinNameRejectedFn)(const char* name);
void registerBuiltinNameRejected(int frontendKind, BuiltinNameRejectedFn rejected);
/* True when one of the running front end's predicates rejects `name`. */
bool builtinNameRejectedByFrontend(const char* name);
void registerVmBuiltin(const char *vm_name, VmBuiltinFn handler,
                       BuiltinRoutineType type, const char *display_name,
                       EffectMask effect_mask);
/* registerVmBuiltin for the shell's builtins and its tools (exsh, smallclue).
 * In the iOS app they share the one table with every front end, and each
 * language (Pascal, CLike, Rea, Aether) must see only its own builtins there,
 * as on a Mac or Linux: under a language a name only the shell registered
 * does not exist (getVmBuiltinID, isBuiltin, getVmBuiltinHandlerById and the
 * listings), and a builtin the shell replaced (exit, exec, printf, the thread
 * builtins) keeps its own handler and effect. The shell, and
 * getVmBuiltinHandler by name, which only the shell and its tools use, see
 * the table as registered. */
void registerShellVmBuiltin(const char *vm_name, VmBuiltinFn handler,
                            BuiltinRoutineType type, const char *display_name,
                            EffectMask effect_mask);
/* True while a language front end runs on this thread (see above): the
 * shell's builtins and its "shell" extended-builtin category are not its. */
bool vmFrontendHidesShellBuiltins(void);
/* Whether builtin `id` belongs to other languages than the running front end:
 * Pascal's Delete, Insert, Assigned, GetTickCount and Move, and CLike's and
 * Rea's strinsert and strdelete. The others keep those names for themselves. */
bool vmBuiltinHiddenFromFrontend(int id);
/* SizeOf(TypeName) in bytes, for the compiler to fold; false for no such type. */
bool pscalSizeOfTypeName(const char *type_name, long long *out_bytes);
long long pascalStandardTypeSize(const char *name);
bool pascalSetTypeSize(struct AST *set_type, long long *out_bytes);
/* The app's shell files its commands under the "shell" extended-builtin
 * category, in the one registry every front end shares; to a language that
 * category does not exist, as on a Mac or Linux, where only exsh registers
 * it. True for "shell" while a language runs (the ExtBuiltin* queries,
 * --dump-ext-builtins, the preprocessor's extended-builtin test). */
bool extBuiltinCategoryHiddenFromFrontend(const char *category);

/* Authoritative predicate: is this builtin effectful (touches the outside world,
 * is nondeterministic, or observes concurrent state)? Single source of truth for
 * effectfulness, shared by the Aether FX-001 gate and the builtin-introspection
 * metadata (builtins_json / builtin_info). Case-insensitive. */
bool pscalBuiltinNameIsEffectful(const char *name);

/* What a task_spawn / task_queue target name is: 1 a builtin that may run on a
 * worker thread, 0 a builtin that may not, -1 no builtin. Resolves the front
 * end's spelling first, as the spawn does (Aether's "dns_lookup" is the
 * engine's "dnslookup"). For the Aether front end's compile-time check. */
int pscalTaskTargetKind(const char *name);

/* VM 2.0 Phase 6: effect-class mask for the --deny sandbox and record/replay
 * (Docs/pscal_vm2_plan.md §6.3). Covers every builtin regardless of how it was
 * registered: core dispatch-table entries are classified by name (seeded from
 * the same data as pscalBuiltinNameIsEffectful); extra_vm_builtins entries use
 * the mask passed to registerVmBuiltin(), defaulting to FX_IO (conservative)
 * if the id is otherwise unknown. O(1) after first use — safe to call from
 * the hot CALL_BUILTIN/CALL_BUILTIN_PROC dispatch path. */
EffectMask getVmBuiltinEffectMaskById(int id);
EffectMask pscalBuiltinNameEffectMask(const char *name);

/* VM 2.0 Phase 7 follow-up: pscalBuiltinNameEffectMask()/
 * pscalBuiltinNameIsEffectful() above only classify the static ~130-name
 * table they carry -- blind to any builtin an ext_builtins category (or,
 * since Phase 7, a dlopen plugin) registers at runtime with its own
 * explicit effect mask via registerVmBuiltin(). A name-based compile-time
 * checker (Aether's FX-001 gate, the builtin-introspection JSON) that only
 * consults the static table would silently treat a plugin-provided
 * effectful builtin as pure. This is the comprehensive answer: resolves
 * `name` to its registry id (covering core dispatch-table AND
 * extra_vm_builtins/plugin ids alike) and returns getVmBuiltinEffectMaskById()
 * for it, falling back to the static classification only for a name that
 * isn't registered at all (called before registerAllBuiltins() has run, or
 * a genuine typo). Callers needing this should use it in place of
 * pscalBuiltinNameEffectMask()/pscalBuiltinNameIsEffectful(); those two stay
 * as the static-only primitive getVmBuiltinEffectMaskById() itself uses to
 * seed the core dispatch table's mask cache -- calling this function from
 * there would recurse. */
EffectMask pscalBuiltinNameEffectMaskLive(const char *name);

/* Optional hook for externally linked built-ins.  The weak
 * definition in builtin.c does nothing unless overridden. */
void registerExtendedBuiltins(void);

/* Runtime stdio stream accessors used by VM startup stream binding. */
FILE* pscalRuntimeVmStdin(void);
FILE* pscalRuntimeVmStdout(void);
FILE* pscalRuntimeVmStderr(void);
bool pscalRuntimeVmIsSharedFileStream(FILE* stream);
/* What a program prints to when it names no file: its own stream in the app, stdout elsewhere. */
FILE* pscalRuntimeVmOutput(void);
/* Writes out this thread's VM output. Empty where a process exit does it for us. */
void pscalRuntimeVmFlushOutput(void);
#if defined(PSCAL_TARGET_IOS)
/* What the program has read ahead of its redirected input goes back to the file, as at a process's exit. */
void pscalRuntimeVmGiveBackInput(void);
#endif
/* In the app a program's threads share its standard streams, which on a host are the process's. A thread's creator
 * shares them (NULL in a shell, whose threads get their own); the thread takes them, or they are dropped. */
void *pscalRuntimeVmShareStreams(void);
void pscalRuntimeVmTakeStreams(void *shared);
void pscalRuntimeVmDropStreams(void *shared);

/* VM-native general built-ins */
Value vmBuiltinInttostr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinLength(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinSizeof(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinAbs(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRound(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinOdd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinHalt(struct VM_s* vm, int arg_count, Value* args);
/* For a builtin that waits: true once a signal has ended the program, whose flags are then set. */
bool vmWaitMustUnwind(struct VM_s* vm);
Value vmBuiltinDelay(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinNew(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinNewObj(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDispose(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinExit(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinOrd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinInc(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDec(struct VM_s* vm, int arg_count, Value* args);
bool vmBuiltinIncDecFast(int arg_count, Value* args, bool is_dec);
bool vmIncDecValueFast(Value* target, const Value* amount, bool is_dec);
Value vmBuiltinLow(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinHigh(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinScreencols(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinScreenrows(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinSqr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinChr(struct VM_s* vm, int arg_count, Value* args);
Value pscalEnumNeighbour(Value member, int step);
bool pascalOrdinalTypeRange(AST *type, long long *first, long long *last, int depth);
Value vmBuiltinSucc(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinUpcase(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPos(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPrintf(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFprintf(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFflush(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFopen(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFclose(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFilesize(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCopy(struct VM_s* vm, int arg_count, Value* args);
char *pascalCharArrayText(const Value *v);
bool pascalStoreTextInCharArray(struct VM_s *vm, Value *target, const char *text, size_t len, bool view);
// Pascal's standard routines, seen only by Pascal (see vmBuiltinHiddenFromFrontend).
Value vmBuiltinPascalDelete(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalInsert(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalAssigned(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalGetTickCount(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalConcat(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinSeek(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFilePos(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFrac(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFormatField(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalEoln(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSeekEof(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSeekEoln(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalGetMem(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFreeMem(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSetTextBuf(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFileRead(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalMd5Into(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalLo(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalHi(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalHexStr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsfByte(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsfWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsfDWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsfQWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsrByte(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsrWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsrDWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBsrQWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRolByte(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRolWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRolDWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRolQWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRorByte(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRorWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRorDWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRorQWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSarShortInt(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSarSmallInt(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSarLongInt(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSarInt64(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalPopCnt(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSwapEndian(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalElementPointer(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalValueArray(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalToPointer(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalPointerValue(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalInteriorRefs(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalOverflowChecks(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalAddrOnePast(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCompareText(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCompareStr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalAnsiCompareText(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalAnsiCompareStr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSysErrorMessage(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalViewPointer(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFloatToStrF(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalShift(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalQArith(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRange(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRandSeed(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalMtRandom(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalMtRandomReal(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalOpenArrayValue(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCharsOfText(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIfThen(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFmtSettings(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalPCharToString(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrAlloc(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrCat(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrComp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrCopy(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrDispose(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrEnd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrIComp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrLComp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrLCopy(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrLIComp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrLen(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrLower(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrNew(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrPCopy(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrPos(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrScan(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalStrUpper(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalToPChar(struct VM_s* vm, int arg_count, Value* args);
/* A PChar's characters up to its #0, malloc'd ("" for nil); NULL with an
 * error raised when the pointer is not a PChar. */
char* pascalPCharToCString(struct VM_s* vm, const Value* p);
bool pascalValueIsPChar(const Value* p);
Value vmBuiltinPascalGetCurrentThreadId(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalWaitForThreadTerminate(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCloseThread(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalThreadSwitch(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalInterlockedIncrement(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalInterlockedDecrement(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalInterlockedExchange(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalInterlockedExchangeAdd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalInterlockedCompareExchange(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalBinStr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRunError(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalAssert(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalMove(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFillChar(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFillWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFillDWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFillQWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIndexByte(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIndexChar(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIndexChar0(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIndexWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIndexDWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIndexQWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCompareByte(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCompareChar(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCompareChar0(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCompareWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalCompareDWord(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalReallocMem(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalReadStr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalAtExit(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalArray(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRowPointer(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalExitDone(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFindNames(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalFileInfo(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalLocalSeconds(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalToOrdinal(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalPred(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalTryEnter(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalTryLeave(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRaiseCheck(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalRaiseUnwind(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReaThrow(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReaCaught(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReaThrown(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReaRethrow(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReaIndexFirst(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReaIndexLast(struct VM_s* vm, int arg_count, Value* args);
// CLike's and Rea's string insert/delete, seen only by those two.
Value vmBuiltinStrInsert(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinStrDelete(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinStringOfChar(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTrim(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinSetlength(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRealtostr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFormat(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFormatfloat(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinStr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinParamcount(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinParamstr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinWherex(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinWherey(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinGotoxy(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinKeypressed(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPollkeyany(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReadkey(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTextcolor(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTextbackground(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTextcolore(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTextbackgrounde(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinBoldtext(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinUnderlinetext(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinBlinktext(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinNormvideo(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinLowvideo(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinClrscr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinClreol(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinHidecursor(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShowcursor(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCursoroff(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCursoron(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDeline(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinInsline(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinInvertcolors(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinNormalcolors(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinBeep(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinSavecursor(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRestorecursor(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPushscreen(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPopscreen(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinHighvideo(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinGetenvint(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinValreal(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinWindow(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinQuitrequested(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReal(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinVMVersion(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinBytecodeVersion(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinWaitForThread(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadSpawnBuiltin(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadPoolSubmit(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadGetResult(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadGetStatus(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadSetName(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadLookup(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadPause(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadResume(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadCancel(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadStats(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinThreadStatsJson(struct VM_s* vm, int arg_count, Value* args);

/* VM 2.0 Phase 5a checkpoint 5a-i (Docs/pscal_vm2_plan.md Sec 6.1): TYPE_TASK builtins */
Value vmBuiltinTaskSpawn(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTaskAwait(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTaskDone(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTaskCancel(struct VM_s* vm, int arg_count, Value* args);

/* VM 2.0 Phase 5b checkpoint 5b-i (Docs/pscal_vm2_plan.md Sec 6.2): TYPE_CHANNEL builtins */
Value vmBuiltinChannelCreate(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinChannelSend(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinChannelReceive(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinChannelTrySend(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinChannelTryReceive(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinChannelClose(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinChannelIsClosed(struct VM_s* vm, int arg_count, Value* args);

/* Shell builtins */
Value vmBuiltinShellExec(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPipeline(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellArithmetic(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellAnd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellOr(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellSubshell(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellExecBody(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellHoldWords(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellTimeBegin(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellTimeEnd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellLoop(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellLoopEnd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellEnterCondition(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellLeaveCondition(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellLeaveConditionPreserve(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellIf(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellCase(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellCaseClause(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellCaseEnd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellDefineFunction(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellTest(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellDoubleBracket(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellCd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPwd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellDirs(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPushd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPopd(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellSource(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellEval(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellLet(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellExit(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellLogout(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellExecCommand(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellRead(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPrintf(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellBind(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellShift(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellSetenv(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellExport(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellUmask(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellUlimit(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellJobText(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellTimes(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellCommand(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellHash(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellEnable(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellUnset(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellUnsetenv(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellDeclare(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellReadonly(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellShopt(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellSet(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellTrap(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellLocal(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellBreak(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellContinue(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellAlias(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellUnalias(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellCaller(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellHistory(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellJobs(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellDisown(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellKill(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellFg(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellBg(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellWait(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellWaitForThread(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPs(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPsThreads(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellStdioInfo(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellBuiltin(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellColon(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellEcho(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellFalse(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellFinger(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellReturn(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellHelp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellType(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellWhich(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellGetopts(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellMapfile(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellTrue(struct VM_s* vm, int arg_count, Value* args);
#if defined(PSCAL_TAB_TITLE_SUPPORT)
Value vmBuiltinShellTabName(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellTabStartupCommand(struct VM_s* vm, int arg_count, Value* args);
#endif
#ifdef PSCAL_TARGET_IOS
Value vmBuiltinShellLs(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPascal(struct VM_s* vm, int arg_count, Value* args);
#ifdef BUILD_DASCAL
Value vmBuiltinShellDascal(struct VM_s* vm, int arg_count, Value* args);
#endif
Value vmBuiltinShellClike(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellRea(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellAether(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPscalVm(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPscalJson2bc(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellExshTool(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellGwin(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellResize(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellEditorDump(struct VM_s* vm, int arg_count, Value* args);
#ifdef BUILD_PSCALD
Value vmBuiltinShellPscald(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinShellPscalasm(struct VM_s* vm, int arg_count, Value* args);
#endif
#endif
Value vmHostShellLastStatus(struct VM_s* vm);
Value vmHostShellLoopAdvance(struct VM_s* vm);
Value vmHostShellLoopCheckCondition(struct VM_s* vm);
Value vmHostShellLoopExecuteBody(struct VM_s* vm);
Value vmHostShellLoopCheckBody(struct VM_s* vm);
Value vmHostShellLoopIsReady(struct VM_s* vm);
Value vmHostShellScopeIsReady(struct VM_s* vm);
Value vmHostShellPollJobs(struct VM_s* vm);
bool shellBuiltinTestFastEval(const char **argv, int argc, bool is_bracket, bool *out_result);
bool shellBuiltinArithmeticFastEval(const char *expression, int *out_status);
typedef enum {
    SHELL_TRAP_ACTION_DEFAULT,
    SHELL_TRAP_ACTION_IGNORE,
    SHELL_TRAP_ACTION_COMMAND
} ShellTrapAction;
bool shellRuntimeConsumeExitRequested(void);
size_t shellRuntimeRedirectScopeDepth(void);
void shellRuntimeUnwindRedirectScopes(size_t depth);
typedef struct {
    size_t loop_depth;
    size_t case_depth;
    int condition_depth;
} ShellDiscardBase;
bool shellRuntimeConsumeDiscard(void);
bool shellRuntimeReturnPending(void);
bool shellRuntimeDiscardStaysInText(void);
void shellRuntimeDiscardBase(ShellDiscardBase *out);
void shellRuntimeAbandonCommand(const ShellDiscardBase *base);
void shellRuntimeFinishChunk(struct VM_s *vm);
void *shellRuntimeSubstitutionTrapsPutAside(void);
void shellRuntimeSubstitutionTrapsBack(void *saved);
bool shellRuntimeAliasExpands(const char *name);
bool shellRuntimeSetParameters(char *const *values, int count);
bool shellRuntimeSetOption(const char *name, bool enable);
bool shellRuntimeOptionIsOn(const char *name);
bool shellRuntimeSetOptionLetter(char letter, bool enable);
bool shellRuntimeSetShopt(const char *name, bool enable);
void shellRuntimeSetCommandsFrom(char letter);
typedef struct {
    bool active;
    int saved_subshell_pid;
    int shell_task;
    bool was_shell_task;
    char *cwd;
    mode_t mask;
    char *pwd;
    char *oldpwd;
    size_t depth;
} ShellCwdScope;
void shellCwdScopeEnter(ShellCwdScope *scope);
void shellCwdScopeLeave(ShellCwdScope *scope);
int shellRuntimeLastStatus(void);
void shellRuntimeRecordHistory(const char *line);
void shellRuntimePromptLineRuns(bool runs);
char *shellRuntimePromptCommand(size_t index);
long shellRuntimeIgnoredEofs(void);
void shellRuntimeSetArg0(const char *name);
/* A prompt as it is shown: its escapes (\\w and the like), then what it expands. The caller frees it. */
char *shellRuntimeExpandPrompt(const char *text);
bool shellRuntimeUserName(uid_t uid, char *out, size_t out_len);
/* Expanded as between double quotes. The caller frees it. */
char *shellRuntimeExpandText(const char *text);
/* A variable that is not exported. */
void shellRuntimeSetVariable(const char *name, const char *value);
/* At the start: SHLVL goes up, and the options that SHELLOPTS and BASHOPTS name are on. */
void shellRuntimeTakeEnvironment(const char *invoked_as);
char *shellRuntimeTakeFunction(char **text);
bool shellRuntimePosixMode(void);
int shellGlyphWidth(const char *s, size_t max_len, size_t *out_bytes);
bool shellRuntimeExportFunction(const char *name);
bool shellTextLooksBinary(const char *text, size_t length, size_t most);
size_t shellDropNulls(char *text, size_t length);
const char *shellRuntimeGetArg0(void);
void shellRuntimeInitJobControl(void);
void shellRuntimeRestoreForeground(void);
void shellRuntimeJobsBeforePrompt(void);
void shellRuntimeInitSignals(void);
void shellRuntimeInitExports(void);
void *shellRuntimeProgramEnvEnter(void);
void shellRuntimeProgramEnvLeave(void *scope);
void shellRuntimeProcessPendingSignals(void);
bool shellRuntimeSignalWillEndShell(void);
/* A key for the prompt: read()'s result. -1 with EINTR if Ctrl-C was sent, or a signal that ends the shell. */
ssize_t shellRuntimeReadKey(int fd, unsigned char *key);
/* Whether Ctrl-C waits for this shell to act on it, which it does after the command it runs. */
bool shellRuntimeInterruptPending(void);
/* Whether `trap '' INT` has it do nothing. */
bool shellRuntimeInterruptIgnored(void);
/* Ctrl-C came as a key a command, or the prompt, read. */
void shellRuntimeNoteInterrupt(void);
/* At the prompt: what came while the shell waited there was not meant for the line that runs next. */
void shellRuntimeForgetInterrupt(void);
/* Whether Ctrl-C ended the line that ran, whatever its last command gave. Asked once. */
bool shellRuntimeTakeLineInterrupt(void);
bool shellRuntimeLineInterrupted(void);
bool shellRuntimeParseSignal(const char *text, int *out_signo);
bool shellRuntimeSignalName(int signo, bool include_prefix, char *buffer, size_t buffer_len);
bool shellRuntimeSetSignalTrap(int signo, ShellTrapAction action, const char *command);
bool shellRuntimeSetExitTrap(ShellTrapAction action, const char *command);
void shellRuntimeRefreshTrapEnabled(void);
bool shellRuntimeHasExitTrap(void);
void shellRuntimeRunExitTrap(void);
ShellTrapAction shellRuntimeGetSignalTrapAction(int signo);
void shellRuntimeRunSignalTrap(int signo);
void shellRuntimeEnterCondition(void);
void shellRuntimeLeaveCondition(void);
bool shellRuntimeEvaluatingCondition(void);
void shellRuntimeAbandonConditionEvaluation(void);
ShellRuntimeState *shellRuntimeCreateContext(void);
void shellRuntimeContextInheritLocals(ShellRuntimeState *ctx, size_t skip_top);
void shellRuntimeContextResetReturnScope(ShellRuntimeState *ctx);
void shellRuntimeContextSetTextDepth(ShellRuntimeState *ctx, int depth);
void shellRuntimeContextIsSubstitution(ShellRuntimeState *ctx);
void shellRuntimeContextStartedAsCommand(ShellRuntimeState *ctx);
ShellRuntimeState *shellRuntimeCurrentContext(void);
ShellRuntimeState *shellRuntimeActivateContext(ShellRuntimeState *ctx);
bool shellRuntimeCurrentBuiltinBackground(void);
void shellRuntimeDestroyContext(ShellRuntimeState *ctx);
void shellRuntimeRequestExit(void);
void shellRuntimePushScript(void);
void shellRuntimePopScript(void);
bool shellRuntimeIsOutermostScript(void);
bool shellRuntimeShouldDeferExit(struct VM_s* vm);
bool shellRuntimeMaybeRequestPendingExit(struct VM_s* vm);
const volatile bool *shellRuntimePendingExitFlag(void);
void shellRuntimeSetInteractive(bool interactive);
void shellRuntimeNoteIgnoredSignals(void);
bool shellRuntimeIsInteractive(void);
void shellRuntimeIsScript(void);
void shellRuntimeSetExitOnSignal(bool enabled);
bool shellRuntimeExitOnSignal(void);
size_t shellRuntimeHistoryCount(void);
void shellRuntimeEnsureStandardFds(void);
struct VM_s *shellSwapCurrentVm(struct VM_s *vm);
struct VM_s *shellOwnerVm(void);
void shellSetOwnerVm(struct VM_s *vm);
void shellRestoreCurrentVm(struct VM_s *vm);
void shellRuntimeSetLastStatus(int status);
void shellRuntimeSetLastStatusSticky(int status);
void shellRuntimeSetPromptStatus(int status);
void shellRuntimeIdsMayHaveChanged(void);
bool shellRuntimeChunkLeftStages(void);
struct VM_s *shellVmAcquire(void);
void shellVmRelease(struct VM_s *vm);
void shellRuntimeKeepLineState(ShellRuntimeState *line_ctx);
bool shellRuntimeHistoryGetEntry(size_t reverse_index, char **out_line);
bool shellRuntimeExpandHistoryReference(const char *input,
                                        char **out_line,
                                        bool *out_did_expand,
                                        char **out_error_token);
int shellRuntimeCurrentCommandLine(void);
int shellRuntimeCurrentCommandColumn(void);

/* VM-native file I/O */
Value vmBuiltinAssign(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReset(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRewrite(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinAppend(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinClose(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRename(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinErase(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRemovePath(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRenamePath(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinBlockread(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinBlockwrite(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRead(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinReadln(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinScanf(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCAlloc(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCTyped(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCFree(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCRealloc(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCMemcpy(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCMemset(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCMemcmp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCElement(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCPermute(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCText(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCSprintf(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCFopen(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCFile(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCFgets(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCFread(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCFwrite(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCNumber(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCReal(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCMath(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCClock(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCErrno(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCScan(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinWrite(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinEof(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinIoresult(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalIoCheck(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalSysUtilsOn(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalAnsiIndex(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPascalExcErrorCode(struct VM_s* vm, int arg_count, Value* args);
void vmPascalUnhandledException(struct VM_s* vm, const char* className, const char* message);

/* VM-native memory stream functions */
Value vmBuiltinMstreamcreate(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMstreamloadfromfile(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMstreamsavetofile(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMstreamfree(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMstreambuffer(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMstreamFromString(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMstreamAppendByte(struct VM_s* vm, int arg_count, Value* args);

/* VM-native math functions */
Value vmBuiltinSqrt(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinExp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinLn(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCos(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinSin(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTan(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinAtan2(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinArctan(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinArcsin(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinArccos(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCotan(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinPower(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinLog10(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinSinh(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCosh(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTanh(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMax(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinMin(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinClamp(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinFloor(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinCeil(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinTrunc(struct VM_s* vm, int arg_count, Value* args);

/* VM-native random functions */
Value vmBuiltinRandomize(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinRandom(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinVal(struct VM_s* vm, int arg_count, Value* args);

/* VM-native DOS/OS functions */
Value vmBuiltinDosGetenv(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinGetenv(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosExec(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosMkdir(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosRmdir(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosChdir(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosFindfirst(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosFindnext(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosGetdate(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosGettime(struct VM_s* vm, int arg_count, Value* args);
Value vmBuiltinDosGetfattr(struct VM_s* vm, int arg_count, Value* args);

int getBuiltinIDForCompiler(const char *name);

void registerBuiltinFunction(const char *name, ASTNodeType declType, const char* unit_context_name_param_for_addproc);
int isBuiltin(const char *name);
BuiltinRoutineType getBuiltinType(const char *name);

/* Register all built-in routines with the compiler/VM registry. */
void registerAllBuiltins(void);

/* Save and restore terminal state for the VM. */
/* PROGRAM is what is about to run; NULL takes the terminal out of line mode for any program. */
void vmInitTerminalState(struct BytecodeChunk_s *program);
/* A new run asks again whether stdout is a terminal (see vmBuiltinWrite). */
void vmResetStdoutFlushMode(void);
/* True when stdout is a terminal, which then sees each write when it is made. */
bool vmStdoutFlushEachWrite(void);
/* The formatter behind printf and fprintf (vm.c). `args` are the values after the format. */
long long vmPrintfTo(struct VM_s* vm, FILE* out, const char* fmt, const Value* args, int arg_count, bool escapes);

// Returns true if a SIGINT of the whole process was caught (a host's terminal), and clears any pending
// flag/pipe. In the app Ctrl-C waits on the task it was sent to instead.
bool pscalRuntimeConsumeSigint(void);
bool pscalRuntimeConsumeSigtstp(void);
void pscalRuntimeRequestSigint(void);
bool pscalRuntimeSigintPending(void);
bool pscalRuntimeSigtstpPending(void);
bool pscalRuntimeInterruptFlag(void);
void pscalRuntimeClearInterruptFlag(void);
int pscalRuntimeCurrentForegroundPgid(void);

/* Pause for ten seconds and require a key press before exit when running
 * interactively. */
void vmPauseBeforeExit(void);

/* Exit the VM after pausing and then restoring the terminal state. */
int vmExitWithCleanup(int status);

/* Prints what a front end holds back (vmSetHaltHook), cleans up and ends the process. */
void vmHaltProcess(int status);

/* fopen and fread for a program's files. Both can wait for ever, for a FIFO's other end or for input, and
 * are over, with errno EINTR, when the program or this thread of it is being ended (vmWaitBegin). */
FILE *vmOpenFile(struct VM_s *vm, const char *path, const char *mode);
size_t vmReadFile(struct VM_s *vm, void *into, size_t size, size_t count, FILE *stream);

#if !defined(PSCAL_TARGET_IOS)
/* The program is being ended although something of it was writing: what its streams still hold goes into the
 * pipes it has opened as far as there is room, and closing them doesn't wait for a reader. OUTPUT_TOO: the
 * same for standard output and error. A signal handler may call it. In the app vmWaitState says so to every
 * write. */
void vmLetGoOfPipes(bool output_too);
/* The end of that for standard output and error, which others may be writing to as well: what is left of
 * the text goes as far as there is room, and their writes wait again. */
void vmLeaveOutputPipes(void);
#endif

/* A function halt() calls before it exits, for the calling thread's run only;
 * NULL clears it. */
void vmSetHaltHook(void (*hook)(void));

#endif // BUILTIN_H
