// Translated programs (Docs/c_backend_scope.md): a chunk's bytecode written
// as C, compiled into a shared library and run in place of the dispatch
// loop. Desktop only: an iOS app may not load code it made.
//
// The generated C includes this header. Everything it calls back into the
// VM is declared here; a library built against one PSCAL binary carries that
// binary's build id and is refused by any other.
#ifndef PSCAL_VM_NATIVE_H
#define PSCAL_VM_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "vm/vm.h"

typedef InterpretResult (*PscalNativeMainFn)(VM* vm);

// The id a generated library must carry to be loaded by this binary.
const char* vmNativeBuildId(void);

// Writes the C for `chunk` (as it is before load-time fusion). False on a
// write error.
// `procedures` (may be NULL) resolves calls, so that only code the program
// can reach is translated; the rest runs in the VM.
bool vmNativeEmitC(BytecodeChunk* chunk, HashTable* procedures, FILE* out);

// Loads a library made by vmNativeEmitC for `chunk`; interpretBytecode then
// runs `chunk` from entry 0 through it. False (with the reason in err) if
// the library cannot be loaded or was built for another binary or program.
bool vmNativeAttachLibrary(BytecodeChunk* chunk, const char* path, char* err, size_t errlen);

// --native: emit, compile (cached by program and build), load. False, with a
// notice on stderr, if any step fails: the program then runs in the VM.
bool vmNativePrepare(BytecodeChunk* chunk, HashTable* procedures, bool verbose);

// --build: emits and compiles as vmNativePrepare does, without loading, and
// puts the library's path (in the native cache) in `path`. False, with the
// reason on stderr, if a step fails.
bool vmNativeBuildLibrary(BytecodeChunk* chunk, HashTable* procedures, bool verbose, char* path, size_t pathlen);

// A built executable's library (core/bundle.h): written to the native cache
// under the hash of its bytes, then loaded as vmNativeAttachLibrary does.
bool vmNativeAttachEmbedded(BytecodeChunk* chunk, const uint8_t* data, size_t len, char* err, size_t errlen);

// --- Called by generated code ---------------------------------------------
int pscalNativeStep(VM* vm, uint32_t pc);
int pscalNativeFused(VM* vm, uint8_t fop);
bool pscalNativeIntOp(uint8_t op, const Value* a, const Value* b, Value* out);
bool pscalNativeInlineScalar(VarType t);
bool pscalNativeElemLoadLocal(VM* vm, uint8_t slot);
bool pscalNativeElemLoadLocalConst(VM* vm, uint8_t slot, uint32_t flat);
bool pscalNativeGetLocal(VM* vm, uint8_t slot, bool ptr_ok);
int pscalNativeLocalNilTest(VM* vm, uint8_t slot, bool deref);
bool pscalNativeLocalPtrField(VM* vm, uint8_t slot, uint32_t field_pc);
void pscalNativeInitLocalPointer(VM* vm, uint8_t slot, uint16_t type_name_idx);
int pscalNativeLocalPtrFieldStore(VM* vm, uint8_t slot, uint32_t field_pc);
int pscalNativeCallBuiltinProc(VM* vm, uint32_t pc);
bool pscalNativeGetIndirect(VM* vm);
bool pscalNativeLocalDeref(VM* vm, uint8_t slot);
bool pscalNativeLocalDerefField(VM* vm, uint8_t slot, uint32_t field_pc);
int pscalNativeLocalDerefFieldStore(VM* vm, uint8_t slot, uint32_t field_pc);
bool pscalNativeLogicOp(uint8_t op, const Value* a, const Value* b, Value* out);
bool pscalNativeCharFromString(VM* vm);
bool pscalNativeLocalCharStore(VM* vm, uint8_t s_slot, uint8_t i_slot);
char* pscalNativeStrWritable(VM* vm, Value* cell);
int pscalNativeBinary(VM* vm, uint32_t pc);
Value pscalNativeCopyCell(Value* cell);
Value pscalNativeConstCopy(VM* vm, uint16_t idx);
bool pscalNativeIn(VM* vm);
InterpretResult pscalNativeLoadElementValue(VM* vm, uint8_t dimension_count);
InterpretResult pscalNativeGetFieldAddress(VM* vm, uint8_t field_name_idx);
Value* pscalNativeGlobalCell(VM* vm, int g);
bool pscalNativeToOrdinal(VM* vm);
bool pscalNativeBuiltinProfiling(void);
Value* pscalNativeArrayCellFromPtr(Value* pv);
bool pscalNativeElemStoreOk(struct AST* def, int t);
struct Symbol_s* pscalNativeRoutineSym(VM* vm, int pc);
int pscalNativeFieldIndex(VM* vm, Value* rec, int name_idx);
Value* pscalNativeRecordFromPtr(Value* pv);
void pscalNativeRecMake(VM* vm, Value* out, int name_idx, int nf, const char* const* names, const Value* vals);
Value* pscalNativeRefCell(Value* pv);
void pscalNativeRefSave(Value* dst, Value* c);
void pscalNativeArrSave(Value* dst, const Value* a);
bool pscalNativeIncDecOk(VM* vm, uint32_t call_pc);
void pscalNativeLocalArrMakeBytes(VM* vm, Value* dst, int lb, int n, int nm, const uint8_t* src);
void pscalNativeFlLeft(int routine, int pc);
bool pscalNativeSetHasTop(VM* vm);
bool pscalNativeSetHasCell(const Value* cell, long long ord);
bool pscalNativeSetInclude(Value* cell, long long ord);
Value* pscalNativeLocalArrMake(VM* vm, Value* dst, int lb, int n, int vt, int nm);

bool pscalNativeIncDecLocal(VM* vm, uint8_t slot, uint32_t call_pc);
int pscalNativeStoreThroughLocal(VM* vm, uint8_t slot, uint32_t pc);
int pscalNativeSetIndirect(VM* vm, uint32_t pc);
int pscalNativeCallHost(VM* vm, uint32_t pc);
bool pscalNativeConstElem(VM* vm, uint16_t idx, uint32_t flat);
int pscalNativeStoreGlobalAddr(VM* vm, int g, uint32_t pc);
bool pscalNativeIntOpV(uint8_t op, Value a, Value b, Value* out);
int pscalNativeStoreLocalAddr(VM* vm, uint8_t slot, uint32_t pc);
bool pscalNativeSetSingleton(VM* vm);
bool pscalNativeSetLocalRecord(VM* vm, uint8_t slot);
bool pscalNativeTypeDefault(VM* vm, uint8_t type, uint16_t type_name_idx);
bool pscalNativeAdjustLocal(VM* vm, uint8_t slot, int delta);
long pscalNativeCallUserProc(VM* vm, uint32_t pc);
// Where this thread entered pscal_native_main (its C stack's top for the
// translated code), or NULL. A translated routine calls another directly
// while less than PSCAL_NATIVE_STACK_BUDGET bytes below it are in use.
// _Thread_local, not PSCAL_THREAD_LOCAL (that is iOS-only).
extern _Thread_local char* pscal_native_stack_base;
// The lowest address they may do so at (pscalNativeStackLimit, set with the base).
extern _Thread_local char* pscal_native_stack_limit;
char* pscalNativeStackLimit(char* here);
int pscalNativeReturn(VM* vm);
int pscalNativeAttend(VM* vm);
int pscalNativeCallBuiltin(VM* vm, uint32_t pc);
int pscalNativeRunVm(VM* vm, const unsigned char* live);
int pscalNativeRunRange(VM* vm, uint32_t pc, uint32_t end);

#endif // PSCAL_VM_NATIVE_H
