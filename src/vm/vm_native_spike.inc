// Prototype: translate a chunk's bytecode to C (Docs/c_backend_scope.md,
// phase 0). Included at the end of vm.c. Not built into any release path:
// PSCAL_EMIT_C=<file.c> writes the C for the program about to run and exits;
// PSCAL_NATIVE_LIB=<lib.so> runs the program through that library's
// pscal_native_main instead of the dispatch loop.
//
// The C is one function with a label per instruction. Hot instructions get
// a fast path with their operands as constants; anything else (and any case
// a fast path does not take) runs as one VM instruction (pscalNativeStep),
// after which control goes to whatever instruction the VM left vm->ip at.
// So calls, returns, builtins and exceptions behave exactly as in the VM.

#include <dlfcn.h>


static unsigned long* gNativeStepCounts;
static uint8_t* gNativeStepOps;
static int gNativeStepCountsLen;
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
    InterpretResult r = interpretBytecode(vm, vm->chunk, NULL, NULL, NULL, 0);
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

// CALL_USER_PROC at pc: the routine's address, or -1 after an error.
long pscalNativeCallUserProc(VM* vm, uint32_t pc) {
    if (!vmEnsureFrameCapacity(vm)) {
        runtimeError(vm, "VM Error: Call stack overflow.");
        return -1;
    }
    uint8_t* at = vm->chunk->code + pc;
    vm->lastInstruction = at;
    vm->ip = at + 4;
    size_t target = 0;
    if (!vmCallUserProcAt(vm, pc, (uint16_t)((at[1] << 8) | at[2]), at[3], at + 4, &target)) return -1;
    return (long)target;
}

// RETURN / EXIT: 0 to go on at vm->ip, 1 after an error, 2 when the program ended.
int pscalNativeReturn(VM* vm) {
    bool halted = false;
    if (returnFromCall(vm, &halted) != INTERPRET_OK) return 1;
    return halted ? 2 : 0;
}

bool pscalNativeAdjustLocal(VM* vm, uint8_t slot, int delta) {
    return adjustLocalByDelta(vm, &vm->frames[vm->frameCount - 1].slots[slot], delta,
                              delta > 0 ? "INC_LOCAL" : "DEC_LOCAL");
}

bool pscalNativeIntOp(uint8_t op, const Value* a, const Value* b, Value* out) {
    return vmFusedIntOp(op, a, b, out);
}

bool pscalNativeInlineScalar(VarType t) {
    return vmTypeIsInlineScalar(t);
}

static void vmNativeLoad(BytecodeChunk* chunk) {
    static bool tried = false;
    if (tried) return;
    tried = true;
    const char* lib = getenv("PSCAL_NATIVE_LIB");
    if (!lib || !*lib) return;
    void* h = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        fprintf(stderr, "PSCAL_NATIVE_LIB: %s\n", dlerror());
        return;
    }
    gPscalNativeMain = (PscalNativeMainFn)dlsym(h, "pscal_native_main");
    if (!gPscalNativeMain) {
        fprintf(stderr, "PSCAL_NATIVE_LIB: no pscal_native_main in %s\n", lib);
        return;
    }
    gPscalNativeChunk = chunk;
    if (getenv("PSCAL_NATIVE_PROFILE")) {
        gNativeStepCountsLen = chunk->count;
        gNativeStepCounts = calloc((size_t)chunk->count, sizeof(unsigned long));
        gNativeStepOps = malloc((size_t)chunk->count);
        memcpy(gNativeStepOps, chunk->code, (size_t)chunk->count);
        atexit(vmNativeStepReport);
    }
}

static bool vmNativeIsScalarConst(const Value* v) {
    VarType t = VALUE_TYPE(*v);
    return t == TYPE_INT32 || t == TYPE_INT64 || t == TYPE_DOUBLE || t == TYPE_BOOLEAN ||
           t == TYPE_CHAR || t == TYPE_BYTE || t == TYPE_WORD || t == TYPE_UINT32 ||
           t == TYPE_UINT64 || t == TYPE_INT8 || t == TYPE_UINT8 || t == TYPE_INT16 ||
           t == TYPE_UINT16 || t == TYPE_FLOAT;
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

static void vmNativeEmit(BytecodeChunk* chunk, const char* path) {
    FILE* f = fopen(path, "w");
    if (!f) {
        perror(path);
        exit(1);
    }
    int n = chunk->count;
    uint8_t* code = chunk->code;
    bool exc = chunk->global_pas_exc_pending_slot >= 0;
    bool* start = calloc((size_t)n + 1, 1);
    // Where the VM would fuse: fuse a copy and read its first bytes.
    BytecodeChunk fc = *chunk;
    fc.code = malloc((size_t)n);
    memcpy(fc.code, code, (size_t)n);
    fc.code_is_mapped = false;
    vmFuseChunk(&fc);
    for (int pc = 0; pc < n; pc += getInstructionLength(chunk, pc)) start[pc] = true;

    fprintf(f, "// Generated by PSCAL_EMIT_C (prototype). %d bytes of bytecode.\n", n);
    fprintf(f, "#include \"core/utils.h\"\n#include \"vm/vm.h\"\n#include \"compiler/bytecode.h\"\n\n");
    fprintf(f, "extern int pscalNativeStep(VM* vm, uint32_t pc);\n");
    fprintf(f, "extern bool pscalNativeIntOp(uint8_t op, const Value* a, const Value* b, Value* out);\n");
    fprintf(f, "extern bool pscalNativeInlineScalar(VarType t);\n");
    fprintf(f, "extern int pscalNativeFused(VM* vm, uint8_t fop);\n");
    fprintf(f, "extern bool pscalNativeElemLoadLocal(VM* vm, uint8_t slot);\n");
    fprintf(f, "extern bool pscalNativeElemLoadLocalConst(VM* vm, uint8_t slot, uint32_t flat);\n");
    fprintf(f, "extern bool pscalNativeAdjustLocal(VM* vm, uint8_t slot, int delta);\n");
    fprintf(f, "extern long pscalNativeCallUserProc(VM* vm, uint32_t pc);\n");
    fprintf(f, "extern int pscalNativeReturn(VM* vm);\n\n");
    fprintf(f, "#define FUSED(PC, FOP) do { vm->ip = vm->chunk->code + (PC) + 1; int f_ = pscalNativeFused(vm, (FOP)); if (f_ == 1) goto *T[vm->ip - vm->chunk->code]; if (f_ == 2) goto dispatch; if (f_ == 3) return INTERPRET_RUNTIME_ERROR; } while (0)\n");
    fprintf(f, "#define STEP(PC) do { int r_ = pscalNativeStep(vm, (PC)); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; goto dispatch; } while (0)\n");
    fprintf(f, "#define SP (vm->stackTop)\n");
    fprintf(f, "#define ROOM(PC) do { if (__builtin_expect((size_t)(SP - vm->stack) >= vm->stackCommittedValues, 0)) STEP(PC); } while (0)\n");
    fprintf(f, "#define INLINE_T(t) pscalNativeInlineScalar(t)\n\n");
    fprintf(f, "InterpretResult pscal_native_main(VM* vm) {\n");
    fprintf(f, "    static void* const T[%d] = {\n", n);
    for (int pc = 0; pc < n; pc++) if (start[pc]) fprintf(f, "        [%d] = &&L%d,\n", pc, pc);
    fprintf(f, "    };\n");
    fprintf(f, "    if (vm->chunk->count != %d) { fprintf(stderr, \"native: bytecode does not match\\n\"); return INTERPRET_RUNTIME_ERROR; }\n", n);
    fprintf(f, "    Value* K = vm->chunk->constants;\n    (void)K;\n");
    fprintf(f, "    Value* slots = vm->frames[vm->frameCount - 1].slots;\n    (void)slots;\n");
    fprintf(f, "    goto *T[vm->ip - vm->chunk->code];\n");
    fprintf(f, "dispatch:\n");
    fprintf(f, "    if (vm->frameCount == 0) return INTERPRET_OK;\n");
    fprintf(f, "    slots = vm->frames[vm->frameCount - 1].slots;\n");
    fprintf(f, "    { ptrdiff_t pc_ = vm->ip - vm->chunk->code;\n");
    fprintf(f, "      if (pc_ < 0 || pc_ >= %d || !T[pc_]) { fprintf(stderr, \"native: no instruction at %%ld\\n\", (long)pc_); return INTERPRET_RUNTIME_ERROR; }\n", n);
    fprintf(f, "      goto *T[pc_]; }\n");

    for (int pc = 0; pc < n; pc += getInstructionLength(chunk, pc)) {
        int len = getInstructionLength(chunk, pc);
        uint8_t op = code[pc];
        int next = pc + len;
        fprintf(f, "L%d: /* %s */\n", pc, op < OPCODE_COUNT ? kOpcodeNames[op] : "?");
        if (fc.code[pc] != op && fc.code[pc] >= PSCAL_FIRST_FUSED_OPCODE && fc.code[pc] <= PSCAL_LAST_FUSED_OPCODE) {
            fprintf(f, "    FUSED(%d, %d); /* %s */\n", pc, fc.code[pc], kOpcodeNames[fc.code[pc]]);
        }
        switch (op) {
            case CONST_0:
            case CONST_1:
                fprintf(f, "    ROOM(%d); *SP++ = makeInt(%d);\n", pc, op == CONST_1);
                continue;
            case CONST_TRUE:
            case CONST_FALSE:
                fprintf(f, "    ROOM(%d); *SP++ = makeBoolean(%d);\n", pc, op == CONST_TRUE);
                continue;
            case PUSH_IMMEDIATE_INT8: {
                uint8_t raw = code[pc + 1];
                long long imm = (raw <= 0x7F) ? (long long)raw : ((long long)raw - 0x100LL);
                fprintf(f, "    ROOM(%d); *SP++ = makeInt(%lldLL);\n", pc, imm);
                continue;
            }
            case CONSTANT:
            case CONSTANT16: {
                int idx = op == CONSTANT ? code[pc + 1] : ((code[pc + 1] << 8) | code[pc + 2]);
                if (idx < chunk->constants_count && vmNativeIsScalarConst(&chunk->constants[idx])) {
                    fprintf(f, "    ROOM(%d); *SP++ = K[%d];\n", pc, idx);
                    continue;
                }
                break;
            }
            case GET_LOCAL: {
                int s = code[pc + 1];
                fprintf(f, "    ROOM(%d); if (INLINE_T(VALUE_TYPE(slots[%d]))) { *SP++ = slots[%d]; } else STEP(%d);\n", pc, s, s, pc);
                continue;
            }
            case SET_LOCAL: {
                if (exc) break;
                int s = code[pc + 1];
                fprintf(f, "    { VarType st_ = VALUE_TYPE(SP[-1]);\n");
                fprintf(f, "      if (VALUE_TYPE(slots[%d]) == st_ && st_ != TYPE_VOID && st_ != TYPE_CURRENCY && INLINE_T(st_)) { slots[%d].bits = SP[-1].bits; SP--; }\n"
                           "      else if (VALUE_TYPE(slots[%d]) == TYPE_NIL && st_ != TYPE_VOID && st_ != TYPE_NIL && st_ != TYPE_CURRENCY && INLINE_T(st_)) { slots[%d] = SP[-1]; SP--; }\n"
                           "      else STEP(%d); }\n", s, s, s, s, pc);
                continue;
            }
            case CALL_USER_PROC:
                fprintf(f, "    { long t_ = pscalNativeCallUserProc(vm, %d); if (t_ < 0) return INTERPRET_RUNTIME_ERROR; slots = vm->frames[vm->frameCount - 1].slots; goto *T[t_]; }\n", pc);
                continue;
            case RETURN:
            case EXIT:
                fprintf(f, "    { int r_ = pscalNativeReturn(vm); if (r_ == 1) return INTERPRET_RUNTIME_ERROR; if (r_ == 2) return INTERPRET_OK; goto dispatch; }\n");
                continue;
            case INC_LOCAL:
            case DEC_LOCAL:
                fprintf(f, "    if (!pscalNativeAdjustLocal(vm, %d, %d)) return INTERPRET_RUNTIME_ERROR;\n", code[pc + 1], op == INC_LOCAL ? 1 : -1);
                continue;
            case RESET_LOCAL:
                fprintf(f, "    if (INLINE_T(VALUE_TYPE(slots[%d]))) slots[%d] = makeNil(); else STEP(%d);\n", code[pc + 1], code[pc + 1], pc);
                continue;
            case GET_LOCAL_ADDRESS: {
                int s = code[pc + 1];
                if (pc + 3 < n && code[pc + 2] == LOAD_ELEMENT_VALUE && code[pc + 3] == 1) {
                    fprintf(f, "    if (pscalNativeElemLoadLocal(vm, %d)) goto L%d; else STEP(%d);\n", s, pc + 4, pc);
                    continue;
                }
                if (pc + 6 < n && code[pc + 2] == LOAD_ELEMENT_VALUE_CONST) {
                    uint32_t k = ((uint32_t)code[pc + 3] << 24) | ((uint32_t)code[pc + 4] << 16) | ((uint32_t)code[pc + 5] << 8) | code[pc + 6];
                    fprintf(f, "    if (pscalNativeElemLoadLocalConst(vm, %d, %uu)) goto L%d; else STEP(%d);\n", s, k, pc + 7, pc);
                    continue;
                }
                if (!exc && pc + 3 < n && code[pc + 2] == SWAP && code[pc + 3] == SET_INDIRECT) {
                    fprintf(f, "    { VarType st_ = VALUE_TYPE(SP[-1]);\n");
                    fprintf(f, "      if (VALUE_TYPE(slots[%d]) == st_ && st_ != TYPE_VOID && INLINE_T(st_)) { slots[%d].bits = SP[-1].bits; SP--; goto L%d; } else STEP(%d); }\n", s, s, pc + 4, pc);
                    continue;
                }
                break;
            }
            case SWAP:
                fprintf(f, "    { Value t_ = SP[-1]; SP[-1] = SP[-2]; SP[-2] = t_; }\n");
                continue;
            case DUP:
                fprintf(f, "    ROOM(%d); if (INLINE_T(VALUE_TYPE(SP[-1]))) { SP[0] = SP[-1]; SP++; } else STEP(%d);\n", pc, pc);
                continue;
            case POP:
                fprintf(f, "    if (INLINE_T(VALUE_TYPE(SP[-1]))) { SP--; } else STEP(%d);\n", pc);
                continue;
            case JUMP: {
                int target = next + vmNativeRel32(code + pc + 1);
                if (target >= 0 && target < n && start[target]) {
                    fprintf(f, "    goto L%d;\n", target);
                    continue;
                }
                break;
            }
            case JUMP_IF_FALSE: {
                int target = next + vmNativeRel32(code + pc + 1);
                if (target >= 0 && target < n && start[target]) {
                    fprintf(f, "    if (VALUE_TYPE(SP[-1]) == TYPE_BOOLEAN) { SP--; if (!AS_BOOLEAN(SP[0])) goto L%d; } else STEP(%d);\n", target, pc);
                    continue;
                }
                break;
            }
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
            case DIVIDE: {
                const char* cmp = vmNativeCmpOp(op);
                fprintf(f, "    { Value* a_ = &SP[-2]; Value* b_ = &SP[-1]; Value o_;\n");
                if (cmp) {
                    fprintf(f, "      if (VALUE_TYPE(*a_) == TYPE_INT32 && VALUE_TYPE(*b_) == TYPE_INT32) { o_ = makeBoolean(VAL_INT(*a_) %s VAL_INT(*b_)); *a_ = o_; SP--; }\n", cmp);
                } else if (op == ADD) {
                    fprintf(f, "      if (VALUE_TYPE(*a_) == TYPE_INT32 && VALUE_TYPE(*b_) == TYPE_INT32) { o_ = pscalIntResultNarrow((long long)VAL_INT(*a_) + VAL_INT(*b_)); *a_ = o_; SP--; }\n");
                } else if (op == SUBTRACT || op == MULTIPLY) {
                    fprintf(f, "      if (VALUE_TYPE(*a_) == TYPE_INT32 && VALUE_TYPE(*b_) == TYPE_INT32) { o_ = pscalIntResultLike2(*a_, *b_, (long long)VAL_INT(*a_) %c VAL_INT(*b_)); *a_ = o_; SP--; }\n", op == SUBTRACT ? '-' : '*');
                } else {
                    fprintf(f, "      if (0) {}\n");
                }
                fprintf(f, "      else if (INLINE_T(VALUE_TYPE(*a_)) && INLINE_T(VALUE_TYPE(*b_)) && pscalNativeIntOp(%d, a_, b_, &o_)) { *a_ = o_; SP--; }\n", op);
                fprintf(f, "      else STEP(%d); }\n", pc);
                continue;
            }
            default:
                break;
        }
        fprintf(f, "    STEP(%d);\n", pc);
    }
    fprintf(f, "    return INTERPRET_OK;\n}\n");
    fclose(f);
    free(start);
    free(fc.code);
    fprintf(stderr, "PSCAL_EMIT_C: wrote %s\n", path);
}
