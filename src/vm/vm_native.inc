// Translated programs: bytecode written as C (Docs/c_backend_scope.md).
// Included at the end of vm.c's first pass; vm_native.h is the interface.
//
// The C is one function with a label per instruction. Hot instructions get
// a fast path with their operands as constants, and the VM's fused forms
// run where the VM would fuse. Anything else (and any case a fast path does
// not take) runs as one VM instruction (pscalNativeStep, the second compile
// of the dispatch function), after which control goes to whatever
// instruction the VM left vm->ip at. So calls, returns, builtins and
// exceptions behave exactly as in the VM.
//
// Developer hooks: PSCAL_EMIT_C=<file.c> writes the C for the program about
// to run and exits; PSCAL_NATIVE_LIB=<lib> runs through that library;
// PSCAL_NATIVE_PROFILE=1 counts the instructions that took the one-
// instruction path.

#include "vm/vm_native.h"

#if defined(PSCAL_TARGET_IOS)
const char* vmNativeBuildId(void) { return "ios"; }
bool vmNativeEmitC(BytecodeChunk* chunk, HashTable* procedures, FILE* out) { (void)chunk; (void)procedures; (void)out; return false; }
bool vmNativeAttachLibrary(BytecodeChunk* chunk, const char* path, char* err, size_t errlen) {
    (void)chunk; (void)path;
    if (err && errlen) snprintf(err, errlen, "translated programs are not available on iOS");
    return false;
}
bool vmNativePrepare(BytecodeChunk* chunk, HashTable* procedures, bool verbose) { (void)chunk; (void)procedures; (void)verbose; return false; }
bool vmNativeBuildLibrary(BytecodeChunk* chunk, HashTable* procedures, bool verbose, char* path, size_t pathlen) {
    (void)chunk; (void)procedures; (void)verbose; (void)path; (void)pathlen;
    fprintf(stderr, "--build is not available in the iOS app\n");
    return false;
}
bool vmNativeAttachEmbedded(BytecodeChunk* chunk, const uint8_t* data, size_t len, char* err, size_t errlen) {
    (void)chunk; (void)data; (void)len;
    snprintf(err, errlen, "translated code cannot run in the iOS app");
    return false;
}
static void vmNativeLoad(BytecodeChunk* chunk) { (void)chunk; }
static void vmNativeEmit(BytecodeChunk* chunk, HashTable* procedures, const char* path) { (void)chunk; (void)procedures; (void)path; }
#else
#include <dlfcn.h>
#include <sys/stat.h>


static PSCAL_THREAD_LOCAL unsigned long* gNativeStepCounts;
static PSCAL_THREAD_LOCAL uint8_t* gNativeStepOps;
static PSCAL_THREAD_LOCAL int gNativeStepCountsLen;
static void vmNativeStepReport(void) {
    if (!gNativeStepCounts) return;
    unsigned long total = 0;
    for (int i = 0; i < gNativeStepCountsLen; i++) total += gNativeStepCounts[i];
    fprintf(stderr, "native steps: %lu\n", total);
    for (int k = 0; k < 25; k++) {
        int best = -1;
        for (int i = 0; i < gNativeStepCountsLen; i++)
            if (gNativeStepCounts[i] && (best < 0 || gNativeStepCounts[i] > gNativeStepCounts[best])) best = i;
        if (best < 0) break;
        uint8_t op = gNativeStepOps[best];
        fprintf(stderr, "  %6d %-26s %lu\n", best, op < OPCODE_COUNT ? kOpcodeNames[op] : "?", gNativeStepCounts[best]);
        gNativeStepCounts[best] = 0;
    }
}

// 0: the instruction ran; 1: runtime error; 2: the program ended.
int pscalNativeStep(VM* vm, uint32_t pc) {
    if (__builtin_expect(gNativeStepCounts != NULL, 0) && (int)pc < gNativeStepCountsLen) gNativeStepCounts[pc]++;
    vm->ip = vm->chunk->code + pc;
    vm->native_step = 1;
    vm->native_step_done = 0;
    InterpretResult r = vmInterpretStep(vm, vm->chunk, NULL, NULL, NULL, 0);
    vm->native_step = 0;
    if (r != INTERPRET_OK) return 1;
    return vm->native_step_done ? 0 : 2;
}

// Runs the fused handler for the run at vm->ip - 1 (the chunk keeps its
// unfused bytes; the handlers read operands only). VM_FUSED_* result.
int pscalNativeFused(VM* vm, uint8_t fop) {
    switch (fop) {
        case LOCAL_LOCAL_OP:         return vmFusedPushLocal(vm);
        case LOCAL_CONST_OP:         return vmFusedPushConst(vm);
        case LOCAL_CONST16_OP:       return vmFusedPushConst16(vm);
        case LOCAL_ONE_OP:           return vmFusedPushOne(vm);
        case LOCAL_IMM8_OP:          return vmFusedPushImm8(vm);
        case LOCAL_LOCAL_CMP_JUMP:   return vmFusedCmpJumpLocal(vm);
        case LOCAL_CONST_CMP_JUMP:   return vmFusedCmpJumpConst(vm);
        case LOCAL_CONST16_CMP_JUMP: return vmFusedCmpJumpConst16(vm);
        case LOCAL_ONE_CMP_JUMP:     return vmFusedCmpJumpOne(vm);
        case LOCAL_IMM8_CMP_JUMP:    return vmFusedCmpJumpImm8(vm);
        case LOCAL_LOCAL_OP_STORE:   return vmFusedOpStoreLocal(vm);
        case LOCAL_CONST_OP_STORE:   return vmFusedOpStoreConst(vm);
        case LOCAL_CONST16_OP_STORE: return vmFusedOpStoreConst16(vm);
        case LOCAL_ONE_OP_STORE:     return vmFusedOpStoreOne(vm);
        case LOCAL_IMM8_OP_STORE:    return vmFusedOpStoreImm8(vm);
        case STORE_LOCAL:            return vmFusedStoreLocal(vm, false);
        case DUP_STORE_LOCAL_POP:    return vmFusedStoreLocal(vm, true);
        case ELEMENT_LOAD_LOCAL:     return vmFusedElementLoadLocal(vm);
        case ELEMENT_LOAD_GLOBAL:    return vmFusedElementLoadGlobal(vm);
        case ELEMENT_STORE_LOCAL:    return vmFusedElementStoreLocal(vm);
        case ELEMENT_STORE_GLOBAL:   return vmFusedElementStoreGlobal(vm);
        case ELEMENT_LOAD_PTR:       return vmFusedElementLoadPtr(vm);
        case ELEMENT_STORE_PTR:      return vmFusedElementStorePtr(vm);
        case ELEMFIELD_LOAD_LOCAL:   return vmFusedElemFieldLoadLocal(vm);
        case ELEMFIELD_LOAD_GLOBAL:  return vmFusedElemFieldLoadGlobal(vm);
        case ELEMFIELD_LOAD_PTR:     return vmFusedElemFieldLoadPtr(vm);
        case ELEMFIELD_STORE_LOCAL:  return vmFusedElemFieldStoreLocal(vm);
        case ELEMFIELD_STORE_GLOBAL: return vmFusedElemFieldStoreGlobal(vm);
        case ELEMFIELD_STORE_PTR:    return vmFusedElemFieldStorePtr(vm);
        case ELEMFIELD_ADDR_LOCAL:   return vmFusedElemFieldAddrLocal(vm);
        case ELEMFIELD_ADDR_GLOBAL:  return vmFusedElemFieldAddrGlobal(vm);
        case ELEMFIELD_ADDR_PTR:     return vmFusedElemFieldAddrPtr(vm);
        case LOCAL_ADDR_LOAD:        return vmFusedLocalAddrLoad(vm);
        case RESET_LOCAL_CONST:      return vmFusedResetLocalConst(vm);
        case LOCAL_FIELD_LOAD:       return vmFusedLocalField(vm, false);
        case LOCAL_FIELD_STORE:      return vmFusedLocalField(vm, true);
        case FIELD_ELEM_LOAD_PTR:    return vmFusedFieldElemLoadPtr(vm);
        case FIELD_ELEM_STORE_PTR:   return vmFusedFieldElemStorePtr(vm);
        case FIELD_ELEM_LOAD_LOCAL:  return vmFusedFieldElemLoadLocal(vm);
        case FIELD_ELEM_STORE_LOCAL: return vmFusedFieldElemStoreLocal(vm);
        case CONST_ELEM_LOAD:        return vmFusedConstElemLoad(vm);
        case TOP_LOCAL_OP:           return vmFusedTopLocal(vm);
        case TOP_CONST_OP:           return vmFusedTopConst(vm);
        default:                     return VM_FUSED_UNFUSED;
    }
}

// [index] GET_LOCAL_ADDRESS s; LOAD_ELEMENT_VALUE 1: vmFusedConstElemLoad's
// rules with the array in a local. False: run it unfused.
bool pscalNativeElemLoadLocal(VM* vm, uint8_t slot) {
    if (pscalCellLocksNeeded() || vm->stackTop <= vm->stack) return false;
    Value* cell = &vm->frames[vm->frameCount - 1].slots[slot];
    if (VALUE_TYPE(*cell) != TYPE_ARRAY) return false;
    ArrayObj* arr = PSCAL_VALUE_PTR(*cell, ArrayObj);
    long long ord;
    if (!arr || arr->dimensions != 1 || !arr->lower_bounds || !arr->upper_bounds ||
        !tryValueToOrdinal(&vm->stackTop[-1], &ord) || ord < arr->lower_bounds[0] ||
        ord > arr->upper_bounds[0]) {
        return false;
    }
    int off = (int)(ord - arr->lower_bounds[0]);
    Value v;
    if (ARRAY_IS_PACKED(*cell)) {
        if (!AS_ARRAY_RAW(*cell)) return false;
        v = makeByte(AS_ARRAY_RAW(*cell)[off]);
    } else {
        if (!AS_ARRAY(*cell)) return false;
        v = vmCopyCellForStack(&AS_ARRAY(*cell)[off]);
    }
    VM_FREE_TEMP(&vm->stackTop[-1]);
    vm->stackTop[-1] = v;
    return true;
}

// GET_LOCAL_ADDRESS s; LOAD_ELEMENT_VALUE_CONST k: element k (flat) of the
// local array.
bool pscalNativeElemLoadLocalConst(VM* vm, uint8_t slot, uint32_t flat) {
    if (pscalCellLocksNeeded()) return false;
    Value* cell = &vm->frames[vm->frameCount - 1].slots[slot];
    if (VALUE_TYPE(*cell) != TYPE_ARRAY) return false;
    ArrayObj* arr = PSCAL_VALUE_PTR(*cell, ArrayObj);
    if (!arr || (long long)flat >= vmArrayElementTotal(arr)) return false;
    if (ARRAY_IS_PACKED(*cell)) {
        if (!AS_ARRAY_RAW(*cell)) return false;
        push(vm, makeByte(AS_ARRAY_RAW(*cell)[flat]));
    } else {
        if (!AS_ARRAY(*cell)) return false;
        push(vm, vmCopyCellForStack(&AS_ARRAY(*cell)[flat]));
    }
    return true;
}

// GET_LOCAL's copy of a cell that is not an inline scalar (a record, a
// string, a pointer). The unoptimised VM is left to the VM, and so is a
// pointer when !ptr_ok (one about to give a field's address, which the VM
// stores through without a copy).
bool pscalNativeGetLocal(VM* vm, uint8_t slot, bool ptr_ok) {
    Value* local = &vm->frames[vm->frameCount - 1].slots[slot];
    if ((!ptr_ok && VALUE_TYPE(*local) == TYPE_POINTER) || vm->opt_disabled) return false;
    push(vm, vmCopyCellForStack(local));
    return true;
}

// [v] GET_LOCAL p; GET_FIELD_ADDRESS f; SWAP; SET_INDIRECT with p a pointer
// local (p^.f := v), field op at field_pc: the store SET_INDIRECT makes
// through the field's address, without making the address. Only where that
// address would be a plain one: no variant overlay, p not holding an array,
// the field's type not a sentinel, no Pascal exception pending. 1 when
// stored, 0 with nothing done, -1 after an error.
static int pscalNativePtrCellFieldStore(VM* vm, Value* local, uint32_t field_pc) {
    if (vm->opt_disabled || vm->stackTop <= vm->stack) return 0;
    if (VALUE_TYPE(*local) != TYPE_POINTER) return 0;
    PointerObj* lpo = PSCAL_VALUE_PTR(*local, PointerObj);
    if (!lpo || lpo->retained_array || lpo->overlay_record) return 0;
    const uint8_t* at = vm->chunk->code + field_pc;
    bool wide = at[0] == GET_FIELD_ADDRESS16;
    uint16_t name_idx = wide ? (uint16_t)((at[1] << 8) | at[2]) : at[1];
    if (name_idx >= (uint16_t)vm->chunk->constants_count ||
        VALUE_TYPE(vm->chunk->constants[name_idx]) != TYPE_STRING) return 0;
    const char* field_name = AS_STRING(vm->chunk->constants[name_idx]);
    if (!field_name) return 0;
    bool invalid_type = false;
    Value* rec = resolveRecord(local, &invalid_type);
    if (invalid_type || !rec || VALUE_TYPE(*rec) != TYPE_RECORD) return 0;
    if (vmPasExceptionPending(vm)) return 0;
    valueEnsureUnique(rec);
    FieldValue* fv = vmFindRecordField(vm, rec, field_name, name_idx);
    if (!fv || fv->overlay_index || (fv->type_def && isPointerSentinel(fv->type_def))) return 0;
    vm->lastInstruction = (uint8_t*)at + (wide ? 4 : 3); // SET_INDIRECT
    Value v = pop(vm);
    // The field's declared type resolved once per type node (the fused
    // element store's memo), not looked up by name on every store.
    bool stored = fv->type_def
        ? vmStoreThroughAddressImpl(vm, fieldValueStorage(fv), fv->type_def, true, vmResolveTypeAliasMemo(fv->type_def), &v)
        : vmStoreThroughAddress(vm, fieldValueStorage(fv), fv->type_def, &v);
    freeValue(&v);
    return stored ? 1 : -1;
}

int pscalNativeLocalPtrFieldStore(VM* vm, uint8_t slot, uint32_t field_pc) {
    return pscalNativePtrCellFieldStore(vm, &vm->frames[vm->frameCount - 1].slots[slot], field_pc);
}

// The cell a plain pointer reaches, where GET_INDIRECT would push a copy of
// it: no view, overlay or array kept, a type that is not a sentinel, and a
// target that is set and not disposed. NULL for anything else, which the VM
// runs (and reports).
static Value* pscalNativePlainTarget(const Value* p) {
    if (VALUE_TYPE(*p) != TYPE_POINTER) return NULL;
    PointerObj* po = PSCAL_VALUE_PTR(*p, PointerObj);
    if (!po || po->overlay_record || po->retained_array || po->retained_string || po->view_type != TYPE_UNKNOWN) return NULL;
    if (po->base_type_node && isPointerSentinel(po->base_type_node)) return NULL;
    Value* target = po->address;
    if (!target || vmValueIsDisposed(target)) return NULL;
    return target;
}

// GET_LOCAL p [GET_INDIRECT]; CONSTANT nil; EQUAL or NOT_EQUAL (p = nil,
// or p^ = nil with p a var parameter holding a pointer): whether the
// pointer is nil, as the comparison's pointer case decides it, without the
// copy of the pointer GET_LOCAL or GET_INDIRECT would push. 1 or 0, or -1
// for anything else, which the VM runs.
int pscalNativeLocalNilTest(VM* vm, uint8_t slot, bool deref) {
    if (vm->opt_disabled) return -1;
    const Value* v = &vm->frames[vm->frameCount - 1].slots[slot];
    if (deref && !(v = pscalNativePlainTarget(v))) return -1;
    if (VALUE_TYPE(*v) == TYPE_NIL) return 1;
    if (VALUE_TYPE(*v) != TYPE_POINTER) return -1;
    return AS_POINTER(*v) == NULL ? 1 : 0;
}

// <v> GET_LOCAL p; SWAP; SET_INDIRECT at pc (p^ := v, p a var parameter or
// pointer local): for a plain pointer, SET_INDIRECT's own store through it,
// without copying the pointer to the stack. 0 when done, 1 after an error,
// 2 (nothing done) for any other pointer.
int pscalNativeStoreThroughLocal(VM* vm, uint8_t slot, uint32_t pc) {
    Value* p = &vm->frames[vm->frameCount - 1].slots[slot];
    Value* target = pscalNativePlainTarget(p);
    if (!target || vmPointerArrayViewType(p) || vm->stackTop <= vm->stack) return 2;
    vm->lastInstruction = vm->chunk->code + pc + 3;
    vm->ip = vm->chunk->code + pc + 4;
    Value v = pop(vm);
    if (vmPasExceptionPending(vm)) {
        freeValue(&v);
        return 0;
    }
    bool stored = vmStoreThroughAddress(vm, target, PTR_BASE_TYPE_NODE(*p), &v);
    freeValue(&v);
    return stored ? 0 : 1;
}

// SET_INDIRECT at pc (pointer below the value) for a plain pointer: the VM's
// store through it. 0 when done, 1 after an error, 2 (nothing done) for any
// other pointer.
int pscalNativeSetIndirect(VM* vm, uint32_t pc) {
    if (vm->stackTop - vm->stack < 2) return 2;
    Value* p = &vm->stackTop[-2];
    Value* target = pscalNativePlainTarget(p);
    if (!target || vmPointerArrayViewType(p)) return 2;
    vm->lastInstruction = vm->chunk->code + pc;
    vm->ip = vm->chunk->code + pc + 1;
    Value v = pop(vm);
    Value ptr = pop(vm);
    bool stored = true;
    if (!vmPasExceptionPending(vm)) stored = vmStoreThroughAddress(vm, target, PTR_BASE_TYPE_NODE(ptr), &v);
    freeValue(&v);
    freeValue(&ptr);
    return stored ? 0 : 1;
}

// GET_INDIRECT on a plain pointer: its target's copy in the pointer's place.
bool pscalNativeGetIndirect(VM* vm) {
    Value* target = pscalNativePlainTarget(&vm->stackTop[-1]);
    if (!target) return false;
    Value v = copyValueForStack(target);
    freeValue(&vm->stackTop[-1]);
    vm->stackTop[-1] = v;
    return true;
}

// GET_LOCAL p; GET_INDIRECT with p a plain pointer local: the target's copy,
// without copying the pointer.
bool pscalNativeLocalDeref(VM* vm, uint8_t slot) {
    if (vm->opt_disabled) return false;
    Value* target = pscalNativePlainTarget(&vm->frames[vm->frameCount - 1].slots[slot]);
    if (!target) return false;
    push(vm, copyValueForStack(target));
    return true;
}

// GET_LOCAL p; GET_INDIRECT; then a field read or store (p^^.f, p a var
// parameter holding a pointer): the field op on p's target cell, as the
// VM's fused form runs it on a local, without copying either pointer.
// The read: true when done. The store: 1, 0 (nothing done) or -1.
static bool pscalNativePtrCellField(VM* vm, Value* local, uint32_t field_pc);
bool pscalNativeLocalDerefField(VM* vm, uint8_t slot, uint32_t field_pc) {
    if (vm->opt_disabled) return false;
    Value* target = pscalNativePlainTarget(&vm->frames[vm->frameCount - 1].slots[slot]);
    return target && pscalNativePtrCellField(vm, target, field_pc);
}

int pscalNativeLocalDerefFieldStore(VM* vm, uint8_t slot, uint32_t field_pc) {
    if (vm->opt_disabled) return 0;
    Value* target = pscalNativePlainTarget(&vm->frames[vm->frameCount - 1].slots[slot]);
    return target ? pscalNativePtrCellFieldStore(vm, target, field_pc) : 0;
}

// AND, OR, XOR, SHL and SHR on two inline operands: the VM's cases (two
// Int32s, two Booleans, two integers of other types). False for anything
// the VM reports (a negative shift, mixed operands).
bool pscalNativeLogicOp(uint8_t op, const Value* a, const Value* b, Value* out) {
    VarType ta = VALUE_TYPE(*a), tb = VALUE_TYPE(*b);
    if (op == SHL || op == SHR) {
        if (ta == TYPE_INT32 && tb == TYPE_INT32) {
            long long ia = VAL_INT(*a), ib = VAL_INT(*b);
            if (ib < 0) return false;
            *out = pscalIntResultNarrow(vmShiftInt64(ia, ib, op == SHL, false));
            return true;
        }
        if (IS_INTLIKE(*a) && IS_INTLIKE(*b)) {
            long long ia = AS_INTEGER(*a), ib = AS_INTEGER(*b);
            if (ib < 0) return false;
            *out = pscalIntResultLike2(*a, *b, vmShiftInt64(ia, ib, op == SHL, ta == TYPE_UINT64));
            return true;
        }
        return false;
    }
    if (ta == TYPE_INT32 && tb == TYPE_INT32) {
        long long ia = VAL_INT(*a), ib = VAL_INT(*b);
        *out = makeInt(op == AND ? (ia & ib) : op == OR ? (ia | ib) : (ia ^ ib));
        return true;
    }
    if (ta == TYPE_BOOLEAN && tb == TYPE_BOOLEAN) {
        bool ba = AS_BOOLEAN(*a), bb = AS_BOOLEAN(*b);
        *out = makeBoolean(op == AND ? (ba && bb) : op == OR ? (ba || bb) : (ba ^ bb));
        return true;
    }
    if (IS_INTLIKE(*a) && IS_INTLIKE(*b)) {
        long long ia = AS_INTEGER(*a), ib = AS_INTEGER(*b);
        *out = pscalIntResultLike2(*a, *b, op == AND ? (ia & ib) : op == OR ? (ia | ib) : (ia ^ ib));
        return true;
    }
    return false;
}

// A byte string's character index, where the VM's would succeed without
// asking for the length (s[0] in Pascal): the offset, or -1 (the VM then
// runs it, and reports what is wrong).
static long pscalNativeCharOffset(VM* vm, const Value* idx, const char* str) {
    if (!isIntlikeType(VALUE_TYPE(*idx))) return -1;
    long long i = VAL_INT(*idx);
    long long off = vm->zeroBasedIndexing ? i : i - 1;
    if (off < 0 || off > INT_MAX) return -1;
    // In range when the string holds more than off characters: measured
    // only that far, not to its end (a scan over s[i] was quadratic).
    return strnlen(str, (size_t)off + 1) > (size_t)off ? (long)off : -1;
}

// GET_CHAR_FROM_STRING on a byte string: the character in place of the two
// operands.
bool pscalNativeCharFromString(VM* vm) {
    Value* base = &vm->stackTop[-2];
    if (VALUE_TYPE(*base) != TYPE_STRING) return false;
    const char* str = AS_STRING(*base) ? AS_STRING(*base) : "";
    long off = pscalNativeCharOffset(vm, &vm->stackTop[-1], str);
    if (off < 0) return false;
    Value ch = makeChar(str[off]);
    freeValue(base);
    *base = ch;
    vm->stackTop--;
    return true;
}

// [c] GET_LOCAL_ADDRESS s; GET_LOCAL i; GET_CHAR_ADDRESS; SWAP; SET_INDIRECT
// (s[i] := c) for a byte string local and a Char: the character written in
// place after the string is made unique, as the VM's character address and
// store come to. False, with nothing done, for anything else.
bool pscalNativeLocalCharStore(VM* vm, uint8_t s_slot, uint8_t i_slot) {
    // #0 is the VM's: a string cannot hold it, and the VM says so.
    if (vm->opt_disabled || vm->stackTop <= vm->stack || VALUE_TYPE(vm->stackTop[-1]) != TYPE_CHAR ||
        AS_CHAR(vm->stackTop[-1]) == 0) return false;
    Value* slots = vm->frames[vm->frameCount - 1].slots;
    Value* str_val = &slots[s_slot];
    if (VALUE_TYPE(*str_val) != TYPE_STRING || !AS_STRING(*str_val)) return false;
    if (vmPasExceptionPending(vm)) return false;
    long off = pscalNativeCharOffset(vm, &slots[i_slot], AS_STRING(*str_val));
    if (off < 0) return false;
    valueEnsureUnique(str_val);
    aetherTextCell(str_val);
    if (VALUE_TYPE(*str_val) != TYPE_STRING || !AS_STRING(*str_val)) return false;
    AS_STRING(*str_val)[off] = (char)AS_CHAR(vm->stackTop[-1]);
    vm->stackTop--;
    return true;
}

// A region's s[i] := c: the bytes of the byte string in `cell`, made its
// own (as the VM's character address makes it) to be written in place, or
// NULL where they cannot be (the VM then runs the store).
char* pscalNativeStrWritable(VM* vm, Value* cell) {
    if (vm->opt_disabled || vmPasExceptionPending(vm)) return NULL;
    if (VALUE_TYPE(*cell) != TYPE_STRING || !AS_STRING(*cell)) return NULL;
    valueEnsureUnique(cell);
    aetherTextCell(cell);
    if (VALUE_TYPE(*cell) != TYPE_STRING || !AS_STRING(*cell)) return NULL;
    return AS_STRING(*cell);
}

// ADD, SUBTRACT, MULTIPLY or DIVIDE at pc for operands translated code has
// no fast path for (sets, strings, mixed types): the VM's whole case
// (BINARY_OP), without a return to the VM. 0, 1 after its error, or 2 where
// it raised a Pascal exception a try catches (a real division by zero):
// the VM is at the handler then, not at the next instruction.
static InterpretResult vmNativeBinaryOp(VM* vm, uint8_t op) {
    switch (op) {
        case ADD:      BINARY_OP("+", ADD); break;
        case SUBTRACT: BINARY_OP("-", SUBTRACT); break;
        case MULTIPLY: BINARY_OP("*", MULTIPLY); break;
        case DIVIDE:   BINARY_OP("/", DIVIDE); break;
        default:       return INTERPRET_RUNTIME_ERROR;
    }
    return INTERPRET_OK;
}
int pscalNativeBinary(VM* vm, uint32_t pc) {
    vm->lastInstruction = vm->chunk->code + pc;
    vm->ip = vm->chunk->code + pc + 1;
    // BINARY_OP returns the VM's own result after an error it reported.
    if (vmNativeBinaryOp(vm, vm->chunk->code[pc]) != INTERPRET_OK) return 1;
    return vm->ip == vm->chunk->code + pc + 1 ? 0 : 2;
}

// GET_GSLOT's copy of a global that is not an inline scalar.
Value pscalNativeCopyCell(Value* cell) {
    return vmCopyCellForStack(cell);
}

// CONSTANT/CONSTANT16's copy of constant idx.
Value pscalNativeConstCopy(VM* vm, uint16_t idx) {
    return copyValueForStackUnlocked(&vm->chunk->constants[idx]);
}

// CONSTANT idx; LOAD_ELEMENT_VALUE_CONST flat with an array constant: the
// element's copy, without copying the whole array first.
bool pscalNativeConstElem(VM* vm, uint16_t idx, uint32_t flat) {
    const Value* c = &vm->chunk->constants[idx];
    if (VALUE_TYPE(*c) != TYPE_ARRAY || (long long)flat >= (long long)calculateArrayTotalSize(c)) return false;
    if (ARRAY_IS_PACKED(*c)) {
        if (!AS_ARRAY_RAW(*c)) return false;
        push(vm, makeByte(AS_ARRAY_RAW(*c)[flat]));
    } else {
        if (!AS_ARRAY(*c)) return false;
        push(vm, copyValueForStackUnlocked(&AS_ARRAY(*c)[flat]));
    }
    return true;
}

// <v> GET_LOCAL_ADDRESS s; SWAP; SET_INDIRECT at pc, for a value the
// inline case does not take: the VM's one-store form of the three, the
// value stored through the slot (with its conversions), or dropped while a
// Pascal exception is pending. 0, or 1 after an error.
int pscalNativeStoreLocalAddr(VM* vm, uint8_t slot, uint32_t pc) {
    vm->lastInstruction = vm->chunk->code + pc + 3;
    Value v = pop(vm);
    if (vmPasExceptionPending(vm)) {
        freeValue(&v);
        return 0;
    }
    bool stored = vmStoreThroughAddress(vm, &vm->frames[vm->frameCount - 1].slots[slot], NULL, &v);
    freeValue(&v);
    return stored ? 0 : 1;
}

// The CALL_BUILTIN_PROC at call_pc, when it is Inc or Dec with one
// argument, done on local slot: the VM's shortcut on the same storage. False,
// with nothing changed, for anything else.
bool pscalNativeIncDecLocal(VM* vm, uint8_t slot, uint32_t call_pc) {
    const uint8_t* at = vm->chunk->code + call_pc;
    if (vm->opt_disabled || gVmBuiltinProfileEnabled || at[5] != 1) return false;
    int kind = vmIncDecBuiltinKind(vm, (uint16_t)((at[1] << 8) | at[2]), (uint16_t)((at[3] << 8) | at[4]));
    if (!kind) return false;
    return vmIncDecValueFast(&vm->frames[vm->frameCount - 1].slots[slot], NULL, kind < 0);
}

// Whether the CALL_BUILTIN_PROC at call_pc is the VM's own Inc or Dec, as
// its shortcut would run it now (vmFuseLocalIncDec's test).
bool pscalNativeIncDecOk(VM* vm, uint32_t call_pc) {
    const uint8_t* at = vm->chunk->code + call_pc;
    if (vm->opt_disabled || gVmBuiltinProfileEnabled) return false;
    return vmIncDecBuiltinKind(vm, (uint16_t)((at[1] << 8) | at[2]), (uint16_t)((at[3] << 8) | at[4])) != 0;
}

// Whether builtin calls are being counted (--profile-builtins): typed
// regions, which do some builtins inline, then leave them to the VM.
bool pscalNativeBuiltinProfiling(void) {
    return gVmBuiltinProfileEnabled;
}

// The routine starting at pc (a frameless routine's frame, written on its
// way out).
static Symbol* vmNativeRoutineAt(HashTable* table, int pc, int depth);
Symbol* pscalNativeRoutineSym(VM* vm, int pc) {
    return vmNativeRoutineAt(vm->procedureTable, pc, 0);
}

// The index in its block of the field named by constant name_idx of the
// record at rec, found as vmFindRecordField finds it; -1 where none is or
// the record is not in one block.
int pscalNativeFieldIndex(VM* vm, Value* rec, int name_idx) {
    if (name_idx < 0 || name_idx >= vm->chunk->constants_count || VALUE_TYPE(vm->chunk->constants[name_idx]) != TYPE_STRING) return -1;
    const char* name = AS_STRING(vm->chunk->constants[name_idx]);
    if (!name || VALUE_TYPE(*rec) != TYPE_RECORD) return -1;
    RecordObj* ro = PSCAL_VALUE_PTR(*rec, RecordObj);
    FieldValue* f = vmFindRecordField(vm, rec, name, (uint32_t)name_idx);
    if (!ro || !f || ro->fields != ro->field_block || f < ro->field_block || f >= ro->field_block + ro->field_count) return -1;
    return (int)(f - ro->field_block);
}

// The record a pointer local points to (one hop, a Value), as
// resolveRecord finds it for a field access; NULL anywhere else.
Value* pscalNativeRecordFromPtr(Value* pv) {
    if (VALUE_TYPE(*pv) != TYPE_POINTER || vmPointerTargetIsNotValue(pv) || vmPointerToRawByte(pv)) return NULL;
    Value* cell = (Value*)AS_POINTER(*pv);
    if (!cell || vmValueIsDisposed(cell) || VALUE_TYPE(*cell) != TYPE_RECORD) return NULL;
    return cell;
}

// The array a pointer local (a var parameter) points to, as the VM's fused
// element access through a pointer finds it; NULL where that path would not
// run (the typed region then leaves the access to the ordinary C).
Value* pscalNativeArrayCellFromPtr(Value* pv) {
    if (VALUE_TYPE(*pv) != TYPE_POINTER || vmPointerTargetIsNotValue(pv) || vmPointerToRawByte(pv)) return NULL;
    Value* cell = (Value*)AS_POINTER(*pv);
    if (!cell || vmValueIsDisposed(cell) || VALUE_TYPE(*cell) != TYPE_ARRAY) return NULL;
    return cell;
}

// Whether a store of a `t` into an element of an array whose elements are
// declared `def` is the plain same-type store: the fused element store's
// conditions (vmFusedStoreScalarElement) and no reset by
// vmStoreThroughAddressImpl (the declared type is the element's).
bool pscalNativeElemStoreOk(AST* def, int t) {
    if (!def) return true;
    if (isPointerSentinel(def)) return false;
    AST* resolved = vmResolveTypeAliasMemo(def);
    if (resolved && resolved->type == AST_ARRAY_TYPE) return false;
    VarType dt = vmDeclaredVarTypeOfResolved(resolved);
    return dt == TYPE_VOID || dt == (VarType)t;
}

// __pascal_to_ordinal on two integers at the top of the stack: its result
// in their place.
bool pscalNativeToOrdinal(VM* vm) {
    Value* a = vm->stackTop - 2;
    if (!frontendHasMachineArithmetic() || gVmBuiltinProfileEnabled) return false;
    if (!isIntlikeType(VALUE_TYPE(a[0])) || !isIntlikeType(VALUE_TYPE(a[1]))) return false;
    Value r = vmBuiltinPascalToOrdinal(vm, 2, a);
    vm->stackTop -= 2;
    *vm->stackTop++ = r;
    return true;
}

// Global slot g's cell, or NULL when it has none (the VM reports that).
Value* pscalNativeGlobalCell(VM* vm, int g) {
    Symbol* sym = vm->chunk->global_slots[g].symbol;
    return (sym && sym->value) ? sym->value : NULL;
}

// <v> GET_GSLOT_ADDRESS g; SWAP; SET_INDIRECT at pc: the VM's one-store
// form. 0, or 1 after an error.
int pscalNativeStoreGlobalAddr(VM* vm, int g, uint32_t pc) {
    Value* cell = pscalNativeGlobalCell(vm, g);
    vm->lastInstruction = vm->chunk->code + pc + 4;
    vm->ip = vm->chunk->code + pc + 5;
    if (!cell) {
        const char* name = vm->chunk->global_slot_names ? vm->chunk->global_slot_names[g] : "?";
        runtimeError(vm, "Runtime Error: Global '%s' not found in symbol table.", name);
        return 1;
    }
    Value v = pop(vm);
    if (vmPasExceptionPending(vm)) {
        freeValue(&v);
        return 0;
    }
    bool stored = vmStoreThroughAddress(vm, cell, NULL, &v);
    freeValue(&v);
    return stored ? 0 : 1;
}

// MAKE_SET_SINGLETON of an ordinal: the set in its place.
bool pscalNativeSetSingleton(VM* vm) {
    long long ordinal = 0;
    if (!tryValueToOrdinal(&vm->stackTop[-1], &ordinal)) return false;
    Value set_value;
    if (!vmBuildSetFromOrdinal(&set_value, ordinal)) {
        freeValue(&set_value);
        return false;
    }
    freeValue(&vm->stackTop[-1]);
    vm->stackTop[-1] = set_value;
    return true;
}

// Before MAKE_SET_SINGLETON; ADD: whether the value on top is a member of
// the set below it, a set whose union with a set of its members is itself
// (setAlgebraBitsUtil's rule). Then the value is popped: the set is the sum.
bool pscalNativeSetHasTop(VM* vm) {
    if (vm->stackTop - vm->stack < 2 || VALUE_TYPE(vm->stackTop[-2]) != TYPE_SET) return false;
    SetObj* so = PSCAL_VALUE_PTR(vm->stackTop[-2], SetObj);
    long long ordinal = 0;
    if (!so || !tryValueToOrdinal(&vm->stackTop[-1], &ordinal) || ordinal < 0 || ordinal > 255) return false;
    if (pscalSetBitsState(so) != 1 || !pscalSetHasOrdinal(so, ordinal)) return false;
    freeValue(&vm->stackTop[-1]);
    vm->stackTop--;
    return true;
}

// Include(S, x) with S a set local (S := S + [x] stored through S's
// address): true where x is already a member, which leaves S as it is, as
// setUnion gives S itself back and the store puts it where it was. False,
// with nothing done, for the VM's own code to run.
bool pscalNativeSetHasCell(const Value* cell, long long ord) {
    if (VALUE_TYPE(*cell) != TYPE_SET || ord < 0 || ord > 255) return false;
    SetObj* so = PSCAL_VALUE_PTR(*cell, SetObj);
    return so && pscalSetBitsState(so) == 1 && pscalSetHasOrdinal(so, ord);
}

// Include(S, x) as pscalNativeSetHasCell, and also where x is not yet a
// member and S's set is S's alone: x appended to its list, as the union
// S + [x] lists S's members and then x, its bits kept with it. False, with
// nothing done, for the VM's own code to run.
bool pscalNativeSetInclude(Value* cell, long long ord) {
    if (VALUE_TYPE(*cell) != TYPE_SET || ord < 0 || ord > 255) return false;
    SetObj* so = PSCAL_VALUE_PTR(*cell, SetObj);
    if (!so || pscalSetBitsState(so) != 1) return false;
    if (pscalSetHasOrdinal(so, ord)) return true;
    if (atomic_load_explicit(&so->header.refcount, memory_order_acquire) != 1) return false;
    // An operation's result known by its bits: its list built first, as
    // any reader of the list builds it.
    pscalSetList(so);
    if (atomic_load_explicit(&so->bits_state, memory_order_acquire) >= 3 || pscalSetBitsState(so) != 1 ||
        so->set_size >= INT_MAX / 2) return false;
    if (so->set_size >= so->capacity && !pscalSetReserve(so, so->capacity < 8 ? 8 : so->capacity * 2)) return false;
    so->set_values[so->set_size++] = ord;
    uint64_t w = atomic_load_explicit(&so->bits[ord >> 6], memory_order_relaxed) | ((uint64_t)1 << (ord & 63));
    atomic_store_explicit(&so->bits_n, -1, memory_order_relaxed);
    atomic_store_explicit(&so->bits[ord >> 6], w, memory_order_relaxed);
    atomic_store_explicit(&so->bits_for, (const long long*)so->set_values, memory_order_relaxed);
    atomic_store_explicit(&so->bits_n, so->set_size, memory_order_relaxed);
    return true;
}

// IN with a set on the right: its answer in place of the two operands.
bool pscalNativeIn(VM* vm) {
    if (VALUE_TYPE(vm->stackTop[-1]) != TYPE_SET) return false;
    bool r = vmSetContains(&vm->stackTop[-1], &vm->stackTop[-2]);
    freeValue(&vm->stackTop[-2]);
    freeValue(&vm->stackTop[-1]);
    vm->stackTop[-2] = makeBoolean(r);
    vm->stackTop--;
    return true;
}

// INIT_LOCAL_POINTER, as the VM runs it.
void pscalNativeInitLocalPointer(VM* vm, uint8_t slot, uint16_t type_name_idx) {
    vmInitLocalPointer(vm, slot, type_name_idx);
}

// GET_LOCAL p; LOAD_FIELD_VALUE_BY_NAME f (the field op at field_pc) with p a
// pointer local: the VM's own fused read (vmFuseLocalPointerField), the
// field's value pushed without copying the pointer. False, with nothing
// done, when it does not apply.
static bool pscalNativePtrCellField(VM* vm, Value* local, uint32_t field_pc) {
    if (vm->opt_disabled) return false;
    if (VALUE_TYPE(*local) != TYPE_POINTER) return false;
    uint8_t* saved = vm->ip;
    vm->ip = vm->chunk->code + field_pc;
    if (vmFuseLocalPointerField(vm, local)) return true;
    vm->ip = saved;
    return false;
}

bool pscalNativeLocalPtrField(VM* vm, uint8_t slot, uint32_t field_pc) {
    return pscalNativePtrCellField(vm, &vm->frames[vm->frameCount - 1].slots[slot], field_pc);
}

// SET_LOCAL of a record into a record local or one reset to nil: its
// aggregate case, the source copied into the local's own storage, or else its
// last case, a copy replacing the cell. False, with nothing changed, for any
// other types.
bool pscalNativeSetLocalRecord(VM* vm, uint8_t slot) {
    Value* target = &vm->frames[vm->frameCount - 1].slots[slot];
    Value* src = &vm->stackTop[-1];
    // A pointer local: nil keeps its base type; a pointer takes SET_LOCAL's
    // last case (aggregates turn pointers down), the base type kept.
    if (VALUE_TYPE(*target) == TYPE_POINTER &&
        (VALUE_TYPE(*src) == TYPE_NIL || VALUE_TYPE(*src) == TYPE_POINTER)) {
        if (vmPasExceptionPending(vm)) return false;
        if (VALUE_TYPE(*src) == TYPE_NIL) {
            AS_POINTER(*target) = NULL;
        } else {
            Value replacement = makeCopyOfValue(src);
            replaceValueCell(target, replacement, PTR_BASE_TYPE_NODE(*target));
        }
        vm->stackTop--;
        freeValue(vm->stackTop);
        return true;
    }
    if ((VALUE_TYPE(*target) != TYPE_RECORD && VALUE_TYPE(*target) != TYPE_NIL) || VALUE_TYPE(*src) != TYPE_RECORD) return false;
    if (vmPasExceptionPending(vm)) return false;
    if (!valueAssignAggregateInPlace(target, src)) {
        // The cell taken over by a copy (a local just reset to nil, or a
        // record whose storage is shared): SET_LOCAL's last case.
        Value replacement = makeCopyOfValue(src);
        replaceValueCell(target, replacement, NULL);
    }
    vm->stackTop--;
    freeValue(vm->stackTop);
    return true;
}

// PUSH_TYPE_DEFAULT: a copy of the type's one prototype. False for anything
// the VM reports.
bool pscalNativeTypeDefault(VM* vm, uint8_t type, uint16_t type_name_idx) {
    if (type != TYPE_RECORD && type != TYPE_INTERFACE && type != TYPE_POINTER) return false;
    const Value* prototype = vmTypeDefaultPrototype(vm, (VarType)type, type_name_idx);
    if (!prototype) return false;
    push(vm, copyValueForStack(prototype));
    return true;
}

// A frameless routine's flat record back as a VM record: a copy of the type's
// default (constant name_idx names it, as PUSH_TYPE_DEFAULT's does), its
// fields names[] (interned) set to vals, into *out. Nil if there is none.
void pscalNativeRecMake(VM* vm, Value* out, int name_idx, int nf, const char* const* names, const Value* vals) {
    const Value* prototype = vmTypeDefaultPrototype(vm, TYPE_RECORD, (uint16_t)name_idx);
    Value r = prototype ? makeCopyOfValue(prototype) : makeNil();
    RecordObj* ro = VALUE_TYPE(r) == TYPE_RECORD ? PSCAL_VALUE_PTR(r, RecordObj) : NULL;
    for (int j = 0; ro && j < nf; j++) {
        FieldValue* fv = NULL;
        if (ro->fields == ro->field_block && (uint32_t)j < ro->field_count && ro->field_block[j].name == names[j]) {
            fv = &ro->field_block[j];
        } else {
            for (FieldValue* q = ro->fields; q; q = q->next) {
                if (q->name && strcasecmp(q->name, names[j]) == 0) { fv = q; break; }
            }
        }
        if (!fv) continue;
        Value* dst = fv->storage ? fv->storage : &fv->value;
        freeValue(dst);
        *dst = vals[j];
    }
    *out = r;
}

// A var parameter's argument as a frameless routine takes it: the cell a
// plain pointer reaches (a Value, set, not disposed; no view, overlay, array
// kept or sentinel type). NULL for anything else.
Value* pscalNativeRefCell(Value* pv) {
    Value* cell = pscalNativePlainTarget(pv);
    if (!cell || vmPointerTargetIsNotValue(pv) || vmPointerToRawByte(pv) || vmPointerArrayViewType(pv)) return NULL;
    return cell;
}

// A frameless routine's way out, a var parameter's slot (or a reference on
// its stack): c is the cell to point at, as GET_LOCAL_ADDRESS would; with
// bit 0 set, the Value that is the pointer the VM's call was given, copied
// as GET_LOCAL copies it unless dst is where it is.
void pscalNativeRefSave(Value* dst, Value* c) {
    if (!((uintptr_t)c & 1u)) { *dst = makePointer(c, NULL); return; }
    Value* orig = (Value*)((uintptr_t)c & ~(uintptr_t)1u);
    if (orig != dst) *dst = copyValueForStack(orig);
}

// The same for an array parameter by value: a is the Value holding it.
void pscalNativeArrSave(Value* dst, const Value* a) {
    if (a != dst) *dst = copyValueForStack(a);
}

// A frameless routine's local array for the VM: as INIT_LOCAL_ARRAY makes it
// (one dimension lb..lb+n-1, elements of type vt, the type named by constant
// nm). Its elements, for the caller to fill; NULL if they are not Values of
// that type.
Value* pscalNativeLocalArrMake(VM* vm, Value* dst, int lb, int n, int vt, int nm) {
    AST* def = NULL;
    if (nm >= 0 && nm < vm->chunk->constants_count) {
        Value v = vm->chunk->constants[nm];
        if (VALUE_TYPE(v) == TYPE_STRING && AS_STRING(v) && AS_STRING(v)[0] != '\0') def = vmLookupType(AS_STRING(v));
    }
    int lo = lb, hi = lb + n - 1;
    *dst = makeArrayND(1, &lo, &hi, (VarType)vt, def);
    if (VALUE_TYPE(*dst) != TYPE_ARRAY) return NULL;
    ArrayObj* a = PSCAL_VALUE_PTR(*dst, ArrayObj);
    if (!a || a->dimensions != 1 || a->is_packed || !a->elements) return NULL;
    for (int i = 0; i < n; i++) if (VALUE_TYPE(a->elements[i]) != (VarType)vt) return NULL;
    return a->elements;
}

void pscalNativeFlLeft(int routine, int pc) {
    fprintf(stderr, "fl: routine at %d left at %d\n", routine, pc);
}

// The same for an array of Byte, filled from src: packed, or Values.
void pscalNativeLocalArrMakeBytes(VM* vm, Value* dst, int lb, int n, int nm, const uint8_t* src) {
    AST* def = NULL;
    if (nm >= 0 && nm < vm->chunk->constants_count) {
        Value v = vm->chunk->constants[nm];
        if (VALUE_TYPE(v) == TYPE_STRING && AS_STRING(v) && AS_STRING(v)[0] != '\0') def = vmLookupType(AS_STRING(v));
    }
    int lo = lb, hi = lb + n - 1;
    *dst = makeArrayND(1, &lo, &hi, TYPE_BYTE, def);
    if (VALUE_TYPE(*dst) != TYPE_ARRAY) return;
    ArrayObj* a = PSCAL_VALUE_PTR(*dst, ArrayObj);
    if (!a || a->dimensions != 1 || !a->elements) return;
    if (a->is_packed) { memcpy(a->raw, src, (size_t)n); return; }
    for (int i = 0; i < n; i++) if (VALUE_TYPE(a->elements[i]) == TYPE_BYTE) SET_INT_VALUE(&a->elements[i], src[i]);
}

_Thread_local char* pscal_native_stack_base = NULL;
_Thread_local char* pscal_native_stack_limit = NULL;

#if defined(__linux__)
extern int pthread_getattr_np(pthread_t, pthread_attr_t*);
#endif
// The lowest address translated routines may call each other at, for a
// thread whose translated code is entered at `here`: a quarter of the
// stack's room (256 KB at least) stays for what they call, and 128 KB of
// calls where the stack's bounds are not known or it is that small.
char* pscalNativeStackLimit(char* here) {
    size_t budget = 131072u;
    char* lo = NULL;
    if (!getenv("PSCAL_NATIVE_NO_STACK_ROOM")) {
#if defined(__APPLE__)
        pthread_t t = pthread_self();
        char* top = (char*)pthread_get_stackaddr_np(t);
        size_t sz = pthread_get_stacksize_np(t);
        if (top && sz && (size_t)(top - (char*)0) > sz) lo = top - sz;
#elif defined(__linux__)
        pthread_attr_t a;
        if (pthread_getattr_np(pthread_self(), &a) == 0) {
            void* addr = NULL;
            size_t sz = 0;
            if (pthread_attr_getstack(&a, &addr, &sz) == 0 && addr && sz) lo = (char*)addr;
            pthread_attr_destroy(&a);
        }
#endif
    }
    if (lo && here > lo) {
        size_t room = (size_t)(here - lo);
        size_t reserve = room / 4 < 262144u ? 262144u : room / 4;
        if (room > reserve + budget) budget = room - reserve;
        if (budget > (size_t)64 << 20) budget = (size_t)64 << 20;
    }
    return (size_t)(here - (char*)0) > budget ? here - budget : (char*)0;
}

// CALL_USER_PROC at pc: the routine's address, or -1 after an error.
long pscalNativeCallUserProc(VM* vm, uint32_t pc) {
    uint8_t* at = vm->chunk->code + pc;
    if (!vmEnsureFrameCapacity(vm)) {
        // Reported where the VM reports it: at the call, its operands unread.
        vm->lastInstruction = at;
        vm->ip = at + 1;
        runtimeError(vm, "VM Error: Call stack overflow.");
        return -1;
    }
    vm->lastInstruction = at;
    vm->ip = at + 4;
    size_t target = 0;
    if (!vmCallUserProcAt(vm, pc, (uint16_t)((at[1] << 8) | at[2]), at[3], at + 4, &target)) return -1;
    vm->ip = vm->chunk->code + target;
    return (long)target;
}

// The VM's loop-top checks alone (signals, Halt, a thread told to stop):
// 0 to go on at vm->ip, 1 after an error, 2 when the program ended.
int pscalNativeAttend(VM* vm) {
    vm->native_step = 2;
    vm->native_step_done = 0;
    InterpretResult r = vmInterpretStep(vm, vm->chunk, NULL, NULL, NULL, 0);
    vm->native_step = 0;
    if (r != INTERPRET_OK) return 1;
    return vm->native_step_done ? 0 : 2;
}

// Whether the program is a shell script, whose failed commands end it under
// set -e and run its ERR trap. Set when the library is loaded.
static PSCAL_THREAD_LOCAL bool gPscalNativeShell;

// After a call that may have run a command: 0 to go on at vm->ip, 1 after an
// error, 2 when the program ended. A command that failed leaves an exit
// pending, which the shell takes back or carries out between the
// instructions that follow: the VM runs those, until it is settled.
static int nativeAfterShellCall(VM* vm) {
    const volatile bool* pending = shellRuntimePendingExitFlag();
    if (!pending || !*pending) return 0;
    vm->native_step = 5;
    vm->native_step_done = 0;
    InterpretResult r = vmInterpretStep(vm, vm->chunk, NULL, NULL, NULL, 0);
    vm->native_step = 0;
    if (r != INTERPRET_OK) return 1;
    return vm->native_step_done ? 0 : 2;
}

// CALL_BUILTIN: 0 to go on at vm->ip, 1 after an error, 2 when the program
// ended.
int pscalNativeCallBuiltin(VM* vm, uint32_t pc) {
    uint8_t* at = vm->chunk->code + pc;
    vm->lastInstruction = at;
    vm->ip = at + 4;
    bool halted = false;
    InterpretResult r = vmCallBuiltinOp(vm, (uint16_t)((at[1] << 8) | at[2]), at[3], &halted);
    if (r != INTERPRET_OK) return 1;
    if (halted) return 2;
    return gPscalNativeShell ? nativeAfterShellCall(vm) : 0;
}

// CALL_BUILTIN_PROC: 0 to go on at vm->ip, 1 after an error, 2 when the
// program ended. The VM's Inc/Dec shortcut first, under its conditions.
int pscalNativeCallBuiltinProc(VM* vm, uint32_t pc) {
    uint8_t* at = vm->chunk->code + pc;
    vm->lastInstruction = at;
    vm->ip = at + 6;
    uint16_t builtin_id = (uint16_t)((at[1] << 8) | at[2]);
    uint16_t name_const_idx = (uint16_t)((at[3] << 8) | at[4]);
    uint8_t arg_count = at[5];
    if (!vm->opt_disabled && !gVmBuiltinProfileEnabled && (arg_count == 1 || arg_count == 2) &&
        vm->stackTop - vm->stack >= arg_count) {
        Value* args = vm->stackTop - arg_count;
        bool wide = false;
        for (int i = 0; i < arg_count; i++) wide |= VALUE_TYPE(args[i]) == TYPE_WIDECHAR;
        int kind = wide ? 0 : vmIncDecBuiltinKind(vm, builtin_id, name_const_idx);
        if (kind && vmBuiltinIncDecFast(arg_count, args, kind < 0)) {
            vm->stackTop -= arg_count;
            for (int i = 0; i < arg_count; i++) freeValue(&args[i]);
            return 0;
        }
    }
    bool halted = false;
    InterpretResult r = vmCallBuiltinProcOp(vm, builtin_id, name_const_idx, arg_count, &halted);
    if (r != INTERPRET_OK) return 1;
    if (halted) return 2;
    return gPscalNativeShell ? nativeAfterShellCall(vm) : 0;
}

// CALL_HOST at pc: the VM's case (exsh's commands and expansions are host
// functions). 0 when done, 1 after an error, 2 when the program ended, 3
// (nothing done) for an id the VM must report.
int pscalNativeCallHost(VM* vm, uint32_t pc) {
    uint8_t* at = vm->chunk->code + pc;
    HostFunctionID id = (HostFunctionID)at[1];
    if (id >= HOST_FN_COUNT || vm->host_functions[id] == NULL) return 3;
    vm->lastInstruction = at;
    vm->ip = at + 2;
    Value result = vm->host_functions[id](vm);
    if (vm->abort_requested) {
        freeValue(&result);
        return 1;
    }
    push(vm, result);
    return gPscalNativeShell ? nativeAfterShellCall(vm) : 0;
}

// Code the translated program does not have: run the VM (the step compile,
// unfused) until control reaches an instruction it has. 0 to go on at
// vm->ip, 1 after an error, 2 when the program ended.
int pscalNativeRunVm(VM* vm, const unsigned char* live) {
    gNativeLiveMap = live;
    vm->native_step = 3;
    vm->native_step_done = 0;
    InterpretResult r = vmInterpretStep(vm, vm->chunk, NULL, NULL, NULL, 0);
    vm->native_step = 0;
    if (r != INTERPRET_OK) return 1;
    return vm->native_step_done ? 0 : 2;
}

// Run the VM from pc until control leaves [pc, end): 0 to go on at vm->ip,
// 1 after an error, 2 when the program ended.
int pscalNativeRunRange(VM* vm, uint32_t pc, uint32_t end) {
    if (__builtin_expect(gNativeStepCounts != NULL, 0) && (int)pc < gNativeStepCountsLen) gNativeStepCounts[pc]++;
    vm->ip = vm->chunk->code + pc;
    gNativeRunLo = pc;
    gNativeRunHi = end;
    vm->native_step = 4;
    vm->native_step_done = 0;
    InterpretResult r = vmInterpretStep(vm, vm->chunk, NULL, NULL, NULL, 0);
    vm->native_step = 0;
    if (r != INTERPRET_OK) return 1;
    return vm->native_step_done ? 0 : 2;
}

// RETURN / EXIT: 0 to go on at vm->ip, 1 after an error, 2 when the program ended.
int pscalNativeReturn(VM* vm) {
    // returnFromCall's common case inline: a caller to return to, no
    // captures, closure or owned upvalues, a result (if any) already of the
    // declared type, and nothing below it that needs freeing.
    if (vm->frameCount > 1 && !vmCapturesToClose(vm)) {
        CallFrame* fr = &vm->frames[vm->frameCount - 1];
        Symbol* fs = fr->function_symbol;
        if (fs && !fr->closureEnv && !fr->owns_upvalues && !fr->discard_result_on_return &&
            vm->stackTop > fr->slots) {
            bool has = fs->type != TYPE_VOID;
            Value* end = has ? vm->stackTop - 1 : vm->stackTop;
            if (!has || VALUE_TYPE(*end) == fs->type) {
                bool plain = true;
                for (Value* sl = fr->slots; sl < end; sl++) {
                    if (!vmTypeIsInlineScalar(VALUE_TYPE(*sl))) { plain = false; break; }
                }
                if (plain) {
                    Value r = has ? *end : makeVoid();
                    vm->ip = fr->return_address;
                    vm->stackTop = fr->slots;
                    fr->slotCount = 0;
                    vm->frameCount--;
                    if (has) *vm->stackTop++ = r;
                    return 0;
                }
            }
        }
    }
    bool halted = false;
    if (returnFromCall(vm, &halted) != INTERPRET_OK) return 1;
    return halted ? 2 : 0;
}

bool pscalNativeAdjustLocal(VM* vm, uint8_t slot, int delta) {
    return adjustLocalByDelta(vm, &vm->frames[vm->frameCount - 1].slots[slot], delta,
                              delta > 0 ? "INC_LOCAL" : "DEC_LOCAL");
}

bool pscalNativeIntOp(uint8_t op, const Value* a, const Value* b, Value* out);

// pscalNativeIntOp with its operands by value (in registers), so a caller's
// level-2 locals need no address.
bool pscalNativeIntOpV(uint8_t op, Value a, Value b, Value* out) {
    return pscalNativeIntOp(op, &a, &b, out);
}

bool pscalNativeIntOp(uint8_t op, const Value* a, const Value* b, Value* out) {
    if (vmFusedIntOp(op, a, b, out)) return true;
    // BINARY_OP's Single case (Pascal, CLike): a Single with a Single or an integer
    // is a Single, the integer converted first. A zero divisor is left to
    // the VM, which reports it.
    VarType ta = VALUE_TYPE(*a), tb = VALUE_TYPE(*b);
    if ((ta == TYPE_FLOAT || tb == TYPE_FLOAT) &&
        (ta == TYPE_FLOAT || isIntegerFamilyType(ta)) && (tb == TYPE_FLOAT || isIntegerFamilyType(tb)) &&
        (op == ADD || op == SUBTRACT || op == MULTIPLY || op == DIVIDE) && frontendHasMachineArithmetic()) {
        float fa = ta == TYPE_FLOAT ? (float)VAL_REAL64(*a) : (float)asLd(*a);
        float fb = tb == TYPE_FLOAT ? (float)VAL_REAL64(*b) : (float)asLd(*b);
        switch (op) {
            case ADD:      *out = makeFloat(fa + fb); return true;
            case SUBTRACT: *out = makeFloat(fa - fb); return true;
            case MULTIPLY: *out = makeFloat(fa * fb); return true;
            default:
                if (fb == 0.0f) return false;
                *out = makeFloat(fa / fb);
                return true;
        }
    }
    return false;
}

bool pscalNativeInlineScalar(VarType t) {
    return vmTypeIsInlineScalar(t);
}

const char* vmNativeBuildId(void) {
    // Rebuilt with vm.c, which every header that shapes the VM's structures
    // reaches; the sizes catch a library from a differently configured build.
    static char id[160];
    if (!id[0]) {
        snprintf(id, sizeof(id), "pscal-native-1 %s %s VM%zu F%zu C%zu V%zu", __DATE__, __TIME__,
                 sizeof(VM), sizeof(CallFrame), sizeof(BytecodeChunk), sizeof(Value));
    }
    return id;
}

static uint64_t vmNativeProgramHash(const BytecodeChunk* chunk) {
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < chunk->count; i++) { h ^= chunk->code[i]; h *= 1099511628211ULL; }
    for (int i = 0; i < chunk->constants_count; i++) { h ^= (uint64_t)VALUE_TYPE(chunk->constants[i]) + 0x100; h *= 1099511628211ULL; }
    h ^= (uint64_t)chunk->global_pas_exc_pending_slot + 7; h *= 1099511628211ULL;
    const char* id = vmNativeBuildId();
    for (const char* p = id; *p; p++) { h ^= (uint8_t)*p; h *= 1099511628211ULL; }
    return h;
}

bool vmNativeAttachLibrary(BytecodeChunk* chunk, const char* path, char* err, size_t errlen) {
    void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        snprintf(err, errlen, "%s", dlerror());
        return false;
    }
    const char* const* build_id = (const char* const*)dlsym(h, "pscal_native_build_id");
    const uint64_t* prog_hash = (const uint64_t*)dlsym(h, "pscal_native_program_hash");
    PscalNativeMainFn fn = (PscalNativeMainFn)dlsym(h, "pscal_native_main");
    if (!build_id || !prog_hash || !fn) {
        snprintf(err, errlen, "%s is not a translated PSCAL program", path);
        dlclose(h);
        return false;
    }
    if (strcmp(*build_id, vmNativeBuildId()) != 0) {
        snprintf(err, errlen, "%s was built for another PSCAL binary", path);
        dlclose(h);
        return false;
    }
    if (*prog_hash != vmNativeProgramHash(chunk)) {
        snprintf(err, errlen, "%s was built for another program", path);
        dlclose(h);
        return false;
    }
    gPscalNativeMain = fn;
    gPscalNativeChunk = chunk;
    gPscalNativeShell = frontendIsShell();
    if (getenv("PSCAL_NATIVE_PROFILE")) {
        gNativeStepCountsLen = chunk->count;
        gNativeStepCounts = calloc((size_t)chunk->count, sizeof(unsigned long));
        gNativeStepOps = malloc((size_t)chunk->count);
        if (gNativeStepCounts && gNativeStepOps) {
            memcpy(gNativeStepOps, chunk->code, (size_t)chunk->count);
            atexit(vmNativeStepReport);
        }
    }
    return true;
}

static void vmNativeLoad(BytecodeChunk* chunk) {
    static PSCAL_THREAD_LOCAL bool tried = false;
    if (tried || gPscalNativeMain) return;
    tried = true;
    const char* lib = getenv("PSCAL_NATIVE_LIB");
    if (!lib || !*lib) return;
    char err[512];
    if (!vmNativeAttachLibrary(chunk, lib, err, sizeof(err))) {
        fprintf(stderr, "PSCAL_NATIVE_LIB: %s\n", err);
    }
}

static bool vmNativeIsScalarConst(const Value* v) {
    VarType t = VALUE_TYPE(*v);
    return t == TYPE_INT32 || t == TYPE_INT64 || t == TYPE_DOUBLE || t == TYPE_BOOLEAN ||
           t == TYPE_CHAR || t == TYPE_BYTE || t == TYPE_WORD || t == TYPE_UINT32 ||
           t == TYPE_UINT64 || t == TYPE_INT8 || t == TYPE_UINT8 || t == TYPE_INT16 ||
           t == TYPE_UINT16 || t == TYPE_FLOAT || t == TYPE_NIL;
}

static int32_t vmNativeRel32(const uint8_t* p) {
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}

static const char* vmNativeCmpOp(uint8_t op) {
    switch (op) {
        case EQUAL: return "==";
        case NOT_EQUAL: return "!=";
        case GREATER: return ">";
        case GREATER_EQUAL: return ">=";
        case LESS: return "<";
        case LESS_EQUAL: return "<=";
        default: return NULL;
    }
}

// The code offset a CALL_USER_PROC at pc calls, or -1 (looked up as the
// disassembler does; the VM's own lookup may find more).
// How many routines a name stands for, the global one and those nested in
// any routine (the same Symbol reached twice counts once; 3 means "more
// than two").
static int vmNativeNameDefs(HashTable* table, const char* lower, Symbol** first, int depth) {
    if (!table || depth > 32) return 0;
    int n = 0;
    Symbol* here = resolveSymbolAlias(hashTableLookup(table, lower));
    if (here && here->is_defined) {
        if (!*first) { *first = here; n = 1; }
        else if (*first != here) n = 1;
    }
    for (int i = 0; i < HASHTABLE_SIZE && n < 3; ++i) {
        for (Symbol* entry = table->buckets[i]; entry && n < 3; entry = entry->next) {
            if (entry->type_def && entry->type_def->symbol_table)
                n += vmNativeNameDefs((HashTable*)entry->type_def->symbol_table, lower, first, depth + 1);
        }
    }
    return n;
}

// The routine the CALL_USER_PROC at pc calls, where that can be told before
// the program runs: the global routine of that name when no routine nested
// anywhere has the name too. The VM resolves a call lexically (routines
// nested in the caller first, vmResolveUserProc); a name with more than one
// routine is left to it, at run time. Kept per name for one translation.
static PSCAL_THREAD_LOCAL struct { const BytecodeChunk* chunk; uint32_t gen; Symbol* sym; } sNativeCallMemo[512];
static PSCAL_THREAD_LOCAL uint32_t sNativeCallMemoGen = 1;
static Symbol* vmNativeCallSymbol(BytecodeChunk* chunk, HashTable* procedures, int pc) {
    if (!procedures) return NULL;
    uint16_t k = (uint16_t)((chunk->code[pc + 1] << 8) | chunk->code[pc + 2]);
    if (k >= chunk->constants_count || VALUE_TYPE(chunk->constants[k]) != TYPE_STRING) return NULL;
    if (k < 512 && sNativeCallMemo[k].chunk == chunk && sNativeCallMemo[k].gen == sNativeCallMemoGen) return sNativeCallMemo[k].sym;
    const char* name = AS_STRING(chunk->constants[k]);
    if (!name || !*name) return NULL;
    char lower[MAX_SYMBOL_LENGTH + 1];
    strncpy(lower, name, MAX_SYMBOL_LENGTH);
    lower[MAX_SYMBOL_LENGTH] = '\0';
    toLowerString(lower);
    Symbol* sym = resolveSymbolAlias(hashTableLookup(procedures, lower));
    if (sym && !sym->is_defined) sym = NULL;
    if (sym) {
        Symbol* first = NULL;
        if (vmNativeNameDefs(procedures, lower, &first, 0) != 1 || first != sym) sym = NULL;
    }
    if (k < 512) { sNativeCallMemo[k].chunk = chunk; sNativeCallMemo[k].gen = sNativeCallMemoGen; sNativeCallMemo[k].sym = sym; }
    return sym;
}

static int vmNativeCallTarget(BytecodeChunk* chunk, HashTable* procedures, int pc) {
    Symbol* sym = vmNativeCallSymbol(chunk, procedures, pc);
    return sym ? sym->bytecode_address : -1;
}

// The global routine of the name the CALL_USER_PROC at pc gives, whether or
// not the call reaches that one: for what code is worth translating.
static int vmNativeCallGlobalDef(BytecodeChunk* chunk, HashTable* procedures, int pc) {
    if (!procedures) return -1;
    uint16_t k = (uint16_t)((chunk->code[pc + 1] << 8) | chunk->code[pc + 2]);
    if (k >= chunk->constants_count || VALUE_TYPE(chunk->constants[k]) != TYPE_STRING) return -1;
    const char* name = AS_STRING(chunk->constants[k]);
    if (!name || !*name) return -1;
    char lower[MAX_SYMBOL_LENGTH + 1];
    strncpy(lower, name, MAX_SYMBOL_LENGTH);
    lower[MAX_SYMBOL_LENGTH] = '\0';
    toLowerString(lower);
    Symbol* sym = resolveSymbolAlias(hashTableLookup(procedures, lower));
    return (sym && sym->is_defined) ? sym->bytecode_address : -1;
}

static const char* const kNativeOperandSpec[256] = {
#define OP(name, value, operands, stack_in, stack_out) [value] = operands,
#include "compiler/opcodes.def"
#undef OP
};

// Instructions reachable from offset 0: fall-through, jumps, calls and the
// code addresses ('W') in operands. Whatever this misses runs in the VM.
static void vmNativeReachable(BytecodeChunk* chunk, HashTable* procedures, const bool* start, bool* live) {
    int n = chunk->count;
    int* work = malloc(sizeof(int) * ((size_t)n + 1));
    int top = 0;
    if (!work) {
        for (int i = 0; i < n; i++) live[i] = start[i];
        return;
    }
    work[top++] = 0;
#define NATIVE_PUSH(t) do { int t_ = (t); if (t_ >= 0 && t_ < n && start[t_] && !live[t_]) { live[t_] = true; work[top++] = t_; } } while (0)
    live[0] = start[0];
    while (top > 0) {
        int pc = work[--top];
        uint8_t op = chunk->code[pc];
        int len = getInstructionLength(chunk, pc);
        const char* spec = kNativeOperandSpec[op];
        int at = pc + 1;
        for (const char* c = spec ? spec : ""; *c; c++) {
            int size = (*c == 'K' || *c == 'w' || *c == 'c') ? 2 : (*c == 'W' || *c == 'j' || *c == 'f') ? 4 : 1;
            if (at + size > pc + len) break;
            if (*c == 'j') NATIVE_PUSH(pc + len + vmNativeRel32(chunk->code + at));
            if (*c == 'W') NATIVE_PUSH((int)(((uint32_t)chunk->code[at] << 24) | ((uint32_t)chunk->code[at + 1] << 16) |
                                             ((uint32_t)chunk->code[at + 2] << 8) | chunk->code[at + 3]));
            at += size;
        }
        if (op == CALL_USER_PROC) NATIVE_PUSH(vmNativeCallGlobalDef(chunk, procedures, pc));
        if (op != JUMP && op != RETURN && op != EXIT && op != HALT) NATIVE_PUSH(pc + len);
    }
#undef NATIVE_PUSH
    free(work);
}

// Instructions where translated code beats the VM: arithmetic, compares,
// branches, calls and returns, local counters, and the VM's fused forms.
// Elsewhere (loads, stores, record work) the two run alike, so the VM is
// left to run through them.
static bool vmNativeIsGainful(uint8_t op, uint8_t fused_op) {
    if (fused_op != op && fused_op >= PSCAL_FIRST_FUSED_OPCODE && fused_op <= PSCAL_LAST_FUSED_OPCODE) return true;
    switch (op) {
        case ADD: case SUBTRACT: case MULTIPLY: case DIVIDE: case INT_DIV: case MOD:
        case EQUAL: case NOT_EQUAL: case GREATER: case GREATER_EQUAL: case LESS: case LESS_EQUAL:
        case JUMP: case JUMP_IF_FALSE: case CALL_USER_PROC: case CALL_BUILTIN: case CALL_BUILTIN_PROC: case CALL_HOST:
        case RETURN: case EXIT: case INC_LOCAL: case DEC_LOCAL: case NEGATE:
        case AND: case OR: case XOR: case SHL: case SHR: case NOT: case GET_CHAR_FROM_STRING: case IN: case LOAD_ELEMENT_VALUE: case GET_FIELD_ADDRESS: case GET_GSLOT_ADDRESS:
            return true;
        default:
            return false;
    }
}

// A binary operator's fast paths on operands A and B (C lvalues of type
// Value: v0, SP[-2]), the result left in A: `pop` then drops B, `fail` runs
// when no fast path applies ("STEP" for STEP(pc)). The fast paths write A
// directly and take no address of it, so a level-2 local stays in
// registers; the slow helper gets copies.
static void vmNativeEmitBinary(FILE* f, uint8_t op, const char* A, const char* B, const char* pop, const char* fail, int pc) {
    const char* cmp = vmNativeCmpOp(op);
    fprintf(f, "#define A_ (%s)\n#define B_ (%s)\n    { Value o_;\n", A, B);
    if (cmp) {
        fprintf(f, "      if (VALUE_TYPE(A_) == TYPE_INT32 && VALUE_TYPE(B_) == TYPE_INT32) { A_ = makeBoolean(VAL_INT(A_) %s VAL_INT(B_)); %s }\n", cmp, pop);
    } else if (op == ADD) {
        fprintf(f, "      if (VALUE_TYPE(A_) == TYPE_INT32 && VALUE_TYPE(B_) == TYPE_INT32) { A_ = pscalIntResultNarrow((long long)VAL_INT(A_) + VAL_INT(B_)); %s }\n", pop);
    } else if (op == SUBTRACT || op == MULTIPLY) {
        fprintf(f, "      if (VALUE_TYPE(A_) == TYPE_INT32 && VALUE_TYPE(B_) == TYPE_INT32) { A_ = pscalIntResultLike2(A_, B_, (long long)VAL_INT(A_) %c VAL_INT(B_)); %s }\n", op == SUBTRACT ? '-' : '*', pop);
    } else {
        fprintf(f, "      if (0) {}\n");
    }
    // Two Doubles: vmFusedRealOp's Double case, inline.
    // A Single beside a Double (fpc makes a literal such as 0.0 a
    // Single): the VM's numeric comparison and BINARY_OP's real case
    // take both as doubles, and the arithmetic's result is a Double.
    // Two Singles compare the same way; their arithmetic (a Single)
    // is left to pscalNativeIntOp.
    if (cmp) {
        fprintf(f, "      else if (DF_T(VALUE_TYPE(A_)) && DF_T(VALUE_TYPE(B_))) { A_ = makeBoolean(VAL_REAL64(A_) %s VAL_REAL64(B_)); %s }\n", cmp, pop);
    } else if (op == ADD || op == SUBTRACT || op == MULTIPLY) {
        fprintf(f, "      else if (DF2(VALUE_TYPE(A_), VALUE_TYPE(B_))) { double r_ = VAL_REAL64(A_) %c VAL_REAL64(B_); A_.type = TYPE_DOUBLE; A_.bits = pscalBoxDouble(r_); %s }\n",
                op == ADD ? '+' : op == SUBTRACT ? '-' : '*', pop);
    } else if (op == DIVIDE) {
        fprintf(f, "      else if (DF2(VALUE_TYPE(A_), VALUE_TYPE(B_)) && VAL_REAL64(B_) != 0.0) { double r_ = VAL_REAL64(A_) / VAL_REAL64(B_); A_.type = TYPE_DOUBLE; A_.bits = pscalBoxDouble(r_); %s }\n", pop);
    }
    // `p = nil` / `p <> nil`: the comparisons' pointer case. The pointer is
    // the stack's copy, freed here as the VM frees its operands.
    if ((op == EQUAL || op == NOT_EQUAL) && strncmp(A, "SP", 2) == 0) {
        fprintf(f, "      else if ((VALUE_TYPE(A_) == TYPE_POINTER && VALUE_TYPE(B_) == TYPE_NIL) || (VALUE_TYPE(A_) == TYPE_NIL && VALUE_TYPE(B_) == TYPE_POINTER)) {"
                   " bool z_ = AS_POINTER(VALUE_TYPE(A_) == TYPE_POINTER ? A_ : B_) == NULL; freeValue(&A_); freeValue(&B_); A_ = makeBoolean(%sz_); %s }\n",
                op == EQUAL ? "" : "!", pop);
    }
    fprintf(f, "      else if (INLINE_T(VALUE_TYPE(A_)) && INLINE_T(VALUE_TYPE(B_)) && pscalNativeIntOpV(%d, A_, B_, &o_)) { A_ = o_; %s }\n", op, pop);
    if (strcmp(fail, "STEP") == 0 && (op == ADD || op == SUBTRACT || op == MULTIPLY || op == DIVIDE))
        fprintf(f, "      else { int b_ = pscalNativeBinary(vm, %d); if (b_ == 1) return INTERPRET_RUNTIME_ERROR; if (b_) goto dispatch_go; } }\n", pc);
    else if (strcmp(fail, "STEP") == 0) fprintf(f, "      else STEP(%d); }\n", pc);
    else fprintf(f, "      else %s }\n", fail);
    fprintf(f, "#undef A_\n#undef B_\n");
}

// Level 2: a straight run of simple instructions with its operand stack in C
// locals (v0, v1, ...) instead of the VM's stack. A jump target or routine
// start begins a run, and no run holds one past its start; the other places
// control can enter (where a call returns, where a VM stretch ends) reach
// the ordinary C of the instruction there. Each
// instruction keeps its fast path; where one fails, the locals so far go to
// the VM's stack and control goes on at that instruction's ordinary C, which
// follows (L<pc>, or M<pc> for the first). 0 when there is no such run worth
// it at pc; else the pc after it.
static void vmNativeFlush(FILE* f, int d) {
    for (int i = 0; i < d; i++) fprintf(f, "SP[%d] = v%d; ", i, i);
    if (d) fprintf(f, "SP += %d; ", d);
}

static int vmNativeFastRunEnd(BytecodeChunk* chunk, const bool* jt, const bool* live, bool exc, int pc, int hi, int* maxd_out) {
    uint8_t* code = chunk->code;
    int d = 0, maxd = 0, consumers = 0, at = pc;
    while (at < hi && live[at] && (at == pc || !jt[at])) {
        uint8_t op = code[at];
        int len = getInstructionLength(chunk, at);
        bool ok = true, stop = false;
        switch (op) {
            case CONST_0: case CONST_1: case CONST_TRUE: case CONST_FALSE: case PUSH_IMMEDIATE_INT8:
                d++;
                break;
            case CONSTANT: case CONSTANT16: {
                int idx = op == CONSTANT ? code[at + 1] : ((code[at + 1] << 8) | code[at + 2]);
                ok = idx < chunk->constants_count && vmNativeIsScalarConst(&chunk->constants[idx]);
                if (ok) d++;
                break;
            }
            case GET_LOCAL:
                d++;
                break;
            case ADD: case SUBTRACT: case MULTIPLY: case DIVIDE: case INT_DIV: case MOD:
            case EQUAL: case NOT_EQUAL: case GREATER: case GREATER_EQUAL: case LESS: case LESS_EQUAL:
                ok = d >= 2;
                if (ok) { d--; consumers++; }
                break;
            case NEGATE:
                ok = d >= 1;
                break;
            case SET_LOCAL:
                ok = d >= 1 && !exc;
                if (ok) { d--; consumers++; }
                break;
            case JUMP_IF_FALSE: {
                int target = at + len + vmNativeRel32(code + at + 1);
                ok = d >= 1 && target >= 0 && target < chunk->count && live[target];
                if (ok) { consumers++; stop = true; }
                break;
            }
            case JUMP: {
                int target = at + len + vmNativeRel32(code + at + 1);
                ok = target >= 0 && target < chunk->count && live[target];
                stop = true;
                break;
            }
            // No stack effect. An error from INC/DEC is reported with the
            // stack as the VM has it, so only with nothing in locals.
            case INC_LOCAL: case DEC_LOCAL:
                ok = d == 0;
                break;
            case RESET_LOCAL:
                break;
            default:
                ok = false;
                break;
        }
        if (!ok) break;
        if (d > maxd) maxd = d;
        at += len;
        if (stop) break;
    }
    if (consumers == 0 || at == pc) return 0;
    *maxd_out = maxd;
    return at;
}

static void vmNativeEmitFastRun(FILE* f, BytecodeChunk* chunk, int pc, int end, int maxd) {
    uint8_t* code = chunk->code;
    fprintf(f, "L%d: /* level 2: %d..%d */\n", pc, pc, end);
    fprintf(f, "    if (__builtin_expect((size_t)(SP - vm->stack) + %d >= vm->stackCommittedValues, 0)) goto M%d;\n", maxd, pc);
    fprintf(f, "    {");
    for (int i = 0; i < maxd; i++) fprintf(f, " Value v%d;", i);
    fprintf(f, "\n");
    int d = 0;
    char fail[512];
    for (int at = pc; at < end; at += getInstructionLength(chunk, at)) {
        uint8_t op = code[at];
        int len = getInstructionLength(chunk, at);
        // Where this instruction's fast path fails: the stack as it was
        // before it, then its ordinary C.
        {
            char* q = fail;
            size_t room = sizeof(fail);
            int w = snprintf(q, room, "{ ");
            q += w; room -= (size_t)w;
            for (int i = 0; i < d && room > 32; i++) { w = snprintf(q, room, "SP[%d] = v%d; ", i, i); q += w; room -= (size_t)w; }
            if (d) { w = snprintf(q, room, "SP += %d; ", d); q += w; room -= (size_t)w; }
            snprintf(q, room, "goto %c%d; }", at == pc ? 'M' : 'L', at);
        }
        switch (op) {
            case CONST_0: case CONST_1:
                fprintf(f, "      v%d = makeInt(%d);\n", d++, op == CONST_1);
                break;
            case CONST_TRUE: case CONST_FALSE:
                fprintf(f, "      v%d = makeBoolean(%d);\n", d++, op == CONST_TRUE);
                break;
            case PUSH_IMMEDIATE_INT8: {
                uint8_t raw = code[at + 1];
                long long imm = (raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL);
                fprintf(f, "      v%d = makeInt(%lldLL);\n", d++, imm);
                break;
            }
            case CONSTANT: case CONSTANT16: {
                int idx = op == CONSTANT ? code[at + 1] : ((code[at + 1] << 8) | code[at + 2]);
                fprintf(f, "      v%d = K[%d];\n", d++, idx);
                break;
            }
            case GET_LOCAL:
                fprintf(f, "      v%d = slots[%d]; if (!INLINE_T(VALUE_TYPE(v%d))) %s\n", d, code[at + 1], d, fail);
                d++;
                break;
            case ADD: case SUBTRACT: case MULTIPLY: case DIVIDE: case INT_DIV: case MOD:
            case EQUAL: case NOT_EQUAL: case GREATER: case GREATER_EQUAL: case LESS: case LESS_EQUAL: {
                char A[16], B[16];
                snprintf(A, sizeof(A), "v%d", d - 2);
                snprintf(B, sizeof(B), "v%d", d - 1);
                vmNativeEmitBinary(f, op, A, B, "", fail, at);
                d--;
                break;
            }
            case NEGATE:
                fprintf(f, "      if (VALUE_TYPE(v%d) == TYPE_INT32 && VAL_INT(v%d) != INT32_MIN) v%d = pscalIntResultLike1(v%d, -(long long)VAL_INT(v%d));\n", d - 1, d - 1, d - 1, d - 1, d - 1);
                fprintf(f, "      else if (VALUE_TYPE(v%d) == TYPE_DOUBLE) v%d.bits = pscalBoxDouble(-VAL_REAL64(v%d));\n      else %s\n", d - 1, d - 1, d - 1, fail);
                break;
            case SET_LOCAL: {
                int sl = code[at + 1], t = d - 1;
                // SET_LOCAL's inline cases, as its ordinary C has them.
                fprintf(f, "      { VarType st_ = VALUE_TYPE(v%d);\n", t);
                fprintf(f, "        if (VALUE_TYPE(slots[%d]) == st_ && st_ != TYPE_VOID && st_ != TYPE_CURRENCY && INLINE_T(st_)) slots[%d].bits = v%d.bits;\n", sl, sl, t);
                fprintf(f, "        else if (VALUE_TYPE(slots[%d]) == TYPE_NIL && st_ != TYPE_VOID && st_ != TYPE_NIL && st_ != TYPE_CURRENCY && INLINE_T(st_) && !pscalCellLocksNeeded()) slots[%d] = v%d;\n", sl, sl, t);
                fprintf(f, "        else if (VALUE_TYPE(slots[%d]) == TYPE_DOUBLE && st_ == TYPE_FLOAT) slots[%d].bits = pscalBoxDouble(VAL_REAL64(v%d));\n", sl, sl, t);
                fprintf(f, "        else if (VALUE_TYPE(slots[%d]) == TYPE_DOUBLE && st_ == TYPE_INT32) slots[%d].bits = pscalBoxDouble((double)VAL_INT(v%d));\n", sl, sl, t);
                fprintf(f, "        else %s }\n", fail);
                d--;
                break;
            }
            case JUMP_IF_FALSE: {
                int target = at + len + vmNativeRel32(code + at + 1);
                int t = d - 1;
                fprintf(f, "      if (VALUE_TYPE(v%d) != TYPE_BOOLEAN) %s\n", t, fail);
                fprintf(f, "      ");
                vmNativeFlush(f, t);
                fprintf(f, "\n");
                if (target <= at) {
                    fprintf(f, "      if (!AS_BOOLEAN(v%d)) { if (ATTN()) { vm->ip = vm->chunk->code + %d; ATTEND(); } goto L%d; }\n", t, target, target);
                } else {
                    fprintf(f, "      if (!AS_BOOLEAN(v%d)) goto L%d;\n", t, target);
                }
                d = 0;
                break;
            }
            case JUMP: {
                int target = at + len + vmNativeRel32(code + at + 1);
                fprintf(f, "      ");
                vmNativeFlush(f, d);
                fprintf(f, "\n");
                if (target <= at) fprintf(f, "      if (ATTN()) { vm->ip = vm->chunk->code + %d; ATTEND(); }\n", target);
                fprintf(f, "      goto L%d;\n", target);
                d = 0;
                break;
            }
            case INC_LOCAL: case DEC_LOCAL:
                fprintf(f, "      if (!pscalNativeAdjustLocal(vm, %d, %d)) return INTERPRET_RUNTIME_ERROR;\n", code[at + 1], op == INC_LOCAL ? 1 : -1);
                break;
            case RESET_LOCAL:
                fprintf(f, "      if (INLINE_T(VALUE_TYPE(slots[%d]))) slots[%d] = makeNil(); else %s\n", code[at + 1], code[at + 1], fail);
                break;
            default:
                break;
        }
    }
    fprintf(f, "      ");
    vmNativeFlush(f, d);
    fprintf(f, "goto L%d; }\n", end);
}

// TT_U8: a Byte, from an array's element, a local or a global. In arithmetic
// it is an Integer, as in the VM (the result is typed by its value); a store
// into a Byte variable is done here when the value is in 0..255.
// TT_U64: a QWord (TYPE_UINT64), its 64 bits in an int64_t. Bit operators,
// shifts, the conversion to and from the other integers, +, - and * with
// another QWord (the VM's rule: past the type's range the result wraps where
// overflow checks are off, else the VM reports it) and arithmetic with a
// Double. PSCAL_NATIVE_NO_U64 turns it off.
enum { TT_NONE = 0, TT_I32, TT_I64, TT_DBL, TT_BOOL, TT_FLT, TT_U8, TT_U32, TT_N, TT_U64, TT_CHR, TT_STR, TT_U16, TT_I16, TT_I8, TT_CONFLICT = 0xFF };
#define TT_MAXD 8
#define TT_MAXL 64

typedef struct {
    bool set;
    uint8_t rd;               // values on the region's own stack
    uint8_t st[TT_MAXD];      // their types
    uint64_t known;           // locals whose C variable holds the slot's value
    uint64_t may;             // locals stored on some path here (frameless routines)
} TTState;

typedef struct {
    BytecodeChunk* chunk;
    HashTable* procedures;
    int lo, hi;
    const bool* live;
    const bool* start;
    const bool* jt;
    const bool* entry;
    const uint8_t* gtype;     // per global slot, its declared type (TT_)
    uint64_t lstr;            // locals that are strings (a string parameter by value, INIT_LOCAL_STRING)
    int mainlo;               // framed code: past the segment's last RETURN (the main program after the last routine), or 0; calls
                              // from there with no local held are region calls whatever the routine before it does with addresses
    uint64_t lsgl;            // locals declared Single (frameless code too unless PSCAL_NATIVE_NO_FL_SINGLE): a parameter, the result, RESET_LOCAL; a Single zero; SET_LOCAL
    const int* fused_run;     // the VM's fused runs (sNativeFusedRun)
    const uint8_t* gaet;      // per global slot, an array's element type (TT_)
    uint8_t aet[TT_MAXL];     // per local slot, an array's element type (TT_)
    uint8_t aer[TT_MAXL];     // per local slot, an array's elements' flat record type (TT_REC + k)
    uint8_t ltype[TT_MAXL];
    uint8_t prop[TT_MAXL];
    bool probe;
    bool* cand;               // per pc - lo
    TTState* in;              // per pc - lo
    uint64_t* livein;         // per pc - lo: locals read before written on
    bool any;
    bool has_builtin;
    // Not frameless: its regions may call a frameless routine (no scalar
    // local's address is taken in it, so a call cannot store to one).
    bool rcalls;
    int min_size;             // a region without a loop needs this many instructions
    // A frameless routine (fl): the whole routine as one C function on typed
    // values, its locals only in C variables.
    bool fl;
    const bool* flok;         // per pc, the routines that run frameless
    int nslots, arity;        // its frame's slots (parameters and locals)
    uint8_t ret;              // its result's type (TT_NONE for a procedure)
    const uint8_t* ftype;     // per constant, a record field of that name's type (TT_)
    uint64_t addr;            // frameless: scalar locals whose address is passed to a var parameter
    uint64_t maybe;           // frameless: locals set on some paths only somewhere (ms_ in the C says which are set)
    // Frameless: a local array that is a C array (lc<slot>), see flLocalArr:
    // its length (0: not one), lower bound, INIT_LOCAL_ARRAY and that
    // instruction's element type and type name.
    int lan[TT_MAXL], lalb[TT_MAXL], lainit[TT_MAXL], lavt[TT_MAXL], lanm[TT_MAXL];
} TTCtx;

// Cardinal (TYPE_UINT32) in regions: TT_U32 where the Value's type is known
// to be that (a local set from one, a constant, a conversion's or a shift's
// result), a C int64_t in 0..2^32-1. The VM gives arithmetic on one an
// Integer where the result fits and an Int64 where not, or an Int64 always
// when an operand was one: TT_N is such an integer whose type is known only
// when the program runs (a TN: the value and its VarType, one of Integer,
// Int64, Cardinal). A Cardinal parameter is a TN too, as the VM's call
// leaves an integer argument the type it came with.
static PSCAL_THREAD_LOCAL bool sNativeU32 = false;
static PSCAL_THREAD_LOCAL bool sNativeU64 = false;
static PSCAL_THREAD_LOCAL bool sNativeLoopHeads = false;
// Byte locals and Single arithmetic in regions (PSCAL_NATIVE_NO_BYTE_LOCALS,
// PSCAL_NATIVE_NO_SINGLE turn them off).
static PSCAL_THREAD_LOCAL bool sNativeU8 = false;
static PSCAL_THREAD_LOCAL bool sNativeFlt = false;
// Char in regions (TT_CHR: a C int64_t holding the byte, 0..255, as AS_CHAR
// gives it) and a string variable read where it stands (TT_STR on the
// region's stack: the variable's cell, not a copy, for S[I] and Length(S);
// a copy is made only where the region's stack goes back to the VM).
// PSCAL_NATIVE_NO_CHARS turns both off. sNativeGStr: per global slot,
// whether it is declared a string.
static PSCAL_THREAD_LOCAL bool sNativeChr = false;
static PSCAL_THREAD_LOCAL const uint8_t* sNativeGStr = NULL;
// Per global slot: the constant naming its record type (0: not a record, or declared twice).
static PSCAL_THREAD_LOCAL const int* sNativeGRecName = NULL;
static PSCAL_THREAD_LOCAL bool sTTStrFn = false;   // the function being written reads strings so
static bool ttIsExt(uint8_t t) { return t == TT_I32 || t == TT_I64 || t == TT_U32 || t == TT_N; }
// The small integers: Byte, and (PSCAL_NATIVE_NO_SMALL_INTS turns these
// off) Word, SmallInt and ShortInt variables. Each is its own type on a
// region's stack, since the VM's Value keeps it; in arithmetic and
// comparisons it is an Integer, as the VM's results are; a store of another
// integer into one is done only when the value is in its range (outside it
// the VM's store decides).
static PSCAL_THREAD_LOCAL bool sNativeSmall = false;
// An Integer times a constant past 16 bits (a hash, a generator): its
// product usually leaves Integer's range, where the VM gives an Int64, so it
// is a TN in a region rather than an Integer that falls back to the VM on
// each such product (PSCAL_NATIVE_NO_WIDE_MUL turns it off).
static PSCAL_THREAD_LOCAL bool sNativeWideMul = false;
// s[i] := c on a string local inside a region (ttCharStore);
// PSCAL_NATIVE_NO_CHAR_STORE turns it off.
static PSCAL_THREAD_LOCAL bool sNativeCharStore = false;
// The element record checks remember what passed (rt<k>_chkm), in a
// function with element caches; PSCAL_NATIVE_NO_REC_MEMO turns it off.
static PSCAL_THREAD_LOCAL bool sNativeNilTest = true;
static PSCAL_THREAD_LOCAL bool sNativeRecMemo = false;
static PSCAL_THREAD_LOCAL bool sTTRecMemo = false;
// How many records rt<k>_chkm remembers (a power of two): eight, so a loop
// over up to eight elements in turn (nbody's five bodies) stays in it;
// PSCAL_NATIVE_REC_MEMO_N=4 gives the first version's four.
static PSCAL_THREAD_LOCAL int sTTRecMemoN = 8;
// Single globals (PSCAL_NATIVE_NO_SINGLE_VARS turns them off): a TT_FLT, read
// as the double its float is; a store converts as SET_REAL_VALUE does (a
// real's (float), an integer's by way of long double).
static PSCAL_THREAD_LOCAL bool sNativeSingle = false;
static PSCAL_THREAD_LOCAL bool sNativeFlSingle = false;
static bool ttSingleTakes(uint8_t T, uint8_t v) { return sNativeSingle && T == TT_FLT && (v == TT_DBL || v == TT_I32 || v == TT_I64); }
static const char* ttSingleConv(uint8_t T, uint8_t v) {
    return T != TT_FLT ? "" : v == TT_I32 || v == TT_I64 ? "(double)(float)(long double)" : "(double)(float)";
}
static bool ttIsSmall(uint8_t t) { return t == TT_U8 || t == TT_U16 || t == TT_I16 || t == TT_I8; }
static uint8_t ttSmallFromVarType(VarType t) {
    if (t == TYPE_BYTE) return TT_U8;
    if (!sNativeSmall) return TT_NONE;
    return t == TYPE_WORD ? TT_U16 : t == TYPE_INT16 ? TT_I16 : t == TYPE_INT8 ? TT_I8 : TT_NONE;
}
// The C test that the integer e is outside small type t.
static void ttSmallOut(char* b, size_t n, uint8_t t, const char* e) {
    if (t == TT_U8) snprintf(b, n, "(uint64_t)%s > 255u", e);
    else if (t == TT_U16) snprintf(b, n, "(uint64_t)%s > 65535u", e);
    else if (t == TT_I16) snprintf(b, n, "(uint64_t)((int64_t)%s + 32768) > 65535u", e);
    else snprintf(b, n, "(uint64_t)((int64_t)%s + 128) > 255u", e);
}
static uint8_t ttFromVarType(VarType t) {
    switch (t) {
        case TYPE_UINT32: return sNativeU32 ? TT_U32 : TT_NONE;
        case TYPE_UINT64: return sNativeU64 ? TT_U64 : TT_NONE;
        case TYPE_INT32: return TT_I32;
        case TYPE_INT64: return TT_I64;
        case TYPE_DOUBLE: return TT_DBL;
        case TYPE_BOOLEAN: return TT_BOOL;
        case TYPE_CHAR: return sNativeChr ? TT_CHR : TT_NONE;
        default: return TT_NONE;
    }
}
// An array's element type: also Byte, for reads.
static uint8_t ttElemFromVarType(VarType t) { return t == TYPE_BYTE ? TT_U8 : ttFromVarType(t); }

static const char* ttVarTypeName(uint8_t t) {
    switch (t) {
        case TT_I32: return "TYPE_INT32";
        case TT_I64: return "TYPE_INT64";
        case TT_DBL: return "TYPE_DOUBLE";
        case TT_FLT: return "TYPE_FLOAT";
        case TT_U8: return "TYPE_BYTE";
        case TT_U32: return "TYPE_UINT32";
        case TT_U64: return "TYPE_UINT64";
        case TT_CHR: return "TYPE_CHAR";
        case TT_U16: return "TYPE_WORD";
        case TT_I16: return "TYPE_INT16";
        case TT_I8: return "TYPE_INT8";
        default: return "TYPE_BOOLEAN";
    }
}

static const char* ttSuffix(uint8_t t) {
    switch (t) {
        case TT_I32: return "I32";
        case TT_I64: return "I64";
        case TT_DBL: return "DBL";
        case TT_FLT: return "FLT";
        case TT_U8: return "U8";
        case TT_U32: return "U32";
        case TT_U64: return "U64";
        case TT_N: return "N";
        case TT_CHR: return "CHR";
        case TT_U16: return "U16";
        case TT_I16: return "I16";
        case TT_I8: return "I8";
        default: return "BOOL";
    }
}

// Flat records in frameless routines: a record type whose fields are all
// scalars regions handle (no variant part, at most TT_RF fields) is a C
// struct there (RT<k>), its TT type TT_REC + k. Values of it are unpacked
// from the VM's records where a frameless routine is called and packed into
// fresh records where one returns to the VM or leaves on a way out.
#define TT_REC 0x10
#define TT_NREC 16
#define TT_RF 8
static bool ttIsRec(uint8_t t) { return t >= TT_REC && t < TT_REC + TT_NREC; }
// A field may itself be a flat record (TRay's Orig: TVec3): a struct in the
// struct, the VM's a record in the field's cell.
//
// What else a frameless routine's parameter may be (PSCAL_NATIVE_NO_REFS
// turns both off):
// TT_REF | t, a var parameter of scalar type t or of a flat record type: an
//   RF, p the storage (a scalar's Value cell, a record's C struct) and c what
//   a way out writes into the parameter's slot (a cell to point at; with bit
//   0 set, the Value that already is the VM's pointer).
// TT_ARR + k, an array of flat records k by value: the Value holding the
//   array, borrowed from the caller, read only.
#define TT_ARR 0x20
#define TT_REF 0x40
static bool ttIsArr(uint8_t t) { return t >= TT_ARR && t < TT_ARR + TT_NREC; }
static bool ttIsRef(uint8_t t) { return (t & 0xC0) == TT_REF; }
// On a frameless routine's stack only: a global's cell (GET_GSLOT_ADDRESS as
// an argument for a var parameter), a `Value*`. The call gives it its type.
#define TT_GADDR 0x80
#define TT_GREC 0x81
#define TT_SETL 0x82      // a region's stack: a set local's cell where GET_INDIRECT pushed a copy (Include)      // a region's stack: a record global's cell, to be read into a by-value parameter's C struct
static uint8_t ttRefOf(uint8_t t) { return (uint8_t)(t & 0x3F); }
// TT_REF | (TT_ARR + k) and TT_REF | (TT_SAR + t): a var or const parameter
// that is an array of one dimension of flat records k, or of scalars t (a TT_
// element type). The RF's p is the cell holding the array, read and stored
// where it is: nothing is unpacked. What a frameless routine finds out about
// such an array (its elements' place, its bounds, an element's record) holds
// for the rest of that call: frameless routines call only each other, and
// none of their instructions resizes or replaces an array or assigns a whole
// element, in C or, after a way out, in the VM (the caller of a routine that
// left never goes on in C). PSCAL_NATIVE_NO_ARRAY_REFS turns these off.
#define TT_SAR 0x30
static bool ttIsSar(uint8_t t) { return t > TT_SAR && t < TT_SAR + 16; }
static bool ttIsArrRef(uint8_t t) { return ttIsRef(t) && (ttIsArr(ttRefOf(t)) || ttIsSar(ttRefOf(t))); }
// TT_SAR + t alone: an array of scalars by value (a const parameter), as
// TT_ARR + k is: the Value holding it, borrowed from the caller, read only.
static bool ttIsArrVal(uint8_t t) { return ttIsArr(t) || ttIsSar(t); }
static PSCAL_THREAD_LOCAL bool sNativeArrRefs = false;
static PSCAL_THREAD_LOCAL bool sNativeRefs = false;
static PSCAL_THREAD_LOCAL bool sNativeNested = false;
typedef struct {
    AST* ast;                 // the resolved record type
    int name_idx;             // a constant holding its name (PUSH_TYPE_DEFAULT's)
    int nf;
    uint8_t ft[TT_RF];
    const char* fname[TT_RF]; // interned, in the record's field order
} TTRec;
static PSCAL_THREAD_LOCAL TTRec sTTRec[TT_NREC];
static PSCAL_THREAD_LOCAL int sTTRecN = 0;

static bool ttIdent(const char* s) {
    if (!s || !*s) return false;
    for (const char* p = s; *p; p++) if (!(isalnum((unsigned char)*p) || *p == '_')) return false;
    return true;
}

static uint8_t ttRecOfAst(AST* t);
// The program's flat record types, each checked on a record built from it
// as the VM builds one: one block, no overlay, its fields in layout order,
// each with its own inline value of the declared type.
static void ttRecBuild(BytecodeChunk* chunk) {
    sTTRecN = 0;
    // In rounds: a record with a record field is taken once that field's
    // type has been.
    for (bool more = true; more;) {
    more = false;
    for (TypeEntry* te = type_table; te && sTTRecN < TT_NREC; te = te->next) {
        AST* rt = te->typeAST;
        if (rt && rt->type == AST_TYPE_DECL && rt->left) rt = rt->left;
        rt = rt ? vmResolveTypeAlias(rt) : NULL;
        if (!rt || rt->type != AST_RECORD_TYPE || !te->name) continue;
        bool dup = false;
        for (int k = 0; k < sTTRecN; k++) if (sTTRec[k].ast == rt) dup = true;
        if (dup) continue;
        TTRec r;
        memset(&r, 0, sizeof(r));
        r.ast = rt;
        r.name_idx = -1;
        for (int k = 0; k < chunk->constants_count && k < 65536; k++) {
            Value* cv = &chunk->constants[k];
            if (VALUE_TYPE(*cv) == TYPE_STRING && AS_STRING(*cv) && strcasecmp(AS_STRING(*cv), te->name) == 0) { r.name_idx = k; break; }
        }
        if (r.name_idx < 0) continue;
        bool ok = true;
        for (int i = 0; ok; i++) {
            const char* name = NULL;
            AST* td = NULL;
            VarType dt = TYPE_UNKNOWN;
            if (!pscalRecordTypeFieldInfo(rt, (uint16_t)i, &name, &td, &dt)) break;
            uint8_t t = ttFromVarType(dt);
            if (!t && dt == TYPE_RECORD && sNativeNested) t = ttRecOfAst(td);
            if (i >= TT_RF || !t || !ttIdent(name)) { ok = false; break; }
            r.ft[i] = t;
            r.fname[i] = pscalInternName(name);
            r.nf = i + 1;
        }
        if (!ok || r.nf == 0) continue;
        Value probe = makeValueForType(TYPE_RECORD, rt, NULL);
        RecordObj* ro = VALUE_TYPE(probe) == TYPE_RECORD ? PSCAL_VALUE_PTR(probe, RecordObj) : NULL;
        if (!ro || ro->fields != ro->field_block || ro->has_overlay || ro->field_count != (uint32_t)r.nf) ok = false;
        for (int j = 0; ok && j < r.nf; j++) {
            FieldValue* fv = &ro->field_block[j];
            Value* fx = fv->storage ? fv->storage : &fv->value;
            if (fv->name != r.fname[j] || fv->variant_shared || fv->overlay_index) ok = false;
            else if (ttIsRec(r.ft[j]) ? VALUE_TYPE(*fx) != TYPE_RECORD : ttFromVarType(VALUE_TYPE(*fx)) != r.ft[j]) ok = false;
        }
        if (getenv("PSCAL_NATIVE_TT_DEBUG") && ok) fprintf(stderr, "fl: record type %s: flat\n", te->name);
        freeValue(&probe);
        if (ok) { sTTRec[sTTRecN++] = r; more = true; }
    }
    }
}

static uint8_t ttRecOfAst(AST* t) {
    AST* r = t ? vmResolveTypeAlias(t) : NULL;
    if (!r) return TT_NONE;
    for (int k = 0; k < sTTRecN; k++) if (sTTRec[k].ast == r) return (uint8_t)(TT_REC + k);
    return TT_NONE;
}

static uint8_t ttRecOfName(BytecodeChunk* ch, int idx) {
    if (idx < 0 || idx >= ch->constants_count || VALUE_TYPE(ch->constants[idx]) != TYPE_STRING || !AS_STRING(ch->constants[idx])) return TT_NONE;
    const char* nm = AS_STRING(ch->constants[idx]);
    for (int k = 0; k < sTTRecN; k++) {
        int ni = sTTRec[k].name_idx;
        if (ni == idx || strcasecmp(AS_STRING(ch->constants[ni]), nm) == 0) return (uint8_t)(TT_REC + k);
    }
    return TT_NONE;
}

// The field named by constant idx in flat record type t: its index, or -1.
static int ttRecField(BytecodeChunk* ch, uint8_t t, int idx) {
    if (!ttIsRec(t) || idx < 0 || idx >= ch->constants_count || VALUE_TYPE(ch->constants[idx]) != TYPE_STRING || !AS_STRING(ch->constants[idx])) return -1;
    const TTRec* r = &sTTRec[t - TT_REC];
    for (int j = 0; j < r->nf; j++) if (strcasecmp(r->fname[j], AS_STRING(ch->constants[idx])) == 0) return j;
    return -1;
}

// A routine's parameter i and result as frameless routines take them: a
// scalar's TT type, a flat record's, or TT_NONE (by reference, or neither).
static uint8_t ttParamType(Symbol* rs, int i) {
    if (!rs || !rs->type_def || i >= rs->type_def->child_count) return TT_NONE;
    AST* pa = rs->type_def->children[i];
    if (!pa) return TT_NONE;
    if (pa->by_ref) {
        // A var parameter: of a scalar type whose Value's type is fixed, or
        // of a flat record type.
        if (!sNativeRefs) return TT_NONE;
        uint8_t b = TT_NONE;
        if (pa->var_type == TYPE_INT32 || pa->var_type == TYPE_INT64 || pa->var_type == TYPE_DOUBLE || pa->var_type == TYPE_BOOLEAN ||
            pa->var_type == TYPE_UINT64) b = ttFromVarType(pa->var_type);
        else if (pa->var_type == TYPE_RECORD) { b = ttRecOfAst(pa->type_def); if (!b) b = ttRecOfAst(pa->right); }
        else if (pa->var_type == TYPE_ARRAY && sNativeArrRefs) {
            // An array of one dimension (a dynamic array declares none), as
            // regions type one: of flat records, or of scalars.
            for (int w = 0; w < 2 && !b; w++) {
                AST* r = w == 0 ? pa->type_def : pa->right;
                r = r ? vmResolveTypeAlias(r) : NULL;
                if (!r || r->type != AST_ARRAY_TYPE || r->child_count > 1) continue;
                VarType et = vmResolveArrayElementType(r);
                if (et == TYPE_RECORD) {
                    uint8_t k = r->child_count == 1 ? ttRecOfAst(r->right) : TT_NONE;
                    if (k) b = (uint8_t)(TT_ARR + (k - TT_REC));
                } else {
                    uint8_t t = ttElemFromVarType(et);
                    if (t) b = (uint8_t)(TT_SAR + t);
                }
            }
        }
        return b ? (uint8_t)(TT_REF | b) : TT_NONE;
    }
    uint8_t t = ttFromVarType(pa->var_type);
    if (t == TT_U32) return TT_N;
    // A Single by value: a double holding a Single's value (PSCAL_NATIVE_NO_FL_SINGLE).
    if (!t && pa->var_type == TYPE_FLOAT && sNativeFlSingle) return TT_FLT;
    if (!t && pa->var_type == TYPE_ARRAY && sNativeRefs) {
        // An array of one dimension of flat records, by value.
        for (int w = 0; w < 2; w++) {
            AST* r = w == 0 ? pa->type_def : pa->right;
            r = r ? vmResolveTypeAlias(r) : NULL;
            if (!r || r->type != AST_ARRAY_TYPE || r->child_count != 1 || vmResolveArrayElementType(r) != TYPE_RECORD) continue;
            uint8_t k = ttRecOfAst(r->right);
            if (k) return (uint8_t)(TT_ARR + (k - TT_REC));
        }
        // Of scalars (a dynamic array declares no dimension).
        for (int w = 0; w < 2 && sNativeArrRefs; w++) {
            AST* r = w == 0 ? pa->type_def : pa->right;
            r = r ? vmResolveTypeAlias(r) : NULL;
            if (!r || r->type != AST_ARRAY_TYPE || r->child_count > 1) continue;
            uint8_t et = ttElemFromVarType(vmResolveArrayElementType(r));
            if (et) return (uint8_t)(TT_SAR + et);
        }
        return TT_NONE;
    }
    if (t || pa->var_type != TYPE_RECORD) return t;
    t = ttRecOfAst(pa->type_def);
    return t ? t : ttRecOfAst(pa->right);
}

static uint8_t ttRetType(Symbol* rs) {
    if (!rs) return TT_NONE;
    uint8_t t = ttFromVarType(rs->type);
    if (!t && rs->type == TYPE_FLOAT && sNativeFlSingle) return TT_FLT;
    if (t || rs->type != TYPE_RECORD || !rs->type_def) return t;
    return ttRecOfAst(rs->type_def->right);
}

// A C type's name for a TT type (scalars as the region's variables hold them).
static void ttCType(char* b, size_t n, uint8_t t) {
    if (ttIsRef(t)) snprintf(b, n, "RF");
    else if (ttIsArrVal(t)) snprintf(b, n, "const Value*");
    else if (ttIsRec(t)) snprintf(b, n, "RT%d", t - TT_REC);
    else snprintf(b, n, "%s", t == TT_N ? "TN" : t == TT_DBL || t == TT_FLT ? "double" : "int64_t");
}
static void flResultType(char* b, size_t n, uint8_t t) {
    if (ttIsRec(t)) snprintf(b, n, "FLR%d", t - TT_REC);
    else snprintf(b, n, "%s", t == TT_DBL || t == TT_FLT ? "FLRd" : "FLRi");
}

// Each flat record type's struct, result type and its moves to and from the
// VM's records (rt<k>_get: false where the record is not one of that shape).
static void ttRecEmitDefs(FILE* f) {
    for (int k = 0; k < sTTRecN; k++) {
        const TTRec* r = &sTTRec[k];
        fprintf(f, "typedef struct {");
        for (int j = 0; j < r->nf; j++) {
            if (ttIsRec(r->ft[j])) fprintf(f, " RT%d f%d;", r->ft[j] - TT_REC, j);
            else fprintf(f, " %s f%d;", r->ft[j] == TT_DBL ? "double" : "int64_t", j);
        }
        fprintf(f, " } RT%d;\ntypedef struct { RT%d v; long b; } FLR%d;\n", k, k, k);
        fprintf(f, "static const char* RN%d[%d];\nstatic inline void rt%d_names(void) { if (__builtin_expect(!RN%d[%d], 0)) {", k, r->nf, k, k, r->nf - 1);
        for (int j = 0; j < r->nf; j++) fprintf(f, " RN%d[%d] = pscalInternName(\"%s\");", k, j, r->fname[j]);
        fprintf(f, " } }\n");
        fprintf(f, "static inline bool rt%d_get(const Value* v, RT%d* o) {\n    RecordObj* ro; const FieldValue* f_; const Value* x_; rt%d_names();\n"
                   "    if (VALUE_TYPE(*v) != TYPE_RECORD || !(ro = PSCAL_VALUE_PTR(*v, RecordObj)) || ro->fields != ro->field_block || ro->has_overlay || ro->field_count != %d) return false;\n",
                k, k, k, r->nf);
        for (int j = 0; j < r->nf; j++) {
            fprintf(f, "    f_ = &ro->field_block[%d]; x_ = f_->storage ? f_->storage : &f_->value;\n", j);
            if (ttIsRec(r->ft[j]))
                fprintf(f, "    if (f_->name != RN%d[%d] || f_->variant_shared || f_->overlay_index || !rt%d_get(x_, &o->f%d)) return false;\n",
                        k, j, r->ft[j] - TT_REC, j);
            else
                fprintf(f, "    if (f_->name != RN%d[%d] || f_->variant_shared || f_->overlay_index || VALUE_TYPE(*x_) != %s) return false; o->f%d = TT_UN_%s(*x_);\n",
                        k, j, ttVarTypeName(r->ft[j]), j, ttSuffix(r->ft[j]));
        }
        fprintf(f, "    return true;\n}\n");
        // rt<k>_chk: a record of this shape with each field's value in its own
        // cell (an array's element a region reads and stores by offset).
        fprintf(f, "static inline bool rt%d_chk(const Value* v) {\n    RecordObj* ro; const FieldValue* f_; rt%d_names();\n"
                   "    if (VALUE_TYPE(*v) != TYPE_RECORD || !(ro = PSCAL_VALUE_PTR(*v, RecordObj)) || ro->fields != ro->field_block || ro->has_overlay || ro->field_count != %d) return false;\n",
                k, k, r->nf);
        for (int j = 0; j < r->nf; j++)
            fprintf(f, "    f_ = &ro->field_block[%d]; if (f_->name != RN%d[%d] || f_->variant_shared || f_->overlay_index || (f_->storage && f_->storage != &f_->value) || VALUE_TYPE(f_->value) != %s) return false;\n",
                    j, k, j, ttIsRec(r->ft[j]) ? "TYPE_RECORD" : ttVarTypeName(r->ft[j]));
        fprintf(f, "    return true;\n}\n");
        // rt<k>_chkm: rt<k>_chk, remembering the last four records that
        // passed (m, cleared where the element caches em<k>_ are): a loop
        // over a few elements, two at a time (Sys[I], Sys[J]), checks each
        // once rather than at every change of index.
        fprintf(f, "static inline bool rt%d_chkm(const Value* v, RecordObj** m, unsigned* mi) {\n"
                   "    RecordObj* p_ = VALUE_TYPE(*v) == TYPE_RECORD ? PSCAL_VALUE_PTR(*v, RecordObj) : NULL;\n"
                   "    if (p_) for (int i_ = 0; i_ < %d; i_++) if (p_ == m[i_]) return true;\n"
                   "    if (!rt%d_chk(v)) return false;\n    m[(*mi)++ & %du] = p_; return true;\n}\n", k, sTTRecMemoN, k, sTTRecMemoN - 1);
        // rt<k>_pok: whether SET_LOCAL's in-place record assignment
        // (valueAssignAggregateInPlace) can write a record of this shape held
        // only by the cell; rt<k>_pw: that write; rt<k>_put: both (false,
        // nothing written, for anything else).
        fprintf(f, "static inline bool rt%d_pok(const Value* cell) {\n    RecordObj* ro; FieldValue* f_; rt%d_names();\n"
                   "    if (VALUE_TYPE(*cell) != TYPE_RECORD || !(ro = PSCAL_VALUE_PTR(*cell, RecordObj)) || ro->fields != ro->field_block || ro->has_overlay || ro->field_count != %d ||\n"
                   "        atomic_load_explicit(&ro->header.refcount, memory_order_acquire) != 1u || atomic_load_explicit(&ro->pins, memory_order_acquire) != 0) return false;\n",
                k, k, r->nf);
        for (int j = 0; j < r->nf; j++) {
            if (ttIsRec(r->ft[j]))
                fprintf(f, "    f_ = &ro->field_block[%d]; if (f_->name != RN%d[%d] || f_->variant_shared || f_->overlay_index || !f_->owns_storage || !rt%d_pok(f_->storage ? f_->storage : &f_->value)) return false;\n",
                        j, k, j, r->ft[j] - TT_REC);
            else
                fprintf(f, "    f_ = &ro->field_block[%d]; if (f_->name != RN%d[%d] || f_->variant_shared || f_->overlay_index || !f_->owns_storage || VALUE_TYPE(*(f_->storage ? f_->storage : &f_->value)) != %s) return false;\n",
                        j, k, j, ttVarTypeName(r->ft[j]));
        }
        fprintf(f, "    return true;\n}\n");
        fprintf(f, "static inline void rt%d_pw(Value* cell, RT%d x) {\n    RecordObj* ro = PSCAL_VALUE_PTR(*cell, RecordObj); FieldValue* f_;\n", k, k);
        for (int j = 0; j < r->nf; j++) {
            if (ttIsRec(r->ft[j])) fprintf(f, "    f_ = &ro->field_block[%d]; rt%d_pw(f_->storage ? f_->storage : &f_->value, x.f%d);\n", j, r->ft[j] - TT_REC, j);
            else fprintf(f, "    f_ = &ro->field_block[%d]; (f_->storage ? f_->storage : &f_->value)->bits = TT_TG_%s(x.f%d);\n", j, ttSuffix(r->ft[j]), j);
        }
        fprintf(f, "}\n");
        fprintf(f, "static inline bool rt%d_put(Value* cell, RT%d x) { if (!rt%d_pok(cell)) return false; rt%d_pw(cell, x); return true; }\n", k, k, k, k);
        fprintf(f, "static inline void rt%d_box(VM* vm, Value* out, RT%d x) {\n    Value v_[%d]; rt%d_names();\n", k, k, r->nf, k);
        for (int j = 0; j < r->nf; j++) {
            if (ttIsRec(r->ft[j])) fprintf(f, "    rt%d_box(vm, &v_[%d], x.f%d);\n", r->ft[j] - TT_REC, j, j);
            else fprintf(f, "    v_[%d] = TT_BOX(%s, TT_TG_%s(x.f%d));\n", j, ttVarTypeName(r->ft[j]), ttSuffix(r->ft[j]), j);
        }
        fprintf(f, "    pscalNativeRecMake(vm, out, %d, %d, RN%d, v_);\n}\n", r->name_idx, r->nf, k);
    }
}

// The fuser's run lengths while a program's C is written (fused_run[pc]:
// the instructions a fused op at pc covers, 0 where none starts).
static PSCAL_THREAD_LOCAL const int* sNativeFusedRun = NULL;
// For a CALL_USER_PROC's pc, the start of the translated routine it calls
// directly (its seg_ function), or -1.
static PSCAL_THREAD_LOCAL const int* sNativeDirect = NULL;
// The routine each such call names, as the translator resolved it (its
// locals and parameter types for the inline frame), or NULL.
static PSCAL_THREAD_LOCAL Symbol* const* sNativeDirectSym = NULL;
// Per pc, the routines that run frameless (fl_<pc>), and whether any of them
// does a builtin inline (they then wait while builtins are profiled).
static PSCAL_THREAD_LOCAL const bool* sNativeFl = NULL;
// Per global slot, an array's elements' flat record type (TT_REC + k), or 0.
static PSCAL_THREAD_LOCAL const uint8_t* sNativeGaer = NULL;
// Per pc, the instructions translated (each has its label), while C is written.
static PSCAL_THREAD_LOCAL const bool* sNativeLive = NULL;
// Per routine start: whether it, or a routine it calls, may reach a global
// other than an inline scalar by name (or calls what cannot be followed).
static PSCAL_THREAD_LOCAL const bool* sNativeGlobTouch = NULL;
static PSCAL_THREAD_LOCAL const uint8_t* sNativeGType = NULL;
static PSCAL_THREAD_LOCAL bool sNativeGlobalRefs = false;
// Per constant, the type record fields of that name are declared with in
// the program's record types (TT_; none where they differ or aren't scalar).
static uint8_t* vmNativeFieldTypes(BytecodeChunk* chunk) {
    uint8_t* ft = calloc((size_t)chunk->constants_count + 1, 1);
    if (!ft) return NULL;
    for (TypeEntry* te = type_table; te; te = te->next) {
        AST* rt = te->typeAST;
        if (rt && rt->type == AST_TYPE_DECL && rt->left) rt = rt->left;
        rt = rt ? vmResolveTypeAlias(rt) : NULL;
        if (!rt || rt->type != AST_RECORD_TYPE) continue;
        for (int i = 0; i < 256; i++) {
            const char* name = NULL;
            AST* td = NULL;
            VarType dt = TYPE_UNKNOWN;
            if (!pscalRecordTypeFieldInfo(rt, (uint16_t)i, &name, &td, &dt)) break;
            if (!name) continue;
            uint8_t t = ttFromVarType(dt);
            for (int k = 0; k < chunk->constants_count; k++) {
                Value* cv = &chunk->constants[k];
                if (VALUE_TYPE(*cv) != TYPE_STRING || !AS_STRING(*cv) || strcasecmp(AS_STRING(*cv), name) != 0) continue;
                ft[k] = (ft[k] == 0 || ft[k] == t) && t ? t : TT_CONFLICT;
            }
        }
    }
    for (int k = 0; k < chunk->constants_count; k++) if (ft[k] == TT_CONFLICT) ft[k] = 0;
    return ft;
}
// Per constant, the element type of the one-dimension array fields of that
// name in the program's record types (TT_; none where they differ).
static PSCAL_THREAD_LOCAL const uint8_t* sNativeFaet = NULL;
static uint8_t* vmNativeFieldElemTypes(BytecodeChunk* chunk) {
    uint8_t* ft = calloc((size_t)chunk->constants_count + 1, 1);
    if (!ft) return NULL;
    for (TypeEntry* te = type_table; te; te = te->next) {
        AST* rt = te->typeAST;
        if (rt && rt->type == AST_TYPE_DECL && rt->left) rt = rt->left;
        rt = rt ? vmResolveTypeAlias(rt) : NULL;
        if (!rt || rt->type != AST_RECORD_TYPE) continue;
        for (int i = 0; i < 256; i++) {
            const char* name = NULL;
            AST* td = NULL;
            VarType dt = TYPE_UNKNOWN;
            if (!pscalRecordTypeFieldInfo(rt, (uint16_t)i, &name, &td, &dt)) break;
            if (!name) continue;
            AST* at = td ? vmResolveTypeAlias(td) : NULL;
            uint8_t t = at && at->type == AST_ARRAY_TYPE && at->child_count <= 1 ? ttElemFromVarType(vmResolveArrayElementType(at)) : TT_NONE;
            for (int k = 0; k < chunk->constants_count; k++) {
                Value* cv = &chunk->constants[k];
                if (VALUE_TYPE(*cv) != TYPE_STRING || !AS_STRING(*cv) || strcasecmp(AS_STRING(*cv), name) != 0) continue;
                ft[k] = (ft[k] == 0 || ft[k] == t) && t ? t : TT_CONFLICT;
            }
        }
    }
    for (int k = 0; k < chunk->constants_count; k++) if (ft[k] == TT_CONFLICT) ft[k] = 0;
    return ft;
}
static PSCAL_THREAD_LOCAL bool sNativeFlBuiltin = false;

// The Pascal exception globals live in each VM (vm->pasExc), not in their
// symbols: the VM's global instructions divert them, so they stay there.
static bool vmNativeIsPasExcSlot(const BytecodeChunk* chunk, int g) {
    return g == chunk->global_pas_exc_pending_slot || g == chunk->global_pas_exc_message_slot ||
           g == chunk->global_pas_exc_class_slot;
}

// One instruction's C, without its label: a fast path, or STEP.
static void vmNativeEmitInstr(FILE* f, BytecodeChunk* chunk, const BytecodeChunk* fcp, const bool* start,
                              bool exc, int pc) {
    int n = chunk->count;
    uint8_t* code = chunk->code;
    const BytecodeChunk fc = *fcp;
    int len = getInstructionLength(chunk, pc);
    uint8_t op = code[pc];
    int next = pc + len;
    (void)n; (void)start; (void)exc; (void)next; (void)len; (void)fc;
    if (fc.code[pc] != op && fc.code[pc] >= PSCAL_FIRST_FUSED_OPCODE && fc.code[pc] <= PSCAL_LAST_FUSED_OPCODE) {
        int fend = sNativeFusedRun && sNativeFusedRun[pc] > 0 ? pc + sNativeFusedRun[pc] : -1;
        if (fend > pc && fend < n) {
            // Where the fused run ends as it usually does, straight on to
            // the C there instead of through the dispatch table.
            fprintf(f, "    { vm->ip = vm->chunk->code + %d; int f_ = pscalNativeFused(vm, %d); /* %s */\n"
                       "      if (f_ == 1) { if (vm->ip == vm->chunk->code + %d) goto L%d; goto dispatch_go; }\n"
                       "      if (f_ == 2) goto dispatch; if (f_ == 3) return INTERPRET_RUNTIME_ERROR; }\n",
                    pc + 1, fc.code[pc], kOpcodeNames[fc.code[pc]], fend, fend);
        } else {
            fprintf(f, "    FUSED(%d, %d); /* %s */\n", pc, fc.code[pc], kOpcodeNames[fc.code[pc]]);
        }
    }
    switch (op) {
        case CONST_0:
        case CONST_1:
            fprintf(f, "    ROOM(%d); *SP++ = makeInt(%d);\n", pc, op == CONST_1);
            return;
        case CONST_TRUE:
        case CONST_FALSE:
            fprintf(f, "    ROOM(%d); *SP++ = makeBoolean(%d);\n", pc, op == CONST_TRUE);
            return;
        case PUSH_IMMEDIATE_INT8: {
            uint8_t raw = code[pc + 1];
            long long imm = (raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL);
            fprintf(f, "    ROOM(%d); *SP++ = makeInt(%lldLL);\n", pc, imm);
            return;
        }
        case CONSTANT:
        case CONSTANT16: {
            int idx = op == CONSTANT ? code[pc + 1] : ((code[pc + 1] << 8) | code[pc + 2]);
            if (idx < chunk->constants_count && vmNativeIsScalarConst(&chunk->constants[idx])) {
                fprintf(f, "    ROOM(%d); *SP++ = K[%d];\n", pc, idx);
                return;
            }
            int clen = op == CONSTANT ? 2 : 3;
            if (idx < chunk->constants_count && VALUE_TYPE(chunk->constants[idx]) == TYPE_ARRAY &&
                pc + clen + 4 < n && code[pc + clen] == LOAD_ELEMENT_VALUE_CONST) {
                const uint8_t* q = code + pc + clen + 1;
                uint32_t k = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | q[3];
                fprintf(f, "    ROOM(%d); if (pscalNativeConstElem(vm, %d, %uu)) goto L%d;\n", pc, idx, k, pc + clen + 5);
            }
            // Any other constant (a set, a string): CONSTANT's copy.
            if (idx < chunk->constants_count) {
                fprintf(f, "    ROOM(%d); *SP++ = pscalNativeConstCopy(vm, %d);\n", pc, idx);
                return;
            }
            break;
        }
        case GET_LOCAL: {
            int s = code[pc + 1];
            uint8_t nop = next < n ? code[next] : 0;
            if (sNativeNilTest) {
                int cpc = nop == GET_INDIRECT ? next + 1 : next;
                uint8_t cop = cpc < n ? code[cpc] : 0;
                int k = cop == CONSTANT && cpc + 1 < n ? code[cpc + 1] : cop == CONSTANT16 && cpc + 2 < n ? (code[cpc + 1] << 8) | code[cpc + 2] : -1;
                int epc = k >= 0 ? cpc + getInstructionLength(chunk, cpc) : n;
                if (k >= 0 && k < chunk->constants_count && VALUE_TYPE(chunk->constants[k]) == TYPE_NIL && epc < n &&
                    (code[epc] == EQUAL || code[epc] == NOT_EQUAL)) {
                    fprintf(f, "    { int z_ = pscalNativeLocalNilTest(vm, %d, %d); if (z_ >= 0) { ROOM(%d); *SP++ = makeBoolean(z_ %s 1); goto L%d; } }\n",
                            s, nop == GET_INDIRECT, pc, code[epc] == EQUAL ? "==" : "!=", epc + 1);
                }
            }
            if (!exc && pc + 3 < n && code[pc + 2] == SWAP && code[pc + 3] == SET_INDIRECT) {
                fprintf(f, "    { int r_ = pscalNativeStoreThroughLocal(vm, %d, %d); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 0) goto L%d; }\n", s, pc, pc + 4);
            }
            if (nop == LOAD_FIELD_VALUE_BY_NAME || nop == LOAD_FIELD_VALUE_BY_NAME16) {
                int after = next + getInstructionLength(chunk, next);
                fprintf(f, "    ROOM(%d); if (pscalNativeLocalPtrField(vm, %d, %d)) goto L%d;\n", pc, s, next, after);
            }
            if (!exc && (nop == GET_FIELD_ADDRESS || nop == GET_FIELD_ADDRESS16)) {
                int sw = next + getInstructionLength(chunk, next);
                if (sw + 1 < n && code[sw] == SWAP && code[sw + 1] == SET_INDIRECT) {
                    fprintf(f, "    { int r_ = pscalNativeLocalPtrFieldStore(vm, %d, %d); if (r_ > 0) goto L%d; if (r_ < 0) return INTERPRET_RUNTIME_ERROR; }\n", s, next, sw + 2);
                }
            }
            if (nop == GET_INDIRECT) {
                int fpc = next + 1;
                uint8_t fop = fpc < n ? code[fpc] : 0;
                if (fop == LOAD_FIELD_VALUE_BY_NAME || fop == LOAD_FIELD_VALUE_BY_NAME16) {
                    fprintf(f, "    ROOM(%d); if (pscalNativeLocalDerefField(vm, %d, %d)) goto L%d;\n", pc, s, fpc, fpc + getInstructionLength(chunk, fpc));
                } else if (!exc && (fop == GET_FIELD_ADDRESS || fop == GET_FIELD_ADDRESS16)) {
                    int sw = fpc + getInstructionLength(chunk, fpc);
                    if (sw + 1 < n && code[sw] == SWAP && code[sw + 1] == SET_INDIRECT) {
                        fprintf(f, "    { int r_ = pscalNativeLocalDerefFieldStore(vm, %d, %d); if (r_ > 0) goto L%d; if (r_ < 0) return INTERPRET_RUNTIME_ERROR; }\n", s, fpc, sw + 2);
                    }
                }
                fprintf(f, "    ROOM(%d); if (pscalNativeLocalDeref(vm, %d)) goto L%d;\n", pc, s, next + 1);
            }
            bool ptr_ok = nop != GET_FIELD_ADDRESS && nop != GET_FIELD_ADDRESS16;
            fprintf(f, "    ROOM(%d); if (INLINE_T(VALUE_TYPE(slots[%d]))) { *SP++ = slots[%d]; } else if (!pscalNativeGetLocal(vm, %d, %d)) STEP(%d);\n", pc, s, s, s, ptr_ok, pc);
            return;
        }
        case INIT_LOCAL_POINTER:
            fprintf(f, "    pscalNativeInitLocalPointer(vm, %d, %d);\n", code[pc + 1], (code[pc + 2] << 8) | code[pc + 3]);
            return;
        case PUSH_TYPE_DEFAULT:
            fprintf(f, "    ROOM(%d); if (!pscalNativeTypeDefault(vm, %d, %d)) STEP(%d);\n", pc, code[pc + 1], (code[pc + 2] << 8) | code[pc + 3], pc);
            return;
        case SET_LOCAL: {
            if (exc) break;
            int s = code[pc + 1];
            fprintf(f, "    { VarType st_ = VALUE_TYPE(SP[-1]);\n");
            fprintf(f, "      if (VALUE_TYPE(slots[%d]) == st_ && st_ != TYPE_VOID && st_ != TYPE_CURRENCY && INLINE_T(st_)) { slots[%d].bits = SP[-1].bits; SP--; }\n"
                       "      else if (VALUE_TYPE(slots[%d]) == TYPE_NIL && st_ != TYPE_VOID && st_ != TYPE_NIL && st_ != TYPE_CURRENCY && INLINE_T(st_) && !pscalCellLocksNeeded()) { slots[%d] = SP[-1]; SP--; }\n"
                       // A Double local taking a Single or an Integer: SET_LOCAL's real
                       // case, which re-boxes the value as a double.
                       "      else if (VALUE_TYPE(slots[%d]) == TYPE_DOUBLE && st_ == TYPE_FLOAT) { slots[%d].bits = pscalBoxDouble(VAL_REAL64(SP[-1])); SP--; }\n"
                       "      else if (VALUE_TYPE(slots[%d]) == TYPE_DOUBLE && st_ == TYPE_INT32) { slots[%d].bits = pscalBoxDouble((double)VAL_INT(SP[-1])); SP--; }\n"
                       "      else if (!pscalNativeSetLocalRecord(vm, %d)) STEP(%d); }\n", s, s, s, s, s, s, s, s, s, pc);
            return;
        }
        case CALL_USER_PROC: {
            // A translated routine: called directly, and where it returns to
            // the instruction after the call, on at that label. Anything else
            // it leaves the VM in (an exception, a call the VM made, the end)
            // goes through the dispatch as before; all of the state is in the
            // VM's frames, so the C stack's nesting carries none.
            int dt = sNativeDirect ? sNativeDirect[pc] : -1;
            if (dt >= 0) {
                // The frame filled here once this site has called the routine
                // through the VM's path (which checked its arity and cached its
                // symbol in ps_): what vmCallUserProcAt does when every argument
                // already has its parameter's type, the routine has no upvalues
                // and there is room. Anything else takes the VM's path.
                Symbol* ds = sNativeDirectSym ? sNativeDirectSym[pc] : NULL;
                int arity = code[pc + 3];
                bool inl = ds && ds->upvalue_count == 0 && ds->type_def && ds->type_def->child_count >= arity &&
                           getenv("PSCAL_NATIVE_NO_INLINE_FRAME") == NULL;
                for (int i = 0; inl && i < arity; i++) {
                    AST* pa = ds->type_def->children[i];
                    if (!pa || (int)pa->var_type <= 0) inl = false;
                }
                if (sNativeFl && sNativeFl[dt] && ds && ds->bytecode_address == dt) {
                    // A frameless routine: called as C on its arguments' payloads
                    // when each has its parameter's type and there is room for the
                    // frames a way out would write; its result pushed as RETURN
                    // pushes it. A way out leaves its frames in the VM's.
                    int ns = ds->arity + ds->locals_count;
                    uint8_t rt = ttRetType(ds);
                    char rtn[16];
                    flResultType(rtn, sizeof(rtn), rt);
                    // A flat record argument is unpacked (its shape checked) and
                    // its reference dropped before the call: a way out writes
                    // fresh values into the frame's slots.
                    // A var parameter's argument is a plain pointer to a cell of
                    // the parameter's type. A scalar's cell is used where it is.
                    // A record is unpacked into a struct and written back after
                    // the call, so nothing else may reach it meanwhile: its cell
                    // is a slot of a frame below, in place writable, and with it
                    // every other reference's cell is such a slot, each another.
                    // An array stays in its place on the stack, read from there.
                    bool recref = false;
                    for (int i = 0; i < arity; i++) { uint8_t pt = ttParamType(ds, i); if (ttIsRef(pt) && ttIsRec(ttRefOf(pt))) recref = true; }
                    // A record's cell may also be a global's, where the routine and
                    // what it calls reach no record or array global by name: the
                    // globals whose address the instructions before the call take.
                    int gcand[6], ng = 0;
                    if (recref && sNativeGlobalRefs && sNativeGlobTouch && sNativeGType && !sNativeGlobTouch[dt]) {
                        int from = pc > 240 ? pc - 240 : 0;
                        for (int q = from; q < pc; q++) {
                            if (!start[q] || code[q] != GET_GSLOT_ADDRESS || q + 2 >= n) continue;
                            if (q + 4 < n && code[q + 3] == SWAP && code[q + 4] == SET_INDIRECT) continue;
                            int g = (code[q + 1] << 8) | code[q + 2];
                            if (g >= chunk->global_slot_count || g == chunk->global_myself_slot || vmNativeIsPasExcSlot(chunk, g) || sNativeGType[g]) continue;
                            bool have = false;
                            for (int j = 0; j < ng; j++) have = have || gcand[j] == g;
                            if (have) continue;
                            if (ng == 6) { memmove(gcand, gcand + 1, sizeof(int) * 5); ng = 5; }   // the nearest ones
                            gcand[ng++] = g;
                        }
                    }
                    fprintf(f, "    { Value* b_ = SP - %d;", arity);
                    for (int i = 0; i < arity; i++) {
                        uint8_t pt = ttParamType(ds, i);
                        if (ttIsRef(pt)) {
                            fprintf(f, " Value* rc%d_ = NULL; (void)rc%d_;", i, i);
                            if (ttIsRec(ttRefOf(pt))) fprintf(f, " RT%d rr%d_;", ttRefOf(pt) - TT_REC, i);
                        }
                        else if (ttIsRec(pt)) fprintf(f, " RT%d ra%d_;", pt - TT_REC, i);
                    }
                    fprintf(f, "\n    if (!pscalCellLocksNeeded() && !TT_EXC_PENDING()%s", sNativeFlBuiltin ? " && !pscalNativeBuiltinProfiling()" : "");
                    for (int i = 0; i < arity; i++) {
                        uint8_t pt = ttParamType(ds, i);
                        if (ttIsRef(pt)) {
                            uint8_t bt = ttRefOf(pt);
                            fprintf(f, " && (rc%d_ = pscalNativeRefCell(&b_[%d]))", i, i);
                            if (ttIsArrRef(pt)) { fprintf(f, " && VALUE_TYPE(*rc%d_) == TYPE_ARRAY", i); continue; }
                            if (recref && ttIsRec(bt) && ng) {
                                fprintf(f, " && ((rc%d_ >= vm->stack && rc%d_ < b_)", i, i);
                                for (int j = 0; j < ng; j++) fprintf(f, " || rc%d_ == pscalNativeGlobalCell(vm, %d)", i, gcand[j]);
                                fprintf(f, ")");
                            }
                            else if (recref) fprintf(f, " && rc%d_ >= vm->stack && rc%d_ < b_", i, i);
                            if (ttIsRec(bt)) fprintf(f, " && rt%d_pok(rc%d_) && rt%d_get(rc%d_, &rr%d_)", bt - TT_REC, i, bt - TT_REC, i, i);
                            else fprintf(f, " && VALUE_TYPE(*rc%d_) == %s", i, ttVarTypeName(bt));
                            for (int j = 0; recref && j < i; j++) if (ttIsRef(ttParamType(ds, j)) && !ttIsArrRef(ttParamType(ds, j))) fprintf(f, " && rc%d_ != rc%d_", i, j);
                        }
                        else if (ttIsArrVal(pt)) fprintf(f, " && VALUE_TYPE(b_[%d]) == TYPE_ARRAY", i);
                        else if (ttIsRec(pt)) fprintf(f, " && rt%d_get(&b_[%d], &ra%d_)", pt - TT_REC, i, i);
                        else if (pt == TT_N) fprintf(f, " && TT_ISN(VALUE_TYPE(b_[%d]))", i);
                        else if (pt == TT_FLT) fprintf(f, " && (VALUE_TYPE(b_[%d]) == TYPE_FLOAT || VALUE_TYPE(b_[%d]) == TYPE_DOUBLE)", i, i);
                        else fprintf(f, " && VALUE_TYPE(b_[%d]) == %s", i, ttVarTypeName(pt));
                    }
                    fprintf(f, " &&\n        (size_t)vm->frameCount + 2 < vm->frameCapacity && (size_t)(SP - vm->stack) + %d < vm->stackCommittedValues && !ATTN() && !NATIVE_DEEP()) {\n", ns + TT_MAXD + 2);
                    for (int i = 0; i < arity; i++) if (ttIsRec(ttParamType(ds, i))) fprintf(f, "      freeValue(&b_[%d]); b_[%d] = makeNil();\n", i, i);
                    fprintf(f, "      %s r_ = fl_%d(vm, b_, &vm->frames[vm->frameCount]", rtn, dt);
                    for (int i = 0; i < arity; i++) {
                        uint8_t pt = ttParamType(ds, i);
                        if (ttIsRef(pt) && ttIsRec(ttRefOf(pt))) fprintf(f, ", (RF){ &rr%d_, (Value*)((uintptr_t)&b_[%d] | 1u) }", i, i);
                        else if (ttIsRef(pt)) fprintf(f, ", (RF){ rc%d_, (Value*)((uintptr_t)&b_[%d] | 1u) }", i, i);
                        else if (ttIsArrVal(pt)) fprintf(f, ", &b_[%d]", i);
                        else if (ttIsRec(pt)) fprintf(f, ", ra%d_", i);
                        // A Double for a Single parameter: rounded, as the VM's call does.
                        else if (pt == TT_FLT) fprintf(f, ", (VALUE_TYPE(b_[%d]) == TYPE_FLOAT ? TT_UN_FLT(b_[%d]) : (double)(float)TT_UN_DBL(b_[%d]))", i, i, i);
                        else fprintf(f, ", TT_UN_%s(b_[%d])", ttSuffix(pt), i);
                    }
                    fprintf(f, ");\n");
                    for (int i = 0; i < arity; i++) {
                        uint8_t pt = ttParamType(ds, i);
                        if (ttIsRef(pt) && ttIsRec(ttRefOf(pt))) fprintf(f, "      rt%d_pw(rc%d_, rr%d_);\n", ttRefOf(pt) - TT_REC, i, i);
                    }
                    fprintf(f, "      if (__builtin_expect(r_.b == 0, 1)) { ");
                    for (int i = 0; i < arity; i++) {
                        uint8_t pt = ttParamType(ds, i);
                        if (ttIsRef(pt) || ttIsArrVal(pt)) fprintf(f, "freeValue(&b_[%d]); ", i);
                    }
                    if (ttIsRec(rt)) {
                        // Stored by the SET_LOCAL after the call: straight into the
                        // local's record where it can take it in place.
                        int q = pc + 4;
                        if (sNativeLive && q + 2 < n && start[q] && sNativeLive[q] && code[q] == SET_LOCAL && fc.code[q] == SET_LOCAL && sNativeLive[q + 2] && start[q + 2] &&
                            !(sNativeFusedRun && sNativeFusedRun[q] > 0))
                            fprintf(f, "if (rt%d_put(&slots[%d], r_.v)) { SP = b_; goto L%d; } ", rt - TT_REC, code[q + 1], q + 2);
                        fprintf(f, "rt%d_box(vm, &b_[0], r_.v); SP = b_ + 1; ", rt - TT_REC);
                    }
                    else if (rt) fprintf(f, "b_[0] = TT_BOX(%s, TT_TG_%s(r_.v)); SP = b_ + 1; ", ttVarTypeName(rt), ttSuffix(rt));
                    else fprintf(f, "SP = b_; ");
                    fprintf(f, "goto L%d; }\n"
                               "      vm->frames[vm->frameCount].return_address = vm->chunk->code + %d; vm->frameCount += (int)r_.b; goto dispatch_go; } }\n",
                            pc + 4, pc + 4);
                }
                fprintf(f, "    { long t_;\n");
                if (inl) {
                    int L = ds->locals_count;
                    fprintf(f, "      static Symbol* ps_ = NULL;\n");
                    fprintf(f, "      if (ps_ && (size_t)vm->frameCount < vm->frameCapacity && (size_t)(SP - vm->stack) + %d < vm->stackCommittedValues", L);
                    for (int i = 0; i < arity; i++) fprintf(f, " && VALUE_TYPE(SP[%d]) == %d", i - arity, (int)ds->type_def->children[i]->var_type);
                    fprintf(f, ") {\n"
                               "        vm->lastInstruction = vm->chunk->code + %d;\n"
                               "        CallFrame* fr_ = &vm->frames[vm->frameCount++];\n"
                               "        fr_->return_address = vm->chunk->code + %d; fr_->slots = SP - %d; fr_->function_symbol = ps_;\n"
                               "        fr_->locals_count = %d; fr_->upvalue_count = 0; fr_->upvalues = NULL; fr_->owns_upvalues = false;\n"
                               "        fr_->closureEnv = NULL; fr_->discard_result_on_return = false; fr_->vtable = NULL;\n",
                            pc, pc + 4, arity, L);
                    for (int i = 0; i < L; i++) fprintf(f, "        *SP++ = makeNil();\n");
                    fprintf(f, "        fr_->slotCount = %d; vm->ip = vm->chunk->code + %d; t_ = %d;\n"
                               "      } else {\n"
                               "        t_ = pscalNativeCallUserProc(vm, %d); if (t_ < 0) return INTERPRET_RUNTIME_ERROR;\n"
                               "        if (t_ == %d) { Symbol* s_ = vm->frames[vm->frameCount - 1].function_symbol;\n"
                               "          if (s_ && s_->locals_count == %d && s_->upvalue_count == 0) ps_ = s_; }\n"
                               "      }\n",
                            arity + L, dt, dt, pc, dt, L);
                } else {
                    fprintf(f, "      t_ = pscalNativeCallUserProc(vm, %d); if (t_ < 0) return INTERPRET_RUNTIME_ERROR;\n", pc);
                }
                fprintf(f, "      if (t_ == %d && !ATTN() && !NATIVE_DEEP()) { InterpretResult c_ = seg_%d(vm, vm->frameCount); if (c_ != NATIVE_CONT) return c_;\n"
                           "        if (vm->frameCount > 0 && vm->ip == vm->chunk->code + %d) { slots = vm->frames[vm->frameCount - 1].slots; goto L%d; } goto dispatch_go; }\n"
                           "      slots = vm->frames[vm->frameCount - 1].slots; if (ATTN()) goto dispatch; goto dispatch_go; }\n",
                        dt, dt, pc + 4, pc + 4);
                return;
            }
            fprintf(f, "    { long t_ = pscalNativeCallUserProc(vm, %d); if (t_ < 0) return INTERPRET_RUNTIME_ERROR; slots = vm->frames[vm->frameCount - 1].slots; if (ATTN()) goto dispatch; goto dispatch_go; }\n", pc);
            return;
        }
        case GET_GSLOT: {
            // An inline scalar global, copied as GET_GSLOT copies it.
            // Myself and TextAttr (first read sets it) stay in the VM.
            int g = (code[pc + 1] << 8) | code[pc + 2];
            const char* gname = (chunk->global_slot_names && g < chunk->global_slot_count) ? chunk->global_slot_names[g] : NULL;
            if (g == chunk->global_myself_slot || vmNativeIsPasExcSlot(chunk, g) || !gname) break;
            const char* dot = strrchr(gname, '.');
            if (strcasecmp(dot ? dot + 1 : gname, "textattr") == 0) break;
            fprintf(f, "    { ROOM(%d); Symbol* s_ = %d < vm->chunk->global_slot_count ? vm->chunk->global_slots[%d].symbol : NULL;\n"
                       "      if (s_ && s_->value && INLINE_T(VALUE_TYPE(*s_->value))) { SP[0] = *s_->value; SP++; }\n"
                       "      else if (s_ && s_->value && !vm->opt_disabled) { *SP++ = pscalNativeCopyCell(s_->value); } else STEP(%d); }\n",
                    pc, g, g, pc);
            return;
        }
        case CALL_BUILTIN: {
            // __pascal_to_ordinal(int, type), the Pascal front end's narrowing
            // of an argument: its handler called directly (it is pure).
            int ni = (code[pc + 1] << 8) | code[pc + 2];
            if (code[pc + 3] == 2 && ni < chunk->constants_count && VALUE_TYPE(chunk->constants[ni]) == TYPE_STRING &&
                AS_STRING(chunk->constants[ni]) && strcmp(AS_STRING(chunk->constants[ni]), "__pascal_to_ordinal") == 0) {
                fprintf(f, "    if (pscalNativeToOrdinal(vm)) goto L%d;\n", pc + 4);
            }
        }
        /* fall through */
            // Back at the next instruction unless the builtin moved ip (an
            // exception) or needs attention; the frame's slots reread.
            fprintf(f, "    { int r_ = pscalNativeCallBuiltin(vm, %d); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK;\n"
                       "      if (vm->frameCount == 0 || vm->ip != vm->chunk->code + %d || ATTN()) goto dispatch; slots = vm->frames[vm->frameCount - 1].slots; }\n", pc, pc + 4);
            return;
        case CALL_HOST:
            // Back at the next instruction unless the host function moved ip
            // or needs attention; the frame's slots reread.
            fprintf(f, "    { int r_ = pscalNativeCallHost(vm, %d); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; if (r_ == 3) STEP(%d);\n"
                       "      if (vm->frameCount == 0 || vm->ip != vm->chunk->code + %d || ATTN()) goto dispatch; slots = vm->frames[vm->frameCount - 1].slots; }\n", pc, pc, pc + 2);
            return;
        case CALL_BUILTIN_PROC:
            // Back at the next instruction unless the builtin moved ip (an
            // exception) or needs attention; the frame's slots reread.
            fprintf(f, "    { int r_ = pscalNativeCallBuiltinProc(vm, %d); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK;\n"
                       "      if (vm->frameCount == 0 || vm->ip != vm->chunk->code + %d || ATTN()) goto dispatch; slots = vm->frames[vm->frameCount - 1].slots; }\n", pc, pc + 6);
            return;
        case RETURN:
        case EXIT:
            // pscalNativeReturn's common case in place (a caller to return to,
            // nothing captured or owned, a result already of the declared type,
            // only inline scalars below it), and then, for a directly called
            // routine, straight back to the C that called it.
            if (getenv("PSCAL_NATIVE_NO_INLINE_FRAME") == NULL) {
                fprintf(f, "    if (vm->frameCount > 1 && vm->openCaptureCount == 0 && vm->boxedLocalCount == 0 && !atomic_load_explicit(&vm->foreignCapturePending, memory_order_relaxed)) {\n"
                           "      CallFrame* fr_ = &vm->frames[vm->frameCount - 1]; Symbol* fs_ = fr_->function_symbol;\n"
                           "      if (fs_ && !fr_->closureEnv && !fr_->owns_upvalues && !fr_->discard_result_on_return && SP > fr_->slots) {\n"
                           "        int has_ = fs_->type != TYPE_VOID; Value* end_ = has_ ? SP - 1 : SP;\n"
                           "        if (!has_ || VALUE_TYPE(*end_) == fs_->type) {\n"
                           "          Value* sl_ = fr_->slots; while (sl_ < end_ && INLINE_T(VALUE_TYPE(*sl_))) sl_++;\n"
                           "          if (sl_ == end_) { Value r_ = has_ ? *end_ : makeVoid(); vm->ip = fr_->return_address; SP = fr_->slots; fr_->slotCount = 0; vm->frameCount--;\n"
                           "            if (has_) *SP++ = r_; if (vm->frameCount < depth_) return NATIVE_CONT; goto dispatch; } } } }\n");
            }
            fprintf(f, "    { int r_ = pscalNativeReturn(vm); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; goto dispatch; }\n");
            return;
        case INC_LOCAL:
        case DEC_LOCAL:
            fprintf(f, "    if (!pscalNativeAdjustLocal(vm, %d, %d)) return INTERPRET_RUNTIME_ERROR;\n", code[pc + 1], op == INC_LOCAL ? 1 : -1);
            return;
        case RESET_LOCAL:
            fprintf(f, "    if (INLINE_T(VALUE_TYPE(slots[%d]))) slots[%d] = makeNil(); else STEP(%d);\n", code[pc + 1], code[pc + 1], pc);
            return;
        case GET_LOCAL_ADDRESS: {
            int s = code[pc + 1];
            if (pc + 3 < n && code[pc + 2] == LOAD_ELEMENT_VALUE && code[pc + 3] == 1) {
                fprintf(f, "    if (pscalNativeElemLoadLocal(vm, %d)) goto L%d; else STEP(%d);\n", s, pc + 4, pc);
                return;
            }
            if (pc + 6 < n && code[pc + 2] == LOAD_ELEMENT_VALUE_CONST) {
                uint32_t k = ((uint32_t)code[pc + 3] << 24) | ((uint32_t)code[pc + 4] << 16) | ((uint32_t)code[pc + 5] << 8) | code[pc + 6];
                fprintf(f, "    if (pscalNativeElemLoadLocalConst(vm, %d, %uu)) goto L%d; else STEP(%d);\n", s, k, pc + 7, pc);
                return;
            }
            // A var argument: the address goes straight to a routine. The
            // VM's in-place inc/dec and borrowed address apply only before a
            // builtin call or an indexing instruction, so it pushes a plain
            // pointer to the slot here.
            // Before a builtin procedure (New, Dispose, Inc of a non-Integer)
            // the VM makes the same plain pointer, its in-place Inc/Dec aside,
            // which the builtin's own Inc/Dec shortcut matches.
            // Inc(x) / Dec(x) on a local: done on the slot, as the VM's
            // shortcut does it through the address, without making one.
            if (!exc && pc + 7 < n && code[pc + 2] == CALL_BUILTIN_PROC && code[pc + 7] == 1) {
                fprintf(f, "    if (pscalNativeIncDecLocal(vm, %d, %d)) goto L%d;\n", s, pc + 2, pc + 8);
            }
            if (pc + 2 < n && (code[pc + 2] == CALL_USER_PROC || code[pc + 2] == CALL_BUILTIN_PROC)) {
                fprintf(f, "    ROOM(%d); *SP++ = makePointer(&slots[%d], NULL);\n", pc, s);
                return;
            }
            if (!exc && pc + 7 < n && code[pc + 2] == GET_LOCAL && code[pc + 4] == GET_CHAR_ADDRESS &&
                code[pc + 5] == SWAP && code[pc + 6] == SET_INDIRECT) {
                fprintf(f, "    if (pscalNativeLocalCharStore(vm, %d, %d)) goto L%d;\n", s, code[pc + 3], pc + 7);
            }
            if (!exc && pc + 3 < n && code[pc + 2] == SWAP && code[pc + 3] == SET_INDIRECT) {
                fprintf(f, "    { VarType st_ = VALUE_TYPE(SP[-1]);\n");
                fprintf(f, "      if (VALUE_TYPE(slots[%d]) == st_ && st_ != TYPE_VOID && INLINE_T(st_)) { slots[%d].bits = SP[-1].bits; SP--; goto L%d; }\n"
                           "      else if (pscalNativeStoreLocalAddr(vm, %d, %d)) return INTERPRET_RUNTIME_ERROR; else goto L%d; }\n", s, s, pc + 4, s, pc, pc + 4);
                return;
            }
            // Anywhere else the VM's result is a plain pointer to the slot
            // (its borrowed address and in-place shortcuts come to the same).
            fprintf(f, "    ROOM(%d); *SP++ = makePointer(&slots[%d], NULL);\n", pc, s);
            return;
        }
        case SWAP:
            fprintf(f, "    { Value t_ = SP[-1]; SP[-1] = SP[-2]; SP[-2] = t_; }\n");
            return;
        case GET_INDIRECT:
            fprintf(f, "    if (!pscalNativeGetIndirect(vm)) STEP(%d);\n", pc);
            return;
        case SET_INDIRECT:
            fprintf(f, "    { int r_ = pscalNativeSetIndirect(vm, %d); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) STEP(%d); }\n", pc, pc);
            return;
        case GET_CHAR_FROM_STRING:
            fprintf(f, "    if (!pscalNativeCharFromString(vm)) STEP(%d);\n", pc);
            return;
        case IN:
            fprintf(f, "    if (!pscalNativeIn(vm)) STEP(%d);\n", pc);
            return;
        case GET_GSLOT_ADDRESS: {
            // Myself stays in the VM. `g := v` is one store; anywhere else a
            // plain pointer to the global's cell, as for a local.
            int g = (code[pc + 1] << 8) | code[pc + 2];
            if (g >= chunk->global_slot_count || g == chunk->global_myself_slot || vmNativeIsPasExcSlot(chunk, g)) break;
            if (pc + 4 < n && code[pc + 3] == SWAP && code[pc + 4] == SET_INDIRECT) {
                fprintf(f, "    if (pscalNativeStoreGlobalAddr(vm, %d, %d)) return INTERPRET_RUNTIME_ERROR;\n", g, pc);
                if (pc + 5 < n) fprintf(f, "    goto L%d;\n", pc + 5);
                return;
            }
            fprintf(f, "    { Value* c_ = pscalNativeGlobalCell(vm, %d); if (!c_) STEP(%d); ROOM(%d); *SP++ = makePointer(c_, NULL); }\n", g, pc, pc);
            return;
        }
        case GET_FIELD_ADDRESS:
            fprintf(f, "    vm->lastInstruction = vm->chunk->code + %d; vm->ip = vm->chunk->code + %d;\n"
                       "    if (pscalNativeGetFieldAddress(vm, %d) != INTERPRET_OK) return INTERPRET_RUNTIME_ERROR;\n", pc, pc + 2, code[pc + 1]);
            return;
        case LOAD_ELEMENT_VALUE:
            // The VM's case, called; a raised Pascal exception moves ip.
            fprintf(f, "    vm->ip = vm->chunk->code + %d; vm->lastInstruction = vm->chunk->code + %d;\n"
                       "    if (pscalNativeLoadElementValue(vm, %d) != INTERPRET_OK) return INTERPRET_RUNTIME_ERROR;\n"
                       "    if (vm->ip != vm->chunk->code + %d || ATTN()) goto dispatch;\n", pc + 2, pc, code[pc + 1], pc + 2);
            return;
        case MAKE_SET_SINGLETON:
            // s + [x] (Include) with x in s already is s: no set is made.
            if (pc + 2 < n && code[pc + 1] == ADD) fprintf(f, "    if (pscalNativeSetHasTop(vm)) goto L%d;\n", pc + 2);
            fprintf(f, "    if (!pscalNativeSetSingleton(vm)) STEP(%d);\n", pc);
            return;
        case AND: case OR: case XOR: case SHL: case SHR:
            fprintf(f, "    { Value o_; if (INLINE_T(VALUE_TYPE(SP[-2])) && INLINE_T(VALUE_TYPE(SP[-1])) && pscalNativeLogicOp(%d, &SP[-2], &SP[-1], &o_)) { SP[-2] = o_; SP--; } else STEP(%d); }\n", op, pc);
            return;
        case NOT:
            fprintf(f, "    if (VALUE_TYPE(SP[-1]) == TYPE_BOOLEAN) SP[-1] = makeBoolean(!AS_BOOLEAN(SP[-1])); else STEP(%d);\n", pc);
            return;
        case TO_BOOL:
            fprintf(f, "    if (VALUE_TYPE(SP[-1]) != TYPE_BOOLEAN) STEP(%d);\n", pc);
            return;
        case DUP:
            fprintf(f, "    ROOM(%d); if (INLINE_T(VALUE_TYPE(SP[-1]))) { SP[0] = SP[-1]; SP++; } else STEP(%d);\n", pc, pc);
            return;
        case POP:
            fprintf(f, "    if (INLINE_T(VALUE_TYPE(SP[-1]))) { SP--; } else STEP(%d);\n", pc);
            return;
        case JUMP: {
            int target = next + vmNativeRel32(code + pc + 1);
            if (target >= 0 && target < n && start[target]) {
                if (target <= pc) fprintf(f, "    if (ATTN()) { vm->ip = vm->chunk->code + %d; ATTEND(); }\n", target);
                fprintf(f, "    goto L%d;\n", target);
                return;
            }
            break;
        }
        case JUMP_IF_FALSE: {
            int target = next + vmNativeRel32(code + pc + 1);
            if (target >= 0 && target < n && start[target]) {
                if (target <= pc) {
                    fprintf(f, "    if (VALUE_TYPE(SP[-1]) == TYPE_BOOLEAN) { SP--; if (!AS_BOOLEAN(SP[0])) { if (ATTN()) { vm->ip = vm->chunk->code + %d; ATTEND(); } goto L%d; } } else STEP(%d);\n", target, target, pc);
                } else {
                    fprintf(f, "    if (VALUE_TYPE(SP[-1]) == TYPE_BOOLEAN) { SP--; if (!AS_BOOLEAN(SP[0])) goto L%d; } else STEP(%d);\n", target, pc);
                }
                return;
            }
            break;
        }
        case NEGATE:
            // NEGATE's integer case for an Int32 that is not the lowest, and
            // its Double case; a Single stays a Single only in Pascal, so it
            // is left to the VM with every other type.
            fprintf(f, "    if (VALUE_TYPE(SP[-1]) == TYPE_INT32 && VAL_INT(SP[-1]) != INT32_MIN) SP[-1] = pscalIntResultLike1(SP[-1], -(long long)VAL_INT(SP[-1]));\n");
            fprintf(f, "    else if (VALUE_TYPE(SP[-1]) == TYPE_DOUBLE) SP[-1].bits = pscalBoxDouble(-VAL_REAL64(SP[-1]));\n");
            fprintf(f, "    else STEP(%d);\n", pc);
            return;
        case ADD:
        case SUBTRACT:
        case MULTIPLY:
        case EQUAL:
        case NOT_EQUAL:
        case GREATER:
        case GREATER_EQUAL:
        case LESS:
        case LESS_EQUAL:
        case INT_DIV:
        case MOD:
        case DIVIDE:
            vmNativeEmitBinary(f, op, "SP[-2]", "SP[-1]", "SP--;", "STEP", pc);
            return;
        default:
            break;
    }
    fprintf(f, "    STEP(%d);\n", pc);
}

// True when the instruction at pc has no fast path: its C is STEP alone.
static bool vmNativeIsPlainStep(BytecodeChunk* chunk, const BytecodeChunk* fcp, const bool* start, bool exc, int pc) {
    char* buf = NULL;
    size_t sz = 0;
    FILE* m = open_memstream(&buf, &sz);
    if (!m) return false;
    vmNativeEmitInstr(m, chunk, fcp, start, exc, pc);
    fclose(m);
    char want[64];
    snprintf(want, sizeof(want), "    STEP(%d);\n", pc);
    bool plain = buf && strcmp(buf, want) == 0;
    free(buf);
    return plain;
}

// Marks where each routine starts, for one C function per routine.
static void vmNativeMarkRoutines(HashTable* table, const bool* start, bool* seg, int n, int depth) {
    if (!table || depth > 32) return;
    for (int i = 0; i < HASHTABLE_SIZE; ++i) {
        for (Symbol* entry = table->buckets[i]; entry; entry = entry->next) {
            Symbol* r = resolveSymbolAlias(entry);
            if (r && r->is_defined && r->bytecode_address >= 0 && r->bytecode_address < n && start[r->bytecode_address]) {
                seg[r->bytecode_address] = true;
            }
            if (entry->type_def && entry->type_def->symbol_table) {
                vmNativeMarkRoutines((HashTable*)entry->type_def->symbol_table, start, seg, n, depth + 1);
            }
        }
    }
}

// Level 3, first step: typed regions. Inside a routine, a stretch of
// integer, real and boolean code -- loops included -- runs with its operand
// stack and its locals in C variables of a fixed type (int64_t or double),
// chosen from the routine's parameter types and what its stores store. Every
// store to a local is also written to the VM's slot, so leaving the region
// anywhere (a call, an instruction it does not cover, a check that fails)
// needs nothing but the operand stack moved back to the VM's. Every value the
// region takes from memory (a local's slot on first use, a global, the stack
// where it is entered) has its type checked, so a wrong guess costs speed,
// never a different result; an operation whose result the VM would type
// differently (an Integer sum that overflows into an Int64, a zero divisor)
// leaves the region and runs in the ordinary C.
// TT_FLT: a Single constant (fpc's type for a literal such as 0.5), only
// beside a Double, where the VM computes in double and gives a Double.
static bool ttIsInt(uint8_t t) { return t == TT_I32 || t == TT_I64; }
static bool ttIsNum(uint8_t t) { return ttIsInt(t) || t == TT_DBL; }

static void ttPropose(TTCtx* c, int sl, uint8_t v) {
    uint8_t p = c->prop[sl];
    if (ttIsSmall(v) && !sNativeU8) { c->prop[sl] = TT_CONFLICT; return; }
    // A local declared Single holds a Single whatever number is stored.
    if (sl < 64 && (c->lsgl & (1ULL << sl))) {
        if (p == TT_CONFLICT) return;
        c->prop[sl] = v == TT_FLT || v == TT_DBL || v == TT_I32 || v == TT_I64 ? TT_FLT : TT_CONFLICT;
        return;
    }
    // A Single (a literal such as 0.0) is taken to be stored into a Double.
    if (v == TT_FLT) v = TT_DBL;
    if (p == TT_CONFLICT || p == v) return;
    if (p == TT_NONE) { c->prop[sl] = v == TT_N ? TT_CONFLICT : v; return; }
    if (ttIsSmall(p) && v == TT_I32) return;
    if (ttIsSmall(v) && ttIsInt(p)) return;
    // A store converts to the slot's type (its first store's).
    if (p == TT_U32 && ttIsExt(v)) return;
    if (p == TT_U64 && (ttIsExt(v) || ttIsSmall(v))) return;
    if (p == TT_I64 && (v == TT_U32 || v == TT_N)) return;
    if ((p == TT_I32 && v == TT_DBL) || (p == TT_DBL && v == TT_I32)) { c->prop[sl] = TT_DBL; return; }
    if ((p == TT_I32 && v == TT_I64) || (p == TT_I64 && v == TT_I32)) { c->prop[sl] = TT_I64; return; }
    c->prop[sl] = TT_CONFLICT;
}

// A global the region may read or store: an inline scalar of a type it
// handles, and not one the VM treats specially (Myself, the Pascal exception
// globals, TextAttr).
static bool ttGlobalOk(const TTCtx* c, int g) {
    BytecodeChunk* chunk = c->chunk;
    if (g < 0 || g >= chunk->global_slot_count || !c->gtype || !c->gtype[g]) return false;
    if (g == chunk->global_myself_slot || vmNativeIsPasExcSlot(chunk, g)) return false;
    const char* gname = chunk->global_slot_names ? chunk->global_slot_names[g] : NULL;
    if (!gname) return false;
    const char* dot = strrchr(gname, '.');
    return strcasecmp(dot ? dot + 1 : gname, "textattr") != 0;
}

// An element access regions do in C, starting at pc: the array's base
// (0: a local holding the array, GET_LOCAL_ADDRESS; 1: a local pointing to
// it, GET_LOCAL, as a var parameter does; 2: a global), its slot, whether it
// is a store (GET_ELEMENT_ADDRESS; SWAP; SET_INDIRECT) or a read
// (LOAD_ELEMENT_VALUE), each of one index, and the bytes it covers. With
// GET_FIELD_ADDRESS[16] f after the base, the array is that field of the
// record there (Sim.F[i]): *fname is f's constant, else -1, and *et the
// element type the region assumes. False where pc starts no such access.
// With a constant index (Perm[0]: LOAD_ELEMENT_VALUE_CONST flat, or
// GET_ELEMENT_ADDRESS_CONST flat; SWAP; SET_INDIRECT) no index is on the
// stack: sTTElemFlat is the element's place from the array's first, else -1.
static PSCAL_THREAD_LOCAL long long sTTElemFlat = -1;
static PSCAL_THREAD_LOCAL bool sNativeConstElems = false;
// Two indexes (G[I, J]: both on the stack, the last on top) outside frameless
// routines and array fields: sTTElemDims is how many the access at pc has.
static PSCAL_THREAD_LOCAL int sTTElemDims = 1;
static PSCAL_THREAD_LOCAL bool sNativeDims2 = false;
static bool ttElem(const TTCtx* c, int pc, int* base, int* slot, bool* store, int* len, int* fname, uint8_t* et) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    int n = ch->count;
    uint8_t op = code[pc];
    int bl;
    *fname = -1;
    *et = TT_NONE;
    if (op == GET_LOCAL_ADDRESS || op == GET_LOCAL) { bl = 2; *base = op == GET_LOCAL ? 1 : 0; *slot = code[pc + 1]; }
    else if (op == GET_GSLOT_ADDRESS) { bl = 3; *base = 2; *slot = (code[pc + 1] << 8) | code[pc + 2]; }
    else return false;
    int e = pc + bl;
    if (e + 2 < n && (code[e] == GET_FIELD_ADDRESS || code[e] == GET_FIELD_ADDRESS16)) {
        bool wide = code[e] == GET_FIELD_ADDRESS16;
        *fname = wide ? ((code[e + 1] << 8) | code[e + 2]) : code[e + 1];
        bl += wide ? 3 : 2;
        e = pc + bl;
        if (*fname >= ch->constants_count || !sNativeFaet || !sNativeFaet[*fname]) return false;
    }
    sTTElemFlat = -1;
    sTTElemDims = 1;
    if (e + 4 < n && (code[e] == LOAD_ELEMENT_VALUE_CONST || code[e] == GET_ELEMENT_ADDRESS_CONST) && sNativeConstElems) {
        long long flat = (long long)(((uint32_t)code[e + 1] << 24) | ((uint32_t)code[e + 2] << 16) | ((uint32_t)code[e + 3] << 8) | code[e + 4]);
        if (code[e] == LOAD_ELEMENT_VALUE_CONST) { *store = false; *len = bl + 5; }
        else if (e + 6 < n && code[e + 5] == SWAP && code[e + 6] == SET_INDIRECT) { *store = true; *len = bl + 7; }
        else return false;
        sTTElemFlat = flat;
    } else {
        if (e + 1 >= n || (code[e + 1] != 1 && !(code[e + 1] == 2 && sNativeDims2 && !c->fl && *fname < 0))) return false;
        sTTElemDims = code[e + 1];
        if (code[e] == LOAD_ELEMENT_VALUE) { *store = false; *len = bl + 2; }
        else if (code[e] == GET_ELEMENT_ADDRESS && e + 3 < n && code[e + 2] == SWAP && code[e + 3] == SET_INDIRECT) { *store = true; *len = bl + 4; }
        else return false;
    }
    if (*base == 2) {
        int g = *slot;
        if (g >= ch->global_slot_count || g == ch->global_myself_slot || vmNativeIsPasExcSlot(ch, g)) return false;
        if (*fname >= 0) { *et = sNativeFaet[*fname]; return true; }
        *et = c->gaet ? c->gaet[g] : TT_NONE;
        return *et != TT_NONE && !(sTTElemDims == 2 && *et == TT_U8);
    }
    if (*slot >= TT_MAXL) return false;
    *et = *fname >= 0 ? sNativeFaet[*fname] : c->aet[*slot];
    return *et != TT_NONE && !(sTTElemDims == 2 && *et == TT_U8);
}

// The arrays a routine's regions index, each with a number while the
// routine's C is written: what a region found out about one (that it is an
// array of one dimension with its elements in place, its bounds, for a store
// that it and its record are unshared) holds until the region is left, since
// a region only reads and stores elements: it calls nothing, assigns no
// array and no record, and resizes nothing. So each is checked once per
// entry (am<k>_, as<k>_ in the C) and an access is a bounds check and the element.
#define TT_AKEYS 64
typedef struct { int eb, es, ef; } TTAKey;
static PSCAL_THREAD_LOCAL TTAKey sTTAKey[TT_AKEYS];
static PSCAL_THREAD_LOCAL int sTTAKeyN = 0;
// The scalar globals a function's regions keep in C variables (gv<k>_) for a
// region's run: read from its cell the first time (gm_), every store written
// to the cell as well, so the cell is right wherever the region is left.
// Sound because a region calls nothing and runs this way only while this is
// the one thread (lk_): nothing else can store to the cell meanwhile.
#define TT_GKEYS 64
static PSCAL_THREAD_LOCAL int sTTGKey[TT_GKEYS];
static PSCAL_THREAD_LOCAL int sTTGKeyN = 0;
static int ttGKey(int g, bool add) {
    for (int i = 0; i < sTTGKeyN; i++) if (sTTGKey[i] == g) return i;
    if (!add || sTTGKeyN >= TT_GKEYS) return -1;
    sTTGKey[sTTGKeyN] = g;
    return sTTGKeyN++;
}
static int ttAKey(int eb, int es, int ef, bool add) {
    for (int i = 0; i < sTTAKeyN; i++) if (sTTAKey[i].eb == eb && sTTAKey[i].es == es && sTTAKey[i].ef == ef) return i;
    if (!add || sTTAKeyN >= TT_AKEYS) return -1;
    sTTAKey[sTTAKeyN] = (TTAKey){ eb, es, ef };
    return sTTAKeyN++;
}

// An array constant's element read (CX[K], WGT[0]) regions do in C, starting
// at pc: CONSTANT[16] k; LOAD_ELEMENT_VALUE 1 with the index on the stack
// (*flat -1), or CONSTANT[16] k; LOAD_ELEMENT_VALUE_CONST flat. The constant
// is an unpacked array of one dimension whose elements all have one scalar
// type (*et), checked again on every read.
static bool ttConstElem(const TTCtx* c, int pc, int* idx, long long* flat, int* len, uint8_t* et) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    int n = ch->count;
    uint8_t op = code[pc];
    if (op != CONSTANT && op != CONSTANT16) return false;
    int cl = op == CONSTANT ? 2 : 3;
    if (pc + cl + 1 >= n) return false;
    *idx = op == CONSTANT ? code[pc + 1] : ((code[pc + 1] << 8) | code[pc + 2]);
    if (*idx >= ch->constants_count) return false;
    const Value* cv = &ch->constants[*idx];
    if (VALUE_TYPE(*cv) != TYPE_ARRAY) return false;
    ArrayObj* a = PSCAL_VALUE_PTR(*cv, ArrayObj);
    if (!a || a->dimensions != 1 || a->is_packed || !a->elements || !a->lower_bounds || !a->upper_bounds) return false;
    long long cnt = (long long)a->upper_bounds[0] - a->lower_bounds[0] + 1;
    if (cnt < 1 || cnt > 4096) return false;
    uint8_t t = ttFromVarType(VALUE_TYPE(a->elements[0]));
    for (long long i = 1; i < cnt && t; i++) if (ttFromVarType(VALUE_TYPE(a->elements[i])) != t) t = TT_NONE;
    if (!t) return false;
    *et = t;
    if (code[pc + cl] == LOAD_ELEMENT_VALUE && code[pc + cl + 1] == 1) { *flat = -1; *len = cl + 2; return true; }
    if (code[pc + cl] == LOAD_ELEMENT_VALUE_CONST && pc + cl + 4 < n) {
        const uint8_t* q = code + pc + cl + 1;
        *flat = ((long long)q[0] << 24) | ((long long)q[1] << 16) | ((long long)q[2] << 8) | q[3];
        *len = cl + 5;
        return *flat < cnt;
    }
    return false;
}

// A record field's read or store regions do in C, starting at pc: the
// record's base (0: a local holding it, GET_LOCAL_ADDRESS; 1: a local
// pointing to it, GET_LOCAL; 2: a global, GET_GSLOT_ADDRESS), optionally an
// element of the array there of one index (GET_ELEMENT_ADDRESS 1), then
// LOAD_FIELD_VALUE_BY_NAME[16] f, or GET_FIELD_ADDRESS[16] f; SWAP;
// SET_INDIRECT. The field's type is the one record types declare for that
// name (c->ftype), checked on every access. False where pc starts none.
static PSCAL_THREAD_LOCAL bool sNativeElemRecs = false;
typedef struct { int base, slot, len, name, fj, rj; bool elem, store; uint8_t t, rk; } TTField;
static bool ttField(const TTCtx* c, int pc, TTField* fd) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    int n = ch->count;
    uint8_t op = code[pc];
    int bl;
    fd->fj = -1;
    fd->rj = -1;
    fd->rk = 0;
    if (!c->ftype && !c->fl) return false;
    if (op == GET_LOCAL_ADDRESS || op == GET_LOCAL) { bl = 2; fd->base = op == GET_LOCAL ? 1 : 0; fd->slot = code[pc + 1]; }
    else if (op == GET_GSLOT_ADDRESS) { bl = 3; fd->base = 2; fd->slot = (code[pc + 1] << 8) | code[pc + 2]; }
    else return false;
    int e = pc + bl;
    fd->elem = false;
    if (e + 1 < n && code[e] == GET_ELEMENT_ADDRESS && code[e + 1] == 1) { fd->elem = true; e += 2; }
    if (e >= n) return false;
    uint8_t fo = code[e];
    bool wide = fo == LOAD_FIELD_VALUE_BY_NAME16 || fo == GET_FIELD_ADDRESS16;
    int fl = wide ? 3 : 2;
    if (e + fl > n) return false;
    fd->name = wide ? ((code[e + 1] << 8) | code[e + 2]) : code[e + 1];
    if (fo == LOAD_FIELD_VALUE_BY_NAME || fo == LOAD_FIELD_VALUE_BY_NAME16) { fd->store = false; fd->len = e + fl - pc; }
    else if ((fo == GET_FIELD_ADDRESS || fo == GET_FIELD_ADDRESS16) && e + fl + 1 < n && code[e + fl] == SWAP &&
             code[e + fl + 1] == SET_INDIRECT) { fd->store = true; fd->len = e + fl + 2 - pc; }
    else return false;
    if (fd->name >= ch->constants_count) return false;
    // Frameless: a field of a local holding a flat record (its C struct's).
    if (c->fl && fd->base == 0 && !fd->elem && fd->slot < TT_MAXL && ttIsRec(c->ltype[fd->slot])) {
        fd->fj = ttRecField(ch, c->ltype[fd->slot], fd->name);
        if (fd->fj < 0) return false;
        fd->t = sTTRec[c->ltype[fd->slot] - TT_REC].ft[fd->fj];
        return true;
    }
    // Frameless: a field of the flat record a var parameter refers to.
    if (c->fl && fd->base == 1 && !fd->elem && fd->slot < TT_MAXL && ttIsRef(c->ltype[fd->slot]) && ttIsRec(ttRefOf(c->ltype[fd->slot]))) {
        uint8_t rt = ttRefOf(c->ltype[fd->slot]);
        fd->fj = ttRecField(ch, rt, fd->name);
        if (fd->fj < 0) return false;
        fd->t = sTTRec[rt - TT_REC].ft[fd->fj];
        return true;
    }
    // An element of an array of flat records: the field by its place in
    // the record type (the element's shape is checked where it is reached).
    // Frameless: of a global array, of an array parameter by reference, or
    // (read only) of one by value.
    bool fl_elem = c->fl && sNativeArrRefs && fd->elem &&
                   (fd->base == 2 ||
                    (fd->slot < TT_MAXL && (fd->base == 1 ? ttIsRef(c->ltype[fd->slot]) && ttIsArr(ttRefOf(c->ltype[fd->slot]))
                                                        : ttIsArr(c->ltype[fd->slot]) && !fd->store)));
    if ((!c->fl || fl_elem) && fd->elem && sNativeElemRecs) {
        uint8_t rk = TT_NONE;
        if (fd->base == 2) {
            int g = fd->slot;
            if (sNativeGaer && g < ch->global_slot_count && g != ch->global_myself_slot && !vmNativeIsPasExcSlot(ch, g)) rk = sNativeGaer[g];
        } else if (fd->slot < TT_MAXL) rk = c->aer[fd->slot];
        int j = ttIsRec(rk) ? ttRecField(ch, rk, fd->name) : -1;
        if (j >= 0 && !ttIsRec(sTTRec[rk - TT_REC].ft[j])) { fd->rk = rk; fd->rj = j; fd->t = sTTRec[rk - TT_REC].ft[j]; return true; }
    }
    if (!c->ftype || !c->ftype[fd->name]) return false;
    fd->t = c->ftype[fd->name];
    if (fd->base == 2) {
        int g = fd->slot;
        if (g >= ch->global_slot_count || g == ch->global_myself_slot || vmNativeIsPasExcSlot(ch, g)) return false;
    }
    return true;
}

// A record field's cell kept for a region's run (fm<k>_, fc<k>_, fx<k>_ in
// the C): which record a local, a pointer local, a global or an array's
// element holds, where its field is and that a store may write it all hold
// until the region is left, for the reasons an array's facts do. So a field
// access is checked in full once per entry, and for an element's field once
// per index: the next access through the same key with the same index is the
// cell's read or store. A key is the base, the field, read or store and, for
// an element, where its index came from (the local read just before, else
// the site itself), so Sys[I].X and Sys[J].X do not take turns in one key.
#define TT_RKEYS 48
typedef struct { int base, slot, src; } TTRKey;
static PSCAL_THREAD_LOCAL TTRKey sTTRKey[TT_RKEYS];
static PSCAL_THREAD_LOCAL int sTTRKeyN = 0;
#define TT_FKEYS 128
typedef struct { int base, slot, src, name; bool elem, store; } TTFKey;
static PSCAL_THREAD_LOCAL TTFKey sTTFKey[TT_FKEYS];
static PSCAL_THREAD_LOCAL int sTTFKeyN = 0;
// Where the index of an element access at pc came from: the local or global
// read just before it, else the site itself.
static int ttIndexSrc(const TTCtx* c, int pc) {
    int prev = -1;
    for (int q = c->lo; q < pc; q += getInstructionLength(c->chunk, q)) prev = q;
    if (prev >= 0 && c->chunk->code[prev] == GET_LOCAL && prev + 2 == pc) return c->chunk->code[prev + 1];
    // (A global too: Pts[I] with I the program's own variable.)
    if (prev >= 0 && c->chunk->code[prev] == GET_GSLOT && prev + 3 == pc && !getenv("PSCAL_NATIVE_NO_GSLOT_INDEX_KEY"))
        return 1000 + ((c->chunk->code[prev + 1] << 8) | c->chunk->code[prev + 2]);
    return -pc - 1;
}
// An array's element record kept for a region's run (em<k>_, er<k>_, ex<k>_,
// ew<k>_ in the C): the element at one index, a record of its array's flat
// record type, and whether a store may write its fields. The next access
// through the same key with the same index is a field at its offset.
static int ttRKey(const TTCtx* c, int pc, const TTField* fd, bool add) {
    int src = ttIndexSrc(c, pc);
    for (int i = 0; i < sTTRKeyN; i++) if (sTTRKey[i].base == fd->base && sTTRKey[i].slot == fd->slot && sTTRKey[i].src == src) return i;
    if (!add || sTTRKeyN >= TT_RKEYS) return -1;
    sTTRKey[sTTRKeyN] = (TTRKey){ fd->base, fd->slot, src };
    return sTTRKeyN++;
}
static int ttFKey(const TTCtx* c, int pc, const TTField* fd, bool add) {
    int src = fd->elem ? ttIndexSrc(c, pc) : 0;
    for (int i = 0; i < sTTFKeyN; i++) {
        const TTFKey* k = &sTTFKey[i];
        if (k->base == fd->base && k->slot == fd->slot && k->src == src && k->name == fd->name && k->elem == fd->elem && k->store == fd->store) return i;
    }
    if (!add || sTTFKeyN >= TT_FKEYS) return -1;
    sTTFKey[sTTFKeyN] = (TTFKey){ fd->base, fd->slot, src, fd->name, fd->elem, fd->store };
    return sTTFKeyN++;
}

// A CALL_BUILTIN regions do in C: 1 for __pascal_to_ordinal, 2 for
// __pas_shift, each with its last argument (a type, a shift's kind) a
// constant pushed just before the call; 0 for anything else.
static int ttBuiltinKind(const TTCtx* c, int pc, long long* k) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (code[pc] != CALL_BUILTIN || c->jt[pc]) return 0;
    int ni = (code[pc + 1] << 8) | code[pc + 2];
    if (ni >= ch->constants_count || VALUE_TYPE(ch->constants[ni]) != TYPE_STRING || !AS_STRING(ch->constants[ni])) return 0;
    const char* name = AS_STRING(ch->constants[ni]);
    // 3..7: sqrt, sin, cos, exp, ln of one argument (vmBuiltinSqrt and the
    // rest: the double function on the argument as a double, a Double); 8:
    // abs of a Double (vmBuiltinAbs's fabsl, a Double).
    static const char* const kMath[] = { "sqrt", "sin", "cos", "exp", "ln", "abs" };
    for (int m = 0; m < 6; m++) {
        if (strcmp(name, kMath[m]) == 0) { *k = 0; return code[pc + 3] == 1 ? 3 + m : 0; }
    }
    // 9: __pas_value_array of a flat record in a frameless routine, a copy
    // of the value (its C struct already is one).
    if (strcmp(name, "__pas_value_array") == 0) { *k = 0; return c->fl && code[pc + 3] == 1 ? 9 : 0; }
    // 10: byte(x) of an integer in a frameless routine (vmBuiltinToByte: its
    // low eight bits, a Byte).
    if (strcmp(name, "byte") == 0) { *k = 0; return c->fl && sNativeU8 && sNativeArrRefs && code[pc + 3] == 1 ? 10 : 0; }
    // 11: length of a string variable read in place (its bytes, an Integer);
    // 12: Pascal's chr of an integer (the low eight bits, a Char); 13: ord of
    // a Char (an Integer).
    if (sNativeChr && code[pc + 3] == 1) {
        *k = 0;
        if (strcmp(name, "length") == 0) return c->fl ? 0 : 11;
        if (strcmp(name, "chr") == 0) return frontendIsPascal() ? 12 : 0;
        if (strcmp(name, "ord") == 0) return 13;
    }
    // 14: odd of an integer (a Boolean); 15, 16: Pascal's round and trunc of
    // a Double (an Integer when the result is one, else the VM's Int64 or
    // error); 17: sqr of an Integer or Int64 (of its type when it fits).
    if (sNativeSmall && code[pc + 3] == 1) {
        *k = 0;
        if (strcmp(name, "odd") == 0) return 14;
        if (strcmp(name, "round") == 0) return frontendIsPascal() ? 15 : 0;
        if (strcmp(name, "trunc") == 0) return 16;
        if (strcmp(name, "sqr") == 0) return 17;
        // 18: the char(x) cast of an integer or a Char (vmBuiltinToChar): its low eight bits.
        if (strcmp(name, "char") == 0 && !getenv("PSCAL_NATIVE_NO_CHAR_CAST")) return 18;
    }
    int kind = strcmp(name, "__pascal_to_ordinal") == 0 ? 1 : strcmp(name, "__pas_shift") == 0 ? 2 : 0;
    if (!kind || code[pc + 3] != (kind == 1 ? 2 : 3)) return 0;
    if (pc >= 2 && c->start[pc - 2] && code[pc - 2] == PUSH_IMMEDIATE_INT8) {
        uint8_t raw = code[pc - 1];
        *k = (raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL);
    } else if (pc >= 2 && c->start[pc - 2] && code[pc - 2] == CONSTANT && code[pc - 1] < ch->constants_count &&
               VALUE_TYPE(ch->constants[code[pc - 1]]) == TYPE_INT32) {
        *k = VAL_INT(ch->constants[code[pc - 1]]);
    } else {
        return 0;
    }
    long long lt_ = kind == 1 ? *k : (*k & 255);
    if (lt_ != TYPE_INT32 && lt_ != TYPE_INT64 && !(lt_ == TYPE_UINT32 && sNativeU32) && !(lt_ == TYPE_UINT64 && sNativeU64) &&
        !(kind == 1 && lt_ == TYPE_BYTE && sNativeU8)) return 0;
    if (kind == 2 && (*k & ~511LL) != 0) return 0;
    return kind;
}

// x in S with S a set constant: CONSTANT s; IN. The set is not copied and the
// test is pscalSetHasOrdinal's, as vmSetContains makes it. The constant's
// index, or -1.
static int ttInConst(const TTCtx* c, int pc) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (!sNativeSmall || (code[pc] != CONSTANT && code[pc] != CONSTANT16)) return -1;
    int idx = code[pc] == CONSTANT ? code[pc + 1] : ((code[pc + 1] << 8) | code[pc + 2]);
    int q = pc + (code[pc] == CONSTANT ? 2 : 3);
    if (q >= ch->count || code[q] != IN || c->jt[q]) return -1;
    if (idx >= ch->constants_count || VALUE_TYPE(ch->constants[idx]) != TYPE_SET) return -1;
    return idx;
}

// x in S with S a global, or a local of framed code that no C variable holds:
// GET_GSLOT g; IN or GET_LOCAL s; IN. The set is read where it stands (the
// VM copies it to the stack) and the test is pscalSetHasOrdinal's; a cell
// that holds no set is the VM's to report. 1: a global, 2: a local; 0: none.
static int ttInVar(const TTCtx* c, int pc) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (!sNativeSmall || getenv("PSCAL_NATIVE_NO_IN_VARS")) return 0;
    if (code[pc] == GET_GSLOT && pc + 3 < ch->count && code[pc + 3] == IN && !c->jt[pc + 3]) {
        int g = (code[pc + 1] << 8) | code[pc + 2];
        if (g >= ch->global_slot_count || g == ch->global_myself_slot || vmNativeIsPasExcSlot(ch, g)) return 0;
        return 1;
    }
    if (code[pc] == GET_LOCAL && !c->fl && pc + 2 < ch->count && code[pc + 2] == IN && !c->jt[pc + 2]) {
        int sl = code[pc + 1];
        if (sl >= TT_MAXL || c->ltype[sl] || (c->lstr & (1ULL << sl))) return 0;
        return 2;
    }
    return 0;
}

// A set operand read where it stands: GET_GSLOT g (1), GET_LOCAL s of framed
// code with no C variable (2), a set CONSTANT (3). Its length in *len and its
// slot or constant in *id; 0 where q is none of them.
static int ttSetOperand(const TTCtx* c, int q, int* len, int* id) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (q >= ch->count) return 0;
    if (code[q] == GET_GSLOT && q + 2 < ch->count) {
        int g = (code[q + 1] << 8) | code[q + 2];
        if (g >= ch->global_slot_count || g == ch->global_myself_slot || vmNativeIsPasExcSlot(ch, g)) return 0;
        *len = 3; *id = g; return 1;
    }
    if (code[q] == GET_LOCAL && !c->fl && q + 1 < ch->count) {
        int sl = code[q + 1];
        if (sl >= TT_MAXL || c->ltype[sl] || (c->lstr & (1ULL << sl))) return 0;
        *len = 2; *id = sl; return 2;
    }
    if ((code[q] == CONSTANT || code[q] == CONSTANT16) && q + 2 < ch->count) {
        int idx = code[q] == CONSTANT ? code[q + 1] : ((code[q + 1] << 8) | code[q + 2]);
        if (idx >= ch->constants_count || VALUE_TYPE(ch->constants[idx]) != TYPE_SET) return 0;
        *len = code[q] == CONSTANT ? 2 : 3; *id = idx; return 3;
    }
    return 0;
}
// x in (A op B) with A and B set operands and op +, - or *: x's membership
// in A and in B, as the set the VM would build has it (a union's members
// are both sets', a difference's A's less B's, an intersection's those in
// both). Its length (the IN included), or 0.
static int ttInExpr(const TTCtx* c, int pc, int* ka, int* ia, int* kb, int* ib, uint8_t* op) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (!sNativeSmall || getenv("PSCAL_NATIVE_NO_IN_EXPR")) return 0;
    int la, lb;
    *ka = ttSetOperand(c, pc, &la, ia);
    if (!*ka) return 0;
    int q = pc + la;
    if (q >= ch->count || c->jt[q]) return 0;
    *kb = ttSetOperand(c, q, &lb, ib);
    if (!*kb) return 0;
    q += lb;
    if (q + 1 >= ch->count || c->jt[q] || c->jt[q + 1] || code[q + 1] != IN) return 0;
    if (code[q] != ADD && code[q] != SUBTRACT && code[q] != MULTIPLY) return 0;
    *op = code[q];
    return q + 2 - pc;
}
static void ttSetCellExpr(FILE* f, const char* name, int k, int id) {
    if (k == 1) fprintf(f, "const Value* %s = vm->chunk->global_slots[%d].symbol ? vm->chunk->global_slots[%d].symbol->value : NULL; ", name, id, id);
    else if (k == 2) fprintf(f, "const Value* %s = &slots[%d]; ", name, id);
    else fprintf(f, "const Value* %s = &K[%d]; ", name, id);
}

// Low(a) or High(a) of a local that holds an array (an open array parameter's
// element access is a[i + Low(a)]): GET_LOCAL a; CALL_BUILTIN low|high with
// one argument. The first dimension's bound, an Integer, read where the
// array stands (resolveFirstDimBounds copies it). 1 for low, 2 for high,
// 3 for length (upper - lower + 1, at least 0; PSCAL_NATIVE_NO_ARR_LENGTH).
// In a frameless routine also through a var parameter holding an array:
// GET_LOCAL a; GET_INDIRECT; CALL_BUILTIN low|high|length, 4 to 6
// (PSCAL_NATIVE_NO_REF_LOW_HIGH turns these off).
static int ttLowHigh(const TTCtx* c, int pc) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (!sNativeSmall || getenv("PSCAL_NATIVE_NO_LOW_HIGH") || code[pc] != GET_LOCAL || pc + 5 >= ch->count) return 0;
    int sl = code[pc + 1], q = pc + 2;
    if (sl >= TT_MAXL) return 0;
    bool ref = c->fl && ttIsArrRef(c->ltype[sl]) && code[q] == GET_INDIRECT && !c->jt[q] && !getenv("PSCAL_NATIVE_NO_REF_LOW_HIGH");
    if (ref) q++;
    if (q + 3 >= ch->count || code[q] != CALL_BUILTIN || code[q + 3] != 1 || c->jt[q]) return 0;
    if (!ref && (c->fl ? !ttIsSar(c->ltype[sl]) : (!c->aet[sl] || c->ltype[sl]))) return 0;
    int ni = (code[q + 1] << 8) | code[q + 2];
    if (ni >= ch->constants_count || VALUE_TYPE(ch->constants[ni]) != TYPE_STRING || !AS_STRING(ch->constants[ni])) return 0;
    const char* name = AS_STRING(ch->constants[ni]);
    int k = strcmp(name, "low") == 0 ? 1 : strcmp(name, "high") == 0 ? 2 :
            strcmp(name, "length") == 0 && !getenv("PSCAL_NATIVE_NO_ARR_LENGTH") ? 3 : 0;
    return k && ref ? k + 3 : k;
}

// Frameless, through a var parameter p: GET_LOCAL p; GET_INDIRECT (1, its
// value) or GET_LOCAL p; SWAP; SET_INDIRECT (2, a store of the value below).
// 0 where pc starts neither.
static int ttRefOp(const TTCtx* c, int pc, int* len) {
    uint8_t* code = c->chunk->code;
    int n = c->chunk->count;
    if (!c->fl || code[pc] != GET_LOCAL || pc + 2 >= n) return 0;
    int sl = code[pc + 1];
    if (sl >= TT_MAXL || !ttIsRef(c->ltype[sl]) || ttIsArrRef(c->ltype[sl])) return 0;
    if (code[pc + 2] == GET_INDIRECT) { *len = 3; return 1; }
    if (pc + 3 < n && code[pc + 2] == SWAP && code[pc + 3] == SET_INDIRECT) { *len = 4; return 2; }
    return 0;
}

// Frameless: GET_LOCAL_ADDRESS a; LOAD_ELEMENT_VALUE 1 with a an array
// parameter of flat records, the index on the stack: that element's value.
static bool ttArrElem(const TTCtx* c, int pc, int* slot) {
    uint8_t* code = c->chunk->code;
    if (!c->fl || code[pc] != GET_LOCAL_ADDRESS || pc + 3 >= c->chunk->count) return false;
    *slot = code[pc + 1];
    return *slot < TT_MAXL && ttIsArr(c->ltype[*slot]) && code[pc + 2] == LOAD_ELEMENT_VALUE && code[pc + 3] == 1;
}

// Frameless: GET_LOCAL_ADDRESS s as an argument for a var parameter (no
// store, field or element follows it).
// Frameless: the CALL_BUILTIN_PROC at pc when it names Inc (1) or Dec (-1)
// with one or two arguments (whether it is the VM's own is asked as the
// routine runs, pscalNativeIncDecOk).
static int flIncDecCall(const TTCtx* c, int pc) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (!c->fl || !sNativeArrRefs || pc + 5 >= ch->count || code[pc] != CALL_BUILTIN_PROC || (code[pc + 5] != 1 && code[pc + 5] != 2)) return 0;
    int nm = (code[pc + 3] << 8) | code[pc + 4];
    if (nm >= ch->constants_count || VALUE_TYPE(ch->constants[nm]) != TYPE_STRING || !AS_STRING(ch->constants[nm])) return 0;
    const char* name = AS_STRING(ch->constants[nm]);
    return strcasecmp(name, "inc") == 0 ? 1 : strcasecmp(name, "dec") == 0 ? -1 : 0;
}
// Inc(a[i]) or Dec(a[i]) on a local array kept as a C array: GET_LOCAL_ADDRESS
// a, GET_ELEMENT_ADDRESS 1, the call with one argument (the index is below).
// With a constant index (GET_ELEMENT_ADDRESS_CONST): *flat is its offset, -1
// otherwise; *call is where the call is. An amount, as the VM's own shortcut
// takes one (a small constant, or an integer local): sTTIncAmt is 1 with
// the constant in sTTIncVal, 2 with the local's slot there, 0 for none.
static PSCAL_THREAD_LOCAL int sTTIncAmt = 0;
static PSCAL_THREAD_LOCAL long long sTTIncVal = 0;
static int flElemIncDecAt(const TTCtx* c, int pc, long long* flat, int* call) {
    uint8_t* code = c->chunk->code;
    *flat = -1;
    sTTIncAmt = 0;
    if (!c->fl || pc + 15 >= c->chunk->count || code[pc] != GET_LOCAL_ADDRESS || code[pc + 1] >= TT_MAXL || !c->lan[code[pc + 1]]) return 0;
    if (code[pc + 2] == GET_ELEMENT_ADDRESS && code[pc + 3] == 1) *call = pc + 4;
    else if (code[pc + 2] == GET_ELEMENT_ADDRESS_CONST) {
        *flat = (long long)(((uint32_t)code[pc + 3] << 24) | ((uint32_t)code[pc + 4] << 16) | ((uint32_t)code[pc + 5] << 8) | code[pc + 6]);
        *call = pc + 7;
    } else return 0;
    if (c->jt[pc + 2] || c->jt[*call]) return 0;
    if (code[*call] == PUSH_IMMEDIATE_INT8) { uint8_t raw = code[*call + 1]; sTTIncAmt = 1; sTTIncVal = raw <= 0x7F ? (long long)raw : (long long)raw - 0x100LL; *call += 2; }
    else if (code[*call] == CONST_1) { sTTIncAmt = 1; sTTIncVal = 1; *call += 1; }
    else if (code[*call] == GET_LOCAL) {
        int t = code[*call + 1];
        if (t >= TT_MAXL || (c->ltype[t] != TT_I32 && c->ltype[t] != TT_I64)) return 0;
        sTTIncAmt = 2; sTTIncVal = t; *call += 2;
    }
    if (sTTIncAmt && c->jt[*call]) return 0;
    if (code[*call] != CALL_BUILTIN_PROC || code[*call + 5] != (sTTIncAmt ? 2 : 1)) return 0;
    uint8_t t = (uint8_t)(c->ltype[code[pc + 1]] - TT_SAR);
    if (t != TT_I32 && t != TT_I64) return 0;
    return flIncDecCall(c, *call);
}
// In a region: Inc(g) or Dec(g) of an Integer or Int64 global, alone or by
// a small constant: GET_GSLOT_ADDRESS g, [the constant], the call. *call is
// where the call is, *amt the amount. 1 for Inc, -1 for Dec, 0 for neither.
static int ttGIncDec(const TTCtx* c, int pc, int* call, long long* amt) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (c->fl || pc + 11 >= ch->count || code[pc] != GET_GSLOT_ADDRESS || getenv("PSCAL_NATIVE_NO_GLOBAL_VARS")) return 0;
    int g = (code[pc + 1] << 8) | code[pc + 2];
    if (!ttGlobalOk(c, g) || (c->gtype[g] != TT_I32 && c->gtype[g] != TT_I64)) return 0;
    if (ch->global_slot_is_const && ch->global_slot_is_const[g]) return 0;
    int q = pc + 3, na = 1;
    *amt = 1;
    if (code[q] == PUSH_IMMEDIATE_INT8) { uint8_t raw = code[q + 1]; *amt = raw <= 0x7F ? (long long)raw : (long long)raw - 0x100LL; q += 2; na = 2; }
    else if (code[q] == CONST_1) { q += 1; na = 2; }
    if (code[q] != CALL_BUILTIN_PROC || code[q + 5] != na) return 0;
    for (int i = pc + 1; i <= q; i++) if (c->jt[i]) return 0;
    int nm = (code[q + 3] << 8) | code[q + 4];
    if (nm >= ch->constants_count || VALUE_TYPE(ch->constants[nm]) != TYPE_STRING || !AS_STRING(ch->constants[nm])) return 0;
    const char* name = AS_STRING(ch->constants[nm]);
    *call = q;
    return strcasecmp(name, "inc") == 0 ? 1 : strcasecmp(name, "dec") == 0 ? -1 : 0;
}
// In a region of framed code: Inc(x) or Dec(x) of a typed local (Integer,
// Int64 or QWord) by one, by a small constant or by an Integer local:
// GET_LOCAL_ADDRESS x, [the amount], the call. As ttGIncDec: *call, *amt
// (the constant), *byloc (the amount's local, or -1); 1 Inc, -1 Dec, 0 none.
static int ttLIncDec(const TTCtx* c, int pc, int* call, long long* amt, int* byloc) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (c->fl || !sNativeSmall || pc + 8 >= ch->count || code[pc] != GET_LOCAL_ADDRESS || getenv("PSCAL_NATIVE_NO_LOCAL_INC")) return 0;
    int sl = code[pc + 1];
    if (sl >= TT_MAXL || (c->ltype[sl] != TT_I32 && c->ltype[sl] != TT_I64 && c->ltype[sl] != TT_U64)) return 0;
    int q = pc + 2, na = 1;
    *amt = 1; *byloc = -1;
    if (code[q] == PUSH_IMMEDIATE_INT8) { uint8_t raw = code[q + 1]; *amt = raw <= 0x7F ? (long long)raw : (long long)raw - 0x100LL; q += 2; na = 2; }
    else if (code[q] == CONST_1) { q += 1; na = 2; }
    else if (code[q] == GET_LOCAL && code[q + 1] < TT_MAXL && c->ltype[code[q + 1]] == TT_I32) { *byloc = code[q + 1]; q += 2; na = 2; }
    if (q + 5 >= ch->count || code[q] != CALL_BUILTIN_PROC || code[q + 5] != na) return 0;
    for (int i = pc + 1; i <= q; i++) if (c->jt[i]) return 0;
    int nm = (code[q + 3] << 8) | code[q + 4];
    if (nm >= ch->constants_count || VALUE_TYPE(ch->constants[nm]) != TYPE_STRING || !AS_STRING(ch->constants[nm])) return 0;
    const char* name = AS_STRING(ch->constants[nm]);
    *call = q;
    return strcasecmp(name, "inc") == 0 ? 1 : strcasecmp(name, "dec") == 0 ? -1 : 0;
}
static int flElemIncDec(const TTCtx* c, int pc) {
    long long flat;
    int call;
    return flElemIncDecAt(c, pc, &flat, &call);
}

static bool ttAddrArg(const TTCtx* c, int pc) {
    uint8_t* code = c->chunk->code;
    int n = c->chunk->count;
    if (!c->fl || !sNativeRefs || code[pc] != GET_LOCAL_ADDRESS) return false;
    if (flElemIncDec(c, pc)) return false;
    if (pc + 3 < n && code[pc + 2] == SWAP && code[pc + 3] == SET_INDIRECT) return false;
    int eb, es, el, ef;
    bool est;
    uint8_t eT;
    TTField fd;
    if (ttElem(c, pc, &eb, &es, &est, &el, &ef, &eT) || ttField(c, pc, &fd) || ttArrElem(c, pc, &es)) return false;
    return true;
}
// A region: GET_GSLOT g with g a global of a flat record type, as an
// argument by value of a call to a routine whose parameter there is that
// record type: only pushes of globals, locals and constants stand between
// it and the call, and nothing jumps in between. The record is not copied:
// the call reads its fields into the parameter's C struct. *k its type.
static uint8_t ttParamType(Symbol* rs, int i);
static bool ttGRecArg(const TTCtx* c, int pc, uint8_t* k) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    int n = ch->count;
    if (c->fl || !sNativeGRecName || !sNativeSmall || code[pc] != GET_GSLOT || pc + 2 >= n) return false;
    int g = (code[pc + 1] << 8) | code[pc + 2];
    if (g >= ch->global_slot_count || !sNativeGRecName[g] || g == ch->global_myself_slot || vmNativeIsPasExcSlot(ch, g)) return false;
    uint8_t rt = ttRecOfName(ch, sNativeGRecName[g]);
    if (!rt) return false;
    int after = 0;
    for (int q = pc + 3; q < n && q < c->hi; q += getInstructionLength(ch, q)) {
        if (c->jt && c->jt[q]) return false;
        uint8_t op = code[q];
        if (op == GET_GSLOT || op == GET_LOCAL || op == CONSTANT || op == CONSTANT16 || op == CONST_0 || op == CONST_1 || op == CONST_TRUE || op == CONST_FALSE || op == PUSH_IMMEDIATE_INT8) { after++; continue; }
        if (op != CALL_USER_PROC || q + 3 >= n) return false;
        int ar = code[q + 3];
        if (after >= ar) return false;
        Symbol* cs = vmNativeCallSymbol(ch, c->procedures, q);
        int t = vmNativeCallTarget(ch, c->procedures, q);
        if ((!c->rcalls && !(c->mainlo && q >= c->mainlo)) || !cs || t < 0 || t >= n || !c->flok || !c->flok[t] || cs->bytecode_address != t || cs->arity != ar) return false;
        if (ttParamType(cs, ar - 1 - after) != rt) return false;
        *k = rt;
        return true;
    }
    return false;
}
// Include(S, x) with S a set local of framed code: GET_LOCAL_ADDRESS s;
// GET_INDIRECT (1: the head, its set left where it stands), then x pushed
// by plain instructions, then MAKE_SET_SINGLETON; ADD; GET_LOCAL_ADDRESS s;
// SWAP; SET_INDIRECT (2: the tail). The head is taken only where its own
// tail follows with nothing jumping in between, so the tail finds the set
// its head left. 0: neither.
static int ttSetIncl(const TTCtx* c, int pc) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    int n = ch->count;
    if (c->fl || !sNativeSmall || getenv("PSCAL_NATIVE_NO_SET_INCLUDE")) return 0;
    if (code[pc] == MAKE_SET_SINGLETON && pc + 5 < n && code[pc + 1] == ADD && code[pc + 2] == GET_LOCAL_ADDRESS &&
        code[pc + 4] == SWAP && code[pc + 5] == SET_INDIRECT && !c->jt[pc + 1] && !c->jt[pc + 2] && !c->jt[pc + 4] && !c->jt[pc + 5])
        return 2;
    if (code[pc] != GET_LOCAL_ADDRESS || pc + 2 >= n || code[pc + 2] != GET_INDIRECT || c->jt[pc + 2]) return 0;
    int sl = code[pc + 1];
    if (sl >= TT_MAXL || c->ltype[sl] || (c->lstr & (1ULL << sl))) return 0;
    int depth = 0;
    for (int q = pc + 3, steps = 0; q < n && q < c->hi && steps < 12; q += getInstructionLength(ch, q), steps++) {
        if (c->jt[q]) return 0;
        switch (code[q]) {
            case GET_LOCAL: case GET_GSLOT: case CONSTANT: case CONSTANT16: case PUSH_IMMEDIATE_INT8: case CONST_0: case CONST_1:
                depth++; break;
            case ADD: case SUBTRACT: case MULTIPLY: case INT_DIV: case MOD: case AND: case OR: case XOR: case GET_CHAR_FROM_STRING:
                if (depth < 2) return 0;
                depth--; break;
            case MAKE_SET_SINGLETON:
                return depth == 1 && q + 5 < n && code[q + 2] == GET_LOCAL_ADDRESS && code[q + 3] == sl && ttSetIncl(c, q) == 2 ? 1 : 0;
            default:
                return 0;
        }
    }
    return 0;
}
// The scalar types a reference may be to.
// Frameless: GET_GSLOT_ADDRESS g as an argument for a var parameter (no
// store, field or element follows it).
static bool ttGAddrArg(const TTCtx* c, int pc) {
    uint8_t* code = c->chunk->code;
    int n = c->chunk->count;
    if (!c->fl || !sNativeRefs || !sNativeGlobalRefs || code[pc] != GET_GSLOT_ADDRESS || pc + 2 >= n) return false;
    if (pc + 4 < n && code[pc + 3] == SWAP && code[pc + 4] == SET_INDIRECT) return false;
    int g = (code[pc + 1] << 8) | code[pc + 2];
    if (g >= c->chunk->global_slot_count || g == c->chunk->global_myself_slot || vmNativeIsPasExcSlot(c->chunk, g)) return false;
    int eb, es, el, ef;
    bool est;
    uint8_t eT;
    TTField fd;
    if (ttElem(c, pc, &eb, &es, &est, &el, &ef, &eT) || ttField(c, pc, &fd)) return false;
    long long cf;
    if (ttConstElem(c, pc, &eb, &cf, &el, &eT)) return false;
    return true;
}
static bool ttRefScalar(uint8_t t) { return t == TT_I32 || t == TT_I64 || t == TT_DBL || t == TT_BOOL || t == TT_U64; }

// Whether one of the two instructions before the MULTIPLY at pc pushes an
// Integer constant of magnitude 65536 or more.
static bool ttWideMulConst(const TTCtx* c, int pc) {
    const BytecodeChunk* ch = c->chunk;
    int p1 = -1, p2 = -1;
    for (int q = c->lo; q < pc; q += getInstructionLength((BytecodeChunk*)ch, q)) { p2 = p1; p1 = q; }
    int ps[2] = { p1, p2 };
    for (int k = 0; k < 2; k++) {
        int q = ps[k];
        if (q < 0) continue;
        uint8_t op = ch->code[q];
        if (op != CONSTANT && op != CONSTANT16) continue;
        int idx = op == CONSTANT ? ch->code[q + 1] : ((ch->code[q + 1] << 8) | ch->code[q + 2]);
        if (idx >= ch->constants_count || VALUE_TYPE(ch->constants[idx]) != TYPE_INT32) continue;
        long long v = AS_INTEGER(ch->constants[idx]);
        if (v >= 65536 || v <= -65536) return true;
    }
    return false;
}

// Where an instruction can go, from its bytes alone: its length (a store
// idiom's three instructions as one), a jump's target, whether it falls
// through. False for an instruction regions never hold.
// [c] GET_LOCAL_ADDRESS s; GET_LOCAL i; GET_CHAR_ADDRESS; SWAP; SET_INDIRECT
// at pc: s[i] := c for a string local s and an Integer local i, written in
// the string's bytes within its length, as pscalNativeLocalCharStore does
// outside regions. The region's knowledge of s's length (sk_, sv_, sn_)
// stays with it, so a loop writing s[i] and reading strings is one region
// and measures each string once, not once per character.
static bool ttCharStore(const TTCtx* c, int pc) {
    const BytecodeChunk* ch = c->chunk;
    const uint8_t* code = ch->code;
    if (!sNativeChr || !sNativeCharStore || c->fl || ch->global_pas_exc_pending_slot >= 0) return false;
    if (pc + 6 >= ch->count || code[pc] != GET_LOCAL_ADDRESS || code[pc + 2] != GET_LOCAL ||
        code[pc + 4] != GET_CHAR_ADDRESS || code[pc + 5] != SWAP || code[pc + 6] != SET_INDIRECT) return false;
    for (int q = pc + 1; q <= pc + 6; q++) if (c->jt && c->jt[q]) return false;
    int sl = code[pc + 1], il = code[pc + 3];
    if (sl >= TT_MAXL || il >= TT_MAXL || c->ltype[sl] || !(c->lstr & (1ULL << sl))) return false;
    return ttIsInt(c->ltype[il]);
}

static bool ttShape(const TTCtx* c, int pc, int* len, int* tgt, bool* falls) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    int n = ch->count;
    uint8_t op = code[pc];
    *len = getInstructionLength(ch, pc);
    *tgt = -1;
    *falls = true;
    {
        int eb, es, el, ef;
        bool est;
        uint8_t eT;
        if (ttElem(c, pc, &eb, &es, &est, &el, &ef, &eT)) { *len = el; return true; }
        long long cf;
        if (ttConstElem(c, pc, &eb, &cf, &el, &eT)) { *len = el; return true; }
        TTField fd;
        if (ttField(c, pc, &fd)) { *len = fd.len; return true; }
        int rl, as;
        if (ttRefOp(c, pc, &rl)) { *len = rl; return true; }
        if (ttArrElem(c, pc, &as)) { *len = 4; return true; }
        { long long fl_; int call_; if (flElemIncDecAt(c, pc, &fl_, &call_)) { *len = call_ + 6 - pc; return true; } }
        { long long am_; int call_; if (ttGIncDec(c, pc, &call_, &am_)) { *len = call_ + 6 - pc; return true; } }
        { long long am_; int call_, bl_; if (ttLIncDec(c, pc, &call_, &am_, &bl_)) { *len = call_ + 6 - pc; return true; } }
        if (ttInConst(c, pc) >= 0 || ttInVar(c, pc)) { *len += 1; return true; }
        { int si_ = ttSetIncl(c, pc); if (si_) { *len = si_ == 1 ? 3 : 6; return true; } }
        { int ka_, ia_, kb_, ib_; uint8_t op_; int l_ = ttInExpr(c, pc, &ka_, &ia_, &kb_, &ib_, &op_); if (l_) { *len = l_; return true; } }
        { int lh_ = ttLowHigh(c, pc); if (lh_) { *len = lh_ > 3 ? 7 : 6; return true; } }
        if (ttAddrArg(c, pc)) return true;
        if (ttGAddrArg(c, pc)) return true;
    }
    switch (op) {
        case CONST_0: case CONST_1: case PUSH_IMMEDIATE_INT8: case CONST_TRUE: case CONST_FALSE:
        case CONSTANT: case CONSTANT16: case GET_LOCAL: case SET_LOCAL: case GET_GSLOT: case SET_GSLOT:
        case AND: case OR: case XOR:
        case ADD: case SUBTRACT: case MULTIPLY: case DIVIDE: case INT_DIV: case MOD:
        case EQUAL: case NOT_EQUAL: case GREATER: case GREATER_EQUAL: case LESS: case LESS_EQUAL:
        case NEGATE: case NOT: case DUP: case POP: case RESET_LOCAL: case TO_BOOL:
        case INC_LOCAL: case DEC_LOCAL:
            return true;
        case GET_CHAR_FROM_STRING:
            return sNativeChr && !c->fl;
        case SWAP:
            // On its own (a case range's test), not a store's SWAP; SET_INDIRECT.
            return sNativeChr && pc + 1 < n && code[pc + 1] != SET_INDIRECT;
        case INIT_LOCAL_ARRAY:
            return c->fl && code[pc + 1] < TT_MAXL && c->lan[code[pc + 1]] && c->lainit[code[pc + 1]] == pc;
        case CALL_BUILTIN_PROC:
            return flIncDecCall(c, pc) != 0;
        case GET_LOCAL_ADDRESS:
            if (ttCharStore(c, pc)) { *len = 7; return true; }
            if (pc + 3 >= n || code[pc + 2] != SWAP || code[pc + 3] != SET_INDIRECT) return false;
            *len = 4;
            return true;
        case GET_GSLOT_ADDRESS:
            if (pc + 4 >= n || code[pc + 3] != SWAP || code[pc + 4] != SET_INDIRECT) return false;
            *len = 5;
            return true;
        case CALL_BUILTIN: {
            long long k;
            return ttBuiltinKind(c, pc, &k) != 0;
        }
        case CALL_USER_PROC:
            return c->fl || c->rcalls || (c->mainlo && pc >= c->mainlo);
        case PUSH_TYPE_DEFAULT:
            return c->fl;
        case RETURN: case EXIT:
            *falls = false;
            return c->fl;
        case JUMP_IF_FALSE:
        case JUMP: {
            int t = pc + *len + vmNativeRel32(code + pc + 1);
            if (t < 0 || t >= n || !c->live[t]) return false;
            *tgt = t;
            *falls = op == JUMP_IF_FALSE;
            return true;
        }
        default:
            return false;
    }
}

// The state after the instruction at pc, given the state before it. False
// where the region cannot hold it with these types.
// Whether the string pushed just before q is read in place by what
// follows: S[<index>] (GET_CHAR_FROM_STRING with one value above it) or
// Length(S), the index a straight run of pushes and integer arithmetic.
// Anything else and the push stays the VM's (a copy), as before.
static bool ttStrUse(const TTCtx* c, int q) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    int depth = 0;
    for (int steps = 0; steps < 24 && q < c->hi && q < ch->count; steps++) {
        if (!c->start[q] || !c->live[q] || (c->jt && c->jt[q])) return false;
        uint8_t op = code[q];
        switch (op) {
            case GET_CHAR_FROM_STRING: return depth == 1;
            case CALL_BUILTIN: {
                int ni = (code[q + 1] << 8) | code[q + 2];
                if (ni >= ch->constants_count || VALUE_TYPE(ch->constants[ni]) != TYPE_STRING || !AS_STRING(ch->constants[ni])) return false;
                if (strcmp(AS_STRING(ch->constants[ni]), "length") != 0 || code[q + 3] != 1) return false;
                if (depth == 0) return true;
                break;        // Length of another string inside the index
            }
            case GET_LOCAL: case GET_GSLOT: case CONSTANT: case CONSTANT16: case PUSH_IMMEDIATE_INT8: case CONST_0: case CONST_1:
                depth++;
                break;
            case ADD: case SUBTRACT: case MULTIPLY: case INT_DIV: case MOD: case AND: case OR: case XOR: case SHL: case SHR:
                if (depth < 2) return false;
                depth--;
                break;
            default:
                return false;
        }
        q += getInstructionLength(ch, q);
    }
    return false;
}

static bool ttStep(TTCtx* c, int pc, const TTState* s, TTState* o) {
    if (c->chunk->code[pc] == CALL_USER_PROC) {
        // No string read in place waits across a call.
        for (int i = 0; i < s->rd; i++) if (s->st[i] == TT_STR) return false;
        // Nor a record global's cell that is not this call's own argument.
        int ar_ = pc + 3 < c->chunk->count ? c->chunk->code[pc + 3] : 0;
        for (int i = 0; i < s->rd - ar_; i++) if (s->st[i] == TT_GREC) return false;
    }
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    uint8_t op = code[pc];
    int d = s->rd;
    *o = *s;
#define TT_PUSH(t) do { if (o->rd >= TT_MAXD) return false; o->st[o->rd++] = (uint8_t)(t); } while (0)
    {
        int eb, es, el, ef;
        bool est;
        uint8_t T;
        long long cf;
        if (ttConstElem(c, pc, &eb, &cf, &el, &T)) {
            if (cf >= 0) { TT_PUSH(T); return true; }
            if (d < 1 || !ttIsInt(s->st[d - 1])) return false;
            o->st[d - 1] = T;
            return true;
        }
        if (ttElem(c, pc, &eb, &es, &est, &el, &ef, &T)) {
            // Frameless has no slots to hold an array: a global's, or an
            // array parameter's by reference.
            if (c->fl && eb != 2 &&
                !(eb == 1 && ef < 0 && es < TT_MAXL && ttIsRef(c->ltype[es]) && ttIsSar(ttRefOf(c->ltype[es])) && (s->known & (1ULL << es))) &&
                !(eb == 0 && ef < 0 && es < TT_MAXL && (!est || c->lan[es]) && ttIsSar(c->ltype[es]) && (s->known & (1ULL << es)))) return false;
            long long cf = sTTElemFlat;          // a constant index: none on the stack
            if (sTTElemDims == 2) {
                int k = est ? 3 : 2;
                if (d < k || !ttIsInt(s->st[d - 1]) || !ttIsInt(s->st[d - 2])) return false;
                if (est) { if (s->st[d - 3] != T) return false; o->rd -= 3; }
                else { o->st[d - 2] = T; o->rd = (uint8_t)(d - 1); }
                return true;
            }
            if (est && T == TT_U8) {
                // A Byte store converts and checks its range: only into a
                // frameless routine's C array, an integer in 0..255.
                // Into any other Byte array (PSCAL_NATIVE_NO_BYTE_ELEM_STORE
                // turns that off): the same integers, its byte or its Value.
                if (!(c->fl && eb == 0 && es < TT_MAXL && c->lan[es]) && (!sNativeSmall || getenv("PSCAL_NATIVE_NO_BYTE_ELEM_STORE"))) return false;
                int k = cf >= 0 ? 1 : 2;
                if (d < k || (cf < 0 && !ttIsInt(s->st[d - 1]))) return false;
                uint8_t v = s->st[d - k];
                if (v != TT_U8 && v != TT_I32 && v != TT_I64) return false;
                o->rd -= k;
                return true;
            }
            if (!est && cf >= 0) {
                if (d >= TT_MAXD) return false;
                o->st[d] = T;
                o->rd = (uint8_t)(d + 1);
                return true;
            }
            if (!est) {
                if (d < 1 || !ttIsInt(s->st[d - 1])) return false;
                o->st[d - 1] = T;
                return true;
            }
            // Into a frameless routine's C array an Integer also goes to an
            // Int64 or a Double element (the VM's store converts it).
            bool lca = c->fl && eb == 0 && ef < 0 && es < TT_MAXL && c->lan[es];
            if (cf >= 0) {
                if (d < 1 || (s->st[d - 1] != T && !(lca && s->st[d - 1] == TT_I32 && (T == TT_I64 || T == TT_DBL)))) return false;
                o->rd -= 1;
                return true;
            }
            if (d < 2 || !ttIsInt(s->st[d - 1]) || (s->st[d - 2] != T && !(lca && s->st[d - 2] == TT_I32 && (T == TT_I64 || T == TT_DBL)))) return false;
            o->rd -= 2;
            return true;
        }
        TTField fd;
        if (ttField(c, pc, &fd)) {
            if (c->fl && fd.base != 2) {
                // No slots to hold the record: only a flat record's C struct,
                // set, or an array parameter's element.
                if ((fd.fj < 0 && !fd.rk) || !(s->known & (1ULL << fd.slot))) return false;
            }
            int k = fd.elem ? 1 : 0;                   // the index below the value
            if (d < k + (fd.store ? 1 : 0)) return false;
            if (fd.elem && !ttIsInt(s->st[d - 1])) return false;
            if (fd.store) {
                // An Integer into a Double field of a flat record's C struct
                // (V.X := 1): the Double it is, as SET_INDIRECT stores it.
                if (s->st[d - 1 - k] != fd.t &&
                    !(sNativeSmall && fd.fj >= 0 && !fd.elem && fd.t == TT_DBL && (s->st[d - 1] == TT_I32 || s->st[d - 1] == TT_FLT))) return false;
                o->rd -= (uint8_t)(k + 1);
            } else if (fd.elem) {
                o->st[d - 1] = fd.t;
            } else {
                TT_PUSH(fd.t);
            }
            return true;
        }
        int rl, as, rk = ttRefOp(c, pc, &rl);
        if (rk) {
            int sl = code[pc + 1];
            uint8_t T = ttRefOf(c->ltype[sl]);
            if (!(s->known & (1ULL << sl))) return false;
            if (rk == 1) { TT_PUSH(T); return true; }
            if (d < 1 || !(s->st[d - 1] == T || (T == TT_DBL && s->st[d - 1] == TT_I32))) return false;
            o->rd--;
            return true;
        }
        if (ttArrElem(c, pc, &as)) {
            if (d < 1 || !ttIsInt(s->st[d - 1]) || !(s->known & (1ULL << as))) return false;
            o->st[d - 1] = (uint8_t)(TT_REC + (c->ltype[as] - TT_ARR));
            return true;
        }
        if (ttGAddrArg(c, pc)) {
            TT_PUSH(TT_GADDR);
            return true;
        }
        { uint8_t gk_; if (ttGRecArg(c, pc, &gk_)) { if (d >= 8) return false; TT_PUSH(TT_GREC); return true; } }
        { long long am_; int call_; if (ttGIncDec(c, pc, &call_, &am_)) return true; }
        { long long am_; int call_, bl_;
          if (ttLIncDec(c, pc, &call_, &am_, &bl_)) {
              // A local not known here is read from its slot first.
              int sl_ = code[pc + 1];
              if (bl_ >= 0 && !(s->known & (1ULL << bl_))) return false;
              o->known |= 1ULL << sl_;
              o->may |= 1ULL << sl_;
              return true;
          } }
        if (ttLowHigh(c, pc)) {
            if (c->fl && !(s->known & (1ULL << code[pc + 1]))) return false;
            TT_PUSH(TT_I32);
            return true;
        }
        { int si_ = ttSetIncl(c, pc);
          if (si_ == 1) { TT_PUSH(TT_SETL); return true; }
          if (si_ == 2) {
              if (d < 2 || s->st[d - 2] != TT_SETL) return false;
              uint8_t v = s->st[d - 1];
              if (!(v == TT_CHR || ttIsInt(v) || ttIsSmall(v) || v == TT_U32)) return false;
              o->rd = (uint8_t)(d - 2);
              return true;
          } }
        int ka_, ia_, kb_, ib_; uint8_t op_;
        if (ttInConst(c, pc) >= 0 || ttInVar(c, pc) || ttInExpr(c, pc, &ka_, &ia_, &kb_, &ib_, &op_)) {
            uint8_t v = d >= 1 ? s->st[d - 1] : TT_NONE;
            if (!(v == TT_CHR || ttIsInt(v) || ttIsSmall(v) || v == TT_U32)) return false;
            o->st[d - 1] = TT_BOOL;
            return true;
        }
        if (flElemIncDec(c, pc)) {
            int sl = code[pc + 1], call;
            long long flat;
            flElemIncDecAt(c, pc, &flat, &call);
            if (!(s->known & (1ULL << sl))) return false;
            if (sTTIncAmt == 2 && !(s->known & (1ULL << sTTIncVal))) return false;
            if (flat >= 0) return true;
            if (d < 1 || !(s->st[d - 1] == TT_I32 || s->st[d - 1] == TT_I64)) return false;
            o->rd -= 1;
            return true;
        }
        if (ttAddrArg(c, pc)) {
            // The address of a local that is set, of a type a reference may be to.
            int sl = code[pc + 1];
            if (sl >= TT_MAXL || !(s->known & (1ULL << sl))) return false;
            uint8_t T = c->ltype[sl];
            if (!ttRefScalar(T) && !ttIsRec(T)) return false;
            TT_PUSH(TT_REF | T);
            return true;
        }
    }
    if (op == GET_LOCAL_ADDRESS && ttCharStore(c, pc)) {
        // s[i] := c (ttCharStore): the Char comes off the stack.
        if (d < 1 || s->st[d - 1] != TT_CHR) return false;
        o->rd--;
        o->known |= 1ULL << code[pc + 3];
        return true;
    }
    switch (op) {
        case CONST_0: case CONST_1: case PUSH_IMMEDIATE_INT8:
            TT_PUSH(TT_I32);
            return true;
        case CONST_TRUE: case CONST_FALSE:
            TT_PUSH(TT_BOOL);
            return true;
        case CONSTANT: case CONSTANT16: {
            int idx = op == CONSTANT ? code[pc + 1] : ((code[pc + 1] << 8) | code[pc + 2]);
            if (idx >= ch->constants_count) return false;
            // A string constant indexed or measured: read where it stands.
            if (!c->fl && sNativeChr && sNativeSmall && VALUE_TYPE(ch->constants[idx]) == TYPE_STRING &&
                !getenv("PSCAL_NATIVE_NO_CONST_STRINGS") && ttStrUse(c, pc + (op == CONSTANT ? 2 : 3))) { TT_PUSH(TT_STR); return true; }
            uint8_t t = VALUE_TYPE(ch->constants[idx]) == TYPE_FLOAT ? TT_FLT :
                        sNativeU8 && ttSmallFromVarType(VALUE_TYPE(ch->constants[idx])) ? ttSmallFromVarType(VALUE_TYPE(ch->constants[idx])) :
                        ttFromVarType(VALUE_TYPE(ch->constants[idx]));
            if (!t) return false;
            TT_PUSH(t);
            return true;
        }
        case CALL_BUILTIN_PROC: {
            // Frameless: Inc or Dec of an Integer or Int64 var parameter, by
            // one or by an integer.
            int na = code[pc + 5];
            if (d < na) return false;
            uint8_t tt = s->st[d - na];
            if (!ttIsRef(tt) || (ttRefOf(tt) != TT_I32 && ttRefOf(tt) != TT_I64)) return false;
            if (na == 2 && s->st[d - 1] != TT_I32 && s->st[d - 1] != TT_I64) return false;
            o->rd -= na;
            return true;
        }
        case INIT_LOCAL_ARRAY:
            // Frameless: a local array kept as a C array, zeroed here.
            o->known |= 1ULL << code[pc + 1];
            o->may |= 1ULL << code[pc + 1];
            return true;
        case GET_LOCAL: {
            int sl = code[pc + 1];
            if (sl < TT_MAXL && !c->ltype[sl] && (c->lstr & (1ULL << sl)) && !c->fl && ttStrUse(c, pc + 2)) { TT_PUSH(TT_STR); return true; }
            if (sl >= TT_MAXL || !c->ltype[sl]) return false;
            if (c->fl && !(s->known & (1ULL << sl))) return false;
            if (c->fl && c->lan[sl]) return false;     // the whole array: the VM's
            TT_PUSH(c->ltype[sl]);
            o->known |= 1ULL << sl;
            return true;
        }
        case SET_LOCAL:
        case GET_LOCAL_ADDRESS: {
            int sl = code[pc + 1];
            if (d < 1 || sl >= TT_MAXL) return false;
            uint8_t v = s->st[d - 1], T = c->ltype[sl];
            if (!T) {
                if (!c->probe || (c->lstr & (1ULL << sl)) || v == TT_STR) return false;
                ttPropose(c, sl, v);
                o->rd--;
                return true;
            }
            if (ttIsRef(T) || ttIsArrVal(T)) return false;   // a parameter's reference or array is not assigned
            // SET_LOCAL converts an Integer for a Double slot; the
            // address store is done here only for a value of the slot's type.
            // Both store an integer into an integer slot of another type as
            // that type (SET_INT_VALUE): into a Cardinal its low 32 bits, into
            // an Int64 the value.
            if (!(v == T || (op == SET_LOCAL && T == TT_DBL && (v == TT_I32 || v == TT_FLT)) ||
                  (ttIsSmall(T) && v == TT_I32) || (ttIsInt(T) && ttIsSmall(v)) ||
                  (sNativeU32 && ((T == TT_U32 || T == TT_N) && ttIsExt(v))) ||
                  (sNativeU32 && T == TT_I64 && ttIsExt(v)) ||
                  (T == TT_U64 && (ttIsExt(v) || ttIsSmall(v))) ||   // a QWord takes an integer's 64 bits
                  ((!c->fl || sNativeFlSingle) && ttSingleTakes(T, v)))) return false;   // SET_REAL_VALUE either way; a slot not yet set is the VM's
            // A local not yet set (nil) takes the value's own type.
            if (c->fl && !(s->known & (1ULL << sl)) && v != T) return false;
            o->rd--;
            o->known |= 1ULL << sl;
            o->may |= 1ULL << sl;
            return true;
        }
        case GET_GSLOT: {
            int g = (code[pc + 1] << 8) | code[pc + 2];
            if (!c->fl && sNativeGStr && g < ch->global_slot_count && sNativeGStr[g] && g != ch->global_myself_slot &&
                !vmNativeIsPasExcSlot(ch, g) && ttStrUse(c, pc + 3)) { TT_PUSH(TT_STR); return true; }
            if (!ttGlobalOk(c, g)) return false;
            TT_PUSH(c->gtype[g]);
            return true;
        }
        case GET_CHAR_FROM_STRING:
            // S[I] of a string variable read in place: a Char.
            if (d < 2 || s->st[d - 2] != TT_STR || !ttIsInt(s->st[d - 1])) return false;
            o->rd--;
            o->st[d - 2] = TT_CHR;
            return true;
        case GET_GSLOT_ADDRESS: {
            int g = (code[pc + 1] << 8) | code[pc + 2];
            if (d < 1 || !ttGlobalOk(c, g) || (s->st[d - 1] != c->gtype[g] && !(ttIsSmall(c->gtype[g]) && (s->st[d - 1] == TT_I32 || s->st[d - 1] == TT_I64 || s->st[d - 1] == TT_U32)) &&
                           !(ttIsInt(c->gtype[g]) && ttIsSmall(s->st[d - 1])) && !ttSingleTakes(c->gtype[g], s->st[d - 1]))) return false;
            o->rd--;
            return true;
        }
        case SET_GSLOT: {
            // A scalar global's store of a value of its type (an Integer for
            // a Double or an Int64, converted as the VM's store converts it).
            int g = (code[pc + 1] << 8) | code[pc + 2];
            if (d < 1 || !ttGlobalOk(c, g) || getenv("PSCAL_NATIVE_NO_SET_GSLOT")) return false;
            if (ch->global_slot_is_const && ch->global_slot_is_const[g]) return false;
            uint8_t v = s->st[d - 1], T = c->gtype[g];
            if (!(v == T || (v == TT_I32 && (T == TT_DBL || T == TT_I64 || ttIsSmall(T))) || (v == TT_FLT && T == TT_DBL) ||
                  (ttIsSmall(T) && (v == TT_I64 || v == TT_U32)) || (ttIsInt(T) && ttIsSmall(v)) || ttSingleTakes(T, v))) return false;
            o->rd--;
            return true;
        }
        case ADD: case SUBTRACT: case MULTIPLY: case DIVIDE: case INT_DIV: case MOD: {
            if (d < 2) return false;
            uint8_t a = s->st[d - 2], b = s->st[d - 1], r;
            if (ttIsSmall(a)) a = TT_I32;
            if (ttIsSmall(b)) b = TT_I32;
            if (a == TT_U64 || b == TT_U64) {
                // Two QWords: a QWord. With a Double: a Double. With a Single
                // in Pascal: a Single, the QWord's bits read as an Int64 first
                // (asI64, as the VM's Single arithmetic takes an integer).
                // With another integer: a QWord (that integer below zero is
                // left to the VM).
                if (a == b || ttIsExt(a) || ttIsExt(b)) { if (op == DIVIDE) return false; r = TT_U64; }
                else if ((a == TT_DBL || b == TT_DBL) && op != INT_DIV && op != MOD) r = TT_DBL;
                else if ((a == TT_FLT || b == TT_FLT) && sNativeFlt && op != INT_DIV && op != MOD) r = TT_FLT;
                else return false;
                o->rd--;
                o->st[d - 2] = r;
                return true;
            }
            if (sNativeFlt && (a == TT_FLT || b == TT_FLT) && (a == TT_FLT || ttIsInt(a)) && (b == TT_FLT || ttIsInt(b))) {
                // Free Pascal's Single with a Single or an integer: a Single.
                if (op == INT_DIV || op == MOD) return false;
                o->rd--;
                o->st[d - 2] = TT_FLT;
                return true;
            }
            if ((a == TT_FLT && b == TT_DBL) || (a == TT_DBL && b == TT_FLT)) {
                if (op == INT_DIV || op == MOD) return false;
                o->rd--;
                o->st[d - 2] = TT_DBL;
                return true;
            }
            if (ttIsExt(a) && ttIsExt(b) && (!ttIsInt(a) || !ttIsInt(b))) {
                // With a Cardinal or a TN: an Int64 if either is, else a TN.
                if (op != ADD && op != SUBTRACT && op != MULTIPLY) return false;
                o->rd--;
                o->st[d - 2] = (a == TT_I64 || b == TT_I64) ? TT_I64 : TT_N;
                return true;
            }
            if (!ttIsNum(a) || !ttIsNum(b)) return false;
            if (op == DIVIDE) r = TT_DBL;
            else if (a == TT_DBL || b == TT_DBL) {
                if (op == INT_DIV || op == MOD) return false;
                r = TT_DBL;
            } else r = (a == TT_I64 || b == TT_I64) ? TT_I64 : TT_I32;
            if (r == TT_I32 && op == MULTIPLY && sNativeWideMul && sNativeU32 && !c->fl && ttWideMulConst(c, pc)) r = TT_N;
            o->rd--;
            o->st[d - 2] = r;
            return true;
        }
        case AND: case OR: case XOR: {
            // Both Boolean, or both Integer or Int64 (the VM's result: Int64
            // if either is, else Integer).
            if (d < 2 || getenv("PSCAL_NATIVE_NO_BITOPS")) return false;
            uint8_t a = s->st[d - 2], b = s->st[d - 1];
            if (a == TT_BOOL && b == TT_BOOL) { o->rd--; return true; }
            if (ttIsSmall(a)) a = TT_I32;
            if (ttIsSmall(b)) b = TT_I32;
            if ((a == TT_U64 || b == TT_U64) && (a == TT_U64 || ttIsExt(a)) && (b == TT_U64 || ttIsExt(b))) {
                // With a QWord: a QWord, the 64 bits of each (pscalIntResultLike2).
                o->rd--;
                o->st[d - 2] = TT_U64;
                return true;
            }
            if (!ttIsExt(a) || !ttIsExt(b)) return false;
            o->rd--;
            o->st[d - 2] = (a == TT_I64 || b == TT_I64) ? TT_I64 : (a == TT_I32 && b == TT_I32) ? TT_I32 : TT_N;
            return true;
        }
        case EQUAL: case NOT_EQUAL: case GREATER: case GREATER_EQUAL: case LESS: case LESS_EQUAL:
            if (d < 2) return false;
            if (s->st[d - 2] == TT_CHR && s->st[d - 1] == TT_CHR) {
                // Two Chars: their bytes compared (AS_CHAR of each).
                o->rd--;
                o->st[d - 2] = TT_BOOL;
                return true;
            }
            if (s->st[d - 2] == TT_U64 || s->st[d - 1] == TT_U64) {
                // A QWord with a QWord or another integer (vmCompareIntlike).
                uint8_t o_ = s->st[d - 2] == TT_U64 ? s->st[d - 1] : s->st[d - 2];
                if (o_ != TT_U64 && !ttIsSmall(o_) && !ttIsExt(o_)) return false;
                o->rd--;
                o->st[d - 2] = TT_BOOL;
                return true;
            }
            if (!((s->st[d - 2] == TT_FLT && s->st[d - 1] == TT_DBL) || (s->st[d - 2] == TT_DBL && s->st[d - 1] == TT_FLT)) &&
                !(sNativeSingle && (s->st[d - 2] == TT_FLT || s->st[d - 1] == TT_FLT) &&
                  (s->st[d - 2] == TT_FLT || s->st[d - 2] == TT_I32) && (s->st[d - 1] == TT_FLT || s->st[d - 1] == TT_I32)) &&
                !((ttIsSmall(s->st[d - 2]) || ttIsExt(s->st[d - 2])) && (ttIsSmall(s->st[d - 1]) || ttIsExt(s->st[d - 1]))) &&
                (!ttIsNum(s->st[d - 2]) || !ttIsNum(s->st[d - 1]))) return false;
            o->rd--;
            o->st[d - 2] = TT_BOOL;
            return true;
        case NEGATE:
            return d >= 1 && (s->st[d - 1] == TT_I32 || s->st[d - 1] == TT_DBL);
        case NOT:
        case TO_BOOL:
            return d >= 1 && s->st[d - 1] == TT_BOOL;
        case DUP:
            if (d < 1) return false;
            TT_PUSH(s->st[d - 1]);
            return true;
        case SWAP: {
            // The top two exchanged, each a plain scalar.
            if (d < 2) return false;
            uint8_t a = s->st[d - 2], b = s->st[d - 1];
            if (!(ttIsInt(a) || a == TT_DBL || a == TT_BOOL || a == TT_CHR) || !(ttIsInt(b) || b == TT_DBL || b == TT_BOOL || b == TT_CHR)) return false;
            o->st[d - 2] = b;
            o->st[d - 1] = a;
            return true;
        }
        case POP:
            if (d < 1) return false;
            o->rd--;
            return true;
        case JUMP_IF_FALSE:
            if (d < 1 || s->st[d - 1] != TT_BOOL) return false;
            o->rd--;
            return true;
        case JUMP:
            return true;
        case RESET_LOCAL: {
            int sl = code[pc + 1];
            if (sl < TT_MAXL) { o->known &= ~(1ULL << sl); o->may &= ~(1ULL << sl); }
            return true;
        }
        case INC_LOCAL: case DEC_LOCAL: {
            // Inc(x)/Dec(x) on an Integer or Int64 local (a result outside
            // its type is the VM's to decide).
            int sl = code[pc + 1];
            if (sl >= TT_MAXL || !ttIsInt(c->ltype[sl]) || getenv("PSCAL_NATIVE_NO_INC_LOCAL")) return false;
            if (c->fl && !(s->known & (1ULL << sl))) return false;
            o->known |= 1ULL << sl;
            return true;
        }
        case CALL_USER_PROC: {
            // Frameless: a call to a frameless routine, each argument of its
            // parameter's type (an integer for a Double, converted as the
            // VM's call converts it).
            if (!c->fl && !c->rcalls && !(c->mainlo && pc >= c->mainlo && !s->known)) return false;
            int t = vmNativeCallTarget(ch, c->procedures, pc);
            Symbol* cs = vmNativeCallSymbol(ch, c->procedures, pc);
            int ar = code[pc + 3];
            if (t < 0 || t >= ch->count || !c->flok[t] || !cs || cs->arity != ar || d < ar || !cs->type_def ||
                cs->type_def->child_count < ar) return false;
            if (!c->fl) {
                // From a region of ordinary code: scalars in, a scalar or
                // nothing out.
                if (cs->bytecode_address != t) return false;
                for (int i = 0; i < ar; i++) {
                    uint8_t pt = ttParamType(cs, i), at = s->st[d - ar + i];
                    if (at == TT_GREC && ttIsRec(pt)) continue;   // ttGRecArg matched this call's parameter
                    if (!pt || pt >= TT_REC || pt == TT_N || at == TT_N) return false;
                    if (!(at == pt || (pt == TT_DBL && (ttIsInt(at) || at == TT_FLT)) || (pt == TT_FLT && (at == TT_DBL || ttIsInt(at))))) return false;
                }
                o->rd = (uint8_t)(d - ar);
                if (cs->type != TYPE_VOID) {
                    uint8_t rt = ttRetType(cs);
                    if (!rt || rt >= TT_REC || rt == TT_N) return false;
                    TT_PUSH(rt);
                }
                return true;
            }
            for (int i = 0; i < ar; i++) {
                uint8_t pt = ttParamType(cs, i), at = s->st[d - ar + i];
                // The VM's call makes an Integer or a Single argument a Double.
                // A global's cell for a var parameter: a scalar's is used where
                // it is; a record's is unpacked and written back after the
                // call, so the routine and what it calls must reach no record
                // or array global by name.
                if (at == TT_GADDR) {
                    if (!ttIsRef(pt) || ttIsRef(ttRefOf(pt))) return false;
                    if (ttIsRec(ttRefOf(pt)) && (!sNativeGlobTouch || sNativeGlobTouch[t])) return false;
                    if (!ttIsRec(ttRefOf(pt)) && !ttRefScalar(ttRefOf(pt)) && !ttIsArrRef(pt)) return false;
                    continue;
                }
                // A Double or an Integer for a Single parameter: rounded to a Single.
                if (!pt || !(at == pt || (pt == TT_DBL && (ttIsInt(at) || at == TT_FLT)) || (pt == TT_FLT && (at == TT_DBL || ttIsInt(at))) ||
                             (pt == TT_N && ttIsExt(at)))) return false;
            }
            o->rd = (uint8_t)(d - ar);
            if (cs->type != TYPE_VOID) {
                uint8_t rt = ttRetType(cs);
                if (!rt) return false;
                TT_PUSH(rt);
            }
            return true;
        }
        case PUSH_TYPE_DEFAULT: {
            // Frameless: a flat record's default, every field zero.
            if (!c->fl || code[pc + 1] != TYPE_RECORD) return false;
            uint8_t rt = ttRecOfName(ch, (code[pc + 2] << 8) | code[pc + 3]);
            if (!rt) return false;
            TT_PUSH(rt);
            return true;
        }
        case RETURN: case EXIT:
            if (!c->fl) return false;
            if (c->ret) return d == 1 && s->st[0] == c->ret;
            return d == 0;
        case CALL_BUILTIN: {
            long long k = 0;
            int kind = ttBuiltinKind(c, pc, &k);
            if (kind == 9) return d >= 1 && ttIsRec(s->st[d - 1]);
            if (kind == 11) { if (d < 1 || s->st[d - 1] != TT_STR) return false; o->st[d - 1] = TT_I32; return true; }
            if (kind == 12) { if (d < 1 || !ttIsInt(s->st[d - 1])) return false; o->st[d - 1] = TT_CHR; return true; }
            if (kind == 13) { if (d < 1 || s->st[d - 1] != TT_CHR) return false; o->st[d - 1] = TT_I32; return true; }
            if (kind == 10) {
                if (d < 1 || !(s->st[d - 1] == TT_I32 || s->st[d - 1] == TT_I64 || ttIsSmall(s->st[d - 1]))) return false;
                o->st[d - 1] = TT_U8;
                return true;
            }
            // Frameless: abs of an Integer or Int64, of its type (the most
            // negative has none there: the VM's).
            if (kind == 8 && (c->fl ? sNativeArrRefs : sNativeSmall) && d >= 1 && (s->st[d - 1] == TT_I32 || s->st[d - 1] == TT_I64)) return true;
            if (kind == 14) {
                if (d < 1 || !(ttIsInt(s->st[d - 1]) || ttIsSmall(s->st[d - 1]) || s->st[d - 1] == TT_U32)) return false;
                o->st[d - 1] = TT_BOOL;
                return true;
            }
            if (kind == 15 || kind == 16) { if (d < 1 || s->st[d - 1] != TT_DBL) return false; o->st[d - 1] = TT_I32; return true; }
            if (kind == 17) return d >= 1 && ttIsInt(s->st[d - 1]);
            if (kind == 18) {
                if (d < 1 || !(ttIsInt(s->st[d - 1]) || ttIsSmall(s->st[d - 1]) || s->st[d - 1] == TT_U32 || s->st[d - 1] == TT_CHR)) return false;
                o->st[d - 1] = TT_CHR;
                return true;
            }
            if (kind >= 3) {
                if (d < 1 || !(s->st[d - 1] == TT_DBL || (s->st[d - 1] == TT_I32 && kind != 8))) return false;
                o->st[d - 1] = TT_DBL;
                return true;
            }
            int nargs = kind == 1 ? 2 : 3;
            if (!kind || d < nargs || s->st[d - 1] != TT_I32) return false;
            for (int i = 2; i <= nargs; i++) if (!ttIsExt(s->st[d - i]) && !ttIsSmall(s->st[d - i]) && s->st[d - i] != TT_U64) return false;
            long long lt = kind == 1 ? k : (k & 255);
            o->rd = (uint8_t)(d - nargs + 1);
            o->st[d - nargs] = lt == TYPE_INT64 ? TT_I64 : lt == TYPE_UINT64 ? TT_U64 : lt == TYPE_UINT32 ? TT_U32 : lt == TYPE_BYTE ? TT_U8 : TT_I32;
            return true;
        }
        default:
            return false;
    }
#undef TT_PUSH
}

// A region's start with no region instruction before it: nothing of its own
// on the stack, except after a call to a routine whose result type it
// handles, where that result is.
static TTState ttHead(TTCtx* c, int pc) {
    TTState h;
    memset(&h, 0, sizeof(h));
    h.set = true;
    BytecodeChunk* ch = c->chunk;
    if (pc >= 4 && pc - 4 >= c->lo && c->start[pc - 4] && c->live[pc - 4] && ch->code[pc - 4] == CALL_USER_PROC) {
        Symbol* cs = vmNativeCallSymbol(ch, c->procedures, pc - 4);
        uint8_t t = cs ? ttFromVarType(cs->type) : TT_NONE;
        if (t) { h.rd = 1; h.st[0] = t; }
    }
    return h;
}

static void ttRun(TTCtx* c) {
    int lo = c->lo, hi = c->hi, w = hi - lo;
    bool* haspred = calloc((size_t)w + 1, 1);
    for (int p = lo; p < hi; p++) {
        int len, tgt;
        bool falls;
        c->cand[p - lo] = c->start[p] && c->live[p] && ttShape(c, p, &len, &tgt, &falls);
    }
    // Where the VM fuses a run of instructions, a region holds all of it or
    // none: one cut in two runs both halves unfused, which cost nbody and
    // fannkuch more than the region gained.
    for (int p = lo; c->fused_run && p < hi; p++) {
        if (!c->start[p] || c->fused_run[p] <= 0) continue;
        int end = p + c->fused_run[p];
        bool whole = true;
        for (int q = p; q < end && q < hi && whole;) {
            int len, tgt;
            bool falls;
            if (!c->live[q] || !ttShape(c, q, &len, &tgt, &falls)) whole = false;
            else q += len;
        }
        if (!whole) {
            if (!c->probe && getenv("PSCAL_NATIVE_TT_DEBUG")) fprintf(stderr, "tt: fused run %d..%d not whole\n", p, end);
            for (int q = p; q < end && q < hi; q++) c->cand[q - lo] = false;
        }
    }
    for (int round = 0; round < 10000; round++) {
        memset(haspred, 0, (size_t)w + 1);
        for (int p = lo; p < hi; p++) {
            c->in[p - lo].set = false;
            if (!c->cand[p - lo]) continue;
            int len, tgt;
            bool falls;
            ttShape(c, p, &len, &tgt, &falls);
            if (falls && p + len < hi) haspred[p + len - lo] = true;
            if (tgt >= lo && tgt < hi) haspred[tgt - lo] = true;
        }
        for (int p = lo; p < hi; p++) if (c->cand[p - lo] && !haspred[p - lo]) c->in[p - lo] = ttHead(c, p);
        bool removed = false, changed = true;
        for (;;) {
        while (changed && !removed) {
            changed = false;
            for (int p = lo; p < hi && !removed; p++) {
                if (!c->cand[p - lo] || !c->in[p - lo].set) continue;
                TTState o;
                if (!ttStep(c, p, &c->in[p - lo], &o)) {
                    if (!c->probe && getenv("PSCAL_NATIVE_TT_DEBUG")) {
                        fprintf(stderr, "tt: %d %s out (rd %d:", p, kOpcodeNames[c->chunk->code[p]], c->in[p - lo].rd);
                        for (int i = 0; i < c->in[p - lo].rd; i++) fprintf(stderr, " %d", c->in[p - lo].st[i]);
                        fprintf(stderr, ")\n");
                    }
                    c->cand[p - lo] = false; removed = true; break;
                }
                int len, tgt;
                bool falls;
                ttShape(c, p, &len, &tgt, &falls);
                int succ[2] = { falls ? p + len : -1, tgt };
                for (int k = 0; k < 2; k++) {
                    int q = succ[k];
                    if (q < lo || q >= hi || !c->cand[q - lo]) continue;
                    TTState* iq = &c->in[q - lo];
                    if (!iq->set) { *iq = o; iq->set = true; changed = true; continue; }
                    if (iq->rd != o.rd || memcmp(iq->st, o.st, o.rd) != 0) {
                        if (!c->probe && getenv("PSCAL_NATIVE_TT_DEBUG")) fprintf(stderr, "tt: %d merge conflict from %d\n", q, p);
                        c->cand[q - lo] = false; removed = true; break;
                    }
                    uint64_t nk = iq->known & o.known;
                    if (nk != iq->known) { iq->known = nk; changed = true; }
                }
            }
        }
        // A loop held whole has no instruction without a predecessor, so
        // nothing above reached it: it is entered at its first instruction,
        // as a head is (nothing taken as known of the stack or the locals).
        int seed = -1;
        for (int p = lo; p < hi && !removed && seed < 0 && sNativeLoopHeads; p++)
            if (c->cand[p - lo] && !c->in[p - lo].set) seed = p;
        if (seed < 0) break;
        c->in[seed - lo] = ttHead(c, seed);
        changed = true;
        }
        if (!removed) break;
    }
    free(haspred);
    c->any = false;
    for (int p = lo; p < hi; p++) {
        c->cand[p - lo] = c->cand[p - lo] && c->in[p - lo].set;
        c->any = c->any || c->cand[p - lo];
    }
}

// The routine that starts at pc, by its symbol in the procedure tables.
static Symbol* vmNativeRoutineAt(HashTable* table, int pc, int depth) {
    if (!table || depth > 32) return NULL;
    for (int i = 0; i < HASHTABLE_SIZE; ++i) {
        for (Symbol* entry = table->buckets[i]; entry; entry = entry->next) {
            Symbol* r = resolveSymbolAlias(entry);
            if (r && r->is_defined && r->bytecode_address == pc) return r;
            if (entry->type_def && entry->type_def->symbol_table) {
                Symbol* s = vmNativeRoutineAt((HashTable*)entry->type_def->symbol_table, pc, depth + 1);
                if (s) return s;
            }
        }
    }
    return NULL;
}

// After the regions are decided: a region (instructions joined by the
// region's own edges) with no loop in it and only a few instructions goes
// back to level 2, its entry and exit costing more than it saves; then which
// locals each instruction may read before writing (what an entry loads).
static void ttFinish(TTCtx* c) {
    int lo = c->lo, hi = c->hi, w = hi - lo;
    int* comp = malloc(sizeof(int) * ((size_t)w + 1));
    for (int i = 0; i <= w; i++) comp[i] = i;
#define TT_FIND(x) ({ int r_ = (x); while (comp[r_] != r_) r_ = comp[r_] = comp[comp[r_]]; r_; })
    for (int p = lo; p < hi; p++) {
        if (!c->cand[p - lo]) continue;
        int len, tgt;
        bool falls;
        ttShape(c, p, &len, &tgt, &falls);
        int succ[2] = { falls ? p + len : -1, tgt };
        for (int k = 0; k < 2; k++) {
            int q = succ[k];
            if (q < lo || q >= hi || !c->cand[q - lo]) continue;
            int a = TT_FIND(p - lo), b = TT_FIND(q - lo);
            if (a != b) comp[a] = b;
        }
    }
    int* size = calloc((size_t)w + 1, sizeof(int));
    bool* loop = calloc((size_t)w + 1, 1);
    for (int p = lo; p < hi; p++) {
        if (!c->cand[p - lo]) continue;
        int r = TT_FIND(p - lo);
        size[r]++;
        int len, tgt;
        bool falls;
        ttShape(c, p, &len, &tgt, &falls);
        if (tgt >= lo && tgt <= p && c->cand[tgt - lo]) loop[r] = true;
    }
    c->any = false;
    for (int p = lo; p < hi; p++) {
        if (!c->cand[p - lo]) continue;
        int r = TT_FIND(p - lo);
        if (!loop[r] && size[r] < c->min_size) c->cand[p - lo] = false;
        c->any = c->any || c->cand[p - lo];
        if (c->cand[p - lo] && (c->chunk->code[p] == CALL_BUILTIN || (c->chunk->code[p] == CALL_USER_PROC && !c->fl))) c->has_builtin = true;
    }
#undef TT_FIND
    free(comp);
    free(size);
    free(loop);
    // Liveness over the regions' edges; leaving a region needs no local
    // (its slots are current).
    for (bool changed = true; changed;) {
        changed = false;
        for (int p = hi - 1; p >= lo; p--) {
            if (!c->cand[p - lo]) continue;
            int len, tgt;
            bool falls;
            ttShape(c, p, &len, &tgt, &falls);
            uint64_t out = 0;
            int succ[2] = { falls ? p + len : -1, tgt };
            for (int k = 0; k < 2; k++) {
                int q = succ[k];
                if (q >= lo && q < hi && c->cand[q - lo]) out |= c->livein[q - lo];
            }
            uint8_t op = c->chunk->code[p];
            int sl = c->chunk->code[p + 1];
            uint64_t bit = sl < TT_MAXL ? 1ULL << sl : 0;
            uint64_t li = out;
            bool elem = false;
            {
                int eb, es, el, ef;
                bool est;
                uint8_t eT;
                TTField fd;
                elem = ttElem(c, p, &eb, &es, &est, &el, &ef, &eT) || ttField(c, p, &fd);  // reads and writes no typed local
            }
            if (elem) {}
            else if ((op == SET_LOCAL || op == GET_LOCAL_ADDRESS) && sl < TT_MAXL && c->ltype[sl] == TT_N) li |= bit;  // a store there reads its type
            else if (op == SET_LOCAL || op == GET_LOCAL_ADDRESS || op == RESET_LOCAL) li &= ~bit;
            if (!elem && (op == GET_LOCAL || op == INC_LOCAL || op == DEC_LOCAL)) li |= bit;
            if (li != c->livein[p - lo]) { c->livein[p - lo] = li; changed = true; }
        }
    }
}

// Decides the segment [lo, hi)'s regions: the locals' types (parameters'
// from the routine's symbol, the rest from what is stored in them), then
// which instructions are held with which state before each.
static void ttAnalyzeSeg(TTCtx* c) {
    memset(c->ltype, 0, sizeof(c->ltype));
    c->lsgl = 0;
    c->rcalls = c->flok && sNativeRefs && getenv("PSCAL_NATIVE_NO_REGION_CALLS") == NULL;
    c->mainlo = 0;
    if (c->rcalls && !c->fl && sNativeSmall && !getenv("PSCAL_NATIVE_NO_MAIN_CALLS")) {
        int after = c->lo;
        for (int pc = c->lo; pc < c->hi; pc += getInstructionLength(c->chunk, pc)) if (c->chunk->code[pc] == RETURN) after = pc + 1;
        c->mainlo = after > c->lo ? after : 0;
    }
    for (int pc = c->lo; c->rcalls && pc < c->hi; pc += getInstructionLength(c->chunk, pc)) {
        uint8_t* code = c->chunk->code;
        if (code[pc] == GET_LOCAL_ADDRESS && !(pc + 3 < c->chunk->count && code[pc + 2] == SWAP && code[pc + 3] == SET_INDIRECT)) {
            // Its address for something other than a store: a record's or an
            // array's (no C variable holds those here) is harmless, but which
            // it is is not known yet, so any counts.
            c->rcalls = false;
        }
        if (code[pc] == GET_UPVALUE_ADDRESS || code[pc] == GET_UPVALUE || code[pc] == SET_UPVALUE) c->rcalls = false;
    }
    Symbol* rs = c->lo > 0 ? vmNativeRoutineAt(c->procedures, c->lo, 0) : NULL;
    if (rs && rs->type_def) {
        for (int i = 0; i < rs->arity && i < TT_MAXL && i < rs->type_def->child_count; i++) {
            AST* pa = rs->type_def->children[i];
            if (pa && !pa->by_ref) { c->ltype[i] = ttFromVarType(pa->var_type); if (c->ltype[i] == TT_U32) c->ltype[i] = TT_N; }
            if (pa && !pa->by_ref && pa->var_type == TYPE_FLOAT && sNativeSingle && (!c->fl || sNativeFlSingle) && i < 64) { c->ltype[i] = TT_FLT; c->lsgl |= 1ULL << i; }
        }
        // A Single function's result (the slot after its parameters).
        if (rs->type == TYPE_FLOAT && sNativeSingle && (!c->fl || sNativeFlSingle) && rs->arity < TT_MAXL && rs->arity < 64) { c->ltype[rs->arity] = TT_FLT; c->lsgl |= 1ULL << rs->arity; }
    }
    // The locals declared Single: RESET_LOCAL s; a Single zero; SET_LOCAL s
    // (a declaration's own store, which leaves the slot a Single).
    for (int pc = c->lo; sNativeSingle && (!c->fl || sNativeFlSingle) && pc + 5 < c->hi; pc += getInstructionLength(c->chunk, pc)) {
        uint8_t* code = c->chunk->code;
        if (code[pc] != RESET_LOCAL || code[pc + 2] != CONSTANT || code[pc + 4] != SET_LOCAL || code[pc + 5] != code[pc + 1]) continue;
        int sl = code[pc + 1], ci = code[pc + 3];
        if (sl >= TT_MAXL || sl >= 64 || ci >= c->chunk->constants_count || VALUE_TYPE(c->chunk->constants[ci]) != TYPE_FLOAT) continue;
        if (c->jt[pc + 2] || c->jt[pc + 4]) continue;
        c->lsgl |= 1ULL << sl;
    }
    // The string locals: a string parameter by value, a local INIT_LOCAL_STRING makes.
    c->lstr = 0;
    if (sNativeChr && !c->fl) {
        for (int i = 0; rs && rs->type_def && i < rs->arity && i < TT_MAXL && i < rs->type_def->child_count; i++) {
            AST* pa = rs->type_def->children[i];
            if (pa && !pa->by_ref && pa->var_type == TYPE_STRING) c->lstr |= 1ULL << i;
        }
        for (int pc = c->lo; pc < c->hi; pc += getInstructionLength(c->chunk, pc)) {
            uint8_t* code = c->chunk->code;
            if (code[pc] == INIT_LOCAL_STRING && code[pc + 1] < TT_MAXL) c->lstr |= 1ULL << code[pc + 1];
        }
    }
    // Arrays of one dimension: each local's element type, from its
    // INIT_LOCAL_ARRAY or its parameter's declared type (a guess the region
    // checks on every element it reads or stores).
    memset(c->aet, 0, sizeof(c->aet));
    memset(c->aer, 0, sizeof(c->aer));
    bool aconf[TT_MAXL] = { false }, rseen[TT_MAXL] = { false };
    for (int pc = c->lo; pc < c->hi; pc += getInstructionLength(c->chunk, pc)) {
        uint8_t* code = c->chunk->code;
        if (code[pc] != INIT_LOCAL_ARRAY || pc + 3 >= c->chunk->count) continue;
        int sl = code[pc + 1], dims = code[pc + 2], at = pc + 3 + dims * 4;
        if (sl >= TT_MAXL || at >= c->chunk->count) continue;
        // A dynamic array is declared with no dimensions; SetLength gives it one.
        uint8_t t = dims <= (sNativeDims2 && !c->fl ? 2 : 1) ? ttElemFromVarType((VarType)code[at]) : TT_NONE;
        if (c->aet[sl] && c->aet[sl] != t) aconf[sl] = true;
        c->aet[sl] = t;
        uint8_t rk = dims == 1 && code[at] == TYPE_RECORD && at + 2 < c->chunk->count ? ttRecOfName(c->chunk, (code[at + 1] << 8) | code[at + 2]) : TT_NONE;
        if (rseen[sl] && c->aer[sl] != rk) aconf[sl] = true;
        rseen[sl] = true;
        c->aer[sl] = rk;
    }
    if (rs && rs->type_def) {
        for (int i = 0; i < rs->arity && i < TT_MAXL && i < rs->type_def->child_count; i++) {
            AST* pa = rs->type_def->children[i];
            if (!pa) continue;
            AST* cands[2] = { pa->type_def, pa->right };
            for (int k = 0; k < 2 && !c->aet[i]; k++) {
                AST* r = cands[k] ? vmResolveTypeAlias(cands[k]) : NULL;
                if (r && r->type == AST_ARRAY_TYPE && r->child_count <= (sNativeDims2 && !c->fl ? 2 : 1)) c->aet[i] = ttElemFromVarType(vmResolveArrayElementType(r));
            }
            for (int k = 0; k < 2 && !c->aer[i]; k++) {
                AST* r = cands[k] ? vmResolveTypeAlias(cands[k]) : NULL;
                if (r && r->type == AST_ARRAY_TYPE && r->child_count == 1 && vmResolveArrayElementType(r) == TYPE_RECORD) c->aer[i] = ttRecOfAst(r->right);
            }
        }
    }
    for (int sl = 0; sl < TT_MAXL; sl++) if (aconf[sl]) c->aet[sl] = c->aer[sl] = TT_NONE;
    for (int pass = 0; pass < 4; pass++) {
        memset(c->prop, 0, sizeof(c->prop));
        c->probe = true;
        ttRun(c);
        bool more = false;
        for (int s = 0; s < TT_MAXL; s++) {
            if (!c->ltype[s] && c->prop[s] && c->prop[s] != TT_CONFLICT) { c->ltype[s] = c->prop[s]; more = true; }
        }
        if (!more) break;
    }
    c->probe = false;
    ttRun(c);
    if (c->any) ttFinish(c);
}

// Frameless routines (level 3's second step): a routine whose every
// instruction a region can hold, with the parameters typed on entry and
// nothing else set, calls only to routines of the same kind and a result of
// a type regions handle, runs as one C function on typed values with no VM
// frame (fl_<pc>). Where it cannot go on (a check that fails, a signal, no
// room for the frames it would have had), each active call writes its frame
// and stack into the VM, innermost first as the C returns, and the VM's own
// code goes on at that instruction: nothing is run twice.
//
// Whether the routine [c->lo, c->hi) is such a routine, with c->ltype and
// c->flok decided: its states from its start, every instruction reached held
// and, at each, the locals stored on some path the ones stored on all (a
// local's slot the VM fills on one path only would differ on the way out).
static bool flRun(TTCtx* c, uint64_t params) {
    int lo = c->lo, hi = c->hi;
    for (int p = lo; p < hi; p++) { c->in[p - lo].set = false; c->cand[p - lo] = c->start[p] && c->live[p]; }
    if (!c->cand[0]) return false;
    TTState* h = &c->in[0];
    memset(h, 0, sizeof(*h));
    h->set = true;
    h->known = h->may = params;
    for (bool changed = true; changed;) {
        changed = false;
        for (int p = lo; p < hi; p++) {
            if (!c->cand[p - lo] || !c->in[p - lo].set) continue;
            int len, tgt;
            bool falls;
            TTState o;
            if (!ttShape(c, p, &len, &tgt, &falls) || !ttStep(c, p, &c->in[p - lo], &o)) {
                if (getenv("PSCAL_NATIVE_TT_DEBUG")) fprintf(stderr, "fl: %d: %d %s not held\n", lo, p, kOpcodeNames[c->chunk->code[p]]);
                return false;
            }
            int succ[2] = { falls ? p + len : -1, tgt };
            for (int k = 0; k < 2; k++) {
                int q = succ[k];
                if (q < 0) continue;
                if (q < lo || q >= hi || !c->cand[q - lo]) return false;
                TTState* iq = &c->in[q - lo];
                if (!iq->set) { *iq = o; iq->set = true; changed = true; continue; }
                if (iq->rd != o.rd || memcmp(iq->st, o.st, o.rd) != 0) return false;
                uint64_t nk = iq->known & o.known, nm = iq->may | o.may;
                if (nk != iq->known || nm != iq->may) { iq->known = nk; iq->may = nm; changed = true; }
            }
        }
    }
    // A local set on some of the paths to an instruction (a for loop's limit
    // inside another loop): whether it is set is kept as the routine runs
    // (ms_), for the way out to write the slot as the VM would have it. Not a
    // TN, whose store depends on whether the slot is set.
    c->maybe = 0;
    for (int p = lo; p < hi; p++) {
        if (c->cand[p - lo] && c->in[p - lo].set && c->in[p - lo].known != c->in[p - lo].may) {
            uint64_t diff = c->in[p - lo].may & ~c->in[p - lo].known;
            bool ok = sNativeArrRefs && !(c->in[p - lo].known & ~c->in[p - lo].may);
            for (int sl = 0; ok && sl < TT_MAXL; sl++)
                if ((diff & (1ULL << sl)) && (!c->ltype[sl] || c->ltype[sl] == TT_N || ttIsRef(c->ltype[sl]) || ttIsArrVal(c->ltype[sl]))) ok = false;
            if (!ok) {
                if (getenv("PSCAL_NATIVE_TT_DEBUG")) fprintf(stderr, "fl: %d: %d a local set on one path only\n", lo, p);
                return false;
            }
            c->maybe |= diff;
        }
        c->cand[p - lo] = c->cand[p - lo] && c->in[p - lo].set;
    }
    return true;
}

// A frameless routine's flat record slots: its parameters of such a type,
// and each local whose only stores of a default are of one such type
// (PUSH_TYPE_DEFAULT; SET_LOCAL). Slots the scalar analysis typed keep it.
static bool flLocalArr(const TTCtx* c, int pc, int* sl, int* lb, int* n, uint8_t* t, int* vt, int* nm);
static int flLocalArrBytes(uint8_t t);
static void flRecLtypes(TTCtx* c, Symbol* rs) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    for (int i = 0; i < rs->arity && i < TT_MAXL; i++) {
        uint8_t t = ttParamType(rs, i);
        if (ttIsRec(t) || ttIsRef(t) || ttIsArrVal(t)) c->ltype[i] = t;
    }
    uint8_t seen[TT_MAXL] = { 0 };
    for (int pc = c->lo; pc < c->hi; pc += getInstructionLength(ch, pc)) {
        if (code[pc] != PUSH_TYPE_DEFAULT || code[pc + 1] != TYPE_RECORD) continue;
        int q = pc + 4;
        if (q + 1 >= c->hi || code[q] != SET_LOCAL || code[q + 1] >= TT_MAXL) continue;
        int sl = code[q + 1];
        uint8_t t = ttRecOfName(ch, (code[pc + 2] << 8) | code[pc + 3]);
        if (!t) continue;
        seen[sl] = (seen[sl] == 0 || seen[sl] == t) ? t : TT_CONFLICT;
    }
    for (int sl = rs->arity; sl < TT_MAXL; sl++) if (!c->ltype[sl] && ttIsRec(seen[sl])) c->ltype[sl] = seen[sl];
    // Local arrays as C arrays: one INIT_LOCAL_ARRAY each, 16 KB in all (1 KB
    // in a routine that calls another: it may be called again while it runs).
    int cnt[TT_MAXL] = { 0 }, bytes = 0;
    uint8_t at[TT_MAXL] = { 0 };
    bool calls = false;
    for (int pc = c->lo; pc < c->hi; pc += getInstructionLength(ch, pc)) {
        if (code[pc] == CALL_USER_PROC) calls = true;
        if (code[pc] != INIT_LOCAL_ARRAY || code[pc + 1] >= TT_MAXL) continue;
        int sl, lb, n, vt, nm;
        uint8_t t;
        cnt[code[pc + 1]]++;
        if (flLocalArr(c, pc, &sl, &lb, &n, &t, &vt, &nm)) { at[sl] = t; bytes += n * flLocalArrBytes(t); }
        else at[code[pc + 1]] = TT_NONE;
    }
    if (bytes <= (calls ? 1024 : 16384))
        for (int sl = rs->arity; sl < TT_MAXL; sl++) if (!c->ltype[sl] && cnt[sl] == 1 && at[sl]) c->ltype[sl] = (uint8_t)(TT_SAR + at[sl]);
}

// INIT_LOCAL_ARRAY at pc as a frameless routine can hold it in a C array: one
// dimension with constant bounds, elements an Integer, Int64, Double or
// Boolean that take the plain same-type store.
static bool flLocalArr(const TTCtx* c, int pc, int* sl, int* lb, int* n, uint8_t* t, int* vt, int* nm) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    if (!sNativeArrRefs || getenv("PSCAL_NATIVE_NO_LOCAL_ARRAYS") || code[pc] != INIT_LOCAL_ARRAY || code[pc + 2] != 1) return false;
    *sl = code[pc + 1];
    int li = (code[pc + 3] << 8) | code[pc + 4], ui = (code[pc + 5] << 8) | code[pc + 6];
    if (*sl >= TT_MAXL || li == 0xFFFF || ui == 0xFFFF || li >= ch->constants_count || ui >= ch->constants_count) return false;
    Value lv = ch->constants[li], uv = ch->constants[ui];
    if (!isIntlikeType(VALUE_TYPE(lv)) || !isIntlikeType(VALUE_TYPE(uv))) return false;
    long long l = asI64(lv), u = asI64(uv);
    if (l < -1000000 || u > 1000000 || u < l || u - l + 1 > 2048) return false;
    VarType et = (VarType)code[pc + 7];
    *t = et == TYPE_INT32 ? TT_I32 : et == TYPE_INT64 ? TT_I64 : et == TYPE_DOUBLE ? TT_DBL : et == TYPE_BOOLEAN ? TT_BOOL : et == TYPE_BYTE ? TT_U8 : TT_NONE;
    if (!*t) return false;
    *nm = (code[pc + 8] << 8) | code[pc + 9];
    if (*nm >= ch->constants_count) return false;
    Value nv = ch->constants[*nm];
    AST* def = NULL;
    if (VALUE_TYPE(nv) == TYPE_STRING && AS_STRING(nv) && AS_STRING(nv)[0] != '\0') def = vmLookupType(AS_STRING(nv));
    if (!pscalNativeElemStoreOk(def, (int)et)) return false;
    *lb = (int)l; *n = (int)(u - l + 1); *vt = (int)et;
    return true;
}
static int flLocalArrBytes(uint8_t t) { return t == TT_I32 ? 4 : t == TT_BOOL || t == TT_U8 ? 1 : 8; }

// A frameless routine's array slots as the element and field shapes look
// them up: each array parameter's element type, from its slot's type.
static void flArrTypes(TTCtx* c) {
    memset(c->aet, 0, sizeof(c->aet));
    memset(c->aer, 0, sizeof(c->aer));
    for (int sl = 0; sl < TT_MAXL; sl++) {
        uint8_t t = c->ltype[sl], b = ttIsRef(t) ? ttRefOf(t) : t;
        if (ttIsSar(b)) c->aet[sl] = (uint8_t)(b - TT_SAR);
        if (ttIsArr(b) && (ttIsRef(t) || t == b)) c->aer[sl] = (uint8_t)(TT_REC + (b - TT_ARR));
    }
    memset(c->lan, 0, sizeof(c->lan));
    for (int pc = c->lo; pc < c->hi; pc += getInstructionLength(c->chunk, pc)) {
        int sl, lb, n, vt, nm;
        uint8_t t;
        if (c->chunk->code[pc] != INIT_LOCAL_ARRAY || !flLocalArr(c, pc, &sl, &lb, &n, &t, &vt, &nm) || c->ltype[sl] != TT_SAR + t) continue;
        c->lan[sl] = n; c->lalb[sl] = lb; c->lainit[sl] = pc; c->lavt[sl] = vt; c->lanm[sl] = nm;
    }
}

// A routine's symbol as frameless routines need it: scalar parameters by
// value, a scalar result or none, no upvalues, no routines nested in it (they
// would reach its locals) and at most TT_MAXL slots. NULL otherwise.
static Symbol* flSymbol(HashTable* procedures, int lo) {
    Symbol* rs = vmNativeRoutineAt(procedures, lo, 0);
    if (!rs || rs->upvalue_count != 0 || !rs->type_def || rs->type_def->child_count < rs->arity) return NULL;
    if (rs->arity + rs->locals_count > TT_MAXL || rs->arity > 6) return NULL;
    if (rs->type != TYPE_VOID && !ttRetType(rs)) {
        if (getenv("PSCAL_NATIVE_TT_DEBUG") && rs->type == TYPE_RECORD) fprintf(stderr, "fl: %d: result not a flat record\n", lo);
        return NULL;
    }
    for (int i = 0; i < rs->arity; i++) {
        if (ttParamType(rs, i)) continue;
        AST* pa = rs->type_def->children[i];
        if (getenv("PSCAL_NATIVE_TT_DEBUG") && pa && pa->var_type == TYPE_RECORD)
            fprintf(stderr, "fl: %d: parameter %d not a flat record by value\n", lo, i);
        else if (getenv("PSCAL_NATIVE_TT_DEBUG") && pa) {
            AST* r0 = pa->type_def ? vmResolveTypeAlias(pa->type_def) : NULL;
            AST* r1 = pa->right ? vmResolveTypeAlias(pa->right) : NULL;
            fprintf(stderr, "fl: %d: parameter %d (%s%s) not taken: type_def %s/%d children, right %s/%d children\n", lo, i, pa->by_ref ? "by reference, " : "",
                    varTypeToString(pa->var_type), r0 ? astTypeToString(r0->type) : "none", r0 ? r0->child_count : -1,
                    r1 ? astTypeToString(r1->type) : "none", r1 ? r1->child_count : -1);
        }
        return NULL;
    }
    HashTable* nested = (HashTable*)rs->type_def->symbol_table;
    if (nested) for (int i = 0; i < HASHTABLE_SIZE; ++i) if (nested->buckets[i]) return NULL;
    return rs;
}

static void ttStackVar(char* b, size_t n, uint8_t t, int i) {
    if (ttIsRef(t)) snprintf(b, n, "tf%d", i);
    else if (t == TT_STR) snprintf(b, n, "ts%d", i);
    else if (t == TT_GADDR) snprintf(b, n, "tg%d", i);
    else if (t == TT_GREC || t == TT_SETL) snprintf(b, n, "tq%d", i);
    else if (ttIsArrVal(t)) snprintf(b, n, "ta%d", i);
    else if (ttIsRec(t)) snprintf(b, n, "tr%d_%d", t - TT_REC, i);
    else snprintf(b, n, "%s%d", t == TT_N ? "tn" : t == TT_DBL || t == TT_FLT ? "td" : "ti", i);
}
static void ttLocalVar(char* b, size_t n, uint8_t t, int s) {
    if (ttIsRef(t)) snprintf(b, n, "lf%d", s);
    else if (ttIsArrVal(t)) snprintf(b, n, "la%d", s);
    else if (ttIsRec(t)) snprintf(b, n, "lr%d", s);
    else snprintf(b, n, "%s%d", t == TT_N ? "ln" : t == TT_DBL || t == TT_FLT ? "ld" : "li", s);
}
// A whole Value from the C variable v of type t.
static void ttBoxExpr(char* b, size_t n, uint8_t t, const char* v) {
    if (t == TT_N) snprintf(b, n, "TT_BOX((VarType)%s.t, TT_TG_N(%s))", v, v);
    else if (t == TT_STR || t == TT_GREC || t == TT_SETL) snprintf(b, n, "pscalNativeCopyCell((Value*)%s)", v);   // what GET_LOCAL or GET_GSLOT would have pushed
    else snprintf(b, n, "TT_BOX(%s, TT_TG_%s(%s))", ttVarTypeName(t), ttSuffix(t), v);
}
// The test that the Value e is not (is) of type t.
static void ttNotType(char* b, size_t n, uint8_t t, const char* e) {
    if (t == TT_N) snprintf(b, n, "!TT_ISN(VALUE_TYPE(%s))", e);
    else snprintf(b, n, "VALUE_TYPE(%s) != %s", e, ttVarTypeName(t));
}
// An integer variable's value, and whether its Value is an Int64.
static void ttValExpr(char* b, size_t n, uint8_t t, const char* v) {
    snprintf(b, n, t == TT_N ? "%s.v" : "%s", v);
}
static void ttWideExpr(char* b, size_t n, uint8_t t, const char* v) {
    if (t == TT_N) snprintf(b, n, "(%s.t == TYPE_INT64)", v);
    else snprintf(b, n, "%s", t == TT_I64 ? "1" : "0");
}

// The region's stack moved to the VM's (as the VM would hold it).
static void ttFlush(FILE* f, const TTState* s) {
    for (int i = 0; i < s->rd; i++) {
        char v[16];
        ttStackVar(v, sizeof(v), s->st[i], i);
        char bx[96];
        ttBoxExpr(bx, sizeof(bx), s->st[i], v);
        fprintf(f, "SP[%d] = %s; ", i, bx);
    }
    if (s->rd) fprintf(f, "SP += %d; ", s->rd);
}

// Where a check before the instruction at pc fails: its ordinary C, with
// the stack as it was before it.
// Frameless: this call's frame into the VM -- its slots (a local not set is
// nil, as in the VM), the first nops values of its stack after them, the
// frame's fields as vmCallUserProcAt sets them (its return address is the
// caller's to set).
static void flSave(FILE* f, const TTCtx* c, const TTState* s, int nops) {
    for (int sl = 0; sl < c->nslots; sl++) {
        char v[16];
        if (sl < TT_MAXL && (s->known & (1ULL << sl)) && c->ltype[sl]) {
            ttLocalVar(v, sizeof(v), c->ltype[sl], sl);
            if (ttIsRef(c->ltype[sl])) fprintf(f, "pscalNativeRefSave(&base[%d], %s.c); ", sl, v);
            else if (c->lan[sl] && c->ltype[sl] == TT_SAR + TT_U8) fprintf(f, "pscalNativeLocalArrMakeBytes(vm, &base[%d], %d, %d, %d, lc%d); ", sl, c->lalb[sl], c->lan[sl], c->lanm[sl], sl);
            else if (c->lan[sl]) fprintf(f, "{ Value* e_ = pscalNativeLocalArrMake(vm, &base[%d], %d, %d, %d, %d); if (e_) for (int i_ = 0; i_ < %d; i_++) e_[i_].bits = TT_TG_%s(lc%d[i_]); } ",
                                 sl, c->lalb[sl], c->lan[sl], c->lavt[sl], c->lanm[sl], c->lan[sl], ttSuffix((uint8_t)(c->ltype[sl] - TT_SAR)), sl);
            else if (ttIsArrVal(c->ltype[sl])) fprintf(f, "pscalNativeArrSave(&base[%d], %s); ", sl, v);
            else if (ttIsRec(c->ltype[sl])) fprintf(f, "rt%d_box(vm, &base[%d], %s); ", c->ltype[sl] - TT_REC, sl, v);
            else { char bx[96]; ttBoxExpr(bx, sizeof(bx), c->ltype[sl], v); fprintf(f, "base[%d] = %s; ", sl, bx); }
        } else if (sl < TT_MAXL && (s->may & c->maybe & (1ULL << sl)) && c->ltype[sl]) {
            // Set on some paths here: as the routine's run has it.
            ttLocalVar(v, sizeof(v), c->ltype[sl], sl);
            fprintf(f, "if (ms_ & 0x%llxULL) { ", 1ULL << sl);
            if (ttIsRec(c->ltype[sl])) fprintf(f, "rt%d_box(vm, &base[%d], %s); ", c->ltype[sl] - TT_REC, sl, v);
            else { char bx[96]; ttBoxExpr(bx, sizeof(bx), c->ltype[sl], v); fprintf(f, "base[%d] = %s; ", sl, bx); }
            fprintf(f, "} else base[%d] = makeNil(); ", sl);
        } else {
            fprintf(f, "base[%d] = makeNil(); ", sl);
        }
    }
    for (int i = 0; i < nops; i++) {
        char v[16];
        ttStackVar(v, sizeof(v), s->st[i], i);
        if (ttIsRef(s->st[i])) fprintf(f, "pscalNativeRefSave(&base[%d], %s.c); ", c->nslots + i, v);
        else if (s->st[i] == TT_GADDR) fprintf(f, "pscalNativeRefSave(&base[%d], %s); ", c->nslots + i, v);
        else if (ttIsArrVal(s->st[i])) fprintf(f, "pscalNativeArrSave(&base[%d], %s); ", c->nslots + i, v);
        else if (ttIsRec(s->st[i])) fprintf(f, "rt%d_box(vm, &base[%d], %s); ", s->st[i] - TT_REC, c->nslots + i, v);
        else { char bx[96]; ttBoxExpr(bx, sizeof(bx), s->st[i], v); fprintf(f, "base[%d] = %s; ", c->nslots + i, bx); }
    }
    fprintf(f, "FL_FRAME(%d, %d); ", c->lo, c->nslots);
}

// Frameless: leave at pc, the VM to go on there with this state.
static void flBail(FILE* f, const TTCtx* c, const TTState* s, int pc) {
    fprintf(f, "{ ");
    // PSCAL_NATIVE_FL_TRACE (when the C is written): each way out is named.
    if (getenv("PSCAL_NATIVE_FL_TRACE")) fprintf(f, "pscalNativeFlLeft(%d, %d); ", c->lo, pc);
    flSave(f, c, s, s->rd);
    fprintf(f, "vm->ip = vm->lastInstruction = vm->chunk->code + %d; SP = base + %d; FL_RET(1); }", pc, c->nslots + s->rd);
}

static void ttFail(FILE* f, const TTCtx* c, const TTState* s, int pc) {
    if (c->fl) { flBail(f, c, s, pc); return; }
    fprintf(f, "{ ");
    ttFlush(f, s);
    fprintf(f, "goto G%d; }", pc);
}

// On to q with state o: inside the region straight to its typed C, anywhere
// else through the stack's move to q's ordinary C. Backward, the loop-top
// checks first.
static void ttGoto(FILE* f, const TTCtx* c, const TTState* o, int from, int q) {
    if (c->fl) {
        // Every successor is the routine's own; backward, the loop-top checks
        // are the VM's to act on.
        if (q <= from) { fprintf(f, "if (ATTN_LOOP()) "); flBail(f, c, o, q); fprintf(f, " "); }
        fprintf(f, "goto F%d;", q);
        return;
    }
    bool in = q >= c->lo && q < c->hi && c->cand[q - c->lo];
    if (q <= from) {
        fprintf(f, "if (ATTN_LOOP()) { ");
        ttFlush(f, o);
        fprintf(f, "vm->ip = vm->chunk->code + %d; ATTEND(); } ", q);
    }
    if (in) { fprintf(f, "goto R%d;", q); return; }
    fprintf(f, "{ ");
    ttFlush(f, o);
    fprintf(f, "goto L%d; }", q);
}

// Entry to the region at pc from outside it: room for its stack, the types
// of what it takes from the VM's stack and slots checked, then its typed C.
static void ttEmitStub(FILE* f, const TTCtx* c, int pc) {
    const TTState* s = &c->in[pc - c->lo];
    fprintf(f, "L%d: /* typed entry */\n", pc);
    for (int i = 0; i < s->rd; i++) {
        // A string read in place is only ever pushed inside the region: the
        // VM's stack holds a copy here, and its ordinary code goes on.
        if (s->st[i] == TT_STR || s->st[i] == TT_GREC || s->st[i] == TT_SETL) { fprintf(f, "    goto G%d;\n", pc); return; }
    }
    fprintf(f, "    if (__builtin_expect((size_t)(SP - vm->stack) + %d >= vm->stackCommittedValues, 0)) goto G%d;\n", TT_MAXD, pc);
    if (c->has_builtin) fprintf(f, "    if (pscalNativeBuiltinProfiling()) goto G%d;\n", pc);
    if (c->chunk->global_pas_exc_pending_slot >= 0) fprintf(f, "    if (TT_EXC_PENDING()) goto G%d;\n", pc);
    // Every local the region holds as known has its slot's type checked (its
    // stores rely on it); only those it may read before writing are loaded.
    uint64_t load = s->known & c->livein[pc - c->lo];
    if (s->rd || s->known) {
        fprintf(f, "    if (0");
        for (int i = 0; i < s->rd; i++) {
            char e[32], nt[96];
            snprintf(e, sizeof(e), "SP[%d]", i - s->rd);
            ttNotType(nt, sizeof(nt), s->st[i], e);
            fprintf(f, " || %s", nt);
        }
        for (int sl = 0; sl < TT_MAXL; sl++) {
            if (!(s->known & (1ULL << sl))) continue;
            char e[32], nt[96];
            snprintf(e, sizeof(e), "slots[%d]", sl);
            ttNotType(nt, sizeof(nt), c->ltype[sl], e);
            fprintf(f, " || %s", nt);
        }
        fprintf(f, ") goto G%d;\n    ", pc);
        for (int i = 0; i < s->rd; i++) {
            char v[16];
            ttStackVar(v, sizeof(v), s->st[i], i);
            fprintf(f, "%s = TT_UN_%s(SP[%d]); ", v, ttSuffix(s->st[i]), i - s->rd);
        }
        if (s->rd) fprintf(f, "SP -= %d; ", s->rd);
        for (int sl = 0; sl < TT_MAXL; sl++) {
            if (!(load & (1ULL << sl))) continue;
            char v[16];
            ttLocalVar(v, sizeof(v), c->ltype[sl], sl);
            fprintf(f, "%s = TT_UN_%s(slots[%d]); ", v, ttSuffix(c->ltype[sl]), sl);
        }
        fprintf(f, "\n");
    }
    fprintf(f, "    lk_ = pscalCellLocksNeeded(); rpm_ = 0; tk_ = 0;");
    if (!c->fl) fprintf(f, " idk_ = -1;");
    if (!c->fl && sTTStrFn) fprintf(f, " memset(sk_, 0, sizeof(sk_));");
    if (!c->fl && sTTGKeyN) {
        fprintf(f, " gm_ = gs_ = 0;");
        for (int k = 0; k < sTTGKeyN; k++) fprintf(f, " gv%d_ = 0; gc%d_ = NULL;", k, k);
    }
    // All of them, so none is live outside the regions (through the
    // ordinary C and its indirect jumps): with only the flags reset, clang
    // kept the rest alive everywhere and the hot variables left registers.
    for (int k = 0; k < sTTAKeyN; k++)
        fprintf(f, " am%d_ = as%d_ = apk%d_ = false; aa%d_ = NULL; ar%d_ = NULL; ae%d_ = NULL; alb%d_ = aub%d_ = bl%d_ = bu%d_ = 0;", k, k, k, k, k, k, k, k, k, k);
    // The field cells kept: those of the accesses this entry reaches.
    if (sTTFKeyN > 0 || sTTRKeyN > 0) {
        int n = c->hi - c->lo;
        bool* seen = calloc((size_t)n, 1);
        int* work = malloc(sizeof(int) * (size_t)n);
        bool used[TT_FKEYS] = { false }, rused[TT_RKEYS] = { false };
        int top = 0;
        if (seen && work) { work[top++] = pc; seen[pc - c->lo] = true; }
        while (top > 0) {
            int q = work[--top], len, tgt;
            bool falls;
            TTField fd;
            int eb, es, el, ef;
            bool est;
            uint8_t eT;
            long long cf;
            if (!ttShape(c, q, &len, &tgt, &falls)) continue;
            if (!ttElem(c, q, &eb, &es, &est, &el, &ef, &eT) && !ttConstElem(c, q, &eb, &cf, &el, &eT) && ttField(c, q, &fd) && fd.fj < 0) {
                int k = fd.rk ? ttRKey(c, q, &fd, false) : ttFKey(c, q, &fd, false);
                if (k >= 0) (fd.rk ? rused : used)[k] = true;
            }
            int succ[2] = { falls ? q + len : -1, tgt };
            for (int i = 0; i < 2; i++) {
                int t = succ[i];
                if (t < c->lo || t >= c->hi || !c->cand[t - c->lo] || seen[t - c->lo]) continue;
                seen[t - c->lo] = true;
                work[top++] = t;
            }
        }
        free(seen);
        free(work);
        for (int k = 0; k < sTTFKeyN; k++) if (used[k]) fprintf(f, " fm%d_ = false; fc%d_ = NULL; fx%d_ = 0;", k, k, k);
        for (int k = 0; k < sTTRKeyN; k++) if (rused[k]) fprintf(f, " em%d_ = ew%d_ = false; er%d_ = NULL; ex%d_ = 0;", k, k, k, k);
        for (int k = 0; sTTRecMemo && k < sTTRecN; k++) fprintf(f, " memset(rv%d_, 0, sizeof(rv%d_));", k, k);
    }
    fprintf(f, "\n    goto R%d;\n", pc);
}

static const char* ttCmp(uint8_t op) {
    switch (op) {
        case EQUAL: return "==";
        case NOT_EQUAL: return "!=";
        case GREATER: return ">";
        case GREATER_EQUAL: return ">=";
        case LESS: return "<";
        default: return "<=";
    }
}

// Opens a block in which gv<gk>_ is global g's value and gc<gk>_ its cell.
// With other threads about nothing is kept: a read takes the cell's value
// as it is now, a store is the VM's.
static void ttGlobalLoad(FILE* f, const TTCtx* c, const TTState* s, int pc, int g, int gk, bool read) {
    uint8_t T = c->gtype[g];
    // (With other threads gm_ is never set: one test either way.)
    fprintf(f, "{ if (__builtin_expect(!(gm_ & 0x%llxULL), 0)) { Symbol* s_ = vm->chunk->global_slots[%d].symbol; Value* c_ = s_ ? s_->value : NULL;\n"
               "        if (!c_ || VALUE_TYPE(*c_) != %s%s) ", 1ULL << gk, g, ttVarTypeName(T), read ? "" : " || lk_");
    ttFail(f, c, s, pc);
    fprintf(f, "\n        gc%d_ = c_; gv%d_ = TT_UN_%s(*c_); if (!lk_) gm_ |= 0x%llxULL; }", gk, gk, ttSuffix(T), 1ULL << gk);
}

static void ttEmitOp(FILE* f, TTCtx* c, int pc) {
    BytecodeChunk* ch = c->chunk;
    uint8_t* code = ch->code;
    uint8_t op = code[pc];
    const TTState* s = &c->in[pc - c->lo];
    TTState o;
    ttStep(c, pc, s, &o);
    int len, tgt;
    bool falls;
    ttShape(c, pc, &len, &tgt, &falls);
    int d = s->rd;
    char A[16] = "", B[16] = "", R[16] = "", Lv[16] = "";
    // Whether cell locks are needed: a region's answer is kept from its
    // entry, a frameless routine's from its first use (neither calls
    // anything that could start a thread).
    const char* LK = !c->fl ? "lk_" : getenv("PSCAL_NATIVE_NO_LK_CACHE") ? "pscalCellLocksNeeded()" : "(lkf_ < 0 ? (lkf_ = pscalCellLocksNeeded()) : lkf_)";
    char VA[24] = "", VB[24] = "", WA[40] = "0", WB[40] = "0";  // an integer's value, and whether it is an Int64
    if (d >= 2) { ttStackVar(A, sizeof(A), s->st[d - 2], d - 2); ttValExpr(VA, sizeof(VA), s->st[d - 2], A); ttWideExpr(WA, sizeof(WA), s->st[d - 2], A); }
    if (d >= 1) { ttStackVar(B, sizeof(B), s->st[d - 1], d - 1); ttValExpr(VB, sizeof(VB), s->st[d - 1], B); ttWideExpr(WB, sizeof(WB), s->st[d - 1], B); }
    fprintf(f, "%c%d: /* %s */\n    ", c->fl ? 'F' : 'R', pc, kOpcodeNames[op]);
    {
        int eb, es, el, ef;
        bool est;
        uint8_t T;
        long long cf;
        if (ttConstElem(c, pc, &eb, &cf, &el, &T)) {
            // An array constant's element: the constant as the VM holds it,
            // checked as an element read's array is.
            ttStackVar(R, sizeof(R), T, cf >= 0 ? d : d - 1);
            int ck = c->fl && !sNativeArrRefs ? -1 : ttAKey(6, eb, -1, false);
            if (ck >= 0) {
                fprintf(f, "{ if (!am%d_) { Value* c_ = &K[%d]; ArrayObj* a_ = NULL;\n"
                           "        if (VALUE_TYPE(*c_) != TYPE_ARRAY || !(a_ = PSCAL_VALUE_PTR(*c_, ArrayObj)) || a_->dimensions != 1 || !a_->lower_bounds ||\n"
                           "            !a_->upper_bounds || a_->is_packed || !a_->elements) ", ck, eb);
                ttFail(f, c, s, pc);
                fprintf(f, "\n        ae%d_ = a_->elements; alb%d_ = a_->lower_bounds[0]; aub%d_ = a_->upper_bounds[0]; am%d_ = true; }\n", ck, ck, ck, ck);
                if (cf >= 0) fprintf(f, "      long long i_ = %lldLL + alb%d_;\n", cf, ck);
                else fprintf(f, "      long long i_ = (long long)%s;\n", B);
                fprintf(f, "      if (i_ < alb%d_ || i_ > aub%d_) ", ck, ck);
                ttFail(f, c, s, pc);
                fprintf(f, "\n      Value* e_ = &ae%d_[i_ - alb%d_];\n      if (VALUE_TYPE(*e_) != %s) ", ck, ck, ttVarTypeName(T));
                ttFail(f, c, s, pc);
                fprintf(f, "\n      %s = TT_UN_%s(*e_); }\n    ", R, ttSuffix(T));
                ttGoto(f, c, &o, pc, pc + len);
                fprintf(f, "\n");
                return;
            }
            fprintf(f, "{ Value* c_ = &K[%d]; ArrayObj* a_ = NULL; long long i_ = ", eb);
            if (cf >= 0) fprintf(f, "%lldLL;\n", cf);
            else fprintf(f, "(long long)%s;\n", B);
            fprintf(f, "      if (VALUE_TYPE(*c_) != TYPE_ARRAY || !(a_ = PSCAL_VALUE_PTR(*c_, ArrayObj)) || a_->dimensions != 1 || !a_->lower_bounds ||\n"
                       "          !a_->upper_bounds || a_->is_packed || !a_->elements || %s) ",
                    cf >= 0 ? "i_ > (long long)a_->upper_bounds[0] - a_->lower_bounds[0]" : "i_ < a_->lower_bounds[0] || i_ > a_->upper_bounds[0]");
            ttFail(f, c, s, pc);
            fprintf(f, "\n      Value* e_ = &a_->elements[i_%s];\n      if (VALUE_TYPE(*e_) != %s) ", cf >= 0 ? "" : " - a_->lower_bounds[0]", ttVarTypeName(T));
            ttFail(f, c, s, pc);
            fprintf(f, "\n      %s = TT_UN_%s(*e_); }\n    ", R, ttSuffix(T));
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (ttLowHigh(c, pc)) {
            int sl = code[pc + 1];
            ttStackVar(R, sizeof(R), TT_I32, d);
            int lh = ttLowHigh(c, pc);
            if (lh > 3) fprintf(f, "{ Value* c_ = (Value*)lf%d.p; ", sl);
            else if (c->fl) fprintf(f, "{ Value* c_ = (Value*)la%d; ", sl);
            else fprintf(f, "{ Value* c_ = &slots[%d]; ", sl);
            fprintf(f, "ArrayObj* a_ = NULL;\n      if (!c_ || VALUE_TYPE(*c_) != TYPE_ARRAY || %s || !(a_ = PSCAL_VALUE_PTR(*c_, ArrayObj)) || a_->dimensions < 1 ||\n"
                       "          !a_->lower_bounds || !a_->upper_bounds) ", LK);
            ttFail(f, c, s, pc);
            int lk = lh > 3 ? lh - 3 : lh;
            if (lk == 3) fprintf(f, "\n      %s = (int64_t)a_->upper_bounds[0] - (int64_t)a_->lower_bounds[0] + 1; if (%s < 0) %s = 0; }\n    ", R, R, R);
            else fprintf(f, "\n      %s = (int64_t)a_->%s_bounds[0]; }\n    ", R, lk == 1 ? "lower" : "upper");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        { int ic_ = ttInConst(c, pc);
          if (ic_ >= 0) {
            char X[16];
            ttStackVar(X, sizeof(X), s->st[d - 1], d - 1);
            ttStackVar(R, sizeof(R), TT_BOOL, d - 1);
            fprintf(f, "%s = pscalSetHasOrdinal(PSCAL_VALUE_PTR(K[%d], SetObj), (long long)%s);\n    ", R, ic_, X);
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
          }
          int si_ = ttSetIncl(c, pc);
          if (si_ == 1) {
            fprintf(f, "tq%d = &slots[%d]; if (VALUE_TYPE(*tq%d) != TYPE_SET || %s) ", d, code[pc + 1], d, LK);
            ttFail(f, c, s, pc);
            fprintf(f, "\n    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
          }
          if (si_ == 2) {
            char X[16];
            ttStackVar(X, sizeof(X), s->st[d - 1], d - 1);
            if (getenv("PSCAL_NATIVE_NO_SET_APPEND")) fprintf(f, "if (%s || !pscalNativeSetHasCell(tq%d, (long long)%s)) ", LK, d - 2, X);
            else fprintf(f, "if (%s || !pscalNativeSetInclude((Value*)tq%d, (long long)%s)) ", LK, d - 2, X);
            ttFail(f, c, s, pc);
            fprintf(f, "\n    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
          }
          int ka_, ia_, kb_, ib_; uint8_t op_;
          if (ttInExpr(c, pc, &ka_, &ia_, &kb_, &ib_, &op_)) {
            char X[16];
            ttStackVar(X, sizeof(X), s->st[d - 1], d - 1);
            ttStackVar(R, sizeof(R), TT_BOOL, d - 1);
            fprintf(f, "{ ");
            ttSetCellExpr(f, "sa_", ka_, ia_);
            ttSetCellExpr(f, "sb_", kb_, ib_);
            fprintf(f, "\n      if (!sa_ || !sb_ || VALUE_TYPE(*sa_) != TYPE_SET || VALUE_TYPE(*sb_) != TYPE_SET || %s) ", LK);
            ttFail(f, c, s, pc);
            fprintf(f, "\n      bool a_ = pscalSetHasOrdinal(PSCAL_VALUE_PTR(*sa_, SetObj), (long long)%s), b_ = pscalSetHasOrdinal(PSCAL_VALUE_PTR(*sb_, SetObj), (long long)%s);\n"
                       "      %s = %s; }\n    ", X, X, R, op_ == ADD ? "a_ || b_" : op_ == SUBTRACT ? "a_ && !b_" : "a_ && b_");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
          }
          int iv_ = ttInVar(c, pc);
          if (iv_) {
            char X[16];
            ttStackVar(X, sizeof(X), s->st[d - 1], d - 1);
            ttStackVar(R, sizeof(R), TT_BOOL, d - 1);
            if (iv_ == 1) fprintf(f, "{ Symbol* s_ = vm->chunk->global_slots[%d].symbol; const Value* sc_ = s_ ? s_->value : NULL;\n"
                                     "      if (!sc_ || VALUE_TYPE(*sc_) != TYPE_SET || %s) ", (code[pc + 1] << 8) | code[pc + 2], LK);
            else fprintf(f, "{ const Value* sc_ = &slots[%d];\n      if (VALUE_TYPE(*sc_) != TYPE_SET || %s) ", code[pc + 1], LK);
            ttFail(f, c, s, pc);
            fprintf(f, "\n      %s = pscalSetHasOrdinal(PSCAL_VALUE_PTR(*sc_, SetObj), (long long)%s); }\n    ", R, X);
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
          }
        }
        { long long am_; int call_, bl_, kind_ = ttLIncDec(c, pc, &call_, &am_, &bl_);
          if (kind_) {
            // The local plus or minus the amount where the VM's own Inc would
            // run it (vmIncDecValueInline): a QWord wraps, as SET_INT_VALUE
            // leaves it; an Integer or Int64 outside its type is the VM's.
            int sl = code[pc + 1];
            uint8_t T = c->ltype[sl];
            char Lv[16], A[40];
            ttLocalVar(Lv, sizeof(Lv), T, sl);
            if (bl_ >= 0) { char Bv[16]; ttLocalVar(Bv, sizeof(Bv), TT_I32, bl_); snprintf(A, sizeof(A), "(int64_t)%s", Bv); }
            else snprintf(A, sizeof(A), "(int64_t)%lldLL", am_);
            fprintf(f, "{ if (idk_ < 0) idk_ = pscalNativeIncDecOk(vm, %d);\n      if (!idk_ || VALUE_TYPE(slots[%d]) != %s) ", call_, sl, ttVarTypeName(T));
            ttFail(f, c, s, pc);
            if (!(s->known & (1ULL << sl))) fprintf(f, "\n      %s = TT_UN_%s(slots[%d]);", Lv, ttSuffix(T), sl);
            if (T == TT_U64)
                fprintf(f, "\n      %s = (int64_t)((uint64_t)%s %c (uint64_t)%s);", Lv, Lv, kind_ > 0 ? '+' : '-', A);
            else {
                fprintf(f, "\n      int64_t r_; if (__builtin_%s_overflow(%s, %s, &r_)%s) ", kind_ > 0 ? "add" : "sub", Lv, A,
                        T == TT_I32 ? " || r_ < INT32_MIN || r_ > INT32_MAX" : "");
                ttFail(f, c, s, pc);
                fprintf(f, "\n      %s = r_;", Lv);
            }
            fprintf(f, " slots[%d].bits = TT_TG_%s(%s); }\n    ", sl, ttSuffix(T), Lv);
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
          }
        }
        { long long am_; int call_, kind_ = ttGIncDec(c, pc, &call_, &am_);
          if (kind_) {
            // The global's value plus or minus the amount, where the VM's own
            // Inc would run and the result is in the variable's type.
            int g = (code[pc + 1] << 8) | code[pc + 2], gk = ttGKey(g, false);
            uint8_t GT = c->gtype[g];
            fprintf(f, "{ if (idk_ < 0) idk_ = pscalNativeIncDecOk(vm, %d);\n      if (!idk_) ", call_);
            ttFail(f, c, s, pc);
            fprintf(f, "\n      ");
            if (gk >= 0) ttGlobalLoad(f, c, s, pc, g, gk, false);
            else {
                fprintf(f, "{ int64_t gv_; Value* gc_; { Symbol* s_ = vm->chunk->global_slots[%d].symbol; gc_ = s_ ? s_->value : NULL;\n"
                           "        if (!gc_ || VALUE_TYPE(*gc_) != %s || lk_) ", g, ttVarTypeName(GT));
                ttFail(f, c, s, pc);
                fprintf(f, "\n        gv_ = TT_UN_%s(*gc_); }", ttSuffix(GT));
            }
            char gv[16], gc[16];
            if (gk >= 0) { snprintf(gv, sizeof(gv), "gv%d_", gk); snprintf(gc, sizeof(gc), "gc%d_", gk); }
            else { snprintf(gv, sizeof(gv), "gv_"); snprintf(gc, sizeof(gc), "gc_"); }
            fprintf(f, "\n      int64_t r_; if (__builtin_%s_overflow(%s, (int64_t)%lldLL, &r_)%s) ", kind_ > 0 ? "add" : "sub", gv, am_,
                    GT == TT_I32 ? " || r_ < INT32_MIN || r_ > INT32_MAX" : "");
            ttFail(f, c, s, pc);
            fprintf(f, "\n      %s = r_; %s->bits = TT_TG_%s(r_); } }\n    ", gv, gc, ttSuffix(GT));
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
          }
        }
        if (flElemIncDec(c, pc) || (op == CALL_BUILTIN_PROC && flIncDecCall(c, pc))) {
            // Inc/Dec where the VM's own would run it and the result is in
            // the target's type; anything else is the VM's.
            bool el_ = op != CALL_BUILTIN_PROC;
            int call = pc;
            long long flat = -1;
            if (el_) flElemIncDecAt(c, pc, &flat, &call);
            int kind = flIncDecCall(c, call), na = code[call + 5];
            uint8_t TT = el_ ? (uint8_t)(c->ltype[code[pc + 1]] - TT_SAR) : ttRefOf(s->st[d - na]);
            fprintf(f, "{ if (idk_ < 0) idk_ = pscalNativeIncDecOk(vm, %d);\n      ", call);
            if (el_ && flat >= 0) fprintf(f, "uint64_t x_ = %lldull; if (!idk_ || x_ >= %dull) ", flat, c->lan[code[pc + 1]]);
            else if (el_) fprintf(f, "uint64_t x_ = (uint64_t)(%s - %dLL); if (!idk_ || x_ >= %dull) ", B, c->lalb[code[pc + 1]], c->lan[code[pc + 1]]);
            else fprintf(f, "Value* p_ = (Value*)tf%d.p; if (!idk_) ", d - na);
            ttFail(f, c, s, pc);
            // Through a reference that may be to one of this routine's own
            // scalar locals (Inc(n, k) with n a local: its slot's address):
            // those are in their slots for it and read back after, as for a
            // call.
            uint64_t iam = el_ || !c->fl ? 0 : (c->addr & s->known);
            for (int sl = 0; sl < TT_MAXL; sl++) {
                if (!(iam & (1ULL << sl))) continue;
                char lv[16], bx[96];
                ttLocalVar(lv, sizeof(lv), c->ltype[sl], sl);
                ttBoxExpr(bx, sizeof(bx), c->ltype[sl], lv);
                fprintf(f, " base[%d] = %s;", sl, bx);
            }
            char cur[48], amt[24];
            if (el_) snprintf(cur, sizeof(cur), "(int64_t)lc%d[x_]", code[pc + 1]);
            else snprintf(cur, sizeof(cur), "TT_UN_%s(*p_)", ttSuffix(TT));
            if (el_ && sTTIncAmt == 1) snprintf(amt, sizeof(amt), "%lldLL", sTTIncVal);
            else if (el_ && sTTIncAmt == 2) snprintf(amt, sizeof(amt), "li%d", (int)sTTIncVal);
            else snprintf(amt, sizeof(amt), "%s", !el_ && na == 2 ? B : "(int64_t)1");
            fprintf(f, "\n      int64_t r_; if (__builtin_%s_overflow(%s, (int64_t)%s, &r_)%s) ", kind > 0 ? "add" : "sub", cur, amt,
                    TT == TT_I32 ? " || r_ < INT32_MIN || r_ > INT32_MAX" : "");
            ttFail(f, c, s, pc);
            if (el_) fprintf(f, "\n      lc%d[x_] = r_; }\n    ", code[pc + 1]);
            else {
                fprintf(f, "\n      p_->bits = TT_TG_%s(r_);", ttSuffix(TT));
                for (int sl = 0; sl < TT_MAXL; sl++) {
                    if (!(iam & (1ULL << sl))) continue;
                    char lv[16];
                    ttLocalVar(lv, sizeof(lv), c->ltype[sl], sl);
                    fprintf(f, " %s = TT_UN_%s(base[%d]);", lv, ttSuffix(c->ltype[sl]), sl);
                }
                fprintf(f, " }\n    ");
            }
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (op == INIT_LOCAL_ARRAY) {
            fprintf(f, "memset(lc%d, 0, sizeof(lc%d));\n    ", code[pc + 1], code[pc + 1]);
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (ttElem(c, pc, &eb, &es, &est, &el, &ef, &T) && c->fl && eb == 0 && ef < 0 && es < TT_MAXL && c->lan[es]) {
            // A local array that is a C array: the index in range (as the
            // VM's access, a store not with an address one past pending).
            long long cf = sTTElemFlat;
            const char* SV = cf >= 0 ? B : A;
            char OFF[64];
            if (cf >= 0) snprintf(OFF, sizeof(OFF), "%lldLL", cf);
            else snprintf(OFF, sizeof(OFF), "(uint64_t)(%s - %dLL)", B, c->lalb[es]);
            fprintf(f, "if (%s >= %dull%s", OFF, c->lan[es], est ? " || vm->pascal_addr_one_past" : "");
            if (est && T == TT_U8) fprintf(f, " || (uint64_t)%s > 255u", SV);
            fprintf(f, ") ");
            ttFail(f, c, s, pc);
            if (est) fprintf(f, "\n    lc%d[%s] = %s;\n    ", es, OFF, SV);
            else { ttStackVar(R, sizeof(R), T, cf >= 0 ? d : d - 1); fprintf(f, "\n    %s = lc%d[%s];\n    ", R, es, OFF); }
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (ttElem(c, pc, &eb, &es, &est, &el, &ef, &T)) {
            // The VM's fused element access (vmFusedElementImpl) for one
            // thread, an array of one dimension of Values in the cell, the
            // index in range, the element of the region's type; a store also
            // needs the array unshared (no copy on write to make) and the
            // plain same-type store (pscalNativeElemStoreOk, kept per site).
            // An array field (ef): the record as a field access finds it
            // (one block, no overlay, the field's index kept per site), a
            // store with the record unshared; then the field's value is the
            // cell.
            const char* I = B;
            long long cf = sTTElemFlat;          // a constant index: none on the stack
            int nd = sTTElemDims;                // two: A is the first index, B the second
            char SV3[16] = "";
            if (nd == 2 && est) ttStackVar(SV3, sizeof(SV3), s->st[d - 3], d - 3);
            const char* SV = nd == 2 ? SV3 : cf >= 0 ? B : A;    // a store's value
            int ri = nd == 2 ? d - 2 : cf >= 0 ? d : d - 1;      // a read's result
            int ak = c->fl && !sNativeArrRefs ? -1 : ttAKey(eb + (nd == 2 ? 8 : 0), es, ef, false);
            bool rchk = est && ak < 0;   // uncached: a store's checks with the others
            // 1. The cell holding the array (c_), and its record (ro_).
            if (ak >= 0) fprintf(f, "{ if (!am%d_) {\n      ", ak);
            fprintf(f, "{ RecordObj* ro_ = NULL; Value* c_ = NULL; (void)ro_;\n      ");
            if (ef >= 0) {
                if (eb == 0) fprintf(f, "Value* r_ = &slots[%d];", es);
                else if (eb == 1) fprintf(f, "if (!(rpm_ & 0x%llxULL)) { rp_[%d] = pscalNativeRecordFromPtr(&slots[%d]); rpm_ |= 0x%llxULL; } Value* r_ = rp_[%d];",
                                          1ULL << es, es, es, 1ULL << es, es);
                else fprintf(f, "Symbol* s_ = vm->chunk->global_slots[%d].symbol; Value* r_ = s_ ? s_->value : NULL;", es);
                fprintf(f, "\n      if (!r_ || %s || VALUE_TYPE(*r_) != TYPE_RECORD || !(ro_ = PSCAL_VALUE_PTR(*r_, RecordObj)) || ro_->fields != ro_->field_block || ro_->has_overlay%s) ",
                        LK, rchk ? " || atomic_load_explicit(&ro_->header.refcount, memory_order_relaxed) > 1u" : "");
                ttFail(f, c, s, pc);
                fprintf(f, "\n      static const char* fn_ = NULL; static uint32_t fi_ = 0;\n"
                           "      if (!fn_ || fi_ >= ro_->field_count || ro_->field_block[fi_].name != fn_) { int k_ = pscalNativeFieldIndex(vm, r_, %d); if (k_ < 0) ", ef);
                ttFail(f, c, s, pc);
                fprintf(f, " fi_ = (uint32_t)k_; fn_ = ro_->field_block[k_].name; }\n"
                           "      { FieldValue* f_ = &ro_->field_block[fi_]; if (f_->variant_shared || f_->overlay_index) ");
                ttFail(f, c, s, pc);
                fprintf(f, " c_ = f_->storage ? f_->storage : &f_->value; }\n      ");
            }
            else if (eb == 0 && c->fl) fprintf(f, "c_ = (Value*)la%d;", es);
            else if (eb == 0) fprintf(f, "c_ = &slots[%d];", es);
            else if (eb == 1 && c->fl) fprintf(f, "c_ = (Value*)lf%d.p;", es);
            else if (eb == 1) fprintf(f, "c_ = pscalNativeArrayCellFromPtr(&slots[%d]);", es);
            else fprintf(f, "{ Symbol* s_ = vm->chunk->global_slots[%d].symbol; c_ = s_ ? s_->value : NULL; }", es);
            // 2. The array there.
            fprintf(f, " ArrayObj* a_ = NULL;\n"
                       "      if (!c_ || VALUE_TYPE(*c_) != TYPE_ARRAY || %s || !(a_ = PSCAL_VALUE_PTR(*c_, ArrayObj)) || a_->dimensions != %d ||\n"
                       "          !a_->lower_bounds || !a_->upper_bounds || %s!a_->elements%s) ",
                    LK, nd, T == TT_U8 ? "" : "a_->is_packed || ",
                    rchk ? " || atomic_load_explicit(&a_->header.refcount, memory_order_relaxed) > 1u" : "");
            ttFail(f, c, s, pc);
            char EL[40], LB[40], UB[40], PK[40], LB2[40] = "", UB2[40] = "";
            if (ak >= 0) {
                fprintf(f, "\n      aa%d_ = a_; ar%d_ = ro_; ae%d_ = a_->elements; alb%d_ = a_->lower_bounds[0]; aub%d_ = a_->upper_bounds[0]; apk%d_ = a_->is_packed;\n",
                        ak, ak, ak, ak, ak, ak);
                if (nd == 2) fprintf(f, "      bl%d_ = a_->lower_bounds[1]; bu%d_ = a_->upper_bounds[1];\n", ak, ak);
                fprintf(f, "      am%d_ = true; } }\n", ak);
                snprintf(LB2, sizeof(LB2), "bl%d_", ak);
                snprintf(UB2, sizeof(UB2), "bu%d_", ak);
                snprintf(EL, sizeof(EL), "ae%d_", ak);
                snprintf(LB, sizeof(LB), "alb%d_", ak);
                snprintf(UB, sizeof(UB), "aub%d_", ak);
                snprintf(PK, sizeof(PK), "apk%d_", ak);
                if (est) {
                    // 3. A store's: the array and its record unshared, the plain same-type store.
                    fprintf(f, "      if (!as%d_) { if (atomic_load_explicit(&aa%d_->header.refcount, memory_order_relaxed) > 1u ||\n"
                               "          (ar%d_ && atomic_load_explicit(&ar%d_->header.refcount, memory_order_relaxed) > 1u) ||\n"
                               "          !pscalNativeElemStoreOk(aa%d_->element_type_def, %s)) ", ak, ak, ak, ak, ak, ttVarTypeName(T));
                    ttFail(f, c, s, pc);
                    fprintf(f, " as%d_ = true; }\n", ak);
                }
            } else {
                fprintf(f, "\n");
                snprintf(EL, sizeof(EL), "a_->elements");
                snprintf(LB, sizeof(LB), "a_->lower_bounds[0]");
                snprintf(UB, sizeof(UB), "a_->upper_bounds[0]");
                snprintf(LB2, sizeof(LB2), "(long long)a_->lower_bounds[1]");
                snprintf(UB2, sizeof(UB2), "(long long)a_->upper_bounds[1]");
                snprintf(PK, sizeof(PK), "a_->is_packed");
                if (est) {
                    // The site's last type and whether it takes this store (bit 0), one word
                    // so a thread never pairs a type with another's answer; an odd type (a
                    // sentinel) is never kept.
                    fprintf(f, "      static uintptr_t ec_ = 2; uintptr_t ev_ = __atomic_load_n(&ec_, __ATOMIC_RELAXED); bool ek_;\n"
               "      if ((ev_ & ~(uintptr_t)1) == (uintptr_t)a_->element_type_def) ek_ = ev_ & 1u;\n"
               "      else { ek_ = pscalNativeElemStoreOk(a_->element_type_def, %s); if (!((uintptr_t)a_->element_type_def & 1u)) __atomic_store_n(&ec_, (uintptr_t)a_->element_type_def | (ek_ ? 1u : 0u), __ATOMIC_RELAXED); }\n"
                               "      if (!ek_) ", ttVarTypeName(T));
                    ttFail(f, c, s, pc);
                    fprintf(f, "\n");
                }
            }
            // 4. The element.
            char OFF[256];
            if (nd == 2) {
                // Row by row, as computeFlatOffset places it; each index in its own bounds.
                snprintf(OFF, sizeof(OFF), "((long long)%s - %s) * (%s - %s + 1) + ((long long)%s - %s)", A, LB, UB2, LB2, B, LB2);
                fprintf(f, "      if (%s < %s || %s > %s || %s < %s || %s > %s%s) ", A, LB, A, UB, B, LB2, B, UB2, est ? " || vm->pascal_addr_one_past" : "");
            } else if (cf >= 0) {
                snprintf(OFF, sizeof(OFF), "%lldLL", cf);
                fprintf(f, "      if (%lldLL > %s - %s%s) ", cf, UB, LB, est ? " || vm->pascal_addr_one_past" : "");
            } else {
                snprintf(OFF, sizeof(OFF), "%s - %s", I, LB);
                fprintf(f, "      if (%s < %s || %s > %s%s) ", I, LB, I, UB, est ? " || vm->pascal_addr_one_past" : "");
            }
            ttFail(f, c, s, pc);
            if (T == TT_U8 && est) {
                // A Byte array is packed (its bytes in raw, the union's other
                // member) or holds Values: an integer in 0..255 is that byte
                // in either (outside it the VM's store decides).
                fprintf(f, "\n      if ((uint64_t)%s > 255u) ", SV);
                ttFail(f, c, s, pc);
                fprintf(f, "\n      if (%s) ((uint8_t*)%s)[%s] = (uint8_t)%s;\n"
                           "      else { Value* e_ = &%s[%s]; if (VALUE_TYPE(*e_) != TYPE_BYTE) ", PK, EL, OFF, SV, EL, OFF);
                ttFail(f, c, s, pc);
                fprintf(f, " __atomic_store_n(&e_->bits, TT_TG_U8(%s), __ATOMIC_RELAXED); } }\n", SV);
            } else if (T == TT_U8) {
                // A read takes either.
                ttStackVar(R, sizeof(R), T, ri);
                fprintf(f, "\n      if (%s) %s = ((const uint8_t*)%s)[%s];\n"
                           "      else { Value* e_ = &%s[%s]; if (VALUE_TYPE(*e_) != TYPE_BYTE) ", PK, R, EL, OFF, EL, OFF);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = TT_UN_U8(*e_); } }\n", R);
            } else {
                fprintf(f, "\n      Value* e_ = &%s[%s];\n      if (VALUE_TYPE(*e_) != %s) ", EL, OFF, ttVarTypeName(T));
                ttFail(f, c, s, pc);
                if (!est) {
                    ttStackVar(R, sizeof(R), T, ri);
                    fprintf(f, "\n      %s = TT_UN_%s(*e_); }\n", R, ttSuffix(T));
                } else {
                    fprintf(f, "\n      __atomic_store_n(&e_->bits, TT_TG_%s(%s), __ATOMIC_RELAXED); }\n", ttSuffix(T), SV);
                }
            }
            fprintf(f, "    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        int rl, as, rk = ttRefOp(c, pc, &rl);
        if (rk) {
            // Through a var parameter: the scalar's cell, or the record's struct.
            int sl = code[pc + 1];
            uint8_t RT = ttRefOf(c->ltype[sl]);
            if (rk == 1) {
                ttStackVar(R, sizeof(R), RT, d);
                if (ttIsRec(RT)) fprintf(f, "%s = *(RT%d*)lf%d.p;\n", R, RT - TT_REC, sl);
                else fprintf(f, "%s = TT_UN_%s(*(Value*)lf%d.p);\n", R, ttSuffix(RT), sl);
            } else if (ttIsRec(RT)) {
                fprintf(f, "*(RT%d*)lf%d.p = %s;\n", RT - TT_REC, sl, B);
            } else {
                fprintf(f, "((Value*)lf%d.p)->bits = TT_TG_%s(%s%s);\n", sl, ttSuffix(RT), RT == TT_DBL && s->st[d - 1] == TT_I32 ? "(double)" : "", B);
            }
            fprintf(f, "    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (ttArrElem(c, pc, &as)) {
            // An array parameter's element: the array as the VM's element read
            // needs it, the index in range, the element a record of the type.
            int kt = c->ltype[as] - TT_ARR;
            ttStackVar(R, sizeof(R), (uint8_t)(TT_REC + kt), d - 1);
            fprintf(f, "{ const Value* c_ = la%d; ArrayObj* a_ = NULL; long long i_ = (long long)%s;\n"
                       "      if (VALUE_TYPE(*c_) != TYPE_ARRAY || !(a_ = PSCAL_VALUE_PTR(*c_, ArrayObj)) || a_->dimensions != 1 || !a_->lower_bounds ||\n"
                       "          !a_->upper_bounds || a_->is_packed || !a_->elements || i_ < a_->lower_bounds[0] || i_ > a_->upper_bounds[0] ||\n"
                       "          !rt%d_get(&a_->elements[i_ - a_->lower_bounds[0]], &%s)) ", as, B, kt, R);
            ttFail(f, c, s, pc);
            fprintf(f, " }\n    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        { uint8_t gk_; if (ttGRecArg(c, pc, &gk_)) {
            // A record global's cell for a parameter by value; the call reads it.
            fprintf(f, "{ Symbol* s_ = vm->chunk->global_slots[%d].symbol; tq%d = s_ ? s_->value : NULL; }\n"
                       "    if (!tq%d || VALUE_TYPE(*tq%d) != TYPE_RECORD || %s) ", (code[pc + 1] << 8) | code[pc + 2], d, d, d, LK);
            ttFail(f, c, s, pc);
            fprintf(f, "\n    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        } }
        if (ttGAddrArg(c, pc)) {
            // A global's cell for a var parameter; the call checks what it holds.
            fprintf(f, "tg%d = pscalNativeGlobalCell(vm, %d); if (!tg%d || %s) ", d, (code[pc + 1] << 8) | code[pc + 2], d, LK);
            ttFail(f, c, s, pc);
            fprintf(f, "\n    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (ttAddrArg(c, pc)) {
            // A local's address for a var parameter: a record's struct; a
            // scalar's slot, which holds the value across each call (FL calls
            // write it before and read it back after).
            int sl = code[pc + 1];
            uint8_t T = c->ltype[sl];
            if (ttIsRec(T)) fprintf(f, "tf%d.p = &lr%d; tf%d.c = &base[%d];\n", d, sl, d, sl);
            else fprintf(f, "tf%d.p = &base[%d]; tf%d.c = &base[%d];\n", d, sl, d, sl);
            fprintf(f, "    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        TTField fd;
        if (ttField(c, pc, &fd) && fd.fj >= 0) {
            // A flat record local's field: its C struct's member.
            char Lr[40];
            if (fd.base == 1) snprintf(Lr, sizeof(Lr), "(*(RT%d*)lf%d.p)", ttRefOf(c->ltype[fd.slot]) - TT_REC, fd.slot);
            else
            ttLocalVar(Lr, sizeof(Lr), c->ltype[fd.slot], fd.slot);
            if (fd.store) fprintf(f, "%s.f%d = %s%s;\n", Lr, fd.fj, fd.t == TT_DBL && s->st[d - 1] == TT_I32 ? "(double)" : "", B);
            else {
                ttStackVar(R, sizeof(R), fd.t, d);
                fprintf(f, "%s = %s.f%d;\n", R, Lr, fd.fj);
            }
            fprintf(f, "    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (ttField(c, pc, &fd) && fd.rk) {
            // A field of an element of an array of flat records: the element
            // reached and checked as the fused access checks it, and against
            // its record type, once per index; then the field at its offset.
            uint8_t T = fd.t;
            const char* I = B;
            const char* V = fd.store ? A : "";
            int rk = ttRKey(c, pc, &fd, false), kt = fd.rk - TT_REC;
            fprintf(f, "{ RecordObj* e_; bool w_;\n      ");
            if (rk >= 0) fprintf(f, "if (em%d_ && ex%d_ == %s) { e_ = er%d_; w_ = ew%d_; }\n      else ", rk, rk, I, rk, rk);
            fprintf(f, "{ ");
            if (fd.base == 0 && c->fl) fprintf(f, "Value* c_ = (Value*)la%d;", fd.slot);
            else if (fd.base == 1 && c->fl) fprintf(f, "Value* c_ = (Value*)lf%d.p;", fd.slot);
            else if (fd.base == 0) fprintf(f, "Value* c_ = &slots[%d];", fd.slot);
            else if (fd.base == 1) fprintf(f, "Value* c_ = pscalNativeArrayCellFromPtr(&slots[%d]);", fd.slot);
            else fprintf(f, "Symbol* s_ = vm->chunk->global_slots[%d].symbol; Value* c_ = s_ ? s_->value : NULL;", fd.slot);
            fprintf(f, " ArrayObj* a_ = NULL;\n        if (!c_ || %s || VALUE_TYPE(*c_) != TYPE_ARRAY || !(a_ = PSCAL_VALUE_PTR(*c_, ArrayObj)) || a_->dimensions != 1 || !a_->lower_bounds ||\n"
                       "            !a_->upper_bounds || a_->is_packed || !a_->elements || %s < a_->lower_bounds[0] || %s > a_->upper_bounds[0] ||\n"
                       "            !", LK, I, I);
            if (sTTRecMemo) fprintf(f, "rt%d_chkm(&a_->elements[%s - a_->lower_bounds[0]], rv%d_, &rvi%d_)) ", kt, I, kt, kt);
            else fprintf(f, "rt%d_chk(&a_->elements[%s - a_->lower_bounds[0]])) ", kt, I);
            ttFail(f, c, s, pc);
            fprintf(f, "\n        e_ = PSCAL_VALUE_PTR(a_->elements[%s - a_->lower_bounds[0]], RecordObj);\n"
                       "        w_ = atomic_load_explicit(&a_->header.refcount, memory_order_relaxed) <= 1u && atomic_load_explicit(&e_->header.refcount, memory_order_relaxed) <= 1u;\n", I);
            if (rk >= 0) fprintf(f, "        er%d_ = e_; ew%d_ = w_; ex%d_ = %s; em%d_ = true;", rk, rk, rk, I, rk);
            fprintf(f, " }\n      FieldValue* f_ = &e_->field_block[%d];\n", fd.rj);
            if (!fd.store) {
                ttStackVar(R, sizeof(R), T, d - 1);
                fprintf(f, "      (void)w_; %s = TT_UN_%s(f_->value); }\n", R, ttSuffix(T));
            } else {
                fprintf(f, "      static uintptr_t ec_ = 2; uintptr_t ev_ = __atomic_load_n(&ec_, __ATOMIC_RELAXED); bool ek_;\n"
               "      if ((ev_ & ~(uintptr_t)1) == (uintptr_t)f_->type_def) ek_ = ev_ & 1u;\n"
               "      else { ek_ = pscalNativeElemStoreOk(f_->type_def, %s); if (!((uintptr_t)f_->type_def & 1u)) __atomic_store_n(&ec_, (uintptr_t)f_->type_def | (ek_ ? 1u : 0u), __ATOMIC_RELAXED); }\n"
                           "      if (!w_ || !ek_ || vm->pascal_addr_one_past) ", ttVarTypeName(T));
                ttFail(f, c, s, pc);
                fprintf(f, "\n      __atomic_store_n(&f_->value.bits, TT_TG_%s(%s), __ATOMIC_RELAXED); }\n", ttSuffix(T), V);
            }
            fprintf(f, "    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
        if (ttField(c, pc, &fd)) {
            // The VM's fused field access (vmFusedFieldImpl; through a pointer
            // local, vmFuseLocalPointerField's): one thread, the record in its
            // one block with no variant overlay, the field found as
            // vmFindRecordField finds it (its index kept per site), its value
            // of the region's type; a store also needs the array and the
            // record unshared and the plain same-type store.
            uint8_t T = fd.t;
            const char* I = B;                                   // an element's index
            const char* V = fd.store ? (fd.elem ? A : B) : "";   // a store's value
            int fk = c->fl ? -1 : ttFKey(c, pc, &fd, false);     // the cell kept for the region's run
            fprintf(f, "{ Value* v_;\n      ");
            if (fk >= 0) {
                fprintf(f, "if (fm%d_", fk);
                if (fd.elem) fprintf(f, " && fx%d_ == %s", fk, I);
                fprintf(f, ") v_ = fc%d_;\n      else ", fk);
            }
            fprintf(f, "{ ");
            if (fd.base == 0) fprintf(f, "Value* c_ = &slots[%d];", fd.slot);
            else if (fd.base == 1 && fd.elem) fprintf(f, "Value* c_ = pscalNativeArrayCellFromPtr(&slots[%d]);", fd.slot);
            else if (fd.base == 1 && !c->fl && fd.slot < TT_MAXL)
                fprintf(f, "if (!(rpm_ & 0x%llxULL)) { rp_[%d] = pscalNativeRecordFromPtr(&slots[%d]); rpm_ |= 0x%llxULL; } Value* c_ = rp_[%d];",
                        1ULL << fd.slot, fd.slot, fd.slot, 1ULL << fd.slot, fd.slot);
            else if (fd.base == 1) fprintf(f, "Value* c_ = pscalNativeRecordFromPtr(&slots[%d]);", fd.slot);
            else fprintf(f, "Symbol* s_ = vm->chunk->global_slots[%d].symbol; Value* c_ = s_ ? s_->value : NULL;", fd.slot);
            fprintf(f, " Value* r_ = c_; RecordObj* ro_ = NULL;\n      if (!c_ || %s%s) ", LK, fd.store ? " || vm->pascal_addr_one_past" : "");
            ttFail(f, c, s, pc);
            fprintf(f, "\n");
            if (fd.elem) {
                fprintf(f, "      { ArrayObj* a_ = NULL;\n"
                           "        if (VALUE_TYPE(*c_) != TYPE_ARRAY || !(a_ = PSCAL_VALUE_PTR(*c_, ArrayObj)) || a_->dimensions != 1 || !a_->lower_bounds ||\n"
                           "            !a_->upper_bounds || a_->is_packed || !a_->elements || %s < a_->lower_bounds[0] || %s > a_->upper_bounds[0]%s) ",
                        I, I, fd.store ? " || atomic_load_explicit(&a_->header.refcount, memory_order_relaxed) > 1u" : "");
                ttFail(f, c, s, pc);
                fprintf(f, "\n        r_ = &a_->elements[%s - a_->lower_bounds[0]]; }\n", I);
            }
            fprintf(f, "      if (VALUE_TYPE(*r_) != TYPE_RECORD || !(ro_ = PSCAL_VALUE_PTR(*r_, RecordObj)) || ro_->fields != ro_->field_block || ro_->has_overlay%s) ",
                    fd.store ? " || atomic_load_explicit(&ro_->header.refcount, memory_order_relaxed) > 1u" : "");
            ttFail(f, c, s, pc);
            fprintf(f, "\n      static const char* fn_ = NULL; static uint32_t fi_ = 0;\n"
                       "      if (!fn_ || fi_ >= ro_->field_count || ro_->field_block[fi_].name != fn_) { int k_ = pscalNativeFieldIndex(vm, r_, %d); if (k_ < 0) ", fd.name);
            ttFail(f, c, s, pc);
            fprintf(f, " fi_ = (uint32_t)k_; fn_ = ro_->field_block[k_].name; }\n"
                       "      FieldValue* f_ = &ro_->field_block[fi_]; v_ = f_->storage ? f_->storage : &f_->value;\n");
            if (!fd.store) {
                ttStackVar(R, sizeof(R), T, fd.elem ? d - 1 : d);
                fprintf(f, "      if (f_->variant_shared || f_->overlay_index || VALUE_TYPE(*v_) != %s) ", ttVarTypeName(T));
                ttFail(f, c, s, pc);
                fprintf(f, "\n");
            } else {
                fprintf(f, "      static uintptr_t ec_ = 2; uintptr_t ev_ = __atomic_load_n(&ec_, __ATOMIC_RELAXED); bool ek_;\n"
               "      if ((ev_ & ~(uintptr_t)1) == (uintptr_t)f_->type_def) ek_ = ev_ & 1u;\n"
               "      else { ek_ = pscalNativeElemStoreOk(f_->type_def, %s); if (!((uintptr_t)f_->type_def & 1u)) __atomic_store_n(&ec_, (uintptr_t)f_->type_def | (ek_ ? 1u : 0u), __ATOMIC_RELAXED); }\n"
                           "      if (f_->variant_shared || f_->overlay_index || VALUE_TYPE(*v_) != %s || !ek_) ", ttVarTypeName(T), ttVarTypeName(T));
                ttFail(f, c, s, pc);
                fprintf(f, "\n");
            }
            if (fk >= 0) {
                fprintf(f, "      fc%d_ = v_; fm%d_ = true;", fk, fk);
                if (fd.elem) fprintf(f, " fx%d_ = %s;", fk, I);
            }
            fprintf(f, " }\n");
            if (!fd.store) {
                fprintf(f, "      %s = TT_UN_%s(*v_); }\n", R, ttSuffix(T));
            } else {
                if (fk >= 0) {
                    fprintf(f, "      if (vm->pascal_addr_one_past) ");
                    ttFail(f, c, s, pc);
                    fprintf(f, "\n");
                }
                fprintf(f, "      __atomic_store_n(&v_->bits, TT_TG_%s(%s), __ATOMIC_RELAXED); }\n", ttSuffix(T), V);
            }
            fprintf(f, "    ");
            ttGoto(f, c, &o, pc, pc + len);
            fprintf(f, "\n");
            return;
        }
    }
    if (op == GET_LOCAL_ADDRESS && ttCharStore(c, pc)) {
        // s[i] := c in place: s's bytes made its own, the offset inside its
        // length (measured as S[I] measures it), and the byte written; #0
        // is the VM's (a string cannot hold it). Its length is unchanged,
        // so what the region knows of it stays true.
        int sl = code[pc + 1], il = code[pc + 3];
        uint8_t T = c->ltype[il];
        ttLocalVar(Lv, sizeof(Lv), T, il);
        if (!(s->known & (1ULL << il))) {
            char e[32], nt[96];
            snprintf(e, sizeof(e), "slots[%d]", il);
            ttNotType(nt, sizeof(nt), T, e);
            fprintf(f, "if (%s) ", nt);
            ttFail(f, c, s, pc);
            fprintf(f, "\n    %s = TT_UN_%s(slots[%d]);\n    ", Lv, ttSuffix(T), il);
        }
        fprintf(f, "{ Value* c_ = &slots[%d]; unsigned h_ = (unsigned)(((uintptr_t)c_ / sizeof(Value)) & 7u);\n"
                   "      if (VALUE_TYPE(*c_) != TYPE_STRING || %s) ", sl, LK);
        ttFail(f, c, s, pc);
        fprintf(f, "\n      if (sk_[h_] != c_) { StringObj* so_ = PSCAL_VALUE_PTR(*c_, StringObj); if (!so_ || !so_->buffer) ");
        ttFail(f, c, s, pc);
        fprintf(f, "\n        sp_[h_] = so_->buffer; sn_[h_] = (size_t)-1; sv_[h_] = 0; sk_[h_] = c_; }\n"
                   "      uint64_t o_ = (uint64_t)((int64_t)%s - (vm->zeroBasedIndexing ? 0 : 1));\n"
                   "      if (o_ >= (uint64_t)sv_[h_] && o_ <= 0x7fffffffu && sn_[h_] == (size_t)-1) {\n"
                   "        const char* z_ = memchr(sp_[h_] + sv_[h_], 0, (size_t)o_ + 1 - sv_[h_]);\n"
                   "        if (z_) sn_[h_] = sv_[h_] = (size_t)(z_ - sp_[h_]); else sv_[h_] = (size_t)o_ + 1; }\n"
                   "      if (o_ >= (uint64_t)sv_[h_] || !%s) ", Lv, B);
        ttFail(f, c, s, pc);
        fprintf(f, "\n      char* w_ = pscalNativeStrWritable(vm, c_); if (!w_) { sk_[h_] = NULL; ");
        ttFail(f, c, s, pc);
        fprintf(f, " }\n      sp_[h_] = w_; w_[o_] = (char)%s; }\n    ", B);
        ttGoto(f, c, &o, pc, pc + len);
        fprintf(f, "\n");
        return;
    }
    switch (op) {
        case CONST_0: case CONST_1:
            fprintf(f, "ti%d = %d;", d, op == CONST_1);
            break;
        case CONST_TRUE: case CONST_FALSE:
            fprintf(f, "ti%d = %d;", d, op == CONST_TRUE);
            break;
        case PUSH_IMMEDIATE_INT8: {
            uint8_t raw = code[pc + 1];
            fprintf(f, "ti%d = %lldLL;", d, (raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL));
            break;
        }
        case CONSTANT: case CONSTANT16: {
            int idx = op == CONSTANT ? code[pc + 1] : ((code[pc + 1] << 8) | code[pc + 2]);
            uint8_t t = o.st[d];
            char v[16];
            ttStackVar(v, sizeof(v), t, d);
            if (t == TT_STR) fprintf(f, "%s = &K[%d];", v, idx);
            else fprintf(f, "%s = TT_UN_%s(K[%d]);", v, ttSuffix(t), idx);
            break;
        }
        case GET_LOCAL: {
            int sl = code[pc + 1];
            uint8_t T = c->ltype[sl];
            if (o.st[d] == TT_STR) {
                // A string local read in place: its slot, while it holds a byte string.
                fprintf(f, "ts%d = &slots[%d]; if (VALUE_TYPE(*ts%d) != TYPE_STRING || %s) ", d, sl, d, LK);
                ttFail(f, c, s, pc);
                break;
            }
            ttLocalVar(Lv, sizeof(Lv), T, sl);
            ttStackVar(R, sizeof(R), T, d);
            if (!c->fl && !(s->known & (1ULL << sl))) {
                char e[32], nt[96];
                snprintf(e, sizeof(e), "slots[%d]", sl);
                ttNotType(nt, sizeof(nt), T, e);
                fprintf(f, "if (%s) ", nt);
                ttFail(f, c, s, pc);
                fprintf(f, "\n    %s = TT_UN_%s(slots[%d]); ", Lv, ttSuffix(T), sl);
            }
            fprintf(f, "%s = %s;", R, Lv);
            break;
        }
        case SET_LOCAL:
        case GET_LOCAL_ADDRESS: {
            int sl = code[pc + 1];
            uint8_t T = c->ltype[sl], v = s->st[d - 1];
            ttLocalVar(Lv, sizeof(Lv), T, sl);
            char val[200];
            if (ttIsSmall(T) && v != T) {
                // Outside the type: the VM's store (its wrap, its warning).
                char out[96];
                ttSmallOut(out, sizeof(out), T, B);
                fprintf(f, "if (%s) ", out);
                ttFail(f, c, s, pc);
                fprintf(f, "\n    ");
            }
            if (T == TT_DBL && v == TT_I32) snprintf(val, sizeof(val), "(double)%s", B);
            else if (T == TT_FLT && v != TT_FLT) snprintf(val, sizeof(val), "%s%s", ttSingleConv(T, v), B);
            else if (T == TT_N && v == TT_N && c->fl && !(s->known & (1ULL << sl))) snprintf(val, sizeof(val), "%s", B);
            else if (T == TT_N) {
                // As its Value's type takes an integer: that type's low bits.
                snprintf(val, sizeof(val), "TT_MKN(%s.t == TYPE_INT64 ? (int64_t)%s : %s.t == TYPE_UINT32 ? (int64_t)(uint32_t)%s : (int64_t)(int32_t)%s, %s.t)",
                         Lv, VB, Lv, VB, VB, Lv);
            }
            else if (T == TT_U32 && v != TT_U32) snprintf(val, sizeof(val), "(int64_t)(uint32_t)%s", VB);
            else snprintf(val, sizeof(val), "%s", VB);
            if (c->fl) {
                fprintf(f, "%s = %s;", Lv, val);
                if (c->maybe & (1ULL << sl)) fprintf(f, " ms_ |= 0x%llxULL;", 1ULL << sl);
            } else if (s->known & (1ULL << sl)) {
                fprintf(f, "%s = %s; slots[%d].bits = TT_TG_%s(%s);", Lv, val, sl, ttSuffix(T), Lv);
            } else if (T == TT_N) {
                fprintf(f, "if (TT_ISN(VALUE_TYPE(slots[%d]))) { %s = TT_UN_N(slots[%d]); %s = %s; slots[%d].bits = TT_TG_N(%s); }\n",
                        sl, Lv, sl, Lv, val, sl, Lv);
                fprintf(f, "    else ");
                ttFail(f, c, s, pc);
            } else {
                fprintf(f, "if (VALUE_TYPE(slots[%d]) == %s) { %s = %s; slots[%d].bits = TT_TG_%s(%s); }\n",
                        sl, ttVarTypeName(T), Lv, val, sl, ttSuffix(T), Lv);
                if (op == SET_LOCAL && v == T) {
                    // SET_LOCAL's store into a slot not yet set (nil): the value as it is.
                    fprintf(f, "    else if (VALUE_TYPE(slots[%d]) == TYPE_NIL && !%s) { %s = %s; slots[%d] = TT_BOX(%s, TT_TG_%s(%s)); }\n",
                            sl, LK, Lv, val, sl, ttVarTypeName(T), ttSuffix(T), Lv);
                }
                fprintf(f, "    else ");
                ttFail(f, c, s, pc);
            }
            break;
        }
        case GET_GSLOT: {
            int g = (code[pc + 1] << 8) | code[pc + 2];
            uint8_t T = c->gtype[g];
            if (o.st[d] == TT_STR) {
                // A string global read in place: its cell, while it holds a byte string.
                fprintf(f, "{ Symbol* s_ = vm->chunk->global_slots[%d].symbol; ts%d = s_ ? s_->value : NULL; }\n"
                           "    if (!ts%d || VALUE_TYPE(*ts%d) != TYPE_STRING || %s) ", g, d, d, d, LK);
                ttFail(f, c, s, pc);
                break;
            }
            ttStackVar(R, sizeof(R), T, d);
            int gk = c->fl ? -1 : ttGKey(g, false);
            if (gk >= 0) {
                ttGlobalLoad(f, c, s, pc, g, gk, true);
                fprintf(f, "\n      %s = gv%d_; }", R, gk);
                break;
            }
            fprintf(f, "{ Symbol* s_ = vm->chunk->global_slots[%d].symbol; Value* c_ = s_ ? s_->value : NULL;\n"
                       "      if (!c_ || VALUE_TYPE(*c_) != %s) ", g, ttVarTypeName(T));
            ttFail(f, c, s, pc);
            fprintf(f, "\n      %s = TT_UN_%s(*c_); }", R, ttSuffix(T));
            break;
        }
        case GET_GSLOT_ADDRESS: {
            int g = (code[pc + 1] << 8) | code[pc + 2];
            uint8_t T = c->gtype[g];
            int gk = c->fl ? -1 : ttGKey(g, false);
            if (ttIsSmall(T) && s->st[d - 1] != T) {
                // Outside the type: the VM's store (its wrap, its warning).
                char out[96];
                ttSmallOut(out, sizeof(out), T, B);
                fprintf(f, "if (%s) ", out);
                ttFail(f, c, s, pc);
                fprintf(f, "\n    ");
            }
            if (gk >= 0) {
                ttGlobalLoad(f, c, s, pc, g, gk, false);
                fprintf(f, "\n      gv%d_ = %s%s; gc%d_->bits = TT_TG_%s(gv%d_); }", gk, ttSingleConv(T, s->st[d - 1]), B, gk, ttSuffix(T), gk);
                break;
            }
            fprintf(f, "{ Symbol* s_ = vm->chunk->global_slots[%d].symbol; Value* c_ = s_ ? s_->value : NULL;\n"
                       "      if (!c_ || VALUE_TYPE(*c_) != %s || %s) ", g, ttVarTypeName(T), LK);
            ttFail(f, c, s, pc);
            fprintf(f, "\n      c_->bits = TT_TG_%s(%s%s); }", ttSuffix(T), ttSingleConv(T, s->st[d - 1]), B);
            break;
        }
        case SET_GSLOT: {
            // The VM's store takes the globals' lock, skips the store while a
            // Pascal exception is pending and refuses a constant: here only
            // with one thread, a variable's cell of the declared type and
            // none pending (the region is not entered with one).
            int g = (code[pc + 1] << 8) | code[pc + 2];
            uint8_t T = c->gtype[g], v = s->st[d - 1];
            int gk = c->fl ? -1 : ttGKey(g, false);
            if (ttIsSmall(T) && v != T) {
                char out[96];
                ttSmallOut(out, sizeof(out), T, B);
                fprintf(f, "if (%s) ", out);
                ttFail(f, c, s, pc);
                fprintf(f, "\n    ");
            }
            if (gk >= 0) {
                ttGlobalLoad(f, c, s, pc, g, gk, false);
                fprintf(f, "\n      if (!(gs_ & 0x%llxULL)) { Symbol* s_ = vm->chunk->global_slots[%d].symbol; if (s_->type != %s || s_->is_const) ", 1ULL << gk, g, ttVarTypeName(T));
                ttFail(f, c, s, pc);
                fprintf(f, " gs_ |= 0x%llxULL; }\n      gv%d_ = %s%s; gc%d_->bits = TT_TG_%s(gv%d_); }", 1ULL << gk,
                        gk, T == TT_DBL && v == TT_I32 ? "(double)" : ttSingleConv(T, v), B, gk, ttSuffix(T), gk);
                break;
            }
            fprintf(f, "{ Symbol* s_ = vm->chunk->global_slots[%d].symbol; Value* c_ = s_ ? s_->value : NULL;\n"
                       "      if (!c_ || VALUE_TYPE(*c_) != %s || s_->type != %s || s_->is_const || %s) ",
                    g, ttVarTypeName(T), ttVarTypeName(T), LK);
            ttFail(f, c, s, pc);
            if (T == TT_DBL && v == TT_I32) fprintf(f, "\n      c_->bits = TT_TG_DBL((double)%s); }", B);
            else fprintf(f, "\n      c_->bits = TT_TG_%s(%s%s); }", ttSuffix(T), ttSingleConv(T, v), B);
            break;
        }
        case ADD: case SUBTRACT: case MULTIPLY: {
            uint8_t a = s->st[d - 2], b = s->st[d - 1], r = o.st[d - 2];
            char sym = op == ADD ? '+' : op == SUBTRACT ? '-' : '*';
            ttStackVar(R, sizeof(R), r, d - 2);
            if (ttIsSmall(a)) a = TT_I32;
            if (ttIsSmall(b)) b = TT_I32;
            if (r == TT_U64) {
                // vmUInt64Arith on two QWords: past the range the low 64 bits
                // where Pascal's overflow checks are off, else the VM's error.
                if (a != TT_U64 || b != TT_U64) {
                    fprintf(f, "if (%s < 0) ", a != TT_U64 ? VA : VB);
                    ttFail(f, c, s, pc);
                }
                fprintf(f, " { uint64_t x_ = (uint64_t)%s, y_ = (uint64_t)%s, r_; bool v_;", VA, VB);
                if (op == SUBTRACT) fprintf(f, " r_ = x_ - y_; v_ = x_ < y_ && y_ - x_ > (UINT64_C(1) << 63);");
                else fprintf(f, " v_ = __builtin_%s_overflow(x_, y_, &r_);", op == ADD ? "add" : "mul");
                fprintf(f, " if (__builtin_expect(v_, 0) && %s) ", frontendHasMachineArithmetic() ? "vm->pascal_overflow_checks" : "1");
                ttFail(f, c, s, pc);
                fprintf(f, " %s = (int64_t)r_; }", R);
            } else if (r == TT_FLT) {
                fprintf(f, "%s = (double)((float)%s %c (float)%s);", R, A, sym, B);
            } else if (a == TT_U64 || b == TT_U64) {
                fprintf(f, "%s = (double)((long double)%s%s %c (long double)%s%s);", R, a == TT_U64 ? "(uint64_t)" : "", A, sym, b == TT_U64 ? "(uint64_t)" : "", B);
            } else if (ttIsExt(a) && ttIsExt(b) && (!ttIsInt(a) || !ttIsInt(b))) {
                // The VM's integer arithmetic in 64 bits (an overflow is its
                // to decide), an Int64 if either was, else by the result.
                const char* bi = op == ADD ? "add" : op == SUBTRACT ? "sub" : "mul";
                fprintf(f, "{ long long r_; if (__builtin_%s_overflow((long long)%s, (long long)%s, &r_)) ", bi, VA, VB);
                ttFail(f, c, s, pc);
                if (r == TT_N) fprintf(f, " %s = TT_MKN(r_, (%s | %s | (r_ != (int32_t)r_)) ? TYPE_INT64 : TYPE_INT32); }", R, WA, WB);
                else fprintf(f, " %s = r_; }", R);
            } else if (r == TT_N && a == TT_I32 && b == TT_I32) {
                // Two Integers' product, exact in 64 bits: an Integer where it
                // fits, else an Int64 (pscalIntResultNarrow).
                fprintf(f, "{ int64_t r_ = (int64_t)%s %c (int64_t)%s; %s = TT_MKN(r_, r_ != (int32_t)r_ ? TYPE_INT64 : TYPE_INT32); }", A, sym, B, R);
            } else if (r == TT_I32) {
                fprintf(f, "{ int64_t r_ = %s %c %s; if (r_ < INT32_MIN || r_ > INT32_MAX) ", A, sym, B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = r_; }", R);
            } else if (r == TT_I64) {
                // Past 64 bits: Pascal's wrap where its overflow checks are
                // off (the low 64 bits, an Int64, as the VM gives), else the
                // VM's error.
                const char* bi = op == ADD ? "add" : op == SUBTRACT ? "sub" : "mul";
                fprintf(f, "{ long long r_; if (__builtin_expect(__builtin_%s_overflow((long long)%s, (long long)%s, &r_), 0)%s) ", bi, A, B,
                        frontendHasMachineArithmetic() && !getenv("PSCAL_NATIVE_NO_I64_WRAP") ? " && vm->pascal_overflow_checks" : "");
                ttFail(f, c, s, pc);
                fprintf(f, " %s = r_; }", R);
            } else if ((a == TT_DBL || a == TT_FLT) && (b == TT_DBL || b == TT_FLT)) {
                fprintf(f, "%s = %s %c %s;", R, A, sym, B);
            } else {
                fprintf(f, "%s = (double)((long double)%s %c (long double)%s);", R, A, sym, B);
            }
            break;
        }
        case DIVIDE: {
            uint8_t a = s->st[d - 2], b = s->st[d - 1];
            ttStackVar(R, sizeof(R), TT_DBL, d - 2);
            if (o.st[d - 2] == TT_FLT) {
                fprintf(f, "if ((float)%s == 0.0f) ", B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = (double)((float)%s / (float)%s);", R, A, B);
            } else if ((a == TT_DBL || a == TT_FLT) && (b == TT_DBL || b == TT_FLT)) {
                fprintf(f, "if (%s == 0.0) ", B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = %s / %s;", R, A, B);
            } else {
                const char* ua = a == TT_U64 ? "(uint64_t)" : "";
                const char* ub = b == TT_U64 ? "(uint64_t)" : "";
                fprintf(f, "if ((long double)%s%s == 0.0L) ", ub, B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = (double)((long double)%s%s / (long double)%s%s);", R, ua, A, ub, B);
            }
            break;
        }
        case INT_DIV: case MOD: {
            uint8_t r = o.st[d - 2];
            ttStackVar(R, sizeof(R), r, d - 2);
            const char* mn = r == TT_I32 ? "INT32_MIN" : "INT64_MIN";
            if (r == TT_U64) {
                // Unsigned; zero is left to the VM, and so are another
                // integer below zero and the one pair the VM's signed test
                // reads as min div -1.
                uint8_t a = s->st[d - 2], b = s->st[d - 1];
                if (a != TT_U64 || b != TT_U64) {
                    fprintf(f, "if (%s < 0) ", a != TT_U64 ? VA : VB);
                    ttFail(f, c, s, pc);
                }
                fprintf(f, " { uint64_t x_ = (uint64_t)%s, y_ = (uint64_t)%s;"
                           " if (__builtin_expect(y_ == 0 || (x_ == (UINT64_C(1) << 63) && y_ == UINT64_MAX), 0)) ", VA, VB);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = (int64_t)(x_ %c y_); }", R, op == MOD ? '%' : '/');
            } else if (op == INT_DIV) {
                fprintf(f, "if (%s == 0 || (%s == %s && %s == -1)) ", B, A, mn, B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = %s / %s;", R, A, B);
            } else if (r == TT_I32) {
                fprintf(f, "if (%s == 0) ", B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = (%s == INT32_MIN && %s == -1) ? 0 : %s %% %s;", R, A, B, A, B);
            } else {
                fprintf(f, "if (%s == 0) ", B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = (%s == -1) ? 0 : %s %% %s;", R, B, A, B);
            }
            break;
        }
        case AND: case OR: case XOR: {
            ttStackVar(R, sizeof(R), o.st[d - 2], d - 2);
            char sym = op == AND ? '&' : op == OR ? '|' : '^';
            if (o.st[d - 2] == TT_N)
                fprintf(f, "{ int64_t r_ = %s %c %s; %s = TT_MKN(r_, (%s | %s | (r_ != (int32_t)r_)) ? TYPE_INT64 : TYPE_INT32); }", VA, sym, VB, R, WA, WB);
            else
                fprintf(f, "%s = %s %c %s;", R, VA, sym, VB);
            break;
        }
        case EQUAL: case NOT_EQUAL: case GREATER: case GREATER_EQUAL: case LESS: case LESS_EQUAL: {
            uint8_t a = s->st[d - 2], b = s->st[d - 1];
            ttStackVar(R, sizeof(R), TT_BOOL, d - 2);
            // An Integer is exact as a double, so with a Double it compares
            // as the VM's long double comparison does; an Int64 need not be.
            if (a == TT_U64 && b == TT_U64)
                fprintf(f, "%s = (uint64_t)%s %s (uint64_t)%s;", R, VA, ttCmp(op), VB);
            else if (a == TT_U64)       // b below zero is the smaller
                fprintf(f, "%s = %s < 0 ? %d : (uint64_t)%s %s (uint64_t)%s;", R, VB, op == NOT_EQUAL || op == GREATER || op == GREATER_EQUAL, VA, ttCmp(op), VB);
            else if (b == TT_U64)
                fprintf(f, "%s = %s < 0 ? %d : (uint64_t)%s %s (uint64_t)%s;", R, VA, op == NOT_EQUAL || op == LESS || op == LESS_EQUAL, VA, ttCmp(op), VB);
            else if ((a == TT_DBL) != (b == TT_DBL) && (a == TT_I64 || b == TT_I64))
                fprintf(f, "%s = (long double)%s %s (long double)%s;", R, VA, ttCmp(op), VB);
            else
                fprintf(f, "%s = %s %s %s;", R, VA, ttCmp(op), VB);
            break;
        }
        case GET_CHAR_FROM_STRING: {
            // S[I] of a string read in place: the byte at I, counted as the
            // program counts (from 1, or 0), inside the string's length;
            // anything else (s[0], past the end, a pending strict-index
            // check) is the VM's. The string's bytes are kept while the region
            // runs (it stores to no string), with how far they are known to
            // hold no end (sv_): the string is measured only up to the index,
            // as the VM's indexing does, and its length (sn_) only for Length.
            ttStackVar(R, sizeof(R), TT_CHR, d - 2);
            fprintf(f, "{ const Value* c_ = ts%d; unsigned h_ = (unsigned)(((uintptr_t)c_ / sizeof(Value)) & 7u);\n"
                       "      if (sk_[h_] != c_) { StringObj* so_ = PSCAL_VALUE_PTR(*c_, StringObj); if (!so_) ", d - 2);
            ttFail(f, c, s, pc);
            fprintf(f, "\n        sp_[h_] = so_->buffer ? so_->buffer : \"\"; sn_[h_] = (size_t)-1; sv_[h_] = 0; sk_[h_] = c_; }\n"
                       "      uint64_t o_ = (uint64_t)((int64_t)%s - (vm->zeroBasedIndexing ? 0 : 1));\n"
                       "      if (o_ >= (uint64_t)sv_[h_] && o_ <= 0x7fffffffu && sn_[h_] == (size_t)-1) {\n"
                       "        const char* z_ = memchr(sp_[h_] + sv_[h_], 0, (size_t)o_ + 1 - sv_[h_]);\n"
                       "        if (z_) sn_[h_] = sv_[h_] = (size_t)(z_ - sp_[h_]); else sv_[h_] = (size_t)o_ + 1; }\n"
                       "      if (o_ >= (uint64_t)sv_[h_] || vm->pas_strict_string_index) ", VB);
            ttFail(f, c, s, pc);
            fprintf(f, "\n      %s = (int64_t)(unsigned char)sp_[h_][o_]; }", R);
            break;
        }
        case NEGATE:
            if (s->st[d - 1] == TT_I32) {
                fprintf(f, "if (%s == INT32_MIN) ", B);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = -%s;", B, B);
            } else {
                fprintf(f, "%s = -%s;", B, B);
            }
            break;
        case NOT:
            fprintf(f, "%s = !%s;", B, B);
            break;
        case DUP: {
            ttStackVar(R, sizeof(R), s->st[d - 1], d);
            fprintf(f, "%s = %s;", R, B);
            break;
        }
        case POP:
            break;
        case SWAP: {
            uint8_t a = s->st[d - 2], b = s->st[d - 1];
            char NA[16], NB[16], ca[16], cb[16];
            ttStackVar(NB, sizeof(NB), b, d - 2);     // b's place after
            ttStackVar(NA, sizeof(NA), a, d - 1);
            ttCType(ca, sizeof(ca), a);
            ttCType(cb, sizeof(cb), b);
            fprintf(f, "{ %s x_ = %s; %s y_ = %s; %s = y_; %s = x_; }", ca, A, cb, B, NB, NA);
            break;
        }
        case PUSH_TYPE_DEFAULT: {
            char ct[16];
            ttStackVar(R, sizeof(R), o.st[d], d);
            ttCType(ct, sizeof(ct), o.st[d]);
            fprintf(f, "memset(&%s, 0, sizeof(%s));", R, ct);
            break;
        }
        case CALL_BUILTIN: {
            long long k = 0;
            int kind = ttBuiltinKind(c, pc, &k);
            if (kind == 9) {
                // The struct on the stack is the copy.
            } else if (kind == 11) {
                // Length(S): the string's bytes (vmBuiltinLength), an Integer.
                ttStackVar(R, sizeof(R), TT_I32, d - 1);
                fprintf(f, "{ const Value* c_ = ts%d; unsigned h_ = (unsigned)(((uintptr_t)c_ / sizeof(Value)) & 7u);\n"
                           "      if (sk_[h_] != c_) { StringObj* so_ = PSCAL_VALUE_PTR(*c_, StringObj); if (!so_) ", d - 1);
                ttFail(f, c, s, pc);
                fprintf(f, "\n        sp_[h_] = so_->buffer ? so_->buffer : \"\"; sn_[h_] = (size_t)-1; sv_[h_] = 0; sk_[h_] = c_; }\n"
                           "      if (sn_[h_] == (size_t)-1) sn_[h_] = sv_[h_] = sv_[h_] + strlen(sp_[h_] + sv_[h_]);\n"
                           "      if (sn_[h_] > 0x7fffffffu) ");
                ttFail(f, c, s, pc);
                fprintf(f, "\n      %s = (int64_t)sn_[h_]; }", R);
            } else if (kind == 12) {
                // Chr(n) in Pascal: a Char of n's low eight bits; outside
                // 0..0x10FFFF is the VM's error.
                ttStackVar(R, sizeof(R), TT_CHR, d - 1);
                fprintf(f, "if ((uint64_t)%s > 0x10FFFFu) ", VB);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = %s & 0xFF;", R, VB);
            } else if (kind == 18) {
                ttStackVar(R, sizeof(R), TT_CHR, d - 1);
                fprintf(f, "%s = (int64_t)(unsigned char)%s;", R, VB);
            } else if (kind == 13) {
                // Ord of a Char: its byte, an Integer (the variable already holds it).
            } else if (kind == 14) {
                char X[16];
                ttStackVar(X, sizeof(X), s->st[d - 1], d - 1);
                ttStackVar(R, sizeof(R), TT_BOOL, d - 1);
                fprintf(f, "%s = ((int64_t)%s & 1) != 0;", R, X);
            } else if (kind == 15 || kind == 16) {
                // Half to even (fpc's Round), toward zero (Trunc); a result
                // that is no Integer is the VM's (an Int64, or its error).
                char X[16];
                ttStackVar(X, sizeof(X), TT_DBL, d - 1);
                ttStackVar(R, sizeof(R), TT_I32, d - 1);
                fprintf(f, "{ double r_ = %s(%s); if (!(r_ >= -2147483648.0 && r_ <= 2147483647.0)) ", kind == 15 ? "nearbyint" : "trunc", X);
                ttFail(f, c, s, pc);
                fprintf(f, " %s = (int64_t)r_; }", R);
            } else if (kind == 17) {
                fprintf(f, "{ int64_t r_; if (__builtin_mul_overflow((int64_t)%s, (int64_t)%s, &r_)%s) ", B, B, s->st[d - 1] == TT_I32 ? " || r_ > INT32_MAX" : "");
                ttFail(f, c, s, pc);
                fprintf(f, " %s = r_; }", B);
            } else if (kind == 10) {
                ttStackVar(R, sizeof(R), TT_U8, d - 1);
                fprintf(f, "%s = (int64_t)(uint8_t)%s;", R, VB);
            } else if (kind == 8 && (s->st[d - 1] == TT_I32 || s->st[d - 1] == TT_I64)) {
                fprintf(f, "if (%s == %s) ", B, s->st[d - 1] == TT_I32 ? "INT32_MIN" : "INT64_MIN");
                ttFail(f, c, s, pc);
                fprintf(f, " if (%s < 0) %s = -%s;", B, B, B);
            } else if (kind >= 3) {
                static const char* const fn[] = { "sqrt", "sin", "cos", "exp", "log", "fabs" };
                char X[16];
                ttStackVar(X, sizeof(X), s->st[d - 1], d - 1);
                ttStackVar(R, sizeof(R), TT_DBL, d - 1);
                // sqrt of a negative and ln of a non-positive are the VM's errors.
                if (kind == 3 || kind == 7) {
                    fprintf(f, "if ((double)%s %s 0) ", X, kind == 3 ? "<" : "<=");
                    ttFail(f, c, s, pc);
                    fprintf(f, " ");
                }
                fprintf(f, "%s = %s((double)%s);", R, fn[kind - 3], X);
            } else if (kind == 1) {
                // __pascal_to_ordinal(x, T): x as a T (an Integer's wrap, as
                // SET_INT_VALUE stores it).
                ttStackVar(R, sizeof(R), o.st[d - 2], d - 2);
                if (k == TYPE_INT32) fprintf(f, "%s = (int32_t)%s;", R, VA);
                else if (k == TYPE_UINT32) fprintf(f, "%s = (int64_t)(uint32_t)%s;", R, VA);
                else if (k == TYPE_BYTE) fprintf(f, "%s = (int64_t)(uint8_t)%s;", R, VA);
                else fprintf(f, "%s = %s;", R, VA);
            } else {
                // __pas_shift(a, n, kind): fpc's shl and logical shr at the
                // width of kind's type.
                char X0[16], X[24];
                ttStackVar(X0, sizeof(X0), s->st[d - 3], d - 3);
                ttValExpr(X, sizeof(X), s->st[d - 3], X0);
                ttStackVar(R, sizeof(R), o.st[d - 3], d - 3);
                bool shr = (k & 256) != 0;
                if ((k & 255) == TYPE_INT64 || (k & 255) == TYPE_UINT64)
                    fprintf(f, "%s = (int64_t)((uint64_t)%s %s ((uint64_t)%s & 63u));", R, X, shr ? ">>" : "<<", VA);
                else if ((k & 255) == TYPE_UINT32)
                    fprintf(f, "%s = (int64_t)(uint32_t)((uint32_t)%s %s ((uint64_t)%s & 31u));", R, X, shr ? ">>" : "<<", VA);
                else
                    fprintf(f, "%s = (int32_t)((uint32_t)%s %s ((uint64_t)%s & 31u));", R, X, shr ? ">>" : "<<", VA);
            }
            break;
        }
        case INC_LOCAL: case DEC_LOCAL: {
            int sl = code[pc + 1];
            uint8_t T = c->ltype[sl];
            ttLocalVar(Lv, sizeof(Lv), T, sl);
            if (!c->fl && !(s->known & (1ULL << sl))) {
                fprintf(f, "if (VALUE_TYPE(slots[%d]) != %s) ", sl, ttVarTypeName(T));
                ttFail(f, c, s, pc);
                fprintf(f, "\n    %s = TT_UN_%s(slots[%d]);\n    ", Lv, ttSuffix(T), sl);
            }
            if (T == TT_I32) fprintf(f, "{ int64_t r_ = %s %c 1; if (r_ < INT32_MIN || r_ > INT32_MAX) ", Lv, op == INC_LOCAL ? '+' : '-');
            else fprintf(f, "{ int64_t r_; if (__builtin_add_overflow(%s, (int64_t)%d, &r_)) ", Lv, op == INC_LOCAL ? 1 : -1);
            ttFail(f, c, s, pc);
            fprintf(f, " %s = r_;", Lv);
            if (!c->fl) fprintf(f, " slots[%d].bits = TT_TG_%s(%s);", sl, ttSuffix(T), Lv);
            fprintf(f, " }");
            break;
        }
        case RESET_LOCAL: {
            // A local's slot back to nil, as RESET_LOCAL does for an inline scalar.
            int sl = code[pc + 1];
            if (c->fl) {
                // Only the C variable: the local is not set from here on.
                if (sl < TT_MAXL && (c->maybe & (1ULL << sl))) fprintf(f, "ms_ &= ~0x%llxULL;", 1ULL << sl);
            } else if (sl < TT_MAXL && (s->known & (1ULL << sl))) {
                fprintf(f, "slots[%d] = makeNil();", sl);
            } else {
                fprintf(f, "if (INLINE_T(VALUE_TYPE(slots[%d]))) slots[%d] = makeNil(); else ", sl, sl);
                ttFail(f, c, s, pc);
            }
            break;
        }
        case JUMP_IF_FALSE:
            fprintf(f, "if (!%s) { ", B);
            ttGoto(f, c, &o, pc, tgt);
            fprintf(f, " }");
            break;
        case JUMP:
            ttGoto(f, c, &o, pc, tgt);
            break;
        case CALL_USER_PROC: {
            // Frameless to frameless, as a C call; first the checks the VM's
            // call would act on (a signal, the C stack's budget, room for the
            // frames and stack a way out would write).
            int t = vmNativeCallTarget(ch, c->procedures, pc);
            Symbol* cs = vmNativeCallSymbol(ch, c->procedures, pc);
            int ar = code[pc + 3], below = d - ar, cns = cs->arity + cs->locals_count;
            uint8_t rt = ttRetType(cs);
            char rtn[16];
            flResultType(rtn, sizeof(rtn), rt);
            if (!c->fl) {
                // From a region: the frameless routine as a C call, its frame's
                // place where the VM's call would put it (above what the
                // region holds of the stack). On its way out through the VM
                // the values below go to the stack and the VM carries on in
                // the innermost frame. After a plain return nothing the
                // region keeps of globals, arrays or records is trusted.
                fprintf(f, "{ Value* sb_ = SP; Value* b_ = sb_ + %d;", below);
                for (int i = 0; i < ar; i++) if (s->st[below + i] == TT_GREC) fprintf(f, " RT%d ga%d_;", ttParamType(cs, i) - TT_REC, i);
                fprintf(f, "\n      if (lk_ || ATTN_CALL() || NATIVE_DEEP() || (size_t)vm->frameCount + 2 >= vm->frameCapacity || (size_t)(b_ - vm->stack) + %d >= vm->stackCommittedValues",
                        ar + cns + TT_MAXD + 2);
                for (int i = 0; i < ar; i++) if (s->st[below + i] == TT_GREC) fprintf(f, " || !rt%d_get(tq%d, &ga%d_)", ttParamType(cs, i) - TT_REC, below + i, i);
                fprintf(f, ") ");
                ttFail(f, c, s, pc);
                fprintf(f, "\n      %s r_ = fl_%d(vm, b_, &vm->frames[vm->frameCount]", rtn, t);
                for (int i = 0; i < ar; i++) {
                    char v[16];
                    uint8_t pt = ttParamType(cs, i), at = s->st[below + i];
                    ttStackVar(v, sizeof(v), at, below + i);
                    if (at == TT_GREC) snprintf(v, sizeof(v), "ga%d_", i);
                    fprintf(f, ", %s%s", pt == TT_DBL && at != TT_DBL ? "(double)" : pt == TT_FLT && at != TT_FLT ? ttSingleConv(pt, at) : "", v);
                }
                fprintf(f, ");\n      if (__builtin_expect(r_.b != 0, 0)) { ");
                for (int i = 0; i < below; i++) {
                    char v[16], bx[96];
                    ttStackVar(v, sizeof(v), s->st[i], i);
                    ttBoxExpr(bx, sizeof(bx), s->st[i], v);
                    fprintf(f, "sb_[%d] = %s; ", i, bx);
                }
                fprintf(f, "vm->frames[vm->frameCount].return_address = vm->chunk->code + %d; vm->frameCount += (int)r_.b; goto dispatch_go; }\n      ", pc + 4);
                if (cs->type != TYPE_VOID) { ttStackVar(R, sizeof(R), rt, below); fprintf(f, "%s = r_.v; ", R); }
                fprintf(f, "rpm_ = 0; idk_ = -1;");
                if (sTTStrFn) fprintf(f, " memset(sk_, 0, sizeof(sk_));");
                if (sTTGKeyN) fprintf(f, " gm_ = gs_ = 0;");
                for (int k = 0; k < sTTAKeyN; k++) fprintf(f, " am%d_ = as%d_ = apk%d_ = false;", k, k, k);
                for (int k = 0; k < sTTFKeyN; k++) fprintf(f, " fm%d_ = false;", k);
                for (int k = 0; k < sTTRKeyN; k++) fprintf(f, " em%d_ = false;", k);
                for (int k = 0; sTTRecMemo && k < sTTRecN; k++) fprintf(f, " memset(rv%d_, 0, sizeof(rv%d_));", k, k);
                fprintf(f, " }\n    ");
                ttGoto(f, c, &o, pc, pc + len);
                fprintf(f, "\n");
                return;
            }
            fprintf(f, "{ Value* nb_ = base + %d;", c->nslots + below);
            for (int i = 0; i < ar; i++) {
                uint8_t pt = ttParamType(cs, i);
                if (s->st[below + i] == TT_GADDR && ttIsRec(ttRefOf(pt))) fprintf(f, " RT%d gr%d_;", ttRefOf(pt) - TT_REC, i);
            }
            fprintf(f, "\n      if (ATTN_CALL() || NATIVE_DEEP() || fr + 2 >= vm->frames + vm->frameCapacity || (size_t)(nb_ - vm->stack) + %d >= vm->stackCommittedValues",
                    cns + TT_MAXD + 2);
            for (int i = 0; i < ar; i++) {
                uint8_t pt = ttParamType(cs, i);
                if (s->st[below + i] != TT_GADDR) continue;
                uint8_t bt = ttRefOf(pt);
                // What the cell holds; and no other argument the same cell.
                if (ttIsRec(bt)) fprintf(f, " || !rt%d_pok(tg%d) || !rt%d_get(tg%d, &gr%d_)", bt - TT_REC, below + i, bt - TT_REC, below + i, i);
                else if (ttIsArrRef(pt)) { fprintf(f, " || VALUE_TYPE(*tg%d) != TYPE_ARRAY", below + i); continue; }
                else fprintf(f, " || VALUE_TYPE(*tg%d) != %s", below + i, ttVarTypeName(bt));
                for (int j = 0; j < i; j++) if (s->st[below + j] == TT_GADDR && !ttIsArrRef(ttParamType(cs, j))) fprintf(f, " || tg%d == tg%d", below + i, below + j);
            }
            fprintf(f, ") ");
            flBail(f, c, s, pc);
            // Scalar locals whose address this routine takes: in their slots
            // for the call, read back after it.
            uint64_t am = c->addr & s->known;
            for (int sl = 0; sl < TT_MAXL; sl++) {
                if (!(am & (1ULL << sl))) continue;
                char lv[16], bx[96];
                ttLocalVar(lv, sizeof(lv), c->ltype[sl], sl);
                ttBoxExpr(bx, sizeof(bx), c->ltype[sl], lv);
                fprintf(f, " base[%d] = %s;", sl, bx);
            }
            fprintf(f, "\n      %s r_ = fl_%d(vm, nb_, fr + 1", rtn, t);
            for (int i = 0; i < ar; i++) {
                char v[16];
                uint8_t pt = ttParamType(cs, i), at = s->st[below + i];
                ttStackVar(v, sizeof(v), at, below + i);
                if (at == TT_GADDR && ttIsRec(ttRefOf(pt))) fprintf(f, ", (RF){ &gr%d_, %s }", i, v);
                else if (at == TT_GADDR) fprintf(f, ", (RF){ %s, %s }", v, v);
                else if (pt == TT_DBL && at != TT_DBL) fprintf(f, ", (double)%s", v);
                else if (pt == TT_FLT && at != TT_FLT) fprintf(f, ", %s%s", ttSingleConv(pt, at), v);
                else if (pt == TT_N && at != TT_N) fprintf(f, ", TT_MKN(%s, %s)", v, ttVarTypeName(at));
                else fprintf(f, ", %s", v);
            }
            fprintf(f, ");\n");
            for (int i = 0; i < ar; i++) {
                uint8_t pt = ttParamType(cs, i);
                if (s->st[below + i] == TT_GADDR && ttIsRec(ttRefOf(pt))) fprintf(f, "      rt%d_pw(tg%d, gr%d_);\n", ttRefOf(pt) - TT_REC, below + i, i);
            }
            for (int sl = 0; sl < TT_MAXL; sl++) {
                if (!(am & (1ULL << sl))) continue;
                char lv[16];
                ttLocalVar(lv, sizeof(lv), c->ltype[sl], sl);
                fprintf(f, "      %s = TT_UN_%s(base[%d]);\n", lv, ttSuffix(c->ltype[sl]), sl);
            }
            fprintf(f, "      if (__builtin_expect(r_.b != 0, 0)) { fr[1].return_address = vm->chunk->code + %d; ", pc + 4);
            {
                TTState sb = *s;
                flSave(f, c, &sb, below);
            }
            fprintf(f, "FL_RET(r_.b + 1); }\n");
            if (rt) {
                char v[16];
                ttStackVar(v, sizeof(v), rt, below);
                fprintf(f, "      %s = r_.v; }", v);
            } else {
                fprintf(f, "      }");
            }
            break;
        }
        case RETURN: case EXIT:
            if (c->ret) fprintf(f, "{ FL_RESULT r_; memset(&r_, 0, sizeof(r_)); r_.v = %s; return r_; }", B);
            else fprintf(f, "{ FL_RESULT r_; memset(&r_, 0, sizeof(r_)); return r_; }");
            break;
        default:
            break;
    }
    fprintf(f, "\n");
    if (falls) {
        fprintf(f, "    ");
        ttGoto(f, c, &o, pc, pc + len);
        fprintf(f, "\n");
    }
}

// Whether the typed region at pc needs an entry of its own: anywhere control
// can come from outside the region (a dispatch entry, a jump target, after an
// instruction the region does not hold).
static bool ttNeedsStub(const TTCtx* c, int pc, int prev_reg_end) {
    return c->entry[pc] || c->jt[pc] || prev_reg_end != pc;
}

// A frameless routine's C function's head (its prototype without the ';').
static void flProto(FILE* f, const TTCtx* c) {
    char rtn[16];
    flResultType(rtn, sizeof(rtn), c->ret);
    fprintf(f, "PSCAL_NATIVE_SEG %s fl_%d(VM* vm, Value* base, CallFrame* fr", rtn, c->lo);
    for (int i = 0; i < c->arity; i++) {
        char ct[16];
        ttCType(ct, sizeof(ct), c->ltype[i]);
        fprintf(f, ", %s a%d", ct, i);
    }
    fprintf(f, ")");
}

// The frameless routine c (flRun done): base is where its frame's slots would
// start on the VM's stack, fr its frame's place, both written only on the way
// out. Returns its result, and in .b 0, or how many frames it and the calls
// it is inside wrote (the VM goes on in the innermost).
static void flEmitFn(FILE* f, TTCtx* c) {
    char rtn[16];
    flResultType(rtn, sizeof(rtn), c->ret);
    fprintf(f, "\n#define FL_RESULT %s\n", rtn);
    flProto(f, c);
    fprintf(f, " {\n    Value* K = vm->chunk->constants; (void)K;\n    static Symbol* flsym_ = NULL;\n    int tk_ = 0, lkf_ = -1, idk_ = -1; uint64_t ms_ = 0; (void)tk_; (void)lkf_; (void)ms_; (void)idk_;\n");
    fprintf(f, "    int64_t ti0, ti1, ti2, ti3, ti4, ti5, ti6, ti7; double td0, td1, td2, td3, td4, td5, td6, td7;\n");
    if (sNativeU32) fprintf(f, "    TN tn0, tn1, tn2, tn3, tn4, tn5, tn6, tn7;\n");
    if (sNativeRefs) fprintf(f, "    Value *tg0 = NULL, *tg1 = NULL, *tg2 = NULL, *tg3 = NULL, *tg4 = NULL, *tg5 = NULL, *tg6 = NULL, *tg7 = NULL;\n"
                                "    (void)tg0; (void)tg1; (void)tg2; (void)tg3; (void)tg4; (void)tg5; (void)tg6; (void)tg7;\n");
    if (sNativeRefs) fprintf(f, "    RF tf0, tf1, tf2, tf3, tf4, tf5, tf6, tf7; const Value *ta0, *ta1, *ta2, *ta3, *ta4, *ta5, *ta6, *ta7;\n"
                                "    (void)tf0; (void)tf1; (void)tf2; (void)tf3; (void)tf4; (void)tf5; (void)tf6; (void)tf7; (void)ta0; (void)ta1; (void)ta2; (void)ta3; (void)ta4; (void)ta5; (void)ta6; (void)ta7;\n");
    c->addr = 0;
    for (int p = c->lo; p < c->hi; p++) {
        if (!c->cand[p - c->lo] || !ttAddrArg(c, p)) continue;
        int sl = c->chunk->code[p + 1];
        if (sl < TT_MAXL && ttRefScalar(c->ltype[sl])) c->addr |= 1ULL << sl;
    }
    // A flat record's stack places, for each type the routine's states hold.
    bool used[TT_NREC] = { false };
    for (int p = c->lo; p < c->hi; p++) {
        if (!c->cand[p - c->lo]) continue;
        const TTState* st = &c->in[p - c->lo];
        for (int i = 0; i < st->rd; i++) if (ttIsRec(st->st[i])) used[st->st[i] - TT_REC] = true;
        TTState o;
        if (ttStep(c, p, st, &o)) for (int i = 0; i < o.rd; i++) if (ttIsRec(o.st[i])) used[o.st[i] - TT_REC] = true;
    }
    for (int k = 0; k < TT_NREC; k++) {
        if (!used[k]) continue;
        fprintf(f, "    RT%d", k);
        for (int i = 0; i < TT_MAXD; i++) fprintf(f, "%s tr%d_%d", i ? "," : "", k, i);
        fprintf(f, ";\n");
    }
    for (int sl = 0; sl < TT_MAXL; sl++) {
        if (!c->ltype[sl]) continue;
        char v[16], ct[16];
        ttLocalVar(v, sizeof(v), c->ltype[sl], sl);
        ttCType(ct, sizeof(ct), c->ltype[sl]);
        if (c->lan[sl]) {
            uint8_t et = (uint8_t)(c->ltype[sl] - TT_SAR);
            fprintf(f, "    %s lc%d[%d]; (void)lc%d;\n", et == TT_I32 ? "int32_t" : et == TT_DBL ? "double" : et == TT_BOOL || et == TT_U8 ? "uint8_t" : "int64_t", sl, c->lan[sl], sl);
        }
        else if (sl < c->arity) fprintf(f, "    %s %s = a%d;\n", ct, v, sl);
        else if (ttIsRec(c->ltype[sl])) fprintf(f, "    %s %s; memset(&%s, 0, sizeof(%s));\n", ct, v, v, v);
        else if (c->ltype[sl] == TT_N) fprintf(f, "    %s %s = TT_MKN(0, TYPE_INT32);\n", ct, v);
        else fprintf(f, "    %s %s = 0;\n", ct, v);
    }
    // What the routine finds out about an array, a constant array or an
    // array's element is kept for the call (see TT_SAR): one set of
    // variables per array and per element index's source, as a region has.
    sTTAKeyN = 0;
    sTTGKeyN = 0;
    sTTFKeyN = 0;
    sTTRKeyN = 0; sTTRecMemo = false;
    if (sNativeArrRefs) {
        for (int q = c->lo; q < c->hi; q++) {
            if (!c->cand[q - c->lo]) continue;
            int eb, es, el, ef;
            bool est;
            uint8_t eT;
            long long cf;
            TTField fd;
            if (ttElem(c, q, &eb, &es, &est, &el, &ef, &eT)) { if (getenv("PSCAL_NATIVE_NO_ARRAY_CACHE") == NULL) ttAKey(eb + (sTTElemDims == 2 ? 8 : 0), es, ef, true); }
            else if (ttConstElem(c, q, &eb, &cf, &el, &eT)) { if (getenv("PSCAL_NATIVE_NO_ARRAY_CACHE") == NULL) ttAKey(6, eb, -1, true); }
            else if (ttField(c, q, &fd) && fd.fj < 0 && fd.rk && getenv("PSCAL_NATIVE_NO_FIELD_CACHE") == NULL) ttRKey(c, q, &fd, true);
        }
        for (int k = 0; k < sTTRKeyN; k++)
            fprintf(f, "    bool em%d_ = false, ew%d_ = false; RecordObj* er%d_ = NULL; int64_t ex%d_ = 0; (void)em%d_; (void)ew%d_; (void)er%d_; (void)ex%d_;\n", k, k, k, k, k, k, k, k);
        sTTRecMemo = sNativeRecMemo && sTTRKeyN > 0;
        for (int k = 0; sTTRecMemo && k < sTTRecN; k++)
            fprintf(f, "    RecordObj* rv%d_[%d] = { NULL }; unsigned rvi%d_ = 0; (void)rv%d_; (void)rvi%d_;\n", k, sTTRecMemoN, k, k, k);
        for (int k = 0; k < sTTAKeyN; k++)
            fprintf(f, "    bool am%d_ = false, as%d_ = false; ArrayObj* aa%d_ = NULL; RecordObj* ar%d_ = NULL; Value* ae%d_ = NULL; long long alb%d_ = 0, aub%d_ = 0, bl%d_ = 0, bu%d_ = 0; bool apk%d_ = false;\n"
                       "    (void)am%d_; (void)as%d_; (void)aa%d_; (void)ar%d_; (void)ae%d_; (void)alb%d_; (void)aub%d_; (void)bl%d_; (void)bu%d_; (void)apk%d_;\n",
                    k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k);
    }
    for (int pc = c->lo; pc < c->hi; pc++) if (c->cand[pc - c->lo]) ttEmitOp(f, c, pc);
    fprintf(f, "}\n#undef FL_RESULT\n");
}

// Writes the C into `nfiles` files, to be compiled at the same time: each
// gets the shared definitions and some of the routines' functions, the
// first also the tables and pscal_native_main.
static bool vmNativeEmitParts(BytecodeChunk* chunk, HashTable* procedures, FILE** files, int nfiles) {
    sNativeCallMemoGen++;   // nothing kept from another program's names
    sNativeChr = getenv("PSCAL_NATIVE_NO_CHARS") == NULL;
    sNativeSmall = getenv("PSCAL_NATIVE_NO_SMALL_INTS") == NULL;
    sNativeWideMul = getenv("PSCAL_NATIVE_NO_WIDE_MUL") == NULL;
    sNativeCharStore = getenv("PSCAL_NATIVE_NO_CHAR_STORE") == NULL;
    sNativeRecMemo = getenv("PSCAL_NATIVE_NO_REC_MEMO") == NULL;
    sNativeNilTest = getenv("PSCAL_NATIVE_NO_NIL_TEST") == NULL;
    sTTRecMemoN = (getenv("PSCAL_NATIVE_REC_MEMO_N") && atoi(getenv("PSCAL_NATIVE_REC_MEMO_N")) == 4) ? 4 : 8;
    sNativeSingle = getenv("PSCAL_NATIVE_NO_SINGLE_VARS") == NULL && getenv("PSCAL_NATIVE_NO_SINGLE") == NULL && frontendHasMachineArithmetic();
    sNativeFlSingle = sNativeSingle && getenv("PSCAL_NATIVE_NO_FL_SINGLE") == NULL;
    int n = chunk->count;
    uint8_t* code = chunk->code;
    bool exc = chunk->global_pas_exc_pending_slot >= 0;
    bool* start = calloc((size_t)n + 1, 1);
    bool* live = calloc((size_t)n + 1, 1);
    // Where the VM would fuse: fuse a copy and read its first bytes.
    BytecodeChunk fc = *chunk;
    fc.code = malloc((size_t)n);
    memcpy(fc.code, code, (size_t)n);
    fc.code_is_mapped = false;
    int* fused_run = calloc((size_t)n + 1, sizeof(int));
    vmFuseChunkRuns(&fc, fused_run);
    sNativeFusedRun = fused_run;
    for (int pc = 0; pc < n; pc += getInstructionLength(chunk, pc)) start[pc] = true;
    vmNativeReachable(chunk, procedures, start, live);
    int live_count = 0, all_count = 0;
    for (int pc = 0; pc < n; pc++) { live_count += live[pc]; all_count += start[pc]; }
    bool* plain = calloc((size_t)n + 1, 1);
    for (int pc = 0; pc < n; pc++) if (live[pc] && plain) plain[pc] = vmNativeIsPlainStep(chunk, &fc, start, exc, pc);

    // Where each routine starts (one C function each, below).
    bool* seg = calloc((size_t)n + 1, 1);
    seg[0] = true;
    vmNativeMarkRoutines(procedures, start, seg, n, 0);
    for (int pc = 0; pc < n; pc += getInstructionLength(chunk, pc)) {
        if (live[pc] && code[pc] == CALL_USER_PROC) {
            int t = vmNativeCallTarget(chunk, procedures, pc);
            if (t >= 0 && t < n && start[t]) seg[t] = true;
        }
    }
    // Entries: the pcs control can reach other than by the C's own
    // fall-through and gotos -- a routine's start, a jump's target, the pc
    // after a call (where a return lands), and where each stretch the VM runs
    // ends. Only these go in the dispatch table: every label in it is a place
    // the compiler must assume control can arrive from anywhere, and with
    // every instruction there a large program took seconds to compile. The
    // VM runs on from any other pc to the next entry (LIVE).
    bool* entry = calloc((size_t)n + 1, 1);
    // Jump targets and routine starts: where a level-2 run starts afresh.
    bool* jt = calloc((size_t)n + 1, 1);
    for (int pc = 0; pc < n; pc += getInstructionLength(chunk, pc)) {
        if (seg[pc]) entry[pc] = jt[pc] = true;
        if (!live[pc]) continue;
        uint8_t op = code[pc];
        int len = getInstructionLength(chunk, pc);
        const char* spec = kNativeOperandSpec[op];
        int at = pc + 1;
        for (const char* c = spec ? spec : ""; *c; c++) {
            int size = (*c == 'K' || *c == 'w' || *c == 'c') ? 2 : (*c == 'W' || *c == 'j' || *c == 'f') ? 4 : 1;
            if (at + size > pc + len) break;
            int t = -1;
            if (*c == 'j') t = pc + len + vmNativeRel32(code + at);
            if (*c == 'W') t = (int)(((uint32_t)code[at] << 24) | ((uint32_t)code[at + 1] << 16) | ((uint32_t)code[at + 2] << 8) | code[at + 3]);
            if (t >= 0 && t < n) entry[t] = jt[t] = true;
            at += size;
        }
        if (op < OPCODE_COUNT && strncmp(kOpcodeNames[op], "CALL", 4) == 0 && pc + len < n) entry[pc + len] = true;
        if (fused_run && fused_run[pc] > 0 && pc + fused_run[pc] < n) entry[pc + fused_run[pc]] = true;
        int end = pc + len;
        while (end < n && live[end] && !vmNativeIsGainful(code[end], fc.code[end])) end += getInstructionLength(chunk, end);
        if (end < n) entry[end] = true;
    }
    bool all_entries = getenv("PSCAL_NATIVE_ALL_ENTRIES") != NULL;  // debugging
    // Level 2 is on unless PSCAL_NATIVE_LEVEL=1. On the 12-program set it
    // gained 7% on recursion and lost nothing (2026-12-14); its 34-68% more
    // compile time is paid once, the result being cached.
    const char* lvl = getenv("PSCAL_NATIVE_LEVEL");
    bool level2 = !(lvl && atoi(lvl) == 1);
    // Typed regions (level 3's first step) unless PSCAL_NATIVE_LEVEL is 1 or
    // 2. Where Pascal exceptions are declared the VM skips stores while one
    // is pending: a region and a frameless routine are entered only with
    // none pending (TT_EXC_PENDING), and nothing in them raises one (what
    // could leaves for the ordinary C first).
    bool level3 = level2 && !(lvl && atoi(lvl) == 2) && !(exc && getenv("PSCAL_NATIVE_NO_EXC_REGIONS"));
    for (int pc = 0; pc < n; pc++) entry[pc] = (entry[pc] || all_entries) && live[pc];

    // The definitions every file shares, then each routine, each into a
    // buffer of its own.
    char* pre = NULL;
    size_t pre_sz = 0;
    FILE* f = open_memstream(&pre, &pre_sz);
    if (!f) return false;
    fprintf(f, "// Generated by PSCAL_EMIT_C (prototype). %d bytes of bytecode.\n", n);
    fprintf(f, "#include \"core/utils.h\"\n#include \"vm/vm_native.h\"\n#include \"compiler/bytecode.h\"\n#include \"backend_ast/runtime_signal_flags.h\"\n#include <math.h>\n\n");
    fprintf(f, "#define PSCAL_NATIVE_SEG __attribute__((visibility(\"hidden\")))\n");
    // A very large routine: gcc's -O2 time on one function grows faster than
    // its size (4 s for one of 4,000 lines, 1.6 s at -O1).
    fprintf(f, "#if defined(__GNUC__) && !defined(__clang__)\n#define PSCAL_NATIVE_BIG __attribute__((optimize(\"O1\")))\n#else\n#define PSCAL_NATIVE_BIG\n#endif\n");
    fprintf(f, "// %d of %d instructions reachable and translated; the rest run in the VM.\n", live_count, all_count);
    fprintf(f, "static const unsigned char LIVE[%d] = {", n / 8 + 1);
    for (int i = 0; i <= n / 8; i++) {
        unsigned byte = 0;
        for (int b = 0; b < 8; b++) if (i * 8 + b < n && entry[i * 8 + b]) byte |= 1u << b;
        fprintf(f, "%s%s%u", i ? "," : "", i % 32 ? "" : "\n    ", byte);
    }
    fprintf(f, "};\n");
    fprintf(f, "#define FUSED(PC, FOP) do { vm->ip = vm->chunk->code + (PC) + 1; int f_ = pscalNativeFused(vm, (FOP)); if (f_ == 1) goto dispatch_go; if (f_ == 2) goto dispatch; if (f_ == 3) return INTERPRET_RUNTIME_ERROR; } while (0)\n");
    // STEP: one instruction in the VM, which takes its loop-top checks after
    // it. ATTEND: those checks alone, when ATTN() says one may act.
    fprintf(f, "#define STEP(PC) do { int r_ = pscalNativeStep(vm, (PC)); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; goto dispatch_go; } while (0)\n");
    fprintf(f, "#define RUN(PC, END) do { int r_ = pscalNativeRunRange(vm, (PC), (END)); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; goto dispatch_go; } while (0)\n");
    fprintf(f, "#define ATTEND() do { int r_ = pscalNativeAttend(vm); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; goto dispatch_go; } while (0)\n");
    fprintf(f, "#define SP (vm->stackTop)\n");
    fprintf(f, "#define DF_T(t) ((t) == TYPE_DOUBLE || (t) == TYPE_FLOAT)\n");
    fprintf(f, "#define DF2(ta, tb) (DF_T(ta) && DF_T(tb) && ((ta) == TYPE_DOUBLE || (tb) == TYPE_DOUBLE))\n");
    fprintf(f, "#define ROOM(PC) do { if (__builtin_expect((size_t)(SP - vm->stack) >= vm->stackCommittedValues, 0)) STEP(PC); } while (0)\n");
    // Typed regions: a value's payload in and out of a C variable, and a
    // whole Value as the VM's constructors make it.
    fprintf(f, "#define TT_UN_I32(v) ((int64_t)pscalUntagInt32((v).bits))\n#define TT_UN_I64(v) ((int64_t)(v).bits)\n"
               "#define TT_UN_DBL(v) pscalUnboxDouble((v).bits)\n#define TT_UN_FLT(v) ((double)pscalUntagFloat((v).bits))\n#define TT_TG_FLT(x) pscalTagFloat((float)(x))\n#define TT_UN_BOOL(v) ((int64_t)pscalUntagBoolean((v).bits))\n"
               "#define TT_TG_I32(x) pscalTagInt32((int32_t)(x))\n#define TT_TG_I64(x) ((uint64_t)(int64_t)(x))\n"
               "#define TT_TG_DBL(x) pscalBoxDouble((double)(x))\n#define TT_UN_U8(v) ((int64_t)pscalUntagByte((v).bits))\n#define TT_TG_U8(x) pscalTagByte((uint8_t)(x))\n#define TT_TG_BOOL(x) pscalTagBoolean((x) != 0)\n"
               "#define TT_AI %s\n"
               "static inline TT_AI Value TT_BOX(VarType t, uint64_t bits) { Value v; memset(&v, 0, sizeof(v)); v.type = t; v.bits = bits; return v; }\n"
               "static inline TT_AI Value TT_NIL(void) { Value v; memset(&v, 0, sizeof(v)); v.type = TYPE_NIL; v.bits = pscalTagNil(); return v; }\n"
               "#define makeNil() TT_NIL()\n"
               "#define TT_UN_U32(v) ((int64_t)pscalUntagUInt32((v).bits))\n#define TT_TG_U32(x) pscalTagUInt32((uint32_t)(x))\n"
               "#define TT_UN_U64(v) ((int64_t)(v).bits)\n#define TT_TG_U64(x) ((uint64_t)(x))\n"
               "#define TT_UN_U16(v) ((int64_t)pscalUntagWord((v).bits))\n#define TT_TG_U16(x) pscalTagWord((uint16_t)(x))\n"
               "#define TT_UN_I16(v) ((int64_t)pscalUntagInt16((v).bits))\n#define TT_TG_I16(x) pscalTagInt16((int16_t)(x))\n"
               "#define TT_UN_I8(v) ((int64_t)pscalUntagInt8((v).bits))\n#define TT_TG_I8(x) pscalTagInt8((int8_t)(x))\n"
               "#define TT_UN_CHR(v) ((int64_t)(unsigned char)pscalUntagChar((v).bits))\n#define TT_TG_CHR(x) pscalTagChar((char)(x))\n"
               "typedef struct { int64_t v; int t; } TN;\n"
               "#define TT_ISN(t) ((t) == TYPE_INT32 || (t) == TYPE_INT64 || (t) == TYPE_UINT32)\n"
               "#define TT_TG_N(x) ((x).t == TYPE_INT64 ? (uint64_t)(x).v : (x).t == TYPE_UINT32 ? pscalTagUInt32((uint32_t)(x).v) : pscalTagInt32((int32_t)(x).v))\n"
               "static inline TN TT_UN_N(Value v) { TN n; n.t = (int)VALUE_TYPE(v); n.v = n.t == TYPE_INT64 ? (int64_t)v.bits : n.t == TYPE_UINT32 ? (int64_t)pscalUntagUInt32(v.bits) : (int64_t)pscalUntagInt32(v.bits); return n; }\n"
               "static inline TN TT_MKN(int64_t v, int t) { TN n; n.v = v; n.t = t; return n; }\n",
            // Always inlined: gcc stops inlining these into a routine as large as
            // a program's main block, and called they cost more than their body.
            getenv("PSCAL_NATIVE_NO_FORCE_INLINE") ? "" : "__attribute__((always_inline))");
    // A Pascal exception pending (the VM's global stores are skipped then).
    if (chunk->global_pas_exc_pending_slot >= 0)
        fprintf(f, "#define TT_EXC_PENDING() (VALUE_TYPE(vm->pasExc[0]) == TYPE_BOOLEAN && pscalUntagBoolean(vm->pasExc[0].bits))\n");
    else
        fprintf(f, "#define TT_EXC_PENDING() 0\n");
    fprintf(f, "typedef struct { void* p; Value* c; } RF;\n");
    // Frameless routines: a result and, in b, the frames a way out wrote.
    fprintf(f, "typedef struct { int64_t v; long b; } FLRi;\ntypedef struct { double v; long b; } FLRd;\n"
               "#define FL_RET(N) do { FL_RESULT rr_; memset(&rr_, 0, sizeof(rr_)); rr_.b = (N); return rr_; } while (0)\n"
               "#define FL_FRAME(LO, NS) do { Symbol* fs_ = flsym_ ? flsym_ : (flsym_ = pscalNativeRoutineSym(vm, (LO))); fr->slots = base; fr->function_symbol = fs_;"
               " fr->locals_count = fs_ ? fs_->locals_count : 0; fr->upvalue_count = 0; fr->upvalues = NULL; fr->owns_upvalues = false;"
               " fr->closureEnv = NULL; fr->discard_result_on_return = false; fr->vtable = NULL; fr->slotCount = (NS); } while (0)\n");
    {
        // The inline scalar types as a constant mask: a call per fast path
        // into the binary was a large part of their cost.
        unsigned long long mask = 0;
        for (int t = 0; t < 64; t++) if (vmTypeIsInlineScalar((VarType)t)) mask |= 1ULL << t;
        fprintf(f, "#define INLINE_T(t) ((unsigned)(t) < 64 ? (int)((0x%llxULL >> (unsigned)(t)) & 1) : (int)pscalNativeInlineScalar(t))\n", mask);
    }
    // What the VM's loop top tests before every instruction. Tested here on
    // backward jumps and at dispatch; a hit runs the instruction in the VM,
    // which then acts on it exactly as the VM would.
    fprintf(f, "#define ATTN() __builtin_expect(pscalRuntimeSignalAttention() || vm->abort_requested || vm->exit_requested || vm->runtime_error_raised || (vm->threadOwner && (vm->threadOwner->abort_requested || vm->threadOwner->exit_requested)) || (vm->owningThread && atomic_load_explicit(&vm->owningThread->paused, memory_order_relaxed)), 0)\n\n");
    // In typed code, which calls nothing that could raise one of those: the
    // whole test once in 256 loop turns (tk_, the function's own) or calls
    // between frameless routines (the VM's count), so a signal or an abort
    // from another thread is seen that much later.
    if (getenv("PSCAL_NATIVE_NO_ATTN_TICK"))
        fprintf(f, "#define ATTN_LOOP() ATTN()\n#define ATTN_CALL() ATTN()\n\n");
    else
        fprintf(f, "#define ATTN_LOOP() (__builtin_expect(--tk_ < 0, 0) && (tk_ = 255, ATTN()))\n"
                   "#define ATTN_CALL() (__builtin_expect(--vm->native_attn_tick < 0, 0) && (vm->native_attn_tick = 255, ATTN()))\n\n");
    // One C function per routine: a compiler's time grows faster than a
    // function's size, and the whole program as one function took seconds.
    // A function runs while the pc stays inside it; leaving it (a call, a
    // return, a jump elsewhere) goes back to pscal_native_main, which finds
    // the function that holds the new pc.
    int nseg = 0;
    for (int pc = 0; pc < n; pc++) nseg += seg[pc];
    int* seg_lo = malloc(sizeof(int) * (size_t)(nseg + 1));
    bool* seg_has = calloc((size_t)nseg + 1, 1);
    bool* used = calloc((size_t)n + 1, 1);
    for (int pc = 0, k = 0; pc < n; pc++) if (seg[pc]) seg_lo[k++] = pc;
    seg_lo[nseg] = n;
    for (int k = 0; k < nseg; k++) {
        for (int pc = seg_lo[k]; pc < seg_lo[k + 1]; pc++) if (live[pc]) { seg_has[k] = true; break; }
    }
    fprintf(f, "#define NATIVE_CONT ((InterpretResult)-1)\n");
    // Direct calls (CALL_USER_PROC to a translated routine whose return lands
    // on a label of the caller's own function), and every function declared
    // up front for them. NATIVE_DEEP: the C stack this thread's translated
    // code uses is past its budget, so the call goes through
    // pscal_native_main instead (deep recursion, small thread stacks).
    int* direct = malloc(sizeof(int) * ((size_t)n + 1));
    Symbol** direct_sym = calloc((size_t)n + 1, sizeof(Symbol*));
    {
        int* seg_of = malloc(sizeof(int) * ((size_t)n + 1));
        for (int k = 0; k < nseg; k++) for (int pc = seg_lo[k]; pc < seg_lo[k + 1]; pc++) seg_of[pc] = k;
        bool no_direct = getenv("PSCAL_NATIVE_NO_DIRECT") != NULL;  // A/B and debugging
        for (int pc = 0; pc < n; pc++) {
            direct[pc] = -1;
            if (no_direct || !start[pc] || !live[pc] || code[pc] != CALL_USER_PROC || pc + 4 >= n) continue;
            int tg = vmNativeCallTarget(chunk, procedures, pc);
            if (tg < 0 || tg >= n || !seg[tg] || !seg_has[seg_of[tg]]) continue;
            if (!live[pc + 4] || !entry[pc + 4] || seg_of[pc + 4] != seg_of[pc]) continue;
            direct[pc] = tg;
            direct_sym[pc] = vmNativeCallSymbol(chunk, procedures, pc);
        }
        free(seg_of);
    }
    sNativeDirect = direct;
    sNativeDirectSym = direct_sym;
    // Each global's declared type, from its DEFINE_GLOBAL_SLOT (typed regions).
    uint8_t* gtype = calloc((size_t)chunk->global_slot_count + 1, 1);
    for (int pc = 0; level3 && pc + 3 < n; pc += getInstructionLength(chunk, pc)) {
        if (code[pc] != DEFINE_GLOBAL_SLOT) continue;
        int g = (code[pc + 1] << 8) | code[pc + 2];
        if (g >= chunk->global_slot_count) continue;
        // (A Byte global too: read as an integer, stored when in 0..255.)
        uint8_t t = ttSmallFromVarType((VarType)code[pc + 3]) && !getenv("PSCAL_NATIVE_NO_BYTE_LOCALS") && !getenv("PSCAL_NATIVE_NO_BYTE_GLOBALS") ?
                    ttSmallFromVarType((VarType)code[pc + 3]) : ttFromVarType((VarType)code[pc + 3]);
        // A Single is declared a real named single (vmDeclaredVarTypeOfResolved).
        if (sNativeSingle && (code[pc + 3] == TYPE_DOUBLE || code[pc + 3] == TYPE_FLOAT) && pc + 5 < n) {
            int ni = (code[pc + 4] << 8) | code[pc + 5];
            const char* tn = ni < chunk->constants_count && VALUE_TYPE(chunk->constants[ni]) == TYPE_STRING ? AS_STRING(chunk->constants[ni]) : NULL;
            if (code[pc + 3] == TYPE_FLOAT || (tn && (strcasecmp(tn, "single") == 0 || strcasecmp(tn, "float") == 0))) t = TT_FLT;
        }
        gtype[g] = (gtype[g] == 0 || gtype[g] == t) && t ? t : TT_CONFLICT;
    }
    for (int g = 0; g < chunk->global_slot_count; g++) if (gtype[g] == TT_CONFLICT) gtype[g] = 0;
    // The globals declared strings (read in place by regions).
    uint8_t* gstr = calloc((size_t)chunk->global_slot_count + 1, 1);
    for (int pc = 0; level3 && sNativeChr && pc + 3 < n; pc += getInstructionLength(chunk, pc)) {
        if (code[pc] != DEFINE_GLOBAL_SLOT) continue;
        int g = (code[pc + 1] << 8) | code[pc + 2];
        if (g < chunk->global_slot_count) gstr[g] = gstr[g] == 2 || code[pc + 3] != TYPE_STRING ? 2 : 1;
    }
    for (int g = 0; g < chunk->global_slot_count; g++) if (gstr[g] == 2) gstr[g] = 0;
    sNativeGStr = gstr;
    // The globals declared records, by the constant naming the type.
    int* grec = calloc((size_t)chunk->global_slot_count + 1, sizeof(int));
    for (int pc = 0; level3 && !getenv("PSCAL_NATIVE_NO_GLOBAL_REC_ARGS") && pc + 5 < n; pc += getInstructionLength(chunk, pc)) {
        if (code[pc] != DEFINE_GLOBAL_SLOT) continue;
        int g = (code[pc + 1] << 8) | code[pc + 2];
        if (g >= chunk->global_slot_count) continue;
        int ni = (code[pc + 4] << 8) | code[pc + 5];
        grec[g] = grec[g] == 0 && code[pc + 3] == TYPE_RECORD && ni > 0 ? ni : -1;
    }
    for (int g = 0; g < chunk->global_slot_count; g++) if (grec[g] < 0) grec[g] = 0;
    sNativeGRecName = grec;
    // And each global array's element type (one dimension).
    uint8_t* gaet = calloc((size_t)chunk->global_slot_count + 1, 1);
    for (int pc = 0; level3 && pc + 4 < n; pc += getInstructionLength(chunk, pc)) {
        if (code[pc] != DEFINE_GLOBAL_SLOT || code[pc + 3] != TYPE_ARRAY) continue;
        int g = (code[pc + 1] << 8) | code[pc + 2], dims = code[pc + 4], at = pc + 5 + dims * 4;
        if (g >= chunk->global_slot_count || at >= n) continue;
        uint8_t t = dims <= (getenv("PSCAL_NATIVE_NO_DIMS2") ? 1 : 2) ? ttElemFromVarType((VarType)code[at]) : TT_NONE;
        gaet[g] = (gaet[g] == 0 || gaet[g] == t) && t ? t : TT_CONFLICT;
    }
    for (int g = 0; g < chunk->global_slot_count; g++) if (gaet[g] == TT_CONFLICT) gaet[g] = 0;
    uint8_t* ftypes = level3 && getenv("PSCAL_NATIVE_NO_FIELDS") == NULL ? vmNativeFieldTypes(chunk) : NULL;
    uint8_t* faet = ftypes && getenv("PSCAL_NATIVE_NO_FIELD_ARRAYS") == NULL ? vmNativeFieldElemTypes(chunk) : NULL;
    sNativeFaet = faet;
    sTTRecN = 0;
    sNativeU32 = level3 && getenv("PSCAL_NATIVE_NO_U32") == NULL;
    sNativeU64 = level3 && getenv("PSCAL_NATIVE_NO_U64") == NULL;
    sNativeLoopHeads = getenv("PSCAL_NATIVE_NO_LOOP_HEADS") == NULL;
    sNativeU8 = level3 && getenv("PSCAL_NATIVE_NO_BYTE_LOCALS") == NULL;
    sNativeFlt = level3 && frontendHasMachineArithmetic() && getenv("PSCAL_NATIVE_NO_SINGLE") == NULL;
    sNativeNested = level3 && getenv("PSCAL_NATIVE_NO_NESTED_RECORDS") == NULL;
    sNativeRefs = level3 && getenv("PSCAL_NATIVE_NO_REFS") == NULL;
    sNativeArrRefs = sNativeRefs && getenv("PSCAL_NATIVE_NO_ARRAY_REFS") == NULL;
    if (level3 && getenv("PSCAL_NATIVE_NO_RECORDS") == NULL) ttRecBuild(chunk);
    // Each global array's elements' flat record type (one dimension).
    uint8_t* gaer = calloc((size_t)chunk->global_slot_count + 1, 1);
    for (int pc = 0; sTTRecN > 0 && pc + 4 < n; pc += getInstructionLength(chunk, pc)) {
        if (code[pc] != DEFINE_GLOBAL_SLOT || code[pc + 3] != TYPE_ARRAY) continue;
        int g = (code[pc + 1] << 8) | code[pc + 2], dims = code[pc + 4], at = pc + 5 + dims * 4;
        if (g >= chunk->global_slot_count || at + 2 >= n) continue;
        uint8_t t = dims == 1 && code[at] == TYPE_RECORD ? ttRecOfName(chunk, (code[at + 1] << 8) | code[at + 2]) : TT_NONE;
        gaer[g] = (gaer[g] == 0 || gaer[g] == t) && t ? t : TT_CONFLICT;
    }
    for (int g = 0; g < chunk->global_slot_count; g++) if (gaer[g] == TT_CONFLICT) gaer[g] = 0;
    sNativeGaer = gaer;
    sNativeElemRecs = sTTRecN > 0 && getenv("PSCAL_NATIVE_NO_ELEM_RECORDS") == NULL;
    sNativeConstElems = getenv("PSCAL_NATIVE_NO_CONST_ELEMS") == NULL;
    sNativeDims2 = getenv("PSCAL_NATIVE_NO_DIMS2") == NULL;
    ttRecEmitDefs(f);
    // Frameless routines: those flSymbol takes, each with its locals' types
    // from its regions' analysis, then, until none drops out, those flRun
    // holds given the rest (a call is held only to one still in).
    // Which routines may reach a record or array global by name: a global
    // record is passed to a frameless routine by reference (unpacked, written
    // back after the call) only where the routine cannot.
    bool* gtouch = calloc((size_t)n + 1, 1);
    for (int k = 0; k < nseg; k++) {
        for (int pc = seg_lo[k]; pc < seg_lo[k + 1] && !gtouch[seg_lo[k]]; pc++) {
            if (!start[pc] || !live[pc]) continue;
            uint8_t op = code[pc];
            const char* nm = kOpcodeNames[op];
            if (op == CALL_USER_PROC || op == CALL_BUILTIN || op == CALL_BUILTIN_PROC || op == DEFINE_GLOBAL_SLOT) continue;
            if ((op == GET_GSLOT || op == SET_GSLOT || op == GET_GSLOT_ADDRESS) && pc + 2 < n) {
                int g = (code[pc + 1] << 8) | code[pc + 2];
                if (g < chunk->global_slot_count && gtype[g]) continue;
                gtouch[seg_lo[k]] = true;
            } else if (nm && (strstr(nm, "GLOBAL") || strstr(nm, "GSLOT") || strstr(nm, "CALL"))) {
                gtouch[seg_lo[k]] = true;
            }
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (int k = 0; k < nseg; k++) {
            if (gtouch[seg_lo[k]]) continue;
            for (int pc = seg_lo[k]; pc < seg_lo[k + 1]; pc++) {
                if (!start[pc] || !live[pc] || code[pc] != CALL_USER_PROC) continue;
                int tg = vmNativeCallTarget(chunk, procedures, pc);
                if (tg < 0 || tg >= n || !seg[tg] || gtouch[tg]) { gtouch[seg_lo[k]] = true; changed = true; break; }
            }
        }
    }
    sNativeGlobTouch = gtouch;
    sNativeGType = gtype;
    sNativeGlobalRefs = level3 && getenv("PSCAL_NATIVE_NO_GLOBAL_REFS") == NULL;
    bool* flok = calloc((size_t)n + 1, 1);
    uint8_t (*fl_ltype)[TT_MAXL] = calloc((size_t)nseg + 1, TT_MAXL);
    bool fl_builtin = false;
    int min_size = getenv("PSCAL_NATIVE_TT_MIN") ? atoi(getenv("PSCAL_NATIVE_TT_MIN")) : 4;
    if (level3 && getenv("PSCAL_NATIVE_NO_FL") == NULL) {
        for (int k = 0; k < nseg; k++) {
            int lo = seg_lo[k], hi = seg_lo[k + 1];
            if (!seg_has[k] || lo == 0 || !flSymbol(procedures, lo)) continue;
            TTCtx tc;
            memset(&tc, 0, sizeof(tc));
            tc.chunk = chunk; tc.procedures = procedures; tc.lo = lo; tc.hi = hi;
            tc.live = live; tc.start = start; tc.jt = jt; tc.entry = entry; tc.gtype = gtype; tc.fused_run = fused_run; tc.gaet = gaet; tc.ftype = ftypes;
            tc.min_size = min_size;
            tc.cand = calloc((size_t)(hi - lo) + 1, 1);
            tc.in = calloc((size_t)(hi - lo) + 1, sizeof(TTState));
            tc.livein = calloc((size_t)(hi - lo) + 1, sizeof(uint64_t));
            ttAnalyzeSeg(&tc);
            tc.fl = true;
            flRecLtypes(&tc, flSymbol(procedures, lo));
            // A slot the analysis left untyped whose store is Low or High of a
            // var parameter's array (a for loop's limit): an Integer, as that
            // op gives (ordinary code does not take the op, so it could not
            // tell). Any other store of another type keeps the routine framed.
            // (Also with a small constant added or taken away first: Length(a) - 1.)
            for (int pc = lo; pc + 7 < hi; pc++) {
                if (!start[pc] || ttLowHigh(&tc, pc) <= 3) continue;
                int q = pc + 7;
                if (q + 1 < hi && (code[q] == CONST_0 || code[q] == CONST_1 || code[q] == PUSH_IMMEDIATE_INT8)) {
                    int q2 = q + getInstructionLength(chunk, q);
                    if (q2 < hi && (code[q2] == ADD || code[q2] == SUBTRACT)) q = q2 + 1;
                }
                if (q + 1 >= hi || code[q] != SET_LOCAL) continue;
                int sl = code[q + 1];
                if (sl < TT_MAXL && !tc.ltype[sl]) tc.ltype[sl] = TT_I32;
            }
            memcpy(fl_ltype[k], tc.ltype, TT_MAXL);
            flok[lo] = true;
            free(tc.cand); free(tc.in); free(tc.livein);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (int k = 0; k < nseg; k++) {
                int lo = seg_lo[k], hi = seg_lo[k + 1];
                if (!flok[lo]) continue;
                Symbol* rs = flSymbol(procedures, lo);
                TTCtx tc;
                memset(&tc, 0, sizeof(tc));
                tc.chunk = chunk; tc.procedures = procedures; tc.lo = lo; tc.hi = hi;
                tc.live = live; tc.start = start; tc.jt = jt; tc.entry = entry; tc.gtype = gtype; tc.fused_run = fused_run; tc.gaet = gaet; tc.ftype = ftypes;
                memcpy(tc.ltype, fl_ltype[k], TT_MAXL);
                flArrTypes(&tc);
                tc.fl = true; tc.flok = flok; tc.arity = rs->arity; tc.nslots = rs->arity + rs->locals_count;
                tc.ret = ttRetType(rs);
                tc.cand = calloc((size_t)(hi - lo) + 1, 1);
                tc.in = calloc((size_t)(hi - lo) + 1, sizeof(TTState));
                uint64_t params = rs->arity >= 64 ? ~0ULL : (1ULL << rs->arity) - 1;
                if (!flRun(&tc, params)) { flok[lo] = false; changed = true; }
                free(tc.cand); free(tc.in);
            }
        }
        for (int k = 0; k < nseg; k++) {
            if (!flok[seg_lo[k]]) continue;
            for (int pc = seg_lo[k]; pc < seg_lo[k + 1]; pc++) if (start[pc] && live[pc] && code[pc] == CALL_BUILTIN) fl_builtin = true;
            if (getenv("PSCAL_NATIVE_TT_DEBUG")) fprintf(stderr, "fl: routine at %d runs frameless\n", seg_lo[k]);
        }
    }
    sNativeFl = flok;
    sNativeLive = live;
    sNativeFlBuiltin = fl_builtin;
    fprintf(f, "#define PSCAL_NATIVE_STACK_BUDGET 131072u\n");
    // (The limit from the VM: a thread-local read is a call in a shared library.)
    fprintf(f, "#define NATIVE_DEEP() ((char*)__builtin_frame_address(0) < vm->native_stack_limit)\n");
    for (int k = 0; k < nseg; k++) if (seg_has[k]) fprintf(f, "PSCAL_NATIVE_SEG InterpretResult seg_%d(VM* vm, int depth_);\n", seg_lo[k]);
    for (int k = 0; k < nseg; k++) {
        if (!flok[seg_lo[k]]) continue;
        Symbol* rs = flSymbol(procedures, seg_lo[k]);
        TTCtx tc;
        memset(&tc, 0, sizeof(tc));
        tc.lo = seg_lo[k]; tc.arity = rs->arity; tc.ret = ttRetType(rs);
        memcpy(tc.ltype, fl_ltype[k], TT_MAXL);
        flProto(f, &tc);
        fprintf(f, ";\n");
    }
    char** seg_text = calloc((size_t)nseg + 1, sizeof(char*));
    size_t* seg_size = calloc((size_t)nseg + 1, sizeof(size_t));
    FILE* pre_f = f;
    for (int k = 0; k < nseg; k++) {
        int lo = seg_lo[k], hi = seg_lo[k + 1];
        if (!seg_has[k]) continue;
        f = open_memstream(&seg_text[k], &seg_size[k]);
        if (!f) { f = pre_f; seg_has[k] = false; continue; }
        // depth_: for a direct call, the frame count with the callee's frame
        // pushed; once fewer frames remain (its return, or an exception
        // unwinding past it) this invocation returns to the C that called it.
        // pscal_native_main passes 0. Without it a routine calling itself
        // went on running its caller's code in the callee's C frame, and the
        // C stack only grew.
        TTCtx tc;
        memset(&tc, 0, sizeof(tc));
        tc.chunk = chunk; tc.procedures = procedures; tc.lo = lo; tc.hi = hi;
        tc.live = live; tc.start = start; tc.jt = jt; tc.entry = entry; tc.gtype = gtype; tc.fused_run = fused_run; tc.gaet = gaet; tc.ftype = ftypes;
        tc.min_size = getenv("PSCAL_NATIVE_TT_MIN") ? atoi(getenv("PSCAL_NATIVE_TT_MIN")) : 4;
        tc.flok = flok;
        tc.cand = calloc((size_t)(hi - lo) + 1, 1);
        tc.in = calloc((size_t)(hi - lo) + 1, sizeof(TTState));
        tc.livein = calloc((size_t)(hi - lo) + 1, sizeof(uint64_t));
        if (level3) ttAnalyzeSeg(&tc);
        fprintf(f, "\nPSCAL_NATIVE_SEG InterpretResult seg_%d(VM* vm, int depth_) {\n", lo);
        fprintf(f, "    static void* const T[%d] = {\n", hi - lo);
        for (int pc = lo; pc < hi; pc++) if (entry[pc]) fprintf(f, "        [%d] = &&L%d,\n", pc - lo, pc);
        fprintf(f, "    };\n");
        fprintf(f, "    Value* K = vm->chunk->constants;\n    (void)K;\n");
        fprintf(f, "    Value* slots = NULL;\n    (void)slots;\n");
        if (tc.any) {
            fprintf(f, "    int64_t ti0, ti1, ti2, ti3, ti4, ti5, ti6, ti7; double td0, td1, td2, td3, td4, td5, td6, td7;\n");
            if (sNativeU32) fprintf(f, "    TN tn0, tn1, tn2, tn3, tn4, tn5, tn6, tn7;\n");
            // Kept for a region's run, set where it is entered: whether cell
            // locks are needed (only this thread could start the second one,
            // and a region calls nothing that does), and the records its
            // pointer locals point to (a region neither sets such a local
            // nor disposes of anything).
            fprintf(f, "    bool lk_ = true; uint64_t rpm_ = 0; Value* rp_[%d]; int tk_ = 0, idk_ = -1; (void)lk_; (void)rpm_; (void)rp_; (void)tk_; (void)idk_;\n", TT_MAXL);
            sTTStrFn = false;
            for (int q = lo; sNativeChr && q < hi; q++) {
                if (start[q] && live[q] && code[q] == GET_LOCAL_ADDRESS && tc.in && tc.in[q - lo].set && ttCharStore(&tc, q)) sTTStrFn = true;
                if (start[q] && live[q] && (code[q] == GET_CHAR_FROM_STRING || code[q] == CALL_BUILTIN) && tc.in && tc.in[q - lo].set) {
                    const TTState* qs = &tc.in[q - lo];
                    for (int i = 0; i < qs->rd; i++) if (qs->st[i] == TT_STR) sTTStrFn = true;
                }
            }
            fprintf(f, "    const Value *tq0 = NULL, *tq1 = NULL, *tq2 = NULL, *tq3 = NULL, *tq4 = NULL, *tq5 = NULL, *tq6 = NULL, *tq7 = NULL;\n"
                       "    (void)tq0; (void)tq1; (void)tq2; (void)tq3; (void)tq4; (void)tq5; (void)tq6; (void)tq7;\n");
            if (sNativeChr) fprintf(f, "    const Value *ts0 = NULL, *ts1 = NULL, *ts2 = NULL, *ts3 = NULL, *ts4 = NULL, *ts5 = NULL, *ts6 = NULL, *ts7 = NULL;\n"
                                       "    (void)ts0; (void)ts1; (void)ts2; (void)ts3; (void)ts4; (void)ts5; (void)ts6; (void)ts7;\n");
            if (sTTStrFn) fprintf(f, "    const Value* sk_[8] = { NULL }; const char* sp_[8]; size_t sn_[8], sv_[8]; (void)sk_; (void)sp_; (void)sn_; (void)sv_;\n");
            sTTAKeyN = 0;
            if (getenv("PSCAL_NATIVE_NO_ARRAY_CACHE") == NULL) {
                for (int q = lo; q < hi; q++) {
                    if (!start[q] || !live[q]) continue;
                    int eb, es, el, ef;
                    bool est;
                    uint8_t eT;
                    long long cf;
                    if (ttElem(&tc, q, &eb, &es, &est, &el, &ef, &eT)) ttAKey(eb + (sTTElemDims == 2 ? 8 : 0), es, ef, true);
                    else if (ttConstElem(&tc, q, &eb, &cf, &el, &eT)) ttAKey(6, eb, -1, true);
                }
            }
            sTTGKeyN = 0;
            if (getenv("PSCAL_NATIVE_NO_GLOBAL_VARS") == NULL) {
                for (int q = lo; q < hi; q++) {
                    if (!start[q] || !live[q] || (code[q] != GET_GSLOT && code[q] != SET_GSLOT && code[q] != GET_GSLOT_ADDRESS)) continue;
                    int g = (code[q + 1] << 8) | code[q + 2];
                    if (ttGlobalOk(&tc, g) && gtype[g] != TT_N) ttGKey(g, true);
                }
            }
            if (sTTGKeyN) fprintf(f, "    uint64_t gm_ = 0, gs_ = 0; (void)gm_; (void)gs_;\n");
            for (int k = 0; k < sTTGKeyN; k++) {
                uint8_t T = gtype[sTTGKey[k]];
                fprintf(f, "    %s gv%d_ = 0; Value* gc%d_ = NULL; (void)gv%d_; (void)gc%d_;\n", T == TT_DBL || T == TT_FLT ? "double" : "int64_t", k, k, k, k);
            }
            sTTFKeyN = 0;
            sTTRKeyN = 0; sTTRecMemo = false;
            if (getenv("PSCAL_NATIVE_NO_FIELD_CACHE") == NULL) {
                for (int q = lo; q < hi; q++) {
                    if (!start[q] || !live[q]) continue;
                    int eb, es, el, ef;
                    bool est;
                    uint8_t eT;
                    long long cf;
                    TTField fd;
                    if (ttElem(&tc, q, &eb, &es, &est, &el, &ef, &eT) || ttConstElem(&tc, q, &eb, &cf, &el, &eT)) continue;
                    if (!ttField(&tc, q, &fd) || fd.fj >= 0) continue;
                    if (fd.rk) ttRKey(&tc, q, &fd, true);
                    else ttFKey(&tc, q, &fd, true);
                }
            }
            for (int k = 0; k < sTTRKeyN; k++)
                fprintf(f, "    bool em%d_ = false, ew%d_ = false; RecordObj* er%d_ = NULL; int64_t ex%d_ = 0; (void)em%d_; (void)ew%d_; (void)er%d_; (void)ex%d_;\n", k, k, k, k, k, k, k, k);
            sTTRecMemo = sNativeRecMemo && sTTRKeyN > 0;
            for (int k = 0; sTTRecMemo && k < sTTRecN; k++)
                fprintf(f, "    RecordObj* rv%d_[%d] = { NULL }; unsigned rvi%d_ = 0; (void)rv%d_; (void)rvi%d_;\n", k, sTTRecMemoN, k, k, k);
            for (int k = 0; k < sTTFKeyN; k++)
                fprintf(f, "    bool fm%d_ = false; Value* fc%d_ = NULL; int64_t fx%d_ = 0; (void)fm%d_; (void)fc%d_; (void)fx%d_;\n", k, k, k, k, k, k);
            // One variable each, not arrays: clang kept arrays in memory and
            // the fluid program ran at half speed on arm64.
            for (int k = 0; k < sTTAKeyN; k++)
                fprintf(f, "    bool am%d_ = false, as%d_ = false; ArrayObj* aa%d_ = NULL; RecordObj* ar%d_ = NULL; Value* ae%d_ = NULL; long long alb%d_ = 0, aub%d_ = 0, bl%d_ = 0, bu%d_ = 0; bool apk%d_ = false;\n"
                           "    (void)am%d_; (void)as%d_; (void)aa%d_; (void)ar%d_; (void)ae%d_; (void)alb%d_; (void)aub%d_; (void)bl%d_; (void)bu%d_; (void)apk%d_;\n",
                        k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k);
            for (int sl = 0; sl < TT_MAXL; sl++) {
                if (tc.ltype[sl] == TT_N) fprintf(f, "    TN ln%d;\n", sl);
                else if (tc.ltype[sl]) fprintf(f, "    %s %s%d;\n", tc.ltype[sl] == TT_DBL || tc.ltype[sl] == TT_FLT ? "double" : "int64_t", tc.ltype[sl] == TT_DBL || tc.ltype[sl] == TT_FLT ? "ld" : "li", sl);
            }
        }
        fprintf(f, "    goto dispatch_go;\n");
        fprintf(f, "dispatch:\n");
        fprintf(f, "    if (vm->frameCount == 0) return INTERPRET_OK;\n");
        fprintf(f, "    if (ATTN()) ATTEND();\n");
        fprintf(f, "dispatch_go:\n");
        fprintf(f, "    if (vm->frameCount == 0) return INTERPRET_OK;\n");
        fprintf(f, "    if (vm->frameCount < depth_) return NATIVE_CONT;\n");
        fprintf(f, "    slots = vm->frames[vm->frameCount - 1].slots;\n");
        fprintf(f, "    { ptrdiff_t pc_ = vm->ip - vm->chunk->code - %d;\n", lo);
        fprintf(f, "      if (pc_ < 0 || pc_ >= %d) return NATIVE_CONT;\n"
                   "      if (!T[pc_]) { int r_ = pscalNativeRunVm(vm, LIVE); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; goto dispatch_go; }\n", hi - lo);
        fprintf(f, "      goto *T[pc_]; }\n");
        // The instructions, through a memstream so the jumps out of this
        // function can be found and given a label here.
        FILE* body = f;
        char* bbuf = NULL;
        size_t bsz = 0;
        FILE* bm = open_memstream(&bbuf, &bsz);
        if (bm) f = bm;
    bool prev_live = false;
        int fast_end = lo;
        int tt_cover = lo, tt_prev_end = -1;
        for (int pc = lo; pc < hi; pc += getInstructionLength(chunk, pc)) {
            int len = getInstructionLength(chunk, pc);
            uint8_t op = code[pc];
            int next = pc + len;
            bool treg = tc.cand[pc - lo];
            if (!treg && pc >= tt_cover) tt_prev_end = -1;
            if (!live[pc]) {
                // Never reached by falling through (reachability follows it),
                // but keep the C honest if it were.
                if (prev_live) fprintf(f, "    vm->ip = vm->chunk->code + %d; goto dispatch_go;\n", pc);
                prev_live = false;
                continue;
            }
            prev_live = true;
            // A level-2 run from here: its C first, then the ordinary C of
            // its instructions, which its failures go to.
            char mlabel = 'L';
            if (treg) {
                // A typed region holds this instruction: its entry (where one
                // is needed), then its ordinary C as G<pc>, which the region's
                // failed checks go to.
                int tlen, ttgt;
                bool tfalls;
                ttShape(&tc, pc, &tlen, &ttgt, &tfalls);
                if (ttNeedsStub(&tc, pc, tt_prev_end)) {
                    ttEmitStub(f, &tc, pc);
                    mlabel = 'G';
                } else {
                    fprintf(f, "L%d:\n", pc);
                    mlabel = 'G';
                }
                tt_cover = pc + tlen;
                tt_prev_end = tfalls ? pc + tlen : -1;
                if (fast_end < pc + tlen) fast_end = pc + tlen;
            }
            if (level2 && pc >= fast_end) {
                int maxd = 0;
                int e = vmNativeFastRunEnd(chunk, jt, live, exc, pc, hi, &maxd);
                if (e > 0) {
                    vmNativeEmitFastRun(f, chunk, pc, e, maxd);
                    fast_end = e;
                    mlabel = 'M';
                }
            }
            fprintf(f, "%c%d: /* %s */\n", mlabel, pc, op < OPCODE_COUNT ? kOpcodeNames[op] : "?");
            // Where the VM takes over (no fast path, or one whose test fails),
            // it runs on to the next instruction where translated code gains
            // (vmNativeIsGainful): one call, not one per instruction, and loads,
            // stores and record work run as fast in the VM.
            int end = pc + len;
            while (end < n && live[end] && !vmNativeIsGainful(code[end], fc.code[end])) end += getInstructionLength(chunk, end);
            if (plain[pc]) {
                fprintf(f, "    RUN(%d, %d);\n", pc, end);
            } else {
                char* buf = NULL;
                size_t sz = 0;
                FILE* m = open_memstream(&buf, &sz);
                if (m) {
                    vmNativeEmitInstr(m, chunk, &fc, start, exc, pc);
                    fclose(m);
                }
                if (!m || !buf) {
                    vmNativeEmitInstr(f, chunk, &fc, start, exc, pc);
                } else {
                    char step[32], run[48];
                    snprintf(step, sizeof(step), "STEP(%d)", pc);
                    snprintf(run, sizeof(run), "RUN(%d, %d)", pc, end);
                    size_t sl = strlen(step);
                    for (const char* q = buf; *q;) {
                        if (strncmp(q, step, sl) == 0) {
                            fputs(run, f);
                            q += sl;
                        } else {
                            fputc(*q++, f);
                        }
                    }
                }
                free(buf);
            }
        }
        fprintf(f, "    vm->ip = vm->chunk->code + %d; goto dispatch_go;\n", hi);
        if (tc.any) {
            fprintf(f, "    /* typed regions */\n");
            for (int pc = lo; pc < hi; pc++) if (tc.cand[pc - lo]) ttEmitOp(f, &tc, pc);
        }
        free(tc.cand);
        free(tc.in);
        free(tc.livein);
        if (bm) {
            fclose(bm);
            f = body;
            if (bbuf) {
                fputs(bbuf, f);
                // Targets outside this function: set the pc and leave.
                memset(used, 0, (size_t)n + 1);
                for (const char* q = bbuf; (q = strstr(q, "goto L")) != NULL;) {
                    q += 6;
                    long t = strtol(q, NULL, 10);
                    if (t >= 0 && t < n && (t < lo || t >= hi || !live[t])) used[t] = true;
                }
                for (int t = 0; t < n; t++) {
                    if (used[t]) fprintf(f, "L%d: vm->ip = vm->chunk->code + %d; goto dispatch_go;\n", t, t);
                }
            }
            free(bbuf);
        }
        fprintf(f, "}\n");
        if (flok[lo]) {
            Symbol* rs = flSymbol(procedures, lo);
            TTCtx fc2;
            memset(&fc2, 0, sizeof(fc2));
            fc2.chunk = chunk; fc2.procedures = procedures; fc2.lo = lo; fc2.hi = hi;
            fc2.live = live; fc2.start = start; fc2.jt = jt; fc2.entry = entry; fc2.gtype = gtype; fc2.fused_run = fused_run; fc2.gaet = gaet; fc2.ftype = ftypes;
            memcpy(fc2.ltype, fl_ltype[k], TT_MAXL);
            flArrTypes(&fc2);
            fc2.fl = true; fc2.flok = flok; fc2.arity = rs->arity; fc2.nslots = rs->arity + rs->locals_count;
            fc2.ret = ttRetType(rs);
            fc2.cand = calloc((size_t)(hi - lo) + 1, 1);
            fc2.in = calloc((size_t)(hi - lo) + 1, sizeof(TTState));
            uint64_t params = (1ULL << rs->arity) - 1;
            if (flRun(&fc2, params)) flEmitFn(f, &fc2);
            free(fc2.cand); free(fc2.in);
        }
        fclose(f);
        f = pre_f;
    }
    fclose(pre_f);
    // Largest routine first, each to the file with the least so far.
    int* seg_file = calloc((size_t)nseg + 1, sizeof(int));
    size_t* load = calloc((size_t)nfiles, sizeof(size_t));
    for (;;) {
        int best = -1;
        for (int k = 0; k < nseg; k++) {
            if (seg_has[k] && seg_file[k] == 0 && (best < 0 || seg_size[k] > seg_size[best])) best = k;
        }
        if (best < 0) break;
        int fi = 0;
        for (int i = 1; i < nfiles; i++) if (load[i] < load[fi]) fi = i;
        seg_file[best] = fi + 1;
        load[fi] += seg_size[best];
    }
    for (int i = 0; i < nfiles; i++) {
        fputs(pre ? pre : "", files[i]);
        for (int k = 0; k < nseg; k++) {
            if (!seg_has[k] || seg_file[k] != i + 1 || !seg_text[k]) continue;
            int lines = 0;
            for (const char* q = seg_text[k]; *q; q++) lines += *q == '\n';
            if (lines > 2500) fputs("\nPSCAL_NATIVE_BIG", files[i]);
            fputs(seg_text[k], files[i]);
        }
    }
    f = files[0];
    fprintf(f, "\nconst char* const pscal_native_build_id = \"%s\";\n", vmNativeBuildId());
    fprintf(f, "const uint64_t pscal_native_program_hash = %lluULL;\n", (unsigned long long)vmNativeProgramHash(chunk));
    fprintf(f, "\nstatic const int SEGLO[%d] = {", nseg);
    for (int k = 0; k < nseg; k++) fprintf(f, "%s%s%d", k ? "," : "", k % 16 ? "" : "\n    ", seg_lo[k]);
    fprintf(f, "};\nstatic InterpretResult (*const SEGFN[%d])(VM*, int) = {", nseg);
    for (int k = 0; k < nseg; k++) {
        if (seg_has[k]) fprintf(f, "%s%sseg_%d", k ? "," : "", k % 8 ? "" : "\n    ", seg_lo[k]);
        else fprintf(f, "%s%s0", k ? "," : "", k % 8 ? "" : "\n    ");
    }
    fprintf(f, "};\n\n");
    fprintf(f, "static InterpretResult pscal_native_run(VM* vm);\n");
    // The thread's stack top for NATIVE_DEEP, kept by an outer entry.
    fprintf(f, "InterpretResult pscal_native_main(VM* vm) {\n"
               "    char* saved_ = pscal_native_stack_base;\n"
               "    char* savedl_ = pscal_native_stack_limit;\n"
               "    if (!saved_) { pscal_native_stack_base = (char*)__builtin_frame_address(0); pscal_native_stack_limit = pscalNativeStackLimit(pscal_native_stack_base); }\n"
               "    char* savedv_ = vm->native_stack_limit;\n"
               "    vm->native_stack_limit = pscal_native_stack_limit;\n"
               "    InterpretResult r = pscal_native_run(vm);\n"
               "    vm->native_stack_limit = savedv_;\n"
               "    pscal_native_stack_base = saved_;\n"
               "    pscal_native_stack_limit = savedl_;\n"
               "    return r;\n}\n\n");
    fprintf(f, "static InterpretResult pscal_native_run(VM* vm) {\n");
    fprintf(f, "    if (vm->chunk->count != %d) { fprintf(stderr, \"native: bytecode does not match\\n\"); return INTERPRET_RUNTIME_ERROR; }\n", n);
    fprintf(f, "    for (;;) {\n");
    fprintf(f, "        if (vm->frameCount == 0) return INTERPRET_OK;\n");
    fprintf(f, "        ptrdiff_t pc_ = vm->ip - vm->chunk->code;\n");
    fprintf(f, "        if (pc_ < 0 || pc_ >= %d) { fprintf(stderr, \"native: no instruction at %%ld\\n\", (long)pc_); return INTERPRET_RUNTIME_ERROR; }\n", n);
    fprintf(f, "        int lo = 0, hi = %d;\n", nseg - 1);
    fprintf(f, "        while (lo < hi) { int mid = (lo + hi + 1) / 2; if (SEGLO[mid] <= pc_) lo = mid; else hi = mid - 1; }\n");
    fprintf(f, "        if (!SEGFN[lo]) { int r_ = pscalNativeRunVm(vm, LIVE); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; continue; }\n");
    fprintf(f, "        InterpretResult r = SEGFN[lo](vm, 0);\n");
    fprintf(f, "        if (r != NATIVE_CONT) return r;\n");
    fprintf(f, "    }\n}\n");
    for (int k = 0; k < nseg; k++) free(seg_text[k]);
    free(seg_text);
    free(seg_size);
    free(seg_file);
    free(load);
    free(pre);
    free(seg);
    free(entry);
    free(jt);
    sNativeFusedRun = NULL;
    free(fused_run);
    sNativeDirect = NULL;
    free(direct);
    sNativeFl = NULL;
    sNativeLive = NULL;
    sNativeGlobTouch = NULL;
    sNativeGType = NULL;
    free(gtouch);
    free(flok);
    free(fl_ltype);
    free(ftypes);
    sNativeDirectSym = NULL;
    free(direct_sym);
    free(gtype);
    sNativeGStr = NULL;
    free(gstr);
    sNativeGRecName = NULL;
    free(grec);
    free(gaet);
    free(gaer);
    sNativeGaer = NULL;
    sNativeFaet = NULL;
    free(faet);
    free(seg_lo);
    free(seg_has);
    free(used);
    free(start);
    free(live);
    free(plain);
    free(fc.code);
    bool ok = true;
    for (int i = 0; i < nfiles; i++) if (ferror(files[i])) ok = false;
    return ok;
}

bool vmNativeEmitC(BytecodeChunk* chunk, HashTable* procedures, FILE* f) {
    return vmNativeEmitParts(chunk, procedures, &f, 1);
}

static char* vmNativeReadFlagsFile(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return NULL;
    char* buf = NULL;
    size_t cap = 0;
    ssize_t n = getline(&buf, &cap, f);
    fclose(f);
    if (n <= 0) {
        free(buf);
        return NULL;
    }
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    return buf;
}

// The flags the generated C is compiled with: $PSCAL_NATIVE_CFLAGS; else the
// include directories and definitions vm.c was built with, written by the
// build next to its generated headers (PSCAL_NATIVE_CFLAGS_FILE); else, for an
// installed copy whose build tree is gone, the install's own headers and
// flags in <prefix>/lib/pscal-native (cmake/PscalNativeInstall.cmake).
static char* vmNativeCompileFlags(void) {
    const char* env = getenv("PSCAL_NATIVE_CFLAGS");
    if (env && *env) return strdup(env);
    char* flags = NULL;
#ifdef PSCAL_NATIVE_CFLAGS_FILE
    flags = vmNativeReadFlagsFile(PSCAL_NATIVE_CFLAGS_FILE);
#endif
    char dir[PATH_MAX], path[PATH_MAX + 16];
    if (!flags && pscalLibDirBesideExecutable("pscal-native", dir, sizeof(dir))) {
        snprintf(path, sizeof(path), "%s/cflags.txt", dir);
        flags = vmNativeReadFlagsFile(path);
    }
    return flags;
}

static bool vmNativeCacheDir(char* out, size_t outlen) {
    const char* env = getenv("PSCAL_NATIVE_CACHE");
    if (env && *env) {
        snprintf(out, outlen, "%s", env);
    } else {
        const char* home = getenv("HOME");
        if (!home || !*home) return false;
        char root[PATH_MAX];
        snprintf(root, sizeof(root), "%s/.pscal", home);
        if (mkdir(root, 0700) != 0 && errno != EEXIST) return false;
        snprintf(out, outlen, "%s/native_cache", root);
    }
    if (mkdir(out, 0700) != 0 && errno != EEXIST) return false;
    return true;
}

// Compiles `chunk`'s C into the cache (or finds it there) and puts the
// library's path in `path`. `what` names the option in notices.
static bool vmNativeCompile(BytecodeChunk* chunk, HashTable* procedures, bool verbose, const char* what,
                            char* path, size_t pathlen) {
    const char* tail = strcmp(what, "--native") == 0 ? "; running in the VM" : "";
    char dir[PATH_MAX];
    if (!vmNativeCacheDir(dir, sizeof(dir))) {
        fprintf(stderr, "%s: no cache directory%s.\n", what, tail);
        return false;
    }
    char lib[PATH_MAX + 64];
    unsigned long long hash = (unsigned long long)vmNativeProgramHash(chunk);
    snprintf(lib, sizeof(lib), "%s/p%016llx.so", dir, hash);
    snprintf(path, pathlen, "%s", lib);
    if (access(lib, R_OK) == 0) {
        if (verbose) fprintf(stderr, "%s: using %s\n", what, lib);
        return true;
    }
    char* flags = vmNativeCompileFlags();
    if (!flags) {
        fprintf(stderr, "%s: this build has no compile flags for translated programs%s.\n", what, tail);
        return false;
    }
    // The C in several files, compiled at the same time: one per core, up
    // to 8 ($PSCAL_NATIVE_JOBS to choose).
    int jobs = 1;
    const char* jenv = getenv("PSCAL_NATIVE_JOBS");
    if (jenv && *jenv) {
        jobs = atoi(jenv);
    } else {
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        jobs = cpus > 0 ? (int)cpus : 1;
    }
    if (jobs < 1) jobs = 1;
    if (jobs > 8) jobs = 8;
    char tmp[PATH_MAX + 64];
    snprintf(tmp, sizeof(tmp), "%s/p%016llx.%d.so", dir, hash, (int)getpid());
    char (*src)[PATH_MAX + 64] = calloc((size_t)jobs, sizeof(*src));
    FILE** files = calloc((size_t)jobs, sizeof(FILE*));
    bool ok = src && files;
    for (int i = 0; ok && i < jobs; i++) {
        snprintf(src[i], sizeof(src[i]), "%s/p%016llx.%d.%d.c", dir, hash, (int)getpid(), i);
        files[i] = fopen(src[i], "w");
        if (!files[i]) ok = false;
    }
    ok = ok && vmNativeEmitParts(chunk, procedures, files, jobs);
    for (int i = 0; files && i < jobs; i++) if (files[i] && fclose(files[i]) != 0) ok = false;
    free(files);
    if (!ok) {
        fprintf(stderr, "%s: cannot write %s%s.\n", what, src ? src[0] : dir, tail);
        for (int i = 0; src && i < jobs; i++) unlink(src[i]);
        free(src);
        free(flags);
        return false;
    }
    const char* cc = getenv("PSCAL_CC");
    if (!cc || !*cc) cc = getenv("CC");
    if (!cc || !*cc) cc = "cc";
#if defined(__APPLE__)
    const char* shared = "-dynamiclib -undefined dynamic_lookup";
#else
    const char* shared = "-shared";
#endif
    // sh: each file compiled in the background, then all waited for, then
    // linked if every one succeeded.
    const char* quiet = verbose ? "" : " 2>/dev/null";
    size_t cmdlen = (size_t)jobs * (strlen(cc) + strlen(flags) + 3 * (PATH_MAX + 64) + 96) + strlen(cc) + strlen(tmp) + 256;
    char* cmd = malloc(cmdlen);
    if (!cmd) {
        for (int i = 0; i < jobs; i++) unlink(src[i]);
        free(src);
        free(flags);
        return false;
    }
    size_t at = 0;
    for (int i = 0; i < jobs; i++) {
        // -fno-math-errno: the generated C reads no errno (a negative sqrt
        // or non-positive ln is checked before the call), so gcc may use the
        // bare instruction (clang on Apple already does);
        // PSCAL_NATIVE_MATH_ERRNO keeps errno.
        at += (size_t)snprintf(cmd + at, cmdlen - at, "%s -O2 -std=gnu11 -fPIC -w%s %s -c '%s' -o '%s.o'%s & p%d=$!; ",
                               cc, getenv("PSCAL_NATIVE_MATH_ERRNO") ? "" : " -fno-math-errno", flags, src[i], src[i], quiet, i);
    }
    for (int i = 0; i < jobs; i++) at += (size_t)snprintf(cmd + at, cmdlen - at, "wait $p%d; r%d=$?; ", i, i);
    for (int i = 0; i < jobs; i++) at += (size_t)snprintf(cmd + at, cmdlen - at, "[ $r%d = 0 ] && ", i);
    at += (size_t)snprintf(cmd + at, cmdlen - at, "%s %s -o '%s'", cc, shared, tmp);
    for (int i = 0; i < jobs; i++) at += (size_t)snprintf(cmd + at, cmdlen - at, " '%s.o'", src[i]);
    snprintf(cmd + at, cmdlen - at, "%s", quiet);
    free(flags);
    if (verbose) fprintf(stderr, "%s: %s\n", what, cmd);
    int rc = system(cmd);
    free(cmd);
    for (int i = 0; i < jobs; i++) {
        char obj[PATH_MAX + 80];
        snprintf(obj, sizeof(obj), "%s.o", src[i]);
        unlink(obj);
        if (!verbose) unlink(src[i]);
    }
    free(src);
    if (rc != 0) {
        fprintf(stderr, "%s: the C compiler failed (%s)%s.\n", what, cc, tail);
        unlink(tmp);
        return false;
    }
    if (rename(tmp, lib) != 0) {
        unlink(tmp);
        fprintf(stderr, "%s: cannot store %s%s.\n", what, lib, tail);
        return false;
    }
    if (verbose) fprintf(stderr, "%s: built %s\n", what, lib);
    return true;
}

bool vmNativePrepare(BytecodeChunk* chunk, HashTable* procedures, bool verbose) {
    char lib[PATH_MAX + 64], err[1024];
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!vmNativeCompile(chunk, procedures, verbose, "--native", lib, sizeof(lib))) return false;
        if (vmNativeAttachLibrary(chunk, lib, err, sizeof(err))) return true;
        unlink(lib);  // a stale or damaged cache entry: build it again, once
    }
    fprintf(stderr, "--native: %s; running in the VM.\n", err);
    return false;
}

bool vmNativeBuildLibrary(BytecodeChunk* chunk, HashTable* procedures, bool verbose, char* path, size_t pathlen) {
    return vmNativeCompile(chunk, procedures, verbose, "--build", path, pathlen);
}

// Where an executable's embedded library is written to be loaded: the
// native cache, named by the bytes' hash, so each run after the first
// finds it there; the temporary directory if the cache cannot be written.
bool vmNativeAttachEmbedded(BytecodeChunk* chunk, const uint8_t* data, size_t len, char* err, size_t errlen) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) { h ^= data[i]; h *= 1099511628211ULL; }
    char dir[PATH_MAX];
    if (!vmNativeCacheDir(dir, sizeof(dir))) {
        const char* t = getenv("TMPDIR");
        snprintf(dir, sizeof(dir), "%s", t && *t ? t : "/tmp");
    }
    char lib[PATH_MAX + 64];
    snprintf(lib, sizeof(lib), "%s/e%016llx.so", dir, (unsigned long long)h);
    struct stat st;
    if (stat(lib, &st) != 0 || st.st_size != (off_t)len) {
        char tmp[PATH_MAX + 96];
        snprintf(tmp, sizeof(tmp), "%s.%d.tmp", lib, (int)getpid());
        FILE* f = fopen(tmp, "wb");
        bool ok = f && fwrite(data, 1, len, f) == len;
        if (f && fclose(f) != 0) ok = false;
        if (!ok || rename(tmp, lib) != 0) {
            snprintf(err, errlen, "cannot write %s: %s", tmp, strerror(errno));
            unlink(tmp);
            return false;
        }
    }
    return vmNativeAttachLibrary(chunk, lib, err, errlen);
}

static void vmNativeEmit(BytecodeChunk* chunk, HashTable* procedures, const char* path) {
    FILE* f = fopen(path, "w");
    if (!f) {
        perror(path);
        exit(1);
    }
    bool ok = vmNativeEmitC(chunk, procedures, f);
    if (fclose(f) != 0 || !ok) {
        perror(path);
        exit(1);
    }
    fprintf(stderr, "PSCAL_EMIT_C: wrote %s\n", path);
}
#endif // !PSCAL_TARGET_IOS
